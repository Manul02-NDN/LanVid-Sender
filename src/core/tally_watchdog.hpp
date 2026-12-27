#pragma once
// Unified 3-State Tally Resolver (`STANDBY / PREVIEW / PROGRAM`) + 3000 ms Watchdog
// Copyright (c) 2026 LanVid Project Contributors
// SPDX-License-Identifier: MIT

#include <atomic>
#include <cstdint>

namespace lvs {

class TallyWatchdog {
public:
    static constexpr uint8_t  kStandby          = 0u;
    static constexpr uint8_t  kPreview          = 1u;
    static constexpr uint8_t  kProgram          = 2u;
    static constexpr uint64_t kDefaultTimeoutMs = 3000ULL;

    explicit TallyWatchdog(uint64_t timeout_ms = kDefaultTimeoutMs) noexcept
        : timeout_ms_(timeout_ms > 0ULL ? timeout_ms : kDefaultTimeoutMs) {}

    void reset() noexcept {
        state_.store(kStandby, std::memory_order_release);
        last_update_ms_.store(0ULL, std::memory_order_release);
    }

    // Records a fresh Studio Tally update (0=STANDBY, 1=PREVIEW, 2=PROGRAM).
    // Returns true if the resolved state changed.
    bool on_update(uint8_t raw_state, uint64_t now_ms) noexcept {
        const uint8_t clamped = (raw_state >= kProgram) ? kProgram
                              : (raw_state == kPreview) ? kPreview
                                                        : kStandby;
        last_update_ms_.store(now_ms, std::memory_order_release);
        const uint8_t prev = state_.exchange(clamped, std::memory_order_acq_rel);
        return prev != clamped;
    }

    // Evaluates the 3000 ms watchdog at `now_ms`.
    // Automatically resets to STANDBY (0) if no studio Tally/feedback arrived for > timeout_ms_.
    uint8_t evaluate(uint64_t now_ms, bool* out_watchdog_tripped = nullptr) noexcept {
        if (out_watchdog_tripped) *out_watchdog_tripped = false;
        const uint8_t cur = state_.load(std::memory_order_acquire);
        if (cur == kStandby) return kStandby;

        const uint64_t last_ms = last_update_ms_.load(std::memory_order_acquire);
        if (last_ms == 0ULL || (now_ms > last_ms && (now_ms - last_ms) > timeout_ms_)) {
            const uint8_t prev = state_.exchange(kStandby, std::memory_order_acq_rel);
            if (prev != kStandby && out_watchdog_tripped) {
                *out_watchdog_tripped = true;
            }
            return kStandby;
        }
        return cur;
    }

    uint8_t current_state() const noexcept {
        return state_.load(std::memory_order_acquire);
    }

    uint64_t last_update_ms() const noexcept {
        return last_update_ms_.load(std::memory_order_acquire);
    }

    uint64_t timeout_ms() const noexcept { return timeout_ms_; }

private:
    uint64_t              timeout_ms_ = kDefaultTimeoutMs;
    std::atomic<uint8_t>  state_{kStandby};
    std::atomic<uint64_t> last_update_ms_{0ULL};
};

}  // namespace lvs
