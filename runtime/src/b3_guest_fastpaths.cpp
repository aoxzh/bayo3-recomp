// SPDX-License-Identifier: GPL-3.0-or-later
// Derived from Witch-Time commit beffd6bd250d2da359b25a289cbb5bc5bccc4750:
// runtime/game_shim_eh.c (Morton split and quadtree wrapper) and
// runtime/quad_walk.h (homogeneous-node classification). Game-specific guards
// and CPU-state handling below are for the Bayonetta 3 1.2 generated bodies.
//
// NX_HOSTFN_CHECK=1 (the comparison check, as Witch-Time's WT_HOSTFN_CHECK / WT_QUADWALK_CHECK): each call works out
// the native answer, then runs the lifted body instead (found through the module's table) and compares what it
// left: the two outputs and x0 for the Morton split, x0 for the quadtree walk. The game sees the lifted result.
// Differences are logged; a line every 2^n comparisons says how many were made. NX_HOSTFN=0: both off (lifted).
#include <nx/b3_guest_fastpaths.h>
#include <nx/cpu.h>
#include <nx/runtime.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace nx::b3 {
namespace {

uint32_t even_bits16(uint32_t v) {
    v &= 0x55555555u;
    v = (v | (v >> 1)) & 0x33333333u;
    v = (v | (v >> 2)) & 0x0f0f0f0fu;
    v = (v | (v >> 4)) & 0x00ff00ffu;
    return (v | (v >> 8)) & 0x0000ffffu;
}

// Half-open address intervals; callers first check that their ends fit.
bool overlaps(uint64_t a, uint64_t a_end, uint64_t b, uint64_t b_end) {
    return a < b_end && b < a_end;
}

int mode() {  // 0: lifted only, 1: native, 2: native answer compared with the lifted run
    static const int m = [] {
        const char* off = std::getenv("NX_HOSTFN");
        if (off && off[0] == '0') return 0;
        const char* e = std::getenv("NX_HOSTFN_CHECK");
        return e && e[0] == '1' ? 2 : 1;
    }();
    return m;
}
thread_local bool t_lifted = false;  // inside a checked call's lifted run: every nested call stays lifted

// The lifted body of the main-module function at `offset`, found from the caller's return address (callers are in
// the main module).
Fn lifted(const CPU& c, uint64_t offset) {
    const LoadedModule* m = module_at(c.x[30]);
    if (!m || !m->table || offset >= m->size) return nullptr;
    return m->table[offset / 4];
}

struct CheckCount {
    std::atomic<uint64_t> made{0}, differed{0};
};
void counted(CheckCount& k, const char* what, bool same) {
    const uint64_t n = k.made.fetch_add(1) + 1;
    const uint64_t d = same ? k.differed.load() : k.differed.fetch_add(1) + 1;
    if ((n & (n - 1)) == 0) log("b3/hostfn check: %s: %llu compared with the lifted body, %llu differed", what,
                                (unsigned long long)n, (unsigned long long)d);
}
CheckCount g_morton_check, g_quad_check;

}  // namespace

bool try_morton_split(CPU& c) {
    if (t_lifted || !mode()) return false;
    const uint64_t a = c.x[1], b = c.x[2], sp = c.x[31];
    constexpr uint64_t max = std::numeric_limits<uint64_t>::max();
    if (!a || !b || a > max - 4 || b > max - 4 || sp < 32 ||
        overlaps(a, a + 4, b, b + 4) ||
        overlaps(a, a + 4, sp - 32, sp) ||
        overlaps(b, b + 4, sp - 32, sp))
        return false;

    const uint32_t value = uint32_t(c.x[0]);
    const uint32_t even = even_bits16(value);
    const uint32_t odd = even_bits16(value >> 1);
    if (mode() == 2)
        if (Fn f = lifted(c, 0xB382C0)) {
            t_lifted = true;
            f(c);
            t_lifted = false;
            const uint32_t got_a = nx::ld<uint32_t>(a), got_b = nx::ld<uint32_t>(b), got_x0 = uint32_t(c.x[0]);
            const bool same = got_a == even && got_b == odd && got_x0 == odd;
            if (!same && g_morton_check.differed.load() < 10)
                log("b3/hostfn check: DIFFERS: morton split of %08x: native %08x %08x, lifted %08x %08x x0 %08x", value,
                    even, odd, got_a, got_b, got_x0);
            counted(g_morton_check, "morton split", same);
            return true;
        }
    // The generated body writes the even result before the odd result.
    nx::st<uint32_t>(a, even);
    nx::st<uint32_t>(b, odd);
    c.x[0] = odd;
    c.x[8] = 32;
    c.x[9] = 0x80000000u;
    // Its final flag-setting instruction is cmp w8, #32.
    nx::subs32(c, 32, 32);
    return true;
}

bool try_quad_walk(CPU& c) {
    if (t_lifted || !mode()) return false;
    const int32_t depth = int32_t(uint32_t(c.x[7]));
    const uint64_t sp = c.x[31];
    constexpr uint64_t max = std::numeric_limits<uint64_t>::max();
    if (depth < 2 || depth >= 16 || sp > max - 24 ||
        sp < uint64_t(depth + 1) * 0x2d0 + 0x20)
        return false;

    const uint32_t index = nx::ld<uint32_t>(sp);
    // Each recursive child truncates (index << 2) to 32 bits. Do not use a
    // geometric node whose high index bits would disappear before the leaves.
    if (index >> (32 - 2 * depth))
        return false;
    const uint64_t a = nx::ld<uint64_t>(sp + 8);
    const uint64_t b = nx::ld<uint64_t>(sp + 16);
    const uint32_t width = uint32_t(c.x[1]), height = uint32_t(c.x[2]);
    const uint32_t size = 1u << depth;
    const uint32_t x0 = even_bits16(index) << depth;
    const uint32_t y0 = even_bits16(index >> 1) << depth;
    const uint32_t x_end = x0 + size - 1;
    const uint32_t y_end = y0 + size - 1;

    bool different = false;
    if (x0 <= width && y0 <= height) {
        const uint32_t x1 = std::min(x_end, width);
        const uint32_t y1 = std::min(y_end, height);
        const uint64_t first = uint64_t(y0) * width + x0;
        const uint64_t last = uint64_t(y1) * width + x1;
        // Generated madd w8 wraps at 32 bits. Avoid changing which bytes it
        // observes; also keep all host pointer arithmetic in range.
        if (!a || !b || last > UINT32_MAX || a > max - last - 1 ||
            b > max - last - 1)
            return false;
        const uint64_t stack_begin = sp - (uint64_t(depth + 1) * 0x2d0 + 0x20);
        if (overlaps(a + first, a + last + 1, stack_begin, sp) ||
            overlaps(b + first, b + last + 1, stack_begin, sp))
            return false;

        different = nx::ld<uint8_t>(a + first) != nx::ld<uint8_t>(b + first);
        if (different && (x_end > width || y_end > height))
            return false;
        const size_t len = size_t(x1 - x0) + 1;
        for (uint32_t y = y0; y <= y1; ++y) {
            const uint64_t off = uint64_t(y) * width + x0;
            const auto* left = reinterpret_cast<const uint8_t*>(a + off);
            const auto* right = reinterpret_cast<const uint8_t*>(b + off);
            if (!different) {
                if (std::memcmp(left, right, len) != 0)
                    return false;
            } else {
                for (size_t i = 0; i < len; ++i)
                    if (left[i] == right[i]) return false;
            }
        }
    }

    if (mode() == 2)
        if (Fn f = lifted(c, 0x7E1FE4)) {
            t_lifted = true;
            f(c);
            t_lifted = false;
            const bool same = c.x[0] == (different ? 1u : 0u);
            if (!same && g_quad_check.differed.load() < 10)
                log("b3/hostfn check: DIFFERS: quadtree node %u (depth %d, %ux%u): native %d, lifted %llu", index, depth,
                    width, height, different ? 1 : 0, (unsigned long long)c.x[0]);
            counted(g_quad_check, "quadtree walk", same);
            return true;
        }
    c.x[0] = different ? 1 : 0;
    // The generated epilogue restores d8..d15 via zero-extending loads.
    for (int i = 8; i <= 15; ++i) c.v[i].u64[1] = 0;
    if (different) {
        const uint64_t last = uint64_t(y_end) * width + x_end;
        nx::subs32(c, nx::ld<uint8_t>(a + last), nx::ld<uint8_t>(b + last));
    } else {
        // All-zero nodes finish their draw loop at cmp x25, #3.
        nx::subs64(c, 3, 3);
    }
    return true;
}

}  // namespace nx::b3
