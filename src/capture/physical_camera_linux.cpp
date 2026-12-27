#include "capture/physical_camera.hpp"

#if defined(__linux__) && !defined(__ANDROID__)

#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace lvs {

namespace {

void copy_cstr(char* dst, size_t cap, const char* src) noexcept {
    if (!dst || cap == 0u) return;
    std::snprintf(dst, cap, "%s", src ? src : "");
}

class LinuxV4l2CameraBackend final : public IPhysicalCameraBackend {
public:
    LinuxV4l2CameraBackend(std::string device_id, int slot_index)
        : device_id_(std::move(device_id)), slot_index_(slot_index) {}

    ~LinuxV4l2CameraBackend() override { stop(); }

    bool start(int req_width, int req_height, int req_fps, CapturedI420Callback on_frame) override {
        stop();
        req_w_   = std::clamp(req_width > 0 ? req_width : 1920, 160, 3840);
        req_h_   = std::clamp(req_height > 0 ? req_height : 1080, 90, 2160);
        req_fps_ = std::clamp(req_fps > 0 ? req_fps : 60, 10, 120);
        cb_      = std::move(on_frame);

        running_.store(true, std::memory_order_release);
        reconnecting_.store(false, std::memory_order_release);
        worker_ = std::thread(&LinuxV4l2CameraBackend::loop, this);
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
    bool is_reconnecting() const noexcept override { return reconnecting_.load(std::memory_order_acquire); }
    std::string friendly_name() const override {
        std::lock_guard<std::mutex> lk(mu_);
        return friendly_name_.empty() ? device_id_ : friendly_name_;
    }

    void apply_color_control(const PhysicalColorControlReq& req) override {
        std::lock_guard<std::mutex> lk(mu_);
        pending_color_     = req;
        has_pending_color_ = true;
        if (req.reset_auto) {
            color_tel_.studio_match_role = 0u;
        } else if (req.studio_match_role <= 2u) {
            color_tel_.studio_match_role = req.studio_match_role;
        }
        if ((color_tel_.phys_caps_mask & 0x1Fu) == 0u && req.ctrl_seq != 0u) {
            color_tel_.applied_ctrl_seq = req.ctrl_seq;
        }
    }

    PhysicalColorTelemetry query_color_telemetry() const override {
        std::lock_guard<std::mutex> lk(mu_);
        return color_tel_;
    }

private:
    struct MmapBuf {
        void*  ptr = MAP_FAILED;
        size_t len = 0;
    };

    void wait_before_retry(int ms) {
        std::unique_lock<std::mutex> lk(stop_mu_);
        stop_cv_.wait_for(lk, std::chrono::milliseconds(ms), [this]() {
            return !running_.load(std::memory_order_acquire);
        });
    }

    void loop() {
        yuv::PlanarI420Frame frame;
        yuv::PlanarI420Frame slate;

        while (running_.load(std::memory_order_acquire)) {
            const int fd = ::open(device_id_.c_str(), O_RDWR | O_NONBLOCK);
            if (fd < 0) {
                reconnecting_.store(true, std::memory_order_release);
                yuv::render_no_signal_i420(req_w_, req_h_, slot_index_, "RECONNECTING", slate);
                const uint64_t ts_ns = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());
                if (cb_) cb_(slate, ts_ns, "NO_SIG", true);
                wait_before_retry(500);
                continue;
            }

            v4l2_capability cap{};
            if (::ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
                std::lock_guard<std::mutex> lk(mu_);
                friendly_name_ = reinterpret_cast<const char*>(cap.card);
            }

            v4l2_format fmt{};
            fmt.type                = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            fmt.fmt.pix.width       = static_cast<uint32_t>(req_w_);
            fmt.fmt.pix.height      = static_cast<uint32_t>(req_h_);
            fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_NV12;
            fmt.fmt.pix.field       = V4L2_FIELD_NONE;
            if (::ioctl(fd, VIDIOC_S_FMT, &fmt) < 0 ||
                (fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_NV12 &&
                 fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_YUYV)) {
                fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
                if (::ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
                    ::close(fd);
                    reconnecting_.store(true, std::memory_order_release);
                    wait_before_retry(500);
                    continue;
                }
            }

            const int act_w       = int(fmt.fmt.pix.width);
            const int act_h       = int(fmt.fmt.pix.height);
            const uint32_t pixfmt = fmt.fmt.pix.pixelformat;
            const int bpl         = int(fmt.fmt.pix.bytesperline);

            v4l2_streamparm parm{};
            parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            parm.parm.capture.timeperframe.numerator   = 1;
            parm.parm.capture.timeperframe.denominator = static_cast<uint32_t>(req_fps_);
            (void)::ioctl(fd, VIDIOC_S_PARM, &parm);

            v4l2_requestbuffers reqb{};
            reqb.count  = 4;
            reqb.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            reqb.memory = V4L2_MEMORY_MMAP;
            if (::ioctl(fd, VIDIOC_REQBUFS, &reqb) < 0 || reqb.count < 2) {
                ::close(fd);
                reconnecting_.store(true, std::memory_order_release);
                wait_before_retry(500);
                continue;
            }

            std::vector<MmapBuf> bufs(reqb.count);
            bool map_ok = true;
            for (uint32_t i = 0; i < reqb.count; ++i) {
                v4l2_buffer vb{};
                vb.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
                vb.memory = V4L2_MEMORY_MMAP;
                vb.index  = i;
                if (::ioctl(fd, VIDIOC_QUERYBUF, &vb) < 0) { map_ok = false; break; }
                bufs[i].len = vb.length;
                bufs[i].ptr = ::mmap(nullptr, vb.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, vb.m.offset);
                if (bufs[i].ptr == MAP_FAILED) { map_ok = false; break; }
                if (::ioctl(fd, VIDIOC_QBUF, &vb) < 0) { map_ok = false; break; }
            }

            v4l2_buf_type btype = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            if (!map_ok || ::ioctl(fd, VIDIOC_STREAMON, &btype) < 0) {
                for (auto& b : bufs) {
                    if (b.ptr != MAP_FAILED) ::munmap(b.ptr, b.len);
                }
                ::close(fd);
                reconnecting_.store(true, std::memory_order_release);
                wait_before_retry(500);
                continue;
            }

            reconnecting_.store(false, std::memory_order_release);
            probe_v4l2_color_caps(fd);
            while (running_.load(std::memory_order_acquire)) {
                flush_v4l2_color_controls(fd);
                pollfd pfd{fd, POLLIN, 0};
                const int pr = ::poll(&pfd, 1, 200);
                if (pr == 0) continue;
                if (pr < 0) break;

                v4l2_buffer vb{};
                vb.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
                vb.memory = V4L2_MEMORY_MMAP;
                if (::ioctl(fd, VIDIOC_DQBUF, &vb) < 0) break;

                const auto* raw = static_cast<const uint8_t*>(bufs[vb.index].ptr);
                // Hardware capture PTS from V4L2 monotonic buffer timestamp BEFORE CPU YUV conversion
                uint64_t ts_ns = 0ULL;
                if ((vb.flags & V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC) != 0u &&
                    (vb.timestamp.tv_sec > 0 || vb.timestamp.tv_usec > 0)) {
                    ts_ns = static_cast<uint64_t>(vb.timestamp.tv_sec) * 1'000'000'000ULL +
                            static_cast<uint64_t>(vb.timestamp.tv_usec) * 1'000ULL;
                } else {
                    ts_ns = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
                }
                if (pixfmt == V4L2_PIX_FMT_NV12) {
                    const int st = bpl > 0 ? bpl : act_w;
                    yuv::nv12_to_i420(raw, st, raw + size_t(st) * size_t(act_h), st, act_w, act_h, frame);
                    if (cb_) cb_(frame, ts_ns, "NV12", false);
                } else if (pixfmt == V4L2_PIX_FMT_YUYV) {
                    const int st = bpl > 0 ? bpl : act_w * 2;
                    yuv::yuy2_to_i420(raw, st, act_w, act_h, frame);
                    if (cb_) cb_(frame, ts_ns, "YUY2", false);
                }
                (void)::ioctl(fd, VIDIOC_QBUF, &vb);
            }

            (void)::ioctl(fd, VIDIOC_STREAMOFF, &btype);
            for (auto& b : bufs) {
                if (b.ptr != MAP_FAILED) ::munmap(b.ptr, b.len);
            }
            ::close(fd);
        }
    }

    void probe_v4l2_color_caps(int fd) {
        uint8_t  caps   = 0x80u; // LV_CAM_PHYS_CAP_REPORTED (0x80 alone => V4L2 HDMI capture card!)
        uint8_t  anti50 = 0u;
        uint16_t cur_wb = 5600u;

        v4l2_queryctrl qc{};
        qc.id = V4L2_CID_EXPOSURE_ABSOLUTE;
        if (::ioctl(fd, VIDIOC_QUERYCTRL, &qc) == 0 && !(qc.flags & V4L2_CTRL_FLAG_DISABLED) && qc.maximum > qc.minimum) {
            caps |= 0x01u;
            exp_min_  = qc.minimum;
            exp_max_  = qc.maximum;
            exp_base_ = std::clamp(qc.default_value, qc.minimum + 1, qc.maximum - 1);
            v4l2_queryctrl qca{};
            qca.id = V4L2_CID_EXPOSURE_AUTO;
            if (::ioctl(fd, VIDIOC_QUERYCTRL, &qca) == 0 && !(qca.flags & V4L2_CTRL_FLAG_DISABLED)) {
                caps |= 0x02u;
            }
        }

        v4l2_queryctrl qwb{};
        qwb.id = V4L2_CID_WHITE_BALANCE_TEMPERATURE;
        if (::ioctl(fd, VIDIOC_QUERYCTRL, &qwb) == 0 && !(qwb.flags & V4L2_CTRL_FLAG_DISABLED) && qwb.maximum > qwb.minimum) {
            caps |= 0x04u;
            wb_min_ = qwb.minimum;
            wb_max_ = qwb.maximum;
            wb_step_ = std::max(1, qwb.step);
            cur_wb = static_cast<uint16_t>(std::clamp(qwb.default_value, 2200, 9500));
            v4l2_queryctrl qwba{};
            qwba.id = V4L2_CID_AUTO_WHITE_BALANCE;
            if (::ioctl(fd, VIDIOC_QUERYCTRL, &qwba) == 0 && !(qwba.flags & V4L2_CTRL_FLAG_DISABLED)) {
                caps |= 0x08u;
            }
        }

        const uint32_t kProcIds[4] = {V4L2_CID_BRIGHTNESS, V4L2_CID_CONTRAST, V4L2_CID_SATURATION, V4L2_CID_GAIN};
        for (uint32_t cid : kProcIds) {
            v4l2_queryctrl qp{};
            qp.id = cid;
            if (::ioctl(fd, VIDIOC_QUERYCTRL, &qp) == 0 && !(qp.flags & V4L2_CTRL_FLAG_DISABLED) && qp.maximum > qp.minimum) {
                caps |= 0x10u;
                break;
            }
        }

        v4l2_queryctrl qpl{};
        qpl.id = V4L2_CID_POWER_LINE_FREQUENCY;
        if (::ioctl(fd, VIDIOC_QUERYCTRL, &qpl) == 0 && !(qpl.flags & V4L2_CTRL_FLAG_DISABLED)) {
            v4l2_control c{};
            c.id    = V4L2_CID_POWER_LINE_FREQUENCY;
            c.value = V4L2_CID_POWER_LINE_FREQUENCY_50HZ;
            if (::ioctl(fd, VIDIOC_S_CTRL, &c) == 0) anti50 = 1u;
        }

        std::lock_guard<std::mutex> lk(mu_);
        color_tel_.phys_caps_mask    = caps;
        color_tel_.applied_wb_kelvin = cur_wb;
        color_tel_.antibanding_50hz  = anti50;
    }

    void flush_v4l2_color_controls(int fd) {
        PhysicalColorControlReq req{};
        uint8_t caps = 0u;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!has_pending_color_) return;
            req                = pending_color_;
            has_pending_color_ = false;
            caps               = color_tel_.phys_caps_mask;
        }

        auto s_ctrl = [&](uint32_t id, int32_t val) -> bool {
            v4l2_control c{id, val};
            return ::ioctl(fd, VIDIOC_S_CTRL, &c) == 0;
        };

        if (req.keep_antibanding_50) {
            (void)s_ctrl(V4L2_CID_POWER_LINE_FREQUENCY, V4L2_CID_POWER_LINE_FREQUENCY_50HZ);
        }

        if (req.reset_auto) {
            if ((caps & 0x02u) != 0u) (void)s_ctrl(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_APERTURE_PRIORITY);
            if ((caps & 0x08u) != 0u) (void)s_ctrl(V4L2_CID_AUTO_WHITE_BALANCE, 1);
            std::lock_guard<std::mutex> lk(mu_);
            color_tel_.studio_match_role = 0u;
            color_tel_.limit_flags       = 0u;
            color_tel_.applied_ev_x100   = 0;
            color_tel_.applied_wb_kelvin = 5600u;
            if (req.ctrl_seq != 0u) color_tel_.applied_ctrl_seq = req.ctrl_seq;
            return;
        }

        uint8_t  lim_flags  = 0u;
        int16_t  applied_ev = 0;
        uint16_t applied_wb = 5600u;
        {
            std::lock_guard<std::mutex> lk(mu_);
            lim_flags  = color_tel_.limit_flags;
            applied_ev = color_tel_.applied_ev_x100;
            applied_wb = color_tel_.applied_wb_kelvin;
        }

        if ((caps & 0x01u) != 0u && (req.ev_x100 != -32768 || req.ae_lock >= 0)) {
            if (req.ae_lock == 0 && req.ev_x100 == -32768) {
                (void)s_ctrl(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_APERTURE_PRIORITY);
                applied_ev = 0;
                lim_flags &= static_cast<uint8_t>(~(0x01u | 0x04u));
            } else {
                const int want_ev = (req.ev_x100 != -32768) ? req.ev_x100 : int(applied_ev);
                const double mul  = std::exp2(double(want_ev) / 100.0);
                int32_t target    = static_cast<int32_t>(double(exp_base_) * mul + 0.5);
                if (target <= exp_min_ || target >= exp_max_) lim_flags |= 0x01u;
                else lim_flags &= static_cast<uint8_t>(~0x01u);
                target = std::clamp(target, exp_min_, exp_max_);
                (void)s_ctrl(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL);
                if (s_ctrl(V4L2_CID_EXPOSURE_ABSOLUTE, target)) {
                    applied_ev = static_cast<int16_t>(std::clamp<int>(
                        int(std::log2(double(std::max(1, target)) / double(std::max(1, exp_base_))) * 100.0), -300, 300));
                    if (req.ae_lock == 1) lim_flags |= 0x04u;
                }
            }
        }

        if ((caps & 0x04u) != 0u && req.wb_mode >= 0) {
            if (req.wb_mode == 0) {
                (void)s_ctrl(V4L2_CID_AUTO_WHITE_BALANCE, 1);
                lim_flags &= static_cast<uint8_t>(~(0x02u | 0x08u));
                applied_wb = 5600u;
            } else {
                const int want_k = (req.wb_mode == 2 && req.wb_kelvin >= 2000) ? req.wb_kelvin : int(applied_wb);
                int32_t target = std::clamp<int32_t>(want_k, wb_min_, wb_max_);
                if (want_k <= wb_min_ || want_k >= wb_max_) lim_flags |= 0x02u;
                else lim_flags &= static_cast<uint8_t>(~0x02u);
                target = wb_min_ + ((target - wb_min_) / wb_step_) * wb_step_;
                (void)s_ctrl(V4L2_CID_AUTO_WHITE_BALANCE, 0);
                if (s_ctrl(V4L2_CID_WHITE_BALANCE_TEMPERATURE, target)) {
                    applied_wb = static_cast<uint16_t>(std::clamp<int32_t>(target, 2200, 9500));
                    lim_flags |= 0x08u;
                }
            }
        }

        std::lock_guard<std::mutex> lk(mu_);
        if (req.studio_match_role <= 2u) color_tel_.studio_match_role = req.studio_match_role;
        color_tel_.limit_flags       = lim_flags;
        color_tel_.applied_ev_x100   = applied_ev;
        color_tel_.applied_wb_kelvin = applied_wb;
        if (req.ctrl_seq != 0u) color_tel_.applied_ctrl_seq = req.ctrl_seq;
    }

    std::string          device_id_;
    int                  slot_index_ = 0;
    int                  req_w_      = 1920;
    int                  req_h_      = 1080;
    int                  req_fps_    = 60;
    std::atomic<bool>    running_{false};
    std::atomic<bool>    reconnecting_{false};
    CapturedI420Callback    cb_;
    std::thread             worker_;
    mutable std::mutex      mu_;
    std::mutex              stop_mu_;
    std::condition_variable stop_cv_;
    std::string             friendly_name_;
    int32_t                 exp_min_           = 1;
    int32_t                 exp_max_           = 10000;
    int32_t                 exp_base_          = 166;
    int32_t                 wb_min_            = 2800;
    int32_t                 wb_max_            = 6500;
    int32_t                 wb_step_           = 10;
    PhysicalColorControlReq pending_color_{};
    bool                    has_pending_color_ = false;
    PhysicalColorTelemetry  color_tel_{};
};

}  // namespace

std::vector<LvsPhysicalCameraInfo> enumerate_os_physical_cameras(bool include_virtual) {
    std::vector<LvsPhysicalCameraInfo> out;
    for (int i = 0; i < 16; ++i) {
        char path[32]{};
        std::snprintf(path, sizeof(path), "/dev/video%d", i);
        const int fd = ::open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;

        v4l2_capability cap{};
        if (::ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
            const uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
            if ((caps & V4L2_CAP_VIDEO_CAPTURE) != 0u) {
                const std::string nm = reinterpret_cast<const char*>(cap.card);
                const bool is_vcam   = is_probable_virtual_camera(nm, path) ||
                                       (std::strstr(reinterpret_cast<const char*>(cap.driver), "v4l2loopback") != nullptr);
                if (!is_lanvid_own_virtual_camera(nm, path) && (include_virtual || !is_vcam)) {
                    LvsPhysicalCameraInfo info{};
                    copy_cstr(info.device_id, sizeof(info.device_id), path);
                    copy_cstr(info.friendly_name, sizeof(info.friendly_name), nm.c_str());
                    info.is_virtual = is_vcam ? 1u : 0u;
                    info.mode_count = 3;
                    info.modes[0]   = {1920, 1080, 60, "YUY2"};
                    info.modes[1]   = {1920, 1080, 30, "YUY2"};
                    info.modes[2]   = {1280,  720, 60, "YUY2"};
                    out.push_back(info);
                }
            }
        }
        ::close(fd);
    }
    return out;
}

std::unique_ptr<IPhysicalCameraBackend> create_os_camera_backend(const std::string& device_id,
                                                                 int slot_index) {
    return std::make_unique<LinuxV4l2CameraBackend>(device_id, slot_index);
}

}  // namespace lvs

#endif  // __linux__
