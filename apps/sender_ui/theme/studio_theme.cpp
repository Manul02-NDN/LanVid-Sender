#include "theme/studio_theme.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include <vector>

namespace lvs::ui {

namespace {

constexpr ImVec4 hex(uint32_t rgb, float a = 1.0f) {
    return ImVec4(float((rgb >> 16) & 0xFFu) / 255.0f,
                  float((rgb >> 8) & 0xFFu) / 255.0f,
                  float(rgb & 0xFFu) / 255.0f, a);
}

StudioPalette make_dark_palette() {
    StudioPalette p{};
    p.is_dark            = true;
    p.bg_canvas          = hex(0x1F1F1F);
    p.bg_topbar          = hex(0x1B1B1D);
    p.bg_card            = hex(0x262628);
    p.bg_card_hover      = hex(0x2E2E32);
    p.bg_inset           = hex(0x171719);
    p.bg_pill_track      = hex(0x2B2B2E);
    p.bg_pill_active     = hex(0x434448);
    p.border             = hex(0x35353A);
    p.border_subtle      = hex(0x2C2C30);
    p.text_primary       = hex(0xF2F2F7);
    p.text_secondary     = hex(0xA8A8AE);
    p.text_muted         = hex(0x78787E);
    p.accent_blue        = hex(0x6490E2);
    p.accent_blue_bg     = hex(0x25334A);
    p.accent_blue_text   = hex(0x88B2FF);
    p.accent_green       = hex(0x68CE67);
    p.accent_green_bg    = hex(0x1E3524);
    p.accent_green_text  = hex(0x68CE67);
    p.accent_amber       = hex(0xE5A043);
    p.accent_amber_bg    = hex(0x3D2E1B);
    p.accent_red         = hex(0xF25F5C);
    p.accent_red_bg      = hex(0x3D2223);
    p.btn_primary_bg     = hex(0xECECEF);
    p.btn_primary_hover  = hex(0xFFFFFF);
    p.btn_primary_text   = hex(0x18181A);
    p.btn_secondary_bg   = hex(0x2B2B2E);
    p.btn_secondary_hover= hex(0x37373C);
    p.toggle_off_bg      = hex(0x3B3B40);
    p.toggle_knob        = hex(0xFFFFFF);
    p.hud_scrim          = hex(0x131316, 0.84f);
    return p;
}

StudioPalette make_light_palette() {
    StudioPalette p{};
    p.is_dark            = false;
    p.bg_canvas          = hex(0xF3F3F6);
    p.bg_topbar          = hex(0xFAFAFC);
    p.bg_card            = hex(0xFFFFFF);
    p.bg_card_hover      = hex(0xF6F6FA);
    p.bg_inset           = hex(0xEFEFF4);
    p.bg_pill_track      = hex(0xE6E6EC);
    p.bg_pill_active     = hex(0xFFFFFF);
    p.border             = hex(0xDCDCE2);
    p.border_subtle      = hex(0xE8E8EE);
    p.text_primary       = hex(0x1C1C1E);
    p.text_secondary     = hex(0x525258);
    p.text_muted         = hex(0x84848C);
    p.accent_blue        = hex(0x3478F6);
    p.accent_blue_bg     = hex(0xE5EFFD);
    p.accent_blue_text   = hex(0x2362D6);
    p.accent_green       = hex(0x2AA844);
    p.accent_green_bg    = hex(0xE2F6E7);
    p.accent_green_text  = hex(0x1F8A36);
    p.accent_amber       = hex(0xC97D16);
    p.accent_amber_bg    = hex(0xFDF0DC);
    p.accent_red         = hex(0xDF3F3B);
    p.accent_red_bg      = hex(0xFDE6E6);
    p.btn_primary_bg     = hex(0x1C1C1E);
    p.btn_primary_hover  = hex(0x303034);
    p.btn_primary_text   = hex(0xFFFFFF);
    p.btn_secondary_bg   = hex(0xEFEFF4);
    p.btn_secondary_hover= hex(0xE3E3EA);
    p.toggle_off_bg      = hex(0xCFCFD6);
    p.toggle_knob        = hex(0xFFFFFF);
    p.hud_scrim          = hex(0x141416, 0.78f);
    return p;
}

std::string find_system_cyrillic_font() {
    namespace fs = std::filesystem;
    const std::vector<const char*> candidates = {
#if defined(__APPLE__)
        "/System/Library/Fonts/SFNS.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        "/System/Library/Fonts/Helvetica.ttc",
#elif defined(_WIN32)
        "C:/Windows/Fonts/segoeui.ttf",
        "C:/Windows/Fonts/arial.ttf",
#else
        "/usr/share/fonts/truetype/inter/Inter-Regular.ttf",
        "/usr/share/fonts/truetype/ubuntu/Ubuntu-R.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
#endif
    };
    for (const char* p : candidates) {
        std::error_code ec;
        if (fs::exists(p, ec)) return std::string(p);
    }
    return {};
}

}  // namespace

const StudioPalette& get_palette(UiThemeMode mode) noexcept {
    static const StudioPalette kDark  = make_dark_palette();
    static const StudioPalette kLight = make_light_palette();
    return (mode == UiThemeMode::Light) ? kLight : kDark;
}

void apply_imgui_theme(const StudioPalette& pal, float scale) {
    ImGuiStyle& st       = ImGui::GetStyle();
    st                   = ImGuiStyle();
    st.WindowPadding     = ImVec2(0.0f, 0.0f);
    st.FramePadding      = ImVec2(10.0f, 6.0f);
    st.CellPadding       = ImVec2(8.0f, 6.0f);
    st.ItemSpacing       = ImVec2(8.0f, 8.0f);
    st.ItemInnerSpacing  = ImVec2(6.0f, 4.0f);
    st.ScrollbarSize     = 10.0f;
    st.GrabMinSize       = 14.0f;
    st.WindowRounding    = 0.0f;
    st.ChildRounding     = 12.0f;
    st.FrameRounding     = 8.0f;
    st.PopupRounding     = 10.0f;
    st.ScrollbarRounding = 6.0f;
    st.GrabRounding      = 8.0f;
    st.TabRounding       = 8.0f;
    st.WindowBorderSize  = 0.0f;
    st.ChildBorderSize   = 1.0f;
    st.PopupBorderSize   = 1.0f;
    st.FrameBorderSize   = 1.0f;

    auto& c                          = st.Colors;
    c[ImGuiCol_Text]                 = pal.text_primary;
    c[ImGuiCol_TextDisabled]         = pal.text_muted;
    c[ImGuiCol_WindowBg]             = pal.bg_canvas;
    c[ImGuiCol_ChildBg]              = pal.bg_card;
    c[ImGuiCol_PopupBg]              = pal.bg_card;
    c[ImGuiCol_Border]               = pal.border;
    c[ImGuiCol_BorderShadow]         = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_FrameBg]              = pal.bg_inset;
    c[ImGuiCol_FrameBgHovered]       = pal.bg_card_hover;
    c[ImGuiCol_FrameBgActive]        = pal.bg_pill_active;
    c[ImGuiCol_ScrollbarBg]          = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab]        = pal.border;
    c[ImGuiCol_ScrollbarGrabHovered] = pal.text_muted;
    c[ImGuiCol_ScrollbarGrabActive]  = pal.text_secondary;
    c[ImGuiCol_CheckMark]            = pal.accent_blue;
    c[ImGuiCol_SliderGrab]           = pal.accent_blue;
    c[ImGuiCol_SliderGrabActive]     = pal.accent_green;
    c[ImGuiCol_Button]               = pal.btn_secondary_bg;
    c[ImGuiCol_ButtonHovered]        = pal.btn_secondary_hover;
    c[ImGuiCol_ButtonActive]         = pal.bg_pill_active;
    c[ImGuiCol_Header]               = pal.bg_pill_track;
    c[ImGuiCol_HeaderHovered]        = pal.bg_card_hover;
    c[ImGuiCol_HeaderActive]         = pal.bg_pill_active;
    c[ImGuiCol_Separator]            = pal.border_subtle;

    st.ScaleAllSizes(std::clamp(scale, 0.75f, 1.50f));
}

StudioFonts load_studio_fonts(float pixel_density) {
    StudioFonts fonts{};
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();

    const float density     = std::clamp(pixel_density, 1.0f, 3.0f);
    const std::string fpath = find_system_cyrillic_font();
    std::string sym_path;
#if defined(_WIN32)
    {
        std::error_code ec;
        if (std::filesystem::exists("C:/Windows/Fonts/seguisym.ttf", ec)) sym_path = "C:/Windows/Fonts/seguisym.ttf";
    }
#elif defined(__APPLE__)
    {
        std::error_code ec;
        if (std::filesystem::exists("/System/Library/Fonts/Apple Symbols.ttf", ec)) sym_path = "/System/Library/Fonts/Apple Symbols.ttf";
    }
#else
    {
        std::error_code ec;
        if (std::filesystem::exists("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", ec)) sym_path = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf";
    }
#endif
    static ImVector<ImWchar> s_base_ranges;
    static ImVector<ImWchar> s_sym_ranges;
    if (s_base_ranges.empty()) {
        static const ImWchar kExtra[] = {
            0x00A0, 0x00FF,
            0x0400, 0x052F,
            0x2010, 0x205E,
            0x2100, 0x218F,
            0x2190, 0x21FF,
            0x2200, 0x22FF,
            0x2300, 0x23FF,
            0x25A0, 0x25FF,
            0x2600, 0x27BF,
            0,
        };
        ImFontGlyphRangesBuilder bb;
        bb.AddRanges(io.Fonts->GetGlyphRangesDefault());
        bb.AddRanges(io.Fonts->GetGlyphRangesCyrillic());
        bb.AddRanges(kExtra);
        bb.BuildRanges(&s_base_ranges);

        static const ImWchar kSymOnly[] = {
            0x2010, 0x205E,
            0x2100, 0x218F,
            0x2190, 0x21FF,
            0x2200, 0x22FF,
            0x2300, 0x23FF,
            0x25A0, 0x25FF,
            0x2600, 0x27BF,
            0,
        };
        ImFontGlyphRangesBuilder sb;
        sb.AddRanges(kSymOnly);
        sb.BuildRanges(&s_sym_ranges);
    }

    auto add_f = [&](float px) -> ImFont* {
        ImFontConfig cfg;
        cfg.OversampleH       = 2;
        cfg.OversampleV       = 2;
        cfg.PixelSnapH        = true;
        cfg.RasterizerDensity = density;
        if (!fpath.empty()) {
            if (ImFont* f = io.Fonts->AddFontFromFileTTF(fpath.c_str(), px, &cfg, s_base_ranges.Data)) {
                if (!sym_path.empty()) {
                    ImFontConfig scfg;
                    scfg.MergeMode         = true;
                    scfg.OversampleH       = 2;
                    scfg.OversampleV       = 2;
                    scfg.PixelSnapH        = true;
                    scfg.RasterizerDensity = density;
                    io.Fonts->AddFontFromFileTTF(sym_path.c_str(), px, &scfg, s_sym_ranges.Data);
                }
                return f;
            }
        }
        cfg.SizePixels = px;
        return io.Fonts->AddFontDefault(&cfg);
    };

    fonts.regular  = add_f(14.0f);
    fonts.small    = add_f(12.0f);
    fonts.medium   = add_f(16.0f);
    fonts.title    = add_f(24.0f);
    fonts.kpi      = add_f(26.0f);
    io.FontDefault = fonts.regular;
    return fonts;
}

bool studio_toggle(const char* id, bool* value, const StudioPalette& pal) {
    ImGui::PushID(id);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float w   = 38.0f;
    const float h   = 21.0f;
    ImGui::InvisibleButton("##tgl", ImVec2(w, h));
    bool changed = false;
    if (ImGui::IsItemClicked()) {
        *value  = !*value;
        changed = true;
    }
    ImDrawList* dl    = ImGui::GetWindowDrawList();
    const ImVec4 bg   = *value ? pal.accent_green : pal.toggle_off_bg;
    dl->AddRectFilled(p0, ImVec2(p0.x + w, p0.y + h), to_u32(bg), h * 0.5f);
    const float r     = (h - 5.0f) * 0.5f;
    const float cx    = *value ? (p0.x + w - r - 2.5f) : (p0.x + r + 2.5f);
    dl->AddCircleFilled(ImVec2(cx, p0.y + h * 0.5f), r, to_u32(pal.toggle_knob));
    ImGui::PopID();
    return changed;
}

bool studio_segmented(const char* id, const char* const* labels, int count, int* current,
                      const StudioPalette& pal, float height) {
    if (count <= 0) return false;
    ImGui::PushID(id);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p0 = ImGui::GetCursorScreenPos();

    float total_w = 6.0f;
    std::vector<float> seg_w(size_t(count), 0.0f);
    for (int i = 0; i < count; ++i) {
        seg_w[size_t(i)] = ImGui::CalcTextSize(labels[i]).x + 24.0f;
        total_w += seg_w[size_t(i)];
    }

    dl->AddRectFilled(p0, ImVec2(p0.x + total_w, p0.y + height), to_u32(pal.bg_pill_track), height * 0.5f);
    dl->AddRect(p0, ImVec2(p0.x + total_w, p0.y + height), to_u32(pal.border_subtle), height * 0.5f);

    bool changed = false;
    float x      = p0.x + 3.0f;
    for (int i = 0; i < count; ++i) {
        const float sw = seg_w[size_t(i)];
        ImGui::SetCursorScreenPos(ImVec2(x, p0.y + 2.0f));
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##seg", ImVec2(sw, height - 4.0f))) {
            if (*current != i) {
                *current = i;
                changed  = true;
            }
        }
        const bool sel = (*current == i);
        const bool hov = ImGui::IsItemHovered();
        if (sel || hov) {
            dl->AddRectFilled(ImVec2(x, p0.y + 2.0f), ImVec2(x + sw, p0.y + height - 2.0f),
                              to_u32(sel ? pal.bg_pill_active : pal.bg_card_hover), (height - 4.0f) * 0.5f);
        }
        const ImVec2 tsz = ImGui::CalcTextSize(labels[i]);
        dl->AddText(ImVec2(x + (sw - tsz.x) * 0.5f, p0.y + (height - tsz.y) * 0.5f),
                    to_u32(sel ? pal.text_primary : pal.text_secondary), labels[i]);
        ImGui::PopID();
        x += sw;
    }

    ImGui::SetCursorScreenPos(p0);
    ImGui::Dummy(ImVec2(total_w, height));
    ImGui::PopID();
    return changed;
}

bool studio_pill_button(const char* id, const char* label, const ImVec4& bg, const ImVec4& fg,
                        const ImVec4* border, float height, float min_w) {
    ImGui::PushID(id);
    const ImVec2 tsz = ImGui::CalcTextSize(label);
    const float w    = std::max(min_w, tsz.x + 22.0f);
    const ImVec2 p0  = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("##pill", ImVec2(w, height));
    const bool hov     = ImGui::IsItemHovered();

    ImVec4 draw_bg = bg;
    if (hov) {
        draw_bg.x = std::min(1.0f, draw_bg.x + 0.07f);
        draw_bg.y = std::min(1.0f, draw_bg.y + 0.07f);
        draw_bg.z = std::min(1.0f, draw_bg.z + 0.07f);
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, ImVec2(p0.x + w, p0.y + height), to_u32(draw_bg), height * 0.5f);
    if (border) {
        dl->AddRect(p0, ImVec2(p0.x + w, p0.y + height), to_u32(*border), height * 0.5f, 0, 1.2f);
    }
    dl->AddText(ImVec2(p0.x + (w - tsz.x) * 0.5f, p0.y + (height - tsz.y) * 0.5f), to_u32(fg), label);
    ImGui::PopID();
    return clicked;
}

void studio_vu_bar_horizontal(float peak_dbfs, float rms_dbfs, float width, float height,
                              const StudioPalette& pal) {
    (void)rms_dbfs;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImDrawList* dl  = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, ImVec2(p0.x + width, p0.y + height), to_u32(pal.bg_inset), height * 0.5f);
    const float norm = std::clamp((peak_dbfs + 60.0f) / 60.0f, 0.0f, 1.0f);
    if (norm > 0.01f) {
        const ImVec4 col = (peak_dbfs > -3.0f) ? pal.accent_red
                         : (peak_dbfs > -12.0f) ? pal.accent_amber
                                                : pal.accent_green;
        dl->AddRectFilled(p0, ImVec2(p0.x + width * norm, p0.y + height), to_u32(col), height * 0.5f);
    }
    ImGui::Dummy(ImVec2(width, height));
}

}  // namespace lvs::ui
