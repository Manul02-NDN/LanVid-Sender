#include <cstdio>
#include <cstring>
#include <iostream>
#include <vector>

#include <imgui.h>
#include "app/sender_app.hpp"
#include "theme/studio_theme.hpp"

namespace {

void pump_frame(lvs::ui::SenderApp& app, uint64_t& now_ms) {
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(1280.0f, 720.0f);
    io.DeltaTime   = 1.0f / 60.0f;
    ImGui::NewFrame();
    app.tick_and_render(now_ms);
    ImGui::Render();
    now_ms += 16ull;
}

void click_at(lvs::ui::SenderApp& app, float x, float y, uint64_t& now_ms) {
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(x, y);
    pump_frame(app, now_ms);
    io.AddMouseButtonEvent(0, true);
    pump_frame(app, now_ms);
    io.AddMouseButtonEvent(0, false);
    pump_frame(app, now_ms);
}

// Compute center of the "+ Призначити камеру" button on a 3x3 multiview tile (1280x720, top_h=54)
ImVec2 tile_add_button_center(int slot_idx) {
    const float top_h = 54.0f;
    const float pad   = 12.0f;
    const float gap   = 10.0f;
    const float avail_w = 1280.0f - pad * 2.0f;
    const float avail_h = (720.0f - top_h) - pad * 2.0f;
    const float cw = (avail_w - gap * 2.0f) / 3.0f;
    const float ch = (avail_h - gap * 2.0f) / 3.0f;
    const int r = slot_idx / 3;
    const int c = slot_idx % 3;
    const float tp0x = pad + float(c) * (cw + gap);
    const float tp0y = top_h + pad + float(r) * (ch + gap);
    const float cx   = tp0x + cw * 0.5f;
    const float cy   = tp0y + ch * 0.5f;
    return ImVec2(cx, cy + 13.0f);  // button y is [cy - 2, cy + 28]
}

}  // namespace

int main() {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    auto fonts = lvs::ui::load_studio_fonts(1.0f);
    unsigned char* px = nullptr;
    int fw = 0, fh = 0;
    ImGui::GetIO().Fonts->GetTexDataAsRGBA32(&px, &fw, &fh);

    std::vector<LvsPhysicalCameraInfo> fake_cams(2);
    std::memset(fake_cams.data(), 0, sizeof(LvsPhysicalCameraInfo) * fake_cams.size());
    std::snprintf(fake_cams[0].device_id, sizeof(fake_cams[0].device_id), "usb:cam_alpha");
    std::snprintf(fake_cams[0].friendly_name, sizeof(fake_cams[0].friendly_name), "Studio Cam Alpha (HDMI)");
    std::snprintf(fake_cams[1].device_id, sizeof(fake_cams[1].device_id), "usb:cam_beta");
    std::snprintf(fake_cams[1].friendly_name, sizeof(fake_cams[1].friendly_name), "Studio Cam Beta (SDI)");

    lvs::ui::SenderApp app;
    app.set_fonts(fonts);
    app.init_headless_for_test(fake_cams);

    uint64_t now_ms = 1000ull;
    pump_frame(app, now_ms);
    pump_frame(app, now_ms);

    // 1. Click "+ Призначити камеру" on Slot 0 in the 3x3 Multiview Grid
    const ImVec2 btn0 = tile_add_button_center(0);
    click_at(app, btn0.x, btn0.y, now_ms);
    pump_frame(app, now_ms);

    if (!app.quick_assign_popup_open_for_test() || app.popup_slot_for_test() != 0) {
        std::cerr << "FAIL: QuickAssignCamPopup did not open for multiview slot 0 (open="
                  << app.quick_assign_popup_open_for_test()
                  << ", popup_slot=" << app.popup_slot_for_test() << ")\n";
        ImGui::DestroyContext();
        return 1;
    }

    // 2. Click the first camera item inside the open popup (right below the header+separator)
    // Popup opens at mouse pos (btn0.x, btn0.y); header is ~24px + separator ~8px -> first item ~+40px
    click_at(app, btn0.x + 40.0f, btn0.y + 42.0f, now_ms);
    pump_frame(app, now_ms);

    if (!app.slot_enabled_for_test(0) || app.slot_device_id_for_test(0) != "usb:cam_alpha") {
        std::cerr << "FAIL: Slot 0 was not assigned usb:cam_alpha (enabled="
                  << app.slot_enabled_for_test(0)
                  << ", id='" << app.slot_device_id_for_test(0) << "')\n";
        ImGui::DestroyContext();
        return 1;
    }

    // 3. Also verify non-zero slot (Slot 4, PushID(4)) opens the popup cleanly!
    const ImVec2 btn4 = tile_add_button_center(4);
    click_at(app, btn4.x, btn4.y, now_ms);
    pump_frame(app, now_ms);

    if (!app.quick_assign_popup_open_for_test() || app.popup_slot_for_test() != 4) {
        std::cerr << "FAIL: QuickAssignCamPopup did not open for multiview slot 4 (open="
                  << app.quick_assign_popup_open_for_test()
                  << ", popup_slot=" << app.popup_slot_for_test() << ")\n";
        ImGui::DestroyContext();
        return 1;
    }

    ImGui::DestroyContext();
    std::cout << "PASS: test_sender_multiview_add_camera (slot0 assigned usb:cam_alpha, slot4 popup opened)\n";
    return 0;
}
