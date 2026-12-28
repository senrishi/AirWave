#pragma once

#include "protocol.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace airwave {

// Slot-based adaptive jitter buffer with deduplication for piggyback-redundant Opus frames.
//
// Key design rule for glitch-free 2.4 GHz Wi-Fi:
//   - NEVER synthesize PLC eagerly for a missing packet while the playback ring buffer
//     still has healthy headroom. Pass `allow_conceal = false` whenever the output ring
//     buffer still holds enough audio so delayed packets and piggyback copies (`seq+1`,
//     `seq+2`) have full time to arrive and recover with 0 ms glitch.
//   - Only fall back to PLC when:
//       1) `allow_conceal` is true (output buffer is actually running low), OR
//       2) A missing frame is older than the piggyback + target window (permanently lost).
class JitterBuffer {
public:
    static constexpr size_t kSlotCount = 64; // power of 2 = 320 ms window @ 5 ms/frame
    static constexpr size_t kSlotMask = kSlotCount - 1;

    enum class PopStatus {
        Wait,
        HasFrame,
        UseFec,
        UsePlc,
    };

    struct FrameSlot {
        bool occupied = false;
        uint32_t seq = 0;
        uint16_t len = 0;
        std::array<uint8_t, kMaxOpusFrameBytes> data{};
    };

    struct PopResult {
        PopStatus status = PopStatus::Wait;
        uint32_t seq = 0;
        const uint8_t* data = nullptr;
        uint16_t len = 0;
    };

    struct Stats {
        uint64_t frames_inserted = 0;
        uint64_t duplicates_ignored = 0;
        uint64_t recovered_by_redundancy = 0;
        uint64_t late_dropped = 0;
        uint64_t fec_used = 0;
        uint64_t plc_used = 0;
        uint64_t resets = 0;
        double jitter_ms = 0.0;
        double target_delay_ms = 35.0;
    };

    explicit JitterBuffer(uint32_t base_target_ms = 25, bool enable_fec = false)
        : base_target_ms_(static_cast<double>(std::clamp<uint32_t>(base_target_ms, 5, 100))),
          adaptive_target_ms_(base_target_ms_),
          enable_fec_(enable_fec) {}

    void set_base_target_ms(uint32_t ms) {
        base_target_ms_ = static_cast<double>(std::clamp<uint32_t>(ms, 5, 100));
        if (adaptive_target_ms_ < base_target_ms_) {
            adaptive_target_ms_ = base_target_ms_;
        }
    }

    uint32_t target_frames() const {
        const double ms = std::clamp(adaptive_target_ms_, base_target_ms_, 100.0);
        const long min_frames = (base_target_ms_ < 10.0) ? 1L : 2L;
        return static_cast<uint32_t>(std::max<long>(min_frames, std::lround(ms / static_cast<double>(kFrameDurationMs))));
    }

    void reset() {
        for (auto& s : slots_) {
            s.occupied = false;
            s.len = 0;
        }
        started_ = false;
        primed_ = false;
        next_pop_seq_ = 0;
        highest_seq_ = 0;
        has_transit_ = false;
        last_transit_ = 0;
        jitter_ms_ = 0.0;
        adaptive_target_ms_ = base_target_ms_;
        consecutive_missing_ = 0;
        stats_.jitter_ms = 0.0;
        stats_.target_delay_ms = adaptive_target_ms_;
        stats_.resets++;
    }

    // RFC 3550-style interarrival jitter estimator tuned for 2.4 GHz spikes.
    void update_arrival_jitter(uint32_t arrival_ms, uint32_t sender_ts_ms) {
        const int32_t transit = static_cast<int32_t>(arrival_ms - sender_ts_ms);
        if (!has_transit_) {
            has_transit_ = true;
            last_transit_ = transit;
            return;
        }
        const int32_t diff = std::abs(transit - last_transit_);
        last_transit_ = transit;
        const double d = static_cast<double>(std::min<int32_t>(diff, 150));

        // Fast attack on jitter spikes, gentle decay when air clears
        if (d > jitter_ms_) {
            jitter_ms_ += (d - jitter_ms_) * 0.20;
        } else {
            jitter_ms_ += (d - jitter_ms_) * (1.0 / 64.0);
        }

        const double desired = std::clamp(base_target_ms_ + jitter_ms_ * 1.2, base_target_ms_, 90.0);
        if (desired > adaptive_target_ms_) {
            adaptive_target_ms_ += (desired - adaptive_target_ms_) * 0.15;
        } else {
            adaptive_target_ms_ += (desired - adaptive_target_ms_) * 0.01;
        }
        stats_.jitter_ms = jitter_ms_;
        stats_.target_delay_ms = adaptive_target_ms_;
    }

    // Insert a single Opus frame. `is_redundant` is true for seq-1 / seq-2 piggybacked copies.
    void insert_frame(uint32_t seq, const uint8_t* data, uint16_t len, bool is_redundant = false) {
        if (len == 0 || len > kMaxOpusFrameBytes || data == nullptr) return;

        if (!started_) {
            started_ = true;
            primed_ = false;
            next_pop_seq_ = seq;
            highest_seq_ = seq;
        } else {
            // Detect stream restart or huge jump (> 1.5s)
            const int32_t dist_from_high = seq_diff(seq, highest_seq_);
            if (dist_from_high > 300 || dist_from_high < -300) {
                reset();
                started_ = true;
                next_pop_seq_ = seq;
                highest_seq_ = seq;
            }
        }

        // Ignore frames older than what we've already played out
        const int32_t dist_from_pop = seq_diff(seq, next_pop_seq_);
        if (primed_ && dist_from_pop < 0) {
            if (!is_redundant) {
                stats_.late_dropped++;
            }
            return;
        }

        // If sender jumped far ahead of our playhead, fast-forward playhead
        if (dist_from_pop >= static_cast<int32_t>(kSlotCount - 2)) {
            const uint32_t target = target_frames();
            next_pop_seq_ = seq - (target > 1 ? target - 1 : 0);
            for (auto& s : slots_) {
                if (s.occupied && seq_diff(s.seq, next_pop_seq_) < 0) {
                    s.occupied = false;
                }
            }
        }

        FrameSlot& slot = slots_[seq & kSlotMask];
        if (slot.occupied && slot.seq == seq) {
            stats_.duplicates_ignored++;
            return;
        }

        slot.occupied = true;
        slot.seq = seq;
        slot.len = len;
        std::memcpy(slot.data.data(), data, len);
        stats_.frames_inserted++;
        if (is_redundant) {
            stats_.recovered_by_redundancy++;
        }

        if (seq_diff(seq, highest_seq_) > 0) {
            highest_seq_ = seq;
        }

        if (!primed_ && seq_diff(seq, next_pop_seq_) < 0) {
            next_pop_seq_ = seq;
        }
    }

    // Number of frames spanned from `next_pop_seq_` to `highest_seq_` inclusive.
    uint32_t buffered_span_frames() const {
        if (!started_) return 0;
        const int32_t d = seq_diff(highest_seq_, next_pop_seq_);
        return d >= 0 ? static_cast<uint32_t>(d + 1) : 0;
    }

    bool has_head_frame() const {
        if (!started_) return false;
        const FrameSlot& slot = slots_[next_pop_seq_ & kSlotMask];
        return slot.occupied && slot.seq == next_pop_seq_;
    }

    bool is_primed() const { return primed_; }

    // Pop the next frame in sequence order.
    // Pass `allow_conceal = false` while the output ring buffer still has healthy audio
    // so missing packets wait for late arrival or piggyback redundancy instead of emitting PLC.
    PopResult pop_next(bool allow_conceal = true) {
        PopResult res;
        if (!started_) return res;

        const uint32_t needed = std::max<uint32_t>(1, target_frames());
        if (!primed_) {
            if (buffered_span_frames() < needed) {
                return res; // Wait until target prefill reached
            }
            primed_ = true;
        }

        const uint32_t seq = next_pop_seq_;
        FrameSlot& slot = slots_[seq & kSlotMask];
        if (slot.occupied && slot.seq == seq) {
            std::memcpy(pop_scratch_.data(), slot.data.data(), slot.len);
            res.status = PopStatus::HasFrame;
            res.seq = seq;
            res.data = pop_scratch_.data();
            res.len = slot.len;
            slot.occupied = false;
            next_pop_seq_ = seq + 1;
            consecutive_missing_ = 0;
            return res;
        }

        // Wait if head is missing AND we haven't exceeded the piggyback/target window yet
        const uint32_t span = buffered_span_frames();
        const bool permanently_lost = (span > needed + 3);
        if (!allow_conceal && !permanently_lost) {
            return res; // Wait for packet or piggyback copy!
        }

        // Do not advance past `highest_seq_` if no newer frame exists yet and stream just paused
        if (span == 0) {
            if (!allow_conceal) return res;
            consecutive_missing_++;
            if (consecutive_missing_ > 6) {
                primed_ = false;
                consecutive_missing_ = 0;
            }
            return res;
        }

        // Optional in-band FEC (only when stream uses SILK/Hybrid; disabled for CELT low-delay mode)
        if (enable_fec_) {
            FrameSlot& next_slot = slots_[(seq + 1) & kSlotMask];
            if (next_slot.occupied && next_slot.seq == seq + 1) {
                std::memcpy(pop_scratch_.data(), next_slot.data.data(), next_slot.len);
                res.status = PopStatus::UseFec;
                res.seq = seq;
                res.data = pop_scratch_.data();
                res.len = next_slot.len;
                next_pop_seq_ = seq + 1;
                consecutive_missing_++;
                stats_.fec_used++;
                return res;
            }
        }

        // Conceal with PLC only when truly missing past deadline
        consecutive_missing_++;
        if (consecutive_missing_ > 20) {
            primed_ = false;
            consecutive_missing_ = 0;
            return res;
        }

        res.status = PopStatus::UsePlc;
        res.seq = seq;
        next_pop_seq_ = seq + 1;
        stats_.plc_used++;
        return res;
    }

    const Stats& stats() const { return stats_; }

    static int32_t seq_diff(uint32_t a, uint32_t b) noexcept {
        return static_cast<int32_t>(a - b);
    }

private:
    double base_target_ms_ = 25.0;
    double adaptive_target_ms_ = 25.0;
    bool enable_fec_ = false;

    std::array<FrameSlot, kSlotCount> slots_{};
    std::array<uint8_t, kMaxOpusFrameBytes> pop_scratch_{};

    bool started_ = false;
    bool primed_ = false;
    uint32_t next_pop_seq_ = 0;
    uint32_t highest_seq_ = 0;

    bool has_transit_ = false;
    int32_t last_transit_ = 0;
    double jitter_ms_ = 0.0;
    uint32_t consecutive_missing_ = 0;

    Stats stats_{};
};

} // namespace airwave
