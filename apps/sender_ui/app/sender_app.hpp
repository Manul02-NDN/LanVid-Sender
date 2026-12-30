#pragma once
// LanVid Sender — 9-Camera Physical Capture & LanVid Studio UI Application (`3x3` / `2x2` / `Solo`)

#include <SDL3/SDL.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <lanvid/lanvid_sdk.h>

#include "app/preview_texture.hpp"
#include "lanvid_sender/sender_engine.hpp"
#include "theme/studio_theme.hpp"

#if defined(_WIN32)
struct ID3D11Device;
struct ID3D11DeviceContext;
#endif

namespace lvs::ui {

struct LaunchOptions {
    UiThemeMode theme           = UiThemeMode::Dark;
    UiLang      lang            = UiLang::Uk;
    bool        demo_9cam       = false;
    bool        ephemeral_cfg   = false;
};

class SenderApp {
public:
    SenderApp() = default;
    ~SenderApp() { shutdown(); }

    SenderApp(const SenderApp&) = delete;
    SenderApp& operator=(const SenderApp&) = delete;

    bool init(SDL_Window* win, SDL_Renderer* renderer, const LaunchOptions& opts);
    void shutdown();

#if defined(_WIN32)
    void set_d3d11_context(ID3D11Device* dev, ID3D11DeviceContext* ctx);
#endif

    void set_fonts(const StudioFonts& f) noexcept { fonts_ = f; }
    void handle_sdl_event(const SDL_Event& ev, uint64_t now_ms);
    void tick_and_render(uint64_t now_ms);

    // Headless UI test hooks (no background hardware/network threads)
    void init_headless_for_test(const std::vector<LvsPhysicalCameraInfo>& fake_cams);
    bool slot_enabled_for_test(int slot_idx) const noexcept;
    std::string slot_device_id_for_test(int slot_idx) const;
    int popup_slot_for_test() const noexcept { return popup_slot_; }
    bool quick_assign_popup_open_for_test() const noexcept { return quick_assign_popup_open_; }

private:
    void request_hardware_refresh_async();
    void request_discovery_scan_async();
    void poll_async_results(uint64_t now_ms);
    void export_diagnostics_report(uint64_t now_ms);
    void open_preset_dialog(uint64_t now_ms);
    void save_preset_dialog(uint64_t now_ms, bool force_save_as);
    bool load_preset_from_path(const std::string& utf8_path, uint64_t now_ms);
    void open_presets_folder(uint64_t now_ms);
    void update_window_title() const;
    void* native_window_hwnd() const noexcept;
    void assign_device_to_slot(int slot_idx, const std::string& device_id, const std::string& friendly_name,
                               uint64_t now_ms);
    void clear_slot(int slot_idx, uint64_t now_ms);
    void toggle_slot_tx(int slot_idx, uint64_t now_ms);
    void set_fullscreen(bool fs);
    void show_toast(const std::string& msg, uint64_t now_ms, bool is_err = false);

    void render_top_bar(const StudioPalette& pal, uint64_t now_ms);
    void render_live_grid_tab(const StudioPalette& pal, ImVec2 canvas_pos, ImVec2 canvas_size, uint64_t now_ms);
    void render_single_tile(int slot_idx, ImVec2 p0, ImVec2 p1, bool is_solo,
                            const StudioPalette& pal, uint64_t now_ms);
    void render_cameras_and_slots_tab(const StudioPalette& pal, ImVec2 pos, ImVec2 size, uint64_t now_ms);
    void render_telemetry_tab(const StudioPalette& pal, ImVec2 pos, ImVec2 size, uint64_t now_ms);
    void render_toast_overlay(const StudioPalette& pal, uint64_t now_ms);

    SDL_Window*   window_   = nullptr;
    SDL_Renderer* renderer_ = nullptr;
#if defined(_WIN32)
    ID3D11Device*        d3d_dev_ = nullptr;
    ID3D11DeviceContext* d3d_ctx_ = nullptr;
#endif

    StudioFonts   fonts_{};
    UiThemeMode   theme_       = UiThemeMode::Dark;
    UiLang        lang_        = UiLang::Uk;
    float         ui_scale_    = 1.0f;
    bool          theme_dirty_ = true;
    bool          fullscreen_  = false;
    bool          ephemeral_   = false;

    SenderTab     tab_         = SenderTab::LiveGrid;
    GridViewMode  grid_mode_   = GridViewMode::Grid3x3;
    int           solo_slot_   = 0;
    int           inspect_slot_= 0;
    int           popup_slot_  = -1;
    bool          pending_open_add_camera_popup_ = false;
    bool          quick_assign_popup_open_       = false;
    bool          headless_test_mode_            = false;

    lvs::SenderEngine                             engine_;
    LvsEngineConfig                               cfg_{};
    LvsEngineTelemetry                            tel_{};
    std::array<LvsSlotStatus, LVS_MAX_SLOTS>      statuses_{};
    std::array<PreviewTexture, LVS_MAX_SLOTS>     textures_{};

    std::vector<LvsPhysicalCameraInfo>            hw_cameras_;
    std::vector<LvsAudioInputInfo>                hw_audio_;
    std::vector<LvsGpuDeviceInfo>                 hw_gpus_;
    std::vector<LvNetInterfaceInfo>               hw_nics_;
    std::vector<LV_DiscoveredPeer>                discovered_receivers_;

    uint64_t            last_tel_poll_ms_ = 0;
    std::deque<float>   hist_mbps_;
    std::deque<float>   hist_enc_ms_;

    std::string         toast_msg_;
    uint64_t            toast_until_ms_   = 0;
    bool                toast_err_        = false;
    bool                cfg_save_pending_ = false;
    std::string         active_preset_path_;
    std::string         active_preset_name_;

    // Async background workers (zero UI-thread blocking for HW enum, LAN discovery, engine start/stop)
    std::mutex                        async_mu_;
    std::atomic<bool>                 hw_refresh_in_flight_{false};
    std::atomic<bool>                 hw_refresh_ready_{false};
    std::atomic<bool>                 discovery_in_flight_{false};
    std::atomic<bool>                 discovery_ready_{false};
    std::atomic<bool>                 engine_starting_{false};
    std::atomic<bool>                 auto_populate_on_first_hw_{false};
    std::vector<LvsPhysicalCameraInfo> staged_cameras_;
    std::vector<LvsAudioInputInfo>     staged_audio_;
    std::vector<LvsGpuDeviceInfo>      staged_gpus_;
    std::vector<LvNetInterfaceInfo>    staged_nics_;
    std::vector<LV_DiscoveredPeer>     staged_receivers_;
    std::thread                        hw_thread_;
    std::thread                        discovery_thread_;
    std::thread                        engine_start_thread_;
};

}  // namespace lvs::ui
