#pragma once
// Cross-platform 48 kHz Stereo Audio Input Capture for per-camera audio streaming + live VU meter.

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "lanvid_sender/sender_c_api.h"

namespace lvs {

// Delivers 48000 Hz interleaved stereo PCM16 chunks (typically 480 frames = 10 ms)
using AudioStereoPcm16Callback = std::function<void(const int16_t* stereo_pcm16,
                                                    int num_frames,
                                                    uint32_t timestamp_us)>;

class IAudioInputBackend {
public:
    virtual ~IAudioInputBackend() = default;

    virtual bool start(AudioStereoPcm16Callback on_pcm) = 0;
    virtual void stop() = 0;
    virtual bool is_running() const noexcept = 0;

    virtual void set_gain_and_mute(float gain_db, bool muted) noexcept = 0;
    virtual float peak_dbfs() const noexcept = 0;
    virtual float rms_dbfs() const noexcept = 0;
};

std::vector<LvsAudioInputInfo> enumerate_os_audio_inputs();
std::vector<LvsAudioInputInfo> enumerate_all_audio_inputs();

// Resolves `"auto"` by matching a companion audio capture endpoint whose friendly name shares a vendor/model token
// with `video_friendly_name` (e.g. "Cam Link 4K" -> "Digital Audio Interface (Cam Link 4K)").
std::string resolve_companion_audio_device_id(const std::string& requested_audio_id,
                                              const std::string& video_friendly_name,
                                              bool is_synthetic_video);

std::unique_ptr<IAudioInputBackend> create_os_audio_input_backend(const std::string& device_id);
std::unique_ptr<IAudioInputBackend> create_audio_input_backend(const std::string& device_id,
                                                               int slot_index);

}  // namespace lvs
