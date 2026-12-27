#pragma once
// Sovereign Lock-Free Process-Wide NIC Pacer & TDMA Phase Staggering for 9-Slot LanVid Sender
// Copyright (c) 2026 LanVid Project Contributors
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

namespace lvs {

class SharedNicPacer {
public:
    static constexpr uint32_t kMaxSlots             = 9u;
    static constexpr uint64_t kDefaultMaxRateBps    = 800'000'000ULL;  // 800 Mbps cap on 1 GbE
    static constexpr uint64_t kMinRateBps           = 25'000'000ULL;   // 25 Mbps floor
    static constexpr uint64_t kMaxWaitCapUs         = 20'000ULL;       // Bound max wait to 1 frame period (<= 20 ms)

    static SharedNicPacer& instance() noexcept {
        static SharedNicPacer s_pacer;
        return s_pacer;
    }

    SharedNicPacer() noexcept = default;

    void reset(uint64_t max_rate_bps = kDefaultMaxRateBps) noexcept {
        active_mask_.store(0u, std::memory_order_release);
        max_rate_bps_.store(std::max(kMinRateBps, max_rate_bps), std::memory_order_release);
        next_free_ns_.store(0ULL, std::memory_order_release);
        total_paced_frames_.store(0ULL, std::memory_order_relaxed);
        total_wait_us_.store(0ULL, std::memory_order_relaxed);
    }

    void set_max_rate_mbps(double mbps) noexcept {
        const double clamped = std::clamp(mbps, 25.0, 10000.0);
        max_rate_bps_.store(static_cast<uint64_t>(clamped * 1'000'000.0), std::memory_order_release);
    }

    double max_rate_mbps() const noexcept {
        return static_cast<double>(max_rate_bps_.load(std::memory_order_acquire)) * 1e-6;
    }

    void set_slot_active(int slot_index, bool active) noexcept {
        if (slot_index < 0 || static_cast<uint32_t>(slot_index) >= kMaxSlots) return;
        const uint32_t bit = 1u << static_cast<uint32_t>(slot_index);
        if (active) {
            active_mask_.fetch_or(bit, std::memory_order_acq_rel);
        } else {
            active_mask_.fetch_and(~bit, std::memory_order_acq_rel);
        }
    }

    uint32_t active_slot_count() const noexcept {
        return popcount32(active_mask_.load(std::memory_order_acquire));
    }

    uint32_t slot_rank(int slot_index) const noexcept {
        if (slot_index < 0 || static_cast<uint32_t>(slot_index) >= kMaxSlots) return 0u;
        const uint32_t mask  = active_mask_.load(std::memory_order_acquire);
        const uint32_t lower = mask & ((1u << static_cast<uint32_t>(slot_index)) - 1u);
        return popcount32(lower);
    }

    // Deterministic inter-slot TDMA phase offset:
    //   slot_rank * (frame_period_us / active_slot_count)
    uint64_t phase_offset_us(int slot_index, uint64_t frame_period_us) const noexcept {
        if (frame_period_us == 0ULL) return 0ULL;
        const uint32_t cnt = std::max(1u, active_slot_count());
        const uint32_t rk  = slot_rank(slot_index);
        return (static_cast<uint64_t>(rk) * frame_period_us) / static_cast<uint64_t>(cnt);
    }

    // Recommended per-slot LVSP pacer ceiling (Mbps), always >= 25.0 Mbps.
    double recommended_slot_pace_mbps(uint32_t target_kbps) const noexcept {
        const double target_mbps = std::max(1.0, static_cast<double>(target_kbps) * 1e-3);
        const double desired     = std::max(25.0, 1.35 * target_mbps);
        const double agg_cap     = max_rate_mbps();
        const uint32_t cnt       = std::max(1u, active_slot_count());
        const double fair_cap    = std::max(25.0, (agg_cap * 1.15) / static_cast<double>(cnt));
        return std::min(desired, std::max(fair_cap, 25.0));
    }

    // Lock-free reservation of a departure timestamp (monotonic ns) respecting both
    // the TDMA phase offset and the aggregate NIC wire-rate cap (`<= max_rate_bps_`).
    uint64_t reserve_departure_ns(int slot_index,
                                  uint64_t frame_bytes,
                                  uint64_t frame_period_us,
                                  uint64_t now_ns) noexcept {
        const uint64_t rate_bps = std::max(kMinRateBps, max_rate_bps_.load(std::memory_order_acquire));
        const uint64_t wire_ns  = (frame_bytes > 0ULL)
                                      ? ((frame_bytes * 8ULL * 1'000'000'000ULL) / rate_bps)
                                      : 0ULL;
        const uint64_t period_ns = std::max<uint64_t>(1'000'000ULL, frame_period_us * 1'000ULL);
        const uint64_t phase_ns  = phase_offset_us(slot_index, frame_period_us) * 1'000ULL;

        // Align to the current frame-period epoch + slot's deterministic TDMA phase.
        uint64_t desired_ns = now_ns;
        if (active_slot_count() > 1u && phase_ns > 0ULL) {
            const uint64_t epoch_start = (now_ns / period_ns) * period_ns;
            uint64_t target            = epoch_start + phase_ns;
            if (target < now_ns) {
                // Past this epoch's phase: only defer to next epoch if within half a frame.
                const uint64_t next_target = target + period_ns;
                if (next_target - now_ns <= (period_ns / 2ULL)) {
                    target = next_target;
                } else {
                    target = now_ns;
                }
            }
            desired_ns = target;
        }

        const uint64_t max_depart_ns = now_ns + std::min(period_ns, kMaxWaitCapUs * 1'000ULL);
        if (desired_ns > max_depart_ns) {
            desired_ns = max_depart_ns;
        }

        uint64_t cur    = next_free_ns_.load(std::memory_order_relaxed);
        uint64_t depart = desired_ns;
        for (;;) {
            depart = (cur > desired_ns) ? cur : desired_ns;
            if (depart > max_depart_ns) {
                depart = max_depart_ns;
            }
            const uint64_t next_free = depart + wire_ns;
            if (next_free_ns_.compare_exchange_weak(
                    cur, next_free, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                break;
            }
        }

        total_paced_frames_.fetch_add(1ULL, std::memory_order_relaxed);
        if (depart > now_ns) {
            total_wait_us_.fetch_add((depart - now_ns) / 1'000ULL, std::memory_order_relaxed);
        }
        return depart;
    }

    // Sleeps until the reserved departure time if > 150 us away (bounded by kMaxWaitCapUs).
    // Returns the scheduled wait in microseconds.
    uint64_t pace_frame(int slot_index, uint64_t frame_bytes, uint64_t frame_period_us) noexcept {
        if (active_slot_count() <= 1u) return 0ULL;
        const uint64_t now_ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        const uint64_t depart_ns = reserve_departure_ns(slot_index, frame_bytes, frame_period_us, now_ns);
        if (depart_ns <= now_ns) return 0ULL;
        const uint64_t wait_us = std::min<uint64_t>((depart_ns - now_ns) / 1'000ULL, kMaxWaitCapUs);
        if (wait_us >= 150ULL) {
            std::this_thread::sleep_for(std::chrono::microseconds(wait_us));
        }
        return wait_us;
    }

    uint64_t total_paced_frames() const noexcept {
        return total_paced_frames_.load(std::memory_order_relaxed);
    }

    uint64_t total_wait_us() const noexcept {
        return total_wait_us_.load(std::memory_order_relaxed);
    }

private:
    static uint32_t popcount32(uint32_t x) noexcept {
        uint32_t c = 0u;
        while (x != 0u) {
            x &= (x - 1u);
            ++c;
        }
        return c;
    }

    std::atomic<uint32_t> active_mask_{0u};
    std::atomic<uint64_t> max_rate_bps_{kDefaultMaxRateBps};
    std::atomic<uint64_t> next_free_ns_{0ULL};
    std::atomic<uint64_t> total_paced_frames_{0ULL};
    std::atomic<uint64_t> total_wait_us_{0ULL};
};

}  // namespace lvs
