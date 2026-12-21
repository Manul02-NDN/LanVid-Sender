#include "capture/physical_camera.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

namespace lvs {

namespace {

std::string to_lower_ascii(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

void copy_str(char* dst, size_t cap, const char* src) noexcept {
    if (!dst || cap == 0u) return;
    std::snprintf(dst, cap, "%s", src ? src : "");
}

class SyntheticSmpteCameraBackend final : public IPhysicalCameraBackend {
public:
    explicit SyntheticSmpteCameraBackend(int slot_index) : slot_index_(slot_index) {}
    ~SyntheticSmpteCameraBackend() override { stop(); }

    bool start(int req_width, int req_height, int req_fps, CapturedI420Callback on_frame) override {
        stop();
        width_  = std::clamp(req_width > 0 ? (req_width & ~1) : 1920, 160, 3840);
        height_ = std::clamp(req_height > 0 ? (req_height & ~1) : 1080, 90, 2160);
        fps_    = std::clamp(req_fps > 0 ? req_fps : 60, 10, 60);
        cb_     = std::move(on_frame);

        running_.store(true, std::memory_order_release);
        worker_ = std::thread([this]() {
            using clock = std::chrono::steady_clock;
            const auto period = std::chrono::nanoseconds(1'000'000'000LL / int64_t(fps_));
            auto next_tick    = clock::now();
            uint64_t fnum     = 0;
            yuv::PlanarI420Frame frame;

            while (running_.load(std::memory_order_acquire)) {
                yuv::render_smpte_test_pattern(width_, height_, slot_index_, fnum++, frame);
                const uint64_t ts_ns = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        clock::now().time_since_epoch()).count());
                if (cb_) cb_(frame, ts_ns, "SYNTH", false);

                next_tick += period;
                const auto now = clock::now();
                if (next_tick < now - period * 2) {
                    next_tick = now;
                } else if (next_tick > now) {
                    std::unique_lock<std::mutex> lk(stop_mu_);
                    stop_cv_.wait_until(lk, next_tick, [this]() {
                        return !running_.load(std::memory_order_acquire);
                    });
                }
            }
        });
        return true;
    }

    void stop() override {
        {
            std::lock_guard<std::mutex> lk(stop_mu_);
            running_.store(false, std::memory_order_release);
        }
        stop_cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    bool is_running() const noexcept override { return running_.load(std::memory_order_acquire); }
    bool is_reconnecting() const noexcept override { return false; }
    std::string friendly_name() const override { return "SMPTE HD Color Bars (Test Signal)"; }

    void apply_color_control(const PhysicalColorControlReq& req) override {
        std::lock_guard<std::mutex> lk(color_mu_);
        if (req.reset_auto) {
            color_tel_.studio_match_role = 0u;
        } else if (req.studio_match_role <= 2u) {
            color_tel_.studio_match_role = req.studio_match_role;
        }
        if (req.ctrl_seq != 0u) {
            color_tel_.applied_ctrl_seq = req.ctrl_seq;
        }
    }

    PhysicalColorTelemetry query_color_telemetry() const override {
        std::lock_guard<std::mutex> lk(color_mu_);
        return color_tel_;
    }

private:
    int                     slot_index_ = 0;
    int                     width_      = 1920;
    int                     height_     = 1080;
    int                     fps_        = 60;
    std::atomic<bool>       running_{false};
    std::mutex              stop_mu_;
    mutable std::mutex      color_mu_;
    PhysicalColorTelemetry  color_tel_{}; // phys_caps_mask = 0x80 (REPORTED, 0 HW caps -> 100% GPU match!)
    std::condition_variable stop_cv_;
    CapturedI420Callback    cb_;
    std::thread             worker_;
};

}  // namespace

bool is_lanvid_own_virtual_camera(const std::string& friendly_name, const std::string& device_id) {
    const std::string nl = to_lower_ascii(friendly_name);
    const std::string dl = to_lower_ascii(device_id);
    if (nl.find("lanvid cam ") != std::string::npos) return true;
    if (nl.find("lanvid program") != std::string::npos) return true;
    if (nl.find("lanvid virtual") != std::string::npos) return true;
    if (dl.find("lanvid:vcam:") != std::string::npos) return true;
    if (dl.find("b4c8e310-7a2d-4f91-9e52-3d6a1c8f4b") != std::string::npos) return true;
    return false;
}

bool is_probable_virtual_camera(const std::string& friendly_name, const std::string& device_id) {
    if (is_lanvid_own_virtual_camera(friendly_name, device_id)) return true;
    const std::string nl = to_lower_ascii(friendly_name);
    const std::string dl = to_lower_ascii(device_id);
    if (nl.find("virtual") != std::string::npos ||
        nl.find("vcam") != std::string::npos ||
        nl.find("ndi webcam") != std::string::npos ||
        nl.find("ndi video") != std::string::npos ||
        nl.find("obs-camera") != std::string::npos ||
        nl.find("manycam") != std::string::npos ||
        nl.find("snap camera") != std::string::npos ||
        nl.find("xsplit") != std::string::npos ||
        nl.find("droidcam") != std::string::npos ||
        nl.find("iriun") != std::string::npos ||
        nl.find("epoccam") != std::string::npos ||
        dl.find("root#media#") != std::string::npos ||
        dl.find("sw\\{860bb310-5d01-11d0-bd3b-00a0c911ce86}") != std::string::npos) {
        return true;
    }
    return false;
}

std::vector<LvsPhysicalCameraInfo> enumerate_all_cameras(bool include_virtual) {
    auto cams = enumerate_os_physical_cameras(include_virtual);

    // Always append built-in deterministic studio SMPTE HD Color Bars test source
    LvsPhysicalCameraInfo synth{};
    copy_str(synth.device_id, sizeof(synth.device_id), "synthetic:smpte_bars");
    copy_str(synth.friendly_name, sizeof(synth.friendly_name), "SMPTE HD Color Bars (Test Signal)");
    synth.is_virtual      = 0;
    synth.is_synthetic    = 1;
    synth.supports_optics = 0;
    synth.mode_count      = 4;
    synth.modes[0] = {1920, 1080, 60, "SYNTH"};
    synth.modes[1] = {1920, 1080, 30, "SYNTH"};
    synth.modes[2] = {1280,  720, 60, "SYNTH"};
    synth.modes[3] = { 640,  360, 30, "SYNTH"};
    cams.push_back(synth);
    return cams;
}

std::unique_ptr<IPhysicalCameraBackend> create_camera_backend(const std::string& device_id,
                                                              int slot_index) {
    if (device_id.rfind("synthetic:", 0) == 0) {
        return std::make_unique<SyntheticSmpteCameraBackend>(slot_index);
    }
    return create_os_camera_backend(device_id, slot_index);
}

}  // namespace lvs
