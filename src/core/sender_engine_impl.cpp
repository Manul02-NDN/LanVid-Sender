#include "core/sender_engine_impl.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "config/sender_config_store.hpp"

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace lvs {

namespace {

void copy_cstr(char* dst, size_t cap, const char* src) noexcept {
    if (!dst || cap == 0u) return;
    std::snprintf(dst, cap, "%s", src ? src : "");
}

uint64_t fnv1a_64(const std::string& s) noexcept {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : s) {
        h ^= uint64_t(c);
        h *= 1099511628211ull;
    }
    return h;
}

std::string query_host_machine_tag() {
    char host[128]{};
#if defined(_WIN32)
    DWORD sz = DWORD(sizeof(host) - 1);
    if (::GetComputerNameA(host, &sz) && sz > 0) return std::string(host, sz);
#else
    if (::gethostname(host, sizeof(host) - 1) == 0 && host[0] != '\0') return std::string(host);
#endif
    return "lanvid-host";
}

std::string make_slot_uuid(int slot_idx, const char* device_id) {
    const std::string seed = query_host_machine_tag() + ":lvs-slot-" + std::to_string(slot_idx + 1) +
                             ":" + (device_id ? device_id : "");
    uint64_t h = fnv1a_64(seed);
    char buf[48]{};
    // Deterministic 36-char UUID-like identifier unique per (host, slot_index, device_id)
    std::snprintf(buf, sizeof(buf), "lvs-cam%d-%08x-%08x-s%02d",
                  slot_idx + 1,
                  static_cast<unsigned>((h >> 32u) & 0xFFFFFFFFu),
                  static_cast<unsigned>(h & 0xFFFFFFFFu),
                  slot_idx + 1);
    return std::string(buf);
}

int32_t choose_balanced_gpu_index(int slot_index, int32_t requested_gpu) {
#if defined(LVS_HAS_ULLC_TX)
    const uint32_t cnt = ullc::UllcDesktopLiveTransmitter::vulkan_device_count();
    if (cnt == 0u) return -1;
    if (requested_gpu >= 0 && uint32_t(requested_gpu) < cnt) {
        return requested_gpu;
    }
    // Multi-GPU smart balance (e.g. 2x GTX 1070 Ti): start Slot 1 on GPU 1 (secondary card) so GPU 0
    // (main display / OBS Studio) stays lightly loaded, then alternate GPU 1, GPU 0, GPU 1...
    if (cnt >= 2u) {
        return static_cast<int32_t>((uint32_t(slot_index) + 1u) % cnt);
    }
    return 0;
#else
    (void)slot_index;
    (void)requested_gpu;
    return -1;
#endif
}

std::string query_primary_lan_ip() {
    LvNetInterfaceInfo nics[16]{};
    const int n = lv_net_list_interfaces(nics, 16);
    for (int i = 0; i < n; ++i) {
        if (nics[i].is_up && nics[i].ipv4_address[0] != '\0' &&
            nics[i].type != LV_NET_IFACE_VIRTUAL) {
            return nics[i].ipv4_address;
        }
    }
    for (int i = 0; i < n; ++i) {
        if (nics[i].is_up && nics[i].ipv4_address[0] != '\0') {
            return nics[i].ipv4_address;
        }
    }
    return "127.0.0.1";
}

}  // namespace

// ==============================================================================
// SenderSlotCoordinator
// ==============================================================================

SenderSlotCoordinator::SenderSlotCoordinator(int slot_index) : slot_index_(slot_index) {
    lvs_default_slot_config(slot_index, &cfg_);
    camera_uuid_ = make_slot_uuid(slot_index, cfg_.video_device_id);
    stream_id_   = lv_ullc_stream_id_from_uuid(camera_uuid_.c_str());
}

SenderSlotCoordinator::~SenderSlotCoordinator() {
    stop_all();
}

void SenderSlotCoordinator::set_network_interfaces(const std::string& primary_nic,
                                                   const std::string& secondary_nic,
                                                   bool enable_preview) {
    std::lock_guard<std::mutex> lk(lifecycle_mu_);
    primary_nic_ip_   = primary_nic;
    secondary_nic_ip_ = secondary_nic;
    enable_preview_.store(enable_preview, std::memory_order_release);

    std::lock_guard<std::mutex> tlk(tx_data_mu_);
    if (lvsp_tx_) {
        (void)lv_sender_set_network_interfaces(
            lvsp_tx_,
            primary_nic_ip_.empty() ? nullptr : primary_nic_ip_.c_str(),
            secondary_nic_ip_.empty() ? nullptr : secondary_nic_ip_.c_str());
    }
}

LvsSlotConfig SenderSlotCoordinator::current_config() const {
    std::lock_guard<std::mutex> lk(lifecycle_mu_);
    return cfg_;
}

int SenderSlotCoordinator::apply_config(const LvsSlotConfig& next_in, bool engine_running) {
    std::lock_guard<std::mutex> lk(lifecycle_mu_);
    LvsSlotConfig next = next_in;
    next.width  = std::clamp(next.width > 0 ? (next.width & ~1) : 1920, 160, 3840);
    next.height = std::clamp(next.height > 0 ? (next.height & ~1) : 1080, 90, 2160);
    next.fps    = std::clamp(next.fps > 0 ? next.fps : 60, 10, 120);
    if (next.on_air_kbps < 2000u) next.on_air_kbps = 35000u;
    if (next.preview_kbps < 1500u) next.preview_kbps = 12000u;
    if (next.dest_port == 0u) next.dest_port = 5006u;
    if (next.preferred_lvsp_port == 0u) next.preferred_lvsp_port = static_cast<uint16_t>(5029 + slot_index_);
    if (next.camera_name[0] == '\0') {
        std::snprintf(next.camera_name, sizeof(next.camera_name), "Cam %d", slot_index_ + 1);
    }

    const bool was_tx = transmitting_;
    cfg_              = next;
    engine_active_    = engine_running;
    camera_uuid_      = make_slot_uuid(slot_index_, cfg_.video_device_id);
    stream_id_        = lv_ullc_stream_id_from_uuid(camera_uuid_.c_str());

    if (!engine_running || !cfg_.enabled || cfg_.video_device_id[0] == '\0') {
        rebuild_pipeline_locked(false, false);
        return LVS_OK;
    }

    const bool want_tx = was_tx || (cfg_.auto_start_tx != 0);
    rebuild_pipeline_locked(true, want_tx);
    return LVS_OK;
}

int SenderSlotCoordinator::set_transmitting(bool transmitting) {
    std::lock_guard<std::mutex> lk(lifecycle_mu_);
    if (!engine_active_ || !cfg_.enabled || cfg_.video_device_id[0] == '\0') {
        if (!transmitting) {
            stop_tx_locked();
            return LVS_OK;
        }
        return LVS_ERR_NOT_RUNNING;
    }
    if (transmitting == transmitting_) return LVS_OK;
    if (transmitting) {
        if (!cam_backend_ || !cam_backend_->is_running()) {
            rebuild_pipeline_locked(true, true);
        } else {
            transmitting_ = true;
            if (cfg_.protocol_mode == LVS_PROTO_LVSP_PUSH) {
                start_lvsp_push_tx_locked();
            } else {
                start_ullc_standby_server_locked();
            }
        }
    } else {
        stop_tx_locked();
    }
    return LVS_OK;
}

int SenderSlotCoordinator::force_keyframe() {
    std::lock_guard<std::mutex> tlk(tx_data_mu_);
    if (lvsp_tx_) {
        (void)lv_sender_force_keyframe(lvsp_tx_);
    }
#if defined(LVS_HAS_ULLC_TX)
    if (ullc_tx_ && ullc_tx_->is_running()) {
        (void)ullc_tx_->bump_epoch_for_lens_switch();
    }
#endif
    return LVS_OK;
}

void SenderSlotCoordinator::stop_all() {
    std::lock_guard<std::mutex> lk(lifecycle_mu_);
    engine_active_ = false;
    rebuild_pipeline_locked(false, false);
}

void SenderSlotCoordinator::rebuild_pipeline_locked(bool start_capture, bool start_tx) {
    stop_tx_locked();
    stop_capture_locked();

    if (!start_capture || !cfg_.enabled || cfg_.video_device_id[0] == '\0') {
        return;
    }

    cam_backend_ = create_camera_backend(cfg_.video_device_id, slot_index_);
    if (cam_backend_) {
        (void)cam_backend_->start(
            cfg_.width, cfg_.height, cfg_.fps,
            [this](const yuv::PlanarI420Frame& f, uint64_t ts_ns, const char* fmt, bool reconn) {
                this->on_captured_video_frame(f, ts_ns, fmt, reconn);
            });
    }

    const bool is_synth = (std::strncmp(cfg_.video_device_id, "synthetic:", 10) == 0);
    const std::string vname = cam_backend_ ? cam_backend_->friendly_name() : "";
    const std::string resolved_aud =
        resolve_companion_audio_device_id(cfg_.audio_device_id, vname, is_synth);
    if (!resolved_aud.empty()) {
        audio_backend_ = create_audio_input_backend(resolved_aud, slot_index_);
        if (audio_backend_) {
            audio_backend_->set_gain_and_mute(cfg_.audio_gain_db, cfg_.audio_muted != 0);
            (void)audio_backend_->start([this](const int16_t* pcm, int frames, uint32_t ts_us) {
                this->on_captured_audio_chunk(pcm, frames, ts_us);
            });
        }
    }

    if (start_tx) {
        transmitting_ = true;
        if (cfg_.protocol_mode == LVS_PROTO_LVSP_PUSH) {
            start_lvsp_push_tx_locked();
        } else {
            start_ullc_standby_server_locked();
        }
    }
}

void SenderSlotCoordinator::stop_capture_locked() {
    if (audio_backend_) {
        audio_backend_->stop();
        audio_backend_.reset();
    }
    if (cam_backend_) {
        cam_backend_->stop();
        cam_backend_.reset();
    }
    preview_mailbox_.clear();
    cap_fps_.store(0.0f, std::memory_order_relaxed);
    cap_fps_t0_ns_ = 0;
    cap_fps_cnt_   = 0;
}

void SenderSlotCoordinator::stop_tx_locked() {
    transmitting_ = false;
    LvUllcCamServerHandle* srv_to_close = ullc_srv_;
    ullc_srv_ = nullptr;
    if (srv_to_close) {
        lv_ullc_cam_server_destroy(srv_to_close);
    }

    std::lock_guard<std::mutex> tlk(tx_data_mu_);
#if defined(LVS_HAS_ULLC_TX)
    if (ullc_tx_) {
        ullc_tx_->stop();
        ullc_tx_.reset();
    }
#endif
    if (ullc_audio_tx_) {
        lv_sender_stop(ullc_audio_tx_);
        lv_sender_destroy(ullc_audio_tx_);
        ullc_audio_tx_ = nullptr;
    }
    if (lvsp_tx_) {
        lv_sender_stop(lvsp_tx_);
        lv_sender_destroy(lvsp_tx_);
        lvsp_tx_ = nullptr;
    }
    if (tally_handle_) {
        lv_tally_intercom_destroy(tally_handle_);
        tally_handle_ = nullptr;
    }
    lvsp_tally_.store(0u, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> mlk(meta_mu_);
        active_rx_ip_.clear();
        active_rx_port_ = 0;
    }
}

void SenderSlotCoordinator::start_lvsp_push_tx_locked() {
    std::lock_guard<std::mutex> tlk(tx_data_mu_);
    if (lvsp_tx_) {
        lv_sender_stop(lvsp_tx_);
        lv_sender_destroy(lvsp_tx_);
        lvsp_tx_ = nullptr;
    }

    const char* dst_ip = (cfg_.dest_ip[0] != '\0') ? cfg_.dest_ip : "127.0.0.1";
    const uint16_t dst_port = (cfg_.dest_port > 0) ? cfg_.dest_port : 5006u;

    LV_SenderConfig sc{};
    lv_sdk_sender_config_default(&sc);
    copy_cstr(sc.dest_ip, sizeof(sc.dest_ip), dst_ip);
    sc.dest_port     = dst_port;
    sc.width         = cfg_.width;
    sc.height        = cfg_.height;
    sc.fps           = double(cfg_.fps);
    sc.quality       = 86;
    sc.fec_group_size = 6;
    sc.adaptive_quality = 1;
    sc.bitrate_kbps  = cfg_.on_air_kbps;
    sc.codec         = (cfg_.lvsp_codec == LVS_CODEC_H265)   ? LV_CODEC_H265
                     : (cfg_.lvsp_codec == LVS_CODEC_H264)   ? LV_CODEC_H264
                                                             : LV_CODEC_LANVID_DCT;

    lvsp_tx_ = lv_sender_create();
    if (lvsp_tx_) {
        (void)lv_sender_set_network_interfaces(
            lvsp_tx_,
            primary_nic_ip_.empty() ? nullptr : primary_nic_ip_.c_str(),
            secondary_nic_ip_.empty() ? nullptr : secondary_nic_ip_.c_str());
        if (lv_sdk_sender_start(lvsp_tx_, &sc) != LV_OK) {
            lv_sender_destroy(lvsp_tx_);
            lvsp_tx_ = nullptr;
        }
    }

    if (tally_handle_) {
        lv_tally_intercom_destroy(tally_handle_);
        tally_handle_ = nullptr;
    }
    tally_handle_ = lv_tally_intercom_create_camera(dst_ip, 5022u, stream_id_, cfg_.camera_name);
    if (tally_handle_) {
        lv_camera_set_tally_callback(tally_handle_, &SenderSlotCoordinator::lvsp_tally_cb, this);
        lv_tally_intercom_update_camera_telemetry(tally_handle_, 100u, 36);
    }

    std::lock_guard<std::mutex> mlk(meta_mu_);
    active_rx_ip_   = dst_ip;
    active_rx_port_ = dst_port;
}

void SenderSlotCoordinator::start_ullc_standby_server_locked() {
    assigned_gpu_ = choose_balanced_gpu_index(slot_index_, cfg_.gpu_device_index);
    const uint16_t pref_port = cfg_.preferred_lvsp_port > 0
                                   ? cfg_.preferred_lvsp_port
                                   : static_cast<uint16_t>(5029 + slot_index_);
#if defined(LVS_HAS_ULLC_TX)
    const char* codecs = "ullc12.2,hevc,h264";
#else
    const char* codecs = "hevc,h264,dct";
#endif
    ullc_srv_ = lv_ullc_cam_server_create(camera_uuid_.c_str(), cfg_.camera_name, codecs, pref_port);
    if (ullc_srv_) {
        lv_ullc_cam_server_set_callbacks(
            ullc_srv_,
            &SenderSlotCoordinator::ullc_on_start_cb,
            &SenderSlotCoordinator::ullc_on_reconfig_cb,
            &SenderSlotCoordinator::ullc_on_stop_cb,
            this);
        lv_ullc_cam_server_set_camera_ctrl_callback(
            ullc_srv_,
            &SenderSlotCoordinator::ullc_on_cam_ctrl_cb,
            this);
    }
}

int SenderSlotCoordinator::ullc_on_start_cb(const LV_UllcStartCmd* cmd, LV_UllcStartAck* out_ack, void* ud) {
    if (!cmd || !out_ack || !ud) return -1;
    return static_cast<SenderSlotCoordinator*>(ud)->handle_ullc_start(*cmd, *out_ack);
}
void SenderSlotCoordinator::ullc_on_reconfig_cb(const LV_UllcReconfigCmd* cmd, void* ud) {
    if (cmd && ud) static_cast<SenderSlotCoordinator*>(ud)->handle_ullc_reconfig(*cmd);
}
void SenderSlotCoordinator::ullc_on_stop_cb(const LV_UllcStopCmd* cmd, void* ud) {
    if (cmd && ud) static_cast<SenderSlotCoordinator*>(ud)->handle_ullc_stop(*cmd);
}
void SenderSlotCoordinator::ullc_on_cam_ctrl_cb(const LV_UllcCameraCtrlCmd* cmd, void* ud) {
    if (cmd && ud) static_cast<SenderSlotCoordinator*>(ud)->handle_ullc_cam_ctrl(*cmd);
}
void SenderSlotCoordinator::lvsp_tally_cb(const LV_TallyState* st, void* ud) {
    if (!st || !ud) return;
    static_cast<SenderSlotCoordinator*>(ud)->lvsp_tally_.store(st->tally_state, std::memory_order_relaxed);
}

int SenderSlotCoordinator::handle_ullc_start(const LV_UllcStartCmd& cmd, LV_UllcStartAck& out_ack) {
#if defined(LVS_HAS_ULLC_TX)
    if (!cmd.rx_ipv4[0] || cmd.rx_udp_port == 0u) return -1;

    std::lock_guard<std::mutex> tlk(tx_data_mu_);
    if (ullc_tx_) {
        ullc_tx_->stop();
        ullc_tx_.reset();
    }
    if (ullc_audio_tx_) {
        lv_sender_stop(ullc_audio_tx_);
        lv_sender_destroy(ullc_audio_tx_);
        ullc_audio_tx_ = nullptr;
    }

    assigned_gpu_ = choose_balanced_gpu_index(slot_index_, cfg_.gpu_device_index);

    ullc::DesktopLiveTxConfig tcfg{};
    tcfg.dst_ipv4             = cmd.rx_ipv4;
    tcfg.dst_port             = cmd.rx_udp_port;
    tcfg.stream_id            = cmd.stream_id ? cmd.stream_id : stream_id_;
    tcfg.width                = (cfg_.width <= 1280 || (cmd.width > 0 && cmd.width <= 1280)) ? 1280u : 1920u;
    tcfg.height               = (tcfg.width == 1280u) ? 720u : 1080u;
    tcfg.target_fps           = (cmd.fps >= 15u && cmd.fps <= 60u) ? cmd.fps : uint32_t(std::clamp(cfg_.fps, 15, 60));
    tcfg.on_air_kbps          = (cmd.on_air_kbps >= 3000u) ? cmd.on_air_kbps : cfg_.on_air_kbps;
    tcfg.preview_kbps         = (cmd.preview_kbps >= 2000u) ? cmd.preview_kbps : cfg_.preview_kbps;
    tcfg.auto_tally_bitrate   = (cmd.auto_tally_bitrate != 0u);
    tcfg.initial_tally_on_air = (cmd.initial_tally >= 2u) ? 1u : 0u;
    tcfg.initial_epoch_id     = 1u;
    tcfg.enable_warm_standby  = false;
    tcfg.preview_half_cadence = (tcfg.target_fps > 30u);
    tcfg.gpu_device_index     = (assigned_gpu_ >= 0) ? uint32_t(assigned_gpu_) : 0u;

    auto tx = std::make_unique<ullc::UllcDesktopLiveTransmitter>();
    if (!tx->start(tcfg)) {
        return -1;
    }

    out_ack.status              = 0;
    out_ack.stream_id           = tcfg.stream_id;
    out_ack.canonical_ctrl_port = tx->canonical_ctrl_port();
    out_ack.epoch_id            = 1u;
    out_ack.thermal_level       = 0u;
    out_ack.sensor_fps_x10      = static_cast<uint16_t>(tcfg.target_fps * 10u);
    out_ack.t_hal_p50_us        = 2500u;
    copy_cstr(out_ack.camera_uuid, sizeof(out_ack.camera_uuid), camera_uuid_.c_str());
    copy_cstr(out_ack.camera_name, sizeof(out_ack.camera_name), cfg_.camera_name);

    ullc_tx_ = std::move(tx);

    // Optional companion 48 kHz audio sender to receiver's LVSP audio port (e.g. :5006)
    if (cmd.rx_audio_port > 0u && std::strcmp(cfg_.audio_device_id, "none") != 0 && cfg_.audio_device_id[0] != '\0') {
        LV_SenderConfig asc{};
        lv_sdk_sender_config_default(&asc);
        copy_cstr(asc.dest_ip, sizeof(asc.dest_ip), cmd.rx_ipv4);
        asc.dest_port = cmd.rx_audio_port;
        asc.width     = 320;
        asc.height    = 180;
        asc.fps       = 15.0;
        ullc_audio_tx_ = lv_sender_create();
        if (ullc_audio_tx_ && lv_sdk_sender_start(ullc_audio_tx_, &asc) != LV_OK) {
            lv_sender_destroy(ullc_audio_tx_);
            ullc_audio_tx_ = nullptr;
        }
    }

    {
        std::lock_guard<std::mutex> mlk(meta_mu_);
        active_rx_ip_   = cmd.rx_ipv4;
        active_rx_port_ = cmd.rx_udp_port;
    }
    return 0;
#else
    (void)cmd;
    (void)out_ack;
    return -1;
#endif
}

void SenderSlotCoordinator::handle_ullc_reconfig(const LV_UllcReconfigCmd& cmd) {
#if defined(LVS_HAS_ULLC_TX)
    std::lock_guard<std::mutex> tlk(tx_data_mu_);
    if (ullc_tx_ && ullc_tx_->is_running()) {
        const uint32_t w = (cmd.width > 0u) ? cmd.width : uint32_t(cfg_.width <= 1280 ? 1280 : 1920);
        const uint32_t h = (cmd.height > 0u) ? cmd.height : ((w <= 1280u) ? 720u : 1080u);
        (void)ullc_tx_->reconfigure(
            cmd.on_air_kbps >= 3000u ? cmd.on_air_kbps : cfg_.on_air_kbps,
            cmd.preview_kbps >= 2000u ? cmd.preview_kbps : cfg_.preview_kbps,
            cmd.auto_tally_bitrate != 0u,
            w, h, cmd.fps);
    }
#else
    (void)cmd;
#endif
}

void SenderSlotCoordinator::handle_ullc_stop(const LV_UllcStopCmd& cmd) {
    (void)cmd;
#if defined(LVS_HAS_ULLC_TX)
    std::lock_guard<std::mutex> tlk(tx_data_mu_);
    if (ullc_tx_) {
        ullc_tx_->stop();
        ullc_tx_.reset();
    }
    if (ullc_audio_tx_) {
        lv_sender_stop(ullc_audio_tx_);
        lv_sender_destroy(ullc_audio_tx_);
        ullc_audio_tx_ = nullptr;
    }
    {
        std::lock_guard<std::mutex> mlk(meta_mu_);
        active_rx_ip_.clear();
        active_rx_port_ = 0;
    }
#endif
}

void SenderSlotCoordinator::handle_ullc_cam_ctrl(const LV_UllcCameraCtrlCmd& cmd) {
    OpticalControlReq req{};
    req.reset_auto   = (cmd.flags & LV_ULLC_CAM_FLAG_RESET_AUTO) != 0u;
    req.af_mode      = int(cmd.af_mode);
    req.focus_permil = int(cmd.focus_permil);
    req.ae_lock      = (cmd.ae_lock == LV_ULLC_CAM_AE_UNCHANGED) ? -1 : int(cmd.ae_lock);
    req.ev_x10       = (cmd.ev_x10 == LV_ULLC_CAM_EV_UNCHANGED) ? -999 : int(cmd.ev_x10);
    req.zoom_x100    = int(cmd.zoom_x100);
    if (cam_backend_) {
        cam_backend_->apply_optical_control(req);
    }
}

void SenderSlotCoordinator::on_captured_video_frame(const yuv::PlanarI420Frame& raw_frame,
                                                    uint64_t ts_ns,
                                                    const char* fmt_label,
                                                    bool is_reconnecting_slate) {
    if (raw_frame.width <= 0 || raw_frame.height <= 0) return;

    if (!is_reconnecting_slate) {
        frames_captured_.fetch_add(1, std::memory_order_relaxed);
        cap_w_.store(raw_frame.width, std::memory_order_relaxed);
        cap_h_.store(raw_frame.height, std::memory_order_relaxed);
        ++cap_fps_cnt_;
        if (cap_fps_t0_ns_ == 0ull) {
            cap_fps_t0_ns_ = ts_ns;
        } else if (ts_ns > cap_fps_t0_ns_ + 500'000'000ULL) {
            const double dt = double(ts_ns - cap_fps_t0_ns_) * 1e-9;
            cap_fps_.store(static_cast<float>(double(cap_fps_cnt_) / dt), std::memory_order_relaxed);
            cap_fps_t0_ns_ = ts_ns;
            cap_fps_cnt_   = 0;
        }
        std::lock_guard<std::mutex> mlk(meta_mu_);
        cap_fmt_label_ = fmt_label ? fmt_label : "NV12";
    }

    int target_w = cfg_.width;
    int target_h = cfg_.height;
#if defined(LVS_HAS_ULLC_TX)
    {
        std::lock_guard<std::mutex> tlk(tx_data_mu_);
        if (ullc_tx_ && ullc_tx_->is_running()) {
            const auto ust = ullc_tx_->stats();
            target_w = int(ust.active_width > 0 ? ust.active_width : 1920u);
            target_h = int(ust.active_height > 0 ? ust.active_height : 1080u);
        }
    }
#endif

    yuv::transform_i420(raw_frame, target_w, target_h,
                        cfg_.rotation_deg, cfg_.mirror_horizontal != 0,
                        scaled_work_);

    if (enable_preview_.load(std::memory_order_acquire)) {
        preview_mailbox_.publish_from_i420(scaled_work_, ts_ns, 960);
    }

    std::lock_guard<std::mutex> tlk(tx_data_mu_);
#if defined(LVS_HAS_ULLC_TX)
    if (ullc_tx_ && ullc_tx_->is_running()) {
        (void)ullc_tx_->push_camera_yuv420(
            scaled_work_.y.data(), scaled_work_.width,
            scaled_work_.u.data(), scaled_work_.v.data(),
            scaled_work_.width / 2, 1,
            scaled_work_.width, scaled_work_.height,
            static_cast<int64_t>(ts_ns),
            8'333'333LL,
            2'500'000LL,
            static_cast<int64_t>(ts_ns));
    }
#endif
    if (lvsp_tx_) {
        LV_YuvPlanes planes{};
        planes.plane_y         = scaled_work_.y.data();
        planes.plane_u         = scaled_work_.u.data();
        planes.plane_v         = scaled_work_.v.data();
        planes.y_stride        = scaled_work_.width;
        planes.u_stride        = scaled_work_.width / 2;
        planes.v_stride        = scaled_work_.width / 2;
        planes.uv_pixel_stride = 1;
        planes.pixel_format    = LV_PIXEL_FORMAT_I420;
        const uint32_t ts_us   = static_cast<uint32_t>((ts_ns / 1000ULL) & 0xFFFFFFFFULL);
        (void)lv_sender_push_yuv_planes(lvsp_tx_, &planes, scaled_work_.width, scaled_work_.height, ts_us);
    }
}

void SenderSlotCoordinator::on_captured_audio_chunk(const int16_t* stereo_pcm16,
                                                    int num_frames,
                                                    uint32_t ts_us) {
    if (!stereo_pcm16 || num_frames <= 0) return;
    std::lock_guard<std::mutex> tlk(tx_data_mu_);
    if (lvsp_tx_) {
        (void)lv_sender_push_audio_chunk(lvsp_tx_, stereo_pcm16, num_frames, 48000, 2,
                                         LV_AUDIO_FORMAT_PCM16, ts_us);
    }
    if (ullc_audio_tx_) {
        (void)lv_sender_push_audio_chunk(ullc_audio_tx_, stereo_pcm16, num_frames, 48000, 2,
                                         LV_AUDIO_FORMAT_PCM16, ts_us);
    }
}

void SenderSlotCoordinator::tick_maintenance(uint64_t now_ms) {
    (void)now_ms;
    if (audio_backend_) {
        audio_backend_->set_gain_and_mute(cfg_.audio_gain_db, cfg_.audio_muted != 0);
    }

    uint8_t ullc_tally    = 0u;
    bool    has_ullc_ep   = false;
    LV_UllcEpochInfo ep{};
    {
        std::lock_guard<std::mutex> tlk(tx_data_mu_);
        if (tally_handle_) {
            lv_tally_intercom_poll(tally_handle_);
        }
#if defined(LVS_HAS_ULLC_TX)
        if (ullc_tx_ && ullc_tx_->is_running()) {
            ullc_tx_->notify_lvsp_keepalive();
            const auto ust = ullc_tx_->stats();
            ullc_tally        = ust.last_tally_on_air ? 2u : 1u;
            ep.stream_id      = stream_id_;
            ep.epoch_id       = ust.active_epoch_id ? ust.active_epoch_id : 1u;
            ep.thermal_level  = 0u;
            ep.width          = ust.active_width;
            ep.height         = ust.active_height;
            ep.fx_q4          = 1400u * 16u;
            ep.fy_q4          = 1400u * 16u;
            ep.sensor_fps_x10 = static_cast<uint16_t>(ust.active_fps * 10u);
            ep.reserved       = lv_ullc_pack_battery(100, 1); // Desktop AC Power 100%
            ep.t_hal_p50_us   = 2500u;
            ep.tx_frames_sent = ust.frames_encoded;
            has_ullc_ep       = true;
        }
#endif
    }

    std::lock_guard<std::mutex> lk(lifecycle_mu_);
    if (ullc_srv_) {
        lv_ullc_cam_server_update_state(ullc_srv_, ullc_tally, has_ullc_ep ? &ep : nullptr);
        if (has_ullc_ep) {
            (void)lv_ullc_cam_server_broadcast_epoch_info(ullc_srv_, &ep);
        }
    }
}

bool SenderSlotCoordinator::acquire_preview(uint64_t after_seq, LvsPreviewFrameView& out_view) {
    return preview_mailbox_.acquire_latest(after_seq, out_view);
}

LvsSlotStatus SenderSlotCoordinator::status_snapshot() const {
    LvsSlotStatus st{};
    st.slot_index = slot_index_;

    std::string phys_name;
    bool cam_reconn = false;
    bool cam_run    = false;
    {
        std::lock_guard<std::mutex> lk(lifecycle_mu_);
        st.enabled            = cfg_.enabled;
        st.transmitting       = transmitting_ ? 1u : 0u;
        st.protocol_mode      = cfg_.protocol_mode;
        st.assigned_gpu_index = assigned_gpu_;
        st.stream_id          = stream_id_;
        st.bound_lvsp_port    = ullc_srv_ ? lv_ullc_cam_server_port(ullc_srv_) : 0u;
        copy_cstr(st.camera_uuid, sizeof(st.camera_uuid), camera_uuid_.c_str());
        copy_cstr(st.camera_name, sizeof(st.camera_name), cfg_.camera_name);
        st.encode_width       = cfg_.width;
        st.encode_height      = cfg_.height;
        if (cam_backend_) {
            phys_name  = cam_backend_->friendly_name();
            cam_reconn = cam_backend_->is_reconnecting();
            cam_run    = cam_backend_->is_running();
        }
        if (audio_backend_) {
            st.audio_peak_dbfs = audio_backend_->peak_dbfs();
            st.audio_rms_dbfs  = audio_backend_->rms_dbfs();
        } else {
            st.audio_peak_dbfs = -120.0f;
            st.audio_rms_dbfs  = -120.0f;
        }
    }
    copy_cstr(st.physical_device_name, sizeof(st.physical_device_name), phys_name.c_str());
    st.frames_captured = frames_captured_.load(std::memory_order_relaxed);
    st.capture_width   = cap_w_.load(std::memory_order_relaxed);
    st.capture_height  = cap_h_.load(std::memory_order_relaxed);
    st.capture_fps     = cap_fps_.load(std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> mlk(meta_mu_);
        copy_cstr(st.capture_format, sizeof(st.capture_format), cap_fmt_label_.c_str());
        copy_cstr(st.receiver_ip, sizeof(st.receiver_ip), active_rx_ip_.c_str());
        st.dest_udp_port = active_rx_port_;
    }

    bool active_wire_tx = false;
    {
        std::lock_guard<std::mutex> tlk(tx_data_mu_);
#if defined(LVS_HAS_ULLC_TX)
        if (ullc_tx_ && ullc_tx_->is_running()) {
            active_wire_tx      = true;
            const auto ust      = ullc_tx_->stats();
            st.gpu_active       = ust.vulkan_active ? 1u : 0u;
            st.tally_state      = static_cast<uint8_t>(ust.last_tally_on_air ? LVS_TALLY_PROGRAM : LVS_TALLY_PREVIEW);
            st.encode_width     = int32_t(ust.active_width);
            st.encode_height    = int32_t(ust.active_height);
            st.encode_fps       = float(ust.active_fps);
            st.bitrate_mbps     = float(ust.inst_bitrate_mbps > 0.05 ? ust.inst_bitrate_mbps : ust.avg_bitrate_mbps);
            st.encode_ms        = float(ust.vulkan_active ? (ust.ema_vk_run_ms + ust.ema_quant_ms) : ust.ema_total_ms);
            st.rtt_ms           = float(ust.rtt_p50_ms);
            st.frames_encoded   = ust.frames_encoded;
            st.packets_sent     = ust.pkts_sent;
            st.fec_repairs_sent = ust.fec_repair_sent;
            char elbl[64]{};
            if (ust.vulkan_active) {
                std::snprintf(elbl, sizeof(elbl), "ULLC-HE VK (GPU%d: %s)",
                              std::max(0, st.assigned_gpu_index), ust.gpu_name.c_str());
            } else {
                std::snprintf(elbl, sizeof(elbl), "ULLC v12.2 CPU");
            }
            copy_cstr(st.encoder_label, sizeof(st.encoder_label), elbl);
        } else
#endif
        if (lvsp_tx_) {
            LV_StreamStats lvs{};
            if (lv_sender_get_stream_stats(lvsp_tx_, &lvs) == LV_OK) {
                active_wire_tx    = (lvs.frames_total > 0);
                st.gpu_active     = (lvs.codec_is_hardware != 0) ? 1u : 0u;
                st.tally_state    = lvsp_tally_.load(std::memory_order_relaxed);
                st.encode_fps     = float(lvs.fps > 0.1 ? lvs.fps : st.capture_fps);
                st.bitrate_mbps   = float(lvs.bitrate_mbps);
                st.encode_ms      = float(lvs.encode_ms);
                st.rtt_ms         = float(lvs.latency_p50_ms);
                st.frames_encoded = lvs.frames_total;
                st.packets_sent   = lvs.packets_total;
                copy_cstr(st.encoder_label, sizeof(st.encoder_label),
                          lvs.codec_backend[0] ? lvs.codec_backend : "LVSP v1");
            }
        }
    }

    if (!st.enabled) {
        st.run_state = LVS_SLOT_STOPPED;
        copy_cstr(st.encoder_label, sizeof(st.encoder_label), "Вимкнено");
    } else if (cam_reconn) {
        st.run_state = LVS_SLOT_RECONNECTING;
    } else if (active_wire_tx) {
        st.run_state = LVS_SLOT_STREAMING;
    } else if (st.transmitting || cam_run) {
        st.run_state = LVS_SLOT_STANDBY;
        if (st.encoder_label[0] == '\0') {
            copy_cstr(st.encoder_label, sizeof(st.encoder_label),
                      st.protocol_mode == LVS_PROTO_ULLC_AUTO ? "ULLC-HE Standby" : "LVSP Ready");
        }
    } else {
        st.run_state = LVS_SLOT_STOPPED;
    }
    return st;
}

// ==============================================================================
// SenderEngineImpl
// ==============================================================================

SenderEngineImpl::SenderEngineImpl() {
    (void)lv_init();
    lvs_default_engine_config(&cfg_);
    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        slots_[size_t(i)] = std::make_unique<SenderSlotCoordinator>(i);
    }
}

SenderEngineImpl::~SenderEngineImpl() {
    stop();
}

int SenderEngineImpl::start(const LvsEngineConfig& cfg) {
    stop();
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        cfg_ = cfg;
        if (cfg_.config_path[0] == '\0') {
            resolved_cfg_path_ = resolve_default_sender_config_path();
        } else {
            resolved_cfg_path_ = cfg_.config_path;
        }
    }

    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        slots_[size_t(i)]->set_network_interfaces(
            cfg.bind_nic_ip, cfg.secondary_nic_ip, cfg.enable_local_preview != 0);
        slots_[size_t(i)]->apply_config(cfg.slots[i], true);
    }

    running_.store(true, std::memory_order_release);
    maintenance_thread_ = std::thread(&SenderEngineImpl::maintenance_loop, this);
    return LVS_OK;
}

void SenderEngineImpl::stop() {
    running_.store(false, std::memory_order_release);
    if (maintenance_thread_.joinable()) {
        maintenance_thread_.join();
    }
    for (auto& sl : slots_) {
        if (sl) sl->stop_all();
    }
}

int SenderEngineImpl::save_config() {
    LvsEngineConfig snap{};
    std::string path;
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        snap = cfg_;
        path = resolved_cfg_path_.empty() ? resolve_default_sender_config_path() : resolved_cfg_path_;
    }
    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        snap.slots[i] = slots_[size_t(i)]->current_config();
    }
    return save_engine_config_file(path, snap) ? LVS_OK : LVS_ERR_INTERNAL;
}

int SenderEngineImpl::configure_slot(int slot_idx, const LvsSlotConfig& cfg) {
    if (slot_idx < 0 || slot_idx >= LVS_MAX_SLOTS) return LVS_ERR_INVALID_ARG;
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        cfg_.slots[slot_idx] = cfg;
    }
    return slots_[size_t(slot_idx)]->apply_config(cfg, running_.load(std::memory_order_acquire));
}

int SenderEngineImpl::get_slot_config(int slot_idx, LvsSlotConfig& out_cfg) const {
    if (slot_idx < 0 || slot_idx >= LVS_MAX_SLOTS) return LVS_ERR_INVALID_ARG;
    out_cfg = slots_[size_t(slot_idx)]->current_config();
    return LVS_OK;
}

int SenderEngineImpl::set_slot_transmitting(int slot_idx, bool transmitting) {
    if (slot_idx < 0 || slot_idx >= LVS_MAX_SLOTS) return LVS_ERR_INVALID_ARG;
    return slots_[size_t(slot_idx)]->set_transmitting(transmitting);
}

int SenderEngineImpl::start_all_enabled_slots() {
    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        const auto sc = slots_[size_t(i)]->current_config();
        if (sc.enabled && sc.video_device_id[0] != '\0') {
            (void)slots_[size_t(i)]->set_transmitting(true);
        }
    }
    return LVS_OK;
}

int SenderEngineImpl::stop_all_slots() {
    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        (void)slots_[size_t(i)]->set_transmitting(false);
    }
    return LVS_OK;
}

int SenderEngineImpl::force_slot_keyframe(int slot_idx) {
    if (slot_idx < 0 || slot_idx >= LVS_MAX_SLOTS) return LVS_ERR_INVALID_ARG;
    return slots_[size_t(slot_idx)]->force_keyframe();
}

int SenderEngineImpl::get_slot_status(int slot_idx, LvsSlotStatus& out_status) const {
    if (slot_idx < 0 || slot_idx >= LVS_MAX_SLOTS) return LVS_ERR_INVALID_ARG;
    out_status = slots_[size_t(slot_idx)]->status_snapshot();
    return LVS_OK;
}

int SenderEngineImpl::get_telemetry(LvsEngineTelemetry& out_tel) const {
    out_tel = LvsEngineTelemetry{};
    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        const auto st = slots_[size_t(i)]->status_snapshot();
        if (st.enabled) ++out_tel.active_slots;
        if (st.run_state == LVS_SLOT_STREAMING) ++out_tel.streaming_slots;
        if (st.tally_state == LVS_TALLY_PROGRAM) ++out_tel.program_on_air_slots;
        out_tel.total_bitrate_mbps   += st.bitrate_mbps;
        out_tel.max_encode_ms         = std::max(out_tel.max_encode_ms, st.encode_ms);
        out_tel.total_frames_encoded += st.frames_encoded;
        out_tel.total_packets_sent   += st.packets_sent;
    }

    const std::string lan_ip = query_primary_lan_ip();
    copy_cstr(out_tel.local_lan_ip, sizeof(out_tel.local_lan_ip), lan_ip.c_str());

#if defined(LVS_HAS_ULLC_TX)
    const uint32_t gcnt = ullc::UllcDesktopLiveTransmitter::vulkan_device_count();
    out_tel.gpu_count   = int32_t(gcnt);
    if (gcnt > 0u) {
        const std::string g0 = ullc::UllcDesktopLiveTransmitter::vulkan_device_name(0u);
        copy_cstr(out_tel.primary_gpu_name, sizeof(out_tel.primary_gpu_name), g0.c_str());
    } else {
        copy_cstr(out_tel.primary_gpu_name, sizeof(out_tel.primary_gpu_name), "CPU");
    }
#else
    out_tel.gpu_count = 0;
    copy_cstr(out_tel.primary_gpu_name, sizeof(out_tel.primary_gpu_name), "CPU / HW MediaFoundation");
#endif
    return LVS_OK;
}

bool SenderEngineImpl::acquire_slot_preview(int slot_idx, uint64_t after_seq, LvsPreviewFrameView& out_view) {
    if (slot_idx < 0 || slot_idx >= LVS_MAX_SLOTS) return false;
    return slots_[size_t(slot_idx)]->acquire_preview(after_seq, out_view);
}

void SenderEngineImpl::maintenance_loop() {
    while (running_.load(std::memory_order_acquire)) {
        const uint64_t now_ms = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
            slots_[size_t(i)]->tick_maintenance(now_ms);
        }
        for (int s = 0; s < 10 && running_.load(std::memory_order_acquire); ++s) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
}

}  // namespace lvs
