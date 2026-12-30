// Android MediaCodec ByteBuffer YUV420 layout resolver and NV12 converter.
//
// Different Android VP9/AV1 decoders emit different ByteBuffer layouts even for the same 8-bit 4:2:0 video track:
//   * 0x15 (COLOR_FormatYUV420SemiPlanar) / 0x27 (PackedSemiPlanar) / 0x7FA30C04 (QCOM 32m): NV12 (Y, interleaved UV)
//   * 0x13 (COLOR_FormatYUV420Planar) / 0x14 (PackedPlanar): I420 (Y, separate U plane, separate V plane)
//   * 0x32315659 (HAL_PIXEL_FORMAT_YV12) / 0x7F000200 (MTK YV12): YV12 (Y, separate V plane, separate U plane)
//   * 0x11 (HAL_PIXEL_FORMAT_YCrCb_420_SP): NV21 (Y, interleaved VU)
// Codec2 and Stagefright also attach an "image-data" buffer (AOSP MediaImage2) to the output format describing each
// plane's exact byte offset, pixel stride and row stride. Preferring MediaImage2 when valid and falling back to the
// explicit color-format rules covers both standard planar/semi-planar outputs and vendor padding quirks.
//
// Header-only and free of Android NDK types so host unit tests exercise every layout and bounds check directly.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace nx::movie_android::yuv {

constexpr uint32_t kColorNV21 = 0x11;                       // HAL_PIXEL_FORMAT_YCrCb_420_SP (Y, interleaved VU)
constexpr uint32_t kColorYUV420Planar = 0x13;               // COLOR_FormatYUV420Planar (I420: Y, U, V)
constexpr uint32_t kColorYUV420PackedPlanar = 0x14;         // COLOR_FormatYUV420PackedPlanar (I420)
constexpr uint32_t kColorYUV420SemiPlanar = 0x15;           // COLOR_FormatYUV420SemiPlanar (NV12: Y, interleaved UV)
constexpr uint32_t kColorYUV420PackedSemiPlanar = 0x27;     // COLOR_FormatYUV420PackedSemiPlanar (NV12)
constexpr uint32_t kColorTIYUV420PackedSemiPlanar = 0x7F000100u;
constexpr uint32_t kColorMtkYV12 = 0x7F000200u;             // OMX_MTK_COLOR_FormatYV12 (Y, V, U)
constexpr uint32_t kColorYUV420Flexible = 0x7F420888u;      // COLOR_FormatYUV420Flexible (paired with image-data)
constexpr uint32_t kColorQcomSemiPlanar32m = 0x7FA30C04u;   // OMX_QCOM_COLOR_FormatYUV420PackedSemiPlanar32m
constexpr uint32_t kColorHalYV12 = 0x32315659u;             // HAL_PIXEL_FORMAT_YV12 ('YV12': Y, V, U; 16B UV stride)

struct FormatInfo {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t slice_height = 0;
    uint32_t color_format = kColorYUV420SemiPlanar;
    bool has_crop = false;
    int32_t crop_left = 0;
    int32_t crop_top = 0;
    int32_t crop_right = 0;
    int32_t crop_bottom = 0;
    const void* image_data = nullptr;
    size_t image_data_size = 0;
};

struct Plane {
    size_t offset = 0;
    uint32_t col_inc = 1;
    uint32_t row_inc = 0;
};

struct Layout {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t bit_depth = 8;
    uint32_t sample_bytes = 1;  // 1 (8-bit) or 2 (10..16-bit little-endian, MSB-aligned or LSB-aligned per MediaImage2)
    Plane y, u, v;
    const char* kind = "nv12";
    bool from_image_data = false;
    bool known_color = true;
    // Secondary luma-slab / chroma-stride variants when a vendor format leaves padding optional across buffer sizes.
    bool qcom_32m_align = false;
    bool yv12_align16 = false;
    uint32_t raw_stride = 0;
    uint32_t raw_slice = 0;
    uint32_t crop_x = 0;
    uint32_t crop_y = 0;
};

inline uint32_t read_u32_le(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline int32_t read_i32_le(const uint8_t* p) {
    int32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline const char* classify_planes(const Plane& u, const Plane& v, bool from_img) {
    if (u.col_inc == 2 && v.col_inc == 2 && u.row_inc == v.row_inc) {
        if (v.offset == u.offset + 1) return from_img ? "nv12-image" : "nv12";
        if (u.offset == v.offset + 1) return from_img ? "nv21-image" : "nv21";
    }
    if (u.col_inc == 1 && v.col_inc == 1) {
        if (u.offset <= v.offset) return from_img ? "i420-image" : "i420";
        return from_img ? "yv12-image" : "yv12";
    }
    return from_img ? "flex-image" : "yuv420";
}

// Parse AOSP's MediaImage2 binary blob ("image-data" in AMediaFormat, frameworks/native/.../VideoAPI.h).
inline bool parse_media_image2(const FormatInfo& fmt, Layout& out) {
    constexpr size_t kHeaderBytes = 24;
    constexpr size_t kPlaneBytes = 20;
    if (!fmt.image_data || fmt.image_data_size < kHeaderBytes + 3 * kPlaneBytes) return false;
    const auto* b = static_cast<const uint8_t*>(fmt.image_data);
    const uint32_t type = read_u32_le(b + 0);       // 1 = MEDIA_IMAGE_TYPE_YUV, 2 = MEDIA_IMAGE_TYPE_YUVA
    const uint32_t num_planes = read_u32_le(b + 4);
    const uint32_t img_w = read_u32_le(b + 8);
    const uint32_t img_h = read_u32_le(b + 12);
    const uint32_t bit_depth = read_u32_le(b + 16);
    const uint32_t bit_alloc = read_u32_le(b + 20);
    if ((type != 1 && type != 2) || num_planes < 3 || img_w == 0 || img_h == 0) return false;
    if ((bit_alloc != 8 && bit_alloc != 16) || bit_depth < 8 || bit_depth > bit_alloc) return false;

    Plane planes[3]{};
    for (int i = 0; i < 3; i++) {
        const uint8_t* pb = b + kHeaderBytes + size_t(i) * kPlaneBytes;
        const uint32_t off = read_u32_le(pb + 0);
        const int32_t col = read_i32_le(pb + 4);
        const int32_t row = read_i32_le(pb + 8);
        const uint32_t hsub = read_u32_le(pb + 12);
        const uint32_t vsub = read_u32_le(pb + 16);
        const uint32_t want_sub = (i == 0) ? 1u : 2u;
        if (col <= 0 || row <= 0 || hsub != want_sub || vsub != want_sub) return false;
        planes[i] = Plane{size_t(off), uint32_t(col), uint32_t(row)};
    }

    uint32_t active_w = img_w;
    uint32_t active_h = img_h;
    if (fmt.has_crop && fmt.crop_left >= 0 && fmt.crop_top >= 0 && fmt.crop_right >= fmt.crop_left &&
        fmt.crop_bottom >= fmt.crop_top) {
        const uint32_t cw = uint32_t(fmt.crop_right - fmt.crop_left + 1);
        const uint32_t ch = uint32_t(fmt.crop_bottom - fmt.crop_top + 1);
        if (cw == img_w && ch == img_h) {
            // Codec2 (CCodecBuffers) already baked the crop offset into mPlane[i].mOffset and set mWidth/mHeight to
            // the cropped dimensions; applying crop_left/crop_top again would shift twice.
            active_w = cw;
            active_h = ch;
        } else if (uint32_t(fmt.crop_right) < img_w && uint32_t(fmt.crop_bottom) < img_h) {
            // OMX (ACodec) keeps mWidth/mHeight at the uncropped coded size; shift plane bases to the crop origin.
            const size_t cx = size_t(fmt.crop_left), cy = size_t(fmt.crop_top);
            planes[0].offset += cy * planes[0].row_inc + cx * planes[0].col_inc;
            planes[1].offset += (cy / 2) * planes[1].row_inc + (cx / 2) * planes[1].col_inc;
            planes[2].offset += (cy / 2) * planes[2].row_inc + (cx / 2) * planes[2].col_inc;
            active_w = cw;
            active_h = ch;
        }
    }

    out = Layout{};
    out.width = active_w;
    out.height = active_h;
    out.bit_depth = bit_depth;
    out.sample_bytes = bit_alloc / 8;
    out.y = planes[0];
    out.u = planes[1];
    out.v = planes[2];
    out.from_image_data = true;
    out.known_color = true;
    out.kind = classify_planes(out.u, out.v, true);
    return true;
}

inline void apply_crop(Layout& out, uint32_t cx, uint32_t cy) {
    out.y.offset += size_t(cy) * out.y.row_inc + size_t(cx) * out.y.col_inc;
    out.u.offset += size_t(cy / 2) * out.u.row_inc + size_t(cx / 2) * out.u.col_inc;
    out.v.offset += size_t(cy / 2) * out.v.row_inc + size_t(cx / 2) * out.v.col_inc;
}

inline Layout resolve_layout(const FormatInfo& fmt) {
    Layout out{};
    if (parse_media_image2(fmt, out)) return out;

    const uint32_t coded_w = fmt.width;
    const uint32_t coded_h = fmt.height;
    const uint32_t stride = fmt.stride >= coded_w && fmt.stride > 0 ? fmt.stride : coded_w;
    const uint32_t slice = fmt.slice_height >= coded_h && fmt.slice_height > 0 ? fmt.slice_height : coded_h;

    uint32_t active_w = coded_w;
    uint32_t active_h = coded_h;
    uint32_t cx = 0, cy = 0;
    if (fmt.has_crop && fmt.crop_left >= 0 && fmt.crop_top >= 0 && fmt.crop_right >= fmt.crop_left &&
        fmt.crop_bottom >= fmt.crop_top && uint32_t(fmt.crop_right) < stride && uint32_t(fmt.crop_bottom) < slice) {
        cx = uint32_t(fmt.crop_left);
        cy = uint32_t(fmt.crop_top);
        active_w = uint32_t(fmt.crop_right - fmt.crop_left + 1);
        active_h = uint32_t(fmt.crop_bottom - fmt.crop_top + 1);
    }

    out.width = active_w;
    out.height = active_h;
    out.bit_depth = 8;
    out.sample_bytes = 1;
    out.raw_stride = stride;
    out.raw_slice = slice;
    out.crop_x = cx;
    out.crop_y = cy;

    const size_t luma_slab = size_t(stride) * size_t(slice);
    const uint32_t uv_slice = (slice + 1) / 2;
    out.y = Plane{0, 1, stride};

    switch (fmt.color_format) {
        case kColorYUV420Planar:
        case kColorYUV420PackedPlanar: {
            const uint32_t uv_stride = (stride + 1) / 2;
            out.u = Plane{luma_slab, 1, uv_stride};
            out.v = Plane{luma_slab + size_t(uv_stride) * size_t(uv_slice), 1, uv_stride};
            out.kind = "i420";
            out.known_color = true;
            break;
        }
        case kColorHalYV12:
        case kColorMtkYV12: {
            // HAL_PIXEL_FORMAT_YV12 aligns each chroma row to 16 bytes; remember raw_stride so convert_to_nv12 can
            // fall back to unaligned stride/2 if a buffer was allocated tightly without chroma row alignment.
            const uint32_t uv_stride = ((stride / 2) + 15u) & ~15u;
            out.v = Plane{luma_slab, 1, uv_stride};
            out.u = Plane{luma_slab + size_t(uv_stride) * size_t(uv_slice), 1, uv_stride};
            out.kind = "yv12";
            out.known_color = true;
            out.yv12_align16 = uv_stride != (stride + 1) / 2;
            break;
        }
        case kColorNV21: {
            out.v = Plane{luma_slab, 2, stride};
            out.u = Plane{luma_slab + 1, 2, stride};
            out.kind = "nv21";
            out.known_color = true;
            break;
        }
        case kColorQcomSemiPlanar32m: {
            const size_t aligned_slab = (luma_slab + 4095u) & ~size_t(4095u);
            out.u = Plane{aligned_slab, 2, stride};
            out.v = Plane{aligned_slab + 1, 2, stride};
            out.kind = "nv12-qcom32m";
            out.known_color = true;
            out.qcom_32m_align = aligned_slab != luma_slab;
            break;
        }
        case kColorYUV420SemiPlanar:
        case kColorYUV420PackedSemiPlanar:
        case kColorTIYUV420PackedSemiPlanar:
        case kColorYUV420Flexible:
            out.u = Plane{luma_slab, 2, stride};
            out.v = Plane{luma_slab + 1, 2, stride};
            out.kind = "nv12";
            out.known_color = true;
            break;
        default:
            out.u = Plane{luma_slab, 2, stride};
            out.v = Plane{luma_slab + 1, 2, stride};
            out.kind = "nv12-fallback";
            out.known_color = false;
            break;
    }

    if (cx || cy) apply_crop(out, cx, cy);
    return out;
}

inline bool plane_fits(const Plane& p, uint32_t pw, uint32_t ph, uint32_t sample_bytes, size_t cap) {
    if (pw == 0 || ph == 0 || p.col_inc == 0 || p.row_inc == 0 || sample_bytes == 0) return false;
    const uint64_t last = uint64_t(p.offset) + uint64_t(ph - 1) * uint64_t(p.row_inc) +
                          uint64_t(pw - 1) * uint64_t(p.col_inc) + uint64_t(sample_bytes - 1);
    return last < uint64_t(cap);
}

inline bool layout_fits(const Layout& l, size_t cap) {
    if (l.width == 0 || l.height == 0) return false;
    const uint32_t cw = (l.width + 1) / 2;
    const uint32_t ch = (l.height + 1) / 2;
    return plane_fits(l.y, l.width, l.height, l.sample_bytes, cap) &&
           plane_fits(l.u, cw, ch, l.sample_bytes, cap) &&
           plane_fits(l.v, cw, ch, l.sample_bytes, cap);
}

inline uint8_t read_sample8(const uint8_t* p, uint32_t sample_bytes) {
    if (sample_bytes == 1) return *p;
    // MediaImage2 specification: usable bits in 16-bit allocations are always MSB-aligned (e.g. P010), so the top byte
    // carries the 8-bit component in little-endian memory.
    return p[1];
}

// Convert one decoded frame described by `base_layout` into tight NV12: out_w*out_h luma bytes followed by
// 2 * ((out_w + 1) / 2) * ((out_h + 1) / 2) interleaved UV chroma bytes.
inline bool convert_to_nv12(const uint8_t* src, size_t cap, const Layout& base_layout, uint32_t out_w, uint32_t out_h,
                            std::vector<uint8_t>& nv12) {
    if (!src || out_w == 0 || out_h == 0 || base_layout.width == 0 || base_layout.height == 0) return false;

    Layout l = base_layout;
    if (!layout_fits(l, cap)) {
        // Fallback for optional vendor padding when the buffer was sized without extra alignment bytes.
        if (l.yv12_align16 && l.raw_stride > 0 && l.raw_slice > 0) {
            const size_t luma_slab = size_t(l.raw_stride) * size_t(l.raw_slice);
            const uint32_t uv_stride = (l.raw_stride + 1) / 2;
            const uint32_t uv_slice = (l.raw_slice + 1) / 2;
            l.y = Plane{0, 1, l.raw_stride};
            l.v = Plane{luma_slab, 1, uv_stride};
            l.u = Plane{luma_slab + size_t(uv_stride) * size_t(uv_slice), 1, uv_stride};
            l.yv12_align16 = false;
            if (l.crop_x || l.crop_y) apply_crop(l, l.crop_x, l.crop_y);
        } else if (l.qcom_32m_align && l.raw_stride > 0 && l.raw_slice > 0) {
            const size_t luma_slab = size_t(l.raw_stride) * size_t(l.raw_slice);
            l.y = Plane{0, 1, l.raw_stride};
            l.u = Plane{luma_slab, 2, l.raw_stride};
            l.v = Plane{luma_slab + 1, 2, l.raw_stride};
            l.qcom_32m_align = false;
            if (l.crop_x || l.crop_y) apply_crop(l, l.crop_x, l.crop_y);
        }
        if (!layout_fits(l, cap)) return false;
    }

    const uint32_t src_w = l.width, src_h = l.height;
    const uint32_t src_cw = (src_w + 1) / 2, src_ch = (src_h + 1) / 2;
    const uint32_t out_cw = (out_w + 1) / 2, out_ch = (out_h + 1) / 2;
    const size_t y_bytes = size_t(out_w) * size_t(out_h);
    const size_t uv_bytes = size_t(out_cw) * size_t(out_ch) * 2;
    nv12.resize(y_bytes + uv_bytes);
    uint8_t* dst_y = nv12.data();
    uint8_t* dst_uv = dst_y + y_bytes;

    // Fast path: 8-bit 1:1 dimensions (1600x900 -> 1600x900, 1280x720 -> 1280x720, ...).
    if (l.sample_bytes == 1 && src_w == out_w && src_h == out_h) {
        const uint8_t* sy = src + l.y.offset;
        if (l.y.col_inc == 1 && l.y.row_inc == out_w) {
            std::memcpy(dst_y, sy, y_bytes);
        } else if (l.y.col_inc == 1) {
            for (uint32_t r = 0; r < out_h; r++)
                std::memcpy(dst_y + size_t(r) * out_w, sy + size_t(r) * l.y.row_inc, out_w);
        } else {
            for (uint32_t r = 0; r < out_h; r++) {
                const uint8_t* row = sy + size_t(r) * l.y.row_inc;
                uint8_t* drow = dst_y + size_t(r) * out_w;
                for (uint32_t x = 0; x < out_w; x++) drow[x] = row[size_t(x) * l.y.col_inc];
            }
        }

        if (l.u.col_inc == 2 && l.v.col_inc == 2 && l.v.offset == l.u.offset + 1 && l.u.row_inc == l.v.row_inc) {
            // Semi-planar NV12: already interleaved UV pairs.
            const uint8_t* suv = src + l.u.offset;
            const size_t row_bytes = size_t(out_cw) * 2;
            if (l.u.row_inc == row_bytes) {
                std::memcpy(dst_uv, suv, uv_bytes);
            } else {
                for (uint32_t r = 0; r < out_ch; r++)
                    std::memcpy(dst_uv + size_t(r) * row_bytes, suv + size_t(r) * l.u.row_inc, row_bytes);
            }
            return true;
        }

        if (l.u.col_inc == 2 && l.v.col_inc == 2 && l.u.offset == l.v.offset + 1 && l.u.row_inc == l.v.row_inc) {
            // Semi-planar NV21: interleaved VU pairs -> swap to UV.
            const uint8_t* svu = src + l.v.offset;
            for (uint32_t r = 0; r < out_ch; r++) {
                const uint8_t* __restrict srow = svu + size_t(r) * l.v.row_inc;
                uint8_t* __restrict drow = dst_uv + size_t(r) * out_cw * 2;
                for (uint32_t x = 0; x < out_cw; x++) {
                    const uint8_t v = srow[size_t(x) * 2];
                    const uint8_t u = srow[size_t(x) * 2 + 1];
                    drow[size_t(x) * 2] = u;
                    drow[size_t(x) * 2 + 1] = v;
                }
            }
            return true;
        }

        if (l.u.col_inc == 1 && l.v.col_inc == 1) {
            // Planar I420 (0x13/0x14) or YV12: zip separate U and V rows into interleaved NV12 UV pairs.
            const uint8_t* su = src + l.u.offset;
            const uint8_t* sv = src + l.v.offset;
            for (uint32_t r = 0; r < out_ch; r++) {
                const uint8_t* __restrict urow = su + size_t(r) * l.u.row_inc;
                const uint8_t* __restrict vrow = sv + size_t(r) * l.v.row_inc;
                uint8_t* __restrict drow = dst_uv + size_t(r) * out_cw * 2;
                for (uint32_t x = 0; x < out_cw; x++) {
                    drow[size_t(x) * 2] = urow[x];
                    drow[size_t(x) * 2 + 1] = vrow[x];
                }
            }
            return true;
        }
    }

    // General path: rescaling (src != out), 16-bit allocated samples, or non-standard pixel strides.
    const uint8_t* sy = src + l.y.offset;
    for (uint32_t y = 0; y < out_h; y++) {
        const uint32_t sy_i = src_h == out_h ? y : uint32_t(uint64_t(y) * src_h / out_h);
        const uint8_t* row = sy + size_t(sy_i) * l.y.row_inc;
        uint8_t* drow = dst_y + size_t(y) * out_w;
        for (uint32_t x = 0; x < out_w; x++) {
            const uint32_t sx_i = src_w == out_w ? x : uint32_t(uint64_t(x) * src_w / out_w);
            drow[x] = read_sample8(row + size_t(sx_i) * l.y.col_inc, l.sample_bytes);
        }
    }
    const uint8_t* su = src + l.u.offset;
    const uint8_t* sv = src + l.v.offset;
    for (uint32_t y = 0; y < out_ch; y++) {
        const uint32_t sy_i = src_ch == out_ch ? y : uint32_t(uint64_t(y) * src_ch / out_ch);
        const uint8_t* urow = su + size_t(sy_i) * l.u.row_inc;
        const uint8_t* vrow = sv + size_t(sy_i) * l.v.row_inc;
        uint8_t* drow = dst_uv + size_t(y) * out_cw * 2;
        for (uint32_t x = 0; x < out_cw; x++) {
            const uint32_t sx_i = src_cw == out_cw ? x : uint32_t(uint64_t(x) * src_cw / out_cw);
            drow[size_t(x) * 2] = read_sample8(urow + size_t(sx_i) * l.u.col_inc, l.sample_bytes);
            drow[size_t(x) * 2 + 1] = read_sample8(vrow + size_t(sx_i) * l.v.col_inc, l.sample_bytes);
        }
    }
    return true;
}

}  // namespace nx::movie_android::yuv
