#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "nvn_astc.h"
#include "nvn_astc_bc7.h"
#include "nvn_tex_prep.h"
#include "nvn_tiling.h"
#include "nvn_vk.h"
#include "platform.h"

namespace nx {
void log(const char*, ...) {}
[[noreturn]] void fatal(const char* fmt, ...) {
    std::fprintf(stderr, "FATAL: %s\n", fmt);
    std::abort();
}
namespace plat {
void set_thread_name(const char*) {}
void lower_thread_priority() {}
}  // namespace plat
namespace nvn {
Texture::~Texture() = default;
void format_block(uint32_t fmt, uint32_t& bw, uint32_t& bh, uint32_t& bytes) {
    if (fmt == 0x79) { bw = 4; bh = 4; bytes = 16; return; }  // ASTC 4x4
    bw = 1; bh = 1; bytes = 4;  // RGBA8
}
uint32_t format_aspect(uint32_t) { return 0; }
bool astc_decoded(uint32_t fmt) { return fmt == 0x79; }
bool astc_bc7_on() { return false; }
uint64_t astc_bc7_key(const Texture&) { return 0; }
bool astc_bc7_cached(uint64_t) { return false; }
}  // namespace nvn
}  // namespace nx

int main() {
    using namespace nx::nvn;

    // 1. Block-linear RGBA8 untile background prep matches synchronous deswizzle_texture byte-for-byte.
    const uint32_t w = 64, h = 64, levels = 1, layers = 1;
    TextureLayout layout = block_linear_layout(w, h, layers, levels, 1, 1, 4, 0, 0);
    std::vector<uint8_t> guest(size_t(layout.tiled_size));
    for (size_t i = 0; i < guest.size(); ++i) guest[i] = uint8_t((i * 37 + 13) & 0xFF);

    Texture t{};
    t.memory = reinterpret_cast<uint64_t>(guest.data());
    t.storage_size = guest.size();
    t.format = 0x25;  // RGBA8
    t.width = w;
    t.height = h;
    t.depth = 1;
    t.levels = levels;
    t.target = 1;

    tex_prep_submit_raw(t, w, h, 1, levels, layers, false, 1, 1, 4, false);
    tex_prep_wait_idle();

    TexPrepResult prepped;
    bool hit = tex_prep_take_raw(t, guest.data(), w, h, 1, levels, layers, false, false, prepped);
    assert(hit);
    assert(!prepped.has_rgba);

    std::vector<uint8_t> ref_linear;
    auto ref_levels = deswizzle_texture(guest.data(), guest.size(), w, h, layers, levels, 1, 1, 4, ref_linear, 0, 0);
    assert(prepped.linear == ref_linear);
    assert(prepped.levels.size() == ref_levels.size());

    // 2. Snapshot invalidation: mutating 1 byte of guest memory before take must reject the stale prep.
    tex_prep_submit_raw(t, w, h, 1, levels, layers, false, 1, 1, 4, false);
    tex_prep_wait_idle();
    guest[123] ^= 0x5A;
    TexPrepResult stale_out;
    bool stale_hit = tex_prep_take_raw(t, guest.data(), w, h, 1, levels, layers, false, false, stale_out);
    assert(!stale_hit);

    // 3. Background ASTC 4x4 decode matches synchronous astc_decode_image byte-for-byte.
    const uint32_t aw = 32, ah = 32;
    TextureLayout alayout = block_linear_layout(aw, ah, 1, 1, 4, 4, 16, 0, 0);
    std::vector<uint8_t> aguest(size_t(alayout.tiled_size), 0);
    // Fill with valid void-extent solid-color ASTC 4x4 blocks (header 0xDFC, RGBA = 0x8000, 0x4000, 0xC000, 0xFFFF).
    const uint8_t void_block[16] = {0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                    0x00, 0x80, 0x00, 0x40, 0x00, 0xC0, 0xFF, 0xFF};
    for (size_t off = 0; off + 16 <= aguest.size(); off += 16) std::memcpy(aguest.data() + off, void_block, 16);

    Texture at{};
    at.memory = reinterpret_cast<uint64_t>(aguest.data());
    at.storage_size = aguest.size();
    at.format = 0x79;  // ASTC 4x4
    at.width = aw;
    at.height = ah;
    at.depth = 1;
    at.levels = 1;
    at.target = 1;

    tex_prep_submit_raw(at, aw, ah, 1, 1, 1, false, 4, 4, 16, true);
    tex_prep_wait_idle();

    TexPrepResult aprep;
    bool ahit = tex_prep_take_raw(at, aguest.data(), aw, ah, 1, 1, 1, false, true, aprep);
    assert(ahit);
    assert(aprep.has_rgba);

    std::vector<uint8_t> aref_linear;
    auto aref_levels = deswizzle_texture(aguest.data(), aguest.size(), aw, ah, 1, 1, 4, 4, 16, aref_linear, 0, 0);
    std::vector<uint8_t> aref_rgba(aprep.rgba.size(), 0);
    astc_decode_image(aref_linear.data() + aref_levels[0].offset, aw, ah, 1, 4, 4, false,
                      aref_rgba.data() + aprep.rgba_levels[0].offset);
    assert(aprep.rgba == aref_rgba);

    // 4. Compressible render targets (flags & 0x8) must be skipped by submit_from_texture.
    tex_prep_register();
    Texture rt{};
    rt.memory = t.memory;
    rt.storage_size = t.storage_size;
    rt.format = t.format;
    rt.width = t.width;
    rt.height = t.height;
    rt.depth = t.depth;
    rt.levels = t.levels;
    rt.target = t.target;
    rt.flags = 0x8;
    tex_prep_hooks().submit(rt);
    tex_prep_wait_idle();
    TexPrepResult rt_out;
    assert(!tex_prep_take_raw(rt, guest.data(), w, h, 1, levels, layers, false, false, rt_out));

    tex_prep_reset_for_test();
    std::puts("bayonetta3_nvn_tex_prep_test: OK");
    return 0;
}
