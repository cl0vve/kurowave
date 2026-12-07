// KuroWave C++20 unit & HTTP integration test suite.
// Uses real implementations (RingBuffer, EqualizerStage, Config/ConfigStore,
// AudioSourceManager, MetadataInjector, DSPBridge, HttpServer) on localhost.

#include "fh6/audio_source.hpp"
#include "fh6/audio_source_manager.hpp"
#include "fh6/config.hpp"
#include "fh6/config_store.hpp"
#include "fh6/fmod/dsp_bridge.hpp"
#include "fh6/fmod/dsp_control_loop.hpp"
#include "fh6/fmod/metadata_injector.hpp"
#include "fh6/fmod/pe_image.hpp"
#include "fh6/fmod/sig_scanner.hpp"
#include "fh6/http/http_server.hpp"
#include "fh6/log.hpp"
#include "fh6/playback_dsp.hpp"
#include "fh6/ring_buffer.hpp"
#include "fh6/sources/local_file_source.hpp"
#include "fh6/sources/spotify_source.hpp"
#include "fh6/sources/youtube_music_source.hpp"

#include <nlohmann/json.hpp>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

#define ASSERT_TRUE(cond)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            throw std::runtime_error(std::string("ASSERT_TRUE failed: ") + #cond + " (" +          \
                                     __FILE__ + ":" + std::to_string(__LINE__) + ")");             \
        }                                                                                          \
    } while (0)

#define ASSERT_EQ(a, b)                                                                            \
    do {                                                                                           \
        if (!((a) == (b))) {                                                                       \
            throw std::runtime_error(std::string("ASSERT_EQ failed: ") + #a + " != " + #b + " (" + \
                                     __FILE__ + ":" + std::to_string(__LINE__) + ")");             \
        }                                                                                          \
    } while (0)

template <class Fn>
void run_test(const char* name, Fn&& fn) {
    try {
        fn();
        ++g_passed;
        std::cout << "[PASS] " << name << "\n";
    } catch (const std::exception& e) {
        ++g_failed;
        std::cerr << "[FAIL] " << name << ": " << e.what() << "\n";
    } catch (...) {
        ++g_failed;
        std::cerr << "[FAIL] " << name << ": unknown exception\n";
    }
}

class FakeAudioSource final : public fh6::IAudioSource {
public:
    explicit FakeAudioSource(std::string name, std::string disp)
        : name_(std::move(name)), disp_(std::move(disp)) {}

    std::string_view name() const noexcept override { return name_; }
    std::string_view display_name() const noexcept override { return disp_; }
    bool initialize() override { return true; }
    void shutdown() noexcept override { state_ = fh6::PlaybackState::stopped; }
    void play() override { state_ = fh6::PlaybackState::playing; }
    void pause() override { state_ = fh6::PlaybackState::paused; }
    void stop() override { state_ = fh6::PlaybackState::stopped; }
    void next() override { ++track_idx_; }
    void previous() override {
        if (track_idx_ > 0) --track_idx_;
    }

    fh6::TrackInfo current_track() const override {
        return fh6::TrackInfo{
            "Test Track " + std::to_string(track_idx_),
            "Test Artist",
            "Test Album",
            "",
            180000,
            12000,
        };
    }

    fh6::PlaybackState playback_state() const noexcept override { return state_; }
    fh6::AuthState auth_state() const noexcept override { return fh6::AuthState::none_required; }
    std::string auth_instructions() const override { return {}; }
    fh6::SourceCapabilities capabilities() const noexcept override { return {true, true, true}; }

private:
    std::string name_;
    std::string disp_;
    fh6::PlaybackState state_{fh6::PlaybackState::stopped};
    int track_idx_{1};
};

// Minimal HTTP client over Winsock for localhost integration tests.
struct HttpResp {
    int status = 0;
    std::string headers;
    std::string body;
};

HttpResp http_request(uint16_t port, std::string_view method, std::string_view path,
                      std::string_view body = {}) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) throw std::runtime_error("socket() failed");

    DWORD tmo = 3000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));

    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(port);
    addr.sin_addr.s_addr = htonl(0x7F000001);
    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        throw std::runtime_error("connect() failed");
    }

    std::string req;
    req.reserve(256 + body.size());
    req.append(method).append(" ").append(path).append(" HTTP/1.1\r\n");
    req.append("Host: 127.0.0.1\r\n");
    req.append("Connection: close\r\n");
    if (!body.empty()) {
        req.append("Content-Type: application/json\r\n");
        req.append("Content-Length: ").append(std::to_string(body.size())).append("\r\n");
    }
    req.append("\r\n");
    req.append(body);

    std::size_t off = 0;
    while (off < req.size()) {
        int n = send(s, req.data() + off, static_cast<int>(req.size() - off), 0);
        if (n <= 0) {
            closesocket(s);
            throw std::runtime_error("send() failed");
        }
        off += static_cast<std::size_t>(n);
    }

    std::string raw;
    std::array<char, 4096> buf{};
    for (;;) {
        int n = recv(s, buf.data(), static_cast<int>(buf.size()), 0);
        if (n <= 0) break;
        raw.append(buf.data(), static_cast<std::size_t>(n));
    }
    closesocket(s);

    auto hdr_end = raw.find("\r\n\r\n");
    if (hdr_end == std::string::npos) throw std::runtime_error("malformed HTTP response");

    HttpResp out;
    out.headers = raw.substr(0, hdr_end);
    out.body    = raw.substr(hdr_end + 4);
    auto sp     = out.headers.find(' ');
    if (sp != std::string::npos) out.status = std::stoi(out.headers.substr(sp + 1, 3));
    return out;
}

uint16_t pick_free_port() {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(0x7F000001);
    addr.sin_port        = 0;
    bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    int len = sizeof(addr);
    getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len);
    uint16_t p = ntohs(addr.sin_port);
    closesocket(s);
    return p;
}

struct MsvcStringHeader {
    std::byte sso_buf[16];
    std::uint64_t size;
    std::uint64_t cap;
};

void init_sso_slot(std::byte* slot, std::string_view initial) {
    MsvcStringHeader hdr{};
    std::memcpy(hdr.sso_buf, initial.data(), initial.size());
    hdr.sso_buf[initial.size()] = std::byte{0};
    hdr.size                    = initial.size();
    hdr.cap                     = 15;
    std::memcpy(slot, &hdr, sizeof(hdr));
}

std::string read_msvc_slot(const std::byte* slot) {
    MsvcStringHeader hdr{};
    std::memcpy(&hdr, slot, sizeof(hdr));
    if (hdr.cap <= 15) {
        return std::string(reinterpret_cast<const char*>(hdr.sso_buf), hdr.size);
    }
    const char* heap = nullptr;
    std::memcpy(&heap, hdr.sso_buf, sizeof(heap));
    return std::string(heap, hdr.size);
}

void test_ring_buffer_wrap_and_drain() {
    fh6::RingBuffer rb(4096);
    ASSERT_EQ(rb.capacity(), std::size_t{4096});
    ASSERT_EQ(rb.readable(), std::size_t{0});

    std::vector<uint8_t> chunk(3000);
    for (size_t i = 0; i < chunk.size(); ++i) chunk[i] = static_cast<uint8_t>(i & 0xFF);
    ASSERT_EQ(rb.write(chunk.data(), chunk.size()), chunk.size());
    ASSERT_EQ(rb.readable(), chunk.size());

    // Writing more than remaining writable space must return 0 (never partial write).
    ASSERT_EQ(rb.write(chunk.data(), 2000), std::size_t{0});

    std::vector<uint8_t> out(2000);
    ASSERT_EQ(rb.read(out.data(), out.size()), out.size());
    for (size_t i = 0; i < out.size(); ++i) ASSERT_EQ(out[i], chunk[i]);

    // Wrap-around write/read
    std::vector<uint8_t> wrap(2500, 0x5A);
    ASSERT_EQ(rb.write(wrap.data(), wrap.size()), wrap.size());
    ASSERT_EQ(rb.readable(), std::size_t{3500});

    // Hold returns 0 without advancing read pointer
    rb.set_hold(true);
    std::vector<uint8_t> tmp(16);
    ASSERT_EQ(rb.read(tmp.data(), tmp.size()), std::size_t{0});
    ASSERT_EQ(rb.readable(), std::size_t{0});
    rb.set_hold(false);
    ASSERT_EQ(rb.readable(), std::size_t{3500});

    rb.drain();
    ASSERT_EQ(rb.readable(), std::size_t{0});
}

void test_playback_dsp_eq_and_loudness() {
    // Unity identity when peak_lin <= 0
    ASSERT_TRUE(std::fabs(fh6::compute_loudness_correction(-3.0f, 0.0f) - 1.0f) < 1e-5f);
    // Normal ReplayGain correction respects 0.88 headroom
    const float corr = fh6::compute_loudness_correction(6.0f, 0.9f);
    ASSERT_TRUE(corr > 0.0f && corr * 0.9f <= 0.8801f);

    fh6::EqualizerStage eq;
    std::array<int16_t, 512> pcm{};
    for (size_t i = 0; i < 256; ++i) {
        const float s   = std::sin(2.0f * 3.14159265f * 60.0f * static_cast<float>(i) / 48000.0f);
        const int16_t v = static_cast<int16_t>(s * 12000.0f);
        pcm[2 * i + 0]  = v;
        pcm[2 * i + 1]  = v;
    }

    auto bypass = pcm;
    eq.set_options(false, {6.0f, 0.0f, 0.0f, 0.0f, 0.0f}, 48000.0f);
    eq.process(bypass.data(), 256);
    ASSERT_TRUE(bypass == pcm);

    auto boosted = pcm;
    eq.set_options(true, {6.0f, 0.0f, 0.0f, 0.0f, 0.0f}, 48000.0f);
    eq.process(boosted.data(), 256);
    ASSERT_TRUE(boosted != pcm);

    // Steady-state RMS response across 60 Hz, 1 kHz, 12 kHz (4096 frames, tail 1024..4096)
    auto measure_eq_rms = [](bool enabled, const std::array<float, 5>& bands, float freq_hz) -> double {
        fh6::EqualizerStage stage;
        stage.set_options(enabled, bands, 48000.0f);
        constexpr std::size_t kFrames = 4096;
        std::vector<int16_t> buf(kFrames * 2);
        for (std::size_t i = 0; i < kFrames; ++i) {
            const float s   = std::sin(2.0f * 3.14159265f * freq_hz * static_cast<float>(i) / 48000.0f);
            const int16_t v = static_cast<int16_t>(s * 8192.0f);
            buf[2 * i + 0]  = v;
            buf[2 * i + 1]  = v;
        }
        stage.process(buf.data(), kFrames);
        double sum_sq = 0.0;
        for (std::size_t i = 1024; i < kFrames; ++i) {
            const double x = static_cast<double>(buf[2 * i]);
            sum_sq += x * x;
        }
        return std::sqrt(sum_sq / static_cast<double>(kFrames - 1024));
    };

    const double rms_flat_60  = measure_eq_rms(false, {0, 0, 0, 0, 0}, 60.0f);
    const double rms_flat_12k = measure_eq_rms(false, {0, 0, 0, 0, 0}, 12000.0f);
    const double rms_low_60   = measure_eq_rms(true, {8.5f, 0.0f, 0.0f, 0.0f, 0.0f}, 60.0f);
    const double rms_high_12k = measure_eq_rms(true, {0.0f, 0.0f, 0.0f, 0.0f, 8.0f}, 12000.0f);
    ASSERT_TRUE(rms_low_60 > rms_flat_60 * 1.45);
    ASSERT_TRUE(rms_high_12k > rms_flat_12k * 1.35);

    const std::array<float, 5> vocal_bands{-3.0f, 1.0f, 6.0f, 5.0f, 1.5f};
    const double rms_vocal_1k = measure_eq_rms(true, vocal_bands, 1000.0f);
    const double rms_vocal_60 = measure_eq_rms(true, vocal_bands, 60.0f);
    ASSERT_TRUE(rms_vocal_60 > 0.0 && (rms_vocal_1k / rms_vocal_60) > 2.0);
}

void test_metadata_injector_sso_and_heap() {
    alignas(16) std::array<std::byte, 128> body{};
    init_sso_slot(body.data() + 0x30, "Carrier");
    init_sso_slot(body.data() + 0x50, "Artist");

    fh6::fmod_bridge::MetadataInjector meta;
    meta.set_target(body.data());

    // SSO in-place write (< 16 bytes)
    ASSERT_TRUE(meta.update("KuroWave", "Idle"));
    ASSERT_EQ(read_msvc_slot(body.data() + 0x30), std::string("KuroWave"));
    ASSERT_EQ(read_msvc_slot(body.data() + 0x50), std::string("Idle"));

    // Outgrow SSO -> VirtualAlloc heap swap
    const std::string long_title = "Midnight Touge Runner (Extended Cockpit Mix 2026)";
    const std::string long_art   = "KuroWave Test Ensemble Featuring Horizon Audio";
    ASSERT_TRUE(meta.update(long_title, long_art));
    ASSERT_EQ(read_msvc_slot(body.data() + 0x30), long_title);
    ASSERT_EQ(read_msvc_slot(body.data() + 0x50), long_art);

    // Subsequent shorter write reuses heap buffer cleanly
    ASSERT_TRUE(meta.update("Short Title", "Short Art"));
    ASSERT_EQ(read_msvc_slot(body.data() + 0x30), std::string("Short Title"));
    ASSERT_EQ(read_msvc_slot(body.data() + 0x50), std::string("Short Art"));
}

void test_config_roundtrip_and_store() {
    namespace fs = std::filesystem;
    const fs::path tmp = fs::temp_directory_path() / "kurowave_test_config.toml";
    std::error_code ec;
    fs::remove(tmp, ec);

    // Missing file yields defaults cleanly
    auto def = fh6::load_config(tmp);
    ASSERT_EQ(def.general.port, uint16_t{8420});

    def.general.ring_buffer_mb        = 8;
    def.spotify.enabled               = true;
    def.spotify.default_playlist      = "https://open.spotify.com/playlist/0TFFAZxcqkaH82cku64z7j";
    def.audio.output_gain             = 0.45f;
    def.playback.equalizer_enabled    = true;
    def.playback.equalizer_bands      = {3.0f, 1.5f, -1.0f, 1.5f, 3.5f};
    def.playback.media_hotkeys        = false;
    def.saved_playlists = {
        {"Wangan Mix", "spotify", "https://open.spotify.com/playlist/12345"},
        {"City Pop", "youtube_music", "https://music.youtube.com/playlist?list=PLabc"},
    };
    fh6::save_config(tmp, def);

    auto loaded = fh6::load_config(tmp);
    ASSERT_EQ(loaded.general.ring_buffer_mb, uint32_t{8});
    ASSERT_EQ(loaded.spotify.enabled, true);
    ASSERT_EQ(loaded.spotify.default_playlist, def.spotify.default_playlist);
    ASSERT_TRUE(std::fabs(loaded.audio.output_gain - 0.45f) < 1e-4f);
    ASSERT_EQ(loaded.playback.equalizer_enabled, true);
    ASSERT_EQ(loaded.playback.media_hotkeys, false);
    ASSERT_EQ(loaded.saved_playlists.size(), std::size_t{2});
    ASSERT_EQ(loaded.saved_playlists[0].name, std::string("Wangan Mix"));
    ASSERT_EQ(loaded.saved_playlists[0].source, std::string("spotify"));
    ASSERT_EQ(loaded.saved_playlists[1].name, std::string("City Pop"));
    ASSERT_EQ(loaded.saved_playlists[1].source, std::string("youtube_music"));
    ASSERT_TRUE(std::fabs(loaded.playback.equalizer_bands[0] - 3.0f) < 1e-4f);

    fh6::ConfigStore store{tmp, loaded};
    bool notified = false;
    store.on_change([&](const fh6::Config& c) {
        if (c.general.ring_buffer_mb == 12) notified = true;
    });
    store.patch([](fh6::Config& c) { c.general.ring_buffer_mb = 12; });
    ASSERT_TRUE(notified);
    ASSERT_EQ(store.snapshot().general.ring_buffer_mb, uint32_t{12});

    fs::remove(tmp, ec);
}

void test_dsp_bridge_pcm_and_gain() {
    fh6::AudioSourceManager mgr(8192);
    fh6::fmod_bridge::FMODFns fns{};
    fh6::fmod_bridge::DSPBridge bridge(mgr, fns);

    bridge.set_mode(fh6::fmod_bridge::DSPMode::pcm);
    bridge.set_gain(0.5f);
    bridge.set_force_stereo_audio(true);

    // Push 4 stereo S16 frames (16 bytes) at 16384 (~0.5 float)
    std::array<int16_t, 8> in{16384, -16384, 16384, -16384, 16384, -16384, 16384, -16384};
    ASSERT_EQ(mgr.ring().write(in.data(), sizeof(in)), sizeof(in));

    std::array<float, 8> dummy_in{};
    std::array<float, 8> out{};
    int32_t out_ch = 0;
    uint32_t rc = fh6::fmod_bridge::DSPBridge::read_callback(
        nullptr, dummy_in.data(), out.data(), 4, 2, &out_ch);
    ASSERT_EQ(rc, uint32_t{0});
    ASSERT_EQ(out_ch, int32_t{2});
    // 16384 / 32768 * 0.5 == 0.25
    ASSERT_TRUE(std::fabs(out[0] - 0.25f) < 1e-3f);
    ASSERT_TRUE(std::fabs(out[1] + 0.25f) < 1e-3f);
    ASSERT_EQ(bridge.underruns(), uint64_t{0});

    // Silence mode zeroes output without reading ring
    bridge.set_mode(fh6::fmod_bridge::DSPMode::silence);
    out.fill(0.99f);
    rc = fh6::fmod_bridge::DSPBridge::read_callback(
        nullptr, dummy_in.data(), out.data(), 4, 2, &out_ch);
    ASSERT_EQ(rc, uint32_t{0});
    ASSERT_TRUE(std::fabs(out[0]) < 1e-6f);
}

void test_dsp_bridge_live_eq_response() {
    fh6::AudioSourceManager mgr(131072);
    fh6::fmod_bridge::FMODFns fns{};
    fh6::fmod_bridge::DSPBridge bridge(mgr, fns);

    bridge.set_mode(fh6::fmod_bridge::DSPMode::pcm);
    bridge.set_gain(0.5f);
    bridge.set_force_stereo_audio(true);

    // Pre-fill ring ONCE with 12288 frames of continuous 60 Hz S16 stereo sine
    constexpr std::size_t kBlockFrames = 4096;
    constexpr std::size_t kTotalFrames = kBlockFrames * 3;
    std::vector<int16_t> pcm(kTotalFrames * 2);
    for (std::size_t i = 0; i < kTotalFrames; ++i) {
        const float s   = std::sin(2.0f * 3.14159265f * 60.0f * static_cast<float>(i) / 48000.0f);
        const int16_t v = static_cast<int16_t>(s * 10000.0f);
        pcm[2 * i + 0]  = v;
        pcm[2 * i + 1]  = v;
    }
    ASSERT_EQ(mgr.ring().write(pcm.data(), pcm.size() * sizeof(int16_t)), pcm.size() * sizeof(int16_t));

    auto tail_rms = [&](std::vector<float>& out) {
        double sum_sq = 0.0;
        for (std::size_t i = 1024; i < kBlockFrames; ++i) {
            const double x = static_cast<double>(out[2 * i]);
            sum_sq += x * x;
        }
        return std::sqrt(sum_sq / static_cast<double>(kBlockFrames - 1024));
    };

    std::vector<float> dummy_in(kBlockFrames * 2, 0.0f);
    std::vector<float> out(kBlockFrames * 2, 0.0f);
    int32_t out_ch = 0;

    // Block 1: EQ disabled (flat reference)
    bridge.set_equalizer(false, {0.0f, 0.0f, 0.0f, 0.0f, 0.0f});
    ASSERT_EQ(fh6::fmod_bridge::DSPBridge::read_callback(
                  nullptr, dummy_in.data(), out.data(), kBlockFrames, 2, &out_ch),
              uint32_t{0});
    const double rms_flat = tail_rms(out);

    // Block 2: Switch EQ boost live WITHOUT touching RingBuffer (instant effect)
    bridge.set_equalizer(true, {10.0f, 0.0f, 0.0f, 0.0f, 0.0f});
    ASSERT_EQ(fh6::fmod_bridge::DSPBridge::read_callback(
                  nullptr, dummy_in.data(), out.data(), kBlockFrames, 2, &out_ch),
              uint32_t{0});
    const double rms_boost = tail_rms(out);
    ASSERT_TRUE(rms_boost > rms_flat * 1.45);

    // Block 3: Switch EQ cut live WITHOUT touching RingBuffer
    bridge.set_equalizer(true, {-10.0f, 0.0f, 0.0f, 0.0f, 0.0f});
    ASSERT_EQ(fh6::fmod_bridge::DSPBridge::read_callback(
                  nullptr, dummy_in.data(), out.data(), kBlockFrames, 2, &out_ch),
              uint32_t{0});
    const double rms_cut = tail_rms(out);
    ASSERT_TRUE(rms_cut < rms_flat * 0.55);
}

void test_http_server_and_ui_contract() {
    namespace fs = std::filesystem;
    const fs::path tmp_cfg = fs::temp_directory_path() / "kurowave_http_test_config.toml";
    std::error_code ec;
    fs::remove(tmp_cfg, ec);

    fh6::Config cfg;
    cfg.general.default_source = "spotify";
    cfg.spotify.enabled        = true;
    fh6::ConfigStore store{tmp_cfg, cfg};

    fh6::AudioSourceManager mgr(65536);
    mgr.register_source(std::make_unique<FakeAudioSource>("spotify", "Spotify"));
    mgr.register_source(std::make_unique<FakeAudioSource>("local_files", "Local Files"));
    ASSERT_TRUE(mgr.switch_to("spotify"));

    fh6::fmod_bridge::FMODFns fns{};
    fh6::fmod_bridge::DSPBridge bridge(mgr, fns);

    const uint16_t port = pick_free_port();
    const fs::path ui_dir = R"(E:\forza mods\dist-rebuilt\fh6-radio\ui)";
    fh6::http::HttpServer srv{mgr, bridge, store, port, ui_dir};

    // Wait briefly for server socket bind
    HttpResp home;
    for (int i = 0; i < 20; ++i) {
        try {
            home = http_request(port, "GET", "/");
            if (home.status == 200) break;
        } catch (...) {
            Sleep(50);
        }
    }
    ASSERT_EQ(home.status, 200);
    ASSERT_TRUE(home.body.find("KUROWAVE") != std::string::npos);
    ASSERT_TRUE(home.body.find("by <strong>clovve</strong>") != std::string::npos);
    ASSERT_TRUE(home.body.find("g0ldyy") != std::string::npos);
    ASSERT_TRUE(home.body.find("GPLv3") != std::string::npos);
    ASSERT_TRUE(home.body.find("github.com/sponsors/g0ldyy") != std::string::npos);
    ASSERT_TRUE(home.body.find("ko-fi.com/g0ldyy") != std::string::npos);
    ASSERT_TRUE(home.body.find("github.com/g0ldyy/fh6-universal-radio") != std::string::npos);

    auto logo = http_request(port, "GET", "/kurowave-logo.png");
    ASSERT_EQ(logo.status, 200);
    ASSERT_TRUE(logo.headers.find("image/png") != std::string::npos);
    ASSERT_TRUE(logo.body.size() > 1000);

    auto state_r = http_request(port, "GET", "/api/state");
    ASSERT_EQ(state_r.status, 200);
    auto sj = nlohmann::json::parse(state_r.body);
    ASSERT_EQ(sj["sources"]["active"].get<std::string>(), std::string("spotify"));
    ASSERT_EQ(sj["track"]["title"].get<std::string>(), std::string("Test Track 1"));
    ASSERT_TRUE(sj.contains("network"));
    ASSERT_EQ(sj["network"]["port"].get<uint16_t>(), port);
    ASSERT_TRUE(sj["network"]["lan_ip"].is_string());
    ASSERT_TRUE(sj["network"]["lan_url"].get<std::string>().rfind("http://", 0) == 0);

    // Transport next increments FakeAudioSource track
    auto next_r = http_request(port, "POST", "/api/source/spotify/next");
    ASSERT_EQ(next_r.status, 200);
    sj = nlohmann::json::parse(http_request(port, "GET", "/api/state").body);
    ASSERT_EQ(sj["track"]["title"].get<std::string>(), std::string("Test Track 2"));

    // Options clamps output_gain to [0, 1]
    auto opt_r = http_request(port, "POST", "/api/options", R"({"output_gain": 2.5})");
    ASSERT_EQ(opt_r.status, 200);
    ASSERT_TRUE(std::fabs(bridge.gain() - 1.0f) < 1e-5f);

    // PUT /api/config clamps EQ bands to [-12, +12], ignores invalid race_start_playback,
    // and persists media_hotkeys + valid saved_playlists
    auto put_r = http_request(
        port, "PUT", "/api/config",
        R"({"playback":{"equalizer_enabled":true,"equalizer_bands":[20.0,-25.0,0,1.5,3],"race_start_playback":"bogus","media_hotkeys":false},"saved_playlists":[{"name":"Touge Night","source":"spotify","url":"https://open.spotify.com/playlist/xyz"},{"name":"Bad","source":"local_files","url":"ignored"}]})");
    ASSERT_EQ(put_r.status, 200);
    auto cj = nlohmann::json::parse(put_r.body);
    ASSERT_TRUE(std::fabs(cj["playback"]["equalizer_bands"][0].get<float>() - 12.0f) < 1e-4f);
    ASSERT_TRUE(std::fabs(cj["playback"]["equalizer_bands"][1].get<float>() + 12.0f) < 1e-4f);
    ASSERT_EQ(cj["playback"]["race_start_playback"].get<std::string>(), std::string("ignore"));
    ASSERT_EQ(cj["playback"]["media_hotkeys"].get<bool>(), false);
    ASSERT_EQ(cj["saved_playlists"].size(), std::size_t{1});
    ASSERT_EQ(cj["saved_playlists"][0]["name"].get<std::string>(), std::string("Touge Night"));

    auto diag_r = http_request(port, "GET", "/api/diagnostics");
    ASSERT_EQ(diag_r.status, 200);
    auto dj = nlohmann::json::parse(diag_r.body);
    ASSERT_TRUE(dj.contains("tools") && dj["tools"].contains("yt_dlp"));
    ASSERT_TRUE(dj["tools"]["yt_dlp"]["ok"].is_boolean());
    ASSERT_TRUE(dj["tools"]["ffmpeg"]["ok"].is_boolean());
    ASSERT_TRUE(dj["tools"]["deno"]["ok"].is_boolean());
    ASSERT_TRUE(dj.contains("logs") && dj["logs"].is_array());

    // Switch to unknown source returns 404
    auto bad_sw = http_request(port, "POST", "/api/source/switch", R"({"source":"nonexistent"})");
    ASSERT_EQ(bad_sw.status, 404);

    // SSE snapshot endpoint returns text/event-stream
    auto sse = http_request(port, "GET", "/api/events");
    ASSERT_EQ(sse.status, 200);
    ASSERT_TRUE(sse.headers.find("text/event-stream") != std::string::npos);
    ASSERT_TRUE(sse.body.find("data: ") != std::string::npos);

    // Compact mark asset + path traversal rejection + malformed JSON + source switch + transport
    auto mark = http_request(port, "GET", "/kurowave-mark.png");
    ASSERT_EQ(mark.status, 200);
    ASSERT_TRUE(mark.headers.find("image/png") != std::string::npos);

    auto trav = http_request(port, "GET", "/../config.toml");
    ASSERT_EQ(trav.status, 404);

    auto bad_json = http_request(port, "POST", "/api/options", "{not-json");
    ASSERT_EQ(bad_json.status, 400);

    auto sw_ok = http_request(port, "POST", "/api/source/switch", R"({"source":"local_files"})");
    ASSERT_EQ(sw_ok.status, 200);
    auto srcs = nlohmann::json::parse(http_request(port, "GET", "/api/sources").body);
    ASSERT_EQ(srcs["active"].get<std::string>(), std::string("local_files"));

    ASSERT_EQ(http_request(port, "POST", "/api/source/spotify/play").status, 200);
    ASSERT_EQ(http_request(port, "POST", "/api/source/spotify/pause").status, 200);
    ASSERT_EQ(http_request(port, "POST", "/api/source/spotify/previous").status, 200);
    ASSERT_EQ(http_request(port, "POST", "/api/source/spotify/stop").status, 200);
    ASSERT_EQ(http_request(port, "POST", "/api/source/spotify/bogus").status, 404);
    ASSERT_EQ(http_request(port, "POST", "/api/config/reload").status, 200);

    fs::remove(tmp_cfg, ec);
}

void write_test_wav(const std::filesystem::path& path, uint32_t sample_rate, uint32_t num_frames) {
    std::ofstream out(path, std::ios::binary);
    const uint16_t channels = 2;
    const uint16_t bits     = 16;
    const uint32_t data_sz  = num_frames * channels * (bits / 8);
    const uint32_t riff_sz  = 36 + data_sz;
    const uint32_t byte_rt  = sample_rate * channels * (bits / 8);
    const uint16_t blk_aln  = channels * (bits / 8);
    auto u32 = [&](uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16 = [&](uint16_t v) { out.write(reinterpret_cast<const char*>(&v), 2); };

    out.write("RIFF", 4);
    u32(riff_sz);
    out.write("WAVEfmt ", 8);
    u32(16);
    u16(1);
    u16(channels);
    u32(sample_rate);
    u32(byte_rt);
    u16(blk_aln);
    u16(bits);
    out.write("data", 4);
    u32(data_sz);
    for (uint32_t i = 0; i < num_frames; ++i) {
        const float s   = std::sin(2.0f * 3.14159265f * 440.0f * static_cast<float>(i) /
                                   static_cast<float>(sample_rate));
        const int16_t v = static_cast<int16_t>(s * 10000.0f);
        u16(static_cast<uint16_t>(v));
        u16(static_cast<uint16_t>(v));
    }
}

void test_local_file_source_wav_decode() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "kurowave_wav_test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    write_test_wav(dir / "01_test_tone.wav", 48000, 24000);

    fh6::LocalFilesConfig cfg;
    cfg.enabled   = true;
    cfg.music_dir = dir;
    cfg.shuffle   = false;

    fh6::sources::LocalFileSource src(cfg, {});
    ASSERT_TRUE(src.initialize());
    ASSERT_EQ(src.track_count(), std::size_t{1});
    ASSERT_EQ(src.playlist_snapshot().size(), std::size_t{1});

    fh6::PlaybackConfig opts;
    opts.equalizer_enabled = true;
    opts.equalizer_bands   = {2.0f, 0.0f, -1.0f, 1.0f, 2.0f};
    src.set_playback_options(opts);

    src.play();
    ASSERT_EQ(static_cast<int>(src.playback_state()), static_cast<int>(fh6::PlaybackState::playing));

    fh6::RingBuffer ring(131072);
    for (int i = 0; i < 8 && ring.readable() < 8192; ++i) {
        src.pump(ring);
        Sleep(10);
    }
    ASSERT_TRUE(ring.readable() > 0);
    auto tr = src.current_track();
    ASSERT_TRUE(!tr.title.empty());

    src.pause();
    ASSERT_EQ(static_cast<int>(src.playback_state()), static_cast<int>(fh6::PlaybackState::paused));
    src.stop();
    ASSERT_EQ(static_cast<int>(src.playback_state()), static_cast<int>(fh6::PlaybackState::stopped));
    src.shutdown();
    fs::remove_all(dir, ec);
}

void test_pe_image_and_sig_scanner() {
    auto* self_base = reinterpret_cast<std::byte*>(GetModuleHandleW(nullptr));
    auto img        = fh6::fmod_bridge::parse(self_base);
    ASSERT_TRUE(img.valid());
    ASSERT_TRUE(img.text != nullptr && img.text_end > img.text);
    ASSERT_TRUE(img.rdata != nullptr && img.rdata_end > img.rdata);
    ASSERT_TRUE(!img.function_rvas.empty());

    ASSERT_EQ(fh6::fmod_bridge::find_by_pattern(
                  img, "CC CC CC CC CC CC CC CC CC CC CC CC CC CC CC CC"),
              nullptr);
    ASSERT_EQ(fh6::fmod_bridge::find_by_anchor(img, "__kurowave_nonexistent_anchor_xyz__",
                                               "48 89 5C 24"),
              nullptr);
}

void test_radio_instance_selector_prefers_live_fallback() {
    using fh6::fmod_bridge::DiscoveryResult;
    using fh6::fmod_bridge::RadioInstance;
    using fh6::fmod_bridge::select_radio_instance;

    auto* p0 = reinterpret_cast<std::byte*>(0x1000);
    auto* p1 = reinterpret_cast<std::byte*>(0x2000);
    auto* p2 = reinterpret_cast<std::byte*>(0x3000);

    // Instance #0 is old dead kTargetSoundName, Instance #1 is LIVE non-R9 stock track
    DiscoveryResult disc;
    disc.instances.push_back(RadioInstance{nullptr, p0, nullptr, "HZ6_R9_PeterBroderick_EyesClosedandTraveling"});
    disc.instances.push_back(RadioInstance{nullptr, p1, nullptr, "HZ6_R1_Tycho_Totem"});

    const RadioInstance* chosen = select_radio_instance(disc, [&](std::byte* rs) { return rs == p1; });
    ASSERT_TRUE(chosen != nullptr);
    ASSERT_EQ(chosen->radio_stream, p1);

    // When both a live non-R9 and a live kTargetSoundName exist, prefer live kTargetSoundName
    disc.instances.push_back(RadioInstance{nullptr, p2, nullptr, "HZ6_R9_PeterBroderick_EyesClosedandTraveling"});
    chosen = select_radio_instance(disc, [&](std::byte* rs) { return rs == p1 || rs == p2; });
    ASSERT_TRUE(chosen != nullptr);
    ASSERT_EQ(chosen->radio_stream, p2);

    // When none are live, fall back cleanly (never null)
    chosen = select_radio_instance(disc, [&](std::byte*) { return false; });
    ASSERT_TRUE(chosen != nullptr);
    ASSERT_EQ(chosen->radio_stream, p0);
}

void test_log_recent_lines() {
    for (int i = 0; i < 220; ++i) {
        fh6::log::info("log-ring-item-{}", i);
    }
    auto last5 = fh6::log::recent_lines(5);
    ASSERT_EQ(last5.size(), std::size_t{5});
    ASSERT_TRUE(last5.back().find("log-ring-item-219") != std::string::npos);

    auto all = fh6::log::recent_lines(250);
    ASSERT_EQ(all.size(), std::size_t{200});
    ASSERT_TRUE(all.front().find("log-ring-item-20") != std::string::npos);
    ASSERT_TRUE(all.back().find("log-ring-item-219") != std::string::npos);
}

void test_youtube_queue_snapshot_and_jump_and_http() {
    namespace fs = std::filesystem;
    const fs::path tmp_cfg = fs::temp_directory_path() / "kurowave_queue_test_config.toml";
    std::error_code ec;
    fs::remove(tmp_cfg, ec);

    fh6::Config cfg;
    cfg.youtube_music.enabled     = true;
    cfg.youtube_music.shuffle     = false;
    cfg.youtube_music.yt_dlp_path = R"(Z:\__nonexistent_yt_dlp__.exe)";
    cfg.spotify.enabled           = true;
    cfg.spotify.shuffle           = false;

    fh6::ConfigStore store{tmp_cfg, cfg};
    fh6::AudioSourceManager mgr(65536);

    auto yt_ptr = std::make_unique<fh6::sources::YouTubeMusicSource>(cfg.youtube_music, fs::path{});
    auto* yt    = yt_ptr.get();
    yt->load_external_queue(
        {"ytsearch1:Track A", "ytsearch1:Track B", "ytsearch1:Track C"},
        {
            fh6::TrackInfo{"Song One", "Artist 1", "", "", 180000, 0},
            fh6::TrackInfo{"Song Two", "Artist 2", "", "", 210000, 0},
            fh6::TrackInfo{"Song Three", "Artist 3", "", "", 240000, 0},
        });
    mgr.register_source(std::move(yt_ptr));
    mgr.register_source(std::make_unique<fh6::sources::SpotifySource>(
        cfg.spotify, cfg.youtube_music, fs::path{}));
    ASSERT_TRUE(mgr.switch_to("youtube_music"));

    auto snap = yt->queue_snapshot();
    ASSERT_EQ(snap.current_index, std::size_t{0});
    ASSERT_EQ(snap.items.size(), std::size_t{3});
    ASSERT_EQ(snap.items[1].title, std::string("Song Two"));
    ASSERT_EQ(snap.items[2].artist, std::string("Artist 3"));

    ASSERT_TRUE(yt->jump_to(2));
    ASSERT_EQ(yt->queue_snapshot().current_index, std::size_t{2});
    ASSERT_TRUE(!yt->jump_to(99));
    ASSERT_EQ(yt->queue_snapshot().current_index, std::size_t{2});

    fh6::fmod_bridge::FMODFns fns{};
    fh6::fmod_bridge::DSPBridge bridge(mgr, fns);
    const uint16_t port = pick_free_port();
    fh6::http::HttpServer srv{mgr, bridge, store, port, {}};

    HttpResp q_resp;
    for (int i = 0; i < 20; ++i) {
        try {
            q_resp = http_request(port, "GET", "/api/source/youtube_music/queue");
            if (q_resp.status == 200) break;
        } catch (...) {
            Sleep(50);
        }
    }
    ASSERT_EQ(q_resp.status, 200);
    auto qj = nlohmann::json::parse(q_resp.body);
    ASSERT_EQ(qj["current_index"].get<std::size_t>(), std::size_t{2});
    ASSERT_EQ(qj["items"].size(), std::size_t{3});
    ASSERT_EQ(qj["items"][0]["title"].get<std::string>(), std::string("Song One"));

    auto jmp_ok = http_request(port, "POST", "/api/source/youtube_music/jump", R"({"index":1})");
    ASSERT_EQ(jmp_ok.status, 200);
    auto qj2 = nlohmann::json::parse(http_request(port, "GET", "/api/source/youtube_music/queue").body);
    ASSERT_EQ(qj2["current_index"].get<std::size_t>(), std::size_t{1});

    ASSERT_EQ(http_request(port, "POST", "/api/source/youtube_music/jump", R"({"index":99})").status, 400);
    ASSERT_EQ(http_request(port, "POST", "/api/source/youtube_music/jump", R"({"index":-1})").status, 400);

    auto sp_q = http_request(port, "GET", "/api/source/spotify/queue");
    ASSERT_EQ(sp_q.status, 200);
    auto spj = nlohmann::json::parse(sp_q.body);
    ASSERT_EQ(spj["items"].size(), std::size_t{0});
    ASSERT_EQ(http_request(port, "POST", "/api/source/spotify/jump", R"({"index":0})").status, 400);

    // youtube_music/cast rejects empty url with 400 and persists default_playlist on valid url
    ASSERT_EQ(http_request(port, "POST", "/api/source/youtube_music/cast", R"({"url":""})").status, 400);
    const std::string yt_pl = "https://music.youtube.com/playlist?list=PLtest123";
    auto yt_cast = http_request(
        port, "POST", "/api/source/youtube_music/cast",
        std::string(R"({"url":")") + yt_pl + "\"}");
    ASSERT_EQ(yt_cast.status, 200);
    auto cfg_after = nlohmann::json::parse(http_request(port, "GET", "/api/config").body);
    ASSERT_EQ(cfg_after["youtube_music"]["default_playlist"].get<std::string>(), yt_pl);

    fs::remove(tmp_cfg, ec);
}

void test_config_toml_escaping_control_chars() {
    namespace fs = std::filesystem;
    const fs::path tmp = fs::temp_directory_path() / "kurowave_ctrl_escape_test.toml";
    std::error_code ec;
    fs::remove(tmp, ec);

    fh6::Config cfg;
    cfg.general.ring_buffer_mb = 16;
    cfg.saved_playlists = {
        {"Line1\nLine2\t\"Quote\" 'Single' \\Slash", "spotify",
         "https://open.spotify.com/playlist/test\r\n123"},
    };
    fh6::save_config(tmp, cfg);

    auto loaded = fh6::load_config(tmp);
    fs::remove(tmp, ec);
    ASSERT_EQ(loaded.general.ring_buffer_mb, uint32_t{16});
    ASSERT_EQ(loaded.saved_playlists.size(), std::size_t{1});
    ASSERT_EQ(loaded.saved_playlists[0].name, cfg.saved_playlists[0].name);
    ASSERT_EQ(loaded.saved_playlists[0].url, cfg.saved_playlists[0].url);
}

void test_youtube_flat_playlist_parser() {
    const auto [urls, metas] = fh6::sources::parse_flat_playlist_lines(
        "abc12345678\tNight Drive\tSynth Artist\t215.5\n"
        "xyz98765432\tSecond Song\tNA\tNA\n"
        "bareid12345\n"
        "NA\tIgnored\tNobody\t10\n");
    ASSERT_EQ(urls.size(), std::size_t{3});
    ASSERT_EQ(metas.size(), std::size_t{3});
    ASSERT_EQ(urls[0], std::string("https://www.youtube.com/watch?v=abc12345678"));
    ASSERT_EQ(metas[0].title, std::string("Night Drive"));
    ASSERT_EQ(metas[0].artist, std::string("Synth Artist"));
    ASSERT_EQ(metas[0].duration_ms, std::uint64_t{215500});
    ASSERT_EQ(metas[1].title, std::string("Second Song"));
    ASSERT_TRUE(metas[1].artist.empty());
    ASSERT_EQ(metas[1].duration_ms, std::uint64_t{0});
    ASSERT_EQ(urls[2], std::string("https://www.youtube.com/watch?v=bareid12345"));
    ASSERT_TRUE(metas[2].title.empty());
}

} // namespace

int main() {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    run_test("RingBuffer wrap-around, hold, and drain", test_ring_buffer_wrap_and_drain);
    run_test("PlaybackDSP loudness correction and 5-band EQ", test_playback_dsp_eq_and_loudness);
    run_test("MetadataInjector SSO and VirtualAlloc heap swap", test_metadata_injector_sso_and_heap);
    run_test("Config TOML round-trip and ConfigStore patch", test_config_roundtrip_and_store);
    run_test("DSPBridge PCM callback, gain scaling, and silence mode", test_dsp_bridge_pcm_and_gain);
    run_test("DSPBridge applies live EQ directly without RingBuffer lag", test_dsp_bridge_live_eq_response);
    run_test("HttpServer live UI serving, API clamping, and SSE", test_http_server_and_ui_contract);
    run_test("LocalFileSource real WAV decoding, EQ, and RingBuffer pump", test_local_file_source_wav_decode);
    run_test("PEImage parser and SigScanner safe negative lookups", test_pe_image_and_sig_scanner);
    run_test("RadioInstance selector prefers live fallback track", test_radio_instance_selector_prefers_live_fallback);
    run_test("Log ring buffer keeps bounded recent lines", test_log_recent_lines);
    run_test("YouTube/Spotify queue snapshot, jump_to, and HTTP API", test_youtube_queue_snapshot_and_jump_and_http);
    run_test("Config TOML escaping handles newlines, quotes, and backslashes", test_config_toml_escaping_control_chars);
    run_test("YouTube flat-playlist parser extracts track title, artist, and duration", test_youtube_flat_playlist_parser);

    WSACleanup();
    std::cout << "\nSummary: " << g_passed << " passed, " << g_failed << " failed.\n";
    return g_failed == 0 ? 0 : 1;
}
