#pragma once
// 9-Slot Physical Camera Capture & LanVid Transmitter Coordinator (`ULLC-HE v12.2` + `LVSP v1`)

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <lanvid/lanvid_sdk.h>

#include "audio/audio_input.hpp"
#include "capture/physical_camera.hpp"
#include "capture/preview_mailbox.hpp"
#include "lanvid_sender/sender_c_api.h"

#if defined(LVS_HAS_ULLC_TX)
#include <ullc/desktop_live_tx.hpp>
#endif

namespace lvs {

class SenderSlotCoordinator {
public:
    explicit SenderSlotCoordinator(int slot_index);
    ~SenderSlotCoordinator();

    SenderSlotCoordinator(const SenderSlotCoordinator&) = delete;
    SenderSlotCoordinator& operator=(const SenderSlotCoordinator&) = delete;

    void set_network_interfaces(const std::string& primary_nic,
                                const std::string& secondary_nic,
                                bool enable_preview);

    int apply_config(const LvsSlotConfig& cfg, bool engine_running);
    LvsSlotConfig current_config() const;

    int set_transmitting(bool transmitting);
    int force_keyframe();
    void stop_all();

    LvsSlotStatus status_snapshot() const;
    bool acquire_preview(uint64_t after_seq, LvsPreviewFrameView& out_view);

    // Periodic ~2 Hz maintenance (broadcasts ULLC EpochInfo telemetry, polls LVSP Tally)
    void tick_maintenance(uint64_t now_ms);

private:
    void rebuild_pipeline_locked(bool start_capture, bool start_tx);
    void stop_capture_locked();
    void stop_tx_locked();
    void start_lvsp_push_tx_locked();
    void start_ullc_standby_server_locked();

    void on_captured_video_frame(const yuv::PlanarI420Frame& raw_frame,
                                 uint64_t ts_ns,
                                 const char* fmt_label,
                                 bool is_reconnecting_slate);
    void on_captured_audio_chunk(const int16_t* stereo_pcm16,
                                 int num_frames,
                                 uint32_t ts_us);

    // LVSP ULLC Control Server callbacks (`5029..5037`)
    static int  ullc_on_start_cb(const LV_UllcStartCmd* cmd, LV_UllcStartAck* out_ack, void* ud);
    static void ullc_on_reconfig_cb(const LV_UllcReconfigCmd* cmd, void* ud);
    static void ullc_on_stop_cb(const LV_UllcStopCmd* cmd, void* ud);
    static void ullc_on_cam_ctrl_cb(const LV_UllcCameraCtrlCmd* cmd, void* ud);
    static void lvsp_tally_cb(const LV_TallyState* st, void* ud);

    int handle_ullc_start(const LV_UllcStartCmd& cmd, LV_UllcStartAck& out_ack);
    void handle_ullc_reconfig(const LV_UllcReconfigCmd& cmd);
    void handle_ullc_stop(const LV_UllcStopCmd& cmd);
    void handle_ullc_cam_ctrl(const LV_UllcCameraCtrlCmd& cmd);

    const int slot_index_ = 0;

    mutable std::mutex lifecycle_mu_;
    mutable std::mutex tx_data_mu_;

    LvsSlotConfig cfg_{};
    std::string   primary_nic_ip_;
    std::string   secondary_nic_ip_;
    std::atomic<bool> enable_preview_{true};
    bool          engine_active_ = false;
    bool          transmitting_  = false;

    std::string   camera_uuid_;
    uint16_t      stream_id_ = 1u;

    std::unique_ptr<IPhysicalCameraBackend> cam_backend_;
    std::unique_ptr<IAudioInputBackend>     audio_backend_;
    PreviewMailbox                          preview_mailbox_;
    yuv::PlanarI420Frame                    scaled_work_;

    // ULLC-HE v12.2 Auto-Discovery Server + Live GPU/CPU Transmitter + Companion Audio Sender
    LvUllcCamServerHandle* ullc_srv_       = nullptr;
#if defined(LVS_HAS_ULLC_TX)
    std::unique_ptr<ullc::UllcDesktopLiveTransmitter> ullc_tx_;
#endif
    LvSenderHandle*        ullc_audio_tx_  = nullptr;

    // Direct LVSP v1 Push Sender + Studio Tally Listener
    LvSenderHandle*        lvsp_tx_        = nullptr;
    LvTallyIntercomHandle* tally_handle_   = nullptr;

    // Live atomic / protected telemetry
    std::atomic<uint64_t> frames_captured_{0};
    std::atomic<int32_t>  cap_w_{0};
    std::atomic<int32_t>  cap_h_{0};
    std::atomic<float>    cap_fps_{0.0f};
    uint64_t              cap_fps_t0_ns_   = 0;
    uint32_t              cap_fps_cnt_     = 0;
    std::atomic<uint8_t>  lvsp_tally_{0};
    int32_t               assigned_gpu_    = -1;

    mutable std::mutex    meta_mu_;
    std::string           cap_fmt_label_   = "-";
    std::string           active_rx_ip_;
    uint16_t              active_rx_port_  = 0;
};

class SenderEngineImpl {
public:
    SenderEngineImpl();
    ~SenderEngineImpl();

    int start(const LvsEngineConfig& cfg);
    void stop();
    int save_config();

    int configure_slot(int slot_idx, const LvsSlotConfig& cfg);
    int get_slot_config(int slot_idx, LvsSlotConfig& out_cfg) const;
    int set_slot_transmitting(int slot_idx, bool transmitting);
    int start_all_enabled_slots();
    int stop_all_slots();
    int force_slot_keyframe(int slot_idx);

    int get_slot_status(int slot_idx, LvsSlotStatus& out_status) const;
    int get_telemetry(LvsEngineTelemetry& out_tel) const;
    bool acquire_slot_preview(int slot_idx, uint64_t after_seq, LvsPreviewFrameView& out_view);

private:
    void maintenance_loop();

    mutable std::mutex cfg_mu_;
    LvsEngineConfig    cfg_{};
    std::string        resolved_cfg_path_;
    std::atomic<bool>  running_{false};

    std::array<std::unique_ptr<SenderSlotCoordinator>, LVS_MAX_SLOTS> slots_;
    std::thread maintenance_thread_;
};

}  // namespace lvs
