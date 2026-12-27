#pragma once
// 9-Slot Physical Camera Capture & LanVid Transmitter Coordinator (`ULLC-HE v12.2` + `LVSP v1`)

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <lanvid/lanvid_sdk.h>

#include "audio/audio_input.hpp"
#include "capture/physical_camera.hpp"
#include "capture/preview_mailbox.hpp"
#include "core/shared_nic_pacer.hpp"
#include "core/tally_watchdog.hpp"
#include "lanvid_sender/sender_c_api.h"

#if defined(LVS_HAS_ULLC_TX)
#include <ullc/desktop_live_tx.hpp>
#endif

namespace lvs {

// Detects weak hardware (<= 4 logical CPUs or low-tier integrated/software GPU).
bool detect_weak_hardware(std::string* out_reason = nullptr);

// Computes bounded per-slot codec worker threads so total workers across all active slots
// never exceed clamp(hardware_concurrency(), 4, 16) (and <= hw_threads on <= 8-thread CPUs).
int32_t compute_bounded_slot_encoder_threads(uint32_t active_slots, bool weak_hw_eco) noexcept;

class SenderSlotCoordinator;

// Bounded shared lifecycle thread pool (2 workers) replacing 9 per-slot idle worker threads.
class SlotLifecyclePool {
public:
    explicit SlotLifecyclePool(size_t worker_count = 2u);
    ~SlotLifecyclePool();

    SlotLifecyclePool(const SlotLifecyclePool&) = delete;
    SlotLifecyclePool& operator=(const SlotLifecyclePool&) = delete;

    void enqueue(SenderSlotCoordinator* slot);
    void shutdown();

private:
    void worker_main();

    std::mutex                        mu_;
    std::condition_variable           cv_;
    std::deque<SenderSlotCoordinator*> queue_;
    bool                              stop_ = false;
    std::vector<std::thread>          workers_;
};

class SenderSlotCoordinator {
public:
    SenderSlotCoordinator(int slot_index,
                          SlotLifecyclePool* pool,
                          const std::atomic<uint32_t>* configured_enabled_slots);
    ~SenderSlotCoordinator();

    SenderSlotCoordinator(const SenderSlotCoordinator&) = delete;
    SenderSlotCoordinator& operator=(const SenderSlotCoordinator&) = delete;

    void set_network_interfaces(const std::string& primary_nic,
                                const std::string& secondary_nic,
                                bool enable_preview,
                                bool allow_virtual_cameras);
    void set_weak_hw_eco(bool eco) noexcept { weak_hw_eco_.store(eco, std::memory_order_release); }
    bool weak_hw_eco() const noexcept { return weak_hw_eco_.load(std::memory_order_acquire); }

    // Non-blocking: records the desired state and wakes the shared lifecycle pool, which diffs it
    // against the applied state and restarts only what actually changed (camera / audio / TX).
    int apply_config(const LvsSlotConfig& cfg, bool engine_running);
    LvsSlotConfig current_config() const;

    // Non-blocking (handled by the shared lifecycle pool).
    int set_transmitting(bool transmitting);
    int force_keyframe();

    // Blocking teardown (engine stop / destruction).
    void request_stop_all();
    void stop_all();

    // Waits until the worker applied every request issued so far (timeout_ms < 0 = forever).
    bool wait_idle(int timeout_ms);

    // Executed by SlotLifecyclePool workers.
    void process_pending_requests();

    // Lock-free with respect to the lifecycle: never waits for camera / encoder start or stop.
    LvsSlotStatus status_snapshot() const;
    bool acquire_preview(uint64_t after_seq, LvsPreviewFrameView& out_view);

    // Periodic maintenance (polls tally + 3000 ms watchdog, refreshes cached TX stats, broadcasts ULLC EpochInfo)
    void tick_maintenance(uint64_t now_ms);

    static LvsSlotConfig normalize_config(int slot_index, const LvsSlotConfig& in);

private:
    struct TxStatsCache {
        bool        active_wire_tx  = false;
        uint8_t     gpu_active      = 0;
        uint8_t     tally_state     = 0;
        int32_t     encode_width    = 0;
        int32_t     encode_height   = 0;
        float       encode_fps      = 0.0f;
        float       bitrate_mbps    = 0.0f;
        float       encode_ms       = 0.0f;
        float       rtt_ms          = 0.0f;
        uint64_t    frames_encoded  = 0;
        uint64_t    packets_sent    = 0;
        uint64_t    fec_repairs     = 0;
        std::string encoder_label;
    };

    struct PublishedState {
        uint8_t     enabled            = 0;
        uint8_t     transmitting       = 0;
        uint8_t     protocol_mode      = 0;
        bool        source_unavailable = false;
        uint16_t    stream_id          = 0;
        uint16_t    bound_lvsp_port    = 0;
        int32_t     encode_width       = 0;
        int32_t     encode_height      = 0;
        std::string camera_uuid;
        std::string camera_name;
        std::shared_ptr<IPhysicalCameraBackend> cam;
        std::shared_ptr<IAudioInputBackend>     audio;
        TxStatsCache tx;
        uint64_t     tx_gen = 0;  // generation of the TX handles `tx` describes
    };

    // Snapshot of the applied config for threads that must never take `lifecycle_mu_`
    // (LVSP control-server callbacks, frame callbacks).
    struct LiveConfig {
        LvsSlotConfig cfg{};
        std::string   camera_uuid;
        uint16_t      stream_id = 1u;
        std::string   primary_nic;
        std::string   secondary_nic;
    };

    void schedule_work_locked();
    void reconcile_locked(const LvsSlotConfig& next, bool engine_active, int tx_req);
    void publish_locked();
    void start_camera_locked();
    void stop_camera_locked();
    void start_audio_locked();
    void stop_audio_locked();
    void start_tx_locked();
    void stop_tx_locked();
    void start_lvsp_push_tx_locked();
    void start_ullc_standby_server_locked();
    void apply_live_bitrate_locked(const LvsSlotConfig& old_cfg);
    void apply_live_name_locked(const LvsSlotConfig& old_cfg);
    LiveConfig live_config() const;
    void publish_tx_cache(uint64_t gen, TxStatsCache tc);
    bool is_source_unavailable(const char* camera_name, const char* video_device_id) const;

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
    static void ullc_on_color_ctrl_cb(const LV_UllcCameraColorCtrlCmd* cmd, void* ud);
    static void ullc_on_tally_cb(const LV_UllcTallyUpdateCmd* cmd, void* ud);
    static void lvsp_tally_cb(const LV_TallyState* st, void* ud);

    int handle_ullc_start(const LV_UllcStartCmd& cmd, LV_UllcStartAck& out_ack);
    void handle_ullc_reconfig(const LV_UllcReconfigCmd& cmd);
    void handle_ullc_stop(const LV_UllcStopCmd& cmd);
    void handle_ullc_cam_ctrl(const LV_UllcCameraCtrlCmd& cmd);
    void handle_ullc_color_ctrl(const LV_UllcCameraColorCtrlCmd& cmd);
    LV_UllcPhysColorTelemetry build_lvsp_phys_color_telemetry() const;

    const int slot_index_ = 0;

    // Lock order: req_mu_ is never held together with lifecycle_mu_.
    // lifecycle_mu_ -> tx_data_mu_ -> {status_mu_, live_mu_, meta_mu_} (leaf locks).
    mutable std::mutex lifecycle_mu_;  // only the slot worker (and teardown) holds it
    mutable std::mutex tx_data_mu_;    // short: swaps / pushes into TX handles
    mutable std::mutex status_mu_;     // leaf: PublishedState
    mutable std::mutex live_mu_;       // leaf: LiveConfig
    std::mutex         frame_mu_;      // guards scaled_work_

    // Desired state (written by API callers, consumed by SlotLifecyclePool)
    mutable std::mutex      req_mu_;
    std::condition_variable idle_cv_;
    LvsSlotConfig           desired_cfg_{};
    bool                    desired_engine_active_ = false;
    int                     pending_tx_req_        = -1;  // -1 none, 0 stop, 1 start
    uint64_t                req_gen_               = 0;
    uint64_t                done_gen_              = 0;
    bool                    queued_                = false;
    SlotLifecyclePool*      lifecycle_pool_        = nullptr;
    const std::atomic<uint32_t>* configured_enabled_slots_ = nullptr;

    // Applied state (worker thread, under lifecycle_mu_)
    LvsSlotConfig cfg_{};
    bool          applied_once_       = false;
    bool          engine_active_      = false;
    bool          transmitting_       = false;
    bool          source_unavailable_ = false;
    std::string   camera_uuid_;
    uint16_t      stream_id_ = 1u;

    std::atomic<bool> enable_preview_{true};
    std::atomic<bool> allow_virtual_{false};
    std::atomic<bool> weak_hw_eco_{false};

    std::shared_ptr<IPhysicalCameraBackend> cam_backend_;
    std::shared_ptr<IAudioInputBackend>     audio_backend_;
    PreviewMailbox                          preview_mailbox_;
    yuv::PlanarI420Frame                    scaled_work_;

    // Frame-path parameters (read per frame without locks)
    std::atomic<int32_t>  frame_w_{1920};
    std::atomic<int32_t>  frame_h_{1080};
    std::atomic<int32_t>  frame_fps_{60};
    std::atomic<uint32_t> frame_on_air_kbps_{35000u};
    std::atomic<int32_t>  frame_rot_{0};
    std::atomic<bool>     frame_mirror_{false};
    uint64_t              last_cap_ts_ns_ = 0ULL;

    // ULLC-HE v12.2 Auto-Discovery Server + Live GPU/CPU Transmitter + Companion Audio Sender
    LvUllcCamServerHandle*              ullc_srv_        = nullptr;
    std::atomic<LvUllcCamServerHandle*> active_ullc_srv_{nullptr};
#if defined(LVS_HAS_ULLC_TX)
    std::unique_ptr<ullc::UllcDesktopLiveTransmitter> ullc_tx_;
#endif
    LvSenderHandle*        ullc_audio_tx_  = nullptr;

    // Direct LVSP v1 Push Sender + Studio Tally Listener
    LvSenderHandle*        lvsp_tx_        = nullptr;
    LvTallyIntercomHandle* tally_handle_   = nullptr;
    std::atomic<uint64_t>  tx_gen_{0};     // bumped (under tx_data_mu_) on every TX handle swap

    PublishedState pub_;
    LiveConfig     live_;
    uint64_t       last_epoch_broadcast_ms_ = 0;

    // Live atomic / protected telemetry
    std::atomic<uint64_t> frames_captured_{0};
    std::atomic<int32_t>  cap_w_{0};
    std::atomic<int32_t>  cap_h_{0};
    std::atomic<float>    cap_fps_{0.0f};
    uint64_t              cap_fps_t0_ns_   = 0;
    uint32_t              cap_fps_cnt_     = 0;
    TallyWatchdog         tally_watchdog_{TallyWatchdog::kDefaultTimeoutMs};
    uint64_t              last_ullc_ctrl_rx_ = 0ULL;
    std::atomic<int32_t>  assigned_gpu_{-1};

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
    mutable std::mutex tel_mu_;
    std::string        cached_lan_ip_;
    int32_t            cached_gpu_count_ = -1;
    std::string        cached_gpu_name_;
    LvsEngineConfig    cfg_{};
    std::string        resolved_cfg_path_;
    std::atomic<bool>  running_{false};

    std::unique_ptr<SlotLifecyclePool>                              lifecycle_pool_;
    std::array<std::unique_ptr<SenderSlotCoordinator>, LVS_MAX_SLOTS> slots_;
    std::thread                                                     maintenance_thread_;
    std::atomic<bool>                                               weak_hw_eco_{false};
    std::atomic<uint32_t>                                           configured_enabled_slots_{1u};
};

}  // namespace lvs
