#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace airwave {

// Lightweight PI-controlled cubic Hermite resampler for stereo interleaved float PCM.
// Uses a 2-sample lookahead tail so interpolation is strictly C1-continuous across
// every 5 ms block boundary (zero clicking / zero 200 Hz edge artifacts).
class DriftResampler {
public:
    explicit DriftResampler(double sample_rate = 48000.0)
        : sample_rate_(sample_rate) {}

    void reset() {
        history_.fill({0.0f, 0.0f});
        tail_.fill({0.0f, 0.0f});
        has_tail_ = false;
        frac_ = 0.0;
        integral_err_ = 0.0;
        current_ratio_ = 1.0;
    }

    // Positive error (buffer fuller than target) -> ratio > 1.0 (consume slightly faster).
    // Negative error (buffer emptier than target) -> ratio < 1.0 (consume slightly slower).
    double update_ratio(double current_frames, double target_frames) noexcept {
        const double err = current_frames - target_frames;
        const double deadband = 48.0; // ±1.0 ms deadband for rock-steady pitch
        double effective_err = 0.0;
        if (err > deadband) effective_err = err - deadband;
        else if (err < -deadband) effective_err = err + deadband;

        const double norm_err = effective_err / sample_rate_;
        constexpr double kP = 0.03;
        constexpr double kI = 0.0004;
        constexpr double kMaxTrim = 0.0012; // ±0.12% (completely inaudible)

        integral_err_ = std::clamp(integral_err_ + norm_err, -2.0, 2.0);
        const double trim = std::clamp(kP * norm_err + kI * integral_err_, -kMaxTrim, kMaxTrim);

        const double desired = 1.0 + trim;
        current_ratio_ += (desired - current_ratio_) * 0.04;
        return current_ratio_;
    }

    double current_ratio() const noexcept { return current_ratio_; }

    // Processes `in_frames` stereo frames with 2-frame lookahead for click-free cubic splines.
    size_t process_stereo(
        const float* in,
        size_t in_frames,
        float* out,
        size_t out_cap_frames) noexcept
    {
        if (in_frames == 0 || out_cap_frames == 0) return 0;

        // First call primes the 2-frame lookahead buffer cleanly
        if (!has_tail_) {
            if (in_frames < 2) {
                tail_[0] = {in[0], in[1]};
                tail_[1] = {in[0], in[1]};
                has_tail_ = true;
                return 0;
            }
            tail_[0] = {in[(in_frames - 2) * 2], in[(in_frames - 2) * 2 + 1]};
            tail_[1] = {in[(in_frames - 1) * 2], in[(in_frames - 1) * 2 + 1]};
            has_tail_ = true;
            // On very first block, emit frames [0 .. in_frames - 2)
            return process_window(in, in_frames, 0, out, out_cap_frames, /*include_tail=*/false);
        }

        // Subsequent calls prepend previous 2 tail frames so `in[in_frames-2..in_frames-1]`
        // serve as true lookahead for the next call.
        const size_t emitted = process_window(in, in_frames, 2, out, out_cap_frames, /*include_tail=*/true);

        if (in_frames >= 2) {
            tail_[0] = {in[(in_frames - 2) * 2], in[(in_frames - 2) * 2 + 1]};
            tail_[1] = {in[(in_frames - 1) * 2], in[(in_frames - 1) * 2 + 1]};
        } else {
            tail_[0] = tail_[1];
            tail_[1] = {in[0], in[1]};
        }
        return emitted;
    }

private:
    size_t process_window(
        const float* in,
        size_t in_frames,
        size_t tail_count,
        float* out,
        size_t out_cap_frames,
        bool include_tail) noexcept
    {
        const auto saved_tail = tail_;
        const size_t total = tail_count + in_frames;
        // Stop 2 frames before the end so y3 = sample_at(i1 + 2) is ALWAYS real audio!
        const double limit = static_cast<double>(total > 2 ? total - 2 : 0);

        auto sample_at = [&](int idx, int ch) noexcept -> float {
            if (idx < 0) {
                const int hidx = 4 + idx;
                if (hidx >= 0 && hidx < 4) {
                    return history_[static_cast<size_t>(hidx)][static_cast<size_t>(ch)];
                }
                return include_tail ? saved_tail[0][static_cast<size_t>(ch)] : in[ch];
            }
            const size_t uidx = static_cast<size_t>(idx);
            if (include_tail && uidx < 2) {
                return saved_tail[uidx][static_cast<size_t>(ch)];
            }
            const size_t in_idx = include_tail ? (uidx - 2) : uidx;
            const size_t clamped = std::min(in_idx, in_frames - 1);
            return in[clamped * 2 + ch];
        };

        const double step = current_ratio_;
        double pos = frac_;
        size_t out_count = 0;

        while (out_count < out_cap_frames && pos < limit) {
            const int i1 = static_cast<int>(std::floor(pos));
            const float t = static_cast<float>(pos - static_cast<double>(i1));

            for (int ch = 0; ch < 2; ++ch) {
                const float y0 = sample_at(i1 - 1, ch);
                const float y1 = sample_at(i1, ch);
                const float y2 = sample_at(i1 + 1, ch);
                const float y3 = sample_at(i1 + 2, ch);
                out[out_count * 2 + ch] = hermite(y0, y1, y2, y3, t);
            }
            ++out_count;
            pos += step;
        }

        frac_ = pos - limit;

        // Shift the 4 samples right before `limit` into history_
        for (int offset = 4; offset >= 1; --offset) {
            const int idx = static_cast<int>(limit) - offset;
            history_[4 - static_cast<size_t>(offset)] = {sample_at(idx, 0), sample_at(idx, 1)};
        }

        return out_count;
    }

    static float hermite(float y0, float y1, float y2, float y3, float t) noexcept {
        const float a0 = -0.5f * y0 + 1.5f * y1 - 1.5f * y2 + 0.5f * y3;
        const float a1 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
        const float a2 = -0.5f * y0 + 0.5f * y2;
        const float a3 = y1;
        return ((a0 * t + a1) * t + a2) * t + a3;
    }

    double sample_rate_;
    std::array<std::array<float, 2>, 4> history_{};
    std::array<std::array<float, 2>, 2> tail_{};
    bool has_tail_ = false;
    double frac_ = 0.0;
    double integral_err_ = 0.0;
    double current_ratio_ = 1.0;
};

} // namespace airwave
