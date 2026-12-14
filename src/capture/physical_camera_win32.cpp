#include "capture/physical_camera.hpp"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <dshow.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

namespace lvs {

namespace {

std::string wide_to_utf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(size_t(n - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), n, nullptr, nullptr);
    return out;
}

void copy_cstr(char* dst, size_t cap, const char* src) noexcept {
    if (!dst || cap == 0u) return;
    std::snprintf(dst, cap, "%s", src ? src : "");
}

struct ComMfInitScope {
    bool com_ok = false;
    bool mf_ok  = false;
    ComMfInitScope() {
        const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        com_ok = (hr == S_OK || hr == S_FALSE);
        mf_ok  = SUCCEEDED(::MFStartup(MF_VERSION, MFSTARTUP_LITE));
    }
    ~ComMfInitScope() {
        if (mf_ok) ::MFShutdown();
        if (com_ok) ::CoUninitialize();
    }
};

const char* subtype_to_short_name(const GUID& sub) noexcept {
    if (IsEqualGUID(sub, MFVideoFormat_NV12))  return "NV12";
    if (IsEqualGUID(sub, MFVideoFormat_YUY2))  return "YUY2";
    if (IsEqualGUID(sub, MFVideoFormat_I420) || IsEqualGUID(sub, MFVideoFormat_IYUV)) return "I420";
    if (IsEqualGUID(sub, MFVideoFormat_MJPG))  return "MJPG";
    if (IsEqualGUID(sub, MFVideoFormat_RGB32) || IsEqualGUID(sub, MFVideoFormat_ARGB32)) return "RGB32";
    return "RAW";
}

int subtype_latency_priority(const GUID& sub) noexcept {
    if (IsEqualGUID(sub, MFVideoFormat_NV12))  return 0;
    if (IsEqualGUID(sub, MFVideoFormat_I420) || IsEqualGUID(sub, MFVideoFormat_IYUV)) return 1;
    if (IsEqualGUID(sub, MFVideoFormat_YUY2))  return 2;
    if (IsEqualGUID(sub, MFVideoFormat_RGB32) || IsEqualGUID(sub, MFVideoFormat_ARGB32)) return 3;
    if (IsEqualGUID(sub, MFVideoFormat_MJPG))  return 4;
    return 8;
}

// Reference-counted asynchronous Media Foundation callback so `ReadSample` never blocks
// indefinitely on idle virtual cameras (`NDI Webcam`) or HDMI capture cards with no input signal,
// and `stop()` always completes in < 5 ms without hanging the UI or lifecycle threads.
class AsyncReaderCallback final : public IMFSourceReaderCallback {
public:
    AsyncReaderCallback() = default;

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFSourceReaderCallback)) {
            *ppv = static_cast<IMFSourceReaderCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(ref_cnt_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    STDMETHODIMP_(ULONG) Release() override {
        const long next = ref_cnt_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (next == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(next);
    }

    STDMETHODIMP OnReadSample(HRESULT hrStatus, DWORD /*dwStreamIndex*/,
                              DWORD dwStreamFlags, LONGLONG llTimestamp,
                              IMFSample* pSample) override {
        std::lock_guard<std::mutex> lk(mu_);
        if (aborted_) return S_OK;
        if (sample_) {
            sample_->Release();
            sample_ = nullptr;
        }
        hr_    = hrStatus;
        flags_ = dwStreamFlags;
        ts_    = llTimestamp;
        if (pSample) {
            pSample->AddRef();
            sample_ = pSample;
        }
        ready_ = true;
        cv_.notify_all();
        return S_OK;
    }

    STDMETHODIMP OnFlush(DWORD /*dwStreamIndex*/) override {
        std::lock_guard<std::mutex> lk(mu_);
        cv_.notify_all();
        return S_OK;
    }

    STDMETHODIMP OnEvent(DWORD /*dwStreamIndex*/, IMFMediaEvent* /*pEvent*/) override {
        return S_OK;
    }

    bool wait_event(int timeout_ms, const std::atomic<bool>& running,
                    HRESULT& out_hr, DWORD& out_flags, LONGLONG& out_ts, IMFSample*& out_sample) {
        out_sample = nullptr;
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&]() {
            return ready_ || aborted_ || !running.load(std::memory_order_acquire);
        });
        if (!ready_ || aborted_ || !running.load(std::memory_order_acquire)) {
            return false;
        }
        out_hr     = hr_;
        out_flags  = flags_;
        out_ts     = ts_;
        out_sample = sample_;
        sample_    = nullptr;
        ready_     = false;
        return true;
    }

    void abort() noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        aborted_ = true;
        if (sample_) {
            sample_->Release();
            sample_ = nullptr;
        }
        ready_ = false;
        cv_.notify_all();
    }

private:
    ~AsyncReaderCallback() {
        if (sample_) {
            sample_->Release();
            sample_ = nullptr;
        }
    }

    std::atomic<long>       ref_cnt_{1};
    std::mutex              mu_;
    std::condition_variable cv_;
    bool                    ready_   = false;
    bool                    aborted_ = false;
    HRESULT                 hr_      = S_OK;
    DWORD                   flags_   = 0;
    LONGLONG                ts_      = 0;
    IMFSample*              sample_  = nullptr;
};

class Win32MfCameraBackend final : public IPhysicalCameraBackend {
public:
    Win32MfCameraBackend(std::string device_id, int slot_index)
        : device_id_(std::move(device_id)), slot_index_(slot_index) {}

    ~Win32MfCameraBackend() override { stop(); }

    bool start(int req_width, int req_height, int req_fps, CapturedI420Callback on_frame) override {
        stop();
        req_w_   = std::clamp(req_width > 0 ? req_width : 1920, 160, 3840);
        req_h_   = std::clamp(req_height > 0 ? req_height : 1080, 90, 2160);
        req_fps_ = std::clamp(req_fps > 0 ? req_fps : 60, 10, 120);
        cb_      = std::move(on_frame);

        running_.store(true, std::memory_order_release);
        reconnecting_.store(false, std::memory_order_release);
        worker_ = std::thread(&Win32MfCameraBackend::capture_loop, this);
        return true;
    }

    void stop() override {
        running_.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (active_cb_) {
                active_cb_->abort();
            }
        }
        stop_cv_.notify_all();
        if (worker_.joinable()) worker_.join();
        reconnecting_.store(false, std::memory_order_release);
    }

    bool is_running() const noexcept override { return running_.load(std::memory_order_acquire); }
    bool is_reconnecting() const noexcept override { return reconnecting_.load(std::memory_order_acquire); }

    std::string friendly_name() const override {
        std::lock_guard<std::mutex> lk(mu_);
        return friendly_name_.empty() ? device_id_ : friendly_name_;
    }

    void apply_optical_control(const OpticalControlReq& req) override {
        std::lock_guard<std::mutex> lk(mu_);
        pending_opt_     = req;
        has_pending_opt_ = true;
    }

private:
    enum class OutFmt { NV12, YUY2, RGB32 };

    struct OpenSession {
        IMFMediaSource*      source   = nullptr;
        IMFSourceReader*     reader   = nullptr;
        IAMCameraControl*    cam_ctrl = nullptr;
        AsyncReaderCallback* async_cb = nullptr;
        OutFmt               out_fmt  = OutFmt::NV12;
        int                  width    = 0;
        int                  height   = 0;
        int                  stride   = 0;

        void close() noexcept {
            if (async_cb) {
                async_cb->abort();
            }
            if (cam_ctrl) { cam_ctrl->Release(); cam_ctrl = nullptr; }
            if (reader) {
                (void)reader->Flush(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM));
                reader->Release();
                reader = nullptr;
            }
            if (source) {
                (void)source->Shutdown();
                source->Release();
                source = nullptr;
            }
            if (async_cb) {
                async_cb->Release();
                async_cb = nullptr;
            }
        }
        ~OpenSession() { close(); }
    };

    void set_active_cb(AsyncReaderCallback* cb) noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        if (active_cb_) {
            active_cb_->Release();
            active_cb_ = nullptr;
        }
        if (cb) {
            cb->AddRef();
            active_cb_ = cb;
            // `stop()` may have run before this session published its callback: abort right away
            // so the capture loop never waits for a frame after shutdown was requested.
            if (!running_.load(std::memory_order_acquire)) cb->abort();
        }
    }

    static bool refresh_current_media_type(OpenSession& ses) {
        if (!ses.reader) return false;
        IMFMediaType* cur_mt = nullptr;
        if (FAILED(ses.reader->GetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &cur_mt)) || !cur_mt) {
            return false;
        }
        UINT32 cw = 0, ch = 0;
        if (SUCCEEDED(MFGetAttributeSize(cur_mt, MF_MT_FRAME_SIZE, &cw, &ch)) && cw > 0 && ch > 0) {
            ses.width  = int(cw);
            ses.height = int(ch);
        }
        UINT32 st_u32 = 0;
        if (SUCCEEDED(cur_mt->GetUINT32(MF_MT_DEFAULT_STRIDE, &st_u32))) {
            ses.stride = static_cast<int>(static_cast<INT32>(st_u32));
        } else {
            ses.stride = 0;
        }
        GUID sub{};
        if (SUCCEEDED(cur_mt->GetGUID(MF_MT_SUBTYPE, &sub))) {
            if (IsEqualGUID(sub, MFVideoFormat_NV12)) ses.out_fmt = OutFmt::NV12;
            else if (IsEqualGUID(sub, MFVideoFormat_YUY2)) ses.out_fmt = OutFmt::YUY2;
            else if (IsEqualGUID(sub, MFVideoFormat_RGB32) || IsEqualGUID(sub, MFVideoFormat_ARGB32)) ses.out_fmt = OutFmt::RGB32;
        }
        cur_mt->Release();
        return ses.width >= 16 && ses.height >= 16;
    }

    bool try_open_device(OpenSession& ses) {
        set_active_cb(nullptr);
        ses.close();
        if (!running_.load(std::memory_order_acquire)) return false;

        IMFAttributes* attr = nullptr;
        if (FAILED(::MFCreateAttributes(&attr, 1)) || !attr) return false;
        attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

        IMFActivate** devices = nullptr;
        UINT32 count          = 0;
        const HRESULT hr_enum = ::MFEnumDeviceSources(attr, &devices, &count);
        attr->Release();
        if (FAILED(hr_enum) || !devices || count == 0) {
            if (devices) ::CoTaskMemFree(devices);
            return false;
        }

        int picked = -1;
        for (UINT32 i = 0; i < count; ++i) {
            wchar_t* sym_w  = nullptr;
            UINT32 sym_len  = 0;
            wchar_t* name_w = nullptr;
            UINT32 name_len = 0;
            std::string sym, nm;
            if (SUCCEEDED(devices[i]->GetAllocatedString(
                    MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &sym_w, &sym_len)) && sym_w) {
                sym = wide_to_utf8(sym_w);
                ::CoTaskMemFree(sym_w);
            }
            if (SUCCEEDED(devices[i]->GetAllocatedString(
                    MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name_w, &name_len)) && name_w) {
                nm = wide_to_utf8(name_w);
                ::CoTaskMemFree(name_w);
            }
            if (!device_id_.empty() && (sym == device_id_ || nm == device_id_)) {
                picked = int(i);
                std::lock_guard<std::mutex> lk(mu_);
                friendly_name_ = nm;
                break;
            }
        }

        if (picked < 0 || !running_.load(std::memory_order_acquire)) {
            for (UINT32 i = 0; i < count; ++i) devices[i]->Release();
            ::CoTaskMemFree(devices);
            return false;
        }

        IMFMediaSource* source = nullptr;
        const HRESULT hr_act = devices[picked]->ActivateObject(
            __uuidof(IMFMediaSource), reinterpret_cast<void**>(&source));
        for (UINT32 i = 0; i < count; ++i) devices[i]->Release();
        ::CoTaskMemFree(devices);
        if (FAILED(hr_act) || !source) return false;

        ses.source = source;
        if (!running_.load(std::memory_order_acquire)) {
            ses.close();
            return false;
        }
        (void)source->QueryInterface(__uuidof(IAMCameraControl), reinterpret_cast<void**>(&ses.cam_ctrl));

        ses.async_cb = new AsyncReaderCallback();
        IMFAttributes* r_attr = nullptr;
        ::MFCreateAttributes(&r_attr, 4);
        if (r_attr) {
            r_attr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
            r_attr->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, FALSE);
            r_attr->SetUINT32(MF_LOW_LATENCY, TRUE);
            r_attr->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, ses.async_cb);
        }

        const HRESULT hr_rd = ::MFCreateSourceReaderFromMediaSource(source, r_attr, &ses.reader);
        if (r_attr) r_attr->Release();
        if (FAILED(hr_rd) || !ses.reader) {
            ses.close();
            return false;
        }

        // Select closest native resolution, FPS, and lowest-latency pixel format (bounded to 256 modes)
        IMFMediaType* best_native = nullptr;
        double best_score         = 1e18;
        for (DWORD idx = 0; idx < 256; ++idx) {
            IMFMediaType* mt = nullptr;
            if (FAILED(ses.reader->GetNativeMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), idx, &mt)) || !mt) {
                break;
            }
            UINT32 w = 0, h = 0, fn = 30, fd = 1;
            GUID sub{};
            (void)mt->GetGUID(MF_MT_SUBTYPE, &sub);
            if (SUCCEEDED(MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &w, &h)) && w >= 160 && h >= 90) {
                (void)MFGetAttributeRatio(mt, MF_MT_FRAME_RATE, &fn, &fd);
                const double fps = (fd > 0) ? (double(fn) / double(fd)) : 30.0;
                const double dw  = double(int(w) - req_w_);
                const double dh  = double(int(h) - req_h_);
                const double df  = fps - double(req_fps_);
                const double fmt_pen = double(subtype_latency_priority(sub)) * 80.0;
                const double score   = (dw * dw + dh * dh) * 0.05 + (df * df) * 25.0 + fmt_pen;
                if (score < best_score) {
                    best_score = score;
                    if (best_native) best_native->Release();
                    best_native = mt;
                    mt          = nullptr;
                }
            }
            if (mt) mt->Release();
        }
        if (best_native) {
            (void)ses.reader->SetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, best_native);
            best_native->Release();
        }

        // Request NV12 first (zero RGB conversion!), fallback to YUY2 -> RGB32
        const struct { GUID guid; OutFmt fmt; } kTryOut[3] = {
            {MFVideoFormat_NV12,  OutFmt::NV12},
            {MFVideoFormat_YUY2,  OutFmt::YUY2},
            {MFVideoFormat_RGB32, OutFmt::RGB32},
        };
        bool out_configured = false;
        for (const auto& cand : kTryOut) {
            IMFMediaType* out_mt = nullptr;
            if (FAILED(::MFCreateMediaType(&out_mt)) || !out_mt) continue;
            out_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            out_mt->SetGUID(MF_MT_SUBTYPE, cand.guid);
            const HRESULT hr_set = ses.reader->SetCurrentMediaType(
                DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, out_mt);
            out_mt->Release();
            if (SUCCEEDED(hr_set)) {
                ses.out_fmt    = cand.fmt;
                out_configured = true;
                break;
            }
        }
        if (!out_configured || !refresh_current_media_type(ses)) {
            ses.close();
            return false;
        }
        set_active_cb(ses.async_cb);
        return true;
    }

    void flush_optical_controls(IAMCameraControl* ctrl) {
        OpticalControlReq req{};
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!has_pending_opt_) return;
            req              = pending_opt_;
            has_pending_opt_ = false;
        }
        if (!ctrl) return;

        auto set_prop_norm = [&](long prop, bool auto_flag, int permil_or_val, bool is_permil) {
            long pmin = 0, pmax = 0, pstep = 1, pdef = 0, pflags = 0;
            if (FAILED(ctrl->GetRange(prop, &pmin, &pmax, &pstep, &pdef, &pflags))) return;
            if (auto_flag) {
                (void)ctrl->Set(prop, pdef, CameraControl_Flags_Auto);
                return;
            }
            long target = pdef;
            if (is_permil && pmax > pmin) {
                target = pmin + static_cast<long>((int64_t(pmax - pmin) * std::clamp(permil_or_val, 0, 1000)) / 1000);
            } else {
                target = std::clamp<long>(permil_or_val, pmin, pmax);
            }
            if (pstep > 1) {
                target = pmin + ((target - pmin) / pstep) * pstep;
            }
            (void)ctrl->Set(prop, target, CameraControl_Flags_Manual);
        };

        if (req.reset_auto) {
            set_prop_norm(CameraControl_Focus, true, 0, true);
            set_prop_norm(CameraControl_Exposure, true, 0, false);
            set_prop_norm(CameraControl_Zoom, false, 0, true);
            return;
        }
        if (req.af_mode == 1) {
            set_prop_norm(CameraControl_Focus, true, 0, true);
        } else if (req.af_mode == 3) {
            set_prop_norm(CameraControl_Focus, false, req.focus_permil, true);
        }
        if (req.ae_lock == 0) {
            set_prop_norm(CameraControl_Exposure, true, 0, false);
        } else if (req.ev_x10 >= -30 && req.ev_x10 <= 30) {
            set_prop_norm(CameraControl_Exposure, false, req.ev_x10 / 10, false);
        }
        if (req.zoom_x100 >= 100) {
            const int zoom_permil = std::clamp(((req.zoom_x100 - 100) * 1000) / 700, 0, 1000);
            set_prop_norm(CameraControl_Zoom, false, zoom_permil, true);
        }
    }

    void capture_loop() {
        ComMfInitScope mf_scope;
        OpenSession ses;
        yuv::PlanarI420Frame frame;
        yuv::PlanarI420Frame slate;
        bool read_in_flight = false;
        auto last_good_tp   = std::chrono::steady_clock::now();

        while (running_.load(std::memory_order_acquire)) {
            if (!ses.reader || !ses.async_cb) {
                read_in_flight = false;
                if (!try_open_device(ses)) {
                    if (!running_.load(std::memory_order_acquire)) break;
                    reconnecting_.store(true, std::memory_order_release);
                    yuv::render_no_signal_i420(req_w_, req_h_, slot_index_, "RECONNECTING", slate);
                    const uint64_t ts_ns = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
                    if (cb_) cb_(slate, ts_ns, "NO_SIG", true);
                    std::unique_lock<std::mutex> slk(stop_mu_);
                    stop_cv_.wait_for(slk, std::chrono::milliseconds(450), [&]() {
                        return !running_.load(std::memory_order_acquire);
                    });
                    continue;
                }
                reconnecting_.store(false, std::memory_order_release);
                last_good_tp = std::chrono::steady_clock::now();
            }

            flush_optical_controls(ses.cam_ctrl);

            if (!read_in_flight) {
                const HRESULT hr_req = ses.reader->ReadSample(
                    DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr, nullptr, nullptr, nullptr);
                if (FAILED(hr_req)) {
                    set_active_cb(nullptr);
                    ses.close();
                    reconnecting_.store(true, std::memory_order_release);
                    continue;
                }
                read_in_flight = true;
            }

            HRESULT hr      = S_OK;
            DWORD flags     = 0;
            LONGLONG mf_ts  = 0;
            IMFSample* sample = nullptr;
            if (!ses.async_cb->wait_event(250, running_, hr, flags, mf_ts, sample)) {
                if (!running_.load(std::memory_order_acquire)) break;
                // Device is open, `ReadSample` is still in flight, but no frame arrived yet
                // (e.g. HDMI capture card with no HDMI input, or NDI Webcam with no active source).
                const auto idle_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - last_good_tp).count();
                if (idle_ms >= 900) {
                    yuv::render_no_signal_i420(req_w_, req_h_, slot_index_, "NO SIGNAL", slate);
                    const uint64_t ts_ns = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
                    if (cb_) cb_(slate, ts_ns, "NO_SIG", true);
                }
                continue;
            }
            read_in_flight = false;

            if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM)) != 0) {
                if (sample) sample->Release();
                set_active_cb(nullptr);
                ses.close();
                reconnecting_.store(true, std::memory_order_release);
                continue;
            }
            if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0) {
                if (!refresh_current_media_type(ses)) {
                    if (sample) sample->Release();
                    set_active_cb(nullptr);
                    ses.close();
                    reconnecting_.store(true, std::memory_order_release);
                    continue;
                }
            }
            if (!sample) continue;

            const int w = ses.width & ~1;
            const int h = ses.height & ~1;
            IMFMediaBuffer* buf = nullptr;
            if (w >= 16 && h >= 16 && SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                IMF2DBuffer2* buf2d2 = nullptr;
                BYTE* scan0          = nullptr;
                LONG pitch2d         = 0;
                BYTE* buf_start      = nullptr;
                DWORD buf_len_2d     = 0;
                BYTE* flat_ptr       = nullptr;
                DWORD cur_len        = 0;
                bool locked_2d2      = false;
                bool locked_flat     = false;

                if (SUCCEEDED(buf->QueryInterface(__uuidof(IMF2DBuffer2), reinterpret_cast<void**>(&buf2d2))) && buf2d2) {
                    if (SUCCEEDED(buf2d2->Lock2DSize(MF2DBuffer_LockFlags_Read, &scan0, &pitch2d, &buf_start, &buf_len_2d)) &&
                        scan0 && buf_start && buf_len_2d > 0) {
                        locked_2d2 = true;
                    }
                }
                if (!locked_2d2) {
                    DWORD max_len = 0;
                    if (SUCCEEDED(buf->Lock(&flat_ptr, &max_len, &cur_len)) && flat_ptr && cur_len > 0) {
                        locked_flat = true;
                    }
                }

                const uint8_t* ptr      = locked_2d2 ? scan0 : flat_ptr;
                const uint8_t* mem_base = locked_2d2 ? buf_start : flat_ptr;
                const size_t   mem_len  = locked_2d2 ? size_t(buf_len_2d) : size_t(cur_len);
                const uint8_t* mem_end  = mem_base ? (mem_base + mem_len) : nullptr;

                if (ptr && mem_base && mem_end && ptr >= mem_base && ptr < mem_end) {
                    const char* fmt_lbl = "NV12";
                    bool ok_conv = false;
                    if (ses.out_fmt == OutFmt::NV12) {
                        fmt_lbl = "NV12";
                        const int stride = locked_2d2 ? std::abs(int(pitch2d))
                                                      : (ses.stride > 0 ? ses.stride : w);
                        if (stride >= w) {
                            const uint8_t* uv = ptr + size_t(stride) * size_t(ses.height);
                            const uint8_t* last_uv_byte = uv + size_t(h / 2 - 1) * size_t(stride) + size_t(w);
                            if (uv >= mem_base && last_uv_byte <= mem_end) {
                                yuv::nv12_to_i420(ptr, stride, uv, stride, w, h, frame);
                                ok_conv = true;
                            }
                        }
                    } else if (ses.out_fmt == OutFmt::YUY2) {
                        fmt_lbl = "YUY2";
                        const int stride = locked_2d2 ? std::abs(int(pitch2d))
                                                      : (ses.stride > 0 ? ses.stride : w * 2);
                        if (stride >= w * 2) {
                            const uint8_t* last_byte = ptr + size_t(h - 1) * size_t(stride) + size_t(w) * 2u;
                            if (last_byte <= mem_end) {
                                yuv::yuy2_to_i420(ptr, stride, w, h, frame);
                                ok_conv = true;
                            }
                        }
                    } else {
                        fmt_lbl = "RGB32";
                        const int raw_pitch = locked_2d2 ? int(pitch2d)
                                                         : (ses.stride != 0 ? ses.stride : w * 4);
                        const int abs_stride = std::abs(raw_pitch);
                        if (abs_stride >= w * 4) {
                            const size_t row_bytes = size_t(w) * 4u;
                            const size_t span_prev = size_t(h - 1) * size_t(abs_stride);
                            if (raw_pitch < 0) {
                                // Standard IMF2DBuffer2 negative pitch: `scan0` is top visual row at `base + (h-1)*abs_stride`.
                                // Flat Lock() or non-compliant driver: `ptr` is `base` (bottom visual row).
                                if (locked_2d2 && ptr >= mem_base + span_prev && ptr + row_bytes <= mem_end) {
                                    const uint8_t* bottom_base = ptr - span_prev;
                                    yuv::bgra_to_i420(bottom_base, abs_stride, /*bottom_up=*/true, w, h, frame);
                                    ok_conv = true;
                                } else if (ptr + span_prev + row_bytes <= mem_end) {
                                    yuv::bgra_to_i420(ptr, abs_stride, /*bottom_up=*/true, w, h, frame);
                                    ok_conv = true;
                                }
                            } else if (ptr + span_prev + row_bytes <= mem_end) {
                                yuv::bgra_to_i420(ptr, abs_stride, /*bottom_up=*/false, w, h, frame);
                                ok_conv = true;
                            }
                        }
                    }

                    if (ok_conv) {
                        last_good_tp = std::chrono::steady_clock::now();
                        reconnecting_.store(false, std::memory_order_release);
                        if (cb_) {
                            const uint64_t ts_ns = static_cast<uint64_t>(
                                std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    last_good_tp.time_since_epoch()).count());
                            cb_(frame, ts_ns, fmt_lbl, false);
                        }
                    } else {
                        (void)refresh_current_media_type(ses);
                    }
                }

                if (locked_2d2 && buf2d2) buf2d2->Unlock2D();
                if (locked_flat) buf->Unlock();
                if (buf2d2) buf2d2->Release();
                buf->Release();
            }
            sample->Release();
        }

        set_active_cb(nullptr);
        ses.close();
    }

    std::string          device_id_;
    int                  slot_index_ = 0;
    int                  req_w_      = 1920;
    int                  req_h_      = 1080;
    int                  req_fps_    = 60;
    std::atomic<bool>    running_{false};
    std::atomic<bool>    reconnecting_{false};
    CapturedI420Callback cb_;
    std::thread          worker_;

    std::mutex              stop_mu_;
    std::condition_variable stop_cv_;

    mutable std::mutex   mu_;
    AsyncReaderCallback* active_cb_       = nullptr;
    std::string          friendly_name_;
    OpticalControlReq    pending_opt_{};
    bool                 has_pending_opt_ = false;
};

}  // namespace

std::vector<LvsPhysicalCameraInfo> enumerate_os_physical_cameras(bool include_virtual) {
    std::vector<LvsPhysicalCameraInfo> out;
    ComMfInitScope mf_scope;
    if (!mf_scope.mf_ok) return out;

    IMFAttributes* attr = nullptr;
    if (FAILED(::MFCreateAttributes(&attr, 1)) || !attr) return out;
    attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

    IMFActivate** devices = nullptr;
    UINT32 count          = 0;
    if (SUCCEEDED(::MFEnumDeviceSources(attr, &devices, &count)) && devices) {
        for (UINT32 i = 0; i < count; ++i) {
            wchar_t* name_w = nullptr;
            UINT32 name_len = 0;
            wchar_t* sym_w  = nullptr;
            UINT32 sym_len  = 0;
            std::string nm, sym;

            if (SUCCEEDED(devices[i]->GetAllocatedString(
                    MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name_w, &name_len)) && name_w) {
                nm = wide_to_utf8(name_w);
                ::CoTaskMemFree(name_w);
            }
            if (SUCCEEDED(devices[i]->GetAllocatedString(
                    MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &sym_w, &sym_len)) && sym_w) {
                sym = wide_to_utf8(sym_w);
                ::CoTaskMemFree(sym_w);
            }
            if (nm.empty()) nm = "Camera #" + std::to_string(i + 1);
            if (sym.empty()) sym = nm;

            const bool is_own_vcam = is_lanvid_own_virtual_camera(nm, sym);
            const bool is_vcam     = is_probable_virtual_camera(nm, sym);
            if (is_own_vcam || (!include_virtual && is_vcam)) {
                devices[i]->Release();
                continue;
            }

            LvsPhysicalCameraInfo info{};
            copy_cstr(info.device_id, sizeof(info.device_id), sym.c_str());
            copy_cstr(info.friendly_name, sizeof(info.friendly_name), nm.c_str());
            info.is_virtual      = is_vcam ? 1u : 0u;
            info.is_synthetic    = 0u;
            info.supports_optics = (sym.find("usb#") != std::string::npos ||
                                    sym.find("USB#") != std::string::npos) ? 1u : 0u;
            // Avoid calling `ActivateObject()` during enumeration: opening every USB/DirectShow driver on Windows
            // flashes webcam LEDs, can block on busy/headless virtual drivers, and adds 300-800 ms latency.
            // Exact native `GetNativeMediaType` stream formats are selected inside `open_session()` on actual open.
            info.mode_count = 4;
            info.modes[0]   = {1920, 1080, 60, "NV12"};
            info.modes[1]   = {1920, 1080, 30, "NV12"};
            info.modes[2]   = {1280,  720, 60, "NV12"};
            info.modes[3]   = {1280,  720, 30, "NV12"};

            out.push_back(info);
            devices[i]->Release();
        }
        ::CoTaskMemFree(devices);
    }
    attr->Release();
    return out;
}

std::unique_ptr<IPhysicalCameraBackend> create_os_camera_backend(const std::string& device_id,
                                                                 int slot_index) {
    return std::make_unique<Win32MfCameraBackend>(device_id, slot_index);
}

}  // namespace lvs

#endif  // _WIN32
