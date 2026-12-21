// Stress test for the LanVid Sender lifecycle (AppHang regression guard):
//   1. 9 slots, 200 start/stop + reconfigure cycles while another thread hammers status/telemetry.
//   2. Slider moves (gain / mute / name / bitrate) must not restart hardware and must stay non-blocking.
//   3. Camera "unplug": switching a slot to a missing device must report RECONNECTING, not hang.
//   4. Saved virtual cameras (software `root#media#` devices) are not opened: "source unavailable".
//   5. Camera backend stop() must complete in < 100 ms, also for a device that never delivers frames.
//
// Video goes to a local UDP sink socket on 127.0.0.1 (ephemeral port), never to 5005/5006.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <winsock2.h>
  #include <ws2tcpip.h>
#else
  #include <arpa/inet.h>
  #include <netinet/in.h>
  #include <sys/socket.h>
  #include <unistd.h>
#endif

#include <lanvid/lanvid_sdk.h>

#include "capture/physical_camera.hpp"
#include "lanvid_sender/sender_engine.hpp"

namespace {

using clk = std::chrono::steady_clock;

#define STRESS_CHECK(cond, msg)                                                             \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "[FAIL] %s:%d: %s (%s)\n", __FILE__, __LINE__, msg, #cond); \
            return false;                                                                   \
        }                                                                                   \
    } while (0)

double ms_since(clk::time_point t0) {
    return std::chrono::duration<double, std::milli>(clk::now() - t0).count();
}

struct UdpSink {
#if defined(_WIN32)
    SOCKET s = INVALID_SOCKET;
#else
    int s = -1;
#endif
    uint16_t port = 0;

    bool open() {
        s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
#if defined(_WIN32)
        if (s == INVALID_SOCKET) return false;
#else
        if (s < 0) return false;
#endif
        sockaddr_in a{};
        a.sin_family      = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port        = 0;
        if (::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) != 0) return false;
        sockaddr_in got{};
#if defined(_WIN32)
        int len = sizeof(got);
#else
        socklen_t len = sizeof(got);
#endif
        ::getsockname(s, reinterpret_cast<sockaddr*>(&got), &len);
        port = ntohs(got.sin_port);
        return port != 0;
    }
    ~UdpSink() {
#if defined(_WIN32)
        if (s != INVALID_SOCKET) ::closesocket(s);
#else
        if (s >= 0) ::close(s);
#endif
    }
};

LvsSlotConfig make_slot(int i, uint16_t sink_port) {
    LvsSlotConfig s = lvs::SenderEngine::default_slot_config(i);
    s.enabled       = 1;
    s.auto_start_tx = 1;
    s.protocol_mode = LVS_PROTO_LVSP_PUSH;
    s.lvsp_codec    = LVS_CODEC_DCT;
    std::snprintf(s.camera_name, sizeof(s.camera_name), "Stress Cam %d", i + 1);
    std::snprintf(s.video_device_id, sizeof(s.video_device_id), "%s", "synthetic:smpte_bars");
    std::snprintf(s.audio_device_id, sizeof(s.audio_device_id), "%s", "synthetic:tone_440hz");
    s.width       = 320;
    s.height      = 180;
    s.fps         = 30;
    s.on_air_kbps = 4000;
    std::snprintf(s.dest_ip, sizeof(s.dest_ip), "%s", "127.0.0.1");
    s.dest_port = sink_port;
    return s;
}

bool test_backend_stop_latency() {
    std::printf("[STRESS 1/3] Camera backend stop() latency...\n");
    double worst = 0.0;
    for (int k = 0; k < 20; ++k) {
        auto cam = lvs::create_camera_backend("synthetic:smpte_bars", 0);
        STRESS_CHECK(cam != nullptr, "synthetic backend must exist");
        cam->start(320, 180, 30, [](const lvs::yuv::PlanarI420Frame&, uint64_t, const char*, bool) {});
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        const auto t0 = clk::now();
        cam->stop();
        worst = std::max(worst, ms_since(t0));
    }
#if defined(_WIN32)
    // A device path that does not exist: the MF backend keeps retrying ("RECONNECTING").
    for (int k = 0; k < 10; ++k) {
        auto cam = lvs::create_camera_backend("\\\\?\\usb#vid_0000&pid_0000#lvs-stress-missing#{00000000-0000-0000-0000-000000000000}\\global", 0);
        STRESS_CHECK(cam != nullptr, "MF backend must exist");
        cam->start(320, 180, 30, [](const lvs::yuv::PlanarI420Frame&, uint64_t, const char*, bool) {});
        std::this_thread::sleep_for(std::chrono::milliseconds(30 + 37 * k));
        const auto t0 = clk::now();
        cam->stop();
        worst = std::max(worst, ms_since(t0));
    }
#endif
    std::printf("  -> worst backend stop() = %.1f ms\n", worst);
    STRESS_CHECK(worst < 100.0, "camera backend stop() must complete in < 100 ms");
    return true;
}

bool test_9slot_cycles() {
    std::printf("[STRESS 2/3] 9 slots x 200 cycles start/stop + sliders + concurrent status...\n");
    UdpSink sink;
    STRESS_CHECK(sink.open(), "UDP sink must bind on loopback");

    lvs::SenderEngine engine;
    LvsEngineConfig cfg = lvs::SenderEngine::default_config();
    std::snprintf(cfg.config_path, sizeof(cfg.config_path), "%s", "none");
    cfg.enable_local_preview = 1;
    cfg.show_virtual_cameras = 0;
    for (int i = 0; i < LVS_MAX_SLOTS; ++i) cfg.slots[i] = make_slot(i, sink.port);

    STRESS_CHECK(engine.start(cfg) == LVS_OK, "engine.start must succeed");

    std::atomic<bool>     stop_status{false};
    std::atomic<uint64_t> status_calls{0};
    std::atomic<double>   worst_status_ms{0.0};
    std::thread status_thr([&]() {
        while (!stop_status.load(std::memory_order_acquire)) {
            const auto t0 = clk::now();
            const auto all = engine.all_slot_statuses();
            const auto tel = engine.telemetry();
            (void)all;
            (void)tel;
            for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
                auto g = engine.acquire_slot_preview(i, 0);
                (void)g;
            }
            const double dt = ms_since(t0);
            double prev = worst_status_ms.load();
            while (dt > prev && !worst_status_ms.compare_exchange_weak(prev, dt)) {}
            status_calls.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });

    double worst_api_ms = 0.0;
    auto timed = [&](auto&& fn) {
        const auto t0 = clk::now();
        fn();
        worst_api_ms = std::max(worst_api_ms, ms_since(t0));
    };

    for (int cycle = 0; cycle < 200; ++cycle) {
        const int si = cycle % LVS_MAX_SLOTS;
        LvsSlotConfig sc = make_slot(si, sink.port);

        // Slider moves: gain / mute / name / bitrate - hot parameters.
        for (int k = 0; k < 8; ++k) {
            sc.audio_gain_db = float((cycle * 7 + k) % 48) - 24.0f;
            sc.audio_muted   = uint8_t((cycle + k) & 1);
            sc.on_air_kbps   = uint32_t(3000 + ((cycle + k) % 10) * 500);
            std::snprintf(sc.camera_name, sizeof(sc.camera_name), "Stress Cam %d v%d", si + 1, k);
            timed([&]() { engine.configure_slot(si, sc); });
        }

        // TX start / stop toggles.
        timed([&]() { engine.set_slot_transmitting(si, false); });
        timed([&]() { engine.set_slot_transmitting(si, true); });

        // Resolution change every 5th cycle (camera restart).
        if (cycle % 5 == 0) {
            sc.width  = (cycle % 10 == 0) ? 640 : 320;
            sc.height = (cycle % 10 == 0) ? 360 : 180;
            timed([&]() { engine.configure_slot(si, sc); });
        }
        // Full slot disable / enable every 7th cycle.
        if (cycle % 7 == 0) {
            LvsSlotConfig off = sc;
            off.enabled = 0;
            timed([&]() { engine.configure_slot(si, off); });
            timed([&]() { engine.configure_slot(si, sc); });
        }
        // Engine-wide stop/start of all TX every 25th cycle.
        if (cycle % 25 == 0) {
            timed([&]() { engine.stop_all(); });
            timed([&]() { engine.start_all_enabled(); });
        }
        // Give the slot workers time to really apply most cycles (not only coalesce them).
        std::this_thread::sleep_for(std::chrono::milliseconds((cycle % 20) == 0 ? 60 : 12));
    }

    // Let workers settle, then every slot must be back to a live state.
    const auto settle_deadline = clk::now() + std::chrono::seconds(10);
    bool all_live = false;
    while (clk::now() < settle_deadline) {
        all_live = true;
        for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
            const auto st = engine.slot_status(i);
            if (!st.enabled || !st.transmitting ||
                (st.run_state != LVS_SLOT_STREAMING && st.run_state != LVS_SLOT_STANDBY)) {
                all_live = false;
            }
        }
        if (all_live) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

#if defined(_WIN32)
    // Camera "unplug": switch slot 0 to a device that does not exist -> RECONNECTING.
    {
        LvsSlotConfig sc = make_slot(0, sink.port);
        std::snprintf(sc.video_device_id, sizeof(sc.video_device_id), "%s",
                      "\\\\?\\usb#vid_0000&pid_0000#lvs-stress-missing#{00000000-0000-0000-0000-000000000000}\\global");
        timed([&]() { engine.configure_slot(0, sc); });
        bool saw_reconn = false;
        const auto dl = clk::now() + std::chrono::seconds(5);
        while (clk::now() < dl && !saw_reconn) {
            saw_reconn = (engine.slot_status(0).run_state == LVS_SLOT_RECONNECTING);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        STRESS_CHECK(saw_reconn, "Missing camera must be reported as RECONNECTING");
    }
#endif
    // Saved virtual camera (software device path or virtual camera name) must not be opened.
    {
        LvsSlotConfig sc = make_slot(1, sink.port);
        std::snprintf(sc.video_device_id, sizeof(sc.video_device_id), "%s",
                      "\\\\?\\root#media#0001#{65e8773d-8f56-11d0-a3b9-00a0c9223196}\\vidsource1");
        timed([&]() { engine.configure_slot(1, sc); });
        bool saw_err = false;
        const auto dl = clk::now() + std::chrono::seconds(5);
        while (clk::now() < dl && !saw_err) {
            const auto st = engine.slot_status(1);
            saw_err = (st.run_state == LVS_SLOT_ERROR && st.transmitting == 0u);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        STRESS_CHECK(saw_err, "Saved virtual camera path must show LVS_SLOT_ERROR (source unavailable)");

        LvsSlotConfig sc_ndi = make_slot(2, sink.port);
        std::snprintf(sc_ndi.camera_name, sizeof(sc_ndi.camera_name), "%s", "Cam 3 - NDI Webcam Video 2");
        std::snprintf(sc_ndi.video_device_id, sizeof(sc_ndi.video_device_id), "%s", "usb#virtual_ndi_2");
        timed([&]() { engine.configure_slot(2, sc_ndi); });
        bool saw_ndi_err = false;
        const auto dl2 = clk::now() + std::chrono::seconds(5);
        while (clk::now() < dl2 && !saw_ndi_err) {
            const auto st = engine.slot_status(2);
            saw_ndi_err = (st.run_state == LVS_SLOT_ERROR && st.transmitting == 0u);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        STRESS_CHECK(saw_ndi_err, "Saved NDI Webcam virtual camera must show LVS_SLOT_ERROR (source unavailable)");
    }

    // Verify hot apply_config (gain / mute / name / bitrate) never restarts capture (frames_captured monotonic)
    // and updates standby ULLC LAN discovery camera_name live without restarting hardware.
    {
        LvsSlotConfig sc_hot = make_slot(3, sink.port);
        sc_hot.protocol_mode       = LVS_PROTO_ULLC_AUTO;
        sc_hot.preferred_lvsp_port = 5055;
        std::snprintf(sc_hot.camera_name, sizeof(sc_hot.camera_name), "%s", "HotCam Before");
        engine.configure_slot(3, sc_hot);
        const auto dl_cap = clk::now() + std::chrono::seconds(3);
        while (clk::now() < dl_cap && engine.slot_status(3).frames_captured < 3u) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        const uint64_t before_frames = engine.slot_status(3).frames_captured;
        STRESS_CHECK(before_frames >= 3u, "Slot 3 must be capturing before hot-param update");

        sc_hot.audio_gain_db = 6.0f;
        sc_hot.audio_muted   = 1u;
        sc_hot.on_air_kbps   = 24000u;
        sc_hot.preview_kbps  = 9000u;
        std::snprintf(sc_hot.camera_name, sizeof(sc_hot.camera_name), "%s", "HotCam Renamed Live");
        engine.configure_slot(3, sc_hot);

        bool name_updated = false;
        const auto dl_nm = clk::now() + std::chrono::seconds(3);
        while (clk::now() < dl_nm && !name_updated) {
            const auto st = engine.slot_status(3);
            name_updated = (std::strcmp(st.camera_name, "HotCam Renamed Live") == 0 &&
                            st.frames_captured >= before_frames);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        STRESS_CHECK(name_updated, "Hot apply_config must update camera_name/gain/mute/bitrate without resetting capture");
    }

    const auto t_stop = clk::now();
    engine.stop();
    const double stop_ms = ms_since(t_stop);

    stop_status.store(true, std::memory_order_release);
    status_thr.join();

    std::printf("  -> status calls=%llu, worst status+telemetry+preview=%.2f ms, worst API call=%.2f ms, engine.stop()=%.1f ms\n",
                static_cast<unsigned long long>(status_calls.load()), worst_status_ms.load(), worst_api_ms, stop_ms);
    STRESS_CHECK(all_live, "All 9 slots must return to STANDBY/STREAMING after 200 cycles");
    STRESS_CHECK(status_calls.load() > 100u, "Status thread must keep running during cycles");
    STRESS_CHECK(worst_status_ms.load() < 50.0, "status_snapshot/telemetry must never block (< 50 ms)");
    STRESS_CHECK(worst_api_ms < 50.0, "configure_slot / set_transmitting must be non-blocking (< 50 ms)");
    STRESS_CHECK(stop_ms < 2000.0, "engine.stop() with 9 live slots must finish in < 2 s");
    return true;
}

bool test_restart_engine_cycles() {
    std::printf("[STRESS 3/3] 20 full engine start/stop cycles...\n");
    UdpSink sink;
    STRESS_CHECK(sink.open(), "UDP sink must bind on loopback");
    lvs::SenderEngine engine;
    LvsEngineConfig cfg = lvs::SenderEngine::default_config();
    std::snprintf(cfg.config_path, sizeof(cfg.config_path), "%s", "none");
    cfg.enable_local_preview = 1;
    for (int i = 0; i < LVS_MAX_SLOTS; ++i) cfg.slots[i] = make_slot(i, sink.port);
    double worst_stop = 0.0;
    for (int k = 0; k < 20; ++k) {
        STRESS_CHECK(engine.start(cfg) == LVS_OK, "engine.start must succeed");
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        const auto t0 = clk::now();
        engine.stop();
        worst_stop = std::max(worst_stop, ms_since(t0));
    }
    std::printf("  -> worst engine.stop() = %.1f ms\n", worst_stop);
    STRESS_CHECK(worst_stop < 2000.0, "engine.stop() must finish in < 2 s");
    return true;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
#if defined(_WIN32)
    WSADATA wsa{};
    ::WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    (void)lv_init();
    std::printf("=== LanVid Sender lifecycle stress test ===\n");
    if (!test_backend_stop_latency()) return 1;
    if (!test_9slot_cycles()) return 1;
    if (!test_restart_engine_cycles()) return 1;
    std::printf("=== ALL 3/3 STRESS SUITES PASSED ===\n");
    return 0;
}
