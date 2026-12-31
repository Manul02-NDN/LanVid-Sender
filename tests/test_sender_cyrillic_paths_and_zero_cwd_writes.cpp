#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>

#include <lanvid/fs_utf8.hpp>
#include "config/sender_config_store.hpp"
#include "lanvid_sender/sender_engine.hpp"

static bool check(bool cond, const char* msg) {
    if (!cond) { std::cerr << "FAIL: " << msg << "\n"; return false; }
    return true;
}

int main() {
    namespace fs = std::filesystem;
    std::error_code ec;

    const fs::path base = fs::temp_directory_path(ec) / lanvid::fs::utf8_to_path("Тест_Утиліти_ЇЄҐ") /
                          lanvid::fs::utf8_to_path("Прямий_Ефір_Ґанок");
    fs::remove_all(base.parent_path(), ec);
    fs::create_directories(base, ec);
    if (!check(!ec && fs::exists(base, ec), "Created deep Cyrillic folder")) return 1;

    const std::string preset_utf8 = lanvid::fs::path_to_utf8(base / lanvid::fs::utf8_to_path("Трансляція_ЇЄҐ.lvsend"));
    LvsEngineConfig cfg{};
    cfg.slots[0] = lvs::SenderEngine::default_slot_config(0);
    cfg.slots[0].enabled = 1u;
    std::snprintf(cfg.slots[0].camera_name, sizeof(cfg.slots[0].camera_name), "%s", "Камера_Ведучий_ЇЄҐ");
    cfg.slots[0].dest_port = 5155;

    if (!check(lvs::save_engine_config_file(preset_utf8, cfg), "save_engine_config_file Cyrillic .lvsend")) return 1;
    LvsEngineConfig loaded{};
    if (!check(lvs::load_engine_config_file(preset_utf8, loaded), "load_engine_config_file Cyrillic .lvsend")) return 1;
    if (!check(loaded.slots[0].enabled == 1u && loaded.slots[0].dest_port == 5155 &&
                   std::strcmp(loaded.slots[0].camera_name, "Камера_Ведучий_ЇЄҐ") == 0,
               "Sender preset roundtrip preserved Cyrillic camera_name and port")) return 1;

    // BUG_13 Regression: Reject 0-byte, unrecognized truncated text, and 4 KB binary NUL garbage .lvsend without mutating inout_cfg
    const std::string empty_lvsend = lanvid::fs::path_to_utf8(base / lanvid::fs::utf8_to_path("Порожній_0Б_ЇЄҐ.lvsend"));
    const std::string trunc_lvsend = lanvid::fs::path_to_utf8(base / lanvid::fs::utf8_to_path("Обрізаний_ЇЄҐ.lvsend"));
    const std::string bin_lvsend   = lanvid::fs::path_to_utf8(base / lanvid::fs::utf8_to_path("Сміття_4КБ_ЇЄҐ.lvsend"));
    {
        std::ofstream f0 = lanvid::fs::open_ofstream_utf8(empty_lvsend, std::ios::binary | std::ios::trunc);
    }
    {
        std::ofstream f1 = lanvid::fs::open_ofstream_utf8(trunc_lvsend, std::ios::binary | std::ios::trunc);
        f1 << "{\"version\":999,\"corrupt\":\"Їєґ_no_valid_keys\"";
    }
    {
        std::ofstream f2 = lanvid::fs::open_ofstream_utf8(bin_lvsend, std::ios::binary | std::ios::trunc);
        char garbage[256]{};
        for (int i = 0; i < 256; ++i) garbage[i] = static_cast<char>((i * 73 + 19) & 0xFF);
        garbage[17] = '\0';
        f2.write(garbage, sizeof(garbage));
    }
    LvsEngineConfig untouched = loaded;
    if (!check(!lvs::load_engine_config_file(empty_lvsend, untouched), "Reject 0-byte .lvsend")) return 1;
    if (!check(!lvs::load_engine_config_file(trunc_lvsend, untouched), "Reject unrecognized truncated .lvsend")) return 1;
    if (!check(!lvs::load_engine_config_file(bin_lvsend, untouched), "Reject binary NUL garbage .lvsend")) return 1;
    if (!check(untouched.slots[0].dest_port == 5155 &&
                   std::strcmp(untouched.slots[0].camera_name, "Камера_Ведучий_ЇЄҐ") == 0,
               "Failed corrupt .lvsend loads must not mutate existing LvsEngineConfig")) return 1;

    // Verify default config path points to LocalAppData\LanVid\LanVidSender\ and zero files created in CWD
    const fs::path ro_cwd = fs::temp_directory_path(ec) / "lanvid_sender_ro_cwd_test";
    fs::remove_all(ro_cwd, ec);
    fs::create_directories(ro_cwd, ec);
    const fs::path prev_cwd = fs::current_path(ec);
    fs::current_path(ro_cwd, ec);

    const std::string def_path = lvs::resolve_default_sender_config_path();
    if (!check(def_path.find("LanVidSender") != std::string::npos, "default config uses LanVidSender")) return 1;
    if (!check(def_path.find("lanvid_sender_ro_cwd_test") == std::string::npos, "default config not in CWD")) return 1;

    int cwd_files = 0;
    for (const auto& entry : fs::directory_iterator(ro_cwd, ec)) { (void)entry; ++cwd_files; }
    fs::current_path(prev_cwd, ec);
    fs::remove_all(ro_cwd, ec);
    fs::remove_all(base.parent_path(), ec);
    if (!check(cwd_files == 0, "Zero files written in read-only CWD")) return 1;

    std::cout << "PASS: test_sender_cyrillic_paths_and_zero_cwd_writes\n";
    return 0;
}
