#pragma once
// Cross-platform asynchronous physical camera capture interface (Windows Media Foundation,
// Linux V4L2, macOS AVFoundation, plus built-in SMPTE HD Color Bars studio test generator).

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "capture/yuv_utils.hpp"
#include "lanvid_sender/sender_c_api.h"

namespace lvs {

struct OpticalControlReq {
    bool reset_auto   = false;
    int  af_mode      = 0;     // 0=unchanged, 1=Auto, 2=Lock, 3=Manual
    int  focus_permil = 500;   // 0..1000
    int  ae_lock      = -1;    // -1=unchanged, 0=Auto, 1=Lock
    int  ev_x10       = -999;  // -30..+30 (-999=unchanged)
    int  zoom_x100    = 0;     // 100..800 (0=unchanged)
};

using CapturedI420Callback = std::function<void(const yuv::PlanarI420Frame& frame,
                                                uint64_t timestamp_ns,
                                                const char* pixel_format_label,
                                                bool is_reconnecting_slate)>;

class IPhysicalCameraBackend {
public:
    virtual ~IPhysicalCameraBackend() = default;

    virtual bool start(int req_width, int req_height, int req_fps, CapturedI420Callback on_frame) = 0;
    virtual void stop() = 0;
    virtual bool is_running() const noexcept = 0;
    virtual bool is_reconnecting() const noexcept = 0;
    virtual std::string friendly_name() const = 0;
    virtual void apply_optical_control(const OpticalControlReq& req) { (void)req; }
};

// Returns true if a camera name/id belongs to LanVid's own Virtual Camera output (`LanVid Cam 1..9`)
bool is_lanvid_own_virtual_camera(const std::string& friendly_name, const std::string& device_id);
bool is_probable_virtual_camera(const std::string& friendly_name, const std::string& device_id);

// Platform-specific physical camera enumeration (implemented per OS)
std::vector<LvsPhysicalCameraInfo> enumerate_os_physical_cameras(bool include_virtual);

// Full camera enumeration (OS physical cameras + built-in SMPTE Color Bars studio test source)
std::vector<LvsPhysicalCameraInfo> enumerate_all_cameras(bool include_virtual);

// Platform-specific camera backend factory
std::unique_ptr<IPhysicalCameraBackend> create_os_camera_backend(const std::string& device_id,
                                                                 int slot_index);

// Unified camera backend factory (dispatches `synthetic:*` or OS physical device)
std::unique_ptr<IPhysicalCameraBackend> create_camera_backend(const std::string& device_id,
                                                              int slot_index);

}  // namespace lvs
