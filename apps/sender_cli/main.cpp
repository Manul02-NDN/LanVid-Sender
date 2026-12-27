#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif

#include "lanvid_sender/sender_engine.hpp"

namespace {

std::string to_lower_ascii(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

double query_working_set_mb() noexcept {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc{};
    if (::K32GetProcessMemoryInfo(::GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }
#endif
    return 0.0;
}

}  // namespace

int main(int argc, char** argv) {
    bool list_cams  = false;
    bool list_audio = false;
    bool list_gpus  = false;
    int  synth_cams = 0;
    int  run_sec    = 5;
    std::string dest_ip = "127.0.0.1";
    uint16_t dest_port  = 5006;
    int proto_mode      = LVS_PROTO_ULLC_AUTO;
    std::string camera_arg;
    int req_width       = 1920;
    int req_height      = 1080;
    int req_fps         = 30;
    uint32_t req_kbps   = 12000u;
    int req_codec       = LVS_CODEC_DCT;
    bool codec_set      = false;
    bool no_audio       = false;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--list-cameras") list_cams = true;
        else if (a == "--list-audio") list_audio = true;
        else if (a == "--list-gpus") list_gpus = true;
        else if (a == "--list-devices" || a == "--list") { list_cams = list_audio = list_gpus = true; }
        else if (a == "--test-slots" && i + 1 < argc) synth_cams = std::clamp(std::atoi(argv[++i]), 1, LVS_MAX_SLOTS);
        else if (a == "--camera" && i + 1 < argc) camera_arg = argv[++i];
        else if (a == "--width" && i + 1 < argc) req_width = std::clamp(std::atoi(argv[++i]), 320, 3840);
        else if (a == "--height" && i + 1 < argc) req_height = std::clamp(std::atoi(argv[++i]), 240, 2160);
        else if (a == "--fps" && i + 1 < argc) req_fps = std::clamp(std::atoi(argv[++i]), 10, 120);
        else if (a == "--bitrate-kbps" && i + 1 < argc) req_kbps = static_cast<uint32_t>(std::clamp(std::atoi(argv[++i]), 1000, 100000));
        else if (a == "--codec" && i + 1 < argc) {
            const std::string c = to_lower_ascii(argv[++i]);
            codec_set = true;
            if (c == "h265" || c == "hevc") req_codec = LVS_CODEC_H265;
            else if (c == "h264" || c == "avc") req_codec = LVS_CODEC_H264;
            else req_codec = LVS_CODEC_DCT;
        }
        else if (a == "--no-audio") no_audio = true;
        else if (a == "--seconds" && i + 1 < argc) run_sec = std::max(1, std::atoi(argv[++i]));
        else if (a == "--dest-ip" && i + 1 < argc) dest_ip = argv[++i];
        else if (a == "--dest-port" && i + 1 < argc) dest_port = static_cast<uint16_t>(std::atoi(argv[++i]));
        else if (a == "--lvsp") proto_mode = LVS_PROTO_LVSP_PUSH;
        else if (a == "--ullc") proto_mode = LVS_PROTO_ULLC_AUTO;
        else if (a == "--help" || a == "-h") {
            std::printf("LanVid Sender CLI v%d.%d.%d (9-Camera Physical Transmitter)\n"
                        "  --list-cameras          List physical cameras & capture cards\n"
                        "  --list-audio            List audio capture endpoints\n"
                        "  --list-gpus             List Vulkan 1.1 GPUs for ULLC-HE TX\n"
                        "  --camera <idx|name|id>  Transmit real physical UVC/HDMI camera (e.g. ezcap)\n"
                        "  --width <px>            Capture/TX width (default 1920 for --camera, 1280 for --test-slots)\n"
                        "  --height <px>           Capture/TX height (default 1080 for --camera, 720 for --test-slots)\n"
                        "  --fps <fps>             Capture/TX FPS (default 30)\n"
                        "  --bitrate-kbps <kbps>   Target bitrate in kbps (default 12000)\n"
                        "  --codec <dct|h264|h265> LVSP codec (auto-falls back to DCT on low-spec/no-MFT)\n"
                        "  --no-audio              Disable audio capture on physical camera slot\n"
                        "  --test-slots <1..9>     Transmit N synthetic SMPTE Color Bars slots\n"
                        "  --ullc | --lvsp         Select ULLC-HE Auto-Discovery or LVSP Push\n"
                        "  --dest-ip <ip>          Destination IP for LVSP Push (default 127.0.0.1)\n"
                        "  --dest-port <port>      Destination UDP port for LVSP Push (default 5006)\n"
                        "  --seconds <sec>         Duration to run (default 5)\n",
                        LVS_VERSION_MAJOR, LVS_VERSION_MINOR, LVS_VERSION_PATCH);
            return 0;
        }
    }

    if (list_cams) {
        const auto cams = lvs::SenderEngine::enumerate_cameras(false);
        std::printf("Physical Cameras (%zu):\n", cams.size());
        for (size_t i = 0; i < cams.size(); ++i) {
            std::printf("  [%zu] %s | id=%s | synth=%u optics=%u modes=%u\n",
                        i, cams[i].friendly_name, cams[i].device_id,
                        unsigned(cams[i].is_synthetic), unsigned(cams[i].supports_optics),
                        unsigned(cams[i].mode_count));
        }
    }
    if (list_audio) {
        const auto aud = lvs::SenderEngine::enumerate_audio_inputs();
        std::printf("Audio Inputs (%zu):\n", aud.size());
        for (size_t i = 0; i < aud.size(); ++i) {
            std::printf("  [%zu] %s | id=%s\n", i, aud[i].friendly_name, aud[i].device_id);
        }
    }
    if (list_gpus) {
        const auto gpus = lvs::SenderEngine::enumerate_gpus();
        std::printf("Vulkan ULLC-HE GPUs (%zu):\n", gpus.size());
        for (const auto& g : gpus) {
            std::printf("  [GPU %d] %s\n", g.index, g.name);
        }
    }
    if (list_cams || list_audio || list_gpus) return 0;

    lvs::SenderEngine eng;
    auto cfg = lvs::SenderEngine::default_config();
    std::snprintf(cfg.config_path, sizeof(cfg.config_path), "none");
    cfg.enable_local_preview = 0;

    if (!camera_arg.empty()) {
        const auto cams = lvs::SenderEngine::enumerate_cameras(false);
        int matched = -1;
        char* endp = nullptr;
        const long idx_val = std::strtol(camera_arg.c_str(), &endp, 10);
        if (endp && *endp == '\0' && idx_val >= 0 && static_cast<size_t>(idx_val) < cams.size()) {
            matched = static_cast<int>(idx_val);
        } else {
            const std::string needle = to_lower_ascii(camera_arg);
            for (size_t i = 0; i < cams.size(); ++i) {
                const std::string fn = to_lower_ascii(cams[i].friendly_name);
                const std::string id = to_lower_ascii(cams[i].device_id);
                if (fn.find(needle) != std::string::npos || id.find(needle) != std::string::npos) {
                    matched = static_cast<int>(i);
                    break;
                }
            }
        }
        if (matched < 0) {
            std::fprintf(stderr, "No physical camera matching '%s' (found %zu cameras)\n",
                         camera_arg.c_str(), cams.size());
            return 2;
        }
        auto& s         = cfg.slots[0];
        s.enabled       = 1;
        s.auto_start_tx = 1;
        s.protocol_mode = static_cast<uint8_t>(proto_mode);
        s.width         = req_width;
        s.height        = req_height;
        s.fps           = req_fps;
        s.on_air_kbps   = req_kbps;
        if (codec_set) s.lvsp_codec = static_cast<uint8_t>(req_codec);
        std::snprintf(s.video_device_id, sizeof(s.video_device_id), "%s", cams[matched].device_id);
        std::snprintf(s.camera_name, sizeof(s.camera_name), "%s", cams[matched].friendly_name);
        if (no_audio) {
            std::snprintf(s.audio_device_id, sizeof(s.audio_device_id), "none");
        }
        std::snprintf(s.dest_ip, sizeof(s.dest_ip), "%s", dest_ip.c_str());
        s.dest_port = dest_port;
        std::printf("[CLI] Selected camera [%d] '%s' (%dx%d@%dfps) -> %s:%u (proto=%s)\n",
                    matched, cams[matched].friendly_name, s.width, s.height, s.fps,
                    dest_ip.c_str(), unsigned(dest_port),
                    proto_mode == LVS_PROTO_LVSP_PUSH ? "LVSP" : "ULLC");
    } else {
        if (synth_cams <= 0) synth_cams = 1;
        for (int i = 0; i < synth_cams; ++i) {
            auto& s         = cfg.slots[i];
            s.enabled       = 1;
            s.auto_start_tx = 1;
            s.protocol_mode = static_cast<uint8_t>(proto_mode);
            s.width         = 1280;
            s.height        = 720;
            s.fps           = 30;
            if (codec_set) s.lvsp_codec = static_cast<uint8_t>(req_codec);
            std::snprintf(s.video_device_id, sizeof(s.video_device_id), "synthetic:smpte_bars");
            std::snprintf(s.audio_device_id, sizeof(s.audio_device_id), "synthetic:tone");
            std::snprintf(s.dest_ip, sizeof(s.dest_ip), "%s", dest_ip.c_str());
            s.dest_port = dest_port;
        }
    }

    if (eng.start(cfg) != LVS_OK) {
        std::fprintf(stderr, "Failed to start LanVid Sender Engine\n");
        return 1;
    }

    for (int sec = 0; sec < run_sec; ++sec) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const auto tel = eng.telemetry();
        const auto st0 = eng.slot_status(0);
        std::printf("[%ds] active=%d streaming=%d fps=%.1f total=%.2f Mbps frames=%llu pkts=%llu fmt=%s tally=%u ws=%.1fMB LAN=%s GPU=%s(%d)\n",
                    sec + 1, tel.active_slots, tel.streaming_slots,
                    double(st0.capture_fps), tel.total_bitrate_mbps,
                    static_cast<unsigned long long>(tel.total_frames_encoded),
                    static_cast<unsigned long long>(tel.total_packets_sent),
                    st0.capture_format, unsigned(st0.tally_state),
                    query_working_set_mb(),
                    tel.local_lan_ip, tel.primary_gpu_name, tel.gpu_count);
    }
    eng.stop();
    return 0;
}
