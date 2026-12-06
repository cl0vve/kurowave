#pragma once

#include "fh6/audio_source.hpp"
#include "fh6/config.hpp"
#include "fh6/playback_dsp.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace fh6::sources {

struct QueueItem {
    std::size_t index         = 0;
    std::string title;
    std::string artist;
    std::uint64_t duration_ms = 0;
};

struct QueueSnapshot {
    std::size_t current_index = 0;
    std::vector<QueueItem> items;
};

// Parse `yt-dlp --flat-playlist --print "%(id)s\t%(title)s\t%(uploader)s\t%(duration)s"`
// output into parallel watch URLs and pre-populated TrackInfo metadata.
std::pair<std::vector<std::string>, std::vector<TrackInfo>>
parse_flat_playlist_lines(std::string_view raw);

// Streams audio via `yt-dlp | ffmpeg -f s16le -ar 48000 -ac 2`. The PCM pipe
// is drained into the ring buffer by pump(). For playlist URLs we resolve the
// item list up front (via --flat-playlist) so next() / previous() can walk it.
class YouTubeMusicSource final : public IAudioSource {
public:
    YouTubeMusicSource(YouTubeMusicConfig cfg, std::filesystem::path ffmpeg_path);
    ~YouTubeMusicSource() override;

    std::string_view name() const noexcept override { return "youtube_music"; }
    std::string_view display_name() const noexcept override { return "YouTube Music"; }

    bool initialize() override;
    void shutdown() noexcept override;

    void play() override;
    void pause() override;
    void stop() override;
    void next() override;
    void previous() override;
    bool skip_next() override;
    bool restart_current() override;
    void pump(RingBuffer& ring) override;

    // URL / playlist to play next.
    void set_target(std::string url);

    // Inject a pre-resolved queue. Used by SpotifySource: each token is a
    // yt-dlp play target (e.g. `ytsearch1:"artist title"`) and the parallel
    // `metas` carry the display title/artist/artwork to show instead of the
    // YouTube-resolved ones. Disables URL-based queue resolution.
    void load_external_queue(std::vector<std::string> tokens, std::vector<TrackInfo> metas);

    void set_shuffle(bool shuffle);
    void set_ffmpeg_path(std::filesystem::path p);
    void set_playback_options(const PlaybackConfig& opts) override;

    QueueSnapshot queue_snapshot() const;
    bool jump_to(std::size_t index);

    TrackInfo current_track() const override;
    PlaybackState playback_state() const noexcept override {
        return state_.load(std::memory_order_acquire);
    }
    AuthState auth_state() const noexcept override { return auth_; }
    std::string auth_instructions() const override;
    SourceCapabilities capabilities() const noexcept override { return {false, true, true}; }

    bool shuffle() const noexcept { return cfg_.shuffle; }

private:
    struct Pipe;

    // mu_ held for all *_locked helpers.
    std::unique_ptr<Pipe> spawn_pipe_locked(std::string_view url, std::size_t for_idx);
    void start_pipe_locked();         // (re)spawn pipe_ for queue_[queue_idx_]
    void stop_pipe_locked();          // drop pipe_ only
    void discard_prefetch_locked() noexcept;
    void resolve_queue_locked();      // populates queue_ from target_url_
    std::size_t next_queue_idx_locked() const noexcept;
    bool promote_prefetch_locked(std::size_t expected_idx);
    void maybe_spawn_prefetch_locked();   // called from pump() once current is healthy
    void drain_title_pipe_locked(Pipe* p);
    void drain_title_pipe_blocking_locked(Pipe* p, unsigned timeout_ms);

    YouTubeMusicConfig cfg_;
    std::filesystem::path ffmpeg_path_;
    std::unique_ptr<Pipe> pipe_;
    std::unique_ptr<Pipe> prefetch_;     // pre-spawned next-track pipeline (or null)

    mutable std::mutex mu_;
    std::string target_url_;
    std::vector<std::string> queue_;     // canonical watch URLs in current playback order
    std::size_t queue_idx_ = 0;
    std::string queue_built_for_;        // value of target_url_ when queue_ was resolved
    bool external_queue_ = false;        // queue injected (Spotify) — skip URL resolution
    std::vector<TrackInfo> queue_meta_;  // parallel to queue_ when external (display info)
    std::atomic<uint64_t> position_ms_{0};
    int consecutive_failed_ = 0;        // tracks-in-a-row that produced 0 PCM bytes
    bool fallback_retried_  = false;    // Topic fallback tried for current queue_idx_
    AuthState auth_ = AuthState::none_required;
    std::atomic<PlaybackState> state_{PlaybackState::stopped};

    EqualizerStage eq_;
    std::atomic<bool> volume_norm_{true};
    std::atomic<bool> prebuffer_next_{true};
};

} // namespace fh6::sources
