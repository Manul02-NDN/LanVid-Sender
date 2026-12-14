#pragma once
// LanVid Studio UI Theme (Dark & Light Palettes, Ukrainian Cyrillic + Latin HiDPI Fonts, Studio Widgets)

#include <imgui.h>
#include <cstdint>

namespace lvs::ui {

enum class UiThemeMode : uint8_t { Dark = 0, Light = 1 };
enum class UiLang : uint8_t { Uk = 0, En = 1 };
enum class GridViewMode : uint8_t { Grid3x3 = 0, Grid2x2 = 1, Solo = 2 };
enum class SenderTab : uint8_t { LiveGrid = 0, CamerasAndSlots = 1, Telemetry = 2 };

struct StudioPalette {
    ImVec4 bg_canvas;
    ImVec4 bg_topbar;
    ImVec4 bg_card;
    ImVec4 bg_card_hover;
    ImVec4 bg_inset;
    ImVec4 bg_pill_track;
    ImVec4 bg_pill_active;
    ImVec4 border;
    ImVec4 border_subtle;

    ImVec4 text_primary;
    ImVec4 text_secondary;
    ImVec4 text_muted;

    ImVec4 accent_blue;
    ImVec4 accent_blue_bg;
    ImVec4 accent_blue_text;

    ImVec4 accent_green;
    ImVec4 accent_green_bg;
    ImVec4 accent_green_text;

    ImVec4 accent_amber;
    ImVec4 accent_amber_bg;
    ImVec4 accent_red;
    ImVec4 accent_red_bg;

    ImVec4 btn_primary_bg;
    ImVec4 btn_primary_hover;
    ImVec4 btn_primary_text;

    ImVec4 btn_secondary_bg;
    ImVec4 btn_secondary_hover;

    ImVec4 toggle_off_bg;
    ImVec4 toggle_knob;
    ImVec4 hud_scrim;

    bool is_dark = true;
};

#ifdef small
#undef small
#endif

struct StudioFonts {
    ImFont* regular = nullptr;
    ImFont* small   = nullptr;
    ImFont* medium  = nullptr;
    ImFont* title   = nullptr;
    ImFont* kpi     = nullptr;
};

const StudioPalette& get_palette(UiThemeMode mode) noexcept;
void apply_imgui_theme(const StudioPalette& pal, float scale);
StudioFonts load_studio_fonts(float pixel_density);

inline ImU32 to_u32(const ImVec4& c) noexcept {
    return ImGui::ColorConvertFloat4ToU32(c);
}

inline ImU32 with_alpha(const ImVec4& c, float a) noexcept {
    return ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, a));
}

// Studio UI reusable controls
bool studio_toggle(const char* id, bool* value, const StudioPalette& pal);
bool studio_segmented(const char* id, const char* const* labels, int count, int* current,
                      const StudioPalette& pal, float height = 30.0f);
bool studio_pill_button(const char* id, const char* label, const ImVec4& bg, const ImVec4& fg,
                        const ImVec4* border = nullptr, float height = 28.0f, float min_w = 0.0f);
void studio_vu_bar_horizontal(float peak_dbfs, float rms_dbfs, float width, float height,
                              const StudioPalette& pal);

}  // namespace lvs::ui
