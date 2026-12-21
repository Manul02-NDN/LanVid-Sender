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
            while (running_.load(std::memory_order_acquire)) {
                pollfd pfd{fd, POLLIN, 0};
                const int pr = ::poll(&pfd, 1, 200);
                if (pr == 0) continue;
                if (pr < 0) break;

                v4l2_buffer vb{};
                vb.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
                vb.memory = V4L2_MEMORY_MMAP;
                if (::ioctl(fd, VIDIOC_DQBUF, &vb) < 0) break;

                const auto* raw = static_cast<const uint8_t*>(bufs[vb.index].ptr);
                const uint64_t ts_ns = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());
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
