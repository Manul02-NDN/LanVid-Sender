#pragma once
// Lock-free / minimal-lock 4-slot reference-counted BGRA8888 preview mailbox for 3x3 UI rendering.

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

#include "capture/yuv_utils.hpp"
#include "lanvid_sender/sender_c_api.h"

namespace lvs {

class PreviewMailbox {
public:
    static constexpr size_t kPoolSize = 4;

    struct Slot {
        std::vector<uint8_t> bgra;
        int32_t              width   = 0;
        int32_t              height  = 0;
        int32_t              stride  = 0;
        uint64_t             seq     = 0;
        uint64_t             ts_ns   = 0;
        std::atomic<int32_t> readers{0};
    };

    void publish_from_i420(const yuv::PlanarI420Frame& i420, uint64_t ts_ns, int max_preview_w = 960) {
        if (i420.width <= 0 || i420.height <= 0) return;

        int pw = i420.width;
        int ph = i420.height;
        if (max_preview_w > 0 && pw > max_preview_w) {
            ph = std::max(2, ((ph * max_preview_w) / pw) & ~1);
            pw = max_preview_w & ~1;
        }

        Slot* target = nullptr;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (size_t step = 1; step <= kPoolSize; ++step) {
                const size_t idx = (latest_idx_ + step) % kPoolSize;
                if (idx != latest_idx_ && slots_[idx].readers.load(std::memory_order_acquire) == 0) {
                    target = &slots_[idx];
                    break;
                }
            }
        }
        if (!target) return;

        const size_t need = size_t(pw) * size_t(ph) * 4u;
        if (target->bgra.size() != need) {
            target->bgra.resize(need);
        }
        yuv::i420_to_bgra_preview(i420, pw, ph, target->bgra.data(), pw * 4);
        target->width  = pw;
        target->height = ph;
        target->stride = pw * 4;
        target->ts_ns  = ts_ns;

        std::lock_guard<std::mutex> lk(mu_);
        target->seq = ++next_seq_;
        for (size_t i = 0; i < kPoolSize; ++i) {
            if (&slots_[i] == target) {
                latest_idx_ = i;
                has_any_    = true;
                break;
            }
        }
    }

    bool acquire_latest(uint64_t after_seq, LvsPreviewFrameView& out_view) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!has_any_) return false;
        Slot& s = slots_[latest_idx_];
        if (s.seq == 0 || s.seq <= after_seq || s.bgra.empty()) return false;
        s.readers.fetch_add(1, std::memory_order_acq_rel);
        out_view.data           = s.bgra.data();
        out_view.width          = s.width;
        out_view.height         = s.height;
        out_view.stride         = s.stride;
        out_view.frame_seq      = s.seq;
        out_view.timestamp_ns   = s.ts_ns;
        out_view.internal_token = &s;
        return true;
    }

    static void release(const LvsPreviewFrameView* view) noexcept {
        if (!view || !view->internal_token) return;
        auto* s = const_cast<Slot*>(static_cast<const Slot*>(view->internal_token));
        s->readers.fetch_sub(1, std::memory_order_acq_rel);
    }

    void clear() {
        std::lock_guard<std::mutex> lk(mu_);
        has_any_ = false;
    }

private:
    std::mutex                   mu_;
    std::array<Slot, kPoolSize>  slots_{};
    size_t                       latest_idx_ = 0;
    uint64_t                     next_seq_   = 0;
    bool                         has_any_    = false;
};

}  // namespace lvs
