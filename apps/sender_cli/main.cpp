#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "lanvid_sender/sender_engine.hpp"

int main(int argc, char** argv) {
    bool list_cams  = false;
    bool list_audio = false;
    bool list_gpus  = false;
    int  synth_cams = 0;
    int  run_sec    = 5;
    std::string dest_ip = "127.0.0.1";
    uint16_t dest_port  = 5006;
    int proto_mode      = LVS_PROTO_ULLC_AUTO;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--list-cameras") list_cams = true;
        else if (a == "--list-audio") list_audio = true;
        else if (a == "--list-gpus") list_gpus = true;
        else if (a == "--list-devices" || a == "--list") { list_cams = list_audio = list_gpus = true; }
        else if (a == "--test-slots" && i + 1 < argc) synth_cams = std::clamp(std::atoi(argv[++i]), 1, LVS_MAX_SLOTS);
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

    if (synth_cams <= 0) synth_cams = 1;

    lvs::SenderEngine eng;
    auto cfg = lvs::SenderEngine::default_config();
    std::snprintf(cfg.config_path, sizeof(cfg.config_path), "none");
    cfg.enable_local_preview = 0;
    for (int i = 0; i < synth_cams; ++i) {
        auto& s         = cfg.slots[i];
        s.enabled       = 1;
        s.auto_start_tx = 1;
        s.protocol_mode = static_cast<uint8_t>(proto_mode);
        s.width         = 1280;
        s.height        = 720;
        s.fps           = 30;
        std::snprintf(s.video_device_id, sizeof(s.video_device_id), "synthetic:smpte_bars");
        std::snprintf(s.audio_device_id, sizeof(s.audio_device_id), "synthetic:tone");
        std::snprintf(s.dest_ip, sizeof(s.dest_ip), "%s", dest_ip.c_str());
        s.dest_port = dest_port;
    }

    if (eng.start(cfg) != LVS_OK) {
        std::fprintf(stderr, "Failed to start LanVid Sender Engine\n");
        return 1;
    }

    for (int sec = 0; sec < run_sec; ++sec) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const auto tel = eng.telemetry();
        std::printf("[%ds] active=%d streaming=%d total=%.2f Mbps frames=%llu pkts=%llu LAN=%s GPU=%s(%d)\n",
                    sec + 1, tel.active_slots, tel.streaming_slots, tel.total_bitrate_mbps,
                    static_cast<unsigned long long>(tel.total_frames_encoded),
                    static_cast<unsigned long long>(tel.total_packets_sent),
                    tel.local_lan_ip, tel.primary_gpu_name, tel.gpu_count);
    }
    eng.stop();
    return 0;
}
