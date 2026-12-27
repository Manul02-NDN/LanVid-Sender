#include "audio/audio_input.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <propsys.h>
#include <propkeydef.h>
#include <functiondiscoverykeys_devpkey.h>
#endif

namespace lvs {

namespace {

void copy_cstr(char* dst, size_t cap, const char* src) noexcept {
    if (!dst || cap == 0u) return;
    std::snprintf(dst, cap, "%s", src ? src : "");
}

std::string lower_ascii(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

void measure_and_scale_pcm16(int16_t* stereo, int frames, float lin_gain, bool muted,
                             std::atomic<float>& out_peak_db, std::atomic<float>& out_rms_db) noexcept {
    if (!stereo || frames <= 0) return;
    if (muted) {
        std::memset(stereo, 0, size_t(frames) * 2u * sizeof(int16_t));
        out_peak_db.store(-120.0f, std::memory_order_relaxed);
        out_rms_db.store(-120.0f, std::memory_order_relaxed);
        return;
    }
    double sum_sq = 0.0;
    double peak   = 0.0;
    const int total = frames * 2;
    for (int i = 0; i < total; ++i) {
        const float scaled = std::clamp(float(stereo[i]) * lin_gain, -32767.0f, 32767.0f);
        stereo[i]          = static_cast<int16_t>(std::lrintf(scaled));
        const double norm  = std::abs(double(scaled)) / 32768.0;
        if (norm > peak) peak = norm;
        sum_sq += norm * norm;
    }
    const double rms = std::sqrt(sum_sq / double(std::max(1, total)));
    const float pk_db = (peak > 1e-6) ? static_cast<float>(20.0 * std::log10(peak)) : -120.0f;
    const float rm_db = (rms > 1e-6)  ? static_cast<float>(20.0 * std::log10(rms))  : -120.0f;
    out_peak_db.store(std::clamp(pk_db, -120.0f, 0.0f), std::memory_order_relaxed);
    out_rms_db.store(std::clamp(rm_db, -120.0f, 0.0f), std::memory_order_relaxed);
}

class SyntheticToneAudioBackend final : public IAudioInputBackend {
public:
    explicit SyntheticToneAudioBackend(int slot_index) : slot_index_(slot_index) {}
    ~SyntheticToneAudioBackend() override { stop(); }

    bool start(AudioStereoPcm16Callback on_pcm) override {
        stop();
        cb_ = std::move(on_pcm);
        running_.store(true, std::memory_order_release);
        worker_ = std::thread([this]() {
            using clock = std::chrono::steady_clock;
            static constexpr int kRate   = 48000;
            static constexpr int kFrames = 480; // 10 ms
            const double freq = 330.0 + double(slot_index_ % 9) * 55.0;
            double phase      = 0.0;
            const double step = (2.0 * 3.14159265358979323846 * freq) / double(kRate);
            auto next_tick    = clock::now();
            std::vector<int16_t> buf(size_t(kFrames) * 2u);

            while (running_.load(std::memory_order_acquire)) {
                for (int i = 0; i < kFrames; ++i) {
                    const int16_t s = static_cast<int16_t>(std::sin(phase) * 3276.0); // -20 dBFS
                    phase += step;
                    if (phase > 6.283185307179586) phase -= 6.283185307179586;
                    buf[size_t(i) * 2 + 0] = s;
                    buf[size_t(i) * 2 + 1] = s;
                }
                const float g_db  = gain_db_.load(std::memory_order_relaxed);
                const bool  muted = muted_.load(std::memory_order_relaxed);
                const float lin   = std::pow(10.0f, g_db / 20.0f);
                measure_and_scale_pcm16(buf.data(), kFrames, lin, muted, peak_db_, rms_db_);

                const uint32_t ts_us = static_cast<uint32_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        clock::now().time_since_epoch()).count() & 0xFFFFFFFFull);
                if (cb_) cb_(buf.data(), kFrames, ts_us);

                next_tick += std::chrono::milliseconds(10);
                const auto now = clock::now();
                if (next_tick < now - std::chrono::milliseconds(20)) {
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
        peak_db_.store(-120.0f, std::memory_order_relaxed);
        rms_db_.store(-120.0f, std::memory_order_relaxed);
    }

    bool is_running() const noexcept override { return running_.load(std::memory_order_acquire); }
    void set_gain_and_mute(float gain_db, bool muted) noexcept override {
        gain_db_.store(std::clamp(gain_db, -36.0f, 24.0f), std::memory_order_relaxed);
        muted_.store(muted, std::memory_order_relaxed);
    }
    float peak_dbfs() const noexcept override { return peak_db_.load(std::memory_order_relaxed); }
    float rms_dbfs() const noexcept override { return rms_db_.load(std::memory_order_relaxed); }

private:
    int                      slot_index_ = 0;
    std::atomic<bool>        running_{false};
    std::mutex               stop_mu_;
    std::condition_variable  stop_cv_;
    std::atomic<float>       gain_db_{0.0f};
    std::atomic<bool>        muted_{false};
    std::atomic<float>       peak_db_{-120.0f};
    std::atomic<float>       rms_db_{-120.0f};
    AudioStereoPcm16Callback cb_;
    std::thread              worker_;
};

#if defined(_WIN32)

std::string wide_to_utf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(size_t(n - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring out(size_t(n - 1), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), n);
    return out;
}

class Win32WasapiCaptureBackend final : public IAudioInputBackend {
public:
    explicit Win32WasapiCaptureBackend(std::string device_id) : device_id_(std::move(device_id)) {}
    ~Win32WasapiCaptureBackend() override { stop(); }

    bool start(AudioStereoPcm16Callback on_pcm) override {
        stop();
        cb_ = std::move(on_pcm);
        running_.store(true, std::memory_order_release);
        worker_ = std::thread(&Win32WasapiCaptureBackend::loop, this);
        return true;
    }

    void stop() override {
        running_.store(false, std::memory_order_release);
        stop_cv_.notify_all();
        if (worker_.joinable()) worker_.join();
        peak_db_.store(-120.0f, std::memory_order_relaxed);
        rms_db_.store(-120.0f, std::memory_order_relaxed);
    }

    bool is_running() const noexcept override { return running_.load(std::memory_order_acquire); }
    void set_gain_and_mute(float gain_db, bool muted) noexcept override {
        gain_db_.store(std::clamp(gain_db, -36.0f, 24.0f), std::memory_order_relaxed);
        muted_.store(muted, std::memory_order_relaxed);
    }
    float peak_dbfs() const noexcept override { return peak_db_.load(std::memory_order_relaxed); }
    float rms_dbfs() const noexcept override { return rms_db_.load(std::memory_order_relaxed); }

private:
    void wait_before_retry(int ms) {
        std::unique_lock<std::mutex> lk(stop_mu_);
        stop_cv_.wait_for(lk, std::chrono::milliseconds(ms), [&]() {
            return !running_.load(std::memory_order_acquire);
        });
    }

    void loop() {
        const HRESULT hr_co = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool need_uninit = (hr_co == S_OK || hr_co == S_FALSE);

        while (running_.load(std::memory_order_acquire)) {
            IMMDeviceEnumerator* enumerator = nullptr;
            if (FAILED(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                          __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator))) ||
                !enumerator) {
                wait_before_retry(500);
                continue;
            }

            IMMDevice* dev = nullptr;
            if (device_id_.empty() || device_id_ == "default") {
                (void)enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &dev);
            } else {
                const std::wstring wid = utf8_to_wide(device_id_);
                if (FAILED(enumerator->GetDevice(wid.c_str(), &dev)) || !dev) {
                    // Explicit device temporarily offline (e.g. HDMI capture card unplugged): retry cleanly
                    enumerator->Release();
                    peak_db_.store(-120.0f, std::memory_order_relaxed);
                    rms_db_.store(-120.0f, std::memory_order_relaxed);
                    wait_before_retry(500);
                    continue;
                }
            }
            enumerator->Release();
            if (!dev) {
                wait_before_retry(500);
                continue;
            }

            IAudioClient* client = nullptr;
            if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                     reinterpret_cast<void**>(&client))) || !client) {
                dev->Release();
                wait_before_retry(500);
                continue;
            }
            dev->Release();

            // Request 48000 Hz 2ch PCM16 using WASAPI autoconvert (`AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM`),
            // with automatic fallback to polling mode for virtual WDM audio drivers that reject EVENTCALLBACK.
            WAVEFORMATEX wfx{};
            wfx.wFormatTag      = WAVE_FORMAT_PCM;
            wfx.nChannels       = 2;
            wfx.nSamplesPerSec  = 48000;
            wfx.wBitsPerSample  = 16;
            wfx.nBlockAlign     = 4;
            wfx.nAvgBytesPerSec = 48000 * 4;

            HANDLE h_evt = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
            bool use_event = (h_evt != nullptr);
            const DWORD base_flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            HRESULT hr_init = E_FAIL;
            if (use_event) {
                hr_init = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                             base_flags | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                             200'000, 0, &wfx, nullptr);
                if (SUCCEEDED(hr_init)) {
                    if (FAILED(client->SetEventHandle(h_evt))) {
                        hr_init = E_FAIL;
                    }
                }
            }
            if (FAILED(hr_init)) {
                // Re-activate client cleanly for polling-mode fallback (`Initialize` can only be called once per instance)
                client->Release();
                client = nullptr;
                use_event = false;

                IMMDeviceEnumerator* en2 = nullptr;
                IMMDevice* dev2 = nullptr;
                if (SUCCEEDED(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                                 __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&en2))) && en2) {
                    if (device_id_.empty() || device_id_ == "default") {
                        (void)en2->GetDefaultAudioEndpoint(eCapture, eConsole, &dev2);
                    } else {
                        const std::wstring wid = utf8_to_wide(device_id_);
                        (void)en2->GetDevice(wid.c_str(), &dev2);
                    }
                    en2->Release();
                }
                if (dev2) {
                    (void)dev2->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client));
                    dev2->Release();
                }
                if (client) {
                    hr_init = client->Initialize(AUDCLNT_SHAREMODE_SHARED, base_flags, 250'000, 0, &wfx, nullptr);
                }
            }

            if (FAILED(hr_init) || !client) {
                if (h_evt) ::CloseHandle(h_evt);
                if (client) client->Release();
                wait_before_retry(500);
                continue;
            }

            IAudioCaptureClient* cap = nullptr;
            if (FAILED(client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(&cap))) || !cap) {
                if (h_evt) ::CloseHandle(h_evt);
                client->Release();
                wait_before_retry(500);
                continue;
            }

            std::vector<int16_t> accum;
            accum.reserve(2048);
            uint64_t accum_head_ts_ns = 0ULL;
            LARGE_INTEGER qpc_freq_li{};
            ::QueryPerformanceFrequency(&qpc_freq_li);
            const uint64_t qpc_freq = (qpc_freq_li.QuadPart > 0) ? static_cast<uint64_t>(qpc_freq_li.QuadPart) : 10'000'000ULL;

            auto qpc_pos_to_mono_ns = [&](UINT64 qpc_pos_100ns) noexcept -> uint64_t {
                const uint64_t pre_mono_ns = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());
                if (qpc_pos_100ns == 0ULL) return pre_mono_ns;
                LARGE_INTEGER qpc_now_li{};
                ::QueryPerformanceCounter(&qpc_now_li);
                const uint64_t q     = (qpc_now_li.QuadPart > 0) ? static_cast<uint64_t>(qpc_now_li.QuadPart) : 0ULL;
                const uint64_t q_sec = q / qpc_freq;
                const uint64_t q_rem = q % qpc_freq;
                const uint64_t qpc_now_ns = q_sec * 1'000'000'000ULL + (q_rem * 1'000'000'000ULL) / qpc_freq;
                const uint64_t buf_qpc_ns = static_cast<uint64_t>(qpc_pos_100ns) * 100ULL;
                const int64_t  delta_ns   = static_cast<int64_t>(qpc_now_ns) - static_cast<int64_t>(buf_qpc_ns);
                if (delta_ns >= -500'000'000LL && delta_ns <= 500'000'000LL) {
                    const int64_t adj = static_cast<int64_t>(pre_mono_ns) - delta_ns;
                    if (adj > 0LL) return static_cast<uint64_t>(adj);
                }
                return pre_mono_ns;
            };

            bool invalidated = false;
            const bool started = SUCCEEDED(client->Start());
            if (started) {
                while (running_.load(std::memory_order_acquire) && !invalidated) {
                    if (use_event && h_evt) {
                        (void)::WaitForSingleObject(h_evt, 15);
                    } else {
                        wait_before_retry(5);
                    }
                    if (!running_.load(std::memory_order_acquire)) break;

                    UINT32 pkt_frames = 0;
                    while (running_.load(std::memory_order_acquire)) {
                        const HRESULT hr_pkt = cap->GetNextPacketSize(&pkt_frames);
                        if (FAILED(hr_pkt)) {
                            invalidated = true;
                            break;
                        }
                        if (pkt_frames == 0) break;

                        BYTE* data     = nullptr;
                        UINT32 nframes = 0;
                        DWORD bflags   = 0;
                        UINT64 qpc_pos = 0;
                        const HRESULT hr_buf = cap->GetBuffer(&data, &nframes, &bflags, nullptr, &qpc_pos);
                        if (FAILED(hr_buf)) {
                            invalidated = (hr_buf == AUDCLNT_E_DEVICE_INVALIDATED ||
                                           hr_buf == AUDCLNT_E_SERVICE_NOT_RUNNING);
                            break;
                        }

                        // Resolve hardware WASAPI QPC capture timestamp BEFORE buffer copy & DSP scaling
                        const uint64_t pkt_ts_ns = qpc_pos_to_mono_ns(qpc_pos);
                        if (nframes > 0 && nframes <= 48000u) {
                            const size_t old_sz = accum.size();
                            if (old_sz == 0u) {
                                accum_head_ts_ns = pkt_ts_ns;
                            }
                            accum.resize(old_sz + size_t(nframes) * 2u);
                            if ((bflags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !data) {
                                std::memset(accum.data() + old_sz, 0, size_t(nframes) * 4u);
                            } else {
                                std::memcpy(accum.data() + old_sz, data, size_t(nframes) * 4u);
                            }
                        }
                        (void)cap->ReleaseBuffer(nframes);

                        while (accum.size() >= 480u * 2u) {
                            const float g_db  = gain_db_.load(std::memory_order_relaxed);
                            const bool  muted = muted_.load(std::memory_order_relaxed);
                            const float lin   = std::pow(10.0f, g_db / 20.0f);
                            measure_and_scale_pcm16(accum.data(), 480, lin, muted, peak_db_, rms_db_);
                            const uint32_t ts_us = static_cast<uint32_t>((accum_head_ts_ns / 1000ULL) & 0xFFFFFFFFULL);
                            if (cb_) cb_(accum.data(), 480, ts_us);
                            accum_head_ts_ns += 10'000'000ULL;  // 480 frames @ 48 kHz = 10.0 ms
                            accum.erase(accum.begin(), accum.begin() + 480 * 2);
                        }
                    }
                }
                (void)client->Stop();
            }

            cap->Release();
            if (h_evt) ::CloseHandle(h_evt);
            client->Release();
            if ((invalidated || !started) && running_.load(std::memory_order_acquire)) {
                peak_db_.store(-120.0f, std::memory_order_relaxed);
                rms_db_.store(-120.0f, std::memory_order_relaxed);
                wait_before_retry(400);
            }
        }

        if (need_uninit) ::CoUninitialize();
    }

    std::string              device_id_;
    std::atomic<bool>        running_{false};
    std::atomic<float>       gain_db_{0.0f};
    std::atomic<bool>        muted_{false};
    std::atomic<float>       peak_db_{-120.0f};
    std::atomic<float>       rms_db_{-120.0f};
    AudioStereoPcm16Callback cb_;
    std::thread              worker_;
    std::mutex               stop_mu_;
    std::condition_variable  stop_cv_;
};

#endif  // _WIN32

}  // namespace

#if defined(_WIN32)
std::vector<LvsAudioInputInfo> enumerate_os_audio_inputs() {
    std::vector<LvsAudioInputInfo> out;
    const HRESULT hr_co = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool need_uninit = (hr_co == S_OK || hr_co == S_FALSE);

    IMMDeviceEnumerator* enumerator = nullptr;
    if (SUCCEEDED(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                     __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator))) &&
        enumerator) {
        std::string def_id;
        IMMDevice* def_dev = nullptr;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &def_dev)) && def_dev) {
            LPWSTR wid = nullptr;
            if (SUCCEEDED(def_dev->GetId(&wid)) && wid) {
                def_id = wide_to_utf8(wid);
                ::CoTaskMemFree(wid);
            }
            def_dev->Release();
        }

        IMMDeviceCollection* col = nullptr;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &col)) && col) {
            UINT cnt = 0;
            (void)col->GetCount(&cnt);
            for (UINT i = 0; i < cnt; ++i) {
                IMMDevice* dev = nullptr;
                if (FAILED(col->Item(i, &dev)) || !dev) continue;
                LPWSTR wid = nullptr;
                std::string id_s;
                if (SUCCEEDED(dev->GetId(&wid)) && wid) {
                    id_s = wide_to_utf8(wid);
                    ::CoTaskMemFree(wid);
                }
                std::string name_s = "Audio Input #" + std::to_string(i + 1);
                IPropertyStore* props = nullptr;
                if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props) {
                    PROPVARIANT pv;
                    PropVariantInit(&pv);
                    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
                        name_s = wide_to_utf8(pv.pwszVal);
                    }
                    PropVariantClear(&pv);
                    props->Release();
                }

                LvsAudioInputInfo info{};
                copy_cstr(info.device_id, sizeof(info.device_id), id_s.c_str());
                copy_cstr(info.friendly_name, sizeof(info.friendly_name), name_s.c_str());
                info.channels    = 2;
                info.sample_rate = 48000;
                info.is_default  = (!def_id.empty() && id_s == def_id) ? 1u : 0u;
                out.push_back(info);
                dev->Release();
            }
            col->Release();
        }
        enumerator->Release();
    }
    if (need_uninit) ::CoUninitialize();
    return out;
}

std::unique_ptr<IAudioInputBackend> create_os_audio_input_backend(const std::string& device_id) {
    return std::make_unique<Win32WasapiCaptureBackend>(device_id);
}
#endif  // _WIN32

std::vector<LvsAudioInputInfo> enumerate_all_audio_inputs() {
    std::vector<LvsAudioInputInfo> all;

    LvsAudioInputInfo none_item{};
    copy_cstr(none_item.device_id, sizeof(none_item.device_id), "none");
    copy_cstr(none_item.friendly_name, sizeof(none_item.friendly_name), "Без звуку (Вимкнено)");
    all.push_back(none_item);

    LvsAudioInputInfo auto_item{};
    copy_cstr(auto_item.device_id, sizeof(auto_item.device_id), "auto");
    copy_cstr(auto_item.friendly_name, sizeof(auto_item.friendly_name), "Авто (Мікрофон / HDMI Audio камери)");
    all.push_back(auto_item);

    auto os_in = enumerate_os_audio_inputs();
    all.insert(all.end(), os_in.begin(), os_in.end());

    LvsAudioInputInfo tone_item{};
    copy_cstr(tone_item.device_id, sizeof(tone_item.device_id), "synthetic:tone");
    copy_cstr(tone_item.friendly_name, sizeof(tone_item.friendly_name), "Тестовий тон (-20 dBFS)");
    tone_item.channels    = 2;
    tone_item.sample_rate = 48000;
    all.push_back(tone_item);

    return all;
}

std::string resolve_companion_audio_device_id(const std::string& requested_audio_id,
                                              const std::string& video_friendly_name,
                                              bool is_synthetic_video) {
    if (requested_audio_id.empty() || requested_audio_id == "none") return {};
    if (requested_audio_id != "auto") return requested_audio_id;
    if (is_synthetic_video) return "synthetic:tone";

    const auto os_inputs = enumerate_os_audio_inputs();
    if (os_inputs.empty() || video_friendly_name.empty()) return {};

    const std::string vl = lower_ascii(video_friendly_name);
    for (const auto& ai : os_inputs) {
        const std::string al = lower_ascii(ai.friendly_name);
        // Check if video camera name appears inside audio endpoint name ("Microphone (HD Pro Webcam C920)")
        if (vl.size() >= 4 && al.find(vl) != std::string::npos) {
            return ai.device_id;
        }
        // Check parenthesized device label inside WASAPI name
        const auto lp = al.find('(');
        const auto rp = al.rfind(')');
        if (lp != std::string::npos && rp != std::string::npos && rp > lp + 4) {
            const std::string inner = al.substr(lp + 1, rp - lp - 1);
            if (vl.find(inner) != std::string::npos || inner.find(vl) != std::string::npos) {
                return ai.device_id;
            }
        }
    }
    return {};
}

std::unique_ptr<IAudioInputBackend> create_audio_input_backend(const std::string& device_id,
                                                               int slot_index) {
    if (device_id.empty() || device_id == "none") return nullptr;
    if (device_id.rfind("synthetic:", 0) == 0) {
        return std::make_unique<SyntheticToneAudioBackend>(slot_index);
    }
    return create_os_audio_input_backend(device_id);
}

}  // namespace lvs
