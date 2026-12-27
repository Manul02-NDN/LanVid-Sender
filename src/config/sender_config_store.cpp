#include "config/sender_config_store.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace lvs {

namespace {

void copy_str(char* dst, size_t cap, const std::string& s) noexcept {
    if (!dst || cap == 0u) return;
    std::snprintf(dst, cap, "%s", s.c_str());
}

std::string trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

}  // namespace

std::string resolve_default_sender_config_path() {
#if defined(_WIN32)
    if (const char* appdata = std::getenv("APPDATA"); appdata && *appdata) {
        return std::string(appdata) + "\\LanVid\\lanvid_sender.ini";
    }
    return "lanvid_sender.ini";
#elif defined(__APPLE__)
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::string(home) + "/Library/Application Support/LanVid/lanvid_sender.ini";
    }
    return "lanvid_sender.ini";
#else
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        return std::string(xdg) + "/lanvid/lanvid_sender.ini";
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::string(home) + "/.config/lanvid/lanvid_sender.ini";
    }
    return "lanvid_sender.ini";
#endif
}

bool save_engine_config_file(const std::string& path, const LvsEngineConfig& cfg) {
    if (path.empty() || path == "none") return false;
    std::error_code ec;
    const std::filesystem::path p(path);
    if (p.has_parent_path()) {
        std::filesystem::create_directories(p.parent_path(), ec);
    }
    const std::filesystem::path tmp = p.string() + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f.is_open()) return false;
        f << "bind_nic_ip=" << cfg.bind_nic_ip << "\n";
        f << "secondary_nic_ip=" << cfg.secondary_nic_ip << "\n";
        f << "show_virtual_cameras=" << int(cfg.show_virtual_cameras) << "\n";
        f << "enable_local_preview=" << int(cfg.enable_local_preview) << "\n";
        for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
            const auto& s = cfg.slots[i];
            const std::string pfx = "slot" + std::to_string(i) + "_";
            f << pfx << "enabled=" << int(s.enabled) << "\n";
            f << pfx << "auto_start_tx=" << int(s.auto_start_tx) << "\n";
            f << pfx << "protocol_mode=" << int(s.protocol_mode) << "\n";
            f << pfx << "lvsp_codec=" << int(s.lvsp_codec) << "\n";
            f << pfx << "camera_name=" << s.camera_name << "\n";
            f << pfx << "video_device_id=" << s.video_device_id << "\n";
            f << pfx << "audio_device_id=" << s.audio_device_id << "\n";
            f << pfx << "width=" << s.width << "\n";
            f << pfx << "height=" << s.height << "\n";
            f << pfx << "fps=" << s.fps << "\n";
            f << pfx << "on_air_kbps=" << s.on_air_kbps << "\n";
            f << pfx << "preview_kbps=" << s.preview_kbps << "\n";
            f << pfx << "auto_tally_bitrate=" << int(s.auto_tally_bitrate) << "\n";
            f << pfx << "pipeline_profile=" << int(s.pipeline_profile) << "\n";
            f << pfx << "gimbal_mode=" << int(s.gimbal_mode) << "\n";
            f << pfx << "gpu_device_index=" << s.gpu_device_index << "\n";
            f << pfx << "rotation_deg=" << s.rotation_deg << "\n";
            f << pfx << "mirror_horizontal=" << int(s.mirror_horizontal) << "\n";
            f << pfx << "audio_muted=" << int(s.audio_muted) << "\n";
            f << pfx << "audio_gain_db=" << s.audio_gain_db << "\n";
            f << pfx << "dest_ip=" << s.dest_ip << "\n";
            f << pfx << "dest_port=" << s.dest_port << "\n";
            f << pfx << "preferred_lvsp_port=" << s.preferred_lvsp_port << "\n";
        }
    }
    std::filesystem::rename(tmp, p, ec);
    if (ec) {
        std::filesystem::remove(p, ec);
        ec.clear();
        std::filesystem::rename(tmp, p, ec);
    }
    return !ec;
}

bool load_engine_config_file(const std::string& path, LvsEngineConfig& inout_cfg) {
    if (path.empty() || path == "none") return false;
    std::ifstream f(path);
    if (!f.is_open()) return false;

    std::string line;
    while (std::getline(f, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = trim(line.substr(0, eq));
        const std::string v = trim(line.substr(eq + 1));

        if (k == "bind_nic_ip") copy_str(inout_cfg.bind_nic_ip, sizeof(inout_cfg.bind_nic_ip), v);
        else if (k == "secondary_nic_ip") copy_str(inout_cfg.secondary_nic_ip, sizeof(inout_cfg.secondary_nic_ip), v);
        else if (k == "show_virtual_cameras") inout_cfg.show_virtual_cameras = uint8_t(std::atoi(v.c_str()) != 0);
        else if (k == "enable_local_preview") inout_cfg.enable_local_preview = uint8_t(std::atoi(v.c_str()) != 0);
        else if (k.rfind("slot", 0) == 0) {
            const auto us = k.find('_');
            if (us == std::string::npos || us <= 4) continue;
            const int si = std::atoi(k.substr(4, us - 4).c_str());
            if (si < 0 || si >= LVS_MAX_SLOTS) continue;
            auto& s = inout_cfg.slots[si];
            const std::string sk = k.substr(us + 1);
            if (sk == "enabled") s.enabled = uint8_t(std::atoi(v.c_str()) != 0);
            else if (sk == "auto_start_tx") s.auto_start_tx = uint8_t(std::atoi(v.c_str()) != 0);
            else if (sk == "protocol_mode") s.protocol_mode = uint8_t(std::clamp(std::atoi(v.c_str()), 0, 1));
            else if (sk == "lvsp_codec") s.lvsp_codec = uint8_t(std::clamp(std::atoi(v.c_str()), 0, 2));
            else if (sk == "camera_name") copy_str(s.camera_name, sizeof(s.camera_name), v);
            else if (sk == "video_device_id") copy_str(s.video_device_id, sizeof(s.video_device_id), v);
            else if (sk == "audio_device_id") copy_str(s.audio_device_id, sizeof(s.audio_device_id), v);
            else if (sk == "width") s.width = std::clamp(std::atoi(v.c_str()), 160, 3840);
            else if (sk == "height") s.height = std::clamp(std::atoi(v.c_str()), 90, 2160);
            else if (sk == "fps") s.fps = std::clamp(std::atoi(v.c_str()), 10, 120);
            else if (sk == "on_air_kbps") s.on_air_kbps = uint32_t(std::clamp(std::atoi(v.c_str()), 2000, 100000));
            else if (sk == "preview_kbps") s.preview_kbps = uint32_t(std::clamp(std::atoi(v.c_str()), 1500, 50000));
            else if (sk == "auto_tally_bitrate") s.auto_tally_bitrate = uint8_t(std::atoi(v.c_str()) != 0);
            else if (sk == "pipeline_profile") s.pipeline_profile = uint8_t(std::atoi(v.c_str()) != 0);
            else if (sk == "gimbal_mode") s.gimbal_mode = uint8_t(std::atoi(v.c_str()) != 0);
            else if (sk == "gpu_device_index") s.gpu_device_index = std::clamp(std::atoi(v.c_str()), -1, 15);
            else if (sk == "rotation_deg") s.rotation_deg = std::atoi(v.c_str());
            else if (sk == "mirror_horizontal") s.mirror_horizontal = uint8_t(std::atoi(v.c_str()) != 0);
            else if (sk == "audio_muted") s.audio_muted = uint8_t(std::atoi(v.c_str()) != 0);
            else if (sk == "audio_gain_db") s.audio_gain_db = std::clamp(static_cast<float>(std::atof(v.c_str())), -36.0f, 24.0f);
            else if (sk == "dest_ip") copy_str(s.dest_ip, sizeof(s.dest_ip), v);
            else if (sk == "dest_port") s.dest_port = uint16_t(std::clamp(std::atoi(v.c_str()), 1, 65535));
            else if (sk == "preferred_lvsp_port") s.preferred_lvsp_port = uint16_t(std::clamp(std::atoi(v.c_str()), 1024, 65535));
        }
    }
    return true;
}

}  // namespace lvs
