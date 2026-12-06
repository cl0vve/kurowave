// KuroWave C++20 unit & HTTP integration test suite.
// Uses real implementations (RingBuffer, EqualizerStage, Config/ConfigStore,
// AudioSourceManager, MetadataInjector, DSPBridge, HttpServer) on localhost.

#include "fh6/audio_source.hpp"
#include "fh6/audio_source_manager.hpp"
#include "fh6/config.hpp"
#include "fh6/config_store.hpp"
#include "fh6/fmod/dsp_bridge.hpp"
#include "fh6/fmod/metadata_injector.hpp"
#include "fh6/http/http_server.hpp"
#include "fh6/playback_dsp.hpp"
#include "fh6/ring_buffer.hpp"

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
        const float s       = std::sin(2.0f * 3.14159265f * 60.0f * static_cast<float>(i) / 48000.0f);
        const int16_t v     = static_cast<int16_t>(s * 12000.0f);
        pcm[2 * i + 0]      = v;
        pcm[2 * i + 1]      = v;
    }

    auto bypass = pcm;
    eq.set_options(false, {6.0f, 0.0f, 0.0f, 0.0f, 0.0f}, 48000.0f);
    eq.process(bypass.data(), 256);
    ASSERT_TRUE(bypass == pcm);

    auto boosted = pcm;
    eq.set_options(true, {6.0f, 0.0f, 0.0f, 0.0f, 0.0f}, 48000.0f);
    eq.process(boosted.data(), 256);
    ASSERT_TRUE(boosted != pcm);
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
    fh6::save_config(tmp, def);

    auto loaded = fh6::load_config(tmp);
    ASSERT_EQ(loaded.general.ring_buffer_mb, uint32_t{8});
    ASSERT_EQ(loaded.spotify.enabled, true);
    ASSERT_EQ(loaded.spotify.default_playlist, def.spotify.default_playlist);
    ASSERT_TRUE(std::fabs(loaded.audio.output_gain - 0.45f) < 1e-4f);
    ASSERT_EQ(loaded.playback.equalizer_enabled, true);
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

    // Transport next increments FakeAudioSource track
    auto next_r = http_request(port, "POST", "/api/source/spotify/next");
    ASSERT_EQ(next_r.status, 200);
    sj = nlohmann::json::parse(http_request(port, "GET", "/api/state").body);
    ASSERT_EQ(sj["track"]["title"].get<std::string>(), std::string("Test Track 2"));

    // Options clamps output_gain to [0, 1]
    auto opt_r = http_request(port, "POST", "/api/options", R"({"output_gain": 2.5})");
    ASSERT_EQ(opt_r.status, 200);
    ASSERT_TRUE(std::fabs(bridge.gain() - 1.0f) < 1e-5f);

    // PUT /api/config clamps EQ bands to [-6, +6] and ignores invalid race_start_playback
    auto put_r = http_request(
        port, "PUT", "/api/config",
        R"({"playback":{"equalizer_enabled":true,"equalizer_bands":[12.0,-15.0,0,1.5,3],"race_start_playback":"bogus"}})");
    ASSERT_EQ(put_r.status, 200);
    auto cj = nlohmann::json::parse(put_r.body);
    ASSERT_TRUE(std::fabs(cj["playback"]["equalizer_bands"][0].get<float>() - 6.0f) < 1e-4f);
    ASSERT_TRUE(std::fabs(cj["playback"]["equalizer_bands"][1].get<float>() + 6.0f) < 1e-4f);
    ASSERT_EQ(cj["playback"]["race_start_playback"].get<std::string>(), std::string("ignore"));

    // Switch to unknown source returns 404
    auto bad_sw = http_request(port, "POST", "/api/source/switch", R"({"source":"nonexistent"})");
    ASSERT_EQ(bad_sw.status, 404);

    // SSE snapshot endpoint returns text/event-stream
    auto sse = http_request(port, "GET", "/api/events");
    ASSERT_EQ(sse.status, 200);
    ASSERT_TRUE(sse.headers.find("text/event-stream") != std::string::npos);
    ASSERT_TRUE(sse.body.find("data: ") != std::string::npos);

    fs::remove(tmp_cfg, ec);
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
    run_test("HttpServer live UI serving, API clamping, and SSE", test_http_server_and_ui_contract);

    WSACleanup();
    std::cout << "\nSummary: " << g_passed << " passed, " << g_failed << " failed.\n";
    return g_failed == 0 ? 0 : 1;
}
