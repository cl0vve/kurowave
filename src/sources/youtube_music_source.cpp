#include "fh6/sources/youtube_music_source.hpp"
#include "fh6/log.hpp"
#include "fh6/subprocess.hpp"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

namespace fh6::sources {

namespace {

using subprocess::create_kill_on_close_job;
using subprocess::describe_launch_failure;
using subprocess::open_nul;
using subprocess::open_stderr_log;
using subprocess::quote;
using subprocess::spawn_in_job;
using subprocess::stderr_log_path;
using subprocess::widen;

// PCM contract written by ffmpeg: 48000 Hz * 2 ch * 2 bytes.
constexpr std::uint64_t kPcmBytesPerSec = 48000ull * 2ull * 2ull;

// Block until the child closes its stdout. Used by the playlist enumerator,
// which is small (one id per line) and runs once per cast.
std::string drain_to_eof(HANDLE pipe) {
    std::string out;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(pipe, buf, sizeof(buf), &got, nullptr) && got > 0) out.append(buf, got);
    return out;
}

bool is_playlist_url(std::string_view url) {
    return url.find("playlist?") != std::string_view::npos || url.find("list=") != std::string_view::npos;;
}

std::string watch_url_for_id(std::string_view id) {
    std::string s = "https://www.youtube.com/watch?v=";
    s.append(id);
    return s;
}

std::string_view trim_ascii(std::string_view sv) noexcept {
    while (!sv.empty() &&
           (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r'))
        sv.remove_prefix(1);
    while (!sv.empty() &&
           (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r'))
        sv.remove_suffix(1);
    return sv;
}

// Bump a YouTube thumbnail URL to the highest practical resolution.
//  - YouTube Music cover art is served from googleusercontent.com with a size
//    suffix like "=w60-h60-l90-rj"; we swap it for a large square crop.
//  - Plain video thumbnails (i.ytimg.com/vi/<id>/<name>.jpg) get pinned to
//    maxresdefault when a lower-res variant was returned.
std::string upscale_thumbnail_url(std::string s) {
    // lh3/yt3.googleusercontent.com style: strip the trailing "=..." params and
    // request a 544x544 crop. "-rj" forces JPEG, "-l90" sets quality 90.
    if (s.find("googleusercontent.com") != std::string::npos ||
        s.find("ggpht.com") != std::string::npos) {
        if (auto eq = s.rfind('='); eq != std::string::npos)
            s.erase(eq);
        s += "=w544-h544-l90-rj";
        return s;
    }
    // i.ytimg.com video thumbnail: upgrade the filename to maxresdefault.
    if (s.find("ytimg.com") != std::string::npos) {
        for (const char* lo : {"/hqdefault", "/mqdefault", "/sddefault", "/default"}) {
            if (auto p = s.find(lo); p != std::string::npos) {
                s.replace(p, std::char_traits<char>::length(lo), "/maxresdefault");
                break;
            }
        }
    }
    return s;
}

} // namespace

std::pair<std::vector<std::string>, std::vector<TrackInfo>>
parse_flat_playlist_lines(std::string_view raw) {
    std::vector<std::string> urls;
    std::vector<TrackInfo> metas;
    for (std::size_t pos = 0; pos < raw.size();) {
        const auto nl  = raw.find('\n', pos);
        const auto end = (nl == std::string_view::npos) ? raw.size() : nl;
        const auto line = trim_ascii(raw.substr(pos, end - pos));
        pos = (nl == std::string_view::npos) ? raw.size() : nl + 1;
        if (line.empty()) continue;

        auto next_field = [&](std::size_t& cur) -> std::string_view {
            if (cur > line.size()) return {};
            const auto tab = line.find('\t', cur);
            if (tab == std::string_view::npos) {
                auto part = trim_ascii(line.substr(cur));
                cur = line.size() + 1;
                return part;
            }
            auto part = trim_ascii(line.substr(cur, tab - cur));
            cur = tab + 1;
            return part;
        };

        std::size_t cur   = 0;
        const auto id     = next_field(cur);
        const auto title  = next_field(cur);
        const auto artist = next_field(cur);
        const auto dur    = next_field(cur);
        if (id.empty() || id == "NA") continue;

        urls.push_back(watch_url_for_id(id));
        TrackInfo info;
        if (!title.empty() && title != "NA") info.title = std::string{title};
        if (!artist.empty() && artist != "NA") info.artist = std::string{artist};
        if (!dur.empty() && dur != "NA") {
            try {
                const double sec = std::stod(std::string{dur});
                if (sec > 0.0) info.duration_ms = static_cast<std::uint64_t>(sec * 1000.0);
            } catch (...) {}
        }
        metas.push_back(std::move(info));
    }
    return {std::move(urls), std::move(metas)};
}

struct YouTubeMusicSource::Pipe {
    HANDLE job        = nullptr;
    HANDLE proc_yt    = nullptr;
    HANDLE proc_ff    = nullptr;
    HANDLE proc_title = nullptr;
    HANDLE read_pipe  = nullptr;
    HANDLE title_pipe = nullptr;
    std::string title_buf;
    std::uint64_t bytes_written = 0;
    bool ended = false;

    // Identity + metadata travel with the pipeline so prefetch promotion
    // carries the (already-resolved) title without a "(loading)" flash.
    std::size_t for_queue_idx = 0;
    TrackInfo info{};
    // When true (Spotify), the title pipe only fills in artwork (the YouTube
    // thumbnail); title/artist stay as the Spotify-supplied metadata.
    bool meta_locked = false;

    std::chrono::steady_clock::time_point started_at{};
    std::chrono::steady_clock::time_point last_pcm_at{};
    bool retried_fallback = false;

    ~Pipe() {
        // Close pipes first so any blocked ReadFile in the children unblocks
        // with broken-pipe, then drop the job handle -- KILL_ON_JOB_CLOSE
        // reaps the entire tree (yt-dlp + deno + ffmpeg + title resolver).
        if (read_pipe)  CloseHandle(read_pipe);
        if (title_pipe) CloseHandle(title_pipe);
        if (job)        CloseHandle(job);
        if (proc_yt)    CloseHandle(proc_yt);
        if (proc_ff)    CloseHandle(proc_ff);
        if (proc_title) CloseHandle(proc_title);
    }
};

YouTubeMusicSource::YouTubeMusicSource(YouTubeMusicConfig cfg, std::filesystem::path ffmpeg_path)
    : cfg_{std::move(cfg)}, ffmpeg_path_{std::move(ffmpeg_path)} {}

YouTubeMusicSource::~YouTubeMusicSource() { stop_pipe_locked(); }

bool YouTubeMusicSource::initialize() {
    if (!cfg_.enabled) return false;
    if (!cfg_.default_playlist.empty()) {
        std::scoped_lock lk{mu_};
        target_url_ = cfg_.default_playlist;
    }
    auth_ = cfg_.cookies_path.empty() ? AuthState::none_required : AuthState::authenticated;
    return true;
}

void YouTubeMusicSource::shutdown() noexcept {
    std::scoped_lock lk{mu_};
    discard_prefetch_locked();
    stop_pipe_locked();
}

void YouTubeMusicSource::set_target(std::string url) {
    std::scoped_lock lk{mu_};
    target_url_ = std::move(url);
    // Invalidate queue so the next play() re-resolves against the new URL.
    external_queue_ = false;
    queue_meta_.clear();
    queue_.clear();
    queue_idx_ = 0;
    fallback_retried_ = false;
    queue_built_for_.clear();
    discard_prefetch_locked();
}

void YouTubeMusicSource::load_external_queue(std::vector<std::string> tokens,
                                            std::vector<TrackInfo> metas) {
    std::scoped_lock lk{mu_};
    discard_prefetch_locked();
    external_queue_  = true;
    queue_           = std::move(tokens);
    queue_meta_      = std::move(metas);
    queue_meta_.resize(queue_.size());   // keep arrays parallel
    queue_idx_        = 0;
    fallback_retried_ = false;
    queue_built_for_  = "<external>";
    if (cfg_.shuffle && queue_.size() > 1) {
        // Shuffle both parallel arrays with the same permutation.
        static thread_local std::mt19937 rng{std::random_device{}()};
        for (std::size_t i = queue_.size() - 1; i > 0; --i) {
            std::uniform_int_distribution<std::size_t> d(0, i);
            std::size_t j = d(rng);
            std::swap(queue_[i], queue_[j]);
            std::swap(queue_meta_[i], queue_meta_[j]);
        }
    }
}

void YouTubeMusicSource::set_ffmpeg_path(std::filesystem::path p) {
    std::scoped_lock lk{mu_};
    ffmpeg_path_ = std::move(p);
}

void YouTubeMusicSource::set_shuffle(bool shuffle) {
    std::scoped_lock lk{mu_};
    cfg_.shuffle = shuffle;
    // The next-queue-index URL is about to change; any prefetched pipeline
    // would now be playing the wrong track.
    discard_prefetch_locked();

    // Turning shuffle off leaves the current order exactly as-is (no restore):
    // it only stops future tracks from being reshuffled. Nothing to reorder.
    if (!shuffle) return;

    const bool have_queue = external_queue_ ||
                            (!queue_.empty() && queue_built_for_ == target_url_);
    if (!have_queue) return;

    // Shuffle the tail of the queue (and parallel metadata, when external),
    // preserving the currently-playing track at queue_idx_.
    if (queue_.size() > queue_idx_ + 2) {
        static thread_local std::mt19937 rng{std::random_device{}()};
        for (std::size_t i = queue_.size() - 1; i > queue_idx_ + 1; --i) {
            std::uniform_int_distribution<std::size_t> d(queue_idx_ + 1, i);
            std::size_t j = d(rng);
            std::swap(queue_[i], queue_[j]);
            if (queue_meta_.size() == queue_.size()) std::swap(queue_meta_[i], queue_meta_[j]);
        }
    }
}

void YouTubeMusicSource::resolve_queue_locked() {
    if (external_queue_) return;   // queue was injected (Spotify); never resolve a URL
    if (target_url_.empty()) {
        queue_.clear();
        queue_idx_ = 0;
        queue_built_for_.clear();
        return;
    }
    if (queue_built_for_ == target_url_ && !queue_.empty()) return;

    queue_.clear();
    queue_idx_ = 0;

    if (!is_playlist_url(target_url_)) {
        queue_.push_back(target_url_);
        queue_built_for_ = target_url_;
        return;
    }

    // Playlist URL: enumerate IDs via --flat-playlist. Synchronous because the
    // HTTP cast handler can afford a few seconds; the alternative is a worker
    // thread + a longer-lived state machine for a marginal UX win.
    HANDLE job = create_kill_on_close_job();
    if (!job) {
        log::warn("[yt] resolve_queue: CreateJobObject failed ({})", GetLastError());
        return;
    }

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 1 << 16)) {
        CloseHandle(job);
        return;
    }
    SetHandleInformation(rd, 0, HANDLE_FLAG_INHERIT);

    HANDLE nul_in  = open_nul(GENERIC_READ);
    HANDLE err_log = open_stderr_log();
    const auto yt  = cfg_.yt_dlp_path.empty() ? L"yt-dlp" : cfg_.yt_dlp_path.wstring();

    std::wstring cmd = quote(yt) + L" --ignore-config --force-ipv4 --encoding UTF-8 --socket-timeout 15 "
                                   L"--retries 5 --no-abort-on-error --no-warnings "
                                   L"--flat-playlist --skip-download "
                                   L"--print \"%(id)s\t%(title)s\t%(uploader)s\t%(duration)s\" ";
    if (!cfg_.cookies_path.empty())
        cmd += L"--cookies " + quote(cfg_.cookies_path.wstring()) + L" ";
    cmd += L"-- " + quote(widen(target_url_));

    HANDLE proc = spawn_in_job(job, cmd, nul_in, wr, err_log);
    // Capture the error before any other Win32 call clobbers it (CloseHandle resets it).
    const DWORD ec_yt = proc ? 0u : GetLastError();
    CloseHandle(wr);
    if (nul_in)  CloseHandle(nul_in);
    if (err_log) CloseHandle(err_log);
    if (!proc) {
        CloseHandle(rd);
        CloseHandle(job);
        log::warn("[yt] resolve_queue: failed to launch yt-dlp -- {}",
                  describe_launch_failure(std::wstring{yt}, ec_yt, !cfg_.yt_dlp_path.empty()));
        return;
    }

    std::string raw = drain_to_eof(rd);
    CloseHandle(rd);
    CloseHandle(proc);
    CloseHandle(job);  // KILL_ON_JOB_CLOSE -- ensures any straggling deno child dies

    auto [parsed_urls, parsed_metas] = parse_flat_playlist_lines(raw);
    queue_      = std::move(parsed_urls);
    queue_meta_ = std::move(parsed_metas);

    if (cfg_.shuffle && queue_.size() > 1) {
        static thread_local std::mt19937 rng{std::random_device{}()};
        for (std::size_t i = queue_.size() - 1; i > 0; --i) {
            std::uniform_int_distribution<std::size_t> d(0, i);
            const std::size_t j = d(rng);
            std::swap(queue_[i], queue_[j]);
            if (queue_meta_.size() == queue_.size()) std::swap(queue_meta_[i], queue_meta_[j]);
        }
    }

    queue_built_for_ = target_url_;
    if (queue_.empty() && is_playlist_url(target_url_)) {
        log::warn("[yt] resolved 0 tracks from {} -- check {} for yt-dlp errors "
                  "(private/deleted/geo-blocked playlist?)",
                  target_url_, stderr_log_path().string());
    } else {
        log::info("[yt] resolved {} track(s) from {}", queue_.size(), target_url_);
    }
}

std::unique_ptr<YouTubeMusicSource::Pipe>
YouTubeMusicSource::spawn_pipe_locked(std::string_view url, std::size_t for_idx) {
    const std::string play_url{url};

    auto pipe = std::make_unique<Pipe>();
    pipe->for_queue_idx = for_idx;
    pipe->info.title    = "(loading)";
    pipe->info.artist   = "YouTube Music";

    // External (Spotify) queue: we already know the real title/artist/artwork,
    // so seed them now and skip spawning the redundant yt-dlp title resolver
    // when Spotify already provided artwork.
    const bool have_meta = for_idx < queue_meta_.size() && !queue_meta_[for_idx].title.empty();
    if (have_meta) {
        pipe->info        = queue_meta_[for_idx];
        pipe->meta_locked = external_queue_; // Spotify keeps SP title/artist; YT pulls high-res art
    }
    const bool need_title_probe = !(pipe->meta_locked && !pipe->info.artwork_url.empty());

    pipe->job = create_kill_on_close_job();
    if (!pipe->job) {
        log::warn("[yt] CreateJobObject failed ({})", GetLastError());
        return nullptr;
    }

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE yt_out_r = nullptr, yt_out_w = nullptr;
    HANDLE ff_out_r = nullptr, ff_out_w = nullptr;
    HANDLE tl_out_r = nullptr, tl_out_w = nullptr;

    auto bail = [&] {
        if (yt_out_r) CloseHandle(yt_out_r);
        if (yt_out_w) CloseHandle(yt_out_w);
        if (ff_out_r) CloseHandle(ff_out_r);
        if (ff_out_w) CloseHandle(ff_out_w);
        if (tl_out_r) CloseHandle(tl_out_r);
        if (tl_out_w) CloseHandle(tl_out_w);
    };

    if (!CreatePipe(&yt_out_r, &yt_out_w, &sa, 1 << 20)) { bail(); return nullptr; }
    SetHandleInformation(yt_out_r, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    if (!CreatePipe(&ff_out_r, &ff_out_w, &sa, 1 << 20)) { bail(); return nullptr; }
    SetHandleInformation(ff_out_r, 0, HANDLE_FLAG_INHERIT);
    if (need_title_probe) {
        if (!CreatePipe(&tl_out_r, &tl_out_w, &sa, 1 << 16)) { bail(); return nullptr; }
        SetHandleInformation(tl_out_r, 0, HANDLE_FLAG_INHERIT);
    }

    HANDLE nul_in  = open_nul(GENERIC_READ);
    HANDLE err_log = open_stderr_log();

    const auto yt = cfg_.yt_dlp_path.empty() ? L"yt-dlp" : cfg_.yt_dlp_path.wstring();
    const auto ff = ffmpeg_path_.empty() ? L"ffmpeg" : ffmpeg_path_.wstring();

    // `--` terminates options so a URL starting with `-` isn't read as a flag.
    // `--no-playlist` keeps yt-dlp on the single video even if the resolved
    // queue item carries a leftover list= param.
    std::wstring yt_cmd = quote(yt) + L" --ignore-config --force-ipv4 --encoding UTF-8 --socket-timeout 15 "
                                      L"--retries 6 --fragment-retries 6 --retry-sleep 1 "
                                      L"--http-chunk-size 1048576 --no-abort-on-error "
                                      L"--no-warnings --no-progress "
                                      L"--format bestaudio/best --no-playlist -o - ";
    if (!cfg_.cookies_path.empty())
        yt_cmd += L"--cookies " + quote(cfg_.cookies_path.wstring()) + L" ";
    yt_cmd += L"-- " + quote(widen(play_url));

    // EBU R128 loudness normalisation.
    // Single-pass / dynamic mode: less precise than the two-pass measurement,
    // but adequate for live playback.
    std::wstring ff_cmd = quote(ff) + L" -loglevel error -i pipe:0 -f s16le ";
    if (volume_norm_.load(std::memory_order_acquire))
        ff_cmd += L"-af loudnorm=I=-14:TP=-2:LRA=11 ";
    ff_cmd += L"-acodec pcm_s16le -ar 48000 -ac 2 pipe:1";

    std::wstring tl_cmd;
    if (need_title_probe) {
        tl_cmd = quote(yt) + L" --ignore-config --force-ipv4 --encoding UTF-8 --socket-timeout 15 "
                             L"--retries 3 --no-abort-on-error "
                             L"--skip-download --no-warnings --no-playlist "
                             L"--print \"%(title)s\" "
                             L"--print \"%(uploader)s\" "
                             L"--print \"%(duration)s\" "
                             L"--print \"%(thumbnail)s\" ";
        if (!cfg_.cookies_path.empty())
            tl_cmd += L"--cookies " + quote(cfg_.cookies_path.wstring()) + L" ";
        tl_cmd += L"-- " + quote(widen(play_url));
    }

    pipe->proc_yt = spawn_in_job(pipe->job, yt_cmd, nul_in, yt_out_w, err_log);
    const DWORD ec_yt = pipe->proc_yt ? 0u : GetLastError();
    CloseHandle(yt_out_w);
    yt_out_w = nullptr;
    if (!pipe->proc_yt) {
        log::warn("[yt] failed to launch yt-dlp -- {}",
                  describe_launch_failure(std::wstring{yt}, ec_yt, !cfg_.yt_dlp_path.empty()));
        bail();
        if (nul_in)  CloseHandle(nul_in);
        if (err_log) CloseHandle(err_log);
        return nullptr;
    }

    pipe->proc_ff = spawn_in_job(pipe->job, ff_cmd, yt_out_r, ff_out_w, err_log);
    const DWORD ec_ff = pipe->proc_ff ? 0u : GetLastError();
    CloseHandle(yt_out_r); yt_out_r = nullptr;
    CloseHandle(ff_out_w); ff_out_w = nullptr;
    if (!pipe->proc_ff) {
        log::warn("[yt] failed to launch ffmpeg -- {}",
                  describe_launch_failure(std::wstring{ff}, ec_ff, !ffmpeg_path_.empty()));
        if (ff_out_r) CloseHandle(ff_out_r);
        if (tl_out_r) CloseHandle(tl_out_r);
        if (tl_out_w) CloseHandle(tl_out_w);
        if (nul_in)   CloseHandle(nul_in);
        if (err_log)  CloseHandle(err_log);
        return nullptr;  // ~Pipe closes the job, which kills the orphan yt-dlp
    }

    if (need_title_probe) {
        pipe->proc_title = spawn_in_job(pipe->job, tl_cmd, nul_in, tl_out_w, err_log);
        CloseHandle(tl_out_w);
        tl_out_w = nullptr;
        if (pipe->proc_title) {
            pipe->title_pipe = tl_out_r;
            tl_out_r         = nullptr;
        } else if (tl_out_r) {
            CloseHandle(tl_out_r);
            tl_out_r = nullptr;
        }
    }

    if (nul_in)  CloseHandle(nul_in);
    if (err_log) CloseHandle(err_log);

    const auto now     = std::chrono::steady_clock::now();
    pipe->started_at   = now;
    pipe->last_pcm_at  = now;
    pipe->read_pipe    = ff_out_r;

    log::info("[yt] pipe started for {} (track {}/{}; child stderr -> {})", play_url,
              for_idx + 1, queue_.size(), stderr_log_path().string());
    return pipe;
}

void YouTubeMusicSource::start_pipe_locked() {
    stop_pipe_locked();
    resolve_queue_locked();
    if (queue_.empty()) return;
    if (queue_idx_ >= queue_.size()) queue_idx_ = 0;

    pipe_ = spawn_pipe_locked(queue_[queue_idx_], queue_idx_);
    if (!pipe_) return;
    position_ms_.store(0, std::memory_order_release);
    state_.store(PlaybackState::buffering, std::memory_order_release);

    // Drain the title pipe synchronously so the very first track after
    // startup resolves its metadata before the control loop even ticks.
    // Without this, the title-resolver yt-dlp can finish before pump()
    // ever runs, leaving the buffered title/artist/artwork unread and the
    // dashboard stuck on "(loading)" forever.
    //
    // We wait up to ~3 s; if the resolver is still busy, pump() will
    // pick it up on the next tick.
    drain_title_pipe_blocking_locked(pipe_.get(), 3000);
}

std::size_t YouTubeMusicSource::next_queue_idx_locked() const noexcept {
    if (queue_.empty()) return 0;
    return (queue_idx_ + 1) % queue_.size();
}

void YouTubeMusicSource::discard_prefetch_locked() noexcept {
    // ~Pipe closes the job; KILL_ON_JOB_CLOSE reaps yt-dlp+ffmpeg+title.
    prefetch_.reset();
}

bool YouTubeMusicSource::promote_prefetch_locked(std::size_t expected_idx) {
    if (!prefetch_ || prefetch_->for_queue_idx != expected_idx) {
        discard_prefetch_locked();
        return false;
    }
    pipe_ = std::move(prefetch_);
    const auto now    = std::chrono::steady_clock::now();
    pipe_->started_at = now;
    pipe_->last_pcm_at = now;
    // Ring still drains leftover PCM from the previous track; the new pipe's
    // OS pipe buffer (~1 MB) already holds ~5 s of decoded audio, so PCM
    // continuity is preserved and the "(loading)" label never appears.
    position_ms_.store(0, std::memory_order_release);
    state_.store(PlaybackState::buffering, std::memory_order_release);
    return true;
}

void YouTubeMusicSource::maybe_spawn_prefetch_locked() {
    if (!prebuffer_next_.load(std::memory_order_acquire)) return;
    if (prefetch_ || !pipe_ || queue_.size() < 2) return;
    // Only commit a second yt-dlp once the current pipe has proven viable
    // (~0.5 s of PCM = 96 KB). Saves spawning a prefetch we'll throw away if
    // the current track turns out to be unfetchable.
    constexpr std::uint64_t kViableBytes = 96 * 1024;
    if (pipe_->bytes_written < kViableBytes) return;

    const std::size_t idx = next_queue_idx_locked();
    prefetch_ = spawn_pipe_locked(queue_[idx], idx);
}

void YouTubeMusicSource::stop_pipe_locked() {
    // Note: prefetch_ is intentionally NOT touched here -- start_pipe_locked()
    // calls stop_pipe_locked() before promotion, and we'd lose the prefetched
    // pipeline. Callers that want a clean shutdown call discard_prefetch_locked()
    // explicitly (stop(), shutdown()).
    pipe_.reset();
    state_.store(PlaybackState::stopped, std::memory_order_release);
}

void YouTubeMusicSource::play() {
    std::scoped_lock lk{mu_};
    if (!pipe_) {
        // Fresh start: start_pipe_locked() leaves state at `buffering`; pump()
        // promotes it to `playing` once real PCM is flowing. This keeps the
        // loading spinner visible during the yt-dlp/ffmpeg spin-up.
        start_pipe_locked();
        return;
    }
    // Resuming from pause.
    if (state_.load(std::memory_order_acquire) == PlaybackState::paused)
        state_.store(PlaybackState::playing, std::memory_order_release);
}

void YouTubeMusicSource::pause() {
    state_.store(PlaybackState::paused, std::memory_order_release);
}

bool YouTubeMusicSource::restart_current() {
    std::scoped_lock lk{mu_};
    if (queue_.empty()) return false;
    consecutive_failed_ = 0;
    fallback_retried_   = false;
    start_pipe_locked();   // re-pipe from t=0 at the same queue_idx_; prefetch is still valid
    if (!pipe_) return false;
    state_.store(PlaybackState::playing, std::memory_order_release);
    return true;
}

bool YouTubeMusicSource::skip_next() {
    std::scoped_lock lk{mu_};
    if (queue_.empty()) return false;
    consecutive_failed_ = 0;
    fallback_retried_   = false;
    const auto n = static_cast<std::ptrdiff_t>(queue_.size());
    auto i       = static_cast<std::ptrdiff_t>(queue_idx_) + 1;
    queue_idx_   = static_cast<std::size_t>(((i % n) + n) % n);
    if (!promote_prefetch_locked(queue_idx_)) start_pipe_locked();
    if (!pipe_) return false;
    state_.store(PlaybackState::playing, std::memory_order_release);
    return true;
}

void YouTubeMusicSource::stop() {
    std::scoped_lock lk{mu_};
    discard_prefetch_locked();
    stop_pipe_locked();
}

void YouTubeMusicSource::next() {
    std::scoped_lock lk{mu_};
    if (queue_.empty()) return;
    consecutive_failed_ = 0;   // user override clears the give-up state
    fallback_retried_   = false;
    const auto n = static_cast<std::ptrdiff_t>(queue_.size());
    auto i       = static_cast<std::ptrdiff_t>(queue_idx_) + 1;
    queue_idx_   = static_cast<std::size_t>(((i % n) + n) % n);
    // A promoted prefetch already has buffered PCM -> play immediately; a fresh
    // pipe stays `buffering` (spinner) until pump() sees real audio.
    if (promote_prefetch_locked(queue_idx_)) {
        if (pipe_) state_.store(PlaybackState::playing, std::memory_order_release);
    } else {
        start_pipe_locked();
    }
}

void YouTubeMusicSource::previous() {
    std::scoped_lock lk{mu_};
    if (queue_.empty()) return;
    consecutive_failed_ = 0;
    fallback_retried_   = false;
    const auto n = static_cast<std::ptrdiff_t>(queue_.size());
    auto i       = static_cast<std::ptrdiff_t>(queue_idx_) - 1;
    queue_idx_   = static_cast<std::size_t>(((i % n) + n) % n);
    // Prefetch targets idx+1; previous() rewinds, so it's stale.
    discard_prefetch_locked();
    start_pipe_locked();   // buffering; pump() promotes to playing when PCM flows
}

QueueSnapshot YouTubeMusicSource::queue_snapshot() const {
    std::scoped_lock lk{mu_};
    QueueSnapshot snap;
    snap.current_index = queue_idx_;
    snap.items.reserve(queue_.size());
    for (std::size_t i = 0; i < queue_.size(); ++i) {
        QueueItem item;
        item.index = i;
        if (i < queue_meta_.size() && !queue_meta_[i].title.empty()) {
            item.title       = queue_meta_[i].title;
            item.artist      = queue_meta_[i].artist;
            item.duration_ms = queue_meta_[i].duration_ms;
        } else if (pipe_ && pipe_->for_queue_idx == i && !pipe_->info.title.empty()) {
            item.title       = pipe_->info.title;
            item.artist      = pipe_->info.artist;
            item.duration_ms = pipe_->info.duration_ms;
        } else {
            item.title = queue_[i];
        }
        snap.items.push_back(std::move(item));
    }
    return snap;
}

bool YouTubeMusicSource::jump_to(std::size_t index) {
    std::scoped_lock lk{mu_};
    if (index >= queue_.size()) return false;
    consecutive_failed_ = 0;
    fallback_retried_   = false;
    queue_idx_          = index;
    if (promote_prefetch_locked(queue_idx_)) {
        if (pipe_) state_.store(PlaybackState::playing, std::memory_order_release);
        return true;
    }
    start_pipe_locked();
    return true;
}

TrackInfo YouTubeMusicSource::current_track() const {
    std::scoped_lock lk{mu_};
    TrackInfo t;
    if (pipe_) t = pipe_->info;
    t.position_ms = position_ms_.load(std::memory_order_acquire);
    return t;
}

void YouTubeMusicSource::set_playback_options(const PlaybackConfig& opts) {
    // 48 kHz matches the ffmpeg pipe.
    eq_.set_options(opts.equalizer_enabled, opts.equalizer_bands, 48000.0f);
    // loudnorm is in the ffmpeg argv; the new state is picked up on the next
    // start_pipe_locked() (track change). Same per-track granularity as
    // local-files ReplayGain -- not re-fetching the current YT track.
    volume_norm_.store(opts.volume_normalization, std::memory_order_release);
    // Toggling prebuffer off mid-playback drops any in-flight prefetch
    // process so we don't hold an orphan yt-dlp for the whole track.
    const bool prev = prebuffer_next_.exchange(opts.prebuffer_next_track,
                                                std::memory_order_acq_rel);
    if (prev && !opts.prebuffer_next_track) {
        std::scoped_lock lk{mu_};
        discard_prefetch_locked();
    }
}

std::string YouTubeMusicSource::auth_instructions() const {
    return "Export your YouTube cookies to a Netscape cookies.txt and set "
           "[youtube_music].cookies_path in config.toml. Public content works "
           "without cookies.";
}

void YouTubeMusicSource::drain_title_pipe_blocking_locked(Pipe* p, unsigned timeout_ms) {
    if (!p || !p->title_pipe) return;

    // Wait for the title resolver to produce at least one byte, or exit.
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeout_ms};
    while (std::chrono::steady_clock::now() < deadline) {
        DWORD tavail = 0;
        if (!PeekNamedPipe(p->title_pipe, nullptr, 0, nullptr, &tavail, nullptr)) break;
        if (tavail > 0) break;
        DWORD ec = STILL_ACTIVE;
        if (p->proc_title && GetExitCodeProcess(p->proc_title, &ec) && ec != STILL_ACTIVE)
            break;
        Sleep(50);
    }
    // Now drain whatever is available (or process the completed output).
    drain_title_pipe_locked(p);
}

void YouTubeMusicSource::drain_title_pipe_locked(Pipe* p) {
    // yt-dlp --print closes its stdout last; the Peek right after may go
    // ERROR_BROKEN_PIPE before we've drained the buffered "title\nuploader\n
    // duration\n", so we finalise on broken-pipe too.
    if (!p || !p->title_pipe) return;

    bool finalise = false;
    for (int safety = 0; safety < 8; ++safety) {
        DWORD tavail = 0;
        BOOL ok      = PeekNamedPipe(p->title_pipe, nullptr, 0, nullptr, &tavail, nullptr);
        if (!ok) { finalise = true; break; }
        if (tavail == 0) {
            DWORD ec = STILL_ACTIVE;
            if (p->proc_title && GetExitCodeProcess(p->proc_title, &ec) && ec != STILL_ACTIVE)
                finalise = true;
            break;
        }
        char tbuf[1024];
        DWORD got = 0;
        if (!ReadFile(p->title_pipe, tbuf, sizeof(tbuf), &got, nullptr) || got == 0) {
            finalise = true;
            break;
        }
        p->title_buf.append(tbuf, got);
    }
    if (!finalise) return;

    auto& s        = p->title_buf;
    auto take_line = [&] {
        auto nl          = s.find('\n');
        std::string line = (nl == std::string::npos) ? s : s.substr(0, nl);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        s.erase(0, nl == std::string::npos ? s.size() : nl + 1);
        return line;
    };
    auto title     = take_line();
    auto uploader  = take_line();
    auto duration  = take_line();
    auto thumbnail = take_line();
    // For Spotify (meta_locked) keep the Spotify title/artist; only adopt the
    // YouTube thumbnail (and duration if Spotify didn't provide one).
    if (!p->meta_locked) {
        if (!title.empty() && title != "NA") p->info.title = std::move(title);
        if (!uploader.empty() && uploader != "NA") p->info.artist = std::move(uploader);
    }
    try {
        if (!duration.empty() && duration != "NA" &&
            (!p->meta_locked || p->info.duration_ms == 0))
            p->info.duration_ms = static_cast<std::uint64_t>(std::stod(duration) * 1000.0);
    } catch (...) {}
    if (!thumbnail.empty() && thumbnail != "NA")
        p->info.artwork_url = upscale_thumbnail_url(thumbnail);
    CloseHandle(p->title_pipe);
    p->title_pipe = nullptr;
}

void YouTubeMusicSource::pump(RingBuffer& ring) {
    {
        auto st = state_.load(std::memory_order_acquire);
        if (st != PlaybackState::playing && st != PlaybackState::buffering) return;
    }

    std::scoped_lock lk{mu_};
    Pipe* p = pipe_.get();
    if (!p) return;

    // Resolve titles on both the current pipe and the (silently buffering)
    // prefetch so promotion picks up an already-resolved TrackInfo.
    drain_title_pipe_locked(p);
    drain_title_pipe_locked(prefetch_.get());

    // ---- PCM drain ----
    auto advance_to_next = [&] {
        if (queue_.empty()) { stop_pipe_locked(); return; }
        fallback_retried_ = false;
        const auto n = static_cast<std::ptrdiff_t>(queue_.size());
        auto i       = static_cast<std::ptrdiff_t>(queue_idx_) + 1;
        queue_idx_   = static_cast<std::size_t>(((i % n) + n) % n);
        if (promote_prefetch_locked(queue_idx_)) {
            if (pipe_) state_.store(PlaybackState::playing, std::memory_order_release);
        } else {
            start_pipe_locked();   // buffering until PCM flows
        }
    };

    auto update_position = [&] {
        const std::size_t r   = ring.readable();
        const std::uint64_t played =
            p->bytes_written > r ? p->bytes_written - r : 0;
        position_ms_.store(played * 1000ull / kPcmBytesPerSec,
                           std::memory_order_release);
    };

    if (p->ended) {
        update_position();
        if (ring.readable() == 0) advance_to_next();
        return;
    }

    if (!p->read_pipe) return;

    auto on_eof = [&] {
        if (p->bytes_written == 0) {
            if (!fallback_retried_ && !p->retried_fallback && queue_idx_ < queue_.size() &&
                queue_[queue_idx_].rfind("ytsearch1:", 0) == 0) {
                fallback_retried_ = true;
                std::string fb    = queue_[queue_idx_] + " topic";
                log::warn("[yt] retrying with Topic fallback: {}", fb);
                stop_pipe_locked();
                pipe_ = spawn_pipe_locked(fb, queue_idx_);
                if (pipe_) {
                    pipe_->retried_fallback = true;
                    position_ms_.store(0, std::memory_order_release);
                    state_.store(PlaybackState::buffering, std::memory_order_release);
                    drain_title_pipe_blocking_locked(pipe_.get(), 3000);
                    return;
                }
            }
            if (++consecutive_failed_ >= 10) {
                log::warn("[yt] giving up after {} consecutive empty tracks",
                          consecutive_failed_);
                stop_pipe_locked();
                return;
            }
            advance_to_next();
            return;
        }

        consecutive_failed_ = 0;
        p->ended            = true;
        if (p->read_pipe) {
            CloseHandle(p->read_pipe);
            p->read_pipe = nullptr;
        }
    };

    const auto now = std::chrono::steady_clock::now();
    if (ring.readable() > 0) {
        // Keep stall clock from expiring while buffered PCM is still draining.
        p->last_pcm_at = now;
    }

    DWORD avail = 0;
    if (!PeekNamedPipe(p->read_pipe, nullptr, 0, nullptr, &avail, nullptr)) {
        on_eof();
        return;
    }
    if (avail == 0) {
        using namespace std::chrono_literals;
        const std::string_view cur_tok =
            queue_idx_ < queue_.size() ? std::string_view{queue_[queue_idx_]} : std::string_view{"?"};
        if (p->bytes_written == 0 && (now - p->started_at) >= 40s) {
            log::warn("[yt] startup timeout for {} -- skipping/retrying", cur_tok);
            on_eof();
            return;
        }
        if (p->bytes_written > 0 && !p->ended && ring.readable() == 0 &&
            (now - p->last_pcm_at) >= 15s) {
            log::warn("[yt] mid-stream stall for {} -- advancing", cur_tok);
            advance_to_next();
            return;
        }
    }
    while (avail > 0) {
        const std::size_t writable = ring.writable();
        if (writable < 4) break;
        std::size_t want = std::min<std::size_t>(writable, avail);
        if (want > 4096) want = 4096;
        // Force whole stereo S16 frames so the EQ never sees half a sample;
        // the next iteration picks up the byte(s) we left in the pipe.
        want &= ~std::size_t{3};
        if (!want) break;
        std::byte buf[4096];
        DWORD got = 0;
        if (!ReadFile(p->read_pipe, buf, (DWORD)want, &got, nullptr) || got == 0) {
            on_eof();
            return;
        }
        const DWORD aligned = (got / 4u) * 4u;
        if (aligned) {
            eq_.process(reinterpret_cast<int16_t*>(buf), aligned / 4u);
            p->last_pcm_at = std::chrono::steady_clock::now();
        }
        ring.write(buf, aligned);
        p->bytes_written += aligned;
        update_position();
        avail = avail > got ? avail - got : 0;
        if (state_.load(std::memory_order_acquire) == PlaybackState::buffering &&
            ring.readable() > 32 * 1024)
            state_.store(PlaybackState::playing, std::memory_order_release);
    }
    // Even when the read loop didn't run (e.g. ring was full), keep position
    // moving as the mixer drains the ring.
    update_position();
    // Spawn the next-track pipeline once the current pipe has proven viable;
    // its OS pipe buffer fills silently in the background (~5 s of PCM) and is
    // promoted on the next transition.
    maybe_spawn_prefetch_locked();
}

} // namespace fh6::sources
