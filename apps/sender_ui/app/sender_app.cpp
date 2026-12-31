#include "app/sender_app.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

#include <filesystem>

#include <lanvid/fs_utf8.hpp>
#include <lanvid/native_dialogs.hpp>
#include "config/sender_config_store.hpp"
#include "lanvid/lv_diag_flight_recorder.h"
#if defined(_WIN32)
#include <shellapi.h>
#ifdef small
#undef small
#endif
#endif

namespace lvs::ui {

namespace {

void copy_cstr(char* dst, size_t cap, const char* src) noexcept {
    if (!dst || cap == 0u) return;
    std::snprintf(dst, cap, "%s", src ? src : "");
}

bool is_saved_virtual_camera_entry(const char* friendly_name, const char* device_id) {
    auto lower = [](const char* s) {
        std::string out = s ? s : "";
        for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return out;
    };
    const std::string nl = lower(friendly_name);
    const std::string dl = lower(device_id);
    if (dl.rfind("synthetic:", 0) == 0) return false;
    return nl.find("lanvid cam ") != std::string::npos ||
           nl.find("lanvid program") != std::string::npos ||
           nl.find("lanvid virtual") != std::string::npos ||
           nl.find("ndi webcam") != std::string::npos ||
           nl.find("ndi video") != std::string::npos ||
           nl.find("virtual") != std::string::npos ||
           nl.find("vcam") != std::string::npos ||
           nl.find("obs-camera") != std::string::npos ||
           dl.find("root#media#") != std::string::npos ||
           dl.find("lanvid:vcam:") != std::string::npos ||
           dl.find("b4c8e310-7a2d-4f91-9e52-3d6a1c8f4b") != std::string::npos ||
           dl.find("sw\\{860bb310-5d01-11d0-bd3b-00a0c911ce86}") != std::string::npos;
}

ImVec2 fit_16_9_rect(ImVec2 avail, ImVec2* out_offset) noexcept {
    if (avail.x <= 4.0f || avail.y <= 4.0f) {
        if (out_offset) *out_offset = ImVec2(0, 0);
        return avail;
    }
    float w = avail.x;
    float h = w * (9.0f / 16.0f);
    if (h > avail.y) {
        h = avail.y;
        w = h * (16.0f / 9.0f);
    }
    if (out_offset) {
        *out_offset = ImVec2((avail.x - w) * 0.5f, (avail.y - h) * 0.5f);
    }
    return ImVec2(w, h);
}

}  // namespace

bool SenderApp::init(SDL_Window* win, SDL_Renderer* renderer, const LaunchOptions& opts) {
    window_      = win;
    renderer_    = renderer;
    theme_       = opts.theme;
    lang_        = opts.lang;
    ephemeral_   = opts.ephemeral_cfg || opts.demo_9cam;
    theme_dirty_ = true;

    cfg_ = lvs::SenderEngine::default_config();
    if (ephemeral_) {
        copy_cstr(cfg_.config_path, sizeof(cfg_.config_path), "none");
    }

    bool loaded_existing = false;
    if (!ephemeral_) {
        loaded_existing = (lvs_load_config("", &cfg_) == LVS_OK);
    }

    bool sanitized = false;
    if (opts.demo_9cam) {
        for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
            auto& s         = cfg_.slots[i];
            s.enabled       = 1u;
            s.auto_start_tx = 1u;
            s.protocol_mode = LVS_PROTO_ULLC_AUTO;
            s.width         = 1280;
            s.height        = 720;
            s.fps           = 30;
            copy_cstr(s.video_device_id, sizeof(s.video_device_id), "synthetic:smpte_bars");
            copy_cstr(s.audio_device_id, sizeof(s.audio_device_id), "synthetic:tone");
            std::snprintf(s.camera_name, sizeof(s.camera_name), "Demo Cam %d", i + 1);
        }
    } else if (loaded_existing && cfg_.show_virtual_cameras == 0u) {
        // Sanitize stale pre-v3.3 auto-populated virtual cameras (e.g. NDI Webcam Video 2/3/4) from saved .ini
        for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
            auto& s = cfg_.slots[i];
            if (s.video_device_id[0] != '\0' &&
                is_saved_virtual_camera_entry(s.camera_name, s.video_device_id)) {
                s = lvs::SenderEngine::default_slot_config(i);
                s.enabled = 0u;
                sanitized = true;
            }
        }
    } else if (!loaded_existing) {
        // Zero-config first launch: auto-populate once background hardware enumeration completes
        auto_populate_on_first_hw_.store(true, std::memory_order_release);
    }

    // Launch hardware enumeration & engine start asynchronously so the UI renders immediately without blocking!
    request_hardware_refresh_async();
    engine_starting_.store(true, std::memory_order_release);
    const LvsEngineConfig start_cfg = cfg_;
    const bool save_after           = sanitized && !ephemeral_;
    if (engine_start_thread_.joinable()) engine_start_thread_.join();
    engine_start_thread_ = std::thread([this, start_cfg, save_after]() {
        const bool ok = (engine_.start(start_cfg) == LVS_OK);
        if (ok && save_after) {
            (void)engine_.save_config();
        }
        engine_starting_.store(false, std::memory_order_release);
    });
    return true;
}

void SenderApp::shutdown() {
    if (engine_start_thread_.joinable()) engine_start_thread_.join();
    if (hw_thread_.joinable()) hw_thread_.join();
    if (discovery_thread_.joinable()) discovery_thread_.join();
    if (cfg_save_pending_ && !ephemeral_) {
        (void)engine_.save_config();
        cfg_save_pending_ = false;
    }
    for (auto& t : textures_) t.destroy();
    engine_.stop();
}

#if defined(_WIN32)
void SenderApp::set_d3d11_context(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    d3d_dev_ = dev;
    d3d_ctx_ = ctx;
}
#endif

void SenderApp::init_headless_for_test(const std::vector<LvsPhysicalCameraInfo>& fake_cams) {
    window_             = nullptr;
    renderer_           = nullptr;
    ephemeral_          = true;
    headless_test_mode_ = true;
    theme_              = UiThemeMode::Dark;
    lang_               = UiLang::Uk;
    theme_dirty_        = true;
    tab_                = SenderTab::LiveGrid;
    grid_mode_          = GridViewMode::Grid3x3;
    popup_slot_         = -1;
    pending_open_add_camera_popup_ = false;
    quick_assign_popup_open_       = false;
    cfg_                = lvs::SenderEngine::default_config();
    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        cfg_.slots[i].enabled = 0u;
        cfg_.slots[i].video_device_id[0] = '\0';
        statuses_[size_t(i)] = LvsSlotStatus{};
    }
    hw_cameras_ = fake_cams;
}

bool SenderApp::slot_enabled_for_test(int slot_idx) const noexcept {
    if (slot_idx < 0 || slot_idx >= LVS_MAX_SLOTS) return false;
    return cfg_.slots[slot_idx].enabled != 0u;
}

std::string SenderApp::slot_device_id_for_test(int slot_idx) const {
    if (slot_idx < 0 || slot_idx >= LVS_MAX_SLOTS) return {};
    return std::string(cfg_.slots[slot_idx].video_device_id);
}

void SenderApp::request_hardware_refresh_async() {
    if (headless_test_mode_) return;
    bool expected = false;
    if (!hw_refresh_in_flight_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }
    if (hw_thread_.joinable()) hw_thread_.join();
    const bool show_vcam = (cfg_.show_virtual_cameras != 0u);
    hw_thread_ = std::thread([this, show_vcam]() {
        auto cams  = lvs::SenderEngine::enumerate_cameras(show_vcam);
        auto auds  = lvs::SenderEngine::enumerate_audio_inputs();
        auto gpus  = lvs::SenderEngine::enumerate_gpus();
        LvNetInterfaceInfo nics[16]{};
        const int n = lv_net_list_interfaces(nics, 16);
        std::vector<LvNetInterfaceInfo> nic_vec(nics, nics + std::max(0, n));
        {
            std::lock_guard<std::mutex> lk(async_mu_);
            staged_cameras_ = std::move(cams);
            staged_audio_   = std::move(auds);
            staged_gpus_    = std::move(gpus);
            staged_nics_    = std::move(nic_vec);
        }
        hw_refresh_ready_.store(true, std::memory_order_release);
        hw_refresh_in_flight_.store(false, std::memory_order_release);
    });
}

void SenderApp::request_discovery_scan_async() {
    bool expected = false;
    if (!discovery_in_flight_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }
    if (discovery_thread_.joinable()) discovery_thread_.join();
    discovery_thread_ = std::thread([this]() {
        LV_DiscoveredPeer peers[16]{};
        const int np = lv_discovery_scan_peers(180, 0, peers, 16);
        std::vector<LV_DiscoveredPeer> found(peers, peers + std::max(0, np));
        {
            std::lock_guard<std::mutex> lk(async_mu_);
            staged_receivers_ = std::move(found);
        }
        discovery_ready_.store(true, std::memory_order_release);
        discovery_in_flight_.store(false, std::memory_order_release);
    });
}

void SenderApp::poll_async_results(uint64_t now_ms) {
    if (hw_refresh_ready_.exchange(false, std::memory_order_acq_rel)) {
        std::lock_guard<std::mutex> lk(async_mu_);
        hw_cameras_ = std::move(staged_cameras_);
        hw_audio_   = std::move(staged_audio_);
        hw_gpus_    = std::move(staged_gpus_);
        hw_nics_    = std::move(staged_nics_);
        if (auto_populate_on_first_hw_.exchange(false, std::memory_order_acq_rel)) {
            int slot_cursor = 0;
            for (const auto& cam : hw_cameras_) {
                if (cam.is_synthetic || cam.is_virtual) continue;
                if (slot_cursor >= LVS_MAX_SLOTS) break;
                auto& s         = cfg_.slots[slot_cursor];
                s.enabled       = 1u;
                s.auto_start_tx = 1u;
                copy_cstr(s.video_device_id, sizeof(s.video_device_id), cam.device_id);
                std::snprintf(s.camera_name, sizeof(s.camera_name), "Cam %d - %.48s",
                              slot_cursor + 1, cam.friendly_name);
                engine_.configure_slot(slot_cursor, s);
                ++slot_cursor;
            }
        }
    }
    if (discovery_ready_.exchange(false, std::memory_order_acq_rel)) {
        std::lock_guard<std::mutex> lk(async_mu_);
        discovered_receivers_ = std::move(staged_receivers_);
        char msg[128]{};
        std::snprintf(msg, sizeof(msg),
                      lang_ == UiLang::Uk ? "Знайдено приймачів у LAN: %zu" : "Discovered LAN receivers: %zu",
                      discovered_receivers_.size());
        show_toast(msg, now_ms);
    }
}

void* SenderApp::native_window_hwnd() const noexcept {
#if defined(_WIN32)
    if (window_) {
        return SDL_GetPointerProperty(SDL_GetWindowProperties(window_),
                                      SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    }
#endif
    return nullptr;
}

void SenderApp::update_window_title() const {
    if (!window_) return;
    std::string title = "LanVid Sender";
    if (!active_preset_name_.empty()) title += " — " + active_preset_name_;
    SDL_SetWindowTitle(window_, title.c_str());
}

bool SenderApp::load_preset_from_path(const std::string& utf8_path, uint64_t now_ms) {
    if (utf8_path.empty()) return false;
    LvsEngineConfig next = cfg_;
    if (!lvs::load_engine_config_file(utf8_path, next)) {
        show_toast(lang_ == UiLang::Uk ? "Не вдалося відкрити профіль трансляції" : "Failed to open preset", now_ms, true);
        return false;
    }
    cfg_ = next;
    for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
        engine_.configure_slot(i, cfg_.slots[i]);
        textures_[size_t(i)].clear();
    }
    active_preset_path_ = utf8_path;
    active_preset_name_ = lanvid::fs::path_to_utf8(lanvid::fs::utf8_to_path(utf8_path).filename());
    update_window_title();
    if (!ephemeral_) (void)engine_.save_config();
    show_toast((lang_ == UiLang::Uk ? "Профіль завантажено: " : "Preset loaded: ") + active_preset_name_, now_ms);
    return true;
}

void SenderApp::open_preset_dialog(uint64_t now_ms) {
    const auto dir = lanvid::fs::user_documents_dir("LanVid Sender/Presets");
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::string chosen = lanvid::fs::native_open_file_dialog(
        native_window_hwnd(),
        lang_ == UiLang::Uk ? "Відкрити профіль трансляції (.lvsend)" : "Open Sender Preset (.lvsend)",
        lanvid::fs::path_to_utf8(dir),
        { { "LanVid Sender Preset (*.lvsend;*.json;*.ini)", "*.lvsend;*.json;*.ini" } },
        "lvsend");
    if (ImGui::GetCurrentContext()) { ImGui::GetIO().AddMouseButtonEvent(0, false); ImGui::GetIO().AddMouseButtonEvent(1, false); }
    if (!chosen.empty()) load_preset_from_path(chosen, now_ms);
}

void SenderApp::save_preset_dialog(uint64_t now_ms, bool force_save_as) {
    std::string out_path = active_preset_path_;
    if (force_save_as || out_path.empty()) {
        const auto dir = lanvid::fs::user_documents_dir("LanVid Sender/Presets");
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        const std::string def_name = active_preset_name_.empty() ? "Studio_TX.lvsend" : active_preset_name_;
        out_path = lanvid::fs::native_save_file_dialog(
            native_window_hwnd(),
            lang_ == UiLang::Uk ? "Зберегти профіль трансляції як…" : "Save Sender Preset As…",
            lanvid::fs::path_to_utf8(dir),
            def_name,
            { { "LanVid Sender Preset (*.lvsend)", "*.lvsend" }, { "JSON (*.json)", "*.json" } },
            "lvsend");
        if (ImGui::GetCurrentContext()) { ImGui::GetIO().AddMouseButtonEvent(0, false); ImGui::GetIO().AddMouseButtonEvent(1, false); }
        if (out_path.empty()) return;
    }
    if (lvs::save_engine_config_file(out_path, cfg_)) {
        active_preset_path_ = out_path;
        active_preset_name_ = lanvid::fs::path_to_utf8(lanvid::fs::utf8_to_path(out_path).filename());
        update_window_title();
        show_toast((lang_ == UiLang::Uk ? "Профіль збережено: " : "Preset saved: ") + active_preset_name_, now_ms);
    } else {
        show_toast(lang_ == UiLang::Uk ? "Помилка збереження профілю" : "Failed to save preset", now_ms, true);
    }
}

void SenderApp::open_presets_folder(uint64_t now_ms) {
    const auto dir = lanvid::fs::user_documents_dir("LanVid Sender/Presets");
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
#if defined(_WIN32)
    const std::wstring wdir = lanvid::fs::utf8_to_wide(lanvid::fs::path_to_utf8(dir));
    ::ShellExecuteW(static_cast<HWND>(native_window_hwnd()), L"open", wdir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    show_toast(lang_ == UiLang::Uk ? "Відкрито папку профілів" : "Opened presets folder", now_ms);
#else
    (void)now_ms;
#endif
}

void SenderApp::export_diagnostics_report(uint64_t now_ms) {
    const auto dir = lanvid::fs::user_documents_dir("LanVid Sender/Diagnostics");
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const unsigned long long ts = static_cast<unsigned long long>(std::time(nullptr));
    char def_name[64]{};
    std::snprintf(def_name, sizeof(def_name), "lanvid_sender_%llu.lvdiag", ts);
    const std::string out_path = lanvid::fs::native_save_file_dialog(
        native_window_hwnd(),
        lang_ == UiLang::Uk ? "Експорт діагностики (.lvdiag)" : "Export Diagnostics (.lvdiag)",
        lanvid::fs::path_to_utf8(dir),
        def_name,
        { { "LanVid Diagnostics (*.lvdiag)", "*.lvdiag" } },
        "lvdiag");
    if (ImGui::GetCurrentContext()) { ImGui::GetIO().AddMouseButtonEvent(0, false); ImGui::GetIO().AddMouseButtonEvent(1, false); }
    if (out_path.empty()) return;

    char extra[256]{};
    std::snprintf(extra, sizeof(extra),
                  "active_slots=%d,streaming=%d,bitrate_mbps=%.2f,gpus=%d",
                  tel_.active_slots, tel_.streaming_slots, tel_.total_bitrate_mbps, tel_.gpu_count);
    if (lv_diag_export_report(out_path.c_str(), extra)) {
        show_toast(lang_ == UiLang::Uk ? "Діагностику збережено (.lvdiag)" : "Diagnostics exported (.lvdiag)",
                   now_ms, false);
    } else {
        show_toast(lang_ == UiLang::Uk ? "Помилка експорту діагностики" : "Diagnostics export failed",
                   now_ms, true);
    }
}

void SenderApp::assign_device_to_slot(int slot_idx, const std::string& device_id,
                                      const std::string& friendly_name, uint64_t now_ms) {
    if (slot_idx < 0 || slot_idx >= LVS_MAX_SLOTS) return;
    LvsSlotConfig sc = engine_.slot_config(slot_idx);
    sc.enabled       = 1u;
    sc.auto_start_tx = 1u;
    copy_cstr(sc.video_device_id, sizeof(sc.video_device_id), device_id.c_str());
    std::snprintf(sc.camera_name, sizeof(sc.camera_name), "Cam %d - %.46s",
                  slot_idx + 1, friendly_name.c_str());
    cfg_.slots[slot_idx] = sc;
    engine_.configure_slot(slot_idx, sc);
    textures_[size_t(slot_idx)].clear();
    if (!ephemeral_) (void)engine_.save_config();

    char msg[160]{};
    std::snprintf(msg, sizeof(msg),
                  lang_ == UiLang::Uk ? "Слот %d: підключено %s" : "Slot %d: assigned %s",
                  slot_idx + 1, friendly_name.c_str());
    show_toast(msg, now_ms);
}

void SenderApp::clear_slot(int slot_idx, uint64_t now_ms) {
    if (slot_idx < 0 || slot_idx >= LVS_MAX_SLOTS) return;
    LvsSlotConfig sc = lvs::SenderEngine::default_slot_config(slot_idx);
    sc.enabled       = 0u;
    cfg_.slots[slot_idx] = sc;
    engine_.configure_slot(slot_idx, sc);
    textures_[size_t(slot_idx)].clear();
    if (!ephemeral_) (void)engine_.save_config();

    char msg[96]{};
    std::snprintf(msg, sizeof(msg),
                  lang_ == UiLang::Uk ? "Слот %d очищено" : "Slot %d cleared",
                  slot_idx + 1);
    show_toast(msg, now_ms);
}

void SenderApp::toggle_slot_tx(int slot_idx, uint64_t now_ms) {
    if (slot_idx < 0 || slot_idx >= LVS_MAX_SLOTS) return;
    const auto st   = engine_.slot_status(slot_idx);
    const bool next = (st.transmitting == 0u);
    engine_.set_slot_transmitting(slot_idx, next);
    LvsSlotConfig sc     = engine_.slot_config(slot_idx);
    sc.auto_start_tx     = next ? 1u : 0u;
    cfg_.slots[slot_idx] = sc;
    if (!ephemeral_) (void)engine_.save_config();

    char msg[128]{};
    std::snprintf(msg, sizeof(msg),
                  lang_ == UiLang::Uk
                      ? (next ? "Слот %d: передачу LanVid увімкнено" : "Слот %d: передачу зупинено")
                      : (next ? "Slot %d: LanVid TX enabled" : "Slot %d: LanVid TX stopped"),
                  slot_idx + 1);
    show_toast(msg, now_ms);
}

void SenderApp::set_fullscreen(bool fs) {
    fullscreen_ = fs;
    if (window_) SDL_SetWindowFullscreen(window_, fs);
}

void SenderApp::show_toast(const std::string& msg, uint64_t now_ms, bool is_err) {
    toast_msg_      = msg;
    toast_until_ms_ = now_ms + 2800ull;
    toast_err_      = is_err;
}

void SenderApp::handle_sdl_event(const SDL_Event& ev, uint64_t now_ms) {
    if (ev.type == SDL_EVENT_DROP_FILE && ev.drop.data && *ev.drop.data) {
        const std::string dropped(ev.drop.data);
        std::string ext = lanvid::fs::path_to_utf8(lanvid::fs::utf8_to_path(dropped).extension());
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        if (ext == ".lvsend" || ext == ".json" || ext == ".ini") {
            load_preset_from_path(dropped, now_ms);
        }
        return;
    }
    if (ev.type != SDL_EVENT_KEY_DOWN || ev.key.repeat) return;
    if (ImGui::GetIO().WantTextInput) return;

    const SDL_Keycode key = ev.key.key;
    const bool mod_cmd = (ev.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
    const bool mod_shift = (ev.key.mod & SDL_KMOD_SHIFT) != 0;
    if (mod_cmd && key == SDLK_O) { open_preset_dialog(now_ms); return; }
    if (mod_cmd && key == SDLK_S) { save_preset_dialog(now_ms, mod_shift); return; }
    if (key == SDLK_F || key == SDLK_F11) {
        set_fullscreen(!fullscreen_);
    } else if (key == SDLK_ESCAPE) {
        if (fullscreen_) set_fullscreen(false);
        else if (grid_mode_ == GridViewMode::Solo) grid_mode_ = GridViewMode::Grid3x3;
    } else if (key == SDLK_G || key == SDLK_0 || key == SDLK_KP_0) {
        tab_       = SenderTab::LiveGrid;
        grid_mode_ = GridViewMode::Grid3x3;
    } else if (key >= SDLK_1 && key <= SDLK_9) {
        solo_slot_ = int(key - SDLK_1);
        tab_       = SenderTab::LiveGrid;
        grid_mode_ = GridViewMode::Solo;
    } else if (key >= SDLK_KP_1 && key <= SDLK_KP_9) {
        solo_slot_ = int(key - SDLK_KP_1);
        tab_       = SenderTab::LiveGrid;
        grid_mode_ = GridViewMode::Solo;
    }
    (void)now_ms;
}

void SenderApp::tick_and_render(uint64_t now_ms) {
    // 0. Flight Recorder UI heartbeat (freeze detector > 250 ms) & async worker results
    lv_diag_ui_heartbeat();
    poll_async_results(now_ms);

    // 1. Update all 9 preview textures directly onto GPU
    if (!headless_test_mode_) {
        for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
#if defined(_WIN32)
            if (d3d_dev_ && d3d_ctx_) {
                textures_[size_t(i)].update_d3d11(d3d_dev_, d3d_ctx_, engine_, i);
                continue;
            }
#endif
            if (renderer_) {
                textures_[size_t(i)].update_sdl(renderer_, engine_, i);
            }
        }

        // 2. Refresh telemetry & history
        statuses_ = engine_.all_slot_statuses();
        tel_      = engine_.telemetry();
    } else {
        for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
            statuses_[size_t(i)].enabled = cfg_.slots[i].enabled;
            copy_cstr(statuses_[size_t(i)].camera_name, sizeof(statuses_[size_t(i)].camera_name), cfg_.slots[i].camera_name);
        }
    }
    if (now_ms >= last_tel_poll_ms_ + 500ull) {
        last_tel_poll_ms_ = now_ms;
        hist_mbps_.push_back(tel_.total_bitrate_mbps);
        hist_enc_ms_.push_back(tel_.max_encode_ms);
        while (hist_mbps_.size() > 120u) hist_mbps_.pop_front();
        while (hist_enc_ms_.size() > 120u) hist_enc_ms_.pop_front();
    }

    const StudioPalette& pal = get_palette(theme_);
    if (theme_dirty_) {
        apply_imgui_theme(pal, ui_scale_);
        ImGui::GetIO().FontGlobalScale = ui_scale_;
        theme_dirty_                   = false;
    }

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->Pos);
    ImGui::SetNextWindowSize(vp->Size);

    const ImGuiWindowFlags root_flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoBringToFrontOnFocus |
                                        ImGuiWindowFlags_NoNavFocus | ImGuiWindowFlags_NoScrollbar |
                                        ImGuiWindowFlags_NoScrollWithMouse;

    ImGui::PushStyleColor(ImGuiCol_WindowBg, pal.bg_canvas);
    ImGui::Begin("##LanVidSenderRoot", nullptr, root_flags);
    ImGui::PopStyleColor();

    float top_h = 0.0f;
    if (!fullscreen_) {
        render_top_bar(pal, now_ms);
        top_h = 54.0f;
    }

    const ImVec2 body_pos(vp->Pos.x, vp->Pos.y + top_h);
    const ImVec2 body_sz(vp->Size.x, std::max(100.0f, vp->Size.y - top_h));

    if (fullscreen_ || tab_ == SenderTab::LiveGrid) {
        render_live_grid_tab(pal, body_pos, body_sz, now_ms);
    } else if (tab_ == SenderTab::CamerasAndSlots) {
        render_cameras_and_slots_tab(pal, body_pos, body_sz, now_ms);
    } else {
        render_telemetry_tab(pal, body_pos, body_sz, now_ms);
    }

    render_toast_overlay(pal, now_ms);
    ImGui::End();
}

void SenderApp::render_top_bar(const StudioPalette& pal, uint64_t now_ms) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImDrawList* dl          = ImGui::GetWindowDrawList();
    const ImVec2 p0         = vp->Pos;
    const ImVec2 p1(vp->Pos.x + vp->Size.x, vp->Pos.y + 54.0f);

    dl->AddRectFilled(p0, p1, to_u32(pal.bg_topbar));
    dl->AddLine(ImVec2(p0.x, p1.y - 1.0f), ImVec2(p1.x, p1.y - 1.0f), to_u32(pal.border_subtle));

    // Brand circle + Title + Live Aggregate Status Pill
    const ImVec2 c_logo(p0.x + 26.0f, p0.y + 27.0f);
    dl->AddCircleFilled(c_logo, 13.0f, to_u32(pal.accent_red));
    dl->AddTriangleFilled(ImVec2(c_logo.x - 4.0f, c_logo.y - 5.5f),
                          ImVec2(c_logo.x - 4.0f, c_logo.y + 5.5f),
                          ImVec2(c_logo.x + 6.5f, c_logo.y),
                          IM_COL32(255, 255, 255, 255));

    if (fonts_.medium) ImGui::PushFont(fonts_.medium);
    dl->AddText(ImVec2(p0.x + 47.0f, p0.y + 17.0f), to_u32(pal.text_primary), "LanVid Sender");
    if (fonts_.medium) ImGui::PopFont();

    int tx_enabled_cnt = 0;
    for (const auto& s : statuses_) {
        if (s.enabled && s.transmitting) ++tx_enabled_cnt;
    }
    char live_pill[96]{};
    if (tel_.streaming_slots > 0) {
        std::snprintf(live_pill, sizeof(live_pill),
                      lang_ == UiLang::Uk ? "● %d/9 В ЕФІРІ · %.1f Мбіт/с" : "● %d/9 ON AIR · %.1f Mbps",
                      tel_.streaming_slots, tel_.total_bitrate_mbps);
    } else if (tx_enabled_cnt > 0) {
        std::snprintf(live_pill, sizeof(live_pill),
                      lang_ == UiLang::Uk ? "● %d/9 ГОТОВІ В LAN (%s)" : "● %d/9 STANDBY (%s)",
                      tx_enabled_cnt, tel_.local_lan_ip);
    } else {
        std::snprintf(live_pill, sizeof(live_pill),
                      lang_ == UiLang::Uk ? "ОЧІКУВАННЯ КАМЕР" : "IDLE");
    }

    // Visible Top-Bar File Menu ("Файли ▾") right after brand title
    ImGui::SetCursorScreenPos(ImVec2(p0.x + 168.0f, p0.y + 13.0f));
    if (studio_pill_button("##sender_files_btn", lang_ == UiLang::Uk ? "Файли ▾" : "Files ▾",
                           pal.bg_pill_track, pal.text_primary, &pal.border, 28.0f)) {
        ImGui::OpenPopup("##sender_files_menu");
    }
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 9.0f));
    if (ImGui::BeginPopup("##sender_files_menu")) {
        const bool uk = (lang_ == UiLang::Uk);
        if (ImGui::MenuItem(uk ? "Відкрити профіль (.lvsend)…" : "Open Preset (.lvsend)…", "Ctrl+O")) {
            open_preset_dialog(now_ms);
        }
        if (ImGui::MenuItem(uk ? "Зберегти профіль" : "Save Preset", "Ctrl+S")) {
            save_preset_dialog(now_ms, false);
        }
        if (ImGui::MenuItem(uk ? "Зберегти профіль як…" : "Save Preset As…", "Ctrl+Shift+S")) {
            save_preset_dialog(now_ms, true);
        }
        if (ImGui::MenuItem(uk ? "Відкрити папку профілів у Провіднику" : "Open Presets Folder in Explorer")) {
            open_presets_folder(now_ms);
        }
        if (!active_preset_name_.empty()) {
            ImGui::TextColored(pal.accent_blue_text, uk ? "  Профіль: %s" : "  Preset: %s", active_preset_name_.c_str());
        }
        ImGui::Separator();
        if (ImGui::MenuItem(uk ? "Експорт діагностики (.lvdiag)…" : "Export Diagnostics (.lvdiag)…")) {
            export_diagnostics_report(now_ms);
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();

    float left_end_x = p0.x + 250.0f;
    if (vp->Size.x >= 1220.0f) {
        ImGui::SetCursorScreenPos(ImVec2(p0.x + 256.0f, p0.y + 13.0f));
        const ImVec4 pill_bg = (tel_.streaming_slots > 0) ? pal.accent_red_bg
                             : (tx_enabled_cnt > 0)       ? pal.accent_green_bg
                                                          : pal.bg_pill_track;
        const ImVec4 pill_fg = (tel_.streaming_slots > 0) ? pal.accent_red
                             : (tx_enabled_cnt > 0)       ? pal.accent_green_text
                                                          : pal.text_secondary;
        (void)studio_pill_button("##top_status", live_pill, pill_bg, pill_fg, nullptr, 28.0f);
        left_end_x = p0.x + 256.0f + ImGui::GetItemRectSize().x + 10.0f;
    } else if (vp->Size.x >= 1040.0f) {
        char short_pill[32]{};
        std::snprintf(short_pill, sizeof(short_pill), "● %d/9",
                      tel_.streaming_slots > 0 ? tel_.streaming_slots : tx_enabled_cnt);
        ImGui::SetCursorScreenPos(ImVec2(p0.x + 252.0f, p0.y + 13.0f));
        const ImVec4 pill_bg = (tel_.streaming_slots > 0) ? pal.accent_red_bg
                             : (tx_enabled_cnt > 0)       ? pal.accent_green_bg
                                                          : pal.bg_pill_track;
        const ImVec4 pill_fg = (tel_.streaming_slots > 0) ? pal.accent_red
                             : (tx_enabled_cnt > 0)       ? pal.accent_green_text
                                                          : pal.text_secondary;
        (void)studio_pill_button("##top_status", short_pill, pill_bg, pill_fg, nullptr, 28.0f);
        left_end_x = p0.x + 252.0f + ImGui::GetItemRectSize().x + 8.0f;
    }

    // Reserve right controls boundary BEFORE placing center 3-tab switcher so they NEVER collide!
    const bool show_lang  = (vp->Size.x >= 1020.0f);
    const bool show_theme = (vp->Size.x >= 940.0f);
    const float right_needed = 16.0f + 104.0f + 98.0f + (show_theme ? 74.0f : 0.0f) + (show_lang ? 46.0f : 0.0f);
    const float right_limit_x = p1.x - right_needed - 10.0f;

    // Center 3-Tab Segmented Switcher
    const char* tab_uk[3] = {"Ефір 3×3", "Камери та Слоти", "Моніторинг"};
    const char* tab_en[3] = {"Live 3×3", "Cameras & Slots", "Monitoring"};
    const char* tab_uk_compact[3] = {"Ефір", "Камери", "Мережа"};
    const char* tab_en_compact[3] = {"Live", "Cams", "Stats"};
    const bool compact_tabs = (right_limit_x - left_end_x < 336.0f);
    const float est_tabs_w  = compact_tabs ? 228.0f : 334.0f;
    int cur_tab = int(tab_);
    const float ideal_cx = p0.x + vp->Size.x * 0.5f - est_tabs_w * 0.5f;
    const float center_x = std::clamp(ideal_cx, left_end_x, std::max(left_end_x, right_limit_x - est_tabs_w));
    ImGui::SetCursorScreenPos(ImVec2(center_x, p0.y + 11.0f));
    const char** tab_lbls = compact_tabs ? (lang_ == UiLang::Uk ? tab_uk_compact : tab_en_compact)
                                         : (lang_ == UiLang::Uk ? tab_uk : tab_en);
    if (studio_segmented("##main_tabs", tab_lbls, 3, &cur_tab, pal, 32.0f)) {
        tab_ = static_cast<SenderTab>(cur_tab);
    }
    const float tabs_end_x = center_x + ImGui::GetItemRectSize().x;

    // Right Controls: Grid Layout + Start All / Stop All + Theme + Lang
    float rx = p1.x - 16.0f;

    if (show_lang) {
        const char* lang_lbl = (lang_ == UiLang::Uk) ? "UK" : "EN";
        rx -= 46.0f;
        ImGui::SetCursorScreenPos(ImVec2(rx, p0.y + 13.0f));
        if (studio_pill_button("##lang_btn", lang_lbl, pal.btn_secondary_bg, pal.text_primary, &pal.border, 28.0f, 42.0f)) {
            lang_ = (lang_ == UiLang::Uk) ? UiLang::En : UiLang::Uk;
        }
    }

    if (show_theme) {
        const char* thm_lbl = (theme_ == UiThemeMode::Dark)
                                  ? (lang_ == UiLang::Uk ? "Світла" : "Light")
                                  : (lang_ == UiLang::Uk ? "Темна" : "Dark");
        rx -= 74.0f;
        ImGui::SetCursorScreenPos(ImVec2(rx, p0.y + 13.0f));
        if (studio_pill_button("##thm_btn", thm_lbl, pal.btn_secondary_bg, pal.text_primary, &pal.border, 28.0f, 68.0f)) {
            theme_       = (theme_ == UiThemeMode::Dark) ? UiThemeMode::Light : UiThemeMode::Dark;
            theme_dirty_ = true;
        }
    }

    const char* stop_lbl = (lang_ == UiLang::Uk) ? "■ Стоп усі" : "■ Stop All";
    rx -= 98.0f;
    ImGui::SetCursorScreenPos(ImVec2(rx, p0.y + 13.0f));
    if (studio_pill_button("##stop_all", stop_lbl, pal.accent_red_bg, pal.accent_red, &pal.accent_red, 28.0f, 92.0f)) {
        engine_.stop_all();
        show_toast(lang_ == UiLang::Uk ? "Передачу всіх слотів зупинено" : "All slots stopped", now_ms);
    }

    const char* start_lbl = (lang_ == UiLang::Uk) ? "▶ Старт усі" : "▶ Start All";
    rx -= 104.0f;
    ImGui::SetCursorScreenPos(ImVec2(rx, p0.y + 13.0f));
    if (studio_pill_button("##start_all", start_lbl, pal.accent_green_bg, pal.accent_green_text,
                           &pal.accent_green, 28.0f, 98.0f)) {
        engine_.start_all_enabled();
        show_toast(lang_ == UiLang::Uk ? "Усі активні слоти запущено в ефір" : "All active slots started", now_ms);
    }

    if (tab_ == SenderTab::LiveGrid) {
        const char* g_uk[3] = {"3×3", "2×2", "Solo"};
        int gm              = int(grid_mode_);
        rx -= 176.0f;
        if (rx > tabs_end_x + 10.0f) {
            ImGui::SetCursorScreenPos(ImVec2(rx, p0.y + 12.0f));
            if (studio_segmented("##grid_mode", g_uk, 3, &gm, pal, 30.0f)) {
                grid_mode_ = static_cast<GridViewMode>(gm);
            }
        }
    }
}

void SenderApp::render_live_grid_tab(const StudioPalette& pal, ImVec2 canvas_pos,
                                     ImVec2 canvas_size, uint64_t now_ms) {
    const float pad = 12.0f;
    const float gap = 10.0f;
    const ImVec2 p0(canvas_pos.x + pad, canvas_pos.y + pad);
    const ImVec2 avail(std::max(80.0f, canvas_size.x - pad * 2.0f),
                       std::max(60.0f, canvas_size.y - pad * 2.0f));

    if (grid_mode_ == GridViewMode::Solo) {
        const int si = std::clamp(solo_slot_, 0, LVS_MAX_SLOTS - 1);
        render_single_tile(si, p0, ImVec2(p0.x + avail.x, p0.y + avail.y), true, pal, now_ms);
    } else {
        const int cols = (grid_mode_ == GridViewMode::Grid2x2) ? 2 : 3;
        const int rows = (grid_mode_ == GridViewMode::Grid2x2) ? 2 : 3;
        const float cw = (avail.x - gap * float(cols - 1)) / float(cols);
        const float ch = (avail.y - gap * float(rows - 1)) / float(rows);

        for (int r = 0; r < rows; ++r) {
            for (int c = 0; c < cols; ++c) {
                const int idx = r * cols + c;
                if (idx >= LVS_MAX_SLOTS) continue;
                const ImVec2 tp0(p0.x + float(c) * (cw + gap), p0.y + float(r) * (ch + gap));
                const ImVec2 tp1(tp0.x + cw, tp0.y + ch);
                render_single_tile(idx, tp0, tp1, false, pal, now_ms);
            }
        }
    }

    // Open Quick Camera Assignment Popup in the EXACT SAME root ID stack as BeginPopup!
    if (pending_open_add_camera_popup_) {
        ImGui::OpenPopup("##QuickAssignCamPopup");
        pending_open_add_camera_popup_ = false;
    }

    // Quick Camera Assignment Popup for empty/clicked tiles
    quick_assign_popup_open_ = false;
    if (ImGui::BeginPopup("##QuickAssignCamPopup")) {
        quick_assign_popup_open_ = true;
        const int target_slot = std::clamp(popup_slot_, 0, LVS_MAX_SLOTS - 1);
        ImGui::Text(lang_ == UiLang::Uk ? "Оберіть фізичну камеру для Слота %d:" : "Assign physical camera to Slot %d:",
                    target_slot + 1);
        ImGui::Separator();
        const bool hw_busy = hw_refresh_in_flight_.load(std::memory_order_acquire);
        if (hw_cameras_.empty()) {
            ImGui::TextColored(pal.text_muted, "%s",
                               hw_busy
                                   ? (lang_ == UiLang::Uk ? "Пошук фізичних камер…" : "Scanning physical cameras…")
                                   : (lang_ == UiLang::Uk ? "Фізичних камер не знайдено" : "No physical cameras found"));
            if (!hw_busy && ImGui::Selectable(lang_ == UiLang::Uk ? "↻ Оновити список камер" : "↻ Refresh camera list")) {
                request_hardware_refresh_async();
            }
            if (ImGui::Selectable(lang_ == UiLang::Uk ? "Відкрити «Камери та Слоти» →" : "Open Cameras & Slots →")) {
                inspect_slot_ = target_slot;
                tab_          = SenderTab::CamerasAndSlots;
                ImGui::CloseCurrentPopup();
            }
        }
        for (size_t ci = 0; ci < hw_cameras_.size(); ++ci) {
            const auto& cam = hw_cameras_[ci];
            ImGui::PushID(int(ci));
            bool used_elsewhere = false;
            int used_slot       = -1;
            for (int s = 0; s < LVS_MAX_SLOTS; ++s) {
                if (s != target_slot && cfg_.slots[s].enabled &&
                    std::strcmp(cfg_.slots[s].video_device_id, cam.device_id) == 0 && !cam.is_synthetic) {
                    used_elsewhere = true;
                    used_slot      = s;
                    break;
                }
            }
            char item_lbl[192]{};
            if (used_elsewhere) {
                std::snprintf(item_lbl, sizeof(item_lbl), "%s  [Слот %d]", cam.friendly_name, used_slot + 1);
            } else {
                std::snprintf(item_lbl, sizeof(item_lbl), "%s", cam.friendly_name);
            }
            if (ImGui::Selectable(item_lbl, false, used_elsewhere ? ImGuiSelectableFlags_Disabled : 0)) {
                assign_device_to_slot(target_slot, cam.device_id, cam.friendly_name, now_ms);
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopID();
        }
        if (cfg_.slots[target_slot].enabled) {
            ImGui::Separator();
            if (ImGui::Selectable(lang_ == UiLang::Uk ? "Очистити слот" : "Clear slot")) {
                clear_slot(target_slot, now_ms);
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    }
}

void SenderApp::render_single_tile(int slot_idx, ImVec2 p0, ImVec2 p1, bool is_solo,
                                   const StudioPalette& pal, uint64_t now_ms) {
    ImGui::PushID(slot_idx);
    ImDrawList* dl       = ImGui::GetWindowDrawList();
    const auto& st       = statuses_[size_t(slot_idx)];
    const auto& tex      = textures_[size_t(slot_idx)];
    const float rounding = 12.0f;

    dl->AddRectFilled(p0, p1, to_u32(pal.bg_inset), rounding);

    // 1. Video Preview (16:9 aspect-preserved letterbox/pillarbox)
    if (st.enabled && tex.has_frame()) {
        ImVec2 off{};
        const ImVec2 fit = fit_16_9_rect(ImVec2(p1.x - p0.x, p1.y - p0.y), &off);
        const ImVec2 vp0(p0.x + off.x, p0.y + off.y);
        const ImVec2 vp1(vp0.x + fit.x, vp0.y + fit.y);
        dl->AddImageRounded(tex.imgui_id(), vp0, vp1, ImVec2(0, 0), ImVec2(1, 1),
                            IM_COL32(255, 255, 255, 255), rounding - 2.0f);
    }

    // 2. Reverse Studio Tally Border (Red = PGM ON AIR, Green = PREVIEW, Blue = LAN STANDBY, Gray = Idle)
    ImVec4 border_col = pal.border;
    float  border_w   = 1.2f;
    if (st.enabled && (st.run_state == LVS_SLOT_RECONNECTING || st.run_state == LVS_SLOT_ERROR)) {
        border_col = pal.accent_amber;
        border_w   = 2.2f;
    } else if (st.enabled && st.run_state == LVS_SLOT_STREAMING && st.tally_state == LVS_TALLY_PROGRAM) {
        border_col = pal.accent_red;
        border_w   = 2.8f;
    } else if (st.enabled && st.run_state == LVS_SLOT_STREAMING) {
        border_col = pal.accent_green;
        border_w   = 2.2f;
    } else if (st.enabled && st.transmitting) {
        border_col = pal.accent_blue;
        border_w   = 1.6f;
    }
    dl->AddRect(p0, p1, to_u32(border_col), rounding, 0, border_w);

    if (st.enabled && st.run_state == LVS_SLOT_ERROR) {
        const char* err_lbl = (lang_ == UiLang::Uk) ? "Джерело недоступне" : "Source unavailable";
        const ImVec2 esz    = ImGui::CalcTextSize(err_lbl);
        dl->AddText(ImVec2((p0.x + p1.x - esz.x) * 0.5f, (p0.y + p1.y - esz.y) * 0.5f),
                    to_u32(pal.accent_amber), err_lbl);
    }

    // 3. Empty Slot Card vs Live HUD Controls
    if (!st.enabled) {
        if (is_solo) {
            const char* back_lbl = (lang_ == UiLang::Uk) ? "← Сітка 3×3" : "← 3×3 Grid";
            ImGui::SetCursorScreenPos(ImVec2(p0.x + 10.0f, p0.y + 10.0f));
            if (studio_pill_button("##back_grid_empty", back_lbl, pal.hud_scrim, pal.text_primary, &pal.border, 28.0f)) {
                grid_mode_ = GridViewMode::Grid3x3;
            }
        }
        char slot_hdr[32]{};
        std::snprintf(slot_hdr, sizeof(slot_hdr),
                      lang_ == UiLang::Uk ? "КАМЕРА %d" : "CAMERA %d", slot_idx + 1);
        const ImVec2 hsz = ImGui::CalcTextSize(slot_hdr);
        const float cx   = (p0.x + p1.x) * 0.5f;
        const float cy   = (p0.y + p1.y) * 0.5f;
        dl->AddText(ImVec2(cx - hsz.x * 0.5f, cy - 28.0f), to_u32(pal.text_muted), slot_hdr);

        const char* add_lbl = (lang_ == UiLang::Uk) ? "+ Призначити камеру" : "+ Assign Camera";
        const float bw      = ImGui::CalcTextSize(add_lbl).x + 26.0f;
        ImGui::SetCursorScreenPos(ImVec2(cx - bw * 0.5f, cy - 2.0f));
        if (studio_pill_button("##add_cam", add_lbl, pal.btn_secondary_bg, pal.text_primary, &pal.border, 30.0f, bw)) {
            request_hardware_refresh_async();
            popup_slot_                    = slot_idx;
            pending_open_add_camera_popup_ = true;
        }
        ImGui::PopID();
        return;
    }

    // Top-right `[● TX]` & `[⚙]` buttons (placed BEFORE tile body hit-test so clicks never leak to Solo toggle!)
    bool child_btn_clicked = false;
    const char* tx_lbl = (st.run_state == LVS_SLOT_STREAMING)
                             ? (st.tally_state == LVS_TALLY_PROGRAM ? "● ON AIR" : "● TX LIVE")
                         : (st.transmitting ? "● TX READY" : "TX OFF");
    const ImVec4 tx_bg = (st.run_state == LVS_SLOT_STREAMING && st.tally_state == LVS_TALLY_PROGRAM)
                             ? pal.accent_red
                         : (st.run_state == LVS_SLOT_STREAMING) ? pal.accent_green_bg
                         : (st.transmitting)                    ? pal.accent_blue_bg
                                                                : pal.hud_scrim;
    const ImVec4 tx_fg = (st.run_state == LVS_SLOT_STREAMING && st.tally_state == LVS_TALLY_PROGRAM)
                             ? ImVec4(1, 1, 1, 1)
                         : (st.run_state == LVS_SLOT_STREAMING) ? pal.accent_green_text
                         : (st.transmitting)                    ? pal.accent_blue_text
                                                                : pal.text_secondary;
    const float tx_w = ImGui::CalcTextSize(tx_lbl).x + 22.0f;
    const float gear_w = 32.0f;

    ImGui::SetCursorScreenPos(ImVec2(p1.x - tx_w - 10.0f, p0.y + 10.0f));
    if (studio_pill_button("##tx_tgl", tx_lbl, tx_bg, tx_fg, &border_col, 26.0f, tx_w)) {
        toggle_slot_tx(slot_idx, now_ms);
        child_btn_clicked = true;
    }
    const bool tx_hovered = ImGui::IsItemHovered();

    ImGui::SetCursorScreenPos(ImVec2(p1.x - tx_w - gear_w - 16.0f, p0.y + 10.0f));
    if (studio_pill_button("##cfg_jmp", "⚙", pal.hud_scrim, pal.text_primary, &pal.border, 26.0f, gear_w)) {
        inspect_slot_     = slot_idx;
        tab_              = SenderTab::CamerasAndSlots;
        child_btn_clicked = true;
    }
    const bool gear_hovered = ImGui::IsItemHovered();

    bool back_hovered = false;
    if (is_solo) {
        const char* back_lbl = (lang_ == UiLang::Uk) ? "← Сітка 3×3" : "← 3×3 Grid";
        ImGui::SetCursorScreenPos(ImVec2(p0.x + 10.0f, p0.y + 10.0f));
        if (studio_pill_button("##back_grid", back_lbl, pal.hud_scrim, pal.text_primary, &pal.border, 28.0f)) {
            grid_mode_        = GridViewMode::Grid3x3;
            child_btn_clicked = true;
        }
        back_hovered = ImGui::IsItemHovered();
    }

    // Tile body click -> expand to Solo (or return to 3x3 on double-click)
    const bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
    if (!any_popup && !child_btn_clicked && !tx_hovered && !gear_hovered && !back_hovered && !ImGui::IsAnyItemHovered()) {
        ImGui::SetCursorScreenPos(p0);
        if (ImGui::InvisibleButton("##tile_body", ImVec2(p1.x - p0.x, p1.y - p0.y))) {
            if (!is_solo) {
                solo_slot_ = slot_idx;
                grid_mode_ = GridViewMode::Solo;
            }
        }
    }

    // Bottom Compact Rounded HUD Pill + Live Vertical Audio VU Meter
    const float pill_h = 30.0f;
    const float pill_w = std::min(p1.x - p0.x - 28.0f, 380.0f);
    const ImVec2 hp0(p0.x + 10.0f, p1.y - pill_h - 10.0f);
    const ImVec2 hp1(hp0.x + pill_w, hp0.y + pill_h);
    dl->AddRectFilled(hp0, hp1, to_u32(pal.hud_scrim), pill_h * 0.5f);
    dl->AddRect(hp0, hp1, to_u32(pal.border_subtle), pill_h * 0.5f);

    char info_line[192]{};
    const int disp_w = st.encode_width > 0 ? st.encode_width : st.capture_width;
    const int disp_h = st.encode_height > 0 ? st.encode_height : st.capture_height;
    const float dfps = st.encode_fps > 0.5f ? st.encode_fps : st.capture_fps;
    if (st.run_state == LVS_SLOT_STREAMING) {
        std::snprintf(info_line, sizeof(info_line), "[%d] %.22s · %dp%.0f · %.1fM",
                      slot_idx + 1, st.camera_name, disp_h, dfps, st.bitrate_mbps);
    } else if (st.bound_lvsp_port > 0) {
        std::snprintf(info_line, sizeof(info_line), "[%d] %.22s · %dp%.0f · :%u",
                      slot_idx + 1, st.camera_name, disp_h, dfps, unsigned(st.bound_lvsp_port));
    } else {
        std::snprintf(info_line, sizeof(info_line), "[%d] %.24s · %dx%d",
                      slot_idx + 1, st.camera_name, disp_w, disp_h);
    }
    if (fonts_.small) ImGui::PushFont(fonts_.small);
    const ImVec2 lsz = ImGui::CalcTextSize(info_line);
    dl->AddText(ImVec2(hp0.x + 12.0f, hp0.y + (pill_h - lsz.y) * 0.5f), to_u32(pal.text_primary), info_line);
    if (fonts_.small) ImGui::PopFont();

    // Right-side vertical Audio VU bar
    const float vu_h = std::clamp((p1.y - p0.y) - 64.0f, 24.0f, 120.0f);
    const ImVec2 vp0(p1.x - 14.0f, p1.y - 12.0f - vu_h);
    const ImVec2 vp1(p1.x - 8.0f, p1.y - 12.0f);
    dl->AddRectFilled(vp0, vp1, to_u32(pal.hud_scrim), 3.0f);
    const float vu_norm = std::clamp((st.audio_peak_dbfs + 60.0f) / 60.0f, 0.0f, 1.0f);
    if (vu_norm > 0.01f) {
        const ImVec4 vcol = (st.audio_peak_dbfs > -3.0f) ? pal.accent_red
                          : (st.audio_peak_dbfs > -12.0f) ? pal.accent_amber
                                                          : pal.accent_green;
        dl->AddRectFilled(ImVec2(vp0.x, vp1.y - vu_h * vu_norm), vp1, to_u32(vcol), 3.0f);
    }

    ImGui::PopID();
}

void SenderApp::render_cameras_and_slots_tab(const StudioPalette& pal, ImVec2 pos, ImVec2 size, uint64_t now_ms) {
    const float pad    = 16.0f;
    const float left_w = std::clamp(size.x * 0.38f, 340.0f, 480.0f);
    const float card_h = std::max(200.0f, size.y - pad * 2.0f);

    // ---- Left Column: Physical Camera Hardware List ----
    ImGui::SetCursorScreenPos(ImVec2(pos.x + pad, pos.y + pad));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 14.0f));
    ImGui::BeginChild("##HwCamListCard", ImVec2(left_w, card_h), ImGuiChildFlags_Borders);

    if (fonts_.medium) ImGui::PushFont(fonts_.medium);
    ImGui::TextUnformatted(lang_ == UiLang::Uk ? "Фізичні камери та карти захвату" : "Physical Cameras & Capture Cards");
    if (fonts_.medium) ImGui::PopFont();
    ImGui::SameLine(left_w - 110.0f);
    const bool hw_busy = hw_refresh_in_flight_.load(std::memory_order_acquire);
    if (studio_pill_button("##refresh_hw",
                           hw_busy ? (lang_ == UiLang::Uk ? "↻ Пошук…" : "↻ Scanning…")
                                   : (lang_ == UiLang::Uk ? "↻ Оновити" : "↻ Refresh"),
                           pal.btn_secondary_bg, pal.text_primary, &pal.border, 26.0f, 92.0f) && !hw_busy) {
        request_hardware_refresh_async();
        show_toast(lang_ == UiLang::Uk ? "Оновлення списку пристроїв..." : "Refreshing device list...", now_ms);
    }

    bool show_vcam = (cfg_.show_virtual_cameras != 0);
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(pal.text_secondary, "%s",
                       lang_ == UiLang::Uk ? "Показувати сторонні віртуальні камери:" : "Show third-party virtual cameras:");
    ImGui::SameLine();
    if (studio_toggle("##show_vcam", &show_vcam, pal)) {
        cfg_.show_virtual_cameras = show_vcam ? 1u : 0u;
        request_hardware_refresh_async();
        if (!ephemeral_) (void)engine_.save_config();
    }
    ImGui::Separator();

    for (size_t ci = 0; ci < hw_cameras_.size(); ++ci) {
        const auto& cam = hw_cameras_[ci];
        ImGui::PushID(int(ci));

        int assigned_slot = -1;
        for (int s = 0; s < LVS_MAX_SLOTS; ++s) {
            if (cfg_.slots[s].enabled && std::strcmp(cfg_.slots[s].video_device_id, cam.device_id) == 0 && !cam.is_synthetic) {
                assigned_slot = s;
                break;
            }
        }

        ImGui::BeginGroup();
        ImGui::TextColored(pal.text_primary, "%s", cam.friendly_name);
        if (cam.mode_count > 0) {
            ImGui::TextColored(pal.text_muted, "%dx%d @ %d fps (%s)%s",
                               cam.modes[0].width, cam.modes[0].height, cam.modes[0].fps,
                               cam.modes[0].pixel_format,
                               cam.supports_optics ? " · UVC AF/AE" : "");
        }
        char btn_lbl[64]{};
        if (assigned_slot >= 0) {
            std::snprintf(btn_lbl, sizeof(btn_lbl),
                          lang_ == UiLang::Uk ? "✓ У Слоті %d (змінити ▾)" : "✓ In Slot %d (move ▾)",
                          assigned_slot + 1);
        } else {
            std::snprintf(btn_lbl, sizeof(btn_lbl),
                          lang_ == UiLang::Uk ? "+ Призначити у Слот 1..9 ▾" : "+ Assign to Slot 1..9 ▾");
        }
        if (studio_pill_button("##asg_slot", btn_lbl,
                               assigned_slot >= 0 ? pal.accent_green_bg : pal.accent_blue_bg,
                               assigned_slot >= 0 ? pal.accent_green_text : pal.accent_blue_text,
                               nullptr, 25.0f)) {
            ImGui::OpenPopup("##PickSlotForCam");
        }
        if (ImGui::BeginPopup("##PickSlotForCam")) {
            for (int s = 0; s < LVS_MAX_SLOTS; ++s) {
                char sl_lbl[96]{};
                if (cfg_.slots[s].enabled) {
                    std::snprintf(sl_lbl, sizeof(sl_lbl), "Слот %d (%s)", s + 1, cfg_.slots[s].camera_name);
                } else {
                    std::snprintf(sl_lbl, sizeof(sl_lbl), "Слот %d (Вільний)", s + 1);
                }
                if (ImGui::Selectable(sl_lbl, assigned_slot == s)) {
                    assign_device_to_slot(s, cam.device_id, cam.friendly_name, now_ms);
                    inspect_slot_ = s;
                }
            }
            ImGui::EndPopup();
        }
        ImGui::EndGroup();
        ImGui::Separator();
        ImGui::PopID();
    }
    ImGui::EndChild();

    // ---- Right Column: Slot 1..9 Detailed Inspector ----
    const float right_x = pos.x + pad + left_w + 14.0f;
    const float right_w = std::max(300.0f, size.x - left_w - pad * 2.0f - 14.0f);
    ImGui::SetCursorScreenPos(ImVec2(right_x, pos.y + pad));
    ImGui::BeginChild("##SlotInspectorCard", ImVec2(right_w, card_h), ImGuiChildFlags_Borders);

    // Slot 1..9 Selector Chips
    for (int s = 0; s < LVS_MAX_SLOTS; ++s) {
        if (s > 0) ImGui::SameLine();
        char chip[24]{};
        std::snprintf(chip, sizeof(chip), "%s%d",
                      statuses_[size_t(s)].enabled ? "● " : "", s + 1);
        const bool sel     = (inspect_slot_ == s);
        const ImVec4 c_bg  = sel ? pal.accent_blue : (statuses_[size_t(s)].enabled ? pal.accent_green_bg : pal.bg_pill_track);
        const ImVec4 c_fg  = sel ? ImVec4(1, 1, 1, 1) : (statuses_[size_t(s)].enabled ? pal.accent_green_text : pal.text_secondary);
        ImGui::PushID(s);
        if (studio_pill_button("##slot_chip", chip, c_bg, c_fg, nullptr, 28.0f, 44.0f)) {
            inspect_slot_ = s;
        }
        ImGui::PopID();
    }
    ImGui::Separator();

    const int si       = std::clamp(inspect_slot_, 0, LVS_MAX_SLOTS - 1);
    LvsSlotConfig sc   = engine_.slot_config(si);
    const auto& st     = statuses_[size_t(si)];
    bool cfg_changed   = false;
    bool persist_now   = false;

    if (fonts_.medium) ImGui::PushFont(fonts_.medium);
    ImGui::Text(lang_ == UiLang::Uk ? "Налаштування Слота %d" : "Slot %d Configuration", si + 1);
    if (fonts_.medium) ImGui::PopFont();

    ImGui::SameLine();
    bool slot_en = (sc.enabled != 0);
    if (studio_toggle("##slot_en", &slot_en, pal)) {
        sc.enabled = slot_en ? 1u : 0u;
        if (slot_en && sc.video_device_id[0] == '\0' && !hw_cameras_.empty()) {
            copy_cstr(sc.video_device_id, sizeof(sc.video_device_id), hw_cameras_.front().device_id);
        }
        cfg_changed = true;
        persist_now = true;
    }
    ImGui::SameLine();
    if (sc.enabled) {
        const bool is_tx = (st.transmitting != 0u);
        if (studio_pill_button("##insp_tx",
                               is_tx ? (lang_ == UiLang::Uk ? "■ Зупинити TX" : "■ Stop TX")
                                     : (lang_ == UiLang::Uk ? "▶ Запустити TX" : "▶ Start TX"),
                               is_tx ? pal.accent_red_bg : pal.accent_green_bg,
                               is_tx ? pal.accent_red : pal.accent_green_text,
                               nullptr, 27.0f)) {
            toggle_slot_tx(si, now_ms);
            sc = engine_.slot_config(si);
        }
        ImGui::SameLine();
        if (studio_pill_button("##insp_idr", "IDR", pal.btn_secondary_bg, pal.text_primary, &pal.border, 27.0f)) {
            engine_.force_slot_keyframe(si);
            show_toast("IDR / Anchor sent", now_ms);
        }
        ImGui::SameLine();
        if (studio_pill_button("##insp_clr", lang_ == UiLang::Uk ? "Очистити" : "Clear",
                               pal.btn_secondary_bg, pal.text_secondary, &pal.border, 27.0f)) {
            clear_slot(si, now_ms);
            ImGui::EndChild();
            ImGui::PopStyleVar();
            return;
        }
    }

    ImGui::Spacing();
    ImGui::SetNextItemWidth(320.0f);
    if (ImGui::InputText(lang_ == UiLang::Uk ? "Ім'я камери в мережі (OBS / Monitor)" : "Broadcast Camera Name",
                         sc.camera_name, sizeof(sc.camera_name))) {
        cfg_changed       = true;
        cfg_save_pending_ = true;
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) persist_now = true;

    // Physical Video Source Combo
    const char* cur_cam_label = sc.video_device_id[0] ? sc.video_device_id : "(Не обрано)";
    for (const auto& c : hw_cameras_) {
        if (std::strcmp(c.device_id, sc.video_device_id) == 0) {
            cur_cam_label = c.friendly_name;
            break;
        }
    }
    ImGui::SetNextItemWidth(320.0f);
    if (ImGui::BeginCombo(lang_ == UiLang::Uk ? "Фізичне відеоджерело" : "Video Capture Device", cur_cam_label)) {
        for (const auto& c : hw_cameras_) {
            const bool sel = (std::strcmp(c.device_id, sc.video_device_id) == 0);
            if (ImGui::Selectable(c.friendly_name, sel)) {
                copy_cstr(sc.video_device_id, sizeof(sc.video_device_id), c.device_id);
                sc.enabled  = 1u;
                cfg_changed = true;
                persist_now = true;
            }
        }
        ImGui::EndCombo();
    }

    // Resolution & FPS Preset Selectors
    const char* res_labels[3] = {"1920×1080 (Full HD)", "1280×720 (HD)", "640×360 (Low)"};
    int res_idx = (sc.height <= 400) ? 2 : ((sc.height <= 760) ? 1 : 0);
    ImGui::TextColored(pal.text_secondary, "%s", lang_ == UiLang::Uk ? "Роздільність:" : "Resolution:");
    ImGui::SameLine();
    if (studio_segmented("##res_seg", res_labels, 3, &res_idx, pal, 28.0f)) {
        if (res_idx == 0) { sc.width = 1920; sc.height = 1080; }
        else if (res_idx == 1) { sc.width = 1280; sc.height = 720; }
        else { sc.width = 640; sc.height = 360; }
        cfg_changed = true;
        persist_now = true;
    }

    const int kFpsVals[5]      = {60, 50, 30, 25, 24};
    const char* fps_labels[5]  = {"60 fps", "50 fps", "30 fps", "25 fps", "24 fps"};
    int fps_idx                = 0;
    for (int i = 0; i < 5; ++i) {
        if (sc.fps == kFpsVals[i]) { fps_idx = i; break; }
    }
    ImGui::TextColored(pal.text_secondary, "%s", lang_ == UiLang::Uk ? "Частота кадрів:" : "Frame Rate:");
    ImGui::SameLine();
    if (studio_segmented("##fps_seg", fps_labels, 5, &fps_idx, pal, 28.0f)) {
        sc.fps      = kFpsVals[fps_idx];
        cfg_changed = true;
        persist_now = true;
    }

    bool mir = (sc.mirror_horizontal != 0u);
    bool flip180 = (sc.rotation_deg == 180);
    ImGui::TextColored(pal.text_secondary, "%s", lang_ == UiLang::Uk ? "Дзеркало по горизонталі:" : "Mirror Horizontal:");
    ImGui::SameLine();
    if (studio_toggle("##mir_h", &mir, pal)) {
        sc.mirror_horizontal = mir ? 1u : 0u;
        cfg_changed          = true;
        persist_now          = true;
    }
    ImGui::SameLine(0.0f, 18.0f);
    ImGui::TextColored(pal.text_secondary, "%s", lang_ == UiLang::Uk ? "Переворот 180°:" : "Flip 180°:");
    ImGui::SameLine();
    if (studio_toggle("##rot180", &flip180, pal)) {
        sc.rotation_deg = flip180 ? 180 : 0;
        cfg_changed     = true;
        persist_now     = true;
    }

    ImGui::Separator();

    // Audio Source + Gain + VU Meter
    const char* cur_aud_lbl = sc.audio_device_id[0] ? sc.audio_device_id : "none";
    for (const auto& a : hw_audio_) {
        if (std::strcmp(a.device_id, sc.audio_device_id) == 0) {
            cur_aud_lbl = a.friendly_name;
            break;
        }
    }
    ImGui::SetNextItemWidth(320.0f);
    if (ImGui::BeginCombo(lang_ == UiLang::Uk ? "Аудіовхід слота (48 кГц Stereo)" : "Audio Input (48 kHz Stereo)",
                          cur_aud_lbl)) {
        for (const auto& a : hw_audio_) {
            const bool sel = (std::strcmp(a.device_id, sc.audio_device_id) == 0);
            if (ImGui::Selectable(a.friendly_name, sel)) {
                copy_cstr(sc.audio_device_id, sizeof(sc.audio_device_id), a.device_id);
                cfg_changed = true;
                persist_now = true;
            }
        }
        ImGui::EndCombo();
    }

    ImGui::SetNextItemWidth(200.0f);
    if (ImGui::SliderFloat(lang_ == UiLang::Uk ? "Підсилення звуку (дБ)" : "Audio Gain (dB)",
                           &sc.audio_gain_db, -24.0f, 24.0f, "%+.1f dB")) {
        cfg_changed       = true;
        cfg_save_pending_ = true;
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) persist_now = true;
    ImGui::SameLine();
    bool aud_mute = (sc.audio_muted != 0u);
    ImGui::TextColored(pal.text_secondary, "Mute:");
    ImGui::SameLine();
    if (studio_toggle("##aud_mute", &aud_mute, pal)) {
        sc.audio_muted = aud_mute ? 1u : 0u;
        cfg_changed    = true;
        persist_now    = true;
    }
    studio_vu_bar_horizontal(st.audio_peak_dbfs, st.audio_rms_dbfs, 320.0f, 8.0f, pal);

    ImGui::Separator();

    // Protocol & GPU Encoder Controls
    const char* proto_uk[2] = {"ULLC-HE v12.2 (Авто для OBS та Monitor)", "LVSP v1 Push (Прямий UDP потік)"};
    const char* proto_en[2] = {"ULLC-HE v12.2 (Auto OBS & Monitor)", "LVSP v1 Push (Direct UDP)"};
    int pm = int(sc.protocol_mode);
    if (studio_segmented("##proto_seg", lang_ == UiLang::Uk ? proto_uk : proto_en, 2, &pm, pal, 28.0f)) {
        sc.protocol_mode = uint8_t(pm);
        cfg_changed      = true;
        persist_now      = true;
    }

    int pgm_mbps = int(sc.on_air_kbps / 1000u);
    ImGui::SetNextItemWidth(240.0f);
    if (ImGui::SliderInt(lang_ == UiLang::Uk ? "Бітрейт ON AIR (Мбіт/с)" : "ON AIR Bitrate (Mbps)",
                         &pgm_mbps, 6, 65, "%d Mbps")) {
        sc.on_air_kbps    = uint32_t(pgm_mbps * 1000);
        cfg_changed       = true;
        cfg_save_pending_ = true;
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) persist_now = true;

    if (sc.protocol_mode == LVS_PROTO_ULLC_AUTO) {
        int pvw_mbps = int(sc.preview_kbps / 1000u);
        ImGui::SetNextItemWidth(240.0f);
        if (ImGui::SliderInt(lang_ == UiLang::Uk ? "Бітрейт PREVIEW (Мбіт/с)" : "PREVIEW Bitrate (Mbps)",
                             &pvw_mbps, 4, 30, "%d Mbps")) {
            sc.preview_kbps   = uint32_t(pvw_mbps * 1000);
            cfg_changed       = true;
            cfg_save_pending_ = true;
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) persist_now = true;

        // Multi-GPU Selector (e.g. Auto Balance across 2x GTX 1070 Ti vs pinned GPU0 / GPU1)
        std::string cur_gpu_lbl = (lang_ == UiLang::Uk) ? "Авто-баланс Multi-GPU (рекомендовано)" : "Auto Multi-GPU Balance";
        for (const auto& g : hw_gpus_) {
            if (g.index == sc.gpu_device_index) {
                cur_gpu_lbl = "GPU " + std::to_string(g.index) + ": " + g.name;
                break;
            }
        }
        ImGui::SetNextItemWidth(320.0f);
        if (ImGui::BeginCombo(lang_ == UiLang::Uk ? "Відеокарта кодера ULLC-HE" : "ULLC-HE Vulkan GPU",
                              cur_gpu_lbl.c_str())) {
            if (ImGui::Selectable(lang_ == UiLang::Uk ? "Авто-баланс Multi-GPU (рекомендовано)" : "Auto Multi-GPU Balance",
                                  sc.gpu_device_index < 0)) {
                sc.gpu_device_index = -1;
                cfg_changed         = true;
                persist_now         = true;
            }
            for (const auto& g : hw_gpus_) {
                const std::string gl = "GPU " + std::to_string(g.index) + ": " + g.name;
                if (ImGui::Selectable(gl.c_str(), sc.gpu_device_index == g.index)) {
                    sc.gpu_device_index = g.index;
                    cfg_changed         = true;
                    persist_now         = true;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::TextColored(pal.text_muted,
                           "LVSP Port: %u · Stream ID: %u · UUID: %s",
                           unsigned(st.bound_lvsp_port ? st.bound_lvsp_port : sc.preferred_lvsp_port),
                           unsigned(st.stream_id), st.camera_uuid);
    } else {
        const char* cdc_lbl[3] = {"LanVid DCT (< 2 ms)", "Hardware H.264", "Hardware HEVC"};
        int ci_sel             = int(sc.lvsp_codec);
        if (studio_segmented("##lvsp_cdc", cdc_lbl, 3, &ci_sel, pal, 28.0f)) {
            sc.lvsp_codec = uint8_t(ci_sel);
            cfg_changed   = true;
            persist_now   = true;
        }
        const char* prof_lbl[2] = {
            lang_ == UiLang::Uk ? "Сцена / Ультранизька (<= 20 мс)" : "Stage ULL (<= 20 ms)",
            lang_ == UiLang::Uk ? "Ефір HQ / Макс. якість (<= 100 мс)" : "Broadcast HQ (<= 100 ms)",
        };
        int prof_sel = (sc.pipeline_profile != 0u) ? 1 : 0;
        if (studio_segmented("##lvsp_prof", prof_lbl, 2, &prof_sel, pal, 28.0f)) {
            sc.pipeline_profile = uint8_t(prof_sel);
            cfg_changed         = true;
            persist_now         = true;
        }
        bool gimbal_on = (sc.gimbal_mode != 0u);
        if (ImGui::Checkbox(lang_ == UiLang::Uk ? "На стабілізаторі / штативі (без EIS-кропу)"
                                                : "Gimbal / Tripod (No EIS Crop)",
                            &gimbal_on)) {
            sc.gimbal_mode = gimbal_on ? 1u : 0u;
            cfg_changed    = true;
            persist_now    = true;
        }
        ImGui::SetNextItemWidth(200.0f);
        if (ImGui::InputText(lang_ == UiLang::Uk ? "IP приймача (Monitor)" : "Receiver IP",
                             sc.dest_ip, sizeof(sc.dest_ip))) {
            cfg_changed       = true;
            cfg_save_pending_ = true;
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) persist_now = true;
        ImGui::SameLine();
        int dport = int(sc.dest_port);
        ImGui::SetNextItemWidth(100.0f);
        if (ImGui::InputInt("UDP Port", &dport, 0, 0)) {
            sc.dest_port      = static_cast<uint16_t>(std::clamp(dport, 1024, 65535));
            cfg_changed       = true;
            cfg_save_pending_ = true;
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) persist_now = true;
        const bool disc_busy = discovery_in_flight_.load(std::memory_order_acquire);
        if (studio_pill_button("##scan_rx",
                               disc_busy
                                   ? (lang_ == UiLang::Uk ? "Пошук у LAN…" : "Scanning LAN…")
                                   : (lang_ == UiLang::Uk ? "Знайти приймачі LanVid у мережі" : "Scan LAN Receivers"),
                               pal.accent_blue_bg, pal.accent_blue_text, nullptr, 26.0f) && !disc_busy) {
            request_discovery_scan_async();
        }
        for (size_t pi = 0; pi < discovered_receivers_.size(); ++pi) {
            const auto& pr = discovered_receivers_[pi];
            char plbl[192]{};
            std::snprintf(plbl, sizeof(plbl), "→ %s (%s:%u)", pr.name, pr.ip, unsigned(pr.port));
            ImGui::PushID(int(pi));
            if (ImGui::Selectable(plbl)) {
                copy_cstr(sc.dest_ip, sizeof(sc.dest_ip), pr.ip);
                sc.dest_port = pr.port ? pr.port : 5006u;
                cfg_changed  = true;
                persist_now  = true;
            }
            ImGui::PopID();
        }
    }

    if (cfg_changed) {
        cfg_.slots[si] = sc;
        engine_.configure_slot(si, sc);
    }
    if ((persist_now || (cfg_save_pending_ && !ImGui::IsAnyItemActive())) && !ephemeral_) {
        (void)engine_.save_config();
        cfg_save_pending_ = false;
    }

    ImGui::EndChild();
    ImGui::PopStyleVar();
}

void SenderApp::render_telemetry_tab(const StudioPalette& pal, ImVec2 pos, ImVec2 size, uint64_t now_ms) {
    const float pad = 16.0f;
    ImGui::SetCursorScreenPos(ImVec2(pos.x + pad, pos.y + pad));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 14.0f));

    // 4 KPI Cards Row
    const float gap   = 12.0f;
    const float kpi_w = (size.x - pad * 2.0f - gap * 3.0f) / 4.0f;
    const float kpi_h = 92.0f;

    auto draw_kpi = [&](int idx, const char* title, const char* big, const char* sub, const ImVec4& accent) {
        ImGui::SetCursorScreenPos(ImVec2(pos.x + pad + float(idx) * (kpi_w + gap), pos.y + pad));
        char cid[32]{};
        std::snprintf(cid, sizeof(cid), "##kpi_%d", idx);
        ImGui::BeginChild(cid, ImVec2(kpi_w, kpi_h), ImGuiChildFlags_Borders);
        ImGui::TextColored(pal.text_secondary, "%s", title);
        if (fonts_.kpi) ImGui::PushFont(fonts_.kpi);
        ImGui::TextColored(accent, "%s", big);
        if (fonts_.kpi) ImGui::PopFont();
        ImGui::TextColored(pal.text_muted, "%s", sub);
        ImGui::EndChild();
    };

    char b0[64]{}, s0[64]{}, b1[64]{}, s1[64]{}, b2[64]{}, s2[64]{}, b3[64]{}, s3[64]{};
    std::snprintf(b0, sizeof(b0), "%.1f Mbps", tel_.total_bitrate_mbps);
    std::snprintf(s0, sizeof(s0), "LAN IP: %s", tel_.local_lan_ip);
    std::snprintf(b1, sizeof(b1), "%d / 9", tel_.streaming_slots);
    std::snprintf(s1, sizeof(s1), "PGM ON AIR: %d · Enabled: %d", tel_.program_on_air_slots, tel_.active_slots);
    std::snprintf(b2, sizeof(b2), "%.2f ms", tel_.max_encode_ms);
    std::snprintf(s2, sizeof(s2), "GPUs: %d (%s)", tel_.gpu_count, tel_.primary_gpu_name);
    std::snprintf(b3, sizeof(b3), "%llu", static_cast<unsigned long long>(tel_.total_packets_sent));
    std::snprintf(s3, sizeof(s3), "Frames: %llu", static_cast<unsigned long long>(tel_.total_frames_encoded));

    draw_kpi(0, lang_ == UiLang::Uk ? "Вихідний бітрейт (9 слотів)" : "Total Wire Bitrate", b0, s0, pal.accent_blue_text);
    draw_kpi(1, lang_ == UiLang::Uk ? "Активні потоки в ефірі" : "Streaming Slots", b1, s1, pal.accent_green_text);
    draw_kpi(2, lang_ == UiLang::Uk ? "Макс. час GPU-кодера" : "Max GPU Encode Time", b2, s2, pal.accent_amber);
    draw_kpi(3, lang_ == UiLang::Uk ? "UDP пакетів відправлено" : "Total UDP Packets", b3, s3, pal.text_primary);

    // Diagnostics Flight Recorder Bar (Status Indicator + Policy Toggle + .lvdiag Export)
    const float diag_y = pos.y + pad + kpi_h + 12.0f;
    const float diag_h = 52.0f;
    ImGui::SetCursorScreenPos(ImVec2(pos.x + pad, diag_y));
    ImGui::BeginChild("##DiagFlightRecorderCard", ImVec2(size.x - pad * 2.0f, diag_h), ImGuiChildFlags_Borders);
    {
        bool diag_enabled = (lv_diag_is_enabled_fast() != 0);
        const LvDiagGlobalState* dst = lv_diag_state();
        const uint64_t ev_cnt = (dst && dst->mmap_file)
                                    ? lv_diag_atomic_load_u64_relaxed(&dst->mmap_file->header.write_seq)
                                    : 0ULL;
        const uint64_t frz_cnt = (dst && dst->mmap_file)
                                     ? lv_diag_atomic_load_u64_relaxed(&dst->mmap_file->header.ui_freeze_count)
                                     : 0ULL;

        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(diag_enabled ? pal.accent_green_text : pal.text_muted,
                           diag_enabled
                               ? (lang_ == UiLang::Uk ? "● Діагностика АКТИВНА (подій: %llu, фрізів UI: %llu)"
                                                      : "● Diagnostics ACTIVE (events: %llu, UI freezes: %llu)")
                               : (lang_ == UiLang::Uk ? "○ Діагностика вимкнена (0 записів на диск)"
                                                      : "○ Diagnostics OFF (0 disk writes)"),
                           static_cast<unsigned long long>(ev_cnt),
                           static_cast<unsigned long long>(frz_cnt));

        ImGui::SameLine(0.0f, 18.0f);
        if (studio_toggle("##diag_policy_tgl", &diag_enabled, pal)) {
            (void)lv_diag_set_policy_enabled(diag_enabled ? 1 : 0);
            show_toast(diag_enabled
                           ? (lang_ == UiLang::Uk ? "Запис діагностики увімкнено" : "Diagnostics recording enabled")
                           : (lang_ == UiLang::Uk ? "Запис діагностики вимкнено" : "Diagnostics recording disabled"),
                       now_ms);
        }

        const char* exp_lbl = (lang_ == UiLang::Uk)
                                  ? "Експортувати діагностику (.lvdiag)"
                                  : "Export Diagnostics (.lvdiag)";
        const float exp_w = ImGui::CalcTextSize(exp_lbl).x + 28.0f;
        const float avail_right = ImGui::GetWindowContentRegionMax().x;
        if (avail_right > exp_w + 16.0f) {
            ImGui::SameLine(avail_right - exp_w);
        } else {
            ImGui::SameLine();
        }
        if (studio_pill_button("##export_lvdiag", exp_lbl, pal.accent_blue_bg, pal.accent_blue_text,
                               &pal.accent_blue, 26.0f, exp_w)) {
            export_diagnostics_report(now_ms);
        }
    }
    ImGui::EndChild();

    // 9-Slot Live Studio Telemetry Table
    const float tbl_y = diag_y + diag_h + 12.0f;
    const float tbl_h = std::max(160.0f, size.y - (kpi_h + diag_h + pad * 2.0f + 24.0f));
    ImGui::SetCursorScreenPos(ImVec2(pos.x + pad, tbl_y));
    ImGui::BeginChild("##TelTableCard", ImVec2(size.x - pad * 2.0f, tbl_h), ImGuiChildFlags_Borders);

    if (fonts_.medium) ImGui::PushFont(fonts_.medium);
    ImGui::TextUnformatted(lang_ == UiLang::Uk ? "Жива телеметрія всіх 9 слотів передавача" : "Live 9-Slot Transmitter Telemetry");
    if (fonts_.medium) ImGui::PopFont();
    ImGui::Separator();

    if (ImGui::BeginTable("##SlotsTelTbl", 8, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Слот", ImGuiTableColumnFlags_WidthFixed, 54.0f);
        ImGui::TableSetupColumn("Назва в мережі");
        ImGui::TableSetupColumn("Фізичний пристрій");
        ImGui::TableSetupColumn("Стан / Tally");
        ImGui::TableSetupColumn("Кодер / GPU");
        ImGui::TableSetupColumn("Режим");
        ImGui::TableSetupColumn("Трафік / Час");
        ImGui::TableSetupColumn("Приймач / Порт");
        ImGui::TableHeadersRow();

        for (int i = 0; i < LVS_MAX_SLOTS; ++i) {
            const auto& st = statuses_[size_t(i)];
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::Text("#%d", i + 1);
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(st.enabled ? st.camera_name : "-");
            ImGui::TableSetColumnIndex(2);
            ImGui::TextColored(pal.text_secondary, "%s", st.enabled ? st.physical_device_name : "(Вільний слот)");
            ImGui::TableSetColumnIndex(3);
            if (!st.enabled) {
                ImGui::TextColored(pal.text_muted, "OFF");
            } else if (st.run_state == LVS_SLOT_ERROR) {
                ImGui::TextColored(pal.accent_amber, "%s", lang_ == UiLang::Uk ? "ДЖЕРЕЛО НЕДОСТУПНЕ" : "SOURCE UNAVAILABLE");
            } else if (st.run_state == LVS_SLOT_RECONNECTING) {
                ImGui::TextColored(pal.accent_amber, "RECONNECTING");
            } else if (st.run_state == LVS_SLOT_STREAMING) {
                ImGui::TextColored(st.tally_state == LVS_TALLY_PROGRAM ? pal.accent_red : pal.accent_green_text,
                                   "%s", st.tally_state == LVS_TALLY_PROGRAM ? "ON AIR (PGM)" : "PREVIEW (PVW)");
            } else if (st.transmitting) {
                ImGui::TextColored(pal.accent_blue_text, "LAN STANDBY");
            } else {
                ImGui::TextColored(pal.text_muted, "PAUSED");
            }
            ImGui::TableSetColumnIndex(4);
            ImGui::TextUnformatted(st.encoder_label);
            ImGui::TableSetColumnIndex(5);
            if (st.enabled) {
                ImGui::Text("%dx%d @ %.0f (%s)", st.encode_width, st.encode_height,
                            st.encode_fps > 0.5f ? st.encode_fps : st.capture_fps, st.capture_format);
            } else {
                ImGui::TextUnformatted("-");
            }
            ImGui::TableSetColumnIndex(6);
            if (st.run_state == LVS_SLOT_STREAMING) {
                ImGui::Text("%.2f Mbps · %.2f ms", st.bitrate_mbps, st.encode_ms);
            } else {
                ImGui::TextUnformatted("0.00 Mbps");
            }
            ImGui::TableSetColumnIndex(7);
            if (st.receiver_ip[0] != '\0') {
                ImGui::Text("%s:%u", st.receiver_ip, unsigned(st.dest_udp_port));
            } else if (st.bound_lvsp_port > 0) {
                ImGui::Text("LVSP TCP :%u", unsigned(st.bound_lvsp_port));
            } else {
                ImGui::TextUnformatted("-");
            }
        }
        ImGui::EndTable();
    }

    ImGui::EndChild();
    ImGui::PopStyleVar();
}

void SenderApp::render_toast_overlay(const StudioPalette& pal, uint64_t now_ms) {
    if (toast_msg_.empty() || now_ms >= toast_until_ms_) return;
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    const ImVec2 tsz  = ImGui::CalcTextSize(toast_msg_.c_str());
    const float w     = std::min(disp.x - 40.0f, tsz.x + 28.0f);
    const float h     = 34.0f;
    const ImVec2 p0((disp.x - w) * 0.5f, disp.y - h - 22.0f);
    const ImVec2 p1(p0.x + w, p0.y + h);

    ImDrawList* dl  = ImGui::GetForegroundDrawList();
    const ImVec4 bg = toast_err_ ? pal.accent_red_bg : pal.bg_card;
    const ImVec4 br = toast_err_ ? pal.accent_red : pal.accent_blue;
    dl->AddRectFilled(p0, p1, to_u32(bg), 10.0f);
    dl->AddRect(p0, p1, to_u32(br), 10.0f);
    dl->AddText(ImVec2(p0.x + 14.0f, p0.y + (h - tsz.y) * 0.5f), to_u32(pal.text_primary), toast_msg_.c_str());
}

}  // namespace lvs::ui
