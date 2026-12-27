#pragma once
// Pure-integer BT.709 Full-Range (0..255) YUV/BGRA conversion + Limited (16..235) -> Full (0..255)
// expansion, aspect-preserving scaling, rotation/mirroring, dark NO SIGNAL card, and SMPTE Color Bars.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
#  define LVS_YUV_ARCH_X86 1
#  include <immintrin.h>
#  if defined(_MSC_VER)
#    include <intrin.h>
#  elif defined(__GNUC__) || defined(__clang__)
#    include <cpuid.h>
#  endif
#else
#  define LVS_YUV_ARCH_X86 0
#endif

#if defined(__ARM_NEON) || defined(__aarch64__) || defined(_M_ARM64)
#  define LVS_YUV_ARCH_NEON 1
#  include <arm_neon.h>
#else
#  define LVS_YUV_ARCH_NEON 0
#endif

#if LVS_YUV_ARCH_X86 && (defined(__GNUC__) || defined(__clang__)) && !defined(_MSC_VER)
#  define LVS_YUV_AVX2_TARGET __attribute__((target("avx2")))
#else
#  define LVS_YUV_AVX2_TARGET
#endif

namespace lvs::yuv {

namespace simd {

#if LVS_YUV_ARCH_X86
inline bool cpu_has_avx2() noexcept {
    static const bool supported = []() noexcept -> bool {
#  if defined(_MSC_VER)
        int info[4]{};
        __cpuid(info, 0);
        if (info[0] < 7) return false;
        int info1[4]{};
        __cpuid(info1, 1);
        // Check OSXSAVE (bit 27) and AVX (bit 28)
        if ((info1[2] & ((1 << 27) | (1 << 28))) != ((1 << 27) | (1 << 28))) return false;
        const unsigned long long xcr0 = _xgetbv(0);
        if ((xcr0 & 0x6ULL) != 0x6ULL) return false;
        int info7[4]{};
        __cpuidex(info7, 7, 0);
        return (info7[1] & (1 << 5)) != 0;
#  elif defined(__GNUC__) || defined(__clang__)
        unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
        if (__get_cpuid_max(0, nullptr) < 7) return false;
        if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return false;
        if ((ecx & ((1u << 27) | (1u << 28))) != ((1u << 27) | (1u << 28))) return false;
        unsigned int xcr0_lo = 0, xcr0_hi = 0;
        __asm__ volatile("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
        if ((xcr0_lo & 0x6u) != 0x6u) return false;
        if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) return false;
        return (ebx & (1u << 5)) != 0;
#  else
        return false;
#  endif
    }();
    return supported;
}
#else
inline bool cpu_has_avx2() noexcept { return false; }
#endif

inline const char* active_simd_backend_name() noexcept {
#if LVS_YUV_ARCH_X86
    return cpu_has_avx2() ? "AVX2" : "SSE2";
#elif LVS_YUV_ARCH_NEON
    return "NEON";
#else
    return "SCALAR";
#endif
}

}  // namespace simd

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
    // BT.709 Full-Range (0..255): R=G=B=0 -> Y=0 (zero +16 LSB black lift!), R=G=B=255 -> Y=255
    y  = clamp_u8((54 * r + 183 * g + 18 * b + 128) >> 8);
    cb = clamp_u8(((-29 * r - 99 * g + 128 * b + 128) >> 8) + 128);
    cr = clamp_u8(((128 * r - 116 * g - 12 * b + 128) >> 8) + 128);
}

inline void ycbcr_to_bgra_bt709(int y, int cb, int cr, uint8_t* dst_bgra) noexcept {
    // BT.709 Full-Range (0..255) inverse
    const int c = y << 8;
    const int d = cb - 128;
    const int e = cr - 128;
    dst_bgra[0] = clamp_u8((c + 475 * d + 128) >> 8);
    dst_bgra[1] = clamp_u8((c - 48 * d - 120 * e + 128) >> 8);
    dst_bgra[2] = clamp_u8((c + 403 * e + 128) >> 8);
    dst_bgra[3] = 255u;
}

// Exact LUT expansion from Limited/Studio Range (Y: 16..235, Cb/Cr: 16..240) to Full Range (0..255)
// for UVC / HDMI capture cards delivering Limited-Range NV12 or YUY2.
inline void expand_limited_to_full_i420(PlanarI420Frame& frame) noexcept {
    static const struct Luts {
        uint8_t y[256]{};
        uint8_t c[256]{};
        Luts() {
            for (int i = 0; i < 256; ++i) {
                const int yf = static_cast<int>(std::lround(double(i - 16) * (255.0 / 219.0)));
                y[i] = clamp_u8(yf);
                const int cf = static_cast<int>(std::lround(double(i - 128) * (255.0 / 224.0) + 128.0));
                c[i] = clamp_u8(cf);
            }
        }
    } kLuts;
    for (uint8_t& v : frame.y) v = kLuts.y[v];
    for (uint8_t& v : frame.u) v = kLuts.c[v];
    for (uint8_t& v : frame.v) v = kLuts.c[v];
}

// ---- Scalar reference implementations (also used for tail handling & SIMD parity verification) ----

inline void nv12_to_i420_scalar(const uint8_t* src_y, int y_stride,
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

inline void yuy2_to_i420_scalar(const uint8_t* src, int src_stride,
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

inline void bgra_to_i420_scalar(const uint8_t* src, int src_stride, bool bottom_up,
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

            dy0[cx * 2 + 0] = clamp_u8((54 * p00[2] + 183 * p00[1] + 18 * p00[0] + 128) >> 8);
            dy0[cx * 2 + 1] = clamp_u8((54 * p01[2] + 183 * p01[1] + 18 * p01[0] + 128) >> 8);
            dy1[cx * 2 + 0] = clamp_u8((54 * p10[2] + 183 * p10[1] + 18 * p10[0] + 128) >> 8);
            dy1[cx * 2 + 1] = clamp_u8((54 * p11[2] + 183 * p11[1] + 18 * p11[0] + 128) >> 8);

            const int mr = (int(p00[2]) + int(p01[2]) + int(p10[2]) + int(p11[2]) + 2) >> 2;
            const int mg = (int(p00[1]) + int(p01[1]) + int(p10[1]) + int(p11[1]) + 2) >> 2;
            const int mb = (int(p00[0]) + int(p01[0]) + int(p10[0]) + int(p11[0]) + 2) >> 2;
            du[cx] = clamp_u8(((-29 * mr - 99 * mg + 128 * mb + 128) >> 8) + 128);
            dv[cx] = clamp_u8(((128 * mr - 116 * mg - 12 * mb + 128) >> 8) + 128);
        }
    }
}

inline void i420_to_bgra_preview_scalar(const PlanarI420Frame& in,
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

namespace simd_detail {

#if LVS_YUV_ARCH_X86

LVS_YUV_AVX2_TARGET inline void nv12_uv_row_avx2(const uint8_t* uv, uint8_t* du, uint8_t* dv, int cw) noexcept {
    const __m256i shuf = _mm256_setr_epi8(
        0, 2, 4, 6, 8, 10, 12, 14, 1, 3, 5, 7, 9, 11, 13, 15,
        0, 2, 4, 6, 8, 10, 12, 14, 1, 3, 5, 7, 9, 11, 13, 15);
    int c = 0;
    for (; c + 16 <= cw; c += 16) {
        const __m256i raw  = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(uv + size_t(c) * 2u));
        const __m256i sep  = _mm256_shuffle_epi8(raw, shuf);
        const __m256i perm = _mm256_permute4x64_epi64(sep, 0xD8);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(du + c), _mm256_castsi256_si128(perm));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dv + c), _mm256_extracti128_si256(perm, 1));
    }
    for (; c < cw; ++c) {
        du[c] = uv[c * 2 + 0];
        dv[c] = uv[c * 2 + 1];
    }
}

inline void nv12_uv_row_sse2(const uint8_t* uv, uint8_t* du, uint8_t* dv, int cw) noexcept {
    const __m128i mask_lo = _mm_set1_epi16(0x00FF);
    int c = 0;
    for (; c + 16 <= cw; c += 16) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(uv + size_t(c) * 2u));
        const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(uv + size_t(c) * 2u + 16u));
        const __m128i uo = _mm_packus_epi16(_mm_and_si128(v0, mask_lo), _mm_and_si128(v1, mask_lo));
        const __m128i vo = _mm_packus_epi16(_mm_srli_epi16(v0, 8), _mm_srli_epi16(v1, 8));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(du + c), uo);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dv + c), vo);
    }
    for (; c < cw; ++c) {
        du[c] = uv[c * 2 + 0];
        dv[c] = uv[c * 2 + 1];
    }
}

LVS_YUV_AVX2_TARGET inline void yuy2_pair_rows_avx2(const uint8_t* s0, const uint8_t* s1,
                                                    uint8_t* dy0, uint8_t* dy1,
                                                    uint8_t* du, uint8_t* dv, int cw) noexcept {
    const __m256i shuf_y = _mm256_setr_epi8(
        0, 2, 4, 6, 8, 10, 12, 14, -1, -1, -1, -1, -1, -1, -1, -1,
        0, 2, 4, 6, 8, 10, 12, 14, -1, -1, -1, -1, -1, -1, -1, -1);
    const __m256i shuf_uv = _mm256_setr_epi8(
        1, 5, 9, 13, 3, 7, 11, 15, -1, -1, -1, -1, -1, -1, -1, -1,
        1, 5, 9, 13, 3, 7, 11, 15, -1, -1, -1, -1, -1, -1, -1, -1);
    int cx = 0;
    for (; cx + 8 <= cw; cx += 8) {
        const __m256i r0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s0 + size_t(cx) * 4u));
        const __m256i r1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s1 + size_t(cx) * 4u));
        const __m256i y0 = _mm256_permute4x64_epi64(_mm256_shuffle_epi8(r0, shuf_y), 0xD8);
        const __m256i y1 = _mm256_permute4x64_epi64(_mm256_shuffle_epi8(r1, shuf_y), 0xD8);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dy0 + size_t(cx) * 2u), _mm256_castsi256_si128(y0));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dy1 + size_t(cx) * 2u), _mm256_castsi256_si128(y1));

        const __m256i avg   = _mm256_avg_epu8(r0, r1);
        const __m256i uv_s  = _mm256_shuffle_epi8(avg, shuf_uv);
        const __m128i uv_lo = _mm256_castsi256_si128(uv_s);
        const __m128i uv_hi = _mm256_extracti128_si256(uv_s, 1);
        const __m128i uv_pk = _mm_unpacklo_epi32(uv_lo, uv_hi);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(du + cx), uv_pk);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(dv + cx), _mm_srli_si128(uv_pk, 8));
    }
    for (; cx < cw; ++cx) {
        dy0[cx * 2 + 0] = s0[cx * 4 + 0];
        dy0[cx * 2 + 1] = s0[cx * 4 + 2];
        dy1[cx * 2 + 0] = s1[cx * 4 + 0];
        dy1[cx * 2 + 1] = s1[cx * 4 + 2];
        du[cx] = static_cast<uint8_t>((int(s0[cx * 4 + 1]) + int(s1[cx * 4 + 1]) + 1) >> 1);
        dv[cx] = static_cast<uint8_t>((int(s0[cx * 4 + 3]) + int(s1[cx * 4 + 3]) + 1) >> 1);
    }
}

inline void yuy2_pair_rows_sse2(const uint8_t* s0, const uint8_t* s1,
                                uint8_t* dy0, uint8_t* dy1,
                                uint8_t* du, uint8_t* dv, int cw) noexcept {
    const __m128i mask_lo = _mm_set1_epi16(0x00FF);
    int cx = 0;
    for (; cx + 8 <= cw; cx += 8) {
        const __m128i a0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s0 + size_t(cx) * 4u));
        const __m128i b0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s0 + size_t(cx) * 4u + 16u));
        const __m128i a1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s1 + size_t(cx) * 4u));
        const __m128i b1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s1 + size_t(cx) * 4u + 16u));

        const __m128i y0 = _mm_packus_epi16(_mm_and_si128(a0, mask_lo), _mm_and_si128(b0, mask_lo));
        const __m128i y1 = _mm_packus_epi16(_mm_and_si128(a1, mask_lo), _mm_and_si128(b1, mask_lo));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dy0 + size_t(cx) * 2u), y0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dy1 + size_t(cx) * 2u), y1);

        const __m128i av0 = _mm_srli_epi16(_mm_avg_epu8(a0, a1), 8);
        const __m128i av1 = _mm_srli_epi16(_mm_avg_epu8(b0, b1), 8);
        const __m128i uv  = _mm_packus_epi16(av0, av1);  // U0 V0 U1 V1 ... U7 V7
        const __m128i uo  = _mm_packus_epi16(_mm_and_si128(uv, mask_lo), _mm_setzero_si128());
        const __m128i vo  = _mm_packus_epi16(_mm_srli_epi16(uv, 8), _mm_setzero_si128());
        _mm_storel_epi64(reinterpret_cast<__m128i*>(du + cx), uo);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(dv + cx), vo);
    }
    for (; cx < cw; ++cx) {
        dy0[cx * 2 + 0] = s0[cx * 4 + 0];
        dy0[cx * 2 + 1] = s0[cx * 4 + 2];
        dy1[cx * 2 + 0] = s1[cx * 4 + 0];
        dy1[cx * 2 + 1] = s1[cx * 4 + 2];
        du[cx] = static_cast<uint8_t>((int(s0[cx * 4 + 1]) + int(s1[cx * 4 + 1]) + 1) >> 1);
        dv[cx] = static_cast<uint8_t>((int(s0[cx * 4 + 3]) + int(s1[cx * 4 + 3]) + 1) >> 1);
    }
}

LVS_YUV_AVX2_TARGET inline void bgra_pair_rows_avx2(const uint8_t* r0, const uint8_t* r1,
                                                    uint8_t* dy0, uint8_t* dy1,
                                                    uint8_t* du, uint8_t* dv, int cw) noexcept {
    const __m256i shuf_bgr = _mm256_setr_epi8(
        0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, -1, -1, -1, -1,
        0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, -1, -1, -1, -1);
    const __m128i c54  = _mm_set1_epi16(54);
    const __m128i c183 = _mm_set1_epi16(183);
    const __m128i c18  = _mm_set1_epi16(18);
    const __m128i c128 = _mm_set1_epi16(128);
    const __m128i c2   = _mm_set1_epi16(2);
    const __m128i cu_r = _mm_set1_epi16(-29);
    const __m128i cu_g = _mm_set1_epi16(-99);
    const __m128i cu_b = _mm_set1_epi16(128);
    const __m128i cv_r = _mm_set1_epi16(128);
    const __m128i cv_g = _mm_set1_epi16(-116);
    const __m128i cv_b = _mm_set1_epi16(-12);

    auto load_8_bgr = [&](const uint8_t* row, __m128i& b16, __m128i& g16, __m128i& r16) noexcept {
        const __m256i raw = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row));
        const __m256i sep = _mm256_shuffle_epi8(raw, shuf_bgr);
        const __m128i lo  = _mm256_castsi256_si128(sep);
        const __m128i hi  = _mm256_extracti128_si256(sep, 1);
        const __m128i bg  = _mm_unpacklo_epi32(lo, hi);  // B0..B7, G0..G7
        const __m128i ra  = _mm_unpackhi_epi32(lo, hi);  // R0..R7, 0..0
        b16 = _mm_cvtepu8_epi16(bg);
        g16 = _mm_cvtepu8_epi16(_mm_srli_si128(bg, 8));
        r16 = _mm_cvtepu8_epi16(ra);
    };

    int cx = 0;
    for (; cx + 4 <= cw; cx += 4) {
        __m128i b0, g0, r0v, b1, g1, r1v;
        load_8_bgr(r0 + size_t(cx) * 8u, b0, g0, r0v);
        load_8_bgr(r1 + size_t(cx) * 8u, b1, g1, r1v);

        const __m128i y0_16 = _mm_srli_epi16(
            _mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(r0v, c54),
                                        _mm_mullo_epi16(g0, c183)),
                          _mm_add_epi16(_mm_mullo_epi16(b0, c18), c128)),
            8);
        const __m128i y1_16 = _mm_srli_epi16(
            _mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(r1v, c54),
                                        _mm_mullo_epi16(g1, c183)),
                          _mm_add_epi16(_mm_mullo_epi16(b1, c18), c128)),
            8);

        const __m128i y0_8 = _mm_packus_epi16(y0_16, y0_16);
        const __m128i y1_8 = _mm_packus_epi16(y1_16, y1_16);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(dy0 + size_t(cx) * 2u), y0_8);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(dy1 + size_t(cx) * 2u), y1_8);

        // 2x2 chroma box average: (p00 + p01 + p10 + p11 + 2) >> 2
        const __m128i bv = _mm_add_epi16(b0, b1);
        const __m128i gv = _mm_add_epi16(g0, g1);
        const __m128i rv = _mm_add_epi16(r0v, r1v);
        const __m128i mb = _mm_srli_epi16(_mm_add_epi16(_mm_hadd_epi16(bv, bv), c2), 2);
        const __m128i mg = _mm_srli_epi16(_mm_add_epi16(_mm_hadd_epi16(gv, gv), c2), 2);
        const __m128i mr = _mm_srli_epi16(_mm_add_epi16(_mm_hadd_epi16(rv, rv), c2), 2);

        const __m128i u16 = _mm_add_epi16(
            _mm_srai_epi16(_mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(mr, cu_r),
                                                       _mm_mullo_epi16(mg, cu_g)),
                                         _mm_add_epi16(_mm_mullo_epi16(mb, cu_b), c128)),
                           8),
            c128);
        const __m128i v16 = _mm_add_epi16(
            _mm_srai_epi16(_mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(mr, cv_r),
                                                       _mm_mullo_epi16(mg, cv_g)),
                                         _mm_add_epi16(_mm_mullo_epi16(mb, cv_b), c128)),
                           8),
            c128);

        const uint32_t u4 = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(u16, u16)));
        const uint32_t v4 = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(v16, v16)));
        std::memcpy(du + cx, &u4, 4u);
        std::memcpy(dv + cx, &v4, 4u);
    }
    for (; cx < cw; ++cx) {
        const uint8_t* p00 = r0 + size_t(cx * 2 + 0) * 4u;
        const uint8_t* p01 = r0 + size_t(cx * 2 + 1) * 4u;
        const uint8_t* p10 = r1 + size_t(cx * 2 + 0) * 4u;
        const uint8_t* p11 = r1 + size_t(cx * 2 + 1) * 4u;

        dy0[cx * 2 + 0] = clamp_u8((54 * p00[2] + 183 * p00[1] + 18 * p00[0] + 128) >> 8);
        dy0[cx * 2 + 1] = clamp_u8((54 * p01[2] + 183 * p01[1] + 18 * p01[0] + 128) >> 8);
        dy1[cx * 2 + 0] = clamp_u8((54 * p10[2] + 183 * p10[1] + 18 * p10[0] + 128) >> 8);
        dy1[cx * 2 + 1] = clamp_u8((54 * p11[2] + 183 * p11[1] + 18 * p11[0] + 128) >> 8);

        const int mr = (int(p00[2]) + int(p01[2]) + int(p10[2]) + int(p11[2]) + 2) >> 2;
        const int mg = (int(p00[1]) + int(p01[1]) + int(p10[1]) + int(p11[1]) + 2) >> 2;
        const int mb = (int(p00[0]) + int(p01[0]) + int(p10[0]) + int(p11[0]) + 2) >> 2;
        du[cx] = clamp_u8(((-29 * mr - 99 * mg + 128 * mb + 128) >> 8) + 128);
        dv[cx] = clamp_u8(((128 * mr - 116 * mg - 12 * mb + 128) >> 8) + 128);
    }
}

LVS_YUV_AVX2_TARGET inline void i420_row_to_bgra_avx2_1to1(const uint8_t* sy, const uint8_t* su,
                                                           const uint8_t* sv, uint8_t* out, int w) noexcept {
    const __m256i zero   = _mm256_setzero_si256();
    const __m256i c128   = _mm256_set1_epi32(128);
    const __m256i c255   = _mm256_set1_epi32(255);
    const __m256i c475   = _mm256_set1_epi32(475);
    const __m256i c48    = _mm256_set1_epi32(48);
    const __m256i c120   = _mm256_set1_epi32(120);
    const __m256i c403   = _mm256_set1_epi32(403);
    const __m256i alpha  = _mm256_set1_epi32(static_cast<int>(0xFF000000u));

    int x = 0;
    for (; x + 8 <= w; x += 8) {
        const __m128i y8  = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sy + x));
        uint32_t u4 = 0, v4 = 0;
        std::memcpy(&u4, su + (x >> 1), 4u);
        std::memcpy(&v4, sv + (x >> 1), 4u);
        const __m128i u4v = _mm_cvtsi32_si128(static_cast<int>(u4));
        const __m128i v4v = _mm_cvtsi32_si128(static_cast<int>(v4));
        const __m128i u8  = _mm_unpacklo_epi8(u4v, u4v);
        const __m128i v8  = _mm_unpacklo_epi8(v4v, v4v);

        const __m256i y32 = _mm256_cvtepu8_epi32(y8);
        const __m256i u32 = _mm256_cvtepu8_epi32(u8);
        const __m256i v32 = _mm256_cvtepu8_epi32(v8);

        const __m256i c = _mm256_slli_epi32(y32, 8);
        const __m256i d = _mm256_sub_epi32(u32, c128);
        const __m256i e = _mm256_sub_epi32(v32, c128);

        __m256i b = _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(c, _mm256_mullo_epi32(d, c475)), c128), 8);
        __m256i g = _mm256_srai_epi32(
            _mm256_add_epi32(_mm256_sub_epi32(_mm256_sub_epi32(c, _mm256_mullo_epi32(d, c48)),
                                               _mm256_mullo_epi32(e, c120)),
                             c128),
            8);
        __m256i r = _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(c, _mm256_mullo_epi32(e, c403)), c128), 8);

        b = _mm256_min_epi32(_mm256_max_epi32(b, zero), c255);
        g = _mm256_min_epi32(_mm256_max_epi32(g, zero), c255);
        r = _mm256_min_epi32(_mm256_max_epi32(r, zero), c255);

        const __m256i bgra = _mm256_or_si256(
            _mm256_or_si256(b, _mm256_slli_epi32(g, 8)),
            _mm256_or_si256(_mm256_slli_epi32(r, 16), alpha));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + size_t(x) * 4u), bgra);
    }
    for (; x < w; ++x) {
        ycbcr_to_bgra_bt709(sy[x], su[x >> 1], sv[x >> 1], out + size_t(x) * 4u);
    }
}

LVS_YUV_AVX2_TARGET inline void i420_row_to_bgra_avx2_2to1(const uint8_t* sy, const uint8_t* su,
                                                           const uint8_t* sv, uint8_t* out, int dst_w) noexcept {
    const __m256i zero   = _mm256_setzero_si256();
    const __m256i c128   = _mm256_set1_epi32(128);
    const __m256i c255   = _mm256_set1_epi32(255);
    const __m256i c475   = _mm256_set1_epi32(475);
    const __m256i c48    = _mm256_set1_epi32(48);
    const __m256i c120   = _mm256_set1_epi32(120);
    const __m256i c403   = _mm256_set1_epi32(403);
    const __m256i alpha  = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
    const __m128i shuf_e = _mm_setr_epi8(0, 2, 4, 6, 8, 10, 12, 14, -1, -1, -1, -1, -1, -1, -1, -1);

    int x = 0;
    for (; x + 8 <= dst_w; x += 8) {
        const __m128i y16 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(sy + size_t(x) * 2u));
        const __m128i y8  = _mm_shuffle_epi8(y16, shuf_e);
        const __m128i u8  = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(su + x));
        const __m128i v8  = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sv + x));

        const __m256i y32 = _mm256_cvtepu8_epi32(y8);
        const __m256i u32 = _mm256_cvtepu8_epi32(u8);
        const __m256i v32 = _mm256_cvtepu8_epi32(v8);

        const __m256i c = _mm256_slli_epi32(y32, 8);
        const __m256i d = _mm256_sub_epi32(u32, c128);
        const __m256i e = _mm256_sub_epi32(v32, c128);

        __m256i b = _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(c, _mm256_mullo_epi32(d, c475)), c128), 8);
        __m256i g = _mm256_srai_epi32(
            _mm256_add_epi32(_mm256_sub_epi32(_mm256_sub_epi32(c, _mm256_mullo_epi32(d, c48)),
                                               _mm256_mullo_epi32(e, c120)),
                             c128),
            8);
        __m256i r = _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(c, _mm256_mullo_epi32(e, c403)), c128), 8);

        b = _mm256_min_epi32(_mm256_max_epi32(b, zero), c255);
        g = _mm256_min_epi32(_mm256_max_epi32(g, zero), c255);
        r = _mm256_min_epi32(_mm256_max_epi32(r, zero), c255);

        const __m256i bgra = _mm256_or_si256(
            _mm256_or_si256(b, _mm256_slli_epi32(g, 8)),
            _mm256_or_si256(_mm256_slli_epi32(r, 16), alpha));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + size_t(x) * 4u), bgra);
    }
    for (; x < dst_w; ++x) {
        ycbcr_to_bgra_bt709(sy[x * 2], su[x], sv[x], out + size_t(x) * 4u);
    }
}

inline void i420_row_to_bgra_sse2_1to1(const uint8_t* sy, const uint8_t* su,
                                       const uint8_t* sv, uint8_t* out, int w) noexcept {
    const __m128i zero  = _mm_setzero_si128();
    const __m128i c128_16 = _mm_set1_epi16(128);
    const __m128i c128_32 = _mm_set1_epi32(128);
    const __m128i c475  = _mm_set1_epi32(475);
    const __m128i c48   = _mm_set1_epi32(48);
    const __m128i c120  = _mm_set1_epi32(120);
    const __m128i c403  = _mm_set1_epi32(403);
    const __m128i alpha = _mm_set1_epi32(static_cast<int>(0xFF000000u));
    const __m128i mask16 = _mm_set1_epi32(0x0000FFFF);

    auto clamp0_255_sse2 = [&](const __m128i v32) noexcept -> __m128i {
        const __m128i p16 = _mm_packs_epi32(v32, v32);
        const __m128i p8  = _mm_packus_epi16(p16, p16);
        return _mm_unpacklo_epi16(_mm_unpacklo_epi8(p8, zero), zero);
    };

    int x = 0;
    for (; x + 4 <= w; x += 4) {
        uint32_t y4 = 0;
        uint16_t u2 = 0, v2 = 0;
        std::memcpy(&y4, sy + x, 4u);
        std::memcpy(&u2, su + (x >> 1), 2u);
        std::memcpy(&v2, sv + (x >> 1), 2u);

        const __m128i y16 = _mm_unpacklo_epi8(_mm_cvtsi32_si128(static_cast<int>(y4)), zero);
        const __m128i u8  = _mm_unpacklo_epi8(_mm_cvtsi32_si128(static_cast<int>(u2)),
                                              _mm_cvtsi32_si128(static_cast<int>(u2)));
        const __m128i v8  = _mm_unpacklo_epi8(_mm_cvtsi32_si128(static_cast<int>(v2)),
                                              _mm_cvtsi32_si128(static_cast<int>(v2)));
        const __m128i u16 = _mm_unpacklo_epi8(u8, zero);
        const __m128i v16 = _mm_unpacklo_epi8(v8, zero);

        const __m128i d16   = _mm_sub_epi16(u16, c128_16);
        const __m128i e16   = _mm_sub_epi16(v16, c128_16);

        // Place signed 16-bit values in low 16 bits of each 32-bit lane (high 16 bits = 0)
        const __m128i y_lo = _mm_and_si128(_mm_unpacklo_epi16(y16, zero), mask16);
        const __m128i d_lo = _mm_and_si128(_mm_unpacklo_epi16(d16, zero), mask16);
        const __m128i e_lo = _mm_and_si128(_mm_unpacklo_epi16(e16, zero), mask16);

        const __m128i c = _mm_slli_epi32(y_lo, 8);
        __m128i b = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(c, _mm_madd_epi16(d_lo, c475)), c128_32), 8);
        __m128i g = _mm_srai_epi32(
            _mm_add_epi32(_mm_sub_epi32(_mm_sub_epi32(c, _mm_madd_epi16(d_lo, c48)),
                                        _mm_madd_epi16(e_lo, c120)),
                          c128_32),
            8);
        __m128i r = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(c, _mm_madd_epi16(e_lo, c403)), c128_32), 8);

        b = clamp0_255_sse2(b);
        g = clamp0_255_sse2(g);
        r = clamp0_255_sse2(r);

        const __m128i bgra = _mm_or_si128(
            _mm_or_si128(b, _mm_slli_epi32(g, 8)),
            _mm_or_si128(_mm_slli_epi32(r, 16), alpha));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + size_t(x) * 4u), bgra);
    }
    for (; x < w; ++x) {
        ycbcr_to_bgra_bt709(sy[x], su[x >> 1], sv[x >> 1], out + size_t(x) * 4u);
    }
}

#elif LVS_YUV_ARCH_NEON

inline void nv12_uv_row_neon(const uint8_t* uv, uint8_t* du, uint8_t* dv, int cw) noexcept {
    int c = 0;
    for (; c + 16 <= cw; c += 16) {
        const uint8x16_t v0 = vld1q_u8(uv + size_t(c) * 2u);
        const uint8x16_t v1 = vld1q_u8(uv + size_t(c) * 2u + 16u);
        vst1q_u8(du + c, vuzp1q_u8(v0, v1));
        vst1q_u8(dv + c, vuzp2q_u8(v0, v1));
    }
    for (; c < cw; ++c) {
        du[c] = uv[c * 2 + 0];
        dv[c] = uv[c * 2 + 1];
    }
}

inline void yuy2_pair_rows_neon(const uint8_t* s0, const uint8_t* s1,
                                uint8_t* dy0, uint8_t* dy1,
                                uint8_t* du, uint8_t* dv, int cw) noexcept {
    int cx = 0;
    for (; cx + 8 <= cw; cx += 8) {
        const uint8x16_t a0 = vld1q_u8(s0 + size_t(cx) * 4u);
        const uint8x16_t b0 = vld1q_u8(s0 + size_t(cx) * 4u + 16u);
        const uint8x16_t a1 = vld1q_u8(s1 + size_t(cx) * 4u);
        const uint8x16_t b1 = vld1q_u8(s1 + size_t(cx) * 4u + 16u);
        vst1q_u8(dy0 + size_t(cx) * 2u, vuzp1q_u8(a0, b0));
        vst1q_u8(dy1 + size_t(cx) * 2u, vuzp1q_u8(a1, b1));

        const uint8x16_t uv_a = vuzp2q_u8(vrhaddq_u8(a0, a1), vrhaddq_u8(b0, b1));
        const uint8x8_t lo = vget_low_u8(uv_a);
        const uint8x8_t hi = vget_high_u8(uv_a);
        vst1_u8(du + cx, vuzp1_u8(lo, hi));
        vst1_u8(dv + cx, vuzp2_u8(lo, hi));
    }
    for (; cx < cw; ++cx) {
        dy0[cx * 2 + 0] = s0[cx * 4 + 0];
        dy0[cx * 2 + 1] = s0[cx * 4 + 2];
        dy1[cx * 2 + 0] = s1[cx * 4 + 0];
        dy1[cx * 2 + 1] = s1[cx * 4 + 2];
        du[cx] = static_cast<uint8_t>((int(s0[cx * 4 + 1]) + int(s1[cx * 4 + 1]) + 1) >> 1);
        dv[cx] = static_cast<uint8_t>((int(s0[cx * 4 + 3]) + int(s1[cx * 4 + 3]) + 1) >> 1);
    }
}

inline void bgra_pair_rows_neon(const uint8_t* r0, const uint8_t* r1,
                                uint8_t* dy0, uint8_t* dy1,
                                uint8_t* du, uint8_t* dv, int cw) noexcept {
    const uint8x8_t c54  = vdup_n_u8(54);
    const uint8x8_t c183 = vdup_n_u8(183);
    const uint8x8_t c18  = vdup_n_u8(18);
    int cx = 0;
    for (; cx + 4 <= cw; cx += 4) {
        const uint8x8x4_t p0 = vld4_u8(r0 + size_t(cx) * 8u);
        const uint8x8x4_t p1 = vld4_u8(r1 + size_t(cx) * 8u);
        uint16x8_t y0 = vmull_u8(p0.val[2], c54);
        y0 = vmlal_u8(y0, p0.val[1], c183);
        y0 = vmlal_u8(y0, p0.val[0], c18);
        uint16x8_t y1 = vmull_u8(p1.val[2], c54);
        y1 = vmlal_u8(y1, p1.val[1], c183);
        y1 = vmlal_u8(y1, p1.val[0], c18);
        vst1_u8(dy0 + size_t(cx) * 2u, vrshrn_n_u16(y0, 8));
        vst1_u8(dy1 + size_t(cx) * 2u, vrshrn_n_u16(y1, 8));

        const uint16x4_t mb = vrshr_n_u16(vpadd_u16(vget_low_u16(vaddl_u8(p0.val[0], p1.val[0])),
                                                    vget_high_u16(vaddl_u8(p0.val[0], p1.val[0]))), 2);
        const uint16x4_t mg = vrshr_n_u16(vpadd_u16(vget_low_u16(vaddl_u8(p0.val[1], p1.val[1])),
                                                    vget_high_u16(vaddl_u8(p0.val[1], p1.val[1]))), 2);
        const uint16x4_t mr = vrshr_n_u16(vpadd_u16(vget_low_u16(vaddl_u8(p0.val[2], p1.val[2])),
                                                    vget_high_u16(vaddl_u8(p0.val[2], p1.val[2]))), 2);
        const int16x4_t srb = vreinterpret_s16_u16(mr);
        const int16x4_t sgb = vreinterpret_s16_u16(mg);
        const int16x4_t sbb = vreinterpret_s16_u16(mb);
        int16x4_t u16 = vadd_s16(vrshr_n_s16(vadd_s16(vadd_s16(vmul_n_s16(srb, -29), vmul_n_s16(sgb, -99)),
                                                      vmul_n_s16(sbb, 128)), 8), vdup_n_s16(128));
        int16x4_t v16 = vadd_s16(vrshr_n_s16(vadd_s16(vadd_s16(vmul_n_s16(srb, 128), vmul_n_s16(sgb, -116)),
                                                      vmul_n_s16(sbb, -12)), 8), vdup_n_s16(128));
        uint8x8_t u8 = vqmovun_s16(vcombine_s16(u16, u16));
        uint8x8_t v8 = vqmovun_s16(vcombine_s16(v16, v16));
        vst1_lane_u32(reinterpret_cast<uint32_t*>(du + cx), vreinterpret_u32_u8(u8), 0);
        vst1_lane_u32(reinterpret_cast<uint32_t*>(dv + cx), vreinterpret_u32_u8(v8), 0);
    }
    for (; cx < cw; ++cx) {
        const uint8_t* p00 = r0 + size_t(cx * 2 + 0) * 4u;
        const uint8_t* p01 = r0 + size_t(cx * 2 + 1) * 4u;
        const uint8_t* p10 = r1 + size_t(cx * 2 + 0) * 4u;
        const uint8_t* p11 = r1 + size_t(cx * 2 + 1) * 4u;
        dy0[cx * 2 + 0] = clamp_u8((54 * p00[2] + 183 * p00[1] + 18 * p00[0] + 128) >> 8);
        dy0[cx * 2 + 1] = clamp_u8((54 * p01[2] + 183 * p01[1] + 18 * p01[0] + 128) >> 8);
        dy1[cx * 2 + 0] = clamp_u8((54 * p10[2] + 183 * p10[1] + 18 * p10[0] + 128) >> 8);
        dy1[cx * 2 + 1] = clamp_u8((54 * p11[2] + 183 * p11[1] + 18 * p11[0] + 128) >> 8);
        const int mr = (int(p00[2]) + int(p01[2]) + int(p10[2]) + int(p11[2]) + 2) >> 2;
        const int mg = (int(p00[1]) + int(p01[1]) + int(p10[1]) + int(p11[1]) + 2) >> 2;
        const int mb = (int(p00[0]) + int(p01[0]) + int(p10[0]) + int(p11[0]) + 2) >> 2;
        du[cx] = clamp_u8(((-29 * mr - 99 * mg + 128 * mb + 128) >> 8) + 128);
        dv[cx] = clamp_u8(((128 * mr - 116 * mg - 12 * mb + 128) >> 8) + 128);
    }
}

inline void i420_row_to_bgra_neon_1to1(const uint8_t* sy, const uint8_t* su,
                                       const uint8_t* sv, uint8_t* out, int w) noexcept {
    const int32x4_t zero = vdupq_n_s32(0);
    const int32x4_t c128 = vdupq_n_s32(128);
    const int32x4_t c255 = vdupq_n_s32(255);
    int x = 0;
    for (; x + 8 <= w; x += 8) {
        const uint8x8_t y8  = vld1_u8(sy + x);
        uint32_t u4 = 0, v4 = 0;
        std::memcpy(&u4, su + (x >> 1), 4u);
        std::memcpy(&v4, sv + (x >> 1), 4u);
        const uint8x8_t u8 = vzip1_u8(vreinterpret_u8_u32(vdup_n_u32(u4)),
                                      vreinterpret_u8_u32(vdup_n_u32(u4)));
        const uint8x8_t v8 = vzip1_u8(vreinterpret_u8_u32(vdup_n_u32(v4)),
                                      vreinterpret_u8_u32(vdup_n_u32(v4)));
        const uint16x8_t y16 = vmovl_u8(y8);
        const uint16x8_t u16 = vmovl_u8(u8);
        const uint16x8_t v16 = vmovl_u8(v8);

        auto conv4 = [&](uint16x4_t yq, uint16x4_t uq, uint16x4_t vq,
                         int32x4_t& ob, int32x4_t& og, int32x4_t& or_) noexcept {
            const int32x4_t c = vshlq_n_s32(vreinterpretq_s32_u32(vmovl_u16(yq)), 8);
            const int32x4_t d = vsubq_s32(vreinterpretq_s32_u32(vmovl_u16(uq)), c128);
            const int32x4_t e = vsubq_s32(vreinterpretq_s32_u32(vmovl_u16(vq)), c128);
            ob  = vminq_s32(vmaxq_s32(vshrq_n_s32(vaddq_s32(vmlaq_n_s32(c, d, 475), c128), 8), zero), c255);
            og  = vminq_s32(vmaxq_s32(vshrq_n_s32(vaddq_s32(vmlsq_n_s32(vmlsq_n_s32(c, d, 48), e, 120), c128), 8), zero), c255);
            or_ = vminq_s32(vmaxq_s32(vshrq_n_s32(vaddq_s32(vmlaq_n_s32(c, e, 403), c128), 8), zero), c255);
        };
        int32x4_t bl, gl, rl, bh, gh, rh;
        conv4(vget_low_u16(y16), vget_low_u16(u16), vget_low_u16(v16), bl, gl, rl);
        conv4(vget_high_u16(y16), vget_high_u16(u16), vget_high_u16(v16), bh, gh, rh);

        uint8x8x4_t bgra{};
        bgra.val[0] = vmovn_u16(vcombine_u16(vmovn_u32(vreinterpretq_u32_s32(bl)), vmovn_u32(vreinterpretq_u32_s32(bh))));
        bgra.val[1] = vmovn_u16(vcombine_u16(vmovn_u32(vreinterpretq_u32_s32(gl)), vmovn_u32(vreinterpretq_u32_s32(gh))));
        bgra.val[2] = vmovn_u16(vcombine_u16(vmovn_u32(vreinterpretq_u32_s32(rl)), vmovn_u32(vreinterpretq_u32_s32(rh))));
        bgra.val[3] = vdup_n_u8(255u);
        vst4_u8(out + size_t(x) * 4u, bgra);
    }
    for (; x < w; ++x) {
        ycbcr_to_bgra_bt709(sy[x], su[x >> 1], sv[x >> 1], out + size_t(x) * 4u);
    }
}

#endif

}  // namespace simd_detail

// Fast NV12 -> Planar I420 (AVX2 / SSE2 / ARM NEON + exact scalar tail)
inline void nv12_to_i420(const uint8_t* src_y, int y_stride,
                         const uint8_t* src_uv, int uv_stride,
                         int w, int h, PlanarI420Frame& out,
                         bool expand_limited_range = false) {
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
#if LVS_YUV_ARCH_X86
    const bool use_avx2 = simd::cpu_has_avx2();
    for (int r = 0; r < ch; ++r) {
        const uint8_t* uv = src_uv + size_t(r) * size_t(uv_stride);
        uint8_t* du       = out.u.data() + size_t(r) * size_t(cw);
        uint8_t* dv       = out.v.data() + size_t(r) * size_t(cw);
        if (use_avx2) {
            simd_detail::nv12_uv_row_avx2(uv, du, dv, cw);
        } else {
            simd_detail::nv12_uv_row_sse2(uv, du, dv, cw);
        }
    }
#elif LVS_YUV_ARCH_NEON
    for (int r = 0; r < ch; ++r) {
        simd_detail::nv12_uv_row_neon(src_uv + size_t(r) * size_t(uv_stride),
                                      out.u.data() + size_t(r) * size_t(cw),
                                      out.v.data() + size_t(r) * size_t(cw), cw);
    }
#else
    nv12_to_i420_scalar(src_y, y_stride, src_uv, uv_stride, w, h, out);
#endif
    if (expand_limited_range) {
        expand_limited_to_full_i420(out);
    }
}

// Fast YUY2 (Y0 U0 Y1 V0 packed 4:2:2) -> Planar I420 (AVX2 / SSE2 / ARM NEON + exact scalar tail)
inline void yuy2_to_i420(const uint8_t* src, int src_stride,
                         int w, int h, PlanarI420Frame& out,
                         bool expand_limited_range = false) {
    w &= ~1;
    h &= ~1;
    out.resize(w, h);
    if (w <= 0 || h <= 0) return;
    const int cw = w / 2;
    const int ch = h / 2;
#if LVS_YUV_ARCH_X86
    const bool use_avx2 = simd::cpu_has_avx2();
    for (int cy = 0; cy < ch; ++cy) {
        const uint8_t* s0 = src + size_t(cy * 2 + 0) * size_t(src_stride);
        const uint8_t* s1 = src + size_t(cy * 2 + 1) * size_t(src_stride);
        uint8_t* dy0      = out.y.data() + size_t(cy * 2 + 0) * size_t(w);
        uint8_t* dy1      = out.y.data() + size_t(cy * 2 + 1) * size_t(w);
        uint8_t* du       = out.u.data() + size_t(cy) * size_t(cw);
        uint8_t* dv       = out.v.data() + size_t(cy) * size_t(cw);
        if (use_avx2) {
            simd_detail::yuy2_pair_rows_avx2(s0, s1, dy0, dy1, du, dv, cw);
        } else {
            simd_detail::yuy2_pair_rows_sse2(s0, s1, dy0, dy1, du, dv, cw);
        }
    }
#elif LVS_YUV_ARCH_NEON
    for (int cy = 0; cy < ch; ++cy) {
        simd_detail::yuy2_pair_rows_neon(
            src + size_t(cy * 2 + 0) * size_t(src_stride),
            src + size_t(cy * 2 + 1) * size_t(src_stride),
            out.y.data() + size_t(cy * 2 + 0) * size_t(w),
            out.y.data() + size_t(cy * 2 + 1) * size_t(w),
            out.u.data() + size_t(cy) * size_t(cw),
            out.v.data() + size_t(cy) * size_t(cw), cw);
    }
#else
    yuy2_to_i420_scalar(src, src_stride, w, h, out);
#endif
    if (expand_limited_range) {
        expand_limited_to_full_i420(out);
    }
}

// BGRA8888 / RGB32 -> Planar I420 (AVX2 / ARM NEON + exact scalar tail)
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
#if LVS_YUV_ARCH_X86
    if (simd::cpu_has_avx2()) {
        for (int cy = 0; cy < ch; ++cy) {
            simd_detail::bgra_pair_rows_avx2(
                row_ptr(cy * 2 + 0), row_ptr(cy * 2 + 1),
                out.y.data() + size_t(cy * 2 + 0) * size_t(w),
                out.y.data() + size_t(cy * 2 + 1) * size_t(w),
                out.u.data() + size_t(cy) * size_t(cw),
                out.v.data() + size_t(cy) * size_t(cw), cw);
        }
        return;
    }
    bgra_to_i420_scalar(src, src_stride, bottom_up, w, h, out);
#elif LVS_YUV_ARCH_NEON
    for (int cy = 0; cy < ch; ++cy) {
        simd_detail::bgra_pair_rows_neon(
            row_ptr(cy * 2 + 0), row_ptr(cy * 2 + 1),
            out.y.data() + size_t(cy * 2 + 0) * size_t(w),
            out.y.data() + size_t(cy * 2 + 1) * size_t(w),
            out.u.data() + size_t(cy) * size_t(cw),
            out.v.data() + size_t(cy) * size_t(cw), cw);
    }
#else
    bgra_to_i420_scalar(src, src_stride, bottom_up, w, h, out);
#endif
}

// Planar I420 -> BGRA8888 (AVX2 / SSE2 / ARM NEON + exact scalar tail)
inline void i420_to_bgra_preview(const PlanarI420Frame& in,
                                 int dst_w, int dst_h,
                                 uint8_t* dst_bgra, int dst_stride) {
    if (in.width <= 0 || in.height <= 0 || dst_w <= 0 || dst_h <= 0 || !dst_bgra) return;
    const int sw  = in.width;
    const int sh  = in.height;
    const int scw = sw / 2;

    if (sw == dst_w && sh == dst_h) {
#if LVS_YUV_ARCH_X86
        const bool use_avx2 = simd::cpu_has_avx2();
        for (int y = 0; y < dst_h; ++y) {
            const uint8_t* sy = in.y.data() + size_t(y) * size_t(sw);
            const uint8_t* su = in.u.data() + size_t(y / 2) * size_t(scw);
            const uint8_t* sv = in.v.data() + size_t(y / 2) * size_t(scw);
            uint8_t* out      = dst_bgra + size_t(y) * size_t(dst_stride);
            if (use_avx2) {
                simd_detail::i420_row_to_bgra_avx2_1to1(sy, su, sv, out, dst_w);
            } else {
                simd_detail::i420_row_to_bgra_sse2_1to1(sy, su, sv, out, dst_w);
            }
        }
        return;
#elif LVS_YUV_ARCH_NEON
        for (int y = 0; y < dst_h; ++y) {
            simd_detail::i420_row_to_bgra_neon_1to1(
                in.y.data() + size_t(y) * size_t(sw),
                in.u.data() + size_t(y / 2) * size_t(scw),
                in.v.data() + size_t(y / 2) * size_t(scw),
                dst_bgra + size_t(y) * size_t(dst_stride), dst_w);
        }
        return;
#else
        i420_to_bgra_preview_scalar(in, dst_w, dst_h, dst_bgra, dst_stride);
        return;
#endif
    }

#if LVS_YUV_ARCH_X86
    // Fast 2:1 downscale path (e.g. 1920x1080 -> 960x540 local 3x3 preview)
    if (sw == dst_w * 2 && sh == dst_h * 2 && simd::cpu_has_avx2()) {
        for (int y = 0; y < dst_h; ++y) {
            const int sy_idx  = y * 2;
            const uint8_t* sy = in.y.data() + size_t(sy_idx) * size_t(sw);
            const uint8_t* su = in.u.data() + size_t(y) * size_t(scw);
            const uint8_t* sv = in.v.data() + size_t(y) * size_t(scw);
            uint8_t* out      = dst_bgra + size_t(y) * size_t(dst_stride);
            simd_detail::i420_row_to_bgra_avx2_2to1(sy, su, sv, out, dst_w);
        }
        return;
    }
#endif

    i420_to_bgra_preview_scalar(in, dst_w, dst_h, dst_bgra, dst_stride);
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
