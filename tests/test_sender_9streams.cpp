// End-to-End Automated Test Suite for LanVid Sender v3.1.0:
//   1. C ABI compatibility, hardware enumeration & Loopback Guard (hiding LanVid Cam 1..9)
//   2. Persistent 9-slot JSON config round-trip
//   3. 9 simultaneous LVSP v1 UDP Push streams (video + 48 kHz audio + 9 local BGRA8 previews)
//   4. 9 simultaneous ULLC-HE v12.2 Auto-Discovery camera servers (:5028 mux + TCP 5029..5037 + live TX)

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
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
  #include <fcntl.h>
  #include <netinet/in.h>
  #include <sys/socket.h>
  #include <unistd.h>
#endif

#include <lanvid/lanvid_sdk.h>

#include "capture/physical_camera.hpp"
#include "config/sender_config_store.hpp"
#include "lanvid_sender/sender_engine.hpp"

namespace {

#define TEST_CHECK(cond, msg)                                                              \
    do {                                                                                   \
        if (!(cond)) {                                                                     \
            std::fprintf(stderr, "[FAIL] %s:%d: %s (%s)\n", __FILE__, __LINE__, msg, #cond); \
            return false;                                                                  \
        }                                                                                  \
    } while (0)

struct RxSlotCounter {
    std::atomic<uint64_t> video_frames{0};
    std::atomic<uint64_t> audio_chunks{0};
    std::atomic<int>      last_w{0};
    std::atomic<int>      last_h{0};
};

void on_rx_video(const LV_VideoFrameView* frame, void* ud) {
    if (!frame || !ud) return;
    auto* c = static_cast<RxSlotCounter*>(ud);
    c->last_w.store(frame->width, std::memory_order_relaxed);
    c->last_h.store(frame->height, std::memory_order_relaxed);
    c->video_frames.fetch_add(1, std::memory_order_relaxed);
}

void on_rx_audio(const LV_AudioChunkView* audio, void* ud) {
    if (!audio || !ud || audio->num_frames <= 0) return;
    auto* c = static_cast<RxSlotCounter*>(ud);
    c->audio_chunks.fetch_add(1, std::memory_order_relaxed);
}

bool test_abi_and_loopback_guard() {
    std::printf("[TEST 1/4] ABI compatibility, Hardware Enumeration & Loopback Guard...\n");
    TEST_CHECK(lvs_check_abi_compatibility(LVS_VERSION_MAJOR, LVS_VERSION_MINOR) == 1,
               "ABI major/minor check must succeed");
    TEST_CHECK(lvs_check_abi_compatibility(LVS_VERSION_MAJOR + 1, 0) == 0,
               "Mismatched major version must fail");

    TEST_CHECK(lvs::is_lanvid_own_virtual_camera("LanVid Cam 1", "") == true,
               "LanVid Cam 1 must be flagged as own virtual camera");
    TEST_CHECK(lvs::is_lanvid_own_virtual_camera("LanVid Cam 9 (Studio)", "") == true,
               "LanVid Cam 9 (Studio) must be flagged as own virtual camera");
    TEST_CHECK(lvs::is_lanvid_own_virtual_camera("LanVid Program Out", "") == true,
               "LanVid Program Out must be flagged as own virtual camera");
    TEST_CHECK(lvs::is_lanvid_own_virtual_camera("USB3 HDMI Capture Card", "usb#vid_534d") == false,
               "Physical HDMI capture card must not be flagged as virtual");

    std::printf("  -> [1a] enumerating cameras...\n");
    const auto cams_filtered = lvs::SenderEngine::enumerate_cameras(false);
    TEST_CHECK(!cams_filtered.empty(), "Filtered enumeration must always include SMPTE test source");

    bool found_smpte = false;
    for (const auto& c : cams_filtered) {
        if (std::strcmp(c.device_id, "synthetic:smpte_bars") == 0) {
            found_smpte = true;
            TEST_CHECK(c.is_synthetic == 1, "SMPTE bars must have is_synthetic == 1");
        }
        TEST_CHECK(!lvs::is_lanvid_own_virtual_camera(c.friendly_name, c.device_id),
                   "Filtered camera list must never contain LanVid Cam 1..9");
    }
    TEST_CHECK(found_smpte, "synthetic:smpte_bars must be present");

    std::printf("  -> [1b] enumerating audio inputs...\n");
    const auto auds = lvs::SenderEngine::enumerate_audio_inputs();
    TEST_CHECK(auds.size() >= 2u, "Audio enumeration must at least return none + auto/tone entries");

    std::printf("  -> [1c] enumerating GPUs...\n");
    const auto gpus = lvs::SenderEngine::enumerate_gpus();
    TEST_CHECK(!gpus.empty(), "GPU enumeration must return at least 1 adapter or CPU fallback entry");
    std::printf("  -> Cameras=%zu, AudioInputs=%zu, GPUs=%zu (GPU0='%s')\n",
                cams_filtered.size(), auds.size(), gpus.size(), gpus[0].name);
    return true;
}

bool test_config_store_roundtrip() {
    std::printf("[TEST 2/4] 9-Slot Config Store JSON Round-Trip...\n");
    LvsEngineConfig orig = lvs::SenderEngine::default_config();
    std::snprintf(orig.bind_nic_ip, sizeof(orig.bind_nic_ip), "%s", "0.0.0.0");
    orig.show_virtual_cameras = 0;
    orig.enable_local_preview = 1;

    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        auto& s             = orig.slots[i];
        s.enabled           = uint8_t((i % 2) == 0 ? 1 : 0);
        s.auto_start_tx     = 1;
        s.protocol_mode     = uint8_t((i < 5) ? LVS_PROTO_ULLC_AUTO : LVS_PROTO_LVSP_PUSH);
        s.lvsp_codec        = LVS_CODEC_DCT;
        std::snprintf(s.camera_name, sizeof(s.camera_name), "Studio Cam %d", i + 1);
        std::snprintf(s.video_device_id, sizeof(s.video_device_id), "%s", "synthetic:smpte_bars");
        std::snprintf(s.audio_device_id, sizeof(s.audio_device_id), "%s", "none");
        s.width             = (i % 2 == 0) ? 1920 : 1280;
        s.height            = (i % 2 == 0) ? 1080 : 720;
        s.fps               = (i < 6) ? 60 : 30;
        s.on_air_kbps       = uint32_t(25000 + i * 1000);
        s.preview_kbps      = uint32_t(10000 + i * 500);
        s.gpu_device_index  = (i % 3) - 1;
        s.rotation_deg      = (i == 3) ? 180 : 0;
        s.mirror_horizontal = uint8_t(i == 4 ? 1 : 0);
        s.audio_gain_db     = float(i) - 3.0f;
        s.dest_port         = uint16_t(5100 + i);
    }

    const std::string tmp_cfg = "test_lanvid_sender_9slots_cfg.json";
    TEST_CHECK(lvs::save_engine_config_file(tmp_cfg, orig), "save_engine_config_file must succeed");

    LvsEngineConfig loaded = lvs::SenderEngine::default_config();
    TEST_CHECK(lvs::load_engine_config_file(tmp_cfg, loaded), "load_engine_config_file must succeed");
    std::remove(tmp_cfg.c_str());

    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        TEST_CHECK(loaded.slots[i].enabled == orig.slots[i].enabled, "slot enabled mismatch");
        TEST_CHECK(loaded.slots[i].protocol_mode == orig.slots[i].protocol_mode, "slot protocol_mode mismatch");
        TEST_CHECK(std::strcmp(loaded.slots[i].camera_name, orig.slots[i].camera_name) == 0, "camera_name mismatch");
        TEST_CHECK(loaded.slots[i].width == orig.slots[i].width, "width mismatch");
        TEST_CHECK(loaded.slots[i].fps == orig.slots[i].fps, "fps mismatch");
        TEST_CHECK(loaded.slots[i].on_air_kbps == orig.slots[i].on_air_kbps, "on_air_kbps mismatch");
        TEST_CHECK(loaded.slots[i].gpu_device_index == orig.slots[i].gpu_device_index, "gpu_device_index mismatch");
        TEST_CHECK(loaded.slots[i].rotation_deg == orig.slots[i].rotation_deg, "rotation_deg mismatch");
        TEST_CHECK(loaded.slots[i].dest_port == orig.slots[i].dest_port, "dest_port mismatch");
    }
    return true;
}

bool test_9_simultaneous_lvsp_push_streams() {
    std::printf("[TEST 3/4] 9 Simultaneous LVSP v1 Push Streams + 9 Local Previews...\n");

    LvReceiverHandle* rxs[LVS_MAX_SLOTS]{};
    RxSlotCounter     counters[LVS_MAX_SLOTS]{};
    uint16_t          ports[LVS_MAX_SLOTS]{};

    auto cleanup_rx = [&]() {
        for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
            if (rxs[i]) {
                lv_receiver_stop(rxs[i]);
                lv_receiver_destroy(rxs[i]);
                rxs[i] = nullptr;
            }
        }
    };

    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        rxs[i] = lv_receiver_create();
        if (!rxs[i]) {
            cleanup_rx();
            TEST_CHECK(false, "lv_receiver_create failed");
        }
        lv_receiver_set_video_callback(rxs[i], &on_rx_video, &counters[i]);
        lv_receiver_set_audio_callback(rxs[i], &on_rx_audio, &counters[i]);

        LV_ReceiverConfig rcfg{};
        lv_sdk_receiver_config_default(&rcfg);
        std::snprintf(rcfg.bind_ip, sizeof(rcfg.bind_ip), "%s", "127.0.0.1");
        rcfg.bind_port        = 0;  // OS-assigned ephemeral UDP port
        rcfg.enable_discovery = 0;
        if (lv_sdk_receiver_start(rxs[i], &rcfg) != LV_OK) {
            cleanup_rx();
            TEST_CHECK(false, "lv_sdk_receiver_start failed");
        }
        ports[i] = lv_receiver_get_local_port(rxs[i]);
        TEST_CHECK(ports[i] > 0, "ephemeral UDP port must be > 0");
    }

    lvs::SenderEngine engine;
    LvsEngineConfig cfg = lvs::SenderEngine::default_config();
    std::snprintf(cfg.config_path, sizeof(cfg.config_path), "%s", "none");
    cfg.enable_local_preview = 1;

    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        auto& s         = cfg.slots[i];
        s.enabled       = 1;
        s.auto_start_tx = 1;
        s.protocol_mode = LVS_PROTO_LVSP_PUSH;
        s.lvsp_codec    = LVS_CODEC_DCT;
        std::snprintf(s.camera_name, sizeof(s.camera_name), "LVSP Test Cam %d", i + 1);
        std::snprintf(s.video_device_id, sizeof(s.video_device_id), "%s", "synthetic:smpte_bars");
        std::snprintf(s.audio_device_id, sizeof(s.audio_device_id), "%s", "synthetic:tone_440hz");
        s.width         = 320;
        s.height        = 180;
        s.fps           = 30;
        s.on_air_kbps   = 8000;
        std::snprintf(s.dest_ip, sizeof(s.dest_ip), "%s", "127.0.0.1");
        s.dest_port     = ports[i];
    }

    TEST_CHECK(engine.start(cfg) == LVS_OK, "engine.start(9 LVSP slots) must succeed");

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool all_video_ok   = false;
    bool all_preview_ok = false;
    bool preview_seen[LVS_MAX_SLOTS]{};

    while (std::chrono::steady_clock::now() < deadline) {
        all_video_ok   = true;
        all_preview_ok = true;
        for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
            if (!preview_seen[i]) {
                auto guard = engine.acquire_slot_preview(i, 0);
                if (guard && guard.view().width == 320 && guard.view().height == 180) {
                    preview_seen[i] = true;
                }
            }
            if (!preview_seen[i]) all_preview_ok = false;
            if (counters[i].video_frames.load(std::memory_order_relaxed) < 3u) {
                all_video_ok = false;
            }
        }
        if (all_video_ok && all_preview_ok) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }

    const auto tel = engine.telemetry();
    engine.stop();
    cleanup_rx();

    TEST_CHECK(all_preview_ok, "All 9 slots must publish valid 320x180 BGRA8888 local previews");
    TEST_CHECK(all_video_ok, "All 9 LVSP receivers must decode >= 3 live video frames concurrently");
    TEST_CHECK(tel.active_slots == 9, "Engine telemetry must report active_slots == 9");
    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        TEST_CHECK(counters[i].last_w.load() == 320 && counters[i].last_h.load() == 180,
                   "Decoded LVSP frame resolution must be 320x180");
        TEST_CHECK(counters[i].audio_chunks.load() >= 2u,
                   "Each of the 9 LVSP streams must also deliver 48 kHz companion stereo audio");
    }
    std::printf("  -> All 9/9 LVSP video+audio streams & local previews verified!\n");
    return true;
}

bool test_9_simultaneous_ullc_discovery_and_live_tx() {
    std::printf("[TEST 4/4] 9 Simultaneous ULLC-HE v12.2 Auto-Discovery Servers + Live Handshake...\n");

    lvs::SenderEngine engine;
    LvsEngineConfig cfg = lvs::SenderEngine::default_config();
    std::snprintf(cfg.config_path, sizeof(cfg.config_path), "%s", "none");
    cfg.enable_local_preview = 0;

    std::set<std::string> expected_uuids;
    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        auto& s               = cfg.slots[i];
        s.enabled             = 1;
        s.auto_start_tx       = 1;
        s.protocol_mode       = LVS_PROTO_ULLC_AUTO;
        std::snprintf(s.camera_name, sizeof(s.camera_name), "ULLC Studio Cam %d", i + 1);
        std::snprintf(s.video_device_id, sizeof(s.video_device_id), "%s", "synthetic:smpte_bars");
        std::snprintf(s.audio_device_id, sizeof(s.audio_device_id), "%s", "none");
        s.width               = 1280;
        s.height              = 720;
        s.fps                 = 30;
        s.on_air_kbps         = 18000;
        s.preview_kbps        = 8000;
        s.preferred_lvsp_port = uint16_t(5029 + i);
    }

    TEST_CHECK(engine.start(cfg) == LVS_OK, "engine.start(9 ULLC Auto slots) must succeed");

    std::set<uint16_t> bound_ports;
    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        const auto st = engine.slot_status(i);
        TEST_CHECK(st.bound_lvsp_port >= 5029u && st.bound_lvsp_port <= 5060u,
                   "Each ULLC slot must bind a valid LVSP TCP port in 5029..5060");
        bound_ports.insert(st.bound_lvsp_port);
        expected_uuids.insert(st.camera_uuid);
    }
    TEST_CHECK(bound_ports.size() == 9u, "All 9 ULLC slots must bind 9 distinct TCP control ports");
    TEST_CHECK(expected_uuids.size() == 9u, "All 9 ULLC slots must have 9 distinct camera UUIDs");

    // Probe via SharedCamDiscoveryHub (:5028) and verify all 9/9 cameras are discovered!
    std::set<std::string> matched_uuids;
    for (int attempt = 0; attempt < 4 && matched_uuids.size() < 9u; ++attempt) {
        LV_DiscoveredCamera found[32]{};
        const int n = lv_camera_discover(260, found, 32);
        for (int k = 0; k < n; ++k) {
            if (expected_uuids.count(found[k].uuid) > 0) {
                matched_uuids.insert(found[k].uuid);
            }
        }
    }
    if (matched_uuids.size() != 9u) {
        engine.stop();
        std::fprintf(stderr, "Discovered only %zu / 9 expected ULLC cameras!\n", matched_uuids.size());
        return false;
    }
    std::printf("  -> Discovered all 9/9 ULLC cameras via SharedCamDiscoveryHub (:5028)!\n");

#if defined(LVS_HAS_ULLC_TX)
    // Connect an LVSP ULLC PC Client (simulating OBS / LanVid Monitor) to Slot 0 and verify live ULLC UDP packets!
    const auto st0 = engine.slot_status(0);

#if defined(_WIN32)
    SOCKET udp_rx = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    TEST_CHECK(udp_rx != INVALID_SOCKET, "UDP socket creation failed");
    u_long nb = 1;
    ::ioctlsocket(udp_rx, FIONBIO, &nb);
#else
    int udp_rx = ::socket(AF_INET, SOCK_DGRAM, 0);
    TEST_CHECK(udp_rx >= 0, "UDP socket creation failed");
    ::fcntl(udp_rx, F_SETFL, ::fcntl(udp_rx, F_GETFL, 0) | O_NONBLOCK);
#endif

    sockaddr_in bind_addr{};
    bind_addr.sin_family      = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind_addr.sin_port        = 0;
    ::bind(udp_rx, reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr));

    sockaddr_in actual_addr{};
#if defined(_WIN32)
    int alen = sizeof(actual_addr);
#else
    socklen_t alen = sizeof(actual_addr);
#endif
    ::getsockname(udp_rx, reinterpret_cast<sockaddr*>(&actual_addr), &alen);
    const uint16_t rx_udp_port = ntohs(actual_addr.sin_port);

    LvUllcPcClientHandle* cli = lv_ullc_pc_client_create();
    char routed_ip[64]{};
    const int conn_rc = lv_ullc_pc_client_connect_and_get_routed_ip(
        cli, "127.0.0.1", st0.bound_lvsp_port, routed_ip, sizeof(routed_ip), 1000);
    TEST_CHECK(conn_rc == 0, "lv_ullc_pc_client_connect_and_get_routed_ip must succeed");

    LV_UllcStartCmd start_cmd{};
    std::snprintf(start_cmd.rx_ipv4, sizeof(start_cmd.rx_ipv4), "%s", "127.0.0.1");
    start_cmd.rx_udp_port        = rx_udp_port;
    start_cmd.rx_audio_port      = 0;
    start_cmd.stream_id          = st0.stream_id;
    start_cmd.width              = 1280;
    start_cmd.height             = 720;
    start_cmd.fps                = 30;
    start_cmd.on_air_kbps        = 18000;
    start_cmd.preview_kbps       = 8000;
    start_cmd.auto_tally_bitrate = 1;
    start_cmd.initial_tally      = 2;  // PROGRAM ON AIR

    LV_UllcStartAck ack{};
    const int start_rc = lv_ullc_pc_client_send_start(cli, &start_cmd, &ack, 2000);

    uint64_t rx_ullc_pkts = 0;
    if (start_rc == 0 && ack.status == 0) {
        const auto t_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
        uint8_t pkt_buf[2048];
        while (std::chrono::steady_clock::now() < t_end && rx_ullc_pkts < 6u) {
            const auto got = ::recv(udp_rx, reinterpret_cast<char*>(pkt_buf), sizeof(pkt_buf), 0);
            if (got > 0) {
                ++rx_ullc_pkts;
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
    }

    const auto st0_live = engine.slot_status(0);

    LV_UllcStopCmd stop_cmd{};
    stop_cmd.stream_id = st0.stream_id;
    (void)lv_ullc_pc_client_send_stop_direct("127.0.0.1", st0.bound_lvsp_port, &stop_cmd, 500);
    lv_ullc_pc_client_destroy(cli);
#if defined(_WIN32)
    ::closesocket(udp_rx);
#else
    ::close(udp_rx);
#endif

    engine.stop();

    TEST_CHECK(start_rc == 0 && ack.status == 0, "LVSP ULLC START handshake must succeed");
    TEST_CHECK(rx_ullc_pkts >= 5u, "Live ULLC-HE transmitter must deliver UDP packets to receiver");
    TEST_CHECK(st0_live.run_state == LVS_SLOT_STREAMING, "Slot 0 must enter LVS_SLOT_STREAMING state");
    std::printf("  -> Live ULLC-HE TX verified: encoder='%s', rx_pkts=%llu\n",
                st0_live.encoder_label, static_cast<unsigned long long>(rx_ullc_pkts));
#else
    engine.stop();
#endif

    return true;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("=== LanVid Sender v3.1.0 Automated Test Suite ===\n");
    if (!test_abi_and_loopback_guard()) return 1;
    if (!test_config_store_roundtrip()) return 1;
    if (!test_9_simultaneous_lvsp_push_streams()) return 1;
    if (!test_9_simultaneous_ullc_discovery_and_live_tx()) return 1;
    std::printf("=== ALL 4/4 LANVID SENDER TEST SUITES PASSED ===\n");
    return 0;
}
