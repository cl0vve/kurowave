#include "fh6/config.hpp"
#include "fh6/log.hpp"

#include <toml.hpp>

#include <algorithm>
#include <fstream>
#include <span>
#include <system_error>

namespace fh6 {

namespace {

template <class T> T pick(const toml::value& tbl, const char* key, T fallback) {
    try {
        if (!tbl.contains(key)) return fallback;
        if constexpr (std::is_same_v<T, double>) {
            const auto& val = tbl.at(key);
            if (val.is_floating()) return val.as_floating();
            if (val.is_integer()) return static_cast<double>(val.as_integer());
            return fallback;
        } else {
            return toml::find<T>(tbl, key);
        }
    } catch (...) {
        return fallback;
    }
}

std::filesystem::path pick_path(const toml::value& tbl, const char* key) {
    auto s = pick<std::string>(tbl, key, "");
    return s.empty() ? std::filesystem::path{} : std::filesystem::path{s};
}

const toml::value& section(const toml::value& root, const char* key) {
    static const toml::value empty{toml::table{}};
    try {
        if (root.contains(key)) return root.at(key);
    } catch (...) {}
    return empty;
}

} // namespace

Config load_config(const std::filesystem::path& path) {
    Config cfg;
    if (!std::filesystem::exists(path)) {
        log::info("[config] no config.toml at {}; using defaults", path.string());
        return cfg;
    }

    toml::value root;
    try {
        root = toml::parse(path.string());
    } catch (const std::exception& e) {
        log::warn("[config] parse error in {}: {}", path.string(), e.what());
        return cfg;
    }

    const auto& g    = section(root, "general");
    cfg.general.port = static_cast<uint16_t>(pick<int>(g, "port", cfg.general.port));
    cfg.general.ring_buffer_mb =
        static_cast<uint32_t>(pick<int>(g, "ring_buffer_mb", cfg.general.ring_buffer_mb));
    cfg.general.default_source = pick<std::string>(g, "default_source", cfg.general.default_source);
    cfg.general.fallback_source =
        pick<std::string>(g, "fallback_source", cfg.general.fallback_source);
    cfg.general.ffmpeg_path = pick_path(g, "ffmpeg_path");

    const auto& lf            = section(root, "local_files");
    cfg.local_files.enabled   = pick<bool>(lf, "enabled", cfg.local_files.enabled);
    cfg.local_files.music_dir = pick_path(lf, "music_dir");
    cfg.local_files.recursive = pick<bool>(lf, "recursive", cfg.local_files.recursive);
    cfg.local_files.shuffle   = pick<bool>(lf, "shuffle", cfg.local_files.shuffle);
    try {
        if (lf.contains("supported_formats")) {
            auto v = toml::find<std::vector<std::string>>(lf, "supported_formats");
            if (!v.empty()) cfg.local_files.supported_formats = std::move(v);
        }
    } catch (...) {}

    const auto& ym                     = section(root, "youtube_music");
    cfg.youtube_music.enabled          = pick<bool>(ym, "enabled", cfg.youtube_music.enabled);
    cfg.youtube_music.cookies_path     = pick_path(ym, "cookies_path");
    cfg.youtube_music.yt_dlp_path      = pick_path(ym, "yt_dlp_path");
    cfg.youtube_music.default_playlist = pick<std::string>(ym, "default_playlist", "");
    cfg.youtube_music.shuffle          = pick<bool>(ym, "shuffle", cfg.youtube_music.shuffle);

    const auto& jf = section(root, "jellyfin");
    cfg.jellyfin.enabled = pick<bool>(jf, "enabled", cfg.jellyfin.enabled);
    cfg.jellyfin.server_url = pick<std::string>(jf, "server_url", cfg.jellyfin.server_url);
    cfg.jellyfin.api_key = pick<std::string>(jf, "api_key", cfg.jellyfin.api_key);
    cfg.jellyfin.user_id = pick<std::string>(jf, "user_id", cfg.jellyfin.user_id);
    cfg.jellyfin.default_playlist = pick<std::string>(jf, "default_playlist", cfg.jellyfin.default_playlist);
    cfg.jellyfin.use_favorites = pick<bool>(jf, "use_favorites", cfg.jellyfin.use_favorites);
    cfg.jellyfin.shuffle = pick<bool>(jf, "shuffle", cfg.jellyfin.shuffle);

    const auto& sp = section(root, "spotify");
    cfg.spotify.enabled = pick<bool>(sp, "enabled", cfg.spotify.enabled);
    cfg.spotify.default_playlist =
        pick<std::string>(sp, "default_playlist", cfg.spotify.default_playlist);
    cfg.spotify.shuffle = pick<bool>(sp, "shuffle", cfg.spotify.shuffle);

    const auto& au = section(root, "audio");
    cfg.audio.output_gain =
        static_cast<float>(pick<double>(au, "output_gain", cfg.audio.output_gain));

    const auto& pb = section(root, "playback");
    {
        auto rs = pick<std::string>(pb, "race_start_playback", cfg.playback.race_start_playback);
        if (rs == "next" || rs == "restart" || rs == "ignore")
            cfg.playback.race_start_playback = std::move(rs);
    }
    cfg.playback.quick_station_skip =
        pick<bool>(pb, "quick_station_skip", cfg.playback.quick_station_skip);
    cfg.playback.volume_normalization =
        pick<bool>(pb, "volume_normalization", cfg.playback.volume_normalization);
    cfg.playback.equalizer_enabled =
        pick<bool>(pb, "equalizer_enabled", cfg.playback.equalizer_enabled);
    cfg.playback.force_stereo_audio =
        pick<bool>(pb, "force_stereo_audio", cfg.playback.force_stereo_audio);
    cfg.playback.prebuffer_next_track =
        pick<bool>(pb, "prebuffer_next_track", cfg.playback.prebuffer_next_track);
    cfg.playback.show_track_notification =
        pick<bool>(pb, "show_track_notification", cfg.playback.show_track_notification);
    cfg.playback.media_hotkeys =
        pick<bool>(pb, "media_hotkeys", cfg.playback.media_hotkeys);
    try {
        if (pb.contains("equalizer_bands")) {
            const auto& arr = pb.at("equalizer_bands").as_array();
            for (std::size_t i = 0; i < cfg.playback.equalizer_bands.size() && i < arr.size();
                 ++i) {
                const auto& el = arr[i];
                double raw     = el.is_floating() ? el.as_floating()
                                                  : static_cast<double>(el.as_integer());
                float b        = static_cast<float>(raw);
                if (b < -12.f) b = -12.f;
                if (b > 12.f)  b =  12.f;
                cfg.playback.equalizer_bands[i] = b;
            }
        }
    } catch (...) {}

    try {
        if (root.contains("saved_playlists") && root.at("saved_playlists").is_array()) {
            for (const auto& entry : root.at("saved_playlists").as_array()) {
                if (!entry.is_table()) continue;
                SavedPlaylist item;
                item.name   = pick<std::string>(entry, "name", "");
                item.source = pick<std::string>(entry, "source", "");
                item.url    = pick<std::string>(entry, "url", "");
                if (!item.name.empty() && !item.url.empty() &&
                    (item.source == "spotify" || item.source == "youtube_music" ||
                     item.source == "jellyfin")) {
                    cfg.saved_playlists.push_back(std::move(item));
                }
            }
        }
    } catch (...) {}

    return cfg;
}

namespace {

// Hand-rolled emitter. toml11's serialiser output changes across majors
// and we want the file to stay diff-friendly for hand edits.
struct Emitter {
    std::string out;

    void header(const char* name) {
        if (!out.empty()) out += '\n';
        out += '[';
        out += name;
        out += "]\n";
    }
    void kv(std::string_view key, std::string_view str) {
        // Literal (single-quoted) strings avoid escaping backslashes/quotes in
        // Windows paths, but TOML literal strings forbid control characters
        // (newlines, tabs, etc.), so escape via double-quoted strings whenever
        // control characters appear.
        const bool has_bs   = str.find('\\') != std::string_view::npos;
        const bool has_dq   = str.find('"') != std::string_view::npos;
        const bool has_sq   = str.find('\'') != std::string_view::npos;
        const bool has_ctrl = std::any_of(str.begin(), str.end(), [](unsigned char ch) {
            return ch < 0x20 || ch == 0x7F;
        });
        out               += key;
        out               += " = ";
        if ((has_bs || has_dq) && !has_sq && !has_ctrl) {
            out += '\'';
            out += str;
            out += '\'';
        } else {
            out += '"';
            for (unsigned char c : str) {
                if (c == '\\')                  out += "\\\\";
                else if (c == '"')              out += "\\\"";
                else if (c == '\n')             out += "\\n";
                else if (c == '\r')             out += "\\r";
                else if (c == '\t')             out += "\\t";
                else if (c < 0x20 || c == 0x7F) continue;
                else                            out += static_cast<char>(c);
            }
            out += '"';
        }
        out += '\n';
    }
    void kv(std::string_view key, bool v) {
        out += key;
        out += " = ";
        out += v ? "true" : "false";
        out += '\n';
    }
    void kv(std::string_view key, int64_t v) {
        out += key;
        out += " = ";
        out += std::to_string(v);
        out += '\n';
    }
    static std::string fmt_toml_float(double v) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%g", v);
        std::string s{buf};
        if (s.find('.') == std::string::npos && s.find('e') == std::string::npos &&
            s.find('E') == std::string::npos) {
            s += ".0";
        }
        return s;
    }
    void kv(std::string_view key, double v) {
        out += key;
        out += " = ";
        out += fmt_toml_float(v);
        out += '\n';
    }
    void kv_path(std::string_view key, const std::filesystem::path& p) {
        kv(key, p.empty() ? std::string{} : p.string());
    }
    void kv_strs(std::string_view key, const std::vector<std::string>& v) {
        out += key;
        out += " = [";
        for (std::size_t i = 0; i < v.size(); ++i) {
            if (i) out += ", ";
            out += '"';
            out += v[i];
            out += '"';
        }
        out += "]\n";
    }
    void kv_floats(std::string_view key, std::span<const float> v) {
        out += key;
        out += " = [";
        for (std::size_t i = 0; i < v.size(); ++i) {
            if (i) out += ", ";
            out += fmt_toml_float(static_cast<double>(v[i]));
        }
        out += "]\n";
    }
};

} // namespace

void save_config(const std::filesystem::path& path, const Config& cfg) {
    Emitter e;
    e.header("general");
    e.kv("port", (int64_t)cfg.general.port);
    e.kv("ring_buffer_mb", (int64_t)cfg.general.ring_buffer_mb);
    e.kv("default_source", cfg.general.default_source);
    e.kv("fallback_source", cfg.general.fallback_source);
    e.kv_path("ffmpeg_path", cfg.general.ffmpeg_path);

    e.header("local_files");
    e.kv("enabled", cfg.local_files.enabled);
    e.kv_path("music_dir", cfg.local_files.music_dir);
    e.kv("recursive", cfg.local_files.recursive);
    e.kv("shuffle", cfg.local_files.shuffle);
    e.kv_strs("supported_formats", cfg.local_files.supported_formats);

    e.header("youtube_music");
    e.kv("enabled", cfg.youtube_music.enabled);
    e.kv_path("cookies_path", cfg.youtube_music.cookies_path);
    e.kv_path("yt_dlp_path", cfg.youtube_music.yt_dlp_path);
    e.kv("default_playlist", cfg.youtube_music.default_playlist);
    e.kv("shuffle", cfg.youtube_music.shuffle);

    e.header("jellyfin");
    e.kv("enabled", cfg.jellyfin.enabled);
    e.kv("server_url", cfg.jellyfin.server_url);
    e.kv("api_key", cfg.jellyfin.api_key);
    e.kv("user_id", cfg.jellyfin.user_id);
    e.kv("default_playlist", cfg.jellyfin.default_playlist);
    e.kv("use_favorites", cfg.jellyfin.use_favorites);
    e.kv("shuffle", cfg.jellyfin.shuffle);

    e.header("spotify");
    e.kv("enabled", cfg.spotify.enabled);
    e.kv("default_playlist", cfg.spotify.default_playlist);
    e.kv("shuffle", cfg.spotify.shuffle);

    e.header("audio");
    e.kv("output_gain", (double)cfg.audio.output_gain);

    e.header("playback");
    e.kv("race_start_playback", cfg.playback.race_start_playback);
    e.kv("quick_station_skip", cfg.playback.quick_station_skip);
    e.kv("volume_normalization", cfg.playback.volume_normalization);
    e.kv("equalizer_enabled", cfg.playback.equalizer_enabled);
    e.kv_floats("equalizer_bands", std::span<const float>{cfg.playback.equalizer_bands});
    e.kv("force_stereo_audio", cfg.playback.force_stereo_audio);
    e.kv("prebuffer_next_track", cfg.playback.prebuffer_next_track);
    e.kv("show_track_notification", cfg.playback.show_track_notification);
    e.kv("media_hotkeys", cfg.playback.media_hotkeys);

    for (const auto& sp : cfg.saved_playlists) {
        if (sp.name.empty() || sp.url.empty()) continue;
        e.out += "\n[[saved_playlists]]\n";
        e.kv("name", sp.name);
        e.kv("source", sp.source);
        e.kv("url", sp.url);
    }

    auto tmp  = path;
    tmp      += ".tmp";
    {
        std::ofstream os{tmp, std::ios::binary | std::ios::trunc};
        if (!os) throw std::system_error{errno, std::system_category(), tmp.string()};
        os.write(e.out.data(), (std::streamsize)e.out.size());
        if (!os) throw std::system_error{errno, std::system_category(), tmp.string()};
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) throw std::system_error{ec};
}

} // namespace fh6
