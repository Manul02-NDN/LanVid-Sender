#include "audio/audio_input.hpp"

#if !defined(_WIN32)

namespace lvs {

namespace {

class NullPosixAudioInputBackend final : public IAudioInputBackend {
public:
    bool start(AudioStereoPcm16Callback) override {
        running_ = true;
        return true;
    }
    void stop() override { running_ = false; }
    bool is_running() const noexcept override { return running_; }
    void set_gain_and_mute(float, bool) noexcept override {}
    float peak_dbfs() const noexcept override { return -120.0f; }
    float rms_dbfs() const noexcept override { return -120.0f; }

private:
    bool running_ = false;
};

}  // namespace

std::vector<LvsAudioInputInfo> enumerate_os_audio_inputs() {
    return {};
}

std::unique_ptr<IAudioInputBackend> create_os_audio_input_backend(const std::string&) {
    return std::make_unique<NullPosixAudioInputBackend>();
}

}  // namespace lvs

#endif  // !_WIN32
