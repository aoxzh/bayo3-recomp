// SPDX-License-Identifier: GPL-3.0-or-later
// Kept vertex and index buffers, after Witch-Time's finding 140 (runtime/nvn_vk_draw.c, vrc_*, at e82d8b1): a draw's
// vertex streams went through the upload ring once per submit (dedup_upload: one copy per submit of the same bytes),
// and its index range once per draw. Most of those bytes are meshes nobody changes, copied again every frame (Witch-Time
// measured 64 MB a frame in Tokyo, 5.6 MB with this). Here a stream or index range of at least NX_KEPT_MIN bytes (4096)
// whose pages nobody wrote for two submits gets a buffer of its own, filled once from guest memory by the CPU, and draws
// bind that while its pages stay unwritten.
//
// Whether a page was written comes from the page watch (write_watch.cpp): the range is protected read-only once, and
// a store into it faults once, which records it. The question is asked at a range's first use in each submit, where
// the ring would have copied it again. A written range is dropped (its buffer freed once the GPU is past its last
// use) and watched again; one written three times in a row is left on the ring for a while, doubling, so a stream the
// game rewrites every frame costs no faults. A range that meets a GPU-written range of the submit (nvn_written.cpp)
// never comes here; the write-back that lands it later faults like a CPU store.
//
// The buffers live in the upload ring's memory type (the GPU reads them exactly as fast as the ring), sub-allocated from
// 32 MB blocks. Only where submits are tracked (async_gpu) and page protection works (POSIX).
//   NX_KEPT_VERTEX=0      off: every stream and index range through the ring, as before
//   NX_KEPT_MB            the most memory kept (default 384)
//   NX_KEPT_MIN           the smallest range kept, in bytes (default 4096)
//   NX_KEPT_INDEX=0       index ranges through the ring (vertex streams still kept)
//   NX_KEPT_CHECK=1       the comparison check: every kept buffer is compared with guest memory at its first use in
//                         each submit; a difference is logged and the buffer dropped (the draw then reads the ring)
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

#include "nvn_draw_state.h"
#include "platform.h"

namespace nx::nvn::replay {

using namespace nx::vk;

namespace {

constexpr uint64_t kBlock = 32ull << 20;
constexpr uint64_t kAlign = 256;

struct Block {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint8_t* ptr = nullptr;
    uint64_t size = 0;
    bool cached = false;
    std::map<uint64_t, uint64_t> free;  // offset -> bytes, coalesced
};
std::vector<std::unique_ptr<Block>> g_blocks;

struct Piece {
    Block* block = nullptr;
    uint64_t offset = 0, size = 0;
};

enum : uint8_t { kWatch, kKept, kRing };
struct Entry {
    uint64_t addr = 0, size = 0;
    uint64_t stamp = 0;         // the page watch's stamp (0: not watched)
    uint64_t checked = 0;       // the submit it was last asked about
    uint64_t seen = 0;          // the submit it was last found written (or first watched)
    uint64_t used = 0, busy = 0, kept_since = 0, until = 0;
    Piece piece;
    uint8_t state = kWatch, strikes = 0;
    bool dirty = false;  // a CPU write of the replay itself met it (kept_cpu_write)
};
struct Key {
    uint64_t addr, size;
    bool operator==(const Key& o) const { return addr == o.addr && size == o.size; }
};
struct KeyHash {
    size_t operator()(const Key& k) const { return size_t((k.addr >> 4 ^ k.size * 0x9E3779B97F4A7C15ull) * 0xBF58476D1CE4E5B9ull >> 17); }
};
std::unordered_map<Key, Entry, KeyHash> g_entries;
std::multimap<uint64_t, Entry*> g_by_addr;  // for kept_cpu_write
uint64_t g_max_size = 0;
struct Grave {
    Piece piece;
    uint64_t busy;
};
std::vector<Grave> g_grave;
uint64_t g_kept_bytes = 0, g_kept_count = 0, g_serial = 0, g_next_sweep = 0;
constexpr size_t kMaxEntries = 65536;

// Counters since the last kept_log: streams from kept buffers and the bytes the ring would have copied for them
// (once per submit, as dedup would have), ranges left on the ring (watched / cooling / small), and the events.
struct Stats {
    uint64_t kept_uses = 0, kept_bytes = 0, ring_watch = 0, ring_watch_bytes = 0, ring_cool = 0, ring_cool_bytes = 0;
    uint64_t made = 0, made_bytes = 0, dropped_written = 0, dropped_unused = 0, refused = 0, checks = 0, mismatches = 0;
} g_st;

uint64_t cap_bytes() {
    static const uint64_t v = [] {
        const char* e = std::getenv("NX_KEPT_MB");
        long mb = e ? std::atol(e) : 384;
        return uint64_t(std::clamp<long>(mb, 16, 4096)) << 20;
    }();
    return v;
}
uint64_t min_bytes() {
    static const uint64_t v = [] {
        const char* e = std::getenv("NX_KEPT_MIN");
        long b = e ? std::atol(e) : 4096;
        return uint64_t(std::max<long>(b, 256));
    }();
    return v;
}
bool check_mode() {
    static const bool on = [] {
        const char* e = std::getenv("NX_KEPT_CHECK");
        return e && e[0] == '1';
    }();
    return on;
}

Block* new_block(uint64_t size) {
    auto b = std::make_unique<Block>();
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (p_vkCreateBuffer(vk_device(), &bi, nullptr, &b->buffer) != VK_SUCCESS) return nullptr;
    VkMemoryRequirements req{};
    p_vkGetBufferMemoryRequirements(vk_device(), b->buffer, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = upload_memory_type(req.memoryTypeBits);  // the ring's type: the GPU reads it as it reads the ring
    void* p = nullptr;
    if (p_vkAllocateMemory(vk_device(), &ai, nullptr, &b->memory) != VK_SUCCESS ||
        p_vkBindBufferMemory(vk_device(), b->buffer, b->memory, 0) != VK_SUCCESS ||
        p_vkMapMemory(vk_device(), b->memory, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p) {
        if (b->memory) p_vkFreeMemory(vk_device(), b->memory, nullptr);
        p_vkDestroyBuffer(vk_device(), b->buffer, nullptr);
        return nullptr;
    }
    b->ptr = static_cast<uint8_t*>(p);
    b->size = size;
    b->cached = (memory_type_properties(ai.memoryTypeIndex) & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
    b->free[0] = size;
    g_blocks.push_back(std::move(b));
    return g_blocks.back().get();
}

bool take(Block* b, uint64_t need, Piece& out) {
    for (auto it = b->free.begin(); it != b->free.end(); ++it)
        if (it->second >= need) {
            out = {b, it->first, need};
            uint64_t off = it->first + need, left = it->second - need;
            b->free.erase(it);
            if (left) b->free[off] = left;
            return true;
        }
    return false;
}

bool alloc(uint64_t size, Piece& out) {
    const uint64_t need = (size + kAlign - 1) & ~(kAlign - 1);
    if (g_kept_bytes + need > cap_bytes()) return false;
    for (auto& b : g_blocks)
        if (take(b.get(), need, out)) return true;
    Block* b = new_block(std::max(kBlock, need));
    return b && take(b, need, out);
}

void release(const Piece& p) {
    auto& f = p.block->free;
    uint64_t off = p.offset, size = p.size;
    auto next = f.lower_bound(off);
    if (next != f.end() && off + size == next->first) size += next->second, next = f.erase(next);
    if (next != f.begin()) {
        auto prev = std::prev(next);
        if (prev->first + prev->second == off) {
            prev->second += size;
            return;
        }
    }
    f[off] = size;
}

void drop(Entry& e) {
    if (e.state == kKept) {
        g_grave.push_back({e.piece, e.busy});
        g_kept_bytes -= e.piece.size;
        g_kept_count--;
    }
    e.piece = {};
    e.state = kWatch;
}

void watch_again(Entry& e, uint64_t serial) {
    e.stamp = plat::page_watch_protect(e.addr, e.size);
    e.seen = serial;
    e.dirty = false;
    if (e.stamp) {
        e.state = kWatch;
    } else {
        e.state = kRing, e.until = serial + 600;  // the watch refused (mprotect): try much later
    }
}

void fill(Entry& e, uint64_t serial) {
    Piece p;
    if (!alloc(e.size, p)) {
        g_st.refused++;
        return;
    }
    std::memcpy(p.block->ptr + p.offset, reinterpret_cast<const void*>(e.addr), e.size);
    if (p.size > e.size) std::memset(p.block->ptr + p.offset + e.size, 0, p.size - e.size);
    e.piece = p;
    e.state = kKept;
    e.kept_since = serial;
    g_kept_bytes += p.size;
    g_kept_count++;
    g_st.made++, g_st.made_bytes += e.size;
}

// The range's first use in this submit: kept, watched, or (written) dropped and watched again.
void ask(Entry& e, uint64_t serial) {
    e.checked = serial;
    if (e.state == kRing) {
        if (serial >= e.until) watch_again(e, serial);
        return;
    }
    if (e.dirty || plat::page_watch_written(e.addr, e.size, e.stamp)) {
        if (e.state == kKept) drop(e), g_st.dropped_written++;
        e.strikes = uint8_t(std::min(e.strikes + 1, 32));
        if (e.strikes >= 3) {
            // Written again and again: the ring, without watching (its stores cost nothing there), for 60 submits,
            // doubling up to ~1 minute at 60 fps.
            e.state = kRing, e.dirty = false;
            e.until = serial + (60ull << std::min(e.strikes - 3, 6));
            return;
        }
        watch_again(e, serial);
        return;
    }
    if (e.state == kWatch && serial - e.seen >= 2) {
        fill(e, serial);
    } else if (e.state == kKept && check_mode()) {
        g_st.checks++;
        const uint8_t* kept = e.piece.block->ptr + e.piece.offset;
        if (std::memcmp(kept, reinterpret_cast<const void*>(e.addr), e.size) != 0) {
            uint64_t at = 0;
            while (at < e.size && kept[at] == reinterpret_cast<const uint8_t*>(e.addr)[at]) at++;
            if (g_st.mismatches++ < 20)
                log("nvn/kept: CHECK FAILED: %llx +%llu differs from guest memory at +%llu (kept since submit %llu, now %llu)",
                    (unsigned long long)e.addr, (unsigned long long)e.size, (unsigned long long)at,
                    (unsigned long long)e.kept_since, (unsigned long long)serial);
            drop(e);
            watch_again(e, serial);
            return;
        }
    }
    if (e.state == kKept && serial - e.kept_since > 120) e.strikes = 0;
}

// Once per submit: buffers the GPU is past are freed; every 60 submits ranges not drawn for 600 are forgotten.
void tick(uint64_t serial) {
    g_serial = serial;
    if (!g_grave.empty()) {
        const uint64_t done = frame_completed();
        size_t n = 0;
        for (Grave& g : g_grave)
            if (g.busy <= done) release(g.piece);
            else g_grave[n++] = g;
        g_grave.resize(n);
    }
    if (serial < g_next_sweep) return;
    g_next_sweep = serial + 60;
    for (auto it = g_entries.begin(); it != g_entries.end();) {
        Entry& e = it->second;
        if (serial - e.used <= 600) {
            ++it;
            continue;
        }
        if (e.state == kKept) g_st.dropped_unused++;
        drop(e);
        auto [lo, hi] = g_by_addr.equal_range(e.addr);
        for (auto j = lo; j != hi; ++j)
            if (j->second == &e) {
                g_by_addr.erase(j);
                break;
            }
        it = g_entries.erase(it);  // its pages stay read-only until a store finds them: one fault each, once
    }
}

}  // namespace

bool kept_on();
bool kept_index_on();
bool kept_upload(const uint8_t* p, uint64_t size, uint64_t padded, Upload& out);
void kept_cpu_write(const uint8_t* p, uint64_t size);
void kept_log(uint64_t frames);

bool kept_on() {
    static const int on = [] {
        const char* e = std::getenv("NX_KEPT_VERTEX");
        if (e && e[0] == '0') return 0;
        if (!plat::page_watch_on()) return 0;
        return 1;
    }();
    return on && async_gpu();
}

bool kept_index_on() {
    static const bool on = [] {
        const char* e = std::getenv("NX_KEPT_INDEX");
        return !(e && e[0] == '0');
    }();
    return on && kept_on();
}

bool kept_upload(const uint8_t* p, uint64_t size, uint64_t padded, Upload& out) {
    if (!p || size < min_bytes() || size > (64ull << 20) || padded > ((size + kAlign - 1) & ~(kAlign - 1))) return false;
    const uint64_t serial = frame_recording_serial();
    if (serial != g_serial) tick(serial);
    const uint64_t addr = reinterpret_cast<uint64_t>(p);
    auto [it, fresh] = g_entries.try_emplace(Key{addr, size});
    Entry& e = it->second;
    if (fresh) {
        if (g_entries.size() > kMaxEntries) {
            g_entries.erase(it);
            return false;
        }
        e.addr = addr, e.size = size;
        g_by_addr.emplace(addr, &e);
        g_max_size = std::max(g_max_size, size);
        e.used = e.checked = serial;
        watch_again(e, serial);
        g_st.ring_watch++, g_st.ring_watch_bytes += size;
        return false;
    }
    e.used = serial;
    const bool first = e.checked != serial;
    if (first) ask(e, serial);
    if (e.state != kKept) {
        if (first) {
            if (e.state == kRing) g_st.ring_cool++, g_st.ring_cool_bytes += size;
            else g_st.ring_watch++, g_st.ring_watch_bytes += size;
        }
        return false;
    }
    e.busy = serial;
    g_st.kept_uses++;
    if (first) g_st.kept_bytes += size;
    out = {e.piece.block->buffer, e.piece.offset, e.piece.block->ptr + e.piece.offset, false, e.piece.block->cached};
    return true;
}

void kept_cpu_write(const uint8_t* p, uint64_t size) {
    if (g_by_addr.empty() || !p || !size) return;
    const uint64_t a = reinterpret_cast<uint64_t>(p);
    const uint64_t end = size > UINT64_MAX - a ? UINT64_MAX : a + size;
    for (auto it = g_by_addr.lower_bound(end); it != g_by_addr.begin();) {
        --it;
        if (a >= it->first && a - it->first >= g_max_size) break;
        Entry& e = *it->second;
        if (e.addr < end && (a < e.addr || a - e.addr < e.size)) {
            if (e.state == kKept) drop(e), g_st.dropped_written++;
            e.dirty = true;
            e.checked = 0;  // asked again at its next use, in this submit too
        }
    }
}

void kept_log(uint64_t frames) {
    const plat::PageWatchStats w = plat::page_watch_stats();
    if (!frames || (!g_st.kept_uses && !g_st.ring_watch && !g_st.made)) return;
    const double f = double(frames), mb = 1048576.0 * f;
    log("nvn/kept: per frame: %.0f streams from kept buffers (%.2f MB the ring would have copied), on the ring %.0f "
        "watched (%.2f MB) %.0f cooling (%.2f MB); kept %llu buffers %.1f MB; made %.1f (%.2f MB) dropped written %.1f "
        "unused %.1f refused %.1f; watch faults %.0f protects %.1f failed %llu%s",
        double(g_st.kept_uses) / f, double(g_st.kept_bytes) / mb, double(g_st.ring_watch) / f,
        double(g_st.ring_watch_bytes) / mb, double(g_st.ring_cool) / f, double(g_st.ring_cool_bytes) / mb,
        (unsigned long long)g_kept_count, double(g_kept_bytes) / 1048576.0, double(g_st.made) / f,
        double(g_st.made_bytes) / mb, double(g_st.dropped_written) / f, double(g_st.dropped_unused) / f,
        double(g_st.refused) / f, double(w.faults) / f, double(w.protects) / f, (unsigned long long)w.failed,
        check_mode() ? "" : " (NX_KEPT_CHECK=1 compares)");
    if (check_mode())
        log("nvn/kept: check: %llu kept buffers compared with guest memory, %llu differed",
            (unsigned long long)g_st.checks, (unsigned long long)g_st.mismatches);
    g_st = {};
}

void kept_register() {
    KeptHooks& h = kept_hooks();
    h.upload = [](const uint8_t* p, uint64_t size, uint64_t padded, Upload& out, bool index) {
        return (index ? kept_index_on() : kept_on()) && kept_upload(p, size, padded, out);
    };
    h.cpu_write = kept_cpu_write;
    h.log = kept_log;
}

}  // namespace nx::nvn::replay
