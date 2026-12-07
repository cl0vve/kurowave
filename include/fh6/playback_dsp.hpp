#pragma once

#include "fh6/config.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>

namespace fh6 {

// ReplayGain clean_max: gain_lin = 10^(dB/20),
// clamped against (peak * gain_lin) with a 0.88 (-1.1 dB) headroom budget.
// Returns the multiplier to apply per sample. coef==1.0f means identity.
inline float compute_loudness_correction(float gain_db, float peak_lin,
                                         float pre_gain = 1.0f) noexcept {
    if (!std::isfinite(gain_db) || !std::isfinite(peak_lin) || peak_lin <= 0.0f ||
        pre_gain < 1.0f)
        return 1.0f;
    const float lin      = std::pow(10.0f, gain_db / 20.0f);
    const float headroom = 0.88f / (peak_lin * lin);
    return std::min(headroom, std::max(lin, pre_gain));
}

// Scan a file (FLAC/OGG/Opus Vorbis comments, MP3 ID3v2 TXXX) for
// REPLAYGAIN_TRACK_GAIN / REPLAYGAIN_TRACK_PEAK. out_gain_db/out_peak left
// untouched (still NaN) if not found. Reads at most 256 KiB.
void parse_replaygain_file(const std::filesystem::path& path, float& out_gain_db,
                           float& out_peak_lin) noexcept;

// 5-band RBJ biquad EQ (60 Hz low-shelf, 250 Hz / 1 kHz / 4 kHz peaking, 12 kHz high-shelf).
// Coefs are recomputed only when set_options() bumps the version, so audio-thread
// processing stays allocation-free and lock-free in the steady state.
class EqualizerStage {
public:
    static constexpr std::size_t kBands = 5;

    void set_options(bool enabled, const std::array<float, kBands>& bands,
                     float sample_rate_hz) {
        std::scoped_lock lk{mu_};
        pending_.enabled = enabled;
        pending_.bands   = bands;
        pending_.fs      = sample_rate_hz > 100.0f ? sample_rate_hz : 48000.0f;
        version_.fetch_add(1, std::memory_order_release);
    }

    void process_float(float* interleaved_stereo, std::size_t frames) noexcept {
        sync_if_needed();
        if (!active_.enabled || !interleaved_stereo || frames == 0) return;

        for (std::size_t i = 0; i < frames; ++i) {
            float l = interleaved_stereo[2 * i + 0] * pre_gain_;
            float r = interleaved_stereo[2 * i + 1] * pre_gain_;
            for (auto& f : filters_) {
                l = process_one(f, l, f.z1l, f.z2l);
                r = process_one(f, r, f.z1r, f.z2r);
            }
            if (!std::isfinite(l) || !std::isfinite(r)) {
                reset_states();
                l = 0.0f;
                r = 0.0f;
            }
            interleaved_stereo[2 * i + 0] = l;
            interleaved_stereo[2 * i + 1] = r;
        }
    }

    void process(int16_t* samples, std::size_t frames) noexcept {
        sync_if_needed();
        if (!active_.enabled || !samples || frames == 0) return;

        for (std::size_t i = 0; i < frames; ++i) {
            float l = static_cast<float>(samples[2 * i + 0]) * (1.0f / 32768.0f) * pre_gain_;
            float r = static_cast<float>(samples[2 * i + 1]) * (1.0f / 32768.0f) * pre_gain_;
            for (auto& f : filters_) {
                l = process_one(f, l, f.z1l, f.z2l);
                r = process_one(f, r, f.z1r, f.z2r);
            }
            if (!std::isfinite(l) || !std::isfinite(r)) {
                reset_states();
                l = 0.0f;
                r = 0.0f;
            }
            samples[2 * i + 0] = clamp16(l);
            samples[2 * i + 1] = clamp16(r);
        }
    }

private:
    struct Biquad {
        float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
        float z1l = 0, z2l = 0, z1r = 0, z2r = 0;
    };
    struct Snap {
        bool enabled = false;
        std::array<float, kBands> bands{};
        float fs = 48000.0f;
    };

    void sync_if_needed() noexcept {
        static constexpr std::array<float, kBands> kBandFreqs = {100.0f, 250.0f, 1000.0f,
                                                                 4000.0f, 8000.0f};
        static constexpr float kPi         = 3.14159265358979323846f;
        static constexpr float kShelfSlope = 0.70710678f;

        if (version_.load(std::memory_order_acquire) == applied_version_) return;
        std::unique_lock lk{mu_, std::try_to_lock};
        if (!lk.owns_lock()) return;

        const bool was_enabled = active_.enabled;
        const float prev_fs    = active_.fs;
        active_                = pending_;
        applied_version_       = version_.load(std::memory_order_relaxed);
        lk.unlock();

        // Gentle float-domain headroom compensation: lets boosts raise band energy
        // noticeably while leaving soft_clip() to round off rare peaks.
        float max_boost = 0.0f;
        for (float b : active_.bands) max_boost = std::max(max_boost, b);
        const float trim_db = std::min(4.0f, max_boost * 0.35f);
        pre_gain_           = trim_db > 0.0f ? std::pow(10.0f, -trim_db / 20.0f) : 1.0f;

        const bool reset_mem = !was_enabled || active_.fs != prev_fs;
        for (std::size_t i = 0; i < kBands; ++i) {
            if (i == 0) {
                set_low_shelf(filters_[i], active_.fs, kBandFreqs[i], active_.bands[i],
                              kShelfSlope, kPi);
            } else if (i == kBands - 1) {
                set_high_shelf(filters_[i], active_.fs, kBandFreqs[i], active_.bands[i],
                               kShelfSlope, kPi);
            } else {
                set_peaking(filters_[i], active_.fs, kBandFreqs[i], active_.bands[i], 1.0f, kPi);
            }
            if (reset_mem) {
                filters_[i].z1l = filters_[i].z2l = 0.0f;
                filters_[i].z1r = filters_[i].z2r = 0.0f;
            }
        }
    }

    void reset_states() noexcept {
        for (auto& f : filters_) {
            f.z1l = f.z2l = 0.0f;
            f.z1r = f.z2r = 0.0f;
        }
    }

    static void set_peaking(Biquad& f, float fs, float f0, float gain_db,
                            float Q, float pi) noexcept {
        const float A     = std::pow(10.0f, gain_db / 40.0f);
        const float w0    = 2.0f * pi * f0 / fs;
        const float cw    = std::cos(w0);
        const float sw    = std::sin(w0);
        const float alpha = sw / (2.0f * Q);
        const float a0    = 1.0f + alpha / A;
        f.b0              = (1.0f + alpha * A) / a0;
        f.b1              = (-2.0f * cw)       / a0;
        f.b2              = (1.0f - alpha * A) / a0;
        f.a1              = (-2.0f * cw)       / a0;
        f.a2              = (1.0f - alpha / A) / a0;
    }

    static void set_low_shelf(Biquad& f, float fs, float f0, float gain_db,
                              float Q, float pi) noexcept {
        const float A     = std::pow(10.0f, gain_db / 40.0f);
        const float w0    = 2.0f * pi * f0 / fs;
        const float cw    = std::cos(w0);
        const float sw    = std::sin(w0);
        const float alpha = sw / (2.0f * Q);
        const float tsaa  = 2.0f * std::sqrt(A) * alpha;
        const float a0    = (A + 1.0f) + (A - 1.0f) * cw + tsaa;
        f.b0              = (A * ((A + 1.0f) - (A - 1.0f) * cw + tsaa)) / a0;
        f.b1              = (2.0f * A * ((A - 1.0f) - (A + 1.0f) * cw)) / a0;
        f.b2              = (A * ((A + 1.0f) - (A - 1.0f) * cw - tsaa)) / a0;
        f.a1              = (-2.0f * ((A - 1.0f) + (A + 1.0f) * cw))    / a0;
        f.a2              = ((A + 1.0f) + (A - 1.0f) * cw - tsaa)        / a0;
    }

    static void set_high_shelf(Biquad& f, float fs, float f0, float gain_db,
                               float Q, float pi) noexcept {
        const float A     = std::pow(10.0f, gain_db / 40.0f);
        const float w0    = 2.0f * pi * f0 / fs;
        const float cw    = std::cos(w0);
        const float sw    = std::sin(w0);
        const float alpha = sw / (2.0f * Q);
        const float tsaa  = 2.0f * std::sqrt(A) * alpha;
        const float a0    = (A + 1.0f) - (A - 1.0f) * cw + tsaa;
        f.b0              = (A * ((A + 1.0f) + (A - 1.0f) * cw + tsaa))  / a0;
        f.b1              = (-2.0f * A * ((A - 1.0f) + (A + 1.0f) * cw)) / a0;
        f.b2              = (A * ((A + 1.0f) + (A - 1.0f) * cw - tsaa))  / a0;
        f.a1              = (2.0f * ((A - 1.0f) - (A + 1.0f) * cw))      / a0;
        f.a2              = ((A + 1.0f) - (A - 1.0f) * cw - tsaa)         / a0;
    }

    static float process_one(const Biquad& f, float x, float& z1, float& z2) noexcept {
        const float y = f.b0 * x + z1;
        z1            = f.b1 * x - f.a1 * y + z2;
        z2            = f.b2 * x - f.a2 * y;
        return y;
    }
    static int16_t clamp16(float v) noexcept {
        v *= 32768.0f;
        if (v >  32767.0f) return  32767;
        if (v < -32768.0f) return -32768;
        return static_cast<int16_t>(v);
    }

    std::mutex mu_;
    std::atomic<uint64_t> version_{0};
    uint64_t applied_version_ = ~uint64_t{0};
    Snap pending_;
    Snap active_;
    float pre_gain_ = 1.0f;   // gentle headroom trim so boosts punch cleanly
    std::array<Biquad, kBands> filters_{};
};

} // namespace fh6
