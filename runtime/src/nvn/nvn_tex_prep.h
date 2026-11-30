// SPDX-License-Identifier: GPL-3.0-or-later
// Background texture preparation (after Witch-Time's nvn_front_tex_prep): when nvnTextureInitialize publishes a
// block-linear texture, a small worker pool snapshots its guest bytes, untiles it (and decodes ASTC -> RGBA8 when
// the host GPU lacks native ASTC and is not using BC7 transcoding). At upload_texture, the prepped result is used
// only if guest memory still matches the snapshot byte-for-byte.
//   NX_TEX_PREP=0        disable background texture prep
//   NX_TEX_PREP_MB       memory budget for queued + ready textures (default 64)
//   NX_TEX_PREP_CHECK=1  compare every prepped hit byte-for-byte against a fresh synchronous untile/decode
#pragma once

#include <cstdint>
#include <cstdlib>
#include <vector>

#include "nvn.h"
#include "nvn_tiling.h"

namespace nx::nvn {

struct TexPrepResult {
    std::vector<uint8_t> linear;
    std::vector<LinearLevel> levels;
    bool has_rgba = false;
    std::vector<uint8_t> rgba;
    std::vector<LinearLevel> rgba_levels;
};

struct TexPrepHooks {
    void (*submit)(const Texture& t) = nullptr;
    bool (*take)(const Texture& t, const uint8_t* backing, uint32_t width, uint32_t height, uint32_t depth,
                 uint32_t levels, uint32_t layers, bool volume, bool want_rgba, TexPrepResult& out) = nullptr;
    void (*log_stats)(uint64_t frames) = nullptr;
};

inline TexPrepHooks& tex_prep_hooks() {
    static TexPrepHooks h;
    return h;
}

void tex_prep_register();
inline bool tex_prep_check_mode() {
    static const bool on = [] {
        const char* e = std::getenv("NX_TEX_PREP_CHECK");
        return e && e[0] == '1' && !e[1];
    }();
    return on;
}

// Direct API for unit tests.
void tex_prep_submit_raw(const Texture& t, uint32_t width, uint32_t height, uint32_t depth, uint32_t levels,
                         uint32_t layers, bool volume, uint32_t bw, uint32_t bh, uint32_t bytes, bool decode_astc);
bool tex_prep_take_raw(const Texture& t, const uint8_t* backing, uint32_t width, uint32_t height, uint32_t depth,
                       uint32_t levels, uint32_t layers, bool volume, bool want_rgba, TexPrepResult& out);
void tex_prep_wait_idle();
void tex_prep_reset_for_test();

}  // namespace nx::nvn
