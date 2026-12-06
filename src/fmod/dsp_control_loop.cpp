#include "fh6/fmod/dsp_control_loop.hpp"
#include "fh6/fmod/radio_discovery.hpp"
#include "fh6/audio_source.hpp"
#include "fh6/audio_source_manager.hpp"
#include "fh6/log.hpp"

#include <windows.h>

#include <chrono>
#include <cstring>

namespace fh6::fmod_bridge {

namespace {
using namespace std::chrono_literals;
constexpr auto kTick           = 20ms;
constexpr auto kDiscoveryRetry = 5s;

// Ticks of no read_callback progress (while the source is producing PCM)
// before we conclude the game tore the radio channel down. 1s @ 20ms.
constexpr int kStaleTickThreshold = 50;

// Frozen-read ticks before treating the station as genuinely silenced
// (pause menu, rewind) and pausing HUD metadata updates. 3.5s @ 20ms.
constexpr int kInaudibleTicks = 175;

// Minimum gap between two off/on station toggles. The toggle blocks ~300ms
// and the game needs a moment to reallocate the channel, so we leave it well
// alone in between rather than thrashing the radio.
constexpr auto kRetuneCooldown = 6s;

// SoundName of the placeholder sample our DSP overwrites. Matches the carrier
// shipped by the radio-mod media overlay; if absent, we fall back to the
// first chain-valid instance so a stale overlay doesn't silently break audio.
constexpr const char* kTargetSoundName = "HZ6_R9_PeterBroderick_EyesClosedandTraveling";
} // namespace

ControlLoop::ControlLoop(DSPBridge& bridge, const PEImage& img, PlaybackConfig initial_playback,
                         float configured_gain)
    : bridge_{bridge}, img_{img}, configured_gain_{configured_gain}, game_state_{img},
      playback_opts_{std::make_shared<const PlaybackConfig>(std::move(initial_playback))},
      thread_{[this](const std::stop_token& tok) { run(tok); }} {}

void ControlLoop::push_playback_options(PlaybackConfig opts) {
    auto next = std::make_shared<const PlaybackConfig>(std::move(opts));
    std::lock_guard lock{playback_opts_mtx_};
    playback_opts_ = std::move(next);
}

ControlLoop::~ControlLoop() {
    thread_.request_stop();
    if (thread_.joinable()) thread_.join();
}

void ControlLoop::run(const std::stop_token& tok) {
    log::info("[ctrl] control loop started");

    // Keep trying to discover the radio system for as long as the game runs.
    // There is deliberately no fixed budget: a player may sit in menus or stay
    // AFK for a long time before ever tuning to our station. If we gave up, the
    // control loop would exit permanently and no audio would ever play until
    // the game (and version.dll) restarts -- restarting the desktop app does
    // not help, since the loop lives in the injected DLL. Discovery is cheap (a
    // heap scan every few seconds) and stops the instant the target is found.
    bool acquired          = false;
    int discovery_attempts = 0;
    while (!tok.stop_requested()) {
        if (acquire_target()) {
            acquired = true;
            break;
        }
        // Every 6 misses (~30s), nudge the game with an off->on station toggle
        // so it instantiates the RadioStreamFmod structures if stuck.
        if (++discovery_attempts % 6 == 0) {
            log::info("[ctrl] initial discovery stalled; auto-cycling station to force initialization...");
            game_state_.retune_streamer_station();
        }
        for (auto t = std::chrono::steady_clock::now() + kDiscoveryRetry;
             std::chrono::steady_clock::now() < t && !tok.stop_requested();)
            std::this_thread::sleep_for(kTick);
    }
    if (!acquired) return;   // reached only when stop was requested (shutdown)

    // The radio HUD reads from the SampleProperties slots at a much lower
    // rate than the audio mixer. 4 Hz is more than enough and keeps the
    // memory writes off the hot path.
    constexpr int kMetaEveryNTicks = 12; // ~240 ms at the 20 ms tick rate.
    int meta_tick                  = 0;

    auto next = std::chrono::steady_clock::now();
    while (!tok.stop_requested()) {
        const auto loop_now = std::chrono::steady_clock::now();
        if (next < loop_now) next = loop_now;
        next += kTick;
        bridge_.retarget_if_needed();
        bridge_.manager().pump_once();

        if (++meta_tick >= kMetaEveryNTicks) {
            meta_tick = 0;
            auto disc = discover_radio_instances(img_);
            if (const RadioInstance* current = select_instance(disc)) {
                if (current->radio_stream != bridge_.radio_stream() &&
                    bridge_.channel_handle_alive(current->radio_stream)) {
                    void* sys = resolve_fmod_system(img_, current->radio_stream);
                    if (!sys) sys = bridge_.fmod_system();
                    if (sys) {
                        bridge_.set_target(*current, sys);
                        meta_.set_target(current->sample_props_body);
                        bridge_.retarget_if_needed();
                        stale_ticks_ = 0;
                        log::info("[ctrl] switched carrier -> RadioStreamFmod @0x{:X} SoundName=\"{}\"",
                                  reinterpret_cast<uintptr_t>(current->radio_stream),
                                  current->sound_name);
                    }
                }
                if (radio_audible_) {
                    meta_.set_target(current->sample_props_body);
                    push_metadata();
                }
            } else if (radio_audible_) {
                push_metadata();
            }
        }

        // Staleness watchdog: while a source is actively producing audio,
        // FMOD's mixer should be invoking our read_callback every tick. If
        // call_count() freezes for ~1s, first check whether FH6 rotated onto
        // another live carrier slot; only cycle off/on if no live channel remains.
        auto* active          = bridge_.manager().active();
        const bool busy       = active && (active->playback_state() == PlaybackState::playing ||
                                           active->playback_state() == PlaybackState::buffering);
        const std::uint64_t c = bridge_.call_count();
        if (busy && c == prev_calls_) {
            if (++stale_ticks_ >= kStaleTickThreshold) {
                stale_ticks_ = 0;
                auto disc = discover_radio_instances(img_);
                const RadioInstance* current = select_instance(disc);
                const bool channel_live =
                    current && bridge_.channel_handle_alive(current->radio_stream);
                if (channel_live) {
                    if (current->radio_stream != bridge_.radio_stream()) {
                        acquire_target();
                        bridge_.retarget_if_needed();
                    }
                } else {
                    const auto now = std::chrono::steady_clock::now();
                    if (now - last_retune_ >= kRetuneCooldown &&
                        game_state_.read().on_target_station &&
                        game_state_.retune_streamer_station()) {
                        last_retune_ = now;
                        acquire_target();
                    }
                }
            }
        } else {
            stale_ticks_ = 0;
        }

        if (active && busy) {
            if (active != audible_source_) {
                audible_source_ = active;
                idle_ticks_     = 0;
                audible_primed_ = false;
                radio_audible_  = true;
            }
            if (c != prev_calls_) {
                idle_ticks_     = 0;
                audible_primed_ = true;
            } else if (audible_primed_) {
                ++idle_ticks_;
            }
            radio_audible_ = idle_ticks_ < kInaudibleTicks;
        } else {
            idle_ticks_     = 0;
            audible_primed_ = false;
            radio_audible_  = true;
            audible_source_ = nullptr;
        }

        run_playback_state_machines(std::chrono::steady_clock::now());
        poll_media_hotkeys(std::chrono::steady_clock::now());
        prev_calls_ = c;

        const float target = [this, active] {
            if (!active) return 0.0f;
            switch (active->playback_state()) {
                case PlaybackState::playing:
                case PlaybackState::buffering:
                    return configured_gain_.load(std::memory_order_acquire);
                default: return 0.0f;
            }
        }();
        // 1-pole low-pass at ~100 ms so play/pause fades smoothly.
        const float cur = bridge_.gain();
        float next_g    = cur + (target - cur) * 0.1f;
        if (std::abs(next_g - cur) < 1e-4f) next_g = target;
        bridge_.set_gain(next_g);

        std::this_thread::sleep_until(next);
    }
    log::info("[ctrl] control loop exiting");
}

bool ControlLoop::acquire_target() noexcept {
    auto disc                   = discover_radio_instances(img_);
    const RadioInstance* chosen = select_instance(disc);
    if (!chosen) return false;
    if (chosen->sound_name != kTargetSoundName)
        log::info(R"([ctrl] using active carrier "{}" instead of "{}")",
                  chosen->sound_name, kTargetSoundName);

    void* fmod_system = resolve_fmod_system(img_, chosen->radio_stream);
    if (!fmod_system) {
        log::warn("[ctrl] FMOD SystemI resolution failed");
        return false;
    }
    bridge_.set_target(*chosen, fmod_system);
    meta_.set_target(chosen->sample_props_body);
    log::info("[ctrl] targeting RadioStreamFmod @0x{:X} SoundName=\"{}\" SystemI*=0x{:X}",
              reinterpret_cast<uintptr_t>(chosen->radio_stream), chosen->sound_name,
              reinterpret_cast<uintptr_t>(fmod_system));
    return true;
}

const RadioInstance* select_radio_instance(
    const DiscoveryResult& disc,
    const std::function<bool(std::byte*)>& is_alive) noexcept {
    const RadioInstance* live_fallback = nullptr;
    const RadioInstance* target        = nullptr;
    const RadioInstance* fallback      = nullptr;
    for (const auto& i : disc.instances) {
        const bool is_target = i.sound_name == kTargetSoundName;
        const bool alive     = is_alive && is_alive(i.radio_stream);
        // Prefer any live audio carrier so track transitions across FH6's
        // stock multi-track Streamer Mode playlist re-attach immediately.
        if (is_target && alive) return &i;
        if (alive && !live_fallback) live_fallback = &i;
        if (is_target && !target) target = &i;
        if (!fallback) fallback = &i;
    }
    if (live_fallback) return live_fallback;
    return target ? target : fallback;
}

const RadioInstance* ControlLoop::select_instance(const DiscoveryResult& disc) const noexcept {
    return select_radio_instance(
        disc, [this](std::byte* rs) { return bridge_.channel_handle_alive(rs); });
}

void ControlLoop::run_playback_state_machines(time_point now) noexcept {
    using namespace std::chrono_literals;
    // Debounce constants. 45 s ignores spurious race-flag flips during
    // loading screens; the 5 s race-restart window stays separate from the
    // 45 s race-start floor so a quick restart-then-engage still dispatches.
    constexpr auto kQuickSkipWindow     = 1000ms;
    constexpr auto kSpircCooldown       = 1500ms;
    constexpr auto kRaceStartDebounce   = 45s;
    constexpr auto kRaceRestartDebounce = 5s;

    std::shared_ptr<const PlaybackConfig> opts;
    {
        std::lock_guard lock{playback_opts_mtx_};
        opts = playback_opts_;
    }
    if (!opts) return;
    auto* active = bridge_.manager().active();
    if (!active) {
        prev_r10_ = prev_race_ = prev_race_restart_ = false;
        quick_skip_armed_ = false;
        return;
    }

    const auto game = game_state_.read();
    // R10 = "user is currently tuned to our station" via FH6 game state, NOT
    // FMOD channel aliveness. FMOD flaps the channel during race scene
    // transitions even though the user stayed on our station, which used to
    // trip a phantom quickStationSkip on every race start.
    const bool r10 = game.on_target_station;
    auto& ring     = bridge_.manager().ring();

    // --- raceStartPlayback (race_active edge, gated by R10 + debounces) ---
    const bool race_edge_in    = game.race_active && !prev_race_;
    const bool restart_edge_in = game.race_restart && !prev_race_restart_;
    const bool race_event      = (race_edge_in || restart_edge_in) && r10;
    const auto race_debounce   = restart_edge_in ? kRaceRestartDebounce : kRaceStartDebounce;
    if (race_event && now - last_race_event_ >= race_debounce &&
        now - last_skip_cmd_ >= kSpircCooldown) {
        const auto& mode    = opts->race_start_playback;
        const char* outcome = "keeping current position";
        bool fired          = false;
        if (mode == "next") {
            fired   = active->skip_next();
            outcome = fired ? "advanced to next track" : "could not advance queue";
        } else if (mode == "restart") {
            fired   = active->restart_current();
            outcome = fired ? "restarted current track" : "could not restart current track";
        }
        if (fired) {
            ring.drain();
            last_skip_cmd_ = now;
        }
        last_race_event_ = now;
        log::info("[ctrl] race {} -- {}", restart_edge_in ? "restarted" : "started", outcome);
    }
    prev_race_         = game.race_active;
    prev_race_restart_ = game.race_restart;

    // --- quickStationSkip (R10 edge) ---
    if (prev_r10_ && !r10) {
        last_r10_off_ = now;
        if (opts->quick_station_skip) quick_skip_armed_ = true;
    } else if (!prev_r10_ && r10) {
        if (quick_skip_armed_ && now - last_r10_off_ <= kQuickSkipWindow &&
            now - last_skip_cmd_ >= kSpircCooldown) {
            if (active->skip_next()) {
                ring.drain();
                last_skip_cmd_ = now;
                log::info("[ctrl] quick station return -- advanced to next track");
            }
        }
        quick_skip_armed_ = false;
    }
    prev_r10_ = r10;
}

void ControlLoop::poll_media_hotkeys(time_point now) noexcept {
    using namespace std::chrono_literals;
    constexpr auto kMediaKeyCooldown = 300ms;

    std::shared_ptr<const PlaybackConfig> opts;
    {
        std::lock_guard lock{playback_opts_mtx_};
        opts = playback_opts_;
    }
    if (!opts || !opts->media_hotkeys) {
        prev_key_pp_ = prev_key_next_ = prev_key_prev_ = false;
        return;
    }

    auto* active = bridge_.manager().active();
    if (!active) return;

    const bool down_pp   = (GetAsyncKeyState(VK_MEDIA_PLAY_PAUSE) & 0x8000) != 0;
    const bool down_next = (GetAsyncKeyState(VK_MEDIA_NEXT_TRACK) & 0x8000) != 0;
    const bool down_prev = (GetAsyncKeyState(VK_MEDIA_PREV_TRACK) & 0x8000) != 0;

    if (now - last_media_key_ >= kMediaKeyCooldown) {
        if (down_pp && !prev_key_pp_) {
            last_media_key_ = now;
            const auto st = active->playback_state();
            if (st == PlaybackState::playing || st == PlaybackState::buffering) {
                active->pause();
                log::info("[ctrl] media hotkey: pause");
            } else {
                active->play();
                log::info("[ctrl] media hotkey: play");
            }
        } else if (down_next && !prev_key_next_) {
            last_media_key_ = now;
            active->next();
            bridge_.manager().ring().drain();
            log::info("[ctrl] media hotkey: next");
        } else if (down_prev && !prev_key_prev_) {
            last_media_key_ = now;
            active->previous();
            bridge_.manager().ring().drain();
            log::info("[ctrl] media hotkey: previous");
        }
    }

    prev_key_pp_   = down_pp;
    prev_key_next_ = down_next;
    prev_key_prev_ = down_prev;
}

void ControlLoop::push_metadata() noexcept {
    auto* a = bridge_.manager().active();
    if (!a) {
        meta_.update("KuroWave", "Idle");
        return;
    }
    TrackInfo info;
    try {
        info = a->current_track();
    } catch (...) {
        return;
    }

    std::shared_ptr<const PlaybackConfig> opts;
    {
        std::lock_guard lock{playback_opts_mtx_};
        opts = playback_opts_;
    }
    const bool show_notif = opts && opts->show_track_notification;

    if (show_notif) {
        // Song title written to DisplayName: game treats it as a station name
        // change and shows the notification banner on every track.
        std::string title  = !info.title.empty() ? info.title : std::string{a->display_name()};
        std::string artist = info.artist;
        if (artist.empty()) {
            switch (a->playback_state()) {
                case PlaybackState::playing:   artist = "Playing"; break;
                case PlaybackState::buffering: artist = "Buffering"; break;
                case PlaybackState::paused:    artist = "Paused"; break;
                case PlaybackState::stopped:   artist = "Stopped"; break;
            }
        }
        meta_.update(title, artist);
    } else {
        // Keep DisplayName fixed so the game never sees a "station change" and
        // the notification banner stays silent between tracks. Song info is
        // combined into the subtitle (artist) slot instead.
        std::string combined;
        const std::string& title  = info.title;
        const std::string& artist = info.artist;
        if (!title.empty() && !artist.empty())
            combined = title + " - " + artist;
        else if (!title.empty())
            combined = title;
        else if (!artist.empty())
            combined = artist;
        else {
            switch (a->playback_state()) {
                case PlaybackState::playing:   combined = "Playing"; break;
                case PlaybackState::buffering: combined = "Buffering"; break;
                case PlaybackState::paused:    combined = "Paused"; break;
                case PlaybackState::stopped:   combined = "Stopped"; break;
            }
        }
        meta_.update("KuroWave", combined);
    }
}

} // namespace fh6::fmod_bridge
