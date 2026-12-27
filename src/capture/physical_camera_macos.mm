#include "capture/physical_camera.hpp"

#if defined(__APPLE__)

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>

@interface LvsAvfSampleDelegate : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate> {
@public
    lvs::CapturedI420Callback cb;
    lvs::yuv::PlanarI420Frame frame;
}
@end

@implementation LvsAvfSampleDelegate
- (void)captureOutput:(AVCaptureOutput*)output
didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
       fromConnection:(AVCaptureConnection*)connection {
    (void)output;
    (void)connection;
    CVImageBufferRef img = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!img) return;
    CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
    const int w = int(CVPixelBufferGetWidth(img));
    const int h = int(CVPixelBufferGetHeight(img));
    if (CVPixelBufferIsPlanar(img) && CVPixelBufferGetPlaneCount(img) >= 2) {
        const auto* y_ptr  = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(img, 0));
        const auto* uv_ptr = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(img, 1));
        const int y_st     = int(CVPixelBufferGetBytesPerRowOfPlane(img, 0));
        const int uv_st    = int(CVPixelBufferGetBytesPerRowOfPlane(img, 1));
        if (y_ptr && uv_ptr && w > 0 && h > 0) {
            // Capture hardware CMSampleBuffer PTS aligned to monotonic nanoseconds BEFORE CPU YUV conversion
            const uint64_t pre_mono_ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
            uint64_t ts_ns = pre_mono_ns;
            const CMTime pts      = CMSampleBufferGetPresentationTimeStamp(sampleBuffer);
            const CMTime host_now = CMClockGetTime(CMClockGetHostTimeClock());
            if (CMTIME_IS_NUMERIC(pts) && CMTIME_IS_NUMERIC(host_now)) {
                const double delta_sec = CMTimeGetSeconds(host_now) - CMTimeGetSeconds(pts);
                if (delta_sec >= -0.5 && delta_sec <= 0.5) {
                    const int64_t adj = static_cast<int64_t>(pre_mono_ns) - static_cast<int64_t>(delta_sec * 1e9);
                    if (adj > 0LL) ts_ns = static_cast<uint64_t>(adj);
                }
            }
            lvs::yuv::nv12_to_i420(y_ptr, y_st, uv_ptr, uv_st, w, h, self->frame);
            if (self->cb) self->cb(self->frame, ts_ns, "NV12", false);
        }
    }
    CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
}
@end

namespace lvs {

namespace {

void copy_cstr(char* dst, size_t cap, const char* src) noexcept {
    if (!dst || cap == 0u) return;
    std::snprintf(dst, cap, "%s", src ? src : "");
}

class MacAvfCameraBackend final : public IPhysicalCameraBackend {
public:
    MacAvfCameraBackend(std::string device_id, int slot_index)
        : device_id_(std::move(device_id)), slot_index_(slot_index) {
        (void)slot_index_;
    }

    ~MacAvfCameraBackend() override { stop(); }

    bool start(int req_width, int req_height, int req_fps, CapturedI420Callback on_frame) override {
        stop();
        (void)req_fps;
        @autoreleasepool {
            NSString* uid = [NSString stringWithUTF8String:device_id_.c_str()];
            AVCaptureDevice* dev = [AVCaptureDevice deviceWithUniqueID:uid];
            if (!dev) return false;
            friendly_name_ = dev.localizedName ? [dev.localizedName UTF8String] : device_id_;

            NSError* err = nil;
            AVCaptureDeviceInput* inp = [AVCaptureDeviceInput deviceInputWithDevice:dev error:&err];
            if (!inp) return false;

            AVCaptureSession* ses = [[AVCaptureSession alloc] init];
            if (req_width >= 1920 && req_height >= 1080 &&
                [ses canSetSessionPreset:AVCaptureSessionPreset1920x1080]) {
                ses.sessionPreset = AVCaptureSessionPreset1920x1080;
            } else if ([ses canSetSessionPreset:AVCaptureSessionPreset1280x720]) {
                ses.sessionPreset = AVCaptureSessionPreset1280x720;
            }
            if (![ses canAddInput:inp]) return false;
            [ses addInput:inp];

            AVCaptureVideoDataOutput* out = [[AVCaptureVideoDataOutput alloc] init];
            out.alwaysDiscardsLateVideoFrames = YES;
            out.videoSettings = @{
                (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)
            };

            LvsAvfSampleDelegate* del = [[LvsAvfSampleDelegate alloc] init];
            del->cb = std::move(on_frame);
            dispatch_queue_t q = dispatch_queue_create("com.lanvid.sender.avf", DISPATCH_QUEUE_SERIAL);
            [out setSampleBufferDelegate:del queue:q];

            if (![ses canAddOutput:out]) return false;
            [ses addOutput:out];
            [ses startRunning];

            session_  = ses;
            delegate_ = del;
            queue_    = q;
            running_.store(true, std::memory_order_release);
            return true;
        }
    }

    void stop() override {
        running_.store(false, std::memory_order_release);
        @autoreleasepool {
            if (session_) {
                [session_ stopRunning];
                session_ = nil;
            }
            delegate_ = nil;
            queue_    = nil;
        }
    }

    bool is_running() const noexcept override { return running_.load(std::memory_order_acquire); }
    bool is_reconnecting() const noexcept override { return false; }
    std::string friendly_name() const override { return friendly_name_.empty() ? device_id_ : friendly_name_; }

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
    std::string           device_id_;
    int                   slot_index_ = 0;
    std::string           friendly_name_;
    std::atomic<bool>     running_{false};
    mutable std::mutex    color_mu_;
    PhysicalColorTelemetry color_tel_{}; // phys_caps_mask = 0x80 (REPORTED, 0 HW caps -> 100% GPU match on macOS UVC/HDMI!)
    AVCaptureSession*     session_  = nil;
    LvsAvfSampleDelegate* delegate_ = nil;
    dispatch_queue_t      queue_    = nil;
};

}  // namespace

std::vector<LvsPhysicalCameraInfo> enumerate_os_physical_cameras(bool include_virtual) {
    std::vector<LvsPhysicalCameraInfo> out;
    @autoreleasepool {
        NSMutableArray<AVCaptureDeviceType>* types = [NSMutableArray arrayWithObject:AVCaptureDeviceTypeBuiltInWideAngleCamera];
#if defined(MAC_OS_VERSION_14_0) && MAC_OS_X_VERSION_MAX_ALLOWED >= MAC_OS_VERSION_14_0
        if (@available(macOS 14.0, *)) {
            [types addObject:AVCaptureDeviceTypeExternal];
        }
#endif
        AVCaptureDeviceDiscoverySession* ds =
            [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:types
                                                                   mediaType:AVMediaTypeVideo
                                                                    position:AVCaptureDevicePositionUnspecified];
        for (AVCaptureDevice* dev in ds.devices) {
            const std::string uid = dev.uniqueID ? [dev.uniqueID UTF8String] : "";
            const std::string nm  = dev.localizedName ? [dev.localizedName UTF8String] : "Camera";
            const bool is_vcam    = is_probable_virtual_camera(nm, uid);
            if (is_lanvid_own_virtual_camera(nm, uid) || (!include_virtual && is_vcam)) continue;

            LvsPhysicalCameraInfo info{};
            copy_cstr(info.device_id, sizeof(info.device_id), uid.c_str());
            copy_cstr(info.friendly_name, sizeof(info.friendly_name), nm.c_str());
            info.is_virtual = is_vcam ? 1u : 0u;
            info.mode_count = 3;
            info.modes[0]   = {1920, 1080, 60, "NV12"};
            info.modes[1]   = {1920, 1080, 30, "NV12"};
            info.modes[2]   = {1280,  720, 60, "NV12"};
            out.push_back(info);
        }
    }
    return out;
}

std::unique_ptr<IPhysicalCameraBackend> create_os_camera_backend(const std::string& device_id,
                                                                 int slot_index) {
    return std::make_unique<MacAvfCameraBackend>(device_id, slot_index);
}

}  // namespace lvs

#endif  // __APPLE__
