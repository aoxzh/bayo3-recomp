// Host unit tests for runtime/src/movie_android_yuv.h: MediaCodec ByteBuffer YUV420 planar/semi-planar/MediaImage2
// layout resolution and tight NV12 conversion (including MediaTek MT6897 1600x900 COLOR_FormatYUV420Planar 0x13).
#include "movie_android_yuv.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

using namespace nx::movie_android::yuv;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        std::abort();
    }
}

uint8_t expected_y(uint32_t x, uint32_t y) { return uint8_t(((x * 7u + y * 13u + 19u) & 0xdfu) + 16u); }
uint8_t expected_u(uint32_t cx, uint32_t cy) { return uint8_t(((cx * 11u + cy * 5u + 41u) & 0x7fu) + 32u); }
uint8_t expected_v(uint32_t cx, uint32_t cy) { return uint8_t(((cx * 3u + cy * 17u + 97u) & 0x7fu) + 96u); }

void verify_nv12(const std::vector<uint8_t>& nv12, uint32_t w, uint32_t h, const char* label) {
    const uint32_t cw = (w + 1) / 2, ch = (h + 1) / 2;
    const size_t y_bytes = size_t(w) * h;
    const size_t uv_bytes = size_t(cw) * ch * 2;
    check(nv12.size() == y_bytes + uv_bytes, label);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            if (nv12[size_t(y) * w + x] != expected_y(x, y)) {
                std::fprintf(stderr, "FAIL (%s): Y mismatch at (%u,%u): got %u want %u\n", label, x, y,
                             unsigned(nv12[size_t(y) * w + x]), unsigned(expected_y(x, y)));
                std::abort();
            }
        }
    }
    const uint8_t* uv = nv12.data() + y_bytes;
    for (uint32_t cy = 0; cy < ch; cy++) {
        for (uint32_t cx = 0; cx < cw; cx++) {
            const uint8_t u = uv[(size_t(cy) * cw + cx) * 2];
            const uint8_t v = uv[(size_t(cy) * cw + cx) * 2 + 1];
            if (u != expected_u(cx, cy) || v != expected_v(cx, cy)) {
                std::fprintf(stderr, "FAIL (%s): UV mismatch at (%u,%u): got (%u,%u) want (%u,%u)\n", label, cx, cy,
                             unsigned(u), unsigned(v), unsigned(expected_u(cx, cy)), unsigned(expected_v(cx, cy)));
                std::abort();
            }
        }
    }
}

void write_u32_le(uint8_t* p, uint32_t v) { std::memcpy(p, &v, sizeof(v)); }
void write_i32_le(uint8_t* p, int32_t v) { std::memcpy(p, &v, sizeof(v)); }

std::vector<uint8_t> make_media_image2(uint32_t w, uint32_t h, uint32_t bit_depth, uint32_t bit_alloc, Plane y, Plane u,
                                       Plane v) {
    std::vector<uint8_t> b(104, 0);
    write_u32_le(b.data() + 0, 1);  // MEDIA_IMAGE_TYPE_YUV
    write_u32_le(b.data() + 4, 3);  // mNumPlanes
    write_u32_le(b.data() + 8, w);
    write_u32_le(b.data() + 12, h);
    write_u32_le(b.data() + 16, bit_depth);
    write_u32_le(b.data() + 20, bit_alloc);
    const Plane ps[3] = {y, u, v};
    for (int i = 0; i < 3; i++) {
        uint8_t* pb = b.data() + 24 + i * 20;
        write_u32_le(pb + 0, uint32_t(ps[i].offset));
        write_i32_le(pb + 4, int32_t(ps[i].col_inc));
        write_i32_le(pb + 8, int32_t(ps[i].row_inc));
        write_u32_le(pb + 12, i == 0 ? 1u : 2u);
        write_u32_le(pb + 16, i == 0 ? 1u : 2u);
    }
    return b;
}

// Issue #32 exact shape: MediaTek MT6897 1600x900 stride 1600 slice 900 color 0x13 (COLOR_FormatYUV420Planar / I420).
void test_mtk_i420_1600x900() {
    constexpr uint32_t kW = 1600, kH = 900;
    constexpr uint32_t kCW = kW / 2, kCH = kH / 2;
    std::vector<uint8_t> i420(size_t(kW) * kH * 3 / 2, 0xaa);
    uint8_t* py = i420.data();
    uint8_t* pu = py + size_t(kW) * kH;
    uint8_t* pv = pu + size_t(kCW) * kCH;
    for (uint32_t y = 0; y < kH; y++)
        for (uint32_t x = 0; x < kW; x++) py[size_t(y) * kW + x] = expected_y(x, y);
    for (uint32_t cy = 0; cy < kCH; cy++) {
        for (uint32_t cx = 0; cx < kCW; cx++) {
            pu[size_t(cy) * kCW + cx] = expected_u(cx, cy);
            pv[size_t(cy) * kCW + cx] = expected_v(cx, cy);
        }
    }

    FormatInfo fi{};
    fi.width = kW;
    fi.height = kH;
    fi.stride = kW;
    fi.slice_height = kH;
    fi.color_format = kColorYUV420Planar;  // 0x13
    const Layout layout = resolve_layout(fi);
    check(layout.known_color, "0x13 is a known color format");
    check(std::strcmp(layout.kind, "i420") == 0, "0x13 resolves to i420");

    std::vector<uint8_t> nv12;
    check(convert_to_nv12(i420.data(), i420.size(), layout, kW, kH, nv12), "convert 1600x900 i420");
    verify_nv12(nv12, kW, kH, "mtk-1600x900-i420");
}

// Padded I420 (stride > w, slice > h) whose buffer stops right at the end of the last active V row (no trailing V slice
// padding), plus non-zero buffer lead-in.
void test_padded_i420_without_trailing_v_padding() {
    constexpr uint32_t kW = 64, kH = 36, kStride = 96, kSlice = 48;
    constexpr uint32_t kCW = kW / 2, kCH = kH / 2, kCStride = kStride / 2, kCSlice = kSlice / 2;
    const size_t y_off = 0;
    const size_t u_off = size_t(kStride) * kSlice;
    const size_t v_off = u_off + size_t(kCStride) * kCSlice;
    const size_t exact_last_plus_one = v_off + size_t(kCH - 1) * kCStride + kCW;

    std::vector<uint8_t> buf(exact_last_plus_one, 0xee);
    for (uint32_t y = 0; y < kH; y++)
        for (uint32_t x = 0; x < kW; x++) buf[y_off + size_t(y) * kStride + x] = expected_y(x, y);
    for (uint32_t cy = 0; cy < kCH; cy++) {
        for (uint32_t cx = 0; cx < kCW; cx++) {
            buf[u_off + size_t(cy) * kCStride + cx] = expected_u(cx, cy);
            buf[v_off + size_t(cy) * kCStride + cx] = expected_v(cx, cy);
        }
    }

    FormatInfo fi{};
    fi.width = kW;
    fi.height = kH;
    fi.stride = kStride;
    fi.slice_height = kSlice;
    fi.color_format = kColorYUV420PackedPlanar;  // 0x14
    const Layout layout = resolve_layout(fi);

    std::vector<uint8_t> nv12;
    check(convert_to_nv12(buf.data(), buf.size(), layout, kW, kH, nv12), "padded i420 exact bound");
    verify_nv12(nv12, kW, kH, "padded-i420");

    // One byte short of the last V pixel must be rejected cleanly without reading out of bounds.
    check(!convert_to_nv12(buf.data(), buf.size() - 1, layout, kW, kH, nv12), "truncated i420 rejected");
}

// YV12 (V plane before U plane, 16-byte aligned chroma stride) and NV21 (interleaved VU).
void test_yv12_and_nv21() {
    constexpr uint32_t kW = 48, kH = 24, kStride = 48, kSlice = 24;
    // stride/2 = 24, aligned to 16 -> 32! Exercises HAL_PIXEL_FORMAT_YV12 16-byte chroma stride alignment.
    constexpr uint32_t kCW = kW / 2, kCH = kH / 2, kCStride = 32;
    const size_t v_off = size_t(kStride) * kSlice;
    const size_t u_off = v_off + size_t(kCStride) * kCH;
    std::vector<uint8_t> yv12(u_off + size_t(kCStride) * kCH, 0x55);
    for (uint32_t y = 0; y < kH; y++)
        for (uint32_t x = 0; x < kW; x++) yv12[size_t(y) * kStride + x] = expected_y(x, y);
    for (uint32_t cy = 0; cy < kCH; cy++) {
        for (uint32_t cx = 0; cx < kCW; cx++) {
            yv12[v_off + size_t(cy) * kCStride + cx] = expected_v(cx, cy);
            yv12[u_off + size_t(cy) * kCStride + cx] = expected_u(cx, cy);
        }
    }
    FormatInfo fi_yv12{};
    fi_yv12.width = kW;
    fi_yv12.height = kH;
    fi_yv12.stride = kStride;
    fi_yv12.slice_height = kSlice;
    fi_yv12.color_format = kColorHalYV12;
    std::vector<uint8_t> nv12;
    check(convert_to_nv12(yv12.data(), yv12.size(), resolve_layout(fi_yv12), kW, kH, nv12), "convert yv12");
    verify_nv12(nv12, kW, kH, "hal-yv12-aligned16");

    // NV21: interleaved VU pairs.
    std::vector<uint8_t> nv21(size_t(kW) * kH * 3 / 2, 0);
    for (uint32_t y = 0; y < kH; y++)
        for (uint32_t x = 0; x < kW; x++) nv21[size_t(y) * kW + x] = expected_y(x, y);
    uint8_t* vu = nv21.data() + size_t(kW) * kH;
    for (uint32_t cy = 0; cy < kCH; cy++) {
        for (uint32_t cx = 0; cx < kCW; cx++) {
            vu[(size_t(cy) * kCW + cx) * 2] = expected_v(cx, cy);
            vu[(size_t(cy) * kCW + cx) * 2 + 1] = expected_u(cx, cy);
        }
    }
    FormatInfo fi_nv21{};
    fi_nv21.width = kW;
    fi_nv21.height = kH;
    fi_nv21.color_format = kColorNV21;
    check(convert_to_nv12(nv21.data(), nv21.size(), resolve_layout(fi_nv21), kW, kH, nv12), "convert nv21");
    verify_nv12(nv12, kW, kH, "nv21");
}

// MediaImage2 ("image-data"): both Codec2 pre-cropped mOffset (mWidth == crop_w) and OMX uncropped (mWidth > crop_w),
// plus 10-bit P010 (16-bit MSB-aligned samples).
void test_media_image2_and_crop_and_10bit() {
    constexpr uint32_t kCodedW = 64, kCodedH = 40;
    constexpr uint32_t kCropX = 8, kCropY = 4, kW = 48, kH = 32;
    constexpr uint32_t kCW = kW / 2, kCH = kH / 2;
    constexpr uint32_t kYStride = 80, kUVStride = 48;
    const size_t u_base = 4096, v_base = 8192;
    std::vector<uint8_t> raw(12288, 0xcc);
    for (uint32_t y = 0; y < kH; y++)
        for (uint32_t x = 0; x < kW; x++)
            raw[size_t(y + kCropY) * kYStride + (x + kCropX)] = expected_y(x, y);
    for (uint32_t cy = 0; cy < kCH; cy++) {
        for (uint32_t cx = 0; cx < kCW; cx++) {
            raw[u_base + size_t(cy + kCropY / 2) * kUVStride + (cx + kCropX / 2)] = expected_u(cx, cy);
            raw[v_base + size_t(cy + kCropY / 2) * kUVStride + (cx + kCropX / 2)] = expected_v(cx, cy);
        }
    }

    // Case A: OMX MediaImage2 where mWidth/mHeight are the uncropped coded size (64x40) and crop shifts offsets.
    const auto img_omx = make_media_image2(kCodedW, kCodedH, 8, 8, Plane{0, 1, kYStride}, Plane{u_base, 1, kUVStride},
                                           Plane{v_base, 1, kUVStride});
    FormatInfo fi_omx{};
    fi_omx.width = kCodedW;
    fi_omx.height = kCodedH;
    fi_omx.color_format = kColorYUV420Flexible;
    fi_omx.has_crop = true;
    fi_omx.crop_left = kCropX;
    fi_omx.crop_top = kCropY;
    fi_omx.crop_right = int32_t(kCropX + kW - 1);
    fi_omx.crop_bottom = int32_t(kCropY + kH - 1);
    fi_omx.image_data = img_omx.data();
    fi_omx.image_data_size = img_omx.size();
    const Layout lay_omx = resolve_layout(fi_omx);
    check(lay_omx.from_image_data && lay_omx.width == kW && lay_omx.height == kH, "omx MediaImage2 crop size");
    std::vector<uint8_t> nv12;
    check(convert_to_nv12(raw.data(), raw.size(), lay_omx, kW, kH, nv12), "convert omx MediaImage2");
    verify_nv12(nv12, kW, kH, "omx-media-image2");

    // Case B: Codec2 MediaImage2 where CCodecBuffers already baked crop into mOffset and set mWidth/mHeight to 48x32.
    const auto img_c2 = make_media_image2(
        kW, kH, 8, 8, Plane{size_t(kCropY) * kYStride + kCropX, 1, kYStride},
        Plane{u_base + size_t(kCropY / 2) * kUVStride + kCropX / 2, 1, kUVStride},
        Plane{v_base + size_t(kCropY / 2) * kUVStride + kCropX / 2, 1, kUVStride});
    FormatInfo fi_c2 = fi_omx;
    fi_c2.image_data = img_c2.data();
    fi_c2.image_data_size = img_c2.size();
    const Layout lay_c2 = resolve_layout(fi_c2);
    check(lay_c2.from_image_data && lay_c2.y.offset == lay_omx.y.offset, "c2 MediaImage2 must not double-crop");
    check(convert_to_nv12(raw.data(), raw.size(), lay_c2, kW, kH, nv12), "convert c2 MediaImage2");
    verify_nv12(nv12, kW, kH, "c2-media-image2");

    // Case C: 10-bit P010 (16-bit allocated, MSB-aligned, semi-planar UV with col_inc=4 bytes, row_inc=kW*2 bytes).
    std::vector<uint8_t> p010(size_t(kW) * kH * 3, 0);
    for (uint32_t y = 0; y < kH; y++) {
        for (uint32_t x = 0; x < kW; x++) {
            const size_t idx = (size_t(y) * kW + x) * 2;
            p010[idx] = 0x40;
            p010[idx + 1] = expected_y(x, y);
        }
    }
    const size_t p010_uv = size_t(kW) * kH * 2;
    for (uint32_t cy = 0; cy < kCH; cy++) {
        for (uint32_t cx = 0; cx < kCW; cx++) {
            const size_t idx = p010_uv + (size_t(cy) * kCW + cx) * 4;
            p010[idx] = 0x80;
            p010[idx + 1] = expected_u(cx, cy);
            p010[idx + 2] = 0xc0;
            p010[idx + 3] = expected_v(cx, cy);
        }
    }
    const auto img_p010 = make_media_image2(kW, kH, 10, 16, Plane{0, 2, kW * 2}, Plane{p010_uv, 4, kW * 2},
                                            Plane{p010_uv + 2, 4, kW * 2});
    FormatInfo fi_p010{};
    fi_p010.width = kW;
    fi_p010.height = kH;
    fi_p010.color_format = kColorYUV420Flexible;
    fi_p010.image_data = img_p010.data();
    fi_p010.image_data_size = img_p010.size();
    check(convert_to_nv12(p010.data(), p010.size(), resolve_layout(fi_p010), kW, kH, nv12), "convert p010");
    verify_nv12(nv12, kW, kH, "p010-16bit");
}

// Rescaling I420 (e.g. 64x36 -> 32x18 with 2x2 constant blocks so nearest-neighbour samples exact values).
void test_rescale_i420() {
    constexpr uint32_t kSrcW = 64, kSrcH = 36, kOutW = 32, kOutH = 18;
    std::vector<uint8_t> src(size_t(kSrcW) * kSrcH * 3 / 2, 0);
    uint8_t* py = src.data();
    uint8_t* pu = py + size_t(kSrcW) * kSrcH;
    uint8_t* pv = pu + size_t(kSrcW / 2) * (kSrcH / 2);
    for (uint32_t y = 0; y < kOutH; y++) {
        for (uint32_t x = 0; x < kOutW; x++) {
            const uint8_t vy = expected_y(x, y);
            for (uint32_t dy = 0; dy < 2; dy++)
                for (uint32_t dx = 0; dx < 2; dx++) py[size_t(y * 2 + dy) * kSrcW + (x * 2 + dx)] = vy;
        }
    }
    for (uint32_t cy = 0; cy < kOutH / 2; cy++) {
        for (uint32_t cx = 0; cx < kOutW / 2; cx++) {
            const uint8_t vu = expected_u(cx, cy), vv = expected_v(cx, cy);
            for (uint32_t dy = 0; dy < 2; dy++)
                for (uint32_t dx = 0; dx < 2; dx++) {
                    pu[size_t(cy * 2 + dy) * (kSrcW / 2) + (cx * 2 + dx)] = vu;
                    pv[size_t(cy * 2 + dy) * (kSrcW / 2) + (cx * 2 + dx)] = vv;
                }
        }
    }
    FormatInfo fi{};
    fi.width = kSrcW;
    fi.height = kSrcH;
    fi.color_format = kColorYUV420Planar;
    std::vector<uint8_t> nv12;
    check(convert_to_nv12(src.data(), src.size(), resolve_layout(fi), kOutW, kOutH, nv12), "rescale i420");
    verify_nv12(nv12, kOutW, kOutH, "rescale-i420");
}

}  // namespace

int main() {
    test_mtk_i420_1600x900();
    test_padded_i420_without_trailing_v_padding();
    test_yv12_and_nv21();
    test_media_image2_and_crop_and_10bit();
    test_rescale_i420();
    return 0;
}
