#include "fh6/http/http_server.hpp"
#include "fh6/audio_source_manager.hpp"
#include "fh6/config_store.hpp"
#include "fh6/fmod/dsp_bridge.hpp"
#include "fh6/log.hpp"
#include "fh6/sources/local_file_source.hpp"
#include "fh6/sources/youtube_music_source.hpp"
#include "fh6/sources/jellyfin_source.hpp"
#include "fh6/sources/spotify_source.hpp"

#include <nlohmann/json.hpp>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>

namespace fh6::http {

using json = nlohmann::json;

namespace {

constexpr const char* state_string(PlaybackState s) noexcept {
    switch (s) {
        case PlaybackState::stopped:   return "stopped";
        case PlaybackState::playing:   return "playing";
        case PlaybackState::paused:    return "paused";
        case PlaybackState::buffering: return "buffering";
    }
    return "unknown";
}
constexpr const char* auth_string(AuthState s) noexcept {
    switch (s) {
        case AuthState::none_required:  return "none_required";
        case AuthState::authenticated:  return "authenticated";
        case AuthState::needs_auth:     return "needs_auth";
        case AuthState::error:          return "error";
    }
    return "unknown";
}
constexpr const char* mode_string(fmod_bridge::DSPMode m) noexcept {
    switch (m) {
        case fmod_bridge::DSPMode::off:         return "off";
        case fmod_bridge::DSPMode::passthrough: return "passthrough";
        case fmod_bridge::DSPMode::silence:     return "silence";
        case fmod_bridge::DSPMode::pcm:         return "pcm";
    }
    return "unknown";
}

// Force UTF-8 so non-ASCII paths (music_dir, cookies_path...) survive the
// JSON round-trip on Windows regardless of the active code page.
std::string path_s(const std::filesystem::path& p) {
    if (p.empty()) return {};
    auto u8 = p.u8string();
    return std::string{u8.begin(), u8.end()};
}

struct ToolStatus {
    bool ok = false;
    std::string resolved;
};

ToolStatus probe_tool(const std::filesystem::path& configured, const wchar_t* default_name) {
    std::error_code ec;
    auto search_on_path = [](const wchar_t* name) -> ToolStatus {
        wchar_t buf[MAX_PATH]{};
        DWORD n = SearchPathW(nullptr, name, L".exe", MAX_PATH, buf, nullptr);
        if (n > 0 && n < MAX_PATH) {
            return {true, path_s(std::filesystem::path{buf})};
        }
        return {false, {}};
    };
    if (!configured.empty()) {
        if (std::filesystem::is_regular_file(configured, ec)) {
            return {true, path_s(configured)};
        }
        if (!configured.has_parent_path()) {
            if (auto s = search_on_path(configured.c_str()); s.ok) return s;
        }
        return {false, path_s(configured)};
    }
    return search_on_path(default_name);
}

json queue_to_json(const sources::QueueSnapshot& snap) {
    json items = json::array();
    for (const auto& it : snap.items) {
        items.push_back(json{
            {"index", it.index},
            {"title", it.title},
            {"artist", it.artist},
            {"duration_ms", it.duration_ms},
        });
    }
    return json{
        {"current_index", snap.current_index},
        {"items", std::move(items)},
    };
}

json track_to_json(const TrackInfo& t) {
    return json{
        {"title", t.title},
        {"artist", t.artist},
        {"album", t.album},
        {"artwork_url", t.artwork_url},
        {"duration_ms", t.duration_ms},
        {"position_ms", t.position_ms},
    };
}

json source_to_json(IAudioSource* s) {
    auto c = s->capabilities();
    json j{
        {"name", std::string{s->name()}},
        {"display_name", std::string{s->display_name()}},
        {"playback_state", state_string(s->playback_state())},
        {"auth_state", auth_string(s->auth_state())},
        {"auth_instructions", s->auth_instructions()},
        {"capabilities",
         json{
             {"seek", c.seek},
             {"previous", c.previous},
             {"queue", c.queue},
         }},
        {"details", json::object()},
    };
    if (auto* lf = dynamic_cast<sources::LocalFileSource*>(s))
        j["details"]["track_count"] = lf->track_count();
    if (auto* yt = dynamic_cast<sources::YouTubeMusicSource*>(s))
        j["details"]["shuffle"] = yt->shuffle();
    if (auto* sp = dynamic_cast<sources::SpotifySource*>(s))
        j["details"]["shuffle"] = sp->shuffle();
    return j;
}

json config_to_json(const Config& c) {
    json saved = json::array();
    for (const auto& sp : c.saved_playlists) {
        saved.push_back(json{
            {"name", sp.name},
            {"source", sp.source},
            {"url", sp.url},
        });
    }
    return json{
        {"general",
         json{
             {"port", c.general.port},
             {"ring_buffer_mb", c.general.ring_buffer_mb},
             {"default_source", c.general.default_source},
             {"fallback_source", c.general.fallback_source},
             {"ffmpeg_path", path_s(c.general.ffmpeg_path)},
         }},
        {"local_files",
         json{
             {"enabled", c.local_files.enabled},
             {"music_dir", path_s(c.local_files.music_dir)},
             {"recursive", c.local_files.recursive},
             {"shuffle", c.local_files.shuffle},
             {"supported_formats", c.local_files.supported_formats},
         }},
        {"youtube_music",
         json{
             {"enabled", c.youtube_music.enabled},
             {"cookies_path", path_s(c.youtube_music.cookies_path)},
             {"yt_dlp_path", path_s(c.youtube_music.yt_dlp_path)},
             {"default_playlist", c.youtube_music.default_playlist},
             {"shuffle", c.youtube_music.shuffle},
         }},
        {"jellyfin",
         json{
             {"enabled", c.jellyfin.enabled},
             {"server_url", c.jellyfin.server_url},
             {"api_key", c.jellyfin.api_key},
             {"user_id", c.jellyfin.user_id},
             {"default_playlist", c.jellyfin.default_playlist},
             {"use_favorites", c.jellyfin.use_favorites},
             {"shuffle", c.jellyfin.shuffle},
         }},
        {"spotify",
         json{
             {"enabled", c.spotify.enabled},
             {"default_playlist", c.spotify.default_playlist},
             {"shuffle", c.spotify.shuffle},
         }},
        {"audio",
         json{
             {"output_gain", c.audio.output_gain},
         }},
        {"playback",
         json{
             {"race_start_playback", c.playback.race_start_playback},
             {"quick_station_skip", c.playback.quick_station_skip},
             {"volume_normalization", c.playback.volume_normalization},
             {"equalizer_enabled", c.playback.equalizer_enabled},
             {"equalizer_bands", c.playback.equalizer_bands},
             {"force_stereo_audio", c.playback.force_stereo_audio},
             {"prebuffer_next_track", c.playback.prebuffer_next_track},
             {"show_track_notification", c.playback.show_track_notification},
             {"media_hotkeys", c.playback.media_hotkeys},
         }},
        {"saved_playlists", std::move(saved)},
    };
}

std::string sanitize_single_line(std::string s) {
    for (char& ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == 0x7F) ch = ' ';
    }
    const auto first = s.find_first_not_of(' ');
    if (first == std::string::npos) return {};
    const auto last = s.find_last_not_of(' ');
    return s.substr(first, last - first + 1);
}

template <class T> T pull(const json& tbl, const char* k, T fallback) {
    if (auto it = tbl.find(k); it != tbl.end() && !it->is_null()) {
        try { return it->get<T>(); } catch (...) {}
    }
    return fallback;
}
std::filesystem::path pull_path(const json& tbl, const char* k,
                                const std::filesystem::path& fallback) {
    auto s = pull<std::string>(tbl, k, path_s(fallback));
    return s.empty() ? std::filesystem::path{} : std::filesystem::path{s};
}

// Deep-merge a partial JSON patch into Config. Absent keys keep their value.
void apply_patch(Config& c, const json& j) {
    if (auto it = j.find("general"); it != j.end()) {
        c.general.port            = pull(*it, "port", c.general.port);
        c.general.ring_buffer_mb  = pull(*it, "ring_buffer_mb", c.general.ring_buffer_mb);
        c.general.default_source  = pull(*it, "default_source", c.general.default_source);
        c.general.fallback_source = pull(*it, "fallback_source", c.general.fallback_source);
        c.general.ffmpeg_path     = pull_path(*it, "ffmpeg_path", c.general.ffmpeg_path);
    }
    if (auto it = j.find("local_files"); it != j.end()) {
        c.local_files.enabled   = pull(*it, "enabled", c.local_files.enabled);
        c.local_files.music_dir = pull_path(*it, "music_dir", c.local_files.music_dir);
        c.local_files.recursive = pull(*it, "recursive", c.local_files.recursive);
        c.local_files.shuffle   = pull(*it, "shuffle", c.local_files.shuffle);
        if (auto fmts = it->find("supported_formats"); fmts != it->end() && fmts->is_array())
            c.local_files.supported_formats = fmts->get<std::vector<std::string>>();
    }
    if (auto it = j.find("youtube_music"); it != j.end()) {
        c.youtube_music.enabled      = pull(*it, "enabled", c.youtube_music.enabled);
        c.youtube_music.cookies_path = pull_path(*it, "cookies_path", c.youtube_music.cookies_path);
        c.youtube_music.yt_dlp_path  = pull_path(*it, "yt_dlp_path", c.youtube_music.yt_dlp_path);
        c.youtube_music.default_playlist =
            pull(*it, "default_playlist", c.youtube_music.default_playlist);
        c.youtube_music.shuffle = pull(*it, "shuffle", c.youtube_music.shuffle);
    }
    if (auto it = j.find("jellyfin"); it != j.end()) {
        c.jellyfin.enabled          = pull(*it, "enabled", c.jellyfin.enabled);
        c.jellyfin.server_url       = pull(*it, "server_url", c.jellyfin.server_url);
        c.jellyfin.api_key          = pull(*it, "api_key", c.jellyfin.api_key);
        c.jellyfin.user_id          = pull(*it, "user_id", c.jellyfin.user_id);
        c.jellyfin.default_playlist = pull(*it, "default_playlist", c.jellyfin.default_playlist);
        c.jellyfin.use_favorites    = pull(*it, "use_favorites", c.jellyfin.use_favorites);
        c.jellyfin.shuffle          = pull(*it, "shuffle", c.jellyfin.shuffle);
    }
    if (auto it = j.find("spotify"); it != j.end()) {
        c.spotify.enabled          = pull(*it, "enabled", c.spotify.enabled);
        c.spotify.default_playlist = pull(*it, "default_playlist", c.spotify.default_playlist);
        c.spotify.shuffle          = pull(*it, "shuffle", c.spotify.shuffle);
    }
    if (auto it = j.find("audio"); it != j.end()) {
        c.audio.output_gain = pull(*it, "output_gain", c.audio.output_gain);
    }
    if (auto it = j.find("playback"); it != j.end()) {
        auto rs = pull<std::string>(*it, "race_start_playback", c.playback.race_start_playback);
        if (rs == "next" || rs == "restart" || rs == "ignore")
            c.playback.race_start_playback = std::move(rs);
        c.playback.quick_station_skip =
            pull(*it, "quick_station_skip", c.playback.quick_station_skip);
        c.playback.volume_normalization =
            pull(*it, "volume_normalization", c.playback.volume_normalization);
        c.playback.force_stereo_audio =
            pull(*it, "force_stereo_audio", c.playback.force_stereo_audio);
        c.playback.prebuffer_next_track =
            pull(*it, "prebuffer_next_track", c.playback.prebuffer_next_track);
        c.playback.show_track_notification =
            pull(*it, "show_track_notification", c.playback.show_track_notification);
        c.playback.media_hotkeys =
            pull(*it, "media_hotkeys", c.playback.media_hotkeys);
        c.playback.equalizer_enabled =
            pull(*it, "equalizer_enabled", c.playback.equalizer_enabled);
        if (auto bands = it->find("equalizer_bands");
            bands != it->end() && bands->is_array()) {
            for (std::size_t i = 0; i < c.playback.equalizer_bands.size() && i < bands->size();
                 ++i) {
                float b = (*bands)[i].get<float>();
                if (b < -12.f) b = -12.f;
                if (b > 12.f)  b =  12.f;
                c.playback.equalizer_bands[i] = b;
            }
        }
    }
    if (auto it = j.find("saved_playlists"); it != j.end() && it->is_array()) {
        std::vector<SavedPlaylist> next_list;
        next_list.reserve(it->size());
        for (const auto& entry : *it) {
            if (!entry.is_object()) continue;
            SavedPlaylist item;
            item.name   = sanitize_single_line(pull<std::string>(entry, "name", ""));
            item.source = pull<std::string>(entry, "source", "");
            item.url    = sanitize_single_line(pull<std::string>(entry, "url", ""));
            if (!item.name.empty() && !item.url.empty() &&
                (item.source == "spotify" || item.source == "youtube_music" ||
                 item.source == "jellyfin")) {
                next_list.push_back(std::move(item));
            }
        }
        c.saved_playlists = std::move(next_list);
    }
}

struct Request {
    std::string method;
    std::string path;
    std::string body;
};

constexpr std::string_view status_text(int code) noexcept {
    switch (code) {
        case 200: return "OK";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 502: return "Bad Gateway";
        default:  return "Internal Server Error";
    }
}

constexpr std::string_view mime_for(std::string_view path) noexcept {
    auto ends = [&](std::string_view ext) {
        return path.size() >= ext.size() &&
               path.compare(path.size() - ext.size(), ext.size(), ext) == 0;
    };
    if (ends(".html")) return "text/html";
    if (ends(".css"))  return "text/css";
    if (ends(".js"))   return "application/javascript";
    if (ends(".svg"))  return "image/svg+xml";
    if (ends(".png"))  return "image/png";
    if (ends(".json")) return "application/json";
    return "text/plain";
}

size_t header_size_t(std::string_view headers, std::string_view name_lower) {
    for (size_t i = 0; i + name_lower.size() < headers.size(); ++i) {
        bool match = true;
        for (size_t k = 0; k < name_lower.size(); ++k)
            if (static_cast<char>(std::tolower(static_cast<unsigned char>(headers[i + k])))
                != name_lower[k]) { match = false; break; }
        if (!match) continue;
        size_t p = i + name_lower.size();
        while (p < headers.size() && (headers[p] == ':' || headers[p] == ' ' || headers[p] == '\t')) ++p;
        size_t v = 0;
        while (p < headers.size() && std::isdigit(static_cast<unsigned char>(headers[p])))
            v = v * 10 + static_cast<size_t>(headers[p++] - '0');
        return v;
    }
    return 0;
}

bool read_request(SOCKET client, Request& req) {
    std::string raw;
    raw.reserve(1024);
    std::array<char, 4096> buf{};

    size_t header_end = std::string::npos;
    while (header_end == std::string::npos) {
        int r = recv(client, buf.data(), static_cast<int>(buf.size()), 0);
        if (r <= 0) return false;
        raw.append(buf.data(), static_cast<size_t>(r));
        header_end = raw.find("\r\n\r\n");
        if (raw.size() > 64 * 1024) return false; // header bomb guard
    }

    std::istringstream first{raw.substr(0, raw.find("\r\n"))};
    if (!(first >> req.method >> req.path)) return false;

    const std::string_view headers{raw.data(), header_end};
    const size_t content_length = header_size_t(headers, "content-length");

    req.body.assign(raw, header_end + 4, std::string::npos);
    while (req.body.size() < content_length) {
        const size_t need = std::min<size_t>(buf.size(), content_length - req.body.size());
        int r = recv(client, buf.data(), static_cast<int>(need), 0);
        if (r <= 0) break;
        req.body.append(buf.data(), static_cast<size_t>(r));
    }
    return true;
}

void send_all(SOCKET client, std::string_view data) {
    while (!data.empty()) {
        int n = send(client, data.data(), static_cast<int>(data.size()), 0);
        if (n <= 0) return;
        data.remove_prefix(static_cast<size_t>(n));
    }
}

void send_response(SOCKET client, int code, std::string_view body,
                   std::string_view content_type = "application/json") {
    std::ostringstream resp;
    resp << "HTTP/1.1 " << code << ' ' << status_text(code) << "\r\n"
         << "Content-Type: " << content_type << "\r\n"
         << "Content-Length: " << body.size() << "\r\n"
         << "Access-Control-Allow-Origin: *\r\n"
         << "Access-Control-Allow-Methods: GET, POST, PUT, OPTIONS\r\n"
         << "Access-Control-Allow-Headers: Content-Type\r\n"
         << "Connection: close\r\n\r\n";
    auto headers = resp.str();
    send_all(client, headers);
    send_all(client, body);
}

bool serve_file(SOCKET client, const std::filesystem::path& file) {
    std::ifstream f{file, std::ios::binary};
    if (!f) return false;
    std::ostringstream buf;
    buf << f.rdbuf();
    send_response(client, 200, buf.str(), mime_for(file.string()));
    return true;
}

std::string detect_lan_ipv4() {
    auto is_usable = [](const char* ip) {
        if (!ip || !*ip) return false;
        std::string_view sv{ip};
        return sv != "0.0.0.0" && !sv.starts_with("127.");
    };

    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s != INVALID_SOCKET) {
        sockaddr_in remote{};
        remote.sin_family = AF_INET;
        remote.sin_port   = htons(80);
        inet_pton(AF_INET, "8.8.8.8", &remote.sin_addr);
        if (connect(s, reinterpret_cast<const sockaddr*>(&remote), sizeof(remote)) == 0) {
            sockaddr_in local{};
            int len = sizeof(local);
            if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
                char buf[INET_ADDRSTRLEN]{};
                if (inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf)) && is_usable(buf)) {
                    closesocket(s);
                    return std::string{buf};
                }
            }
        }
        closesocket(s);
    }

    char host[256]{};
    if (gethostname(host, sizeof(host)) == 0) {
        addrinfo hints{};
        hints.ai_family = AF_INET;
        addrinfo* res   = nullptr;
        if (getaddrinfo(host, nullptr, &hints, &res) == 0 && res) {
            for (addrinfo* p = res; p; p = p->ai_next) {
                if (p->ai_family != AF_INET) continue;
                auto* sin = reinterpret_cast<sockaddr_in*>(p->ai_addr);
                char buf[INET_ADDRSTRLEN]{};
                if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf)) && is_usable(buf)) {
                    freeaddrinfo(res);
                    return std::string{buf};
                }
            }
            freeaddrinfo(res);
        }
    }
    return {};
}

} // namespace

struct HttpServer::Impl {
    AudioSourceManager& mgr;
    fmod_bridge::DSPBridge& bridge;
    ConfigStore& store;
    std::filesystem::path ui_dist;
    mutable std::mutex net_mu;
    uint16_t bound_port = 0;
    std::string lan_ip;
    std::atomic<bool> stopping{false};
    SOCKET srv_sock = INVALID_SOCKET;
    std::thread thr;

    Impl(AudioSourceManager& m, fmod_bridge::DSPBridge& b, ConfigStore& s, uint16_t port,
         std::filesystem::path dist)
        : mgr{m}, bridge{b}, store{s}, ui_dist{std::move(dist)}, bound_port{port} {
        thr = std::thread{[this, port] { run(port); }};
    }
    ~Impl() {
        stopping.store(true, std::memory_order_release);
        if (srv_sock != INVALID_SOCKET) closesocket(srv_sock);
        if (thr.joinable()) thr.join();
    }

    json build_state() const {
        auto* a      = mgr.active();
        json sources = json::array();
        for (auto* s : mgr.sources_snapshot()) sources.push_back(source_to_json(s));
        uint16_t net_port = 0;
        std::string net_ip;
        {
            std::lock_guard lock{net_mu};
            net_port = bound_port;
            net_ip   = lan_ip;
        }
        const std::string display_ip = net_ip.empty() ? "127.0.0.1" : net_ip;
        const std::string lan_url    = "http://" + display_ip + ":" + std::to_string(net_port);
        return json{
            {"game", json{{"attached", true}, {"injector_ready", true}}},
            {"network",
             json{
                 {"port", net_port},
                 {"lan_ip", net_ip},
                 {"lan_url", lan_url},
             }},
            {"audio",
             json{
                 {"active", bridge.mode() == fmod_bridge::DSPMode::pcm},
                 {"native_dsp_mode", mode_string(bridge.mode())},
                 {"output_gain", bridge.gain()},
                 {"underruns", bridge.underruns()},
                 {"calls", bridge.call_count()},
                 {"buffer_len", bridge.last_buffer_len()},
                 {"out_channels", bridge.last_out_channels()},
                 {"ring_avail", mgr.ring().readable()},
                 {"ring_capacity", mgr.ring().capacity()},
             }},
            {"sources",
             {
                 {"active", a ? std::string{a->name()} : ""},
                 {"available", std::move(sources)},
             }},
            {"track", a ? track_to_json(a->current_track()) : json::object()},
            {"errors", json::array()},
        };
    }

    IAudioSource* find(std::string_view name) const {
        for (auto* s : mgr.sources_snapshot())
            if (s->name() == name) return s;
        return nullptr;
    }
    template <class T> T* find_typed(std::string_view name) const {
        return dynamic_cast<T*>(find(name));
    }

    void run(uint16_t port) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            log::error("[http] WSAStartup failed");
            return;
        }

        srv_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (srv_sock == INVALID_SOCKET) {
            log::error("[http] socket() failed");
            WSACleanup();
            return;
        }
        // Winsock sockets are inheritable by default. The audio sources spawn
        // helper processes (yt-dlp / ffmpeg / deno) with bInheritHandles=TRUE,
        // which would duplicate this listening socket into them -- a lingering
        // helper then keeps port 8420 open after the game exits. Mark it
        // non-inheritable so the port is released the instant FH6 closes.
        SetHandleInformation(reinterpret_cast<HANDLE>(srv_sock), HANDLE_FLAG_INHERIT, 0);
        // SO_EXCLUSIVEADDRUSE (not SO_REUSEADDR): on Windows, SO_REUSEADDR lets
        // a second socket bind the SAME port. That let the desktop app's
        // WebView2 stack end up sharing port 8420 with this server, so inbound
        // connections split between the two and the dashboard answered only
        // intermittently. Exclusive use guarantees this server is the one and
        // only owner of the port.
        BOOL yes = TRUE;
        setsockopt(srv_sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                   reinterpret_cast<const char*>(&yes), sizeof(yes));

        sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);

        uint16_t bound = port;
        addr.sin_port  = htons(bound);
        // Bind the configured port and *only* that port. The dashboard, the
        // desktop app and any browser bookmark all target it, so silently
        // moving to a different port (the old port+1 fallback) just made the
        // site unreachable while the log claimed success. If the port is still
        // momentarily held by a previous instance that's shutting down, retry
        // briefly; otherwise fail loudly rather than hide on a phantom port.
        bool bound_ok = false;
        for (int attempt = 0; attempt < 20; ++attempt) {
            if (bind(srv_sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
                bound_ok = true;
                break;
            }
            log::warn("[http] port {} busy (attempt {}/20) -- retrying in 250ms", port, attempt + 1);
            Sleep(250);
        }
        if (!bound_ok) {
            log::error("[http] could not bind port {} after retries -- another instance "
                       "or a stale process is still holding it", port);
            closesocket(srv_sock);
            srv_sock = INVALID_SOCKET;
            WSACleanup();
            return;
        }

        if (listen(srv_sock, 16) != 0) {
            log::error("[http] listen() failed");
            closesocket(srv_sock);
            srv_sock = INVALID_SOCKET;
            WSACleanup();
            return;
        }
        const std::string detected = detect_lan_ipv4();
        {
            std::lock_guard lock{net_mu};
            bound_port = bound;
            lan_ip     = detected;
        }
        if (!detected.empty()) {
            log::info("[http] listening on http://0.0.0.0:{} (phone remote: http://{}:{})",
                      bound, detected, bound);
        } else {
            log::info("[http] listening on http://0.0.0.0:{} (LAN-reachable)", bound);
        }

        while (!stopping.load(std::memory_order_acquire)) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(srv_sock, &rfds);
            timeval tv{0, 200'000};
            if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) continue;

            SOCKET client = accept(srv_sock, nullptr, nullptr);
            if (client == INVALID_SOCKET) continue;
            // Same inheritance guard for accepted connections (a request that
            // triggers a helper spawn must not leak the client socket either).
            SetHandleInformation(reinterpret_cast<HANDLE>(client), HANDLE_FLAG_INHERIT, 0);
            handle(client);
            closesocket(client);
        }

        WSACleanup();
    }

    void handle(SOCKET client) {
        Request req;
        if (!read_request(client, req)) return;

        auto ok = [&](const json& j = json::object()) {
            std::string body = j.empty()
                                   ? std::string{R"({"ok":true})"}
                                   : j.dump(-1, ' ', false, json::error_handler_t::replace);
            send_response(client, 200, body);
        };
        auto fail = [&](int code, std::string_view msg) {
            send_response(client, code, json{{"error", std::string{msg}}}.dump());
        };

        try { dispatch(client, req, ok, fail); }
        catch (...) { fail(400, "bad request body"); }
    }

    template <class Ok, class Fail>
    void dispatch(SOCKET client, const Request& req, Ok&& ok, Fail&& fail) {
        const auto& m = req.method;
        const auto& p = req.path;

        if (m == "OPTIONS")                          return send_response(client, 200, "", "text/plain");

        if (m == "GET" && p == "/api/state")         return ok(build_state());
        if (m == "GET" && p == "/api/events")        return send_event_snapshot(client);
        if (m == "GET" && p == "/api/sources")       return ok(build_state()["sources"]);
        if (m == "GET" && p == "/api/config")        return ok(config_to_json(store.snapshot()));
        if (m == "GET" && p == "/api/diagnostics") {
            const auto cfg     = store.snapshot();
            const auto yt_tool = probe_tool(cfg.youtube_music.yt_dlp_path, L"yt-dlp");
            const auto ff_tool = probe_tool(cfg.general.ffmpeg_path, L"ffmpeg");
            const auto dn_tool = probe_tool({}, L"deno");
            auto st            = build_state();
            return ok(json{
                {"tools",
                 json{
                     {"yt_dlp", json{{"ok", yt_tool.ok}, {"path", yt_tool.resolved}}},
                     {"ffmpeg", json{{"ok", ff_tool.ok}, {"path", ff_tool.resolved}}},
                     {"deno",   json{{"ok", dn_tool.ok}, {"path", dn_tool.resolved}}},
                 }},
                {"audio",   std::move(st["audio"])},
                {"network", std::move(st["network"])},
                {"logs",    log::recent_lines(120)},
            });
        }
        if (m == "GET" && p == "/api/source/local_files/playlist") {
            auto* lf = find_typed<sources::LocalFileSource>("local_files");
            return lf ? ok(json{{"tracks", lf->playlist_snapshot()}})
                      : fail(404, "local_files not registered");
        }
        if (m == "GET" && p == "/api/source/youtube_music/queue") {
            auto* yt = find_typed<sources::YouTubeMusicSource>("youtube_music");
            return yt ? ok(queue_to_json(yt->queue_snapshot()))
                      : fail(404, "youtube_music not registered");
        }
        if (m == "GET" && p == "/api/source/spotify/queue") {
            auto* sp = find_typed<sources::SpotifySource>("spotify");
            return sp ? ok(queue_to_json(sp->queue_snapshot()))
                      : fail(404, "spotify not registered");
        }

        if (m == "PUT" && p == "/api/config") {
            auto patch = json::parse(req.body);
            store.patch([&](Config& c) { apply_patch(c, patch); });
            return ok(config_to_json(store.snapshot()));
        }

        if (m == "POST" && p == "/api/config/reload") {
            store.reload();
            return ok(config_to_json(store.snapshot()));
        }
        if (m == "POST" && p == "/api/source/switch") {
            auto src = json::parse(req.body).at("source").get<std::string>();
            if (!mgr.switch_to(src)) return fail(404, "unknown source");
            // Remember the last active source so it is restored on next launch.
            store.patch([&src](Config& c) { c.general.default_source = src; });
            return ok();
        }
        if (m == "POST" && p == "/api/source/youtube_music/cast") {
            auto* yt = find_typed<sources::YouTubeMusicSource>("youtube_music");
            if (!yt) return fail(404, "youtube_music not registered");
            auto url = sanitize_single_line(json::parse(req.body).value("url", std::string{}));
            if (url.empty()) return fail(400, "url required");
            const bool was_active = (mgr.active() == yt);
            yt->set_target(url);
            yt->stop();
            if (was_active) mgr.ring().drain();
            yt->play();
            mgr.switch_to("youtube_music");
            store.patch([&url](Config& c) {
                c.general.default_source         = "youtube_music";
                c.youtube_music.default_playlist = url;
            });
            return ok();
        }
        if (m == "POST" && p == "/api/source/youtube_music/shuffle") {
            auto* yt = find_typed<sources::YouTubeMusicSource>("youtube_music");
            if (!yt) return fail(404, "youtube_music not registered");
            auto shuffle = json::parse(req.body).at("shuffle").get<bool>();
            yt->set_shuffle(shuffle);
            store.patch([shuffle](Config& c) { c.youtube_music.shuffle = shuffle; });
            return ok();
        }
        if (m == "POST" && p == "/api/source/jellyfin/cast") {
            auto* jf = find_typed<sources::JellyfinSource>("jellyfin");
            if (!jf) return fail(404, "jellyfin not registered");
            auto playlist_id = json::parse(req.body).value("playlist_id", std::string{});
            if (playlist_id.empty()) return fail(400, "playlist_id required");
            const bool was_active = (mgr.active() == jf);
            if (!jf->cast(std::move(playlist_id))) return fail(502, "jellyfin fetch failed");
            if (was_active) mgr.ring().drain();
            mgr.switch_to("jellyfin");
            store.patch([](Config& c) { c.general.default_source = "jellyfin"; });
            return ok();
        }
        if (m == "POST" && p == "/api/source/spotify/cast") {
            auto* sp = find_typed<sources::SpotifySource>("spotify");
            if (!sp) return fail(404, "spotify not registered");
            auto url = json::parse(req.body).value("url", std::string{});
            if (url.empty()) return fail(400, "url required");
            const bool was_active = (mgr.active() == sp);
            bool reused_existing  = false;
            if (!sp->cast(url, &reused_existing))
                return fail(502, "could not resolve Spotify link (private/empty?)");
            if (was_active && !reused_existing) mgr.ring().drain();
            mgr.switch_to("spotify");
            store.patch([&url](Config& c) {
                c.general.default_source = "spotify";
                c.spotify.default_playlist = url;
            });
            return ok();
        }
        if (m == "POST" && p == "/api/source/spotify/shuffle") {
            auto* sp = find_typed<sources::SpotifySource>("spotify");
            if (!sp) return fail(404, "spotify not registered");
            auto shuffle = json::parse(req.body).at("shuffle").get<bool>();
            sp->set_shuffle(shuffle);
            store.patch([shuffle](Config& c) { c.spotify.shuffle = shuffle; });
            return ok();
        }
        auto try_jump = [&](auto* src, std::string_view missing_msg) {
            if (!src) return fail(404, missing_msg);
            auto j = json::parse(req.body);
            if (!j.contains("index") || !j.at("index").is_number_integer())
                return fail(400, "index required");
            const auto raw_idx = j.at("index").get<std::int64_t>();
            if (raw_idx < 0 || !src->jump_to(static_cast<std::size_t>(raw_idx)))
                return fail(400, "index out of range");
            if (mgr.active() == src) mgr.ring().drain();
            return ok();
        };
        if (m == "POST" && p == "/api/source/youtube_music/jump")
            return try_jump(find_typed<sources::YouTubeMusicSource>("youtube_music"),
                            "youtube_music not registered");
        if (m == "POST" && p == "/api/source/spotify/jump")
            return try_jump(find_typed<sources::SpotifySource>("spotify"),
                            "spotify not registered");
        if (m == "POST" && p == "/api/source/local_files/rescan") {
            auto* lf = find_typed<sources::LocalFileSource>("local_files");
            if (!lf) return fail(404, "local_files not registered");
            auto j = req.body.empty() ? json::object() : json::parse(req.body);
            if (auto it = j.find("music_dir"); it != j.end()) {
                std::filesystem::path dir = it->get<std::string>();
                bool recursive            = j.value("recursive", true);
                lf->set_directory(dir, recursive);
                store.patch([&](Config& c) {
                    c.local_files.music_dir = dir;
                    c.local_files.recursive = recursive;
                });
            } else {
                auto snap = store.snapshot();
                lf->set_directory(snap.local_files.music_dir, snap.local_files.recursive);
            }
            return ok(json{{"track_count", lf->playlist_snapshot().size()}});
        }
        if (m == "POST" && p == "/api/options") {
            auto j = json::parse(req.body);
            if (auto it = j.find("output_gain"); it != j.end()) {
                float g = std::clamp(it->get<float>(), 0.0f, 1.0f);
                bridge.set_gain(g);
                store.patch([&](Config& c) { c.audio.output_gain = g; });
            }
            return ok();
        }

        // Generic transport: POST /api/source/<name>/{play|pause|stop|next|previous}
        constexpr std::string_view prefix = "/api/source/";
        if (m == "POST" && p.starts_with(prefix)) {
            const std::string_view rest{p.data() + prefix.size(), p.size() - prefix.size()};
            const auto slash = rest.find('/');
            if (slash == std::string_view::npos) return fail(400, "invalid route");
            const std::string_view name{rest.data(), slash};
            const std::string_view act {rest.data() + slash + 1, rest.size() - slash - 1};
            auto* s = find(name);
            if (!s) return fail(404, "unknown source");
            const bool is_active = (s == mgr.active());
            if      (act == "play")     s->play();
            else if (act == "pause")    s->pause();
            else if (act == "stop")     { s->stop();     if (is_active) mgr.ring().drain(); }
            else if (act == "next")     { s->next();     if (is_active) mgr.ring().drain(); }
            else if (act == "previous") { s->previous(); if (is_active) mgr.ring().drain(); }
            else return fail(404, "unknown action");
            return ok();
        }

        // SPA static-file fallback.
        if (m == "GET" && !ui_dist.empty()) {
            const std::string rel = (p == "/") ? "index.html" : p.substr(1);
            if (rel.find("..") == std::string::npos && rel.find('\\') == std::string::npos) {
                std::error_code ec;
                const auto base   = std::filesystem::weakly_canonical(ui_dist, ec);
                const auto target = std::filesystem::weakly_canonical(ui_dist / rel, ec);
                if (!ec && target != base) {
                    const auto rel_path = target.lexically_relative(base).generic_string();
                    if (!rel_path.empty() && rel_path.rfind("..", 0) != 0 &&
                        serve_file(client, target)) {
                        return;
                    }
                }
            }
            if (p.find('.') == std::string::npos && rel.find("..") == std::string::npos &&
                serve_file(client, ui_dist / "index.html")) {
                return;
            }
        }
        fail(404, "not found");
    }

    void send_event_snapshot(SOCKET client) {
        auto body = build_state().dump(-1, ' ', false, json::error_handler_t::replace);
        std::string evt;
        evt.reserve(body.size() + 256);
        evt.append("HTTP/1.1 200 OK\r\n"
                   "Content-Type: text/event-stream\r\n"
                   "Cache-Control: no-store\r\n"
                   "Access-Control-Allow-Origin: *\r\n"
                   "Connection: close\r\n\r\n"
                   "retry: 1000\ndata: ");
        evt.append(body);
        evt.append("\n\n");
        send_all(client, evt);
    }
};

HttpServer::HttpServer(AudioSourceManager& mgr, fmod_bridge::DSPBridge& bridge, ConfigStore& cfg,
                       uint16_t port, std::filesystem::path ui_dist)
    : impl_{std::make_unique<Impl>(mgr, bridge, cfg, port, std::move(ui_dist))} {}

HttpServer::~HttpServer() = default;

} // namespace fh6::http
