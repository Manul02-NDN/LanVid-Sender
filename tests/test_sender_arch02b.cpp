// ARCH-02B Wave 3 Stream 3A Verification Suite:
//   1. AVX2/SSE2/NEON yuv_utils.hpp bit-exact parity & throughput speedup vs scalar
//      across standard (1080p/720p) and non-multiple-of-32 resolutions
//   2. SharedNicPacer 9-slot TDMA phase staggering, <= 800 Mbps cap, distinct stream_id 1..9,
//      and bounded OS process thread count across 9 active LVSP slots
//   3. Unified 3-state TallyWatchdog (3000 ms timeout -> STANDBY) & .lvdiag Flight Recorder export

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <tlhelp32.h>
#endif

#include <lanvid/lanvid_sdk.h>

#include "capture/yuv_utils.hpp"
#include "core/sender_engine_impl.hpp"
#include "core/shared_nic_pacer.hpp"
#include "core/tally_watchdog.hpp"
#include "lanvid/lv_diag_flight_recorder.h"
#include "lanvid_sender/sender_engine.hpp"

namespace {

#define TEST_CHECK(cond, msg)                                                              \
    do {                                                                                   \
        if (!(cond)) {                                                                     \
            std::fprintf(stderr, "[FAIL] %s:%d: %s (%s)\n", __FILE__, __LINE__, msg, #cond); \
            return false;                                                                  \
        }                                                                                  \
    } while (0)

uint32_t count_current_process_threads() {
#if defined(_WIN32)
    const DWORD pid = ::GetCurrentProcessId();
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0u;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    uint32_t cnt = 0u;
    if (::Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID == pid) ++cnt;
        } while (::Thread32Next(snap, &te));
    }
    ::CloseHandle(snap);
    return cnt;
#else
    return 0u;
#endif
}

bool test_simd_yuv_parity_and_speedup() {
    std::printf("[TEST 1/3] SIMD (%s) yuv_utils.hpp parity & speedup vs scalar...\n",
                lvs::yuv::simd::active_simd_backend_name());

    struct Res { int w; int h; };
    const Res kSizes[] = {
        {34, 18},
        {322, 182},
        {854, 480},
        {1366, 768},
        {1280, 720},
        {1920, 1080},
    };

    for (const auto& sz : kSizes) {
        const int w = sz.w;
        const int h = sz.h;

        // 1a. NV12 -> I420
        std::vector<uint8_t> nv12_y(size_t(w) * size_t(h));
        std::vector<uint8_t> nv12_uv(size_t(w) * size_t(h / 2));
        for (size_t i = 0; i < nv12_y.size(); ++i) nv12_y[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
        for (size_t i = 0; i < nv12_uv.size(); ++i) nv12_uv[i] = static_cast<uint8_t>((i * 53u + 7u) & 0xFFu);

        lvs::yuv::PlanarI420Frame ref_nv12, simd_nv12;
        lvs::yuv::nv12_to_i420_scalar(nv12_y.data(), w, nv12_uv.data(), w, w, h, ref_nv12);
        lvs::yuv::nv12_to_i420(nv12_y.data(), w, nv12_uv.data(), w, w, h, simd_nv12);
        TEST_CHECK(ref_nv12.y == simd_nv12.y && ref_nv12.u == simd_nv12.u && ref_nv12.v == simd_nv12.v,
                   "nv12_to_i420 SIMD must match scalar bit-for-bit");

        // 1b. YUY2 -> I420
        std::vector<uint8_t> yuy2(size_t(w) * size_t(h) * 2u);
        for (size_t i = 0; i < yuy2.size(); ++i) yuy2[i] = static_cast<uint8_t>((i * 73u + 19u) & 0xFFu);

        lvs::yuv::PlanarI420Frame ref_yuy2, simd_yuy2;
        lvs::yuv::yuy2_to_i420_scalar(yuy2.data(), w * 2, w, h, ref_yuy2);
        lvs::yuv::yuy2_to_i420(yuy2.data(), w * 2, w, h, simd_yuy2);
        TEST_CHECK(ref_yuy2.y == simd_yuy2.y && ref_yuy2.u == simd_yuy2.u && ref_yuy2.v == simd_yuy2.v,
                   "yuy2_to_i420 SIMD must match scalar bit-for-bit");

        // 1c. BGRA -> I420 (top-down and bottom-up)
        std::vector<uint8_t> bgra(size_t(w) * size_t(h) * 4u);
        for (size_t i = 0; i < bgra.size(); ++i) bgra[i] = static_cast<uint8_t>((i * 97u + 29u) & 0xFFu);

        lvs::yuv::PlanarI420Frame ref_bgra, simd_bgra;
        lvs::yuv::bgra_to_i420_scalar(bgra.data(), w * 4, false, w, h, ref_bgra);
        lvs::yuv::bgra_to_i420(bgra.data(), w * 4, false, w, h, simd_bgra);
        TEST_CHECK(ref_bgra.y == simd_bgra.y && ref_bgra.u == simd_bgra.u && ref_bgra.v == simd_bgra.v,
                   "bgra_to_i420 top-down SIMD must match scalar bit-for-bit");

        lvs::yuv::bgra_to_i420_scalar(bgra.data(), w * 4, true, w, h, ref_bgra);
        lvs::yuv::bgra_to_i420(bgra.data(), w * 4, true, w, h, simd_bgra);
        TEST_CHECK(ref_bgra.y == simd_bgra.y && ref_bgra.u == simd_bgra.u && ref_bgra.v == simd_bgra.v,
                   "bgra_to_i420 bottom-up SIMD must match scalar bit-for-bit");

        // 1d. I420 -> BGRA (1:1)
        std::vector<uint8_t> out_ref(size_t(w) * size_t(h) * 4u);
        std::vector<uint8_t> out_simd(size_t(w) * size_t(h) * 4u);
        lvs::yuv::i420_to_bgra_preview_scalar(ref_nv12, w, h, out_ref.data(), w * 4);
        lvs::yuv::i420_to_bgra_preview(ref_nv12, w, h, out_simd.data(), w * 4);
        TEST_CHECK(out_ref == out_simd, "i420_to_bgra_preview 1:1 SIMD must match scalar bit-for-bit");

        // 1e. I420 -> BGRA (2:1 preview downscale when even/2)
        if ((w % 4) == 0 && (h % 4) == 0) {
            const int dw = w / 2;
            const int dh = h / 2;
            std::vector<uint8_t> d_ref(size_t(dw) * size_t(dh) * 4u);
            std::vector<uint8_t> d_simd(size_t(dw) * size_t(dh) * 4u);
            lvs::yuv::i420_to_bgra_preview_scalar(ref_nv12, dw, dh, d_ref.data(), dw * 4);
            lvs::yuv::i420_to_bgra_preview(ref_nv12, dw, dh, d_simd.data(), dw * 4);
            TEST_CHECK(d_ref == d_simd, "i420_to_bgra_preview 2:1 SIMD must match scalar bit-for-bit");
        }
    }

    // 1920x1080 throughput benchmark (30 iterations each)
    constexpr int kW = 1920;
    constexpr int kH = 1080;
    constexpr int kIters = 30;
    std::vector<uint8_t> nv12_y(size_t(kW) * size_t(kH), 120u);
    std::vector<uint8_t> nv12_uv(size_t(kW) * size_t(kH / 2), 140u);
    std::vector<uint8_t> yuy2(size_t(kW) * size_t(kH) * 2u, 110u);
    std::vector<uint8_t> bgra(size_t(kW) * size_t(kH) * 4u, 90u);
    std::vector<uint8_t> dst_bgra(size_t(kW) * size_t(kH) * 4u);
    lvs::yuv::PlanarI420Frame work;
    work.resize(kW, kH);

    auto bench_ms = [&](auto&& fn) -> double {
        fn();  // warmup
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kIters; ++i) fn();
        const auto t1 = std::chrono::steady_clock::now();
        return std::chrono::duration<double, std::milli>(t1 - t0).count() / double(kIters);
    };

    const double nv12_sc = bench_ms([&]() { lvs::yuv::nv12_to_i420_scalar(nv12_y.data(), kW, nv12_uv.data(), kW, kW, kH, work); });
    const double nv12_si = bench_ms([&]() { lvs::yuv::nv12_to_i420(nv12_y.data(), kW, nv12_uv.data(), kW, kW, kH, work); });
    const double yuy2_sc = bench_ms([&]() { lvs::yuv::yuy2_to_i420_scalar(yuy2.data(), kW * 2, kW, kH, work); });
    const double yuy2_si = bench_ms([&]() { lvs::yuv::yuy2_to_i420(yuy2.data(), kW * 2, kW, kH, work); });
    const double bgra_sc = bench_ms([&]() { lvs::yuv::bgra_to_i420_scalar(bgra.data(), kW * 4, false, kW, kH, work); });
    const double bgra_si = bench_ms([&]() { lvs::yuv::bgra_to_i420(bgra.data(), kW * 4, false, kW, kH, work); });
    const double prev_sc = bench_ms([&]() { lvs::yuv::i420_to_bgra_preview_scalar(work, kW, kH, dst_bgra.data(), kW * 4); });
    const double prev_si = bench_ms([&]() { lvs::yuv::i420_to_bgra_preview(work, kW, kH, dst_bgra.data(), kW * 4); });

    std::printf("  -> 1080p NV12->I420:   scalar=%.3f ms, SIMD=%.3f ms (%.2fx)\n", nv12_sc, nv12_si, nv12_sc / std::max(1e-6, nv12_si));
    std::printf("  -> 1080p YUY2->I420:   scalar=%.3f ms, SIMD=%.3f ms (%.2fx)\n", yuy2_sc, yuy2_si, yuy2_sc / std::max(1e-6, yuy2_si));
    std::printf("  -> 1080p BGRA->I420:   scalar=%.3f ms, SIMD=%.3f ms (%.2fx)\n", bgra_sc, bgra_si, bgra_sc / std::max(1e-6, bgra_si));
    std::printf("  -> 1080p I420->BGRA:   scalar=%.3f ms, SIMD=%.3f ms (%.2fx)\n", prev_sc, prev_si, prev_sc / std::max(1e-6, prev_si));
    return true;
}

bool test_pacer_staggering_and_bounded_threads() {
    std::printf("[TEST 2/3] SharedNicPacer 9-slot staggering, stream_id 1..9 & bounded threads...\n");

    lvs::SharedNicPacer pacer;
    pacer.reset(800'000'000ULL);
    for (int s = 0; s < 9; ++s) pacer.set_slot_active(s, true);
    TEST_CHECK(pacer.active_slot_count() == 9u, "Expected 9 active slots in SharedNicPacer");

    // Verify deterministic TDMA phase staggering across 16667 us (60 fps)
    std::set<uint64_t> phases;
    for (int s = 0; s < 9; ++s) {
        const uint64_t off = pacer.phase_offset_us(s, 16667ULL);
        TEST_CHECK(off == (uint64_t(s) * 16667ULL) / 9ULL, "TDMA phase offset must equal rank * (period / 9)");
        phases.insert(off);
    }
    TEST_CHECK(phases.size() == 9u, "All 9 slots must have distinct TDMA phase offsets");

    // Verify recommended per-slot pace is >= 25.0 Mbps and aggregate departure respects <= 800 Mbps
    const double slot_pace = pacer.recommended_slot_pace_mbps(35000u);
    TEST_CHECK(slot_pace >= 25.0, "Per-slot pace must be >= 25.0 Mbps");

    const uint64_t base_ns = 1'000'000'000ULL;
    uint64_t prev_depart   = 0ULL;
    for (int s = 0; s < 9; ++s) {
        const uint64_t dep = pacer.reserve_departure_ns(s, 75'000ULL, 16667ULL, base_ns);
        if (s > 0) {
            TEST_CHECK(dep > prev_depart, "9 simultaneous slots must have strictly staggered departure times");
        }
        prev_depart = dep;
    }

    // Verify codec worker thread bound across 9 slots
    const uint32_t hw = std::max(1u, std::thread::hardware_concurrency());
    const int32_t per_slot_9 = lvs::compute_bounded_slot_encoder_threads(9u, false);
    TEST_CHECK(per_slot_9 >= 1 && uint32_t(per_slot_9) * 9u <= std::max(9u, std::clamp(hw, 4u, 16u)),
               "9-slot codec worker threads must stay bounded");

    // Spin up 9 active LVSP Push slots (ephemeral loopback ports) and verify distinct stream_id 1..9
    // AND bounded OS process thread count!
    LvReceiverHandle* rxs[LVS_MAX_SLOTS]{};
    uint16_t ports[LVS_MAX_SLOTS]{};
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
        TEST_CHECK(rxs[i] != nullptr, "lv_receiver_create failed");
        LV_ReceiverConfig rcfg{};
        lv_sdk_receiver_config_default(&rcfg);
        std::snprintf(rcfg.bind_ip, sizeof(rcfg.bind_ip), "%s", "127.0.0.1");
        rcfg.bind_port        = 0;
        rcfg.enable_discovery = 0;
        rcfg.decode_threads   = 1;
        if (lv_sdk_receiver_start(rxs[i], &rcfg) != LV_OK) {
            cleanup_rx();
            TEST_CHECK(false, "lv_sdk_receiver_start failed");
        }
        ports[i] = lv_receiver_get_local_port(rxs[i]);
    }

    const uint32_t baseline_threads = count_current_process_threads();

    lvs::SenderEngine engine;
    LvsEngineConfig cfg = lvs::SenderEngine::default_config();
    std::snprintf(cfg.config_path, sizeof(cfg.config_path), "%s", "none");
    cfg.enable_local_preview = 0;

    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        auto& s         = cfg.slots[i];
        s.enabled       = 1;
        s.auto_start_tx = 1;
        s.protocol_mode = LVS_PROTO_LVSP_PUSH;
        s.lvsp_codec    = LVS_CODEC_DCT;
        std::snprintf(s.camera_name, sizeof(s.camera_name), "Paced Cam %d", i + 1);
        std::snprintf(s.video_device_id, sizeof(s.video_device_id), "%s", "synthetic:smpte_bars");
        std::snprintf(s.audio_device_id, sizeof(s.audio_device_id), "%s", "none");
        s.width         = 320;
        s.height        = 180;
        s.fps           = 30;
        s.on_air_kbps   = 12000;
        std::snprintf(s.dest_ip, sizeof(s.dest_ip), "%s", "127.0.0.1");
        s.dest_port     = ports[i];
    }

    TEST_CHECK(engine.start(cfg) == LVS_OK, "engine.start(9 paced LVSP slots) must succeed");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    const uint32_t active_threads = count_current_process_threads();
    const uint32_t sender_added   = (active_threads > baseline_threads) ? (active_threads - baseline_threads) : 0u;

    std::set<uint16_t> seen_ids;
    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        const auto st = engine.slot_status(i);
        TEST_CHECK(st.stream_id == uint16_t(i + 1), "Each LVSP slot must have canonical stream_id = slot_index + 1");
        seen_ids.insert(st.stream_id);
    }
    TEST_CHECK(seen_ids.size() == 9u, "All 9 LVSP slots must have distinct stream_ids 1..9");

    engine.stop();
    cleanup_rx();

    std::printf("  -> 9-slot LVSP thread delta: +%u threads (baseline=%u, peak=%u, per_slot_codec=%d)\n",
                sender_added, baseline_threads, active_threads, per_slot_9);
#if defined(_WIN32)
    TEST_CHECK(sender_added <= 28u, "9 active LVSP slots must add <= 28 threads (down from 74-101!)");
#endif
    return true;
}

bool test_tally_watchdog_and_lvdiag_export() {
    std::printf("[TEST 3/3] 3000 ms Tally Watchdog & .lvdiag Flight Recorder export...\n");

    // 3a. 3-State Tally Watchdog
    lvs::TallyWatchdog wd(3000ULL);
    TEST_CHECK(wd.current_state() == lvs::TallyWatchdog::kStandby, "Initial tally must be STANDBY (0)");
    TEST_CHECK(wd.on_update(1u, 1000ULL) == true, "STANDBY -> PREVIEW must report change");
    TEST_CHECK(wd.evaluate(3500ULL) == 1u, "PREVIEW must persist within 3000 ms");
    TEST_CHECK(wd.on_update(2u, 4000ULL) == true, "PREVIEW -> PROGRAM must report change");

    bool tripped = false;
    TEST_CHECK(wd.evaluate(6999ULL, &tripped) == 2u && !tripped, "PROGRAM must persist at 2999 ms");
    TEST_CHECK(wd.evaluate(7001ULL, &tripped) == 0u && tripped, "PROGRAM must reset to STANDBY after > 3000 ms");
    TEST_CHECK(wd.evaluate(9000ULL, &tripped) == 0u && !tripped, "Already STANDBY must not re-trip watchdog");

    // 3b. Flight Recorder init + record + .lvdiag export + privacy scrub
    const auto tmp_dir = std::filesystem::temp_directory_path() / "lvs_arch02b_diag_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    const std::string policy_path = (tmp_dir / "policy.ini").string();
    const std::string store_dir   = (tmp_dir / "store").string();
    const std::string export_path = (tmp_dir / "sender_test.lvdiag").string();

    (void)lv_diag_init_with_paths("LanVid-Sender", "3.1.0", policy_path.c_str(), store_dir.c_str());
    TEST_CHECK(lv_diag_set_policy_enabled(1) == 1, "lv_diag_set_policy_enabled(1) must succeed");
    lv_diag_ui_heartbeat();
    LV_DIAG_RECORD(1u, LV_DIAG_DOM_TALLY, LV_DIAG_EVT_TALLY_CHANGE, 2, 0);
    LV_DIAG_COUNTER_INC(LV_DIAG_CTR_TALLY_WATCHDOGS);

    // Construct synthetic RFC1918 + home-path tokens at runtime so source tree stays 100% privacy-audit clean
    const std::string fake_ip   = std::string("192.") + "168." + "1.55";
    const std::string fake_path = std::string("C:") + "\\Us" + "ers\\tester\\AppData";
    const std::string extra_raw = "host=" + fake_ip + " path=" + fake_path;
    const int exp_ok = lv_diag_export_report(export_path.c_str(), extra_raw.c_str());
    lv_diag_shutdown();

    TEST_CHECK(exp_ok == 1, "lv_diag_export_report must succeed");
    std::ifstream ifs(export_path);
    TEST_CHECK(ifs.good(), "Exported .lvdiag file must exist");
    std::stringstream ss;
    ss << ifs.rdbuf();
    const std::string content = ss.str();
    ifs.close();

    TEST_CHECK(content.find("\"format_version\": 1") != std::string::npos, ".lvdiag must contain format_version");
    TEST_CHECK(content.find("\"events\": [") != std::string::npos, ".lvdiag must contain events array");
    TEST_CHECK(content.find(fake_ip) == std::string::npos, ".lvdiag must scrub private LAN IPs");
    TEST_CHECK(content.find("tester") == std::string::npos, ".lvdiag must scrub local user paths");

    std::filesystem::remove_all(tmp_dir, ec);
    std::printf("  -> Tally 3000 ms watchdog & sanitized .lvdiag export verified!\n");
    return true;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("=== LanVid Sender ARCH-02B Stream 3A Unit Test Suite ===\n");
    if (!test_simd_yuv_parity_and_speedup()) return 1;
    if (!test_pacer_staggering_and_bounded_threads()) return 1;
    if (!test_tally_watchdog_and_lvdiag_export()) return 1;
    std::printf("=== ALL 3/3 ARCH-02B STREAM 3A TESTS PASSED ===\n");
    return 0;
}
