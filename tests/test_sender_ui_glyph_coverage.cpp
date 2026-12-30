#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>

#include <imgui.h>
#include "theme/studio_theme.hpp"

namespace {
uint32_t next_utf8(const std::string& s, size_t& i) {
    const unsigned char c0 = static_cast<unsigned char>(s[i]);
    if (c0 < 0x80u) { ++i; return c0; }
    if ((c0 & 0xE0u) == 0xC0u && i + 1 < s.size()) {
        uint32_t cp = ((c0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
        i += 2; return cp;
    }
    if ((c0 & 0xF0u) == 0xE0u && i + 2 < s.size()) {
        uint32_t cp = ((c0 & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                      (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
        i += 3; return cp;
    }
    if ((c0 & 0xF8u) == 0xF0u && i + 3 < s.size()) {
        uint32_t cp = ((c0 & 0x07u) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                      ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) | (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
        i += 4; return cp;
    }
    ++i; return 0xFFFDu;
}
void extract_literals(const std::string& src, std::set<uint32_t>& out) {
    bool in_str = false, lc = false, bc = false;
    for (size_t i = 0; i < src.size();) {
        if (lc) { if (src[i] == '\n') lc = false; ++i; continue; }
        if (bc) { if (src[i] == '*' && i + 1 < src.size() && src[i + 1] == '/') { bc = false; i += 2; } else ++i; continue; }
        if (!in_str) {
            if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '/') { lc = true; i += 2; continue; }
            if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '*') { bc = true; i += 2; continue; }
            if (src[i] == '"') in_str = true;
            ++i; continue;
        }
        if (src[i] == '\\' && i + 1 < src.size()) { i += 2; continue; }
        if (src[i] == '"') { in_str = false; ++i; continue; }
        uint32_t cp = next_utf8(src, i);
        if (cp >= 0x20u && cp != 0x7Fu) out.insert(cp);
    }
}
}  // namespace

int main() {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    auto fonts = lvs::ui::load_studio_fonts(1.0f);
    unsigned char* px = nullptr; int w = 0, h = 0;
    ImGui::GetIO().Fonts->GetTexDataAsRGBA32(&px, &w, &h);
    if (!fonts.regular || !px || w <= 0 || h <= 0) return 1;

    std::set<uint32_t> cps;
    int files = 0;
    for (const auto& e : std::filesystem::recursive_directory_iterator(LVS_SENDER_UI_SRC_DIR)) {
        if (!e.is_regular_file()) continue;
        auto ext = e.path().extension().string();
        if (ext != ".cpp" && ext != ".hpp" && ext != ".h") continue;
        std::ifstream ifs(e.path(), std::ios::binary);
        std::ostringstream ss; ss << ifs.rdbuf();
        extract_literals(ss.str(), cps);
        ++files;
    }
    const uint32_t extras[] = { 0x2116u, 0x25BEu, 0x25CFu, 0x2605u, 0x2192u, 0x2014u, 0x2022u, 0x2713u, 0x2699u, 0x26A0u };
    for (uint32_t cp : extras) cps.insert(cp);

    int missing = 0;
    for (uint32_t cp : cps) {
        if (cp > 0xFFFFu || fonts.regular->FindGlyphNoFallback(static_cast<ImWchar>(cp)) == nullptr) {
            std::cerr << "MISSING GLYPH: U+" << std::hex << cp << std::dec << "\n";
            ++missing;
        }
    }
    ImGui::DestroyContext();
    if (missing > 0) return 1;
    std::cout << "PASS: test_sender_ui_glyph_coverage (files=" << files << ", unique_codepoints=" << cps.size()
              << ", missing_glyphs=0)\n";
    return 0;
}
