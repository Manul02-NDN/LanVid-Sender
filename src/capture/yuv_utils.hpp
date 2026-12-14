#pragma once
// Pure-integer BT.709 Studio-Range YUV/BGRA conversion, aspect-preserving scaling,
// rotation/mirroring, dark NO SIGNAL card, and built-in SMPTE HD Color Bars test generator.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace lvs::yuv {

struct PlanarI420Frame {
    int                  width  = 0;
    int                  height = 0;
    std::vector<uint8_t> y;
    std::vector<uint8_t> u;
    std::vector<uint8_t> v;

    void resize(int w, int h) {
        w &= ~1;
        h &= ~1;
        if (w <= 0 || h <= 0) {
            width = height = 0;
            y.clear();
            u.clear();
            v.clear();
            return;
        }
        width  = w;
        height = h;
        y.resize(size_t(w) * size_t(h));
        u.resize(size_t(w / 2) * size_t(h / 2));
        v.resize(size_t(w / 2) * size_t(h / 2));
    }
};

inline uint8_t clamp_u8(int x) noexcept {
    return static_cast<uint8_t>(x < 0 ? 0 : (x > 255 ? 255 : x));
}

inline void rgb_to_ycbcr_bt709(int r, int g, int b, uint8_t& y, uint8_t& cb, uint8_t& cr) noexcept {
    y  = clamp_u8(((47 * r + 157 * g + 16 * b + 128) >> 8) + 16);
    cb = clamp_u8(((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128);
    cr = clamp_u8(((112 * r - 102 * g - 10 * b + 128) >> 8) + 128);
}

inline void ycbcr_to_bgra_bt709(int y, int cb, int cr, uint8_t* dst_bgra) noexcept {
    const int c = std::max(0, y - 16) * 298;
    const int d = cb - 128;
    const int e = cr - 128;
    dst_bgra[0] = clamp_u8((c + 541 * d + 128) >> 8);
    dst_bgra[1] = clamp_u8((c - 55 * d - 136 * e + 128) >> 8);
    dst_bgra[2] = clamp_u8((c + 458 * e + 128) >> 8);
    dst_bgra[3] = 255u;
}

// Fast NV12 -> Planar I420
inline void nv12_to_i420(const uint8_t* src_y, int y_stride,
                         const uint8_t* src_uv, int uv_stride,
                         int w, int h, PlanarI420Frame& out) {
    w &= ~1;
    h &= ~1;
    out.resize(w, h);
    if (w <= 0 || h <= 0) return;
    for (int r = 0; r < h; ++r) {
        std::memcpy(out.y.data() + size_t(r) * size_t(w),
                    src_y + size_t(r) * size_t(y_stride), size_t(w));
    }
    const int cw = w / 2;
    const int ch = h / 2;
    for (int r = 0; r < ch; ++r) {
        const uint8_t* uv = src_uv + size_t(r) * size_t(uv_stride);
        uint8_t* du       = out.u.data() + size_t(r) * size_t(cw);
        uint8_t* dv       = out.v.data() + size_t(r) * size_t(cw);
        for (int c = 0; c < cw; ++c) {
            du[c] = uv[c * 2 + 0];
            dv[c] = uv[c * 2 + 1];
        }
    }
}

// Fast YUY2 (Y0 U0 Y1 V0 packed 4:2:2) -> Planar I420 (2-row vertical chroma average)
inline void yuy2_to_i420(const uint8_t* src, int src_stride,
                         int w, int h, PlanarI420Frame& out) {
    w &= ~1;
    h &= ~1;
    out.resize(w, h);
    if (w <= 0 || h <= 0) return;
    const int cw = w / 2;
    const int ch = h / 2;
    for (int cy = 0; cy < ch; ++cy) {
        const uint8_t* s0 = src + size_t(cy * 2 + 0) * size_t(src_stride);
        const uint8_t* s1 = src + size_t(cy * 2 + 1) * size_t(src_stride);
        uint8_t* dy0      = out.y.data() + size_t(cy * 2 + 0) * size_t(w);
        uint8_t* dy1      = out.y.data() + size_t(cy * 2 + 1) * size_t(w);
        uint8_t* du       = out.u.data() + size_t(cy) * size_t(cw);
        uint8_t* dv       = out.v.data() + size_t(cy) * size_t(cw);
        for (int cx = 0; cx < cw; ++cx) {
            dy0[cx * 2 + 0] = s0[cx * 4 + 0];
            dy0[cx * 2 + 1] = s0[cx * 4 + 2];
            dy1[cx * 2 + 0] = s1[cx * 4 + 0];
            dy1[cx * 2 + 1] = s1[cx * 4 + 2];
            du[cx] = static_cast<uint8_t>((int(s0[cx * 4 + 1]) + int(s1[cx * 4 + 1]) + 1) >> 1);
            dv[cx] = static_cast<uint8_t>((int(s0[cx * 4 + 3]) + int(s1[cx * 4 + 3]) + 1) >> 1);
        }
    }
}

// BGRA8888 / RGB32 (supports positive bottom-up or top-down stride) -> Planar I420
inline void bgra_to_i420(const uint8_t* src, int src_stride, bool bottom_up,
                         int w, int h, PlanarI420Frame& out) {
    w &= ~1;
    h &= ~1;
    out.resize(w, h);
    if (w <= 0 || h <= 0) return;
    const int cw = w / 2;
    const int ch = h / 2;
    auto row_ptr = [&](int y) -> const uint8_t* {
        const int ry = bottom_up ? (h - 1 - y) : y;
        return src + size_t(ry) * size_t(src_stride);
    };
    for (int cy = 0; cy < ch; ++cy) {
        const uint8_t* r0 = row_ptr(cy * 2 + 0);
        const uint8_t* r1 = row_ptr(cy * 2 + 1);
        uint8_t* dy0      = out.y.data() + size_t(cy * 2 + 0) * size_t(w);
        uint8_t* dy1      = out.y.data() + size_t(cy * 2 + 1) * size_t(w);
        uint8_t* du       = out.u.data() + size_t(cy) * size_t(cw);
        uint8_t* dv       = out.v.data() + size_t(cy) * size_t(cw);
        for (int cx = 0; cx < cw; ++cx) {
            const uint8_t* p00 = r0 + size_t(cx * 2 + 0) * 4u;
            const uint8_t* p01 = r0 + size_t(cx * 2 + 1) * 4u;
            const uint8_t* p10 = r1 + size_t(cx * 2 + 0) * 4u;
            const uint8_t* p11 = r1 + size_t(cx * 2 + 1) * 4u;

            dy0[cx * 2 + 0] = clamp_u8(((47 * p00[2] + 157 * p00[1] + 16 * p00[0] + 128) >> 8) + 16);
            dy0[cx * 2 + 1] = clamp_u8(((47 * p01[2] + 157 * p01[1] + 16 * p01[0] + 128) >> 8) + 16);
            dy1[cx * 2 + 0] = clamp_u8(((47 * p10[2] + 157 * p10[1] + 16 * p10[0] + 128) >> 8) + 16);
            dy1[cx * 2 + 1] = clamp_u8(((47 * p11[2] + 157 * p11[1] + 16 * p11[0] + 128) >> 8) + 16);

            const int mr = (int(p00[2]) + int(p01[2]) + int(p10[2]) + int(p11[2]) + 2) >> 2;
            const int mg = (int(p00[1]) + int(p01[1]) + int(p10[1]) + int(p11[1]) + 2) >> 2;
            const int mb = (int(p00[0]) + int(p01[0]) + int(p10[0]) + int(p11[0]) + 2) >> 2;
            du[cx] = clamp_u8(((-26 * mr - 87 * mg + 112 * mb + 128) >> 8) + 128);
            dv[cx] = clamp_u8(((112 * mr - 102 * mg - 10 * mb + 128) >> 8) + 128);
        }
    }
}

// Planar I420 -> BGRA8888 (for local 3x3 preview mailbox; supports optional downscale for low-CPU preview!)
inline void i420_to_bgra_preview(const PlanarI420Frame& in,
                                 int dst_w, int dst_h,
                                 uint8_t* dst_bgra, int dst_stride) {
    if (in.width <= 0 || in.height <= 0 || dst_w <= 0 || dst_h <= 0 || !dst_bgra) return;
    const int sw  = in.width;
    const int sh  = in.height;
    const int scw = sw / 2;

    if (sw == dst_w && sh == dst_h) {
        for (int y = 0; y < dst_h; ++y) {
            const uint8_t* sy = in.y.data() + size_t(y) * size_t(sw);
            const uint8_t* su = in.u.data() + size_t(y / 2) * size_t(scw);
            const uint8_t* sv = in.v.data() + size_t(y / 2) * size_t(scw);
            uint8_t* out      = dst_bgra + size_t(y) * size_t(dst_stride);
            for (int x = 0; x < dst_w; ++x) {
                ycbcr_to_bgra_bt709(sy[x], su[x >> 1], sv[x >> 1], out + size_t(x) * 4u);
            }
        }
        return;
    }

    for (int y = 0; y < dst_h; ++y) {
        const int sy_idx  = std::clamp((y * sh) / dst_h, 0, sh - 1);
        const uint8_t* sy = in.y.data() + size_t(sy_idx) * size_t(sw);
        const uint8_t* su = in.u.data() + size_t(sy_idx / 2) * size_t(scw);
        const uint8_t* sv = in.v.data() + size_t(sy_idx / 2) * size_t(scw);
        uint8_t* out      = dst_bgra + size_t(y) * size_t(dst_stride);
        for (int x = 0; x < dst_w; ++x) {
            const int sx_idx = std::clamp((x * sw) / dst_w, 0, sw - 1);
            ycbcr_to_bgra_bt709(sy[sx_idx], su[sx_idx >> 1], sv[sx_idx >> 1], out + size_t(x) * 4u);
        }
    }
}

// Aspect-preserving letterbox/pillarbox I420 scaler + horizontal mirror / 180-deg flip
inline void transform_i420(const PlanarI420Frame& src,
                           int dst_w, int dst_h,
                           int rotation_deg, bool mirror_h,
                           PlanarI420Frame& dst) {
    dst_w &= ~1;
    dst_h &= ~1;
    if (src.width <= 0 || src.height <= 0 || dst_w <= 0 || dst_h <= 0) return;

    const bool flip_180 = (rotation_deg == 180);
    if (src.width == dst_w && src.height == dst_h && !flip_180 && !mirror_h) {
        dst = src;
        return;
    }

    dst.resize(dst_w, dst_h);
    std::memset(dst.y.data(), 16u, dst.y.size());
    std::memset(dst.u.data(), 128u, dst.u.size());
    std::memset(dst.v.data(), 128u, dst.v.size());

    int fit_w = dst_w;
    int fit_h = dst_h;
    if (int64_t(src.width) * int64_t(dst_h) > int64_t(dst_w) * int64_t(src.height)) {
        fit_h = std::max(2, int((int64_t(dst_w) * int64_t(src.height)) / int64_t(src.width)) & ~1);
    } else if (int64_t(src.width) * int64_t(dst_h) < int64_t(dst_w) * int64_t(src.height)) {
        fit_w = std::max(2, int((int64_t(dst_h) * int64_t(src.width)) / int64_t(src.height)) & ~1);
    }
    const int off_x = ((dst_w - fit_w) / 2) & ~1;
    const int off_y = ((dst_h - fit_h) / 2) & ~1;

    const bool eff_mirror_x = mirror_h ^ flip_180;
    const bool eff_mirror_y = flip_180;

    for (int y = 0; y < fit_h; ++y) {
        const int src_y = eff_mirror_y
                              ? (src.height - 1 - std::clamp((y * src.height) / fit_h, 0, src.height - 1))
                              : std::clamp((y * src.height) / fit_h, 0, src.height - 1);
        const uint8_t* sy = src.y.data() + size_t(src_y) * size_t(src.width);
        uint8_t* dy       = dst.y.data() + size_t(off_y + y) * size_t(dst_w) + size_t(off_x);
        for (int x = 0; x < fit_w; ++x) {
            const int sx = eff_mirror_x
                               ? (src.width - 1 - std::clamp((x * src.width) / fit_w, 0, src.width - 1))
                               : std::clamp((x * src.width) / fit_w, 0, src.width - 1);
            dy[x] = sy[sx];
        }
    }

    const int scw = src.width / 2;
    const int sch = src.height / 2;
    const int dcw = dst_w / 2;
    const int f_cw = fit_w / 2;
    const int f_ch = fit_h / 2;
    for (int cy = 0; cy < f_ch; ++cy) {
        const int src_cy = eff_mirror_y
                               ? (sch - 1 - std::clamp((cy * sch) / f_ch, 0, sch - 1))
                               : std::clamp((cy * sch) / f_ch, 0, sch - 1);
        const uint8_t* su = src.u.data() + size_t(src_cy) * size_t(scw);
        const uint8_t* sv = src.v.data() + size_t(src_cy) * size_t(scw);
        uint8_t* du       = dst.u.data() + size_t(off_y / 2 + cy) * size_t(dcw) + size_t(off_x / 2);
        uint8_t* dv       = dst.v.data() + size_t(off_y / 2 + cy) * size_t(dcw) + size_t(off_x / 2);
        for (int cx = 0; cx < f_cw; ++cx) {
            const int scx = eff_mirror_x
                                ? (scw - 1 - std::clamp((cx * scw) / f_cw, 0, scw - 1))
                                : std::clamp((cx * scw) / f_cw, 0, scw - 1);
            du[cx] = su[scx];
            dv[cx] = sv[scx];
        }
    }
}

namespace glyph_detail {

inline const uint8_t* glyph5x7(char ch) noexcept {
    static constexpr uint8_t kBlank[7] = {0, 0, 0, 0, 0, 0, 0};
    static constexpr uint8_t kDash[7]  = {0, 0, 0, 0x1F, 0, 0, 0};
    static constexpr uint8_t kColon[7] = {0, 0x04, 0x04, 0, 0x04, 0x04, 0};
    static constexpr uint8_t kDigits[10][7] = {
        {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},
        {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
        {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F},
        {0x1F, 0x02, 0x04, 0x06, 0x01, 0x11, 0x0E},
        {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},
        {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
        {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},
        {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
        {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},
        {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    };
    static constexpr uint8_t kUpper[26][7] = {
        {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, // A
        {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}, // B
        {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}, // C
        {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}, // D
        {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, // E
        {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}, // F
        {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}, // G
        {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, // H
        {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, // I
        {0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0C}, // J
        {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, // K
        {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}, // L
        {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, // M
        {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}, // N
        {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, // O
        {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}, // P
        {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, // Q
        {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}, // R
        {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, // S
        {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, // T
        {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, // U
        {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}, // V
        {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}, // W
        {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}, // X
        {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}, // Y
        {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}, // Z
    };
    const unsigned char u = static_cast<unsigned char>(std::toupper(static_cast<unsigned char>(ch)));
    if (u >= '0' && u <= '9') return kDigits[u - '0'];
    if (u >= 'A' && u <= 'Z') return kUpper[u - 'A'];
    if (u == '-') return kDash;
    if (u == ':') return kColon;
    return kBlank;
}

inline void draw_banner_i420(PlanarI420Frame& f, const char* text) {
    if (!text || f.width < 160 || f.height < 90) return;
    const int scale = (f.height >= 1000) ? 4 : ((f.height >= 600) ? 3 : 2);
    const int adv   = 6 * scale;
    const int gh    = 7 * scale;
    const int len   = static_cast<int>(std::strlen(text));
    const int tw    = len * adv;
    const int x0    = std::max(8, (f.width - tw) / 2);
    const int y0    = std::max(8, (f.height - gh) / 2);

    // Dark pill background behind text
    const int bx0 = std::max(0, (x0 - 16) & ~1);
    const int by0 = std::max(0, (y0 - 12) & ~1);
    const int bx1 = std::min(f.width, (x0 + tw + 16) & ~1);
    const int by1 = std::min(f.height, (y0 + gh + 12) & ~1);
    for (int y = by0; y < by1; ++y) {
        std::memset(f.y.data() + size_t(y) * size_t(f.width) + size_t(bx0), 22u, size_t(bx1 - bx0));
    }
    const int cw = f.width / 2;
    for (int cy = by0 / 2; cy < by1 / 2; ++cy) {
        std::memset(f.u.data() + size_t(cy) * size_t(cw) + size_t(bx0 / 2), 128u, size_t((bx1 - bx0) / 2));
        std::memset(f.v.data() + size_t(cy) * size_t(cw) + size_t(bx0 / 2), 128u, size_t((bx1 - bx0) / 2));
    }

    for (int ci = 0; ci < len; ++ci) {
        const uint8_t* g = glyph5x7(text[ci]);
        const int gx0    = x0 + ci * adv;
        for (int gr = 0; gr < 7; ++gr) {
            const uint8_t row_bits = g[gr];
            for (int gc = 0; gc < 5; ++gc) {
                if ((row_bits & (1u << (4 - gc))) == 0u) continue;
                for (int dy = 0; dy < scale; ++dy) {
                    const int py = y0 + gr * scale + dy;
                    if (py < 0 || py >= f.height) continue;
                    uint8_t* yrow = f.y.data() + size_t(py) * size_t(f.width);
                    for (int dx = 0; dx < scale; ++dx) {
                        const int px = gx0 + gc * scale + dx;
                        if (px >= 0 && px < f.width) yrow[px] = 235u;
                    }
                }
            }
        }
    }
}

}  // namespace glyph_detail

// Renders a studio SMPTE 75% HD Color Bars frame + smooth moving indicator bar + slot title banner
inline void render_smpte_test_pattern(int w, int h, int slot_index, uint64_t frame_num, PlanarI420Frame& out) {
    w &= ~1;
    h &= ~1;
    out.resize(w, h);
    if (w <= 0 || h <= 0) return;

    // 7 standard SMPTE 75% color bars: White, Yellow, Cyan, Green, Magenta, Red, Blue
    static constexpr int kBarRgb[7][3] = {
        {191, 191, 191},
        {191, 191,   0},
        {  0, 191, 191},
        {  0, 191,   0},
        {191,   0, 191},
        {191,   0,   0},
        {  0,   0, 191},
    };
    uint8_t bar_y[7]{}, bar_cb[7]{}, bar_cr[7]{};
    for (int i = 0; i < 7; ++i) {
        rgb_to_ycbcr_bt709(kBarRgb[i][0], kBarRgb[i][1], kBarRgb[i][2], bar_y[i], bar_cb[i], bar_cr[i]);
    }

    const int top_h = ((h * 3) / 4) & ~1;
    const int cw    = w / 2;

    // Build 1 luma + 1 chroma row for top bars and bottom dark slate, then memcpy rows!
    std::vector<uint8_t> top_y_row(static_cast<size_t>(w));
    std::vector<uint8_t> top_u_row(static_cast<size_t>(cw));
    std::vector<uint8_t> top_v_row(static_cast<size_t>(cw));
    for (int cx = 0; cx < cw; ++cx) {
        const int bi                      = std::clamp((cx * 7) / cw, 0, 6);
        top_y_row[size_t(cx * 2 + 0)]     = bar_y[bi];
        top_y_row[size_t(cx * 2 + 1)]     = bar_y[bi];
        top_u_row[size_t(cx)]             = bar_cb[bi];
        top_v_row[size_t(cx)]             = bar_cr[bi];
    }

    for (int y = 0; y < top_h; ++y) {
        std::memcpy(out.y.data() + size_t(y) * size_t(w), top_y_row.data(), size_t(w));
    }
    for (int cy = 0; cy < top_h / 2; ++cy) {
        std::memcpy(out.u.data() + size_t(cy) * size_t(cw), top_u_row.data(), size_t(cw));
        std::memcpy(out.v.data() + size_t(cy) * size_t(cw), top_v_row.data(), size_t(cw));
    }

    // Bottom 25%: dark slate + moving smooth sync sweep bar (instant visual motion verification!)
    for (int y = top_h; y < h; ++y) {
        std::memset(out.y.data() + size_t(y) * size_t(w), 24u, size_t(w));
    }
    for (int cy = top_h / 2; cy < h / 2; ++cy) {
        std::memset(out.u.data() + size_t(cy) * size_t(cw), 128u, size_t(cw));
        std::memset(out.v.data() + size_t(cy) * size_t(cw), 128u, size_t(cw));
    }

    const int bar_w  = std::max(16, (w / 10) & ~1);
    const int span_w = std::max(2, w - bar_w);
    const int period = span_w * 2;
    const int pos_t  = int((frame_num * 8ull + uint64_t(slot_index * 64)) % uint64_t(period));
    const int sweep_x = ((pos_t < span_w) ? pos_t : (period - pos_t)) & ~1;
    uint8_t acc_y = 210u, acc_cb = 90u, acc_cr = 170u;
    rgb_to_ycbcr_bt709(40 + (slot_index * 22) % 180, 190, 240 - (slot_index * 19) % 180,
                       acc_y, acc_cb, acc_cr);

    const int sy0 = (top_h + (h - top_h) / 4) & ~1;
    const int sy1 = std::min(h, (h - (h - top_h) / 4) & ~1);
    for (int y = sy0; y < sy1; ++y) {
        std::memset(out.y.data() + size_t(y) * size_t(w) + size_t(sweep_x), acc_y, size_t(bar_w));
    }
    for (int cy = sy0 / 2; cy < sy1 / 2; ++cy) {
        std::memset(out.u.data() + size_t(cy) * size_t(cw) + size_t(sweep_x / 2), acc_cb, size_t(bar_w / 2));
        std::memset(out.v.data() + size_t(cy) * size_t(cw) + size_t(sweep_x / 2), acc_cr, size_t(bar_w / 2));
    }

    char banner[64]{};
    std::snprintf(banner, sizeof(banner), "LANVID SENDER - CAM %d", slot_index + 1);
    glyph_detail::draw_banner_i420(out, banner);
}

inline void render_no_signal_i420(int w, int h, int slot_index, const char* reason, PlanarI420Frame& out) {
    w &= ~1;
    h &= ~1;
    out.resize(w, h);
    if (w <= 0 || h <= 0) return;
    std::memset(out.y.data(), 20u, out.y.size());
    std::memset(out.u.data(), 132u, out.u.size());
    std::memset(out.v.data(), 126u, out.v.size());
    char banner[96]{};
    std::snprintf(banner, sizeof(banner), "CAM %d - %s", slot_index + 1, (reason && *reason) ? reason : "NO SIGNAL");
    glyph_detail::draw_banner_i420(out, banner);
}

}  // namespace lvs::yuv
