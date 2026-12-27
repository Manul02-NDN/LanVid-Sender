#include "core/sender_engine_impl.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "config/sender_config_store.hpp"
#include "lanvid/lv_diag_flight_recorder.h"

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

uint64_t steady_now_ms() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::string lower_ascii_str(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool is_low_tier_gpu_name(const std::string& name) {
    const std::string nl = lower_ascii_str(name);
    if (nl.empty()) return true;
    return nl.find("intel") != std::string::npos ||
           nl.find("uhd") != std::string::npos ||
           nl.find("hd graphics") != std::string::npos ||
           nl.find("iris") != std::string::npos ||
           nl.find("llvmpipe") != std::string::npos ||
           nl.find("swiftshader") != std::string::npos ||
           nl.find("microsoft basic") != std::string::npos ||
           nl.find("software") != std::string::npos;
}

uint64_t query_total_ram_mb() noexcept {
#if defined(_WIN32)
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (::GlobalMemoryStatusEx(&ms)) {
        return static_cast<uint64_t>(ms.ullTotalPhys / (1024ull * 1024ull));
    }
#endif
    return 0ull;
}

bool is_low_spec_tier_host() noexcept {
    const uint32_t hw = std::thread::hardware_concurrency();
    const uint64_t ram_mb = query_total_ram_mb();
    return (hw > 0u && hw <= 2u) || (ram_mb > 0ull && ram_mb <= 4608ull);
}

bool has_hw_mft_video_encoder() noexcept {
    char* json = lv_get_supported_codecs();
    if (!json) return false;
    const std::string s(json);
    lv_free_string(json);
    // Check for any hardware H.264/H.265 encoder reported by MFTEnumEx / VideoToolbox / MediaCodec.
    return s.find("\"encoder_hardware\":true") != std::string::npos ||
           s.find("\"encoder_hardware\": true") != std::string::npos;
}

}  // namespace

bool detect_weak_hardware(std::string* out_reason) {
    if (is_low_spec_tier_host()) {
        if (out_reason) *out_reason = "Low-Spec UMA Tier (<=2C or <=4.5GB RAM)";
        return true;
    }
    const uint32_t hw_threads = std::thread::hardware_concurrency();
    if (hw_threads > 0u && hw_threads <= 4u) {
        if (out_reason) *out_reason = "CPU <= 4 threads";
        return true;
    }
#if defined(LVS_HAS_ULLC_TX)
    const uint32_t gpu_cnt = ullc::UllcDesktopLiveTransmitter::vulkan_device_count();
    if (gpu_cnt == 0u) {
        if (out_reason) *out_reason = "No Vulkan GPU (CPU fallback)";
        return true;
    }
    bool any_discrete = false;
    for (uint32_t i = 0u; i < gpu_cnt; ++i) {
        if (!is_low_tier_gpu_name(ullc::UllcDesktopLiveTransmitter::vulkan_device_name(i))) {
            any_discrete = true;
            break;
        }
    }
    if (!any_discrete) {
        if (out_reason) *out_reason = "Integrated / low-tier GPU only";
        return true;
    }
#endif
    return false;
}

int32_t compute_bounded_slot_encoder_threads(uint32_t active_slots, bool weak_hw_eco) noexcept {
    const uint32_t hw_raw = std::thread::hardware_concurrency();
    const uint32_t hw     = (hw_raw > 0u) ? hw_raw : 4u;
    if (is_low_spec_tier_host()) {
        const uint32_t cap = (hw <= 1u) ? 1u : 2u;
        const uint32_t slots = std::max(1u, active_slots);
        return static_cast<int32_t>(std::clamp(cap / slots, 1u, 2u));
    }
    uint32_t budget       = std::clamp(hw, 4u, 16u);
    if (hw <= 8u) {
        budget = std::min(budget, hw);
    }
    if (weak_hw_eco) {
        budget = std::min(budget, 4u);
    }
    const uint32_t slots = std::max(1u, active_slots);
    // Cap per-slot workers to <= 4 so even dynamic slot additions never explode process threads
    return static_cast<int32_t>(std::clamp(budget / slots, 1u, 4u));
}

// ==============================================================================
// SlotLifecyclePool
// ==============================================================================

SlotLifecyclePool::SlotLifecyclePool(size_t worker_count) {
    const size_t n = std::clamp<size_t>(worker_count, 1u, 4u);
    workers_.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        workers_.emplace_back(&SlotLifecyclePool::worker_main, this);
    }
}

SlotLifecyclePool::~SlotLifecyclePool() {
    shutdown();
}

void SlotLifecyclePool::enqueue(SenderSlotCoordinator* slot) {
    if (!slot) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stop_) return;
        queue_.push_back(slot);
    }
    cv_.notify_one();
}

void SlotLifecyclePool::shutdown() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    for (auto& w : workers_) {
        if (w.joinable()) w.join();
    }
    workers_.clear();
}

void SlotLifecyclePool::worker_main() {
    for (;;) {
        SenderSlotCoordinator* slot = nullptr;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [&]() { return stop_ || !queue_.empty(); });
            if (stop_ && queue_.empty()) return;
            slot = queue_.front();
            queue_.pop_front();
        }
        if (slot) {
            slot->process_pending_requests();
        }
    }
}

// ==============================================================================
// SenderSlotCoordinator
// ==============================================================================
//
// Threading model (AppHang fix + Bounded Thread Pool):
//  * API callers (UI thread) only record the desired state under `req_mu_` and return at once.
//  * A shared bounded 2-worker `SlotLifecyclePool` owns per-slot `lifecycle_mu_` during
//    reconcile and performs every blocking operation (camera / WASAPI open & close, TX setup).
//  * `status_snapshot()` reads `PublishedState` under the leaf `status_mu_` only; live encoder
//    statistics are cached by the maintenance thread, so the UI never waits on a slow device.

SenderSlotCoordinator::SenderSlotCoordinator(int slot_index,
                                             SlotLifecyclePool* pool,
                                             const std::atomic<uint32_t>* configured_enabled_slots)
    : slot_index_(slot_index),
      lifecycle_pool_(pool),
      configured_enabled_slots_(configured_enabled_slots) {
    lvs_default_slot_config(slot_index, &cfg_);
    cfg_         = normalize_config(slot_index, cfg_);
    desired_cfg_ = cfg_;
    camera_uuid_ = make_slot_uuid(slot_index, cfg_.video_device_id);
    stream_id_   = lv_ullc_stream_id_from_uuid(camera_uuid_.c_str());
    {
        std::lock_guard<std::mutex> lk(live_mu_);
        live_.cfg         = cfg_;
        live_.camera_uuid = camera_uuid_;
        live_.stream_id   = stream_id_;
    }
    {
        std::lock_guard<std::mutex> lk(lifecycle_mu_);
        publish_locked();
    }
}

SenderSlotCoordinator::~SenderSlotCoordinator() {
    stop_all();
}

LvsSlotConfig SenderSlotCoordinator::normalize_config(int slot_index, const LvsSlotConfig& in) {
    LvsSlotConfig next = in;
    next.width  = std::clamp(next.width > 0 ? (next.width & ~1) : 1920, 160, 3840);
    next.height = std::clamp(next.height > 0 ? (next.height & ~1) : 1080, 90, 2160);
    next.fps    = std::clamp(next.fps > 0 ? next.fps : 60, 10, 120);
    if (next.on_air_kbps < 2000u) next.on_air_kbps = 35000u;
    if (next.preview_kbps < 1500u) next.preview_kbps = 12000u;
    if (next.dest_port == 0u) next.dest_port = 5006u;
    if (next.preferred_lvsp_port == 0u) next.preferred_lvsp_port = static_cast<uint16_t>(5029 + slot_index);
    if (next.camera_name[0] == '\0') {
        std::snprintf(next.camera_name, sizeof(next.camera_name), "Cam %d", slot_index + 1);
    }
    next.camera_name[sizeof(next.camera_name) - 1]         = '\0';
    next.video_device_id[sizeof(next.video_device_id) - 1] = '\0';
    next.audio_device_id[sizeof(next.audio_device_id) - 1] = '\0';
    next.dest_ip[sizeof(next.dest_ip) - 1]                 = '\0';
    return next;
}

void SenderSlotCoordinator::set_network_interfaces(const std::string& primary_nic,
                                                   const std::string& secondary_nic,
                                                   bool enable_preview,
                                                   bool allow_virtual_cameras) {
    enable_preview_.store(enable_preview, std::memory_order_release);
    allow_virtual_.store(allow_virtual_cameras, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(live_mu_);
        live_.primary_nic   = primary_nic;
        live_.secondary_nic = secondary_nic;
    }
    std::lock_guard<std::mutex> tlk(tx_data_mu_);
    if (lvsp_tx_) {
        (void)lv_sender_set_network_interfaces(
            lvsp_tx_,
            primary_nic.empty() ? nullptr : primary_nic.c_str(),
            secondary_nic.empty() ? nullptr : secondary_nic.c_str());
    }
}

void SenderSlotCoordinator::publish_tx_cache(uint64_t gen, TxStatsCache tc) {
    std::lock_guard<std::mutex> lk(status_mu_);
    if (gen < pub_.tx_gen) return;  // an older observation must never overwrite a newer one
    pub_.tx     = std::move(tc);
    pub_.tx_gen = gen;
}

SenderSlotCoordinator::LiveConfig SenderSlotCoordinator::live_config() const {
    std::lock_guard<std::mutex> lk(live_mu_);
    return live_;
}

LvsSlotConfig SenderSlotCoordinator::current_config() const {
    std::lock_guard<std::mutex> lk(req_mu_);
    return desired_cfg_;
}

void SenderSlotCoordinator::schedule_work_locked() {
    if (!queued_ && lifecycle_pool_) {
        queued_ = true;
        lifecycle_pool_->enqueue(this);
    }
}

int SenderSlotCoordinator::apply_config(const LvsSlotConfig& next_in, bool engine_running) {
    const LvsSlotConfig next = normalize_config(slot_index_, next_in);
    {
        std::lock_guard<std::mutex> lk(req_mu_);
        desired_cfg_           = next;
        desired_engine_active_ = engine_running;
        ++req_gen_;
        schedule_work_locked();
    }
    return LVS_OK;
}

int SenderSlotCoordinator::set_transmitting(bool transmitting) {
    {
        std::lock_guard<std::mutex> lk(req_mu_);
        const bool usable = desired_engine_active_ && desired_cfg_.enabled &&
                            desired_cfg_.video_device_id[0] != '\0';
        if (!usable && transmitting) return LVS_ERR_NOT_RUNNING;
        pending_tx_req_ = transmitting ? 1 : 0;
        ++req_gen_;
        schedule_work_locked();
    }
    return LVS_OK;
}

void SenderSlotCoordinator::request_stop_all() {
    {
        std::lock_guard<std::mutex> lk(req_mu_);
        desired_engine_active_ = false;
        pending_tx_req_        = 0;
        ++req_gen_;
        schedule_work_locked();
    }
}

void SenderSlotCoordinator::stop_all() {
    request_stop_all();
    (void)wait_idle(-1);
}

bool SenderSlotCoordinator::wait_idle(int timeout_ms) {
    std::unique_lock<std::mutex> lk(req_mu_);
    const uint64_t target = req_gen_;
    auto done = [&]() { return done_gen_ >= target; };
    if (timeout_ms < 0) {
        idle_cv_.wait(lk, done);
        return true;
    }
    return idle_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), done);
}

void SenderSlotCoordinator::process_pending_requests() {
    std::unique_lock<std::mutex> lk(req_mu_);
    for (;;) {
        if (req_gen_ == done_gen_) {
            queued_ = false;
            idle_cv_.notify_all();
            return;
        }
        const uint64_t      gen    = req_gen_;
        const LvsSlotConfig next   = desired_cfg_;
        const bool          active = desired_engine_active_;
        const int           tx_req = pending_tx_req_;
        pending_tx_req_            = -1;
        lk.unlock();
        {
            std::lock_guard<std::mutex> llk(lifecycle_mu_);
            reconcile_locked(next, active, tx_req);
        }
        lk.lock();
        done_gen_ = gen;
        idle_cv_.notify_all();
    }
}

bool SenderSlotCoordinator::is_source_unavailable(const char* camera_name,
                                                  const char* video_device_id) const {
    if (!video_device_id || video_device_id[0] == '\0') return false;
    if (std::strncmp(video_device_id, "synthetic:", 10) == 0) return false;
    const std::string cname = camera_name ? camera_name : "";
    // Strict anti-loopback invariant: never capture LanVid's own Virtual Camera output (`LanVid Cam 1..9`).
    if (is_lanvid_own_virtual_camera(cname, video_device_id)) return true;
    if (allow_virtual_.load(std::memory_order_acquire)) return false;
    // Saved virtual cameras (e.g. NDI Webcam / OBS Virtual Camera software devices) are not opened
    // unless the user explicitly enabled virtual cameras: without an active source their
    // Media Foundation stream never delivers a sample.
    return is_probable_virtual_camera(cname, video_device_id);
}

void SenderSlotCoordinator::reconcile_locked(const LvsSlotConfig& next, bool engine_active, int tx_req) {
    const LvsSlotConfig old   = cfg_;
    const bool first          = !applied_once_;
    const bool has_dev        = next.enabled && next.video_device_id[0] != '\0';
    const bool unavailable    = has_dev && is_source_unavailable(next.camera_name, next.video_device_id);
    const bool cap_should     = engine_active && has_dev && !unavailable;

    const bool dev_changed = first || std::strcmp(old.video_device_id, next.video_device_id) != 0;
    const bool fmt_changed = old.width != next.width || old.height != next.height || old.fps != next.fps;
    const bool aud_changed = std::strcmp(old.audio_device_id, next.audio_device_id) != 0;
    const bool tx_changed  = dev_changed ||
                             old.protocol_mode != next.protocol_mode ||
                             old.lvsp_codec != next.lvsp_codec ||
                             old.dest_port != next.dest_port ||
                             old.preferred_lvsp_port != next.preferred_lvsp_port ||
                             old.gpu_device_index != next.gpu_device_index ||
                             std::strcmp(old.dest_ip, next.dest_ip) != 0 ||
                             (next.protocol_mode == LVS_PROTO_LVSP_PUSH && fmt_changed);

    bool want_tx = false;
    if (cap_should) {
        want_tx = (tx_req >= 0) ? (tx_req == 1) : (transmitting_ || next.auto_start_tx != 0);
    }

    // 1. Tear down TX first when it must go away or be rebuilt with new parameters.
    if (transmitting_ && (!want_tx || tx_changed)) {
        stop_tx_locked();
    }

    // 2. Commit the new applied config (TX is down if identity-affecting fields changed).
    const bool was_capturing = (cam_backend_ != nullptr);
    cfg_                = next;
    applied_once_       = true;
    engine_active_      = engine_active;
    source_unavailable_ = unavailable;
    if (dev_changed) {
        camera_uuid_ = make_slot_uuid(slot_index_, cfg_.video_device_id);
        stream_id_   = lv_ullc_stream_id_from_uuid(camera_uuid_.c_str());
    }
    frame_w_.store(cfg_.width, std::memory_order_release);
    frame_h_.store(cfg_.height, std::memory_order_release);
    frame_fps_.store(cfg_.fps, std::memory_order_release);
    frame_on_air_kbps_.store(cfg_.on_air_kbps, std::memory_order_release);
    frame_rot_.store(cfg_.rotation_deg, std::memory_order_release);
    frame_mirror_.store(cfg_.mirror_horizontal != 0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(live_mu_);
        live_.cfg         = cfg_;
        live_.camera_uuid = camera_uuid_;
        live_.stream_id   = stream_id_;
    }

    // 3. Capture: restart the camera only on device / size / fps change, audio only on device change.
    if (!cap_should) {
        stop_audio_locked();
        stop_camera_locked();
    } else {
        if (!was_capturing || dev_changed || fmt_changed) {
            stop_camera_locked();
            start_camera_locked();
        }
        if (!was_capturing || dev_changed || aud_changed) {
            stop_audio_locked();
            start_audio_locked();
        }
    }

    // 4. Hot parameters (no hardware restart).
    if (audio_backend_) {
        audio_backend_->set_gain_and_mute(cfg_.audio_gain_db, cfg_.audio_muted != 0);
    }

    // 5. TX start or live hot-parameter update (bitrate + broadcast camera name, zero hardware restart).
    if (want_tx && !transmitting_) {
        start_tx_locked();
    } else if (transmitting_) {
        apply_live_bitrate_locked(old);
        apply_live_name_locked(old);
    }

    publish_locked();
}

void SenderSlotCoordinator::publish_locked() {
    std::shared_ptr<IPhysicalCameraBackend> cam   = cam_backend_;
    std::shared_ptr<IAudioInputBackend>     audio = audio_backend_;
    const uint16_t port = ullc_srv_ ? lv_ullc_cam_server_port(ullc_srv_) : 0u;

    {
        std::lock_guard<std::mutex> lk(status_mu_);
        pub_.enabled            = cfg_.enabled;
        pub_.transmitting       = transmitting_ ? 1u : 0u;
        pub_.protocol_mode      = cfg_.protocol_mode;
        pub_.source_unavailable = source_unavailable_;
        pub_.stream_id          = stream_id_;
        pub_.bound_lvsp_port    = port;
        pub_.encode_width       = cfg_.width;
        pub_.encode_height      = cfg_.height;
        pub_.camera_uuid        = camera_uuid_;
        pub_.camera_name        = cfg_.camera_name;
        pub_.cam                = std::move(cam);
        pub_.audio              = std::move(audio);
    }
    if (ullc_srv_) {
        const LV_UllcPhysColorTelemetry ctel = build_lvsp_phys_color_telemetry();
        (void)lv_ullc_cam_server_update_phys_color_state(ullc_srv_, &ctel, 0);
    }
}

void SenderSlotCoordinator::start_camera_locked() {
    cam_backend_ = create_camera_backend(cfg_.video_device_id, slot_index_);
    if (cam_backend_) {
        (void)cam_backend_->start(
            cfg_.width, cfg_.height, cfg_.fps,
            [this](const yuv::PlanarI420Frame& f, uint64_t ts_ns, const char* fmt, bool reconn) {
                this->on_captured_video_frame(f, ts_ns, fmt, reconn);
            });
    }
}

void SenderSlotCoordinator::stop_camera_locked() {
    if (cam_backend_) {
        cam_backend_->stop();
        cam_backend_.reset();
    }
    preview_mailbox_.clear();
    cap_fps_.store(0.0f, std::memory_order_relaxed);
    cap_fps_t0_ns_ = 0;
    cap_fps_cnt_   = 0;
}

void SenderSlotCoordinator::start_audio_locked() {
    const bool is_synth = (std::strncmp(cfg_.video_device_id, "synthetic:", 10) == 0);
    const std::string vname = cam_backend_ ? cam_backend_->friendly_name() : "";
    const std::string resolved_aud =
        resolve_companion_audio_device_id(cfg_.audio_device_id, vname, is_synth);
    if (resolved_aud.empty()) return;
    audio_backend_ = create_audio_input_backend(resolved_aud, slot_index_);
    if (audio_backend_) {
        audio_backend_->set_gain_and_mute(cfg_.audio_gain_db, cfg_.audio_muted != 0);
        (void)audio_backend_->start([this](const int16_t* pcm, int frames, uint32_t ts_us) {
            this->on_captured_audio_chunk(pcm, frames, ts_us);
        });
    }
}

void SenderSlotCoordinator::stop_audio_locked() {
    if (audio_backend_) {
        audio_backend_->stop();
        audio_backend_.reset();
    }
}

void SenderSlotCoordinator::start_tx_locked() {
    transmitting_ = true;
    LV_DIAG_RECORD(uint32_t(slot_index_ + 1), LV_DIAG_DOM_VIDEO_TX, LV_DIAG_EVT_LIFECYCLE,
                   1, int64_t(cfg_.protocol_mode));
    if (cfg_.protocol_mode == LVS_PROTO_LVSP_PUSH) {
        start_lvsp_push_tx_locked();
    } else {
        start_ullc_standby_server_locked();
    }
}

void SenderSlotCoordinator::apply_live_bitrate_locked(const LvsSlotConfig& old_cfg) {
    const bool kbps_changed = old_cfg.on_air_kbps != cfg_.on_air_kbps ||
                              old_cfg.preview_kbps != cfg_.preview_kbps ||
                              old_cfg.auto_tally_bitrate != cfg_.auto_tally_bitrate;
    const bool prof_changed = old_cfg.pipeline_profile != cfg_.pipeline_profile;
    if (!kbps_changed && !prof_changed) return;
    std::lock_guard<std::mutex> tlk(tx_data_mu_);
    if (lvsp_tx_) {
        if (prof_changed) {
            (void)lv_sender_set_pipeline_profile(lvsp_tx_, cfg_.pipeline_profile);
        }
        if (kbps_changed) {
            (void)lv_sender_set_bitrate(lvsp_tx_, cfg_.on_air_kbps);
        }
    }
#if defined(LVS_HAS_ULLC_TX)
    if (kbps_changed && ullc_tx_ && ullc_tx_->is_running()) {
        const auto ust = ullc_tx_->stats();
        (void)ullc_tx_->reconfigure(cfg_.on_air_kbps, cfg_.preview_kbps, cfg_.auto_tally_bitrate != 0,
                                    ust.active_width, ust.active_height, 0u);
    }
#endif
}

void SenderSlotCoordinator::apply_live_name_locked(const LvsSlotConfig& old_cfg) {
    if (std::strcmp(old_cfg.camera_name, cfg_.camera_name) == 0) return;

    if (cfg_.protocol_mode == LVS_PROTO_LVSP_PUSH) {
        const char* dst_ip = (cfg_.dest_ip[0] != '\0') ? cfg_.dest_ip : "127.0.0.1";
        LvTallyIntercomHandle* new_tally =
            lv_tally_intercom_create_camera(dst_ip, 5022u, stream_id_, cfg_.camera_name);
        if (new_tally) {
            lv_camera_set_tally_callback(new_tally, &SenderSlotCoordinator::lvsp_tally_cb, this);
            lv_tally_intercom_update_camera_telemetry(new_tally, 100u, 36);
        }
        LvTallyIntercomHandle* old_tally = nullptr;
        {
            std::lock_guard<std::mutex> tlk(tx_data_mu_);
            old_tally     = tally_handle_;
            tally_handle_ = new_tally;
        }
        if (old_tally) {
            lv_tally_intercom_destroy(old_tally);
        }
    } else {
        bool stream_active = false;
#if defined(LVS_HAS_ULLC_TX)
        {
            std::lock_guard<std::mutex> tlk(tx_data_mu_);
            stream_active = (ullc_tx_ && ullc_tx_->is_running());
        }
#endif
        // Refresh standby LAN discovery & LVSP responder name without dropping an active TCP control session.
        if (!stream_active && ullc_srv_) {
            active_ullc_srv_.store(nullptr, std::memory_order_release);
            LvUllcCamServerHandle* old_srv = ullc_srv_;
            ullc_srv_ = nullptr;
            lv_ullc_cam_server_destroy(old_srv);
            start_ullc_standby_server_locked();
        }
    }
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

void SenderSlotCoordinator::stop_tx_locked() {
    transmitting_ = false;
    SharedNicPacer::instance().set_slot_active(slot_index_, false);
    LV_DIAG_RECORD(uint32_t(slot_index_ + 1), LV_DIAG_DOM_VIDEO_TX, LV_DIAG_EVT_LIFECYCLE, 0, 0);
    // Destroying the control server joins its handler thread, which may be inside
    // `handle_ullc_start` waiting for `tx_data_mu_`: never hold `tx_data_mu_` here.
    active_ullc_srv_.store(nullptr, std::memory_order_release);
    LvUllcCamServerHandle* srv_to_close = ullc_srv_;
    ullc_srv_ = nullptr;
    if (srv_to_close) {
        lv_ullc_cam_server_destroy(srv_to_close);
    }

#if defined(LVS_HAS_ULLC_TX)
    std::unique_ptr<ullc::UllcDesktopLiveTransmitter> old_ullc;
#endif
    LvSenderHandle*        old_audio = nullptr;
    LvSenderHandle*        old_lvsp  = nullptr;
    LvTallyIntercomHandle* old_tally = nullptr;
    uint64_t               stop_gen  = 0;
    {
        std::lock_guard<std::mutex> tlk(tx_data_mu_);
#if defined(LVS_HAS_ULLC_TX)
        old_ullc = std::move(ullc_tx_);
#endif
        old_audio      = ullc_audio_tx_;
        ullc_audio_tx_ = nullptr;
        old_lvsp       = lvsp_tx_;
        lvsp_tx_       = nullptr;
        old_tally      = tally_handle_;
        tally_handle_  = nullptr;
        stop_gen       = ++tx_gen_;
    }
    // Slow teardown (thread joins, socket close) outside the data lock: frame callbacks keep flowing.
#if defined(LVS_HAS_ULLC_TX)
    if (old_ullc) {
        old_ullc->stop();
        old_ullc.reset();
    }
#endif
    if (old_audio) {
        lv_sender_stop(old_audio);
        lv_sender_destroy(old_audio);
    }
    if (old_lvsp) {
        lv_sender_stop(old_lvsp);
        lv_sender_destroy(old_lvsp);
    }
    if (old_tally) {
        lv_tally_intercom_destroy(old_tally);
    }
    tally_watchdog_.reset();
    last_ullc_ctrl_rx_ = 0ULL;
    {
        std::lock_guard<std::mutex> mlk(meta_mu_);
        active_rx_ip_.clear();
        active_rx_port_ = 0;
    }
    publish_tx_cache(stop_gen, TxStatsCache{});
}

void SenderSlotCoordinator::start_lvsp_push_tx_locked() {
    const LiveConfig lc = live_config();
    const char* dst_ip = (cfg_.dest_ip[0] != '\0') ? cfg_.dest_ip : "127.0.0.1";
    const uint16_t dst_port = (cfg_.dest_port > 0) ? cfg_.dest_port : 5006u;

    // Register slot in SharedNicPacer first so active_slot_count & phase offset include this slot.
    SharedNicPacer::instance().set_slot_active(slot_index_, true);
    const uint32_t cfg_enabled = configured_enabled_slots_
                                     ? configured_enabled_slots_->load(std::memory_order_acquire)
                                     : 1u;
    const uint32_t active_cnt = std::max({1u, cfg_enabled, SharedNicPacer::instance().active_slot_count()});

    // Canonical distinct LVSP stream_id in 1..127 (slot_index + 1 = 1..9)
    const uint16_t lvsp_stream_id = static_cast<uint16_t>(std::clamp(slot_index_ + 1, 1, 127));
    stream_id_                    = lvsp_stream_id;
    {
        std::lock_guard<std::mutex> lk(live_mu_);
        live_.stream_id = lvsp_stream_id;
    }

    LV_SenderConfig sc{};
    lv_sdk_sender_config_default(&sc);
    copy_cstr(sc.dest_ip, sizeof(sc.dest_ip), dst_ip);
    sc.dest_port        = dst_port;
    sc.width            = cfg_.width;
    sc.height           = cfg_.height;
    sc.fps              = double(cfg_.fps);
    sc.quality          = 86;
    sc.fec_group_size   = 6;
    sc.adaptive_quality = 1;
    sc.bitrate_kbps     = cfg_.on_air_kbps;
    sc.threads          = compute_bounded_slot_encoder_threads(active_cnt, weak_hw_eco_.load(std::memory_order_acquire));
    sc.pace_mbps        = SharedNicPacer::instance().recommended_slot_pace_mbps(cfg_.on_air_kbps);
    sc.codec            = (cfg_.lvsp_codec == LVS_CODEC_H265) ? LV_CODEC_H265
                        : (cfg_.lvsp_codec == LVS_CODEC_H264) ? LV_CODEC_H264
                                                              : LV_CODEC_LANVID_DCT;

    // Direct NV12 -> Low-Spec SSE4.2 DCT fallback when Vulkan == 0 && HW MFT == 0 (or Low-Spec UMA Tier):
    // avoids 100% CPU software H.264/HEVC MFT stalls while preserving Paced Micro-ARQ & 3-state Tally.
    if (sc.codec != LV_CODEC_LANVID_DCT) {
        uint32_t vk_cnt = 0u;
#if defined(LVS_HAS_ULLC_TX)
        vk_cnt = ullc::UllcDesktopLiveTransmitter::vulkan_device_count();
#endif
        const bool hw_mft = has_hw_mft_video_encoder();
        if (!hw_mft && (vk_cnt == 0u || is_low_spec_tier_host())) {
            sc.codec = LV_CODEC_LANVID_DCT;
        }
    }

    LvSenderHandle* tx = lv_sender_create();
    if (tx) {
        (void)lv_sender_set_pipeline_profile(tx, cfg_.pipeline_profile);
        (void)lv_sender_set_stream_id(tx, lvsp_stream_id);
        (void)lv_sender_set_network_interfaces(
            tx,
            lc.primary_nic.empty() ? nullptr : lc.primary_nic.c_str(),
            lc.secondary_nic.empty() ? nullptr : lc.secondary_nic.c_str());
        if (lv_sdk_sender_start(tx, &sc) != LV_OK) {
            lv_sender_destroy(tx);
            tx = nullptr;
        } else {
            (void)lv_sender_set_stream_id(tx, lvsp_stream_id);
            (void)lv_sender_set_pipeline_profile(tx, cfg_.pipeline_profile);
        }
    }

    LvTallyIntercomHandle* tally = lv_tally_intercom_create_camera(dst_ip, 5022u, lvsp_stream_id, cfg_.camera_name);
    if (tally) {
        lv_camera_set_tally_callback(tally, &SenderSlotCoordinator::lvsp_tally_cb, this);
        lv_tally_intercom_update_camera_telemetry(tally, 100u, 36);
    }

    LvSenderHandle*        old_tx    = nullptr;
    LvTallyIntercomHandle* old_tally = nullptr;
    uint64_t               gen       = 0;
    {
        std::lock_guard<std::mutex> tlk(tx_data_mu_);
        old_tx        = lvsp_tx_;
        lvsp_tx_      = tx;
        old_tally     = tally_handle_;
        tally_handle_ = tally;
        gen           = ++tx_gen_;
    }
    publish_tx_cache(gen, TxStatsCache{});
    if (old_tx) {
        lv_sender_stop(old_tx);
        lv_sender_destroy(old_tx);
    }
    if (old_tally) lv_tally_intercom_destroy(old_tally);

    std::lock_guard<std::mutex> mlk(meta_mu_);
    active_rx_ip_   = dst_ip;
    active_rx_port_ = dst_port;
}

void SenderSlotCoordinator::start_ullc_standby_server_locked() {
    assigned_gpu_.store(choose_balanced_gpu_index(slot_index_, cfg_.gpu_device_index), std::memory_order_relaxed);
    const uint16_t pref_port = cfg_.preferred_lvsp_port > 0
                                   ? cfg_.preferred_lvsp_port
                                   : static_cast<uint16_t>(5029 + slot_index_);
#if defined(LVS_HAS_ULLC_TX)
    const uint32_t vk_cnt = ullc::UllcDesktopLiveTransmitter::vulkan_device_count();
    const char* codecs = (vk_cnt > 0u) ? "ullc12.2,hevc,h264" : "dct,h264,hevc";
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
        lv_ullc_cam_server_set_color_ctrl_callback(
            ullc_srv_,
            &SenderSlotCoordinator::ullc_on_color_ctrl_cb,
            this);
        lv_ullc_cam_server_set_tally_callback(
            ullc_srv_,
            &SenderSlotCoordinator::ullc_on_tally_cb,
            this);
        const LV_UllcPhysColorTelemetry init_ct = build_lvsp_phys_color_telemetry();
        (void)lv_ullc_cam_server_update_phys_color_state(ullc_srv_, &init_ct, 0);
        active_ullc_srv_.store(ullc_srv_, std::memory_order_release);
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
void SenderSlotCoordinator::ullc_on_color_ctrl_cb(const LV_UllcCameraColorCtrlCmd* cmd, void* ud) {
    if (cmd && ud) static_cast<SenderSlotCoordinator*>(ud)->handle_ullc_color_ctrl(*cmd);
}
void SenderSlotCoordinator::ullc_on_tally_cb(const LV_UllcTallyUpdateCmd* cmd, void* ud) {
    if (!cmd || !ud) return;
    auto* self = static_cast<SenderSlotCoordinator*>(ud);
    const uint64_t now_ms = steady_now_ms();
    if (self->tally_watchdog_.on_update(cmd->tally_state, now_ms)) {
        LV_DIAG_COUNTER_INC(LV_DIAG_CTR_TALLY_CHANGES);
        LV_DIAG_RECORD(uint32_t(self->slot_index_ + 1), LV_DIAG_DOM_TALLY, LV_DIAG_EVT_TALLY_CHANGE,
                       int64_t(cmd->tally_state), int64_t(cmd->lease_epoch));
    }
}
void SenderSlotCoordinator::lvsp_tally_cb(const LV_TallyState* st, void* ud) {
    if (!st || !ud) return;
    auto* self = static_cast<SenderSlotCoordinator*>(ud);
    const uint64_t now_ms = steady_now_ms();
    if (self->tally_watchdog_.on_update(st->tally_state, now_ms)) {
        LV_DIAG_COUNTER_INC(LV_DIAG_CTR_TALLY_CHANGES);
        LV_DIAG_RECORD(uint32_t(self->slot_index_ + 1), LV_DIAG_DOM_TALLY, LV_DIAG_EVT_TALLY_CHANGE,
                       int64_t(st->tally_state), 0);
    }
}

int SenderSlotCoordinator::handle_ullc_start(const LV_UllcStartCmd& cmd, LV_UllcStartAck& out_ack) {
#if defined(LVS_HAS_ULLC_TX)
    if (!cmd.rx_ipv4[0] || cmd.rx_udp_port == 0u) return -1;

    // Runs on the LVSP control-server thread: read the applied config from the live snapshot
    // (never `lifecycle_mu_`, whose owner may be destroying this very server).
    const LiveConfig lc = live_config();
    const LvsSlotConfig& c = lc.cfg;

    // Stop a previous session first (outside the data lock).
    std::unique_ptr<ullc::UllcDesktopLiveTransmitter> prev_tx;
    LvSenderHandle* prev_audio = nullptr;
    uint64_t        gen        = 0;
    {
        std::lock_guard<std::mutex> tlk(tx_data_mu_);
        prev_tx        = std::move(ullc_tx_);
        prev_audio     = ullc_audio_tx_;
        ullc_audio_tx_ = nullptr;
        gen            = ++tx_gen_;
    }
    publish_tx_cache(gen, TxStatsCache{});
    if (prev_tx) {
        prev_tx->stop();
        prev_tx.reset();
    }
    if (prev_audio) {
        lv_sender_stop(prev_audio);
        lv_sender_destroy(prev_audio);
    }

    const int32_t gpu = choose_balanced_gpu_index(slot_index_, c.gpu_device_index);
    assigned_gpu_.store(gpu, std::memory_order_relaxed);
    const bool eco_mode = weak_hw_eco_.load(std::memory_order_acquire);

    ullc::DesktopLiveTxConfig tcfg{};
    tcfg.dst_ipv4             = cmd.rx_ipv4;
    tcfg.dst_port             = cmd.rx_udp_port;
    tcfg.stream_id            = cmd.stream_id ? cmd.stream_id : lc.stream_id;
    tcfg.width                = (eco_mode || c.width <= 1280 || (cmd.width > 0 && cmd.width <= 1280)) ? 1280u : 1920u;
    tcfg.height               = (tcfg.width == 1280u) ? 720u : 1080u;
    tcfg.target_fps           = (cmd.fps >= 15u && cmd.fps <= 60u) ? cmd.fps : uint32_t(std::clamp(c.fps, 15, 60));
    tcfg.on_air_kbps          = (cmd.on_air_kbps >= 3000u) ? cmd.on_air_kbps : c.on_air_kbps;
    tcfg.preview_kbps         = (cmd.preview_kbps >= 2000u) ? cmd.preview_kbps : c.preview_kbps;
    tcfg.auto_tally_bitrate   = (cmd.auto_tally_bitrate != 0u);
    tcfg.initial_tally_on_air = (cmd.initial_tally >= 2u) ? 1u : 0u;
    tcfg.initial_epoch_id     = 1u;
    tcfg.enable_warm_standby  = false;
    tcfg.preview_half_cadence = (eco_mode || tcfg.target_fps > 30u);
    tcfg.gpu_device_index     = (gpu >= 0) ? uint32_t(gpu) : 0u;

    // Vulkan / CPU encoder bring-up is slow: do it without holding any lock.
    auto tx = std::make_unique<ullc::UllcDesktopLiveTransmitter>();
    if (!tx->start(tcfg)) {
        return -1;
    }
    if (eco_mode) {
        // Weak-HW Eco Profile: enable thermal_eco_me (1/8 probe + reduced bandwidth)
        tx->set_thermal_status(3);
    }
    SharedNicPacer::instance().set_slot_active(slot_index_, true);
    const uint8_t init_tally = static_cast<uint8_t>((cmd.initial_tally >= 2u) ? LVS_TALLY_PROGRAM
                                                  : (cmd.initial_tally == 1u) ? LVS_TALLY_PREVIEW
                                                                              : LVS_TALLY_STANDBY);
    (void)tally_watchdog_.on_update(init_tally, steady_now_ms());
    last_ullc_ctrl_rx_ = 0ULL;

    out_ack.status              = 0;
    out_ack.stream_id           = tcfg.stream_id;
    out_ack.canonical_ctrl_port = tx->canonical_ctrl_port();
    out_ack.epoch_id            = 1u;
    out_ack.thermal_level       = eco_mode ? 3u : 0u;
    out_ack.sensor_fps_x10      = static_cast<uint16_t>(tcfg.target_fps * 10u);
    out_ack.t_hal_p50_us        = 2500u;
    copy_cstr(out_ack.camera_uuid, sizeof(out_ack.camera_uuid), lc.camera_uuid.c_str());
    copy_cstr(out_ack.camera_name, sizeof(out_ack.camera_name), c.camera_name);

    // Optional companion 48 kHz audio sender to receiver's LVSP audio port (e.g. :5006)
    LvSenderHandle* audio_tx = nullptr;
    if (cmd.rx_audio_port > 0u && std::strcmp(c.audio_device_id, "none") != 0 && c.audio_device_id[0] != '\0') {
        LV_SenderConfig asc{};
        lv_sdk_sender_config_default(&asc);
        copy_cstr(asc.dest_ip, sizeof(asc.dest_ip), cmd.rx_ipv4);
        asc.dest_port = cmd.rx_audio_port;
        asc.width     = 320;
        asc.height    = 180;
        asc.fps       = 15.0;
        asc.threads   = 1;
        asc.pace_mbps = 25.0;
        audio_tx = lv_sender_create();
        if (audio_tx) {
            (void)lv_sender_set_stream_id(audio_tx, tcfg.stream_id);
            if (lv_sdk_sender_start(audio_tx, &asc) != LV_OK) {
                lv_sender_destroy(audio_tx);
                audio_tx = nullptr;
            } else {
                (void)lv_sender_set_stream_id(audio_tx, tcfg.stream_id);
            }
        }
    }

    {
        std::lock_guard<std::mutex> tlk(tx_data_mu_);
        prev_tx        = std::move(ullc_tx_);  // normally empty
        prev_audio     = ullc_audio_tx_;
        ullc_tx_       = std::move(tx);
        ullc_audio_tx_ = audio_tx;
        gen            = ++tx_gen_;
    }
    {
        // Publish "streaming" immediately; the maintenance thread fills in live statistics.
        TxStatsCache tc{};
        tc.active_wire_tx = true;
        tc.tally_state    = static_cast<uint8_t>(tcfg.initial_tally_on_air ? LVS_TALLY_PROGRAM : LVS_TALLY_PREVIEW);
        tc.encode_width   = int32_t(tcfg.width);
        tc.encode_height  = int32_t(tcfg.height);
        tc.encode_fps     = float(tcfg.target_fps);
        tc.encoder_label  = "ULLC-HE";
        publish_tx_cache(gen, std::move(tc));
    }
    if (prev_tx) prev_tx->stop();
    if (prev_audio) {
        lv_sender_stop(prev_audio);
        lv_sender_destroy(prev_audio);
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
    const LvsSlotConfig c = live_config().cfg;
    std::lock_guard<std::mutex> tlk(tx_data_mu_);
    if (ullc_tx_ && ullc_tx_->is_running()) {
        const uint32_t w = (cmd.width > 0u) ? cmd.width : uint32_t(c.width <= 1280 ? 1280 : 1920);
        const uint32_t h = (cmd.height > 0u) ? cmd.height : ((w <= 1280u) ? 720u : 1080u);
        (void)ullc_tx_->reconfigure(
            cmd.on_air_kbps >= 3000u ? cmd.on_air_kbps : c.on_air_kbps,
            cmd.preview_kbps >= 2000u ? cmd.preview_kbps : c.preview_kbps,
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
    SharedNicPacer::instance().set_slot_active(slot_index_, false);
    tally_watchdog_.reset();
    last_ullc_ctrl_rx_ = 0ULL;
    std::unique_ptr<ullc::UllcDesktopLiveTransmitter> prev_tx;
    LvSenderHandle* prev_audio = nullptr;
    uint64_t        gen        = 0;
    {
        std::lock_guard<std::mutex> tlk(tx_data_mu_);
        prev_tx        = std::move(ullc_tx_);
        prev_audio     = ullc_audio_tx_;
        ullc_audio_tx_ = nullptr;
        gen            = ++tx_gen_;
    }
    publish_tx_cache(gen, TxStatsCache{});
    if (prev_tx) {
        prev_tx->stop();
        prev_tx.reset();
    }
    if (prev_audio) {
        lv_sender_stop(prev_audio);
        lv_sender_destroy(prev_audio);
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
    std::shared_ptr<IPhysicalCameraBackend> cam;
    {
        std::lock_guard<std::mutex> slk(status_mu_);
        cam = pub_.cam;
    }
    if (cam) {
        cam->apply_optical_control(req);
    }
}

LV_UllcPhysColorTelemetry SenderSlotCoordinator::build_lvsp_phys_color_telemetry() const {
    LV_UllcPhysColorTelemetry out{};
    lv_ullc_phys_color_telemetry_init(&out);
    out.stream_id        = live_config().stream_id;
    out.phys_caps_mask   = LV_CAM_PHYS_CAP_REPORTED; // 0x80 default until/if hardware camera reports UVC caps
    std::shared_ptr<IPhysicalCameraBackend> cam;
    {
        std::lock_guard<std::mutex> slk(status_mu_);
        cam = pub_.cam;
    }
    if (cam) {
        const PhysicalColorTelemetry pt = cam->query_color_telemetry();
        out.phys_caps_mask    = pt.phys_caps_mask;
        out.limit_flags       = pt.limit_flags;
        out.studio_match_role = pt.studio_match_role;
        out.antibanding_50hz  = pt.antibanding_50hz;
        out.applied_ev_x100   = pt.applied_ev_x100;
        out.applied_wb_kelvin = pt.applied_wb_kelvin;
        out.applied_wb_tint   = pt.applied_wb_tint;
        out.min_ev_x100       = pt.min_ev_x100;
        out.max_ev_x100       = pt.max_ev_x100;
        out.applied_ctrl_seq  = pt.applied_ctrl_seq;
    }
    out.updated_ms = static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    return out;
}

void SenderSlotCoordinator::handle_ullc_color_ctrl(const LV_UllcCameraColorCtrlCmd& cmd) {
    PhysicalColorControlReq req{};
    req.reset_auto          = (cmd.flags & LV_ULLC_COLOR_FLAG_RESET_AUTO) != 0u;
    req.keep_antibanding_50 = (cmd.flags & LV_ULLC_COLOR_FLAG_ANTIBANDING_50HZ) != 0u;
    req.studio_match_role   = cmd.studio_match_role;
    req.ae_lock             = (cmd.ae_lock == LV_ULLC_CAM_AE_UNCHANGED) ? -1 : int(cmd.ae_lock);
    req.ev_x100             = (cmd.ev_x100 == LV_ULLC_COLOR_EV_UNCHANGED) ? -32768 : int(cmd.ev_x100);
    req.wb_mode             = (cmd.wb_mode == LV_ULLC_WB_UNCHANGED) ? -1 : int(cmd.wb_mode);
    req.wb_kelvin           = int(cmd.wb_kelvin);
    req.wb_tint             = (cmd.wb_tint == LV_ULLC_COLOR_TINT_UNCHANGED) ? -32768 : int(cmd.wb_tint);
    req.brightness_permil   = int(cmd.uvc_brightness_permil);
    req.contrast_permil     = int(cmd.uvc_contrast_permil);
    req.saturation_permil   = int(cmd.uvc_saturation_permil);
    req.gain_permil         = int(cmd.uvc_gain_permil);
    req.ctrl_seq            = cmd.ctrl_seq;

    std::shared_ptr<IPhysicalCameraBackend> cam;
    {
        std::lock_guard<std::mutex> slk(status_mu_);
        cam = pub_.cam;
    }
    if (cam) {
        cam->apply_color_control(req);
    }

    if (LvUllcCamServerHandle* s = active_ullc_srv_.load(std::memory_order_acquire)) {
        const LV_UllcPhysColorTelemetry tel = build_lvsp_phys_color_telemetry();
        (void)lv_ullc_cam_server_update_phys_color_state(s, &tel, 0);
    }
}

void SenderSlotCoordinator::on_captured_video_frame(const yuv::PlanarI420Frame& raw_frame,
                                                    uint64_t ts_ns,
                                                    const char* fmt_label,
                                                    bool is_reconnecting_slate) {
    if (raw_frame.width <= 0 || raw_frame.height <= 0) return;

    if (is_reconnecting_slate) {
        LV_DIAG_COUNTER_INC(LV_DIAG_CTR_VIDEO_DROPS);
    } else {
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

    // Compute real frame duration from consecutive hardware PTS timestamps
    const int32_t target_fps       = std::max(10, frame_fps_.load(std::memory_order_relaxed));
    const uint64_t nom_dur_ns      = 1'000'000'000ULL / static_cast<uint64_t>(target_fps);
    uint64_t       frame_dur_ns    = nom_dur_ns;
    if (last_cap_ts_ns_ > 0ULL && ts_ns > last_cap_ts_ns_) {
        const uint64_t delta = ts_ns - last_cap_ts_ns_;
        if (delta >= 4'000'000ULL && delta <= 100'000'000ULL) {
            frame_dur_ns = delta;
        }
    }
    last_cap_ts_ns_ = ts_ns;

    // Frame-path parameters come from atomics published by the slot worker, never from `cfg_`.
    int target_w        = frame_w_.load(std::memory_order_acquire);
    int target_h        = frame_h_.load(std::memory_order_acquire);
    const int  rotation = frame_rot_.load(std::memory_order_acquire);
    const bool mirror   = frame_mirror_.load(std::memory_order_acquire);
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

    std::lock_guard<std::mutex> flk(frame_mu_);
    yuv::transform_i420(raw_frame, target_w, target_h, rotation, mirror, scaled_work_);

    if (enable_preview_.load(std::memory_order_acquire)) {
        preview_mailbox_.publish_from_i420(scaled_work_, ts_ns, 960);
    }

    // Inter-slot SharedNicPacer TDMA phase stagger & aggregate NIC burst cap when > 1 slot active
    const uint32_t on_air_kbps = std::max<uint32_t>(2000u, frame_on_air_kbps_.load(std::memory_order_relaxed));
    const uint64_t est_bytes   = std::max<uint64_t>(4096ULL, (uint64_t(on_air_kbps) * 125ULL) / uint64_t(target_fps));
    const uint64_t pace_wait_us =
        SharedNicPacer::instance().pace_frame(slot_index_, est_bytes, frame_dur_ns / 1000ULL);
    if (pace_wait_us > 1000ULL) {
        LV_DIAG_RECORD(uint32_t(slot_index_ + 1), LV_DIAG_DOM_VIDEO_TX, LV_DIAG_EVT_SYNC_HORIZON,
                       int64_t(pace_wait_us), int64_t(est_bytes));
    }

    const uint64_t now_mono_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    const int64_t t_hal_ns = (now_mono_ns >= ts_ns)
                                 ? std::min<int64_t>(static_cast<int64_t>(now_mono_ns - ts_ns), 100'000'000LL)
                                 : 0LL;

    std::lock_guard<std::mutex> tlk(tx_data_mu_);
#if defined(LVS_HAS_ULLC_TX)
    if (ullc_tx_ && ullc_tx_->is_running()) {
        (void)ullc_tx_->push_camera_yuv420(
            scaled_work_.y.data(), scaled_work_.width,
            scaled_work_.u.data(), scaled_work_.v.data(),
            scaled_work_.width / 2, 1,
            scaled_work_.width, scaled_work_.height,
            static_cast<int64_t>(ts_ns),
            static_cast<int64_t>(frame_dur_ns),
            t_hal_ns,
            static_cast<int64_t>(now_mono_ns));
        LV_DIAG_COUNTER_INC(LV_DIAG_CTR_VIDEO_FRAMES_TX);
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
        LV_DIAG_COUNTER_INC(LV_DIAG_CTR_VIDEO_FRAMES_TX);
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
    uint8_t ullc_tally    = 0u;
    bool    has_ullc_ep   = false;
    LV_UllcEpochInfo ep{};
    TxStatsCache tc{};
    const int32_t gpu_idx = assigned_gpu_.load(std::memory_order_relaxed);
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> tlk(tx_data_mu_);
        gen = tx_gen_.load(std::memory_order_relaxed);
        if (tally_handle_) {
            lv_tally_intercom_poll(tally_handle_);
        }
#if defined(LVS_HAS_ULLC_TX)
        if (ullc_tx_ && ullc_tx_->is_running()) {
            ullc_tx_->notify_lvsp_keepalive();
            const auto ust = ullc_tx_->stats();
            const uint64_t ctrl_rx_total = ust.ctrl_cs6_rx + ust.ctrl_dscp48_rx;
            if (ctrl_rx_total > last_ullc_ctrl_rx_) {
                last_ullc_ctrl_rx_ = ctrl_rx_total;
                const uint8_t rx_tally = static_cast<uint8_t>(ust.last_tally_on_air ? LVS_TALLY_PROGRAM : LVS_TALLY_PREVIEW);
                if (tally_watchdog_.on_update(rx_tally, now_ms)) {
                    LV_DIAG_COUNTER_INC(LV_DIAG_CTR_TALLY_CHANGES);
                    LV_DIAG_RECORD(uint32_t(slot_index_ + 1), LV_DIAG_DOM_TALLY, LV_DIAG_EVT_TALLY_CHANGE,
                                   int64_t(rx_tally), 1);
                }
            }
            bool wd_tripped = false;
            ullc_tally = tally_watchdog_.evaluate(now_ms, &wd_tripped);
            if (wd_tripped) {
                LV_DIAG_COUNTER_INC(LV_DIAG_CTR_TALLY_WATCHDOGS);
                LV_DIAG_RECORD(uint32_t(slot_index_ + 1), LV_DIAG_DOM_TALLY, LV_DIAG_EVT_TALLY_WATCHDOG,
                               int64_t(TallyWatchdog::kDefaultTimeoutMs), 1);
            }
            ep.stream_id      = live_config().stream_id;
            ep.epoch_id       = ust.active_epoch_id ? ust.active_epoch_id : 1u;
            ep.thermal_level  = weak_hw_eco_.load(std::memory_order_relaxed) ? 3u : 0u;
            ep.width          = ust.active_width;
            ep.height         = ust.active_height;
            ep.fx_q4          = 1400u * 16u;
            ep.fy_q4          = 1400u * 16u;
            ep.sensor_fps_x10 = static_cast<uint16_t>(ust.active_fps * 10u);
            ep.reserved       = lv_ullc_pack_battery(100, 1); // Desktop AC Power 100%
            ep.t_hal_p50_us   = 2500u;
            ep.tx_frames_sent = ust.frames_encoded;
            has_ullc_ep       = true;

            tc.active_wire_tx = true;
            tc.gpu_active     = ust.vulkan_active ? 1u : 0u;
            tc.tally_state    = ullc_tally;
            tc.encode_width   = int32_t(ust.active_width);
            tc.encode_height  = int32_t(ust.active_height);
            tc.encode_fps     = float(ust.active_fps);
            tc.bitrate_mbps   = float(ust.inst_bitrate_mbps > 0.05 ? ust.inst_bitrate_mbps : ust.avg_bitrate_mbps);
            tc.encode_ms      = float(ust.vulkan_active ? (ust.ema_vk_run_ms + ust.ema_quant_ms) : ust.ema_total_ms);
            tc.rtt_ms         = float(ust.rtt_p50_ms);
            tc.frames_encoded = ust.frames_encoded;
            tc.packets_sent   = ust.pkts_sent;
            tc.fec_repairs    = ust.fec_repair_sent;
            char elbl[64]{};
            if (ust.vulkan_active) {
                std::snprintf(elbl, sizeof(elbl), "ULLC-HE VK (GPU%d: %s)",
                              std::max(0, gpu_idx), ust.gpu_name.c_str());
            } else {
                std::snprintf(elbl, sizeof(elbl), "ULLC v12.2 CPU");
            }
            tc.encoder_label = elbl;
        } else
#endif
        if (lvsp_tx_) {
            LV_StreamStats lvs{};
            if (lv_sender_get_stream_stats(lvsp_tx_, &lvs) == LV_OK) {
                // Symmetric Return 3-State Tally polled directly from the media TX UDP socket (no :5022 needed)
                uint8_t sym_state = 0u;
                uint64_t sym_age_ms = 0u;
                if (lv_sender_get_tally_state(lvsp_tx_, &sym_state, &sym_age_ms) == 1 &&
                    sym_age_ms < TallyWatchdog::kDefaultTimeoutMs) {
                    const uint64_t rx_ms = (now_ms >= sym_age_ms) ? (now_ms - sym_age_ms) : now_ms;
                    if (tally_watchdog_.on_update(sym_state, rx_ms)) {
                        LV_DIAG_COUNTER_INC(LV_DIAG_CTR_TALLY_CHANGES);
                        LV_DIAG_RECORD(uint32_t(slot_index_ + 1), LV_DIAG_DOM_TALLY, LV_DIAG_EVT_TALLY_CHANGE,
                                       int64_t(sym_state), 0);
                    }
                }
                bool wd_tripped = false;
                const uint8_t resolved_tally = tally_watchdog_.evaluate(now_ms, &wd_tripped);
                if (wd_tripped) {
                    LV_DIAG_COUNTER_INC(LV_DIAG_CTR_TALLY_WATCHDOGS);
                    LV_DIAG_RECORD(uint32_t(slot_index_ + 1), LV_DIAG_DOM_TALLY, LV_DIAG_EVT_TALLY_WATCHDOG,
                                   int64_t(TallyWatchdog::kDefaultTimeoutMs), 0);
                }
                tc.active_wire_tx = (lvs.frames_total > 0);
                tc.gpu_active     = (lvs.codec_is_hardware != 0) ? 1u : 0u;
                tc.tally_state    = resolved_tally;
                tc.encode_fps     = float(lvs.fps);
                tc.bitrate_mbps   = float(lvs.bitrate_mbps);
                tc.encode_ms      = float(lvs.encode_ms);
                tc.rtt_ms         = float(lvs.latency_p50_ms);
                tc.frames_encoded = lvs.frames_total;
                tc.packets_sent   = lvs.packets_total;
                tc.encoder_label  = lvs.codec_backend[0] ? lvs.codec_backend : "LVSP v1";
            }
        }
    }
    publish_tx_cache(gen, std::move(tc));

    // ULLC EpochInfo broadcast at ~2 Hz. The worker may hold `lifecycle_mu_` while a device is
    // being (re)opened: skip this tick instead of stalling maintenance for all other slots.
    if (now_ms < last_epoch_broadcast_ms_ + 480u) return;
    std::unique_lock<std::mutex> lk(lifecycle_mu_, std::try_to_lock);
    if (!lk.owns_lock()) return;
    last_epoch_broadcast_ms_ = now_ms;
    if (ullc_srv_) {
        const LV_UllcPhysColorTelemetry ctel = build_lvsp_phys_color_telemetry();
        (void)lv_ullc_cam_server_update_phys_color_state(ullc_srv_, &ctel, 0);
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
    st.slot_index         = slot_index_;
    st.assigned_gpu_index = assigned_gpu_.load(std::memory_order_relaxed);

    std::shared_ptr<IPhysicalCameraBackend> cam;
    std::shared_ptr<IAudioInputBackend>     audio;
    TxStatsCache tc;
    bool unavailable = false;
    {
        std::lock_guard<std::mutex> lk(status_mu_);
        st.enabled         = pub_.enabled;
        st.transmitting    = pub_.transmitting;
        st.protocol_mode   = pub_.protocol_mode;
        st.stream_id       = pub_.stream_id;
        st.bound_lvsp_port = pub_.bound_lvsp_port;
        st.encode_width    = pub_.encode_width;
        st.encode_height   = pub_.encode_height;
        copy_cstr(st.camera_uuid, sizeof(st.camera_uuid), pub_.camera_uuid.c_str());
        copy_cstr(st.camera_name, sizeof(st.camera_name), pub_.camera_name.c_str());
        unavailable = pub_.source_unavailable;
        cam         = pub_.cam;
        audio       = pub_.audio;
        tc          = pub_.tx;
    }

    // Backends are kept alive by the shared_ptr copies; their getters only read atomics or
    // take short internal locks, never the device open/close path.
    std::string phys_name;
    bool cam_reconn = false;
    bool cam_run    = false;
    if (cam) {
        phys_name  = cam->friendly_name();
        cam_reconn = cam->is_reconnecting();
        cam_run    = cam->is_running();
    }
    if (audio) {
        st.audio_peak_dbfs = audio->peak_dbfs();
        st.audio_rms_dbfs  = audio->rms_dbfs();
    } else {
        st.audio_peak_dbfs = -120.0f;
        st.audio_rms_dbfs  = -120.0f;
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

    const bool active_wire_tx = st.transmitting && tc.active_wire_tx;
    if (active_wire_tx) {
        st.gpu_active       = tc.gpu_active;
        st.tally_state      = tc.tally_state;
        if (tc.encode_width > 0)  st.encode_width  = tc.encode_width;
        if (tc.encode_height > 0) st.encode_height = tc.encode_height;
        st.encode_fps       = tc.encode_fps > 0.1f ? tc.encode_fps : st.capture_fps;
        st.bitrate_mbps     = tc.bitrate_mbps;
        st.encode_ms        = tc.encode_ms;
        st.rtt_ms           = tc.rtt_ms;
        st.frames_encoded   = tc.frames_encoded;
        st.packets_sent     = tc.packets_sent;
        st.fec_repairs_sent = tc.fec_repairs;
        copy_cstr(st.encoder_label, sizeof(st.encoder_label), tc.encoder_label.c_str());
    }

    if (!st.enabled) {
        st.run_state = LVS_SLOT_STOPPED;
        copy_cstr(st.encoder_label, sizeof(st.encoder_label), "Вимкнено");
    } else if (unavailable) {
        st.run_state = LVS_SLOT_ERROR;
        copy_cstr(st.encoder_label, sizeof(st.encoder_label), "Джерело недоступне");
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
    const bool eco = detect_weak_hardware();
    weak_hw_eco_.store(eco, std::memory_order_release);
    lifecycle_pool_ = std::make_unique<SlotLifecyclePool>(2u);
    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        slots_[size_t(i)] = std::make_unique<SenderSlotCoordinator>(
            i, lifecycle_pool_.get(), &configured_enabled_slots_);
        slots_[size_t(i)]->set_weak_hw_eco(eco);
    }
}

SenderEngineImpl::~SenderEngineImpl() {
    stop();
    for (auto& sl : slots_) sl.reset();
    if (lifecycle_pool_) {
        lifecycle_pool_->shutdown();
        lifecycle_pool_.reset();
    }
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

    {
        // Hardware facts for telemetry are resolved once here, never per UI frame.
        const std::string lan_ip = query_primary_lan_ip();
        int32_t gcnt = 0;
        std::string gname;
#if defined(LVS_HAS_ULLC_TX)
        gcnt = int32_t(ullc::UllcDesktopLiveTransmitter::vulkan_device_count());
        gname = (gcnt > 0) ? ullc::UllcDesktopLiveTransmitter::vulkan_device_name(0u) : std::string("CPU");
#else
        gname = "CPU / HW MediaFoundation";
#endif
        std::lock_guard<std::mutex> tlk(tel_mu_);
        cached_lan_ip_    = lan_ip;
        cached_gpu_count_ = gcnt;
        cached_gpu_name_  = gname;
    }

    uint32_t enabled_cnt = 0u;
    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        if (cfg.slots[i].enabled && cfg.slots[i].video_device_id[0] != '\0') {
            ++enabled_cnt;
        }
    }
    configured_enabled_slots_.store(std::max(1u, enabled_cnt), std::memory_order_release);

    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        slots_[size_t(i)]->set_network_interfaces(
            cfg.bind_nic_ip, cfg.secondary_nic_ip, cfg.enable_local_preview != 0,
            cfg.show_virtual_cameras != 0);
        slots_[size_t(i)]->apply_config(cfg.slots[i], true);
    }
    // Slots start in parallel on their own worker threads; wait so callers see a settled state.
    for (auto& sl : slots_) {
        (void)sl->wait_idle(15000);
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
        if (sl) sl->request_stop_all();
    }
    for (auto& sl : slots_) {
        if (sl) (void)sl->wait_idle(-1);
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
        uint32_t enabled_cnt = 0u;
        for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
            if (cfg_.slots[i].enabled && cfg_.slots[i].video_device_id[0] != '\0') {
                ++enabled_cnt;
            }
        }
        configured_enabled_slots_.store(std::max(1u, enabled_cnt), std::memory_order_release);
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

    std::lock_guard<std::mutex> tlk(tel_mu_);
    copy_cstr(out_tel.local_lan_ip, sizeof(out_tel.local_lan_ip),
              cached_lan_ip_.empty() ? "127.0.0.1" : cached_lan_ip_.c_str());
    out_tel.gpu_count = std::max<int32_t>(0, cached_gpu_count_);
    copy_cstr(out_tel.primary_gpu_name, sizeof(out_tel.primary_gpu_name),
              cached_gpu_name_.empty() ? "CPU" : cached_gpu_name_.c_str());
    return LVS_OK;
}

bool SenderEngineImpl::acquire_slot_preview(int slot_idx, uint64_t after_seq, LvsPreviewFrameView& out_view) {
    if (slot_idx < 0 || slot_idx >= LVS_MAX_SLOTS) return false;
    return slots_[size_t(slot_idx)]->acquire_preview(after_seq, out_view);
}

void SenderEngineImpl::maintenance_loop() {
    uint64_t last_ip_refresh_ms = 0;
    while (running_.load(std::memory_order_acquire)) {
        const uint64_t now_ms = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
            slots_[size_t(i)]->tick_maintenance(now_ms);
        }
        if (now_ms >= last_ip_refresh_ms + 5000u) {
            last_ip_refresh_ms = now_ms;
            const std::string ip = query_primary_lan_ip();
            std::lock_guard<std::mutex> tlk(tel_mu_);
            cached_lan_ip_ = ip;
        }
        for (int s = 0; s < 4 && running_.load(std::memory_order_acquire); ++s) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
}

}  // namespace lvs
