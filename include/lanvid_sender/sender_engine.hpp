#pragma once
// Idiomatic C++20 RAII wrapper around `lanvid_sender/sender_c_api.h`

#include <array>
#include <string>
#include <vector>

#include "lanvid_sender/sender_c_api.h"

namespace lvs {

class PreviewFrameGuard {
public:
    PreviewFrameGuard() noexcept = default;
    PreviewFrameGuard(LvsSenderHandle* h, const LvsPreviewFrameView& v) noexcept
        : handle_(h), view_(v), valid_(v.data != nullptr) {}

    ~PreviewFrameGuard() { reset(); }

    PreviewFrameGuard(const PreviewFrameGuard&) = delete;
    PreviewFrameGuard& operator=(const PreviewFrameGuard&) = delete;

    PreviewFrameGuard(PreviewFrameGuard&& other) noexcept
        : handle_(other.handle_), view_(other.view_), valid_(other.valid_) {
        other.handle_ = nullptr;
        other.view_   = LvsPreviewFrameView{};
        other.valid_  = false;
    }

    PreviewFrameGuard& operator=(PreviewFrameGuard&& other) noexcept {
        if (this != &other) {
            reset();
            handle_       = other.handle_;
            view_         = other.view_;
            valid_        = other.valid_;
            other.handle_ = nullptr;
            other.view_   = LvsPreviewFrameView{};
            other.valid_  = false;
        }
        return *this;
    }

    void reset() noexcept {
        if (valid_ && handle_) {
            lvs_release_slot_preview(handle_, &view_);
        }
        handle_ = nullptr;
        view_   = LvsPreviewFrameView{};
        valid_  = false;
    }

    explicit operator bool() const noexcept { return valid_; }
    const LvsPreviewFrameView& view() const noexcept { return view_; }

private:
    LvsSenderHandle*    handle_ = nullptr;
    LvsPreviewFrameView view_{};
    bool                valid_  = false;
};

class SenderEngine {
public:
    SenderEngine() : h_(lvs_create()) {}
    ~SenderEngine() {
        if (h_) {
            lvs_destroy(h_);
            h_ = nullptr;
        }
    }

    SenderEngine(const SenderEngine&) = delete;
    SenderEngine& operator=(const SenderEngine&) = delete;

    static LvsEngineConfig default_config() {
        LvsEngineConfig c{};
        lvs_default_engine_config(&c);
        return c;
    }

    static LvsSlotConfig default_slot_config(int slot_index) {
        LvsSlotConfig sc{};
        lvs_default_slot_config(slot_index, &sc);
        return sc;
    }

    static std::vector<LvsPhysicalCameraInfo> enumerate_cameras(bool include_virtual = false) {
        std::vector<LvsPhysicalCameraInfo> buf(32);
        const int n = lvs_enumerate_physical_cameras(include_virtual ? 1 : 0, buf.data(), int(buf.size()));
        buf.resize(n > 0 ? size_t(n) : 0u);
        return buf;
    }

    static std::vector<LvsAudioInputInfo> enumerate_audio_inputs() {
        std::vector<LvsAudioInputInfo> buf(32);
        const int n = lvs_enumerate_audio_inputs(buf.data(), int(buf.size()));
        buf.resize(n > 0 ? size_t(n) : 0u);
        return buf;
    }

    static std::vector<LvsGpuDeviceInfo> enumerate_gpus() {
        std::vector<LvsGpuDeviceInfo> buf(16);
        const int n = lvs_enumerate_gpus(buf.data(), int(buf.size()));
        buf.resize(n > 0 ? size_t(n) : 0u);
        return buf;
    }

    int start(const LvsEngineConfig& cfg) { return h_ ? lvs_start(h_, &cfg) : LVS_ERR_INTERNAL; }
    void stop() { if (h_) lvs_stop(h_); }
    int save_config() { return h_ ? lvs_save_config(h_) : LVS_ERR_INTERNAL; }

    int configure_slot(int slot_idx, const LvsSlotConfig& cfg) {
        return h_ ? lvs_configure_slot(h_, slot_idx, &cfg) : LVS_ERR_INTERNAL;
    }
    LvsSlotConfig slot_config(int slot_idx) const {
        LvsSlotConfig sc{};
        if (h_) (void)lvs_get_slot_config(h_, slot_idx, &sc);
        return sc;
    }
    int set_slot_transmitting(int slot_idx, bool tx) {
        return h_ ? lvs_set_slot_transmitting(h_, slot_idx, tx ? 1 : 0) : LVS_ERR_INTERNAL;
    }
    int start_all_enabled() { return h_ ? lvs_start_all_enabled_slots(h_) : LVS_ERR_INTERNAL; }
    int stop_all() { return h_ ? lvs_stop_all_slots(h_) : LVS_ERR_INTERNAL; }
    int force_slot_keyframe(int slot_idx) { return h_ ? lvs_force_slot_keyframe(h_, slot_idx) : LVS_ERR_INTERNAL; }

    LvsSlotStatus slot_status(int slot_idx) const {
        LvsSlotStatus st{};
        if (h_) (void)lvs_get_slot_status(h_, slot_idx, &st);
        return st;
    }

    std::array<LvsSlotStatus, LVS_MAX_SLOTS> all_slot_statuses() const {
        std::array<LvsSlotStatus, LVS_MAX_SLOTS> out{};
        for (int i = 0; i < LVS_MAX_SLOTS; ++i) out[size_t(i)] = slot_status(i);
        return out;
    }

    LvsEngineTelemetry telemetry() const {
        LvsEngineTelemetry t{};
        if (h_) (void)lvs_get_telemetry(h_, &t);
        return t;
    }

    PreviewFrameGuard acquire_slot_preview(int slot_idx, uint64_t after_seq = 0) {
        if (!h_) return {};
        LvsPreviewFrameView v{};
        if (lvs_acquire_slot_preview(h_, slot_idx, after_seq, &v) == LVS_OK && v.data != nullptr) {
            return PreviewFrameGuard(h_, v);
        }
        return {};
    }

    LvsSenderHandle* raw() noexcept { return h_; }

private:
    LvsSenderHandle* h_ = nullptr;
};

}  // namespace lvs
