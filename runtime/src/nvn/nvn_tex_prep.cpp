// SPDX-License-Identifier: GPL-3.0-or-later
// Background texture preparation (nvn_tex_prep.h).
#include "nvn_tex_prep.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <list>
#include <mutex>
#include <thread>
#include <unordered_map>

#include <nx/runtime.h>

#include "nvn_astc.h"
#include "nvn_astc_bc7.h"
#include "nvn_astc_cache.h"
#include "nvn_vk.h"
#include "platform.h"

namespace nx::nvn {
namespace {

struct PrepKey {
    uint64_t memory = 0;
    uint64_t storage_size = 0;
    uint32_t format = 0;
    uint32_t width = 0, height = 0, depth = 0;
    uint32_t levels = 0, layers = 0;
    uint32_t block_height_gobs = 0, block_depth_gobs = 0, row_alignment_gobs = 0;
    bool volume = false;
    bool operator==(const PrepKey& o) const {
        return memory == o.memory && storage_size == o.storage_size && format == o.format &&
               width == o.width && height == o.height && depth == o.depth &&
               levels == o.levels && layers == o.layers &&
               block_height_gobs == o.block_height_gobs && block_depth_gobs == o.block_depth_gobs &&
               row_alignment_gobs == o.row_alignment_gobs && volume == o.volume;
    }
};

struct PrepKeyHash {
    size_t operator()(const PrepKey& k) const {
        uint64_t h = k.memory ^ (k.storage_size * 0x9E3779B97F4A7C15ull);
        h ^= (uint64_t(k.format) << 32) | (uint64_t(k.width) << 16) | k.height;
        h ^= (uint64_t(k.depth) << 24) | (uint64_t(k.levels) << 12) | k.layers;
        h ^= (uint64_t(k.block_height_gobs) << 8) | (uint64_t(k.block_depth_gobs) << 4) |
             k.row_alignment_gobs | (k.volume ? 0x80000000ull : 0ull);
        return size_t((h ^ (h >> 33)) * 0xFF51AFD7ED558CCDull >> 17);
    }
};

struct Job {
    PrepKey key;
    uint32_t bw = 1, bh = 1, bytes = 4;
    bool decode_astc = false;
    std::vector<uint8_t> snapshot;
};

struct ReadyEntry {
    PrepKey key;
    std::vector<uint8_t> snapshot;
    TexPrepResult result;
    uint64_t total_bytes = 0;
};

struct Pool {
    std::mutex lock;
    std::condition_variable wake;
    std::condition_variable idle_cv;
    bool started = false;
    std::deque<Job> jobs;
    uint32_t active = 0;
    uint64_t queued_bytes = 0;
    uint64_t ready_bytes = 0;
    std::list<ReadyEntry> lru;
    std::unordered_map<PrepKey, std::list<ReadyEntry>::iterator, PrepKeyHash> ready;
    // Stats (since last log)
    uint64_t submitted = 0, dropped = 0, hits = 0, hits_rgba = 0, stale = 0, evicted = 0;
    uint64_t hit_bytes = 0;
};

Pool& pool() {
    static Pool* p = new Pool;
    return *p;
}

bool prep_enabled() {
    static const bool on = [] {
        const char* e = std::getenv("NX_TEX_PREP");
        return !(e && e[0] == '0' && !e[1]);
    }();
    return on;
}

uint64_t cap_bytes() {
    static const uint64_t cap = [] {
        const char* e = std::getenv("NX_TEX_PREP_MB");
        long mb = e ? std::atol(e) : 64;
        return uint64_t(std::clamp<long>(mb, 8, 512)) << 20;
    }();
    return cap;
}

void evict_locked(Pool& p, uint64_t want_free) {
    const uint64_t cap = cap_bytes();
    while (!p.lru.empty() && p.queued_bytes + p.ready_bytes + want_free > cap) {
        const auto& oldest = p.lru.back();
        p.ready.erase(oldest.key);
        p.ready_bytes -= oldest.total_bytes;
        p.lru.pop_back();
        p.evicted++;
    }
}

void run_job(Job job) {
    const uint64_t snap_bytes = job.snapshot.size();
    TexPrepResult res;
    res.levels = job.key.volume
                     ? deswizzle_volume(job.snapshot.data(), job.snapshot.size(), job.key.width, job.key.height,
                                        job.key.depth, job.key.levels, job.bw, job.bh, job.bytes, res.linear,
                                        job.key.block_height_gobs, job.key.block_depth_gobs, job.key.row_alignment_gobs)
                     : deswizzle_texture(job.snapshot.data(), job.snapshot.size(), job.key.width, job.key.height,
                                         job.key.layers, job.key.levels, job.bw, job.bh, job.bytes, res.linear,
                                         job.key.block_height_gobs, job.key.row_alignment_gobs);
    if (!res.levels.empty() && job.decode_astc && job.bw >= 4 && job.bw <= 12 && job.bh >= 4 && job.bh <= 12 &&
        job.key.layers > 0) {
        const AstcDecodeSpec spec{job.key.format, job.bw, job.bh, job.key.layers, job.key.volume};
        size_t total = 0;
        std::vector<LinearLevel> out_levels;
        if (astc_output_layout(spec, res.linear.size(), res.levels, out_levels, total) && total > 0 &&
            total <= (32ull << 20)) {
            res.rgba.assign(total, 0);
            const bool srgb = job.key.format >= 0x87;
            for (size_t k = 0; k < res.levels.size(); ++k) {
                astc_decode_image(res.linear.data() + res.levels[k].offset, res.levels[k].width, res.levels[k].height,
                                  job.key.volume ? res.levels[k].depth : job.key.layers, job.bw, job.bh, srgb,
                                  res.rgba.data() + out_levels[k].offset);
            }
            res.rgba_levels = std::move(out_levels);
            res.has_rgba = true;
        }
    }

    Pool& p = pool();
    std::lock_guard lk(p.lock);
    p.queued_bytes -= snap_bytes;
    if (!res.levels.empty()) {
        const uint64_t total = job.snapshot.size() + res.linear.size() + res.rgba.size();
        if (total <= cap_bytes()) {
            evict_locked(p, total);
            if (p.queued_bytes + p.ready_bytes + total <= cap_bytes()) {
                if (auto old = p.ready.find(job.key); old != p.ready.end()) {
                    p.ready_bytes -= old->second->total_bytes;
                    p.lru.erase(old->second);
                    p.ready.erase(old);
                }
                p.lru.push_front(ReadyEntry{job.key, std::move(job.snapshot), std::move(res), total});
                p.ready[job.key] = p.lru.begin();
                p.ready_bytes += total;
            }
        }
    }
    if (--p.active == 0 && p.jobs.empty()) p.idle_cv.notify_all();
}

void worker_loop() {
    plat::set_thread_name("texprep");
    plat::lower_thread_priority();
    Pool& p = pool();
    for (;;) {
        Job job;
        {
            std::unique_lock lk(p.lock);
            p.wake.wait(lk, [&] { return !p.jobs.empty(); });
            job = std::move(p.jobs.front());
            p.jobs.pop_front();
            p.active++;
        }
        run_job(std::move(job));
    }
}

void ensure_threads_locked(Pool& p) {
    if (p.started) return;
    p.started = true;
    const unsigned hw = std::thread::hardware_concurrency();
    const unsigned count = hw > 4 ? 3u : 2u;
    for (unsigned i = 0; i < count; ++i) std::thread(worker_loop).detach();
}

void submit_from_texture(const Texture& t) {
    if (!prep_enabled() || !t.memory || t.stride || t.samples > 1) return;
    if (t.storage_size < 4096 || t.storage_size > (16ull << 20)) return;
    // Skip linear textures (0x20) and compressible render targets (0x08, cleared rather than uploaded in ensure_contents).
    if (t.flags & 0x28u) return;
    if (format_aspect(t.format) != 0) return;  // color textures only
    uint32_t bw = 1, bh = 1, bytes = 0;
    format_block(t.format, bw, bh, bytes);
    if (!bytes) return;
    const bool volume = t.target == 2;  // NVN_TEXTURE_TARGET_3D
    const uint32_t width = std::max(1u, t.width);
    const uint32_t height = std::max(1u, t.height);
    const uint32_t depth = std::max(1u, t.depth);
    const uint32_t levels = std::max(1u, t.levels);
    const uint32_t layers = volume ? 1u : depth;
    // On non-ASTC GPUs with BC7 caching enabled, the first encounter (before the BC7 disk cache has this key)
    // still decodes ASTC -> RGBA8 on upload; pre-decode it on the worker thread so the render thread does not stall.
    const bool decode_astc = astc_decoded(t.format) && (!astc_bc7_on() || volume || !astc_bc7_cached(astc_bc7_key(t)));
    tex_prep_submit_raw(t, width, height, depth, levels, layers, volume, bw, bh, bytes, decode_astc);
}

void log_stats(uint64_t frames) {
    if (!frames) return;
    Pool& p = pool();
    uint64_t sub, drop, hit, hit_rgba, st, ev, hbytes, rbytes;
    {
        std::lock_guard lk(p.lock);
        sub = p.submitted; drop = p.dropped; hit = p.hits; hit_rgba = p.hits_rgba;
        st = p.stale; ev = p.evicted; hbytes = p.hit_bytes; rbytes = p.ready_bytes;
        p.submitted = p.dropped = p.hits = p.hits_rgba = p.stale = p.evicted = p.hit_bytes = 0;
    }
    if (sub || hit || st)
        log("nvn/texprep: %llu submitted (%llu dropped), %llu hits (%llu ASTC RGBA, %.1f MB), %llu stale, %llu evicted (%.1f MB cached)",
            (unsigned long long)sub, (unsigned long long)drop, (unsigned long long)hit,
            (unsigned long long)hit_rgba, double(hbytes) / 1e6, (unsigned long long)st,
            (unsigned long long)ev, double(rbytes) / 1e6);
}

}  // namespace

void tex_prep_submit_raw(const Texture& t, uint32_t width, uint32_t height, uint32_t depth, uint32_t levels,
                         uint32_t layers, bool volume, uint32_t bw, uint32_t bh, uint32_t bytes, bool decode_astc) {
    if (!prep_enabled() || !t.memory || !t.storage_size) return;
    Pool& p = pool();
    const uint64_t reserved = t.storage_size;
    {
        std::lock_guard lk(p.lock);
        evict_locked(p, reserved);
        if (p.queued_bytes + p.ready_bytes + reserved > cap_bytes()) {
            p.dropped++;
            return;
        }
        // Reserve queued_bytes while holding the lock so concurrent TextureInitialize calls cannot overshoot cap_bytes.
        p.queued_bytes += reserved;
    }
    Job job;
    job.key = PrepKey{t.memory, t.storage_size, t.format, width, height, depth, levels, layers,
                      t.block_height_gobs, t.block_depth_gobs, t.row_alignment_gobs, volume};
    job.bw = bw;
    job.bh = bh;
    job.bytes = bytes;
    job.decode_astc = decode_astc;
    job.snapshot.resize(size_t(reserved));
    std::memcpy(job.snapshot.data(), reinterpret_cast<const void*>(t.memory), size_t(reserved));

    std::lock_guard lk(p.lock);
    ensure_threads_locked(p);
    p.submitted++;
    p.jobs.push_back(std::move(job));
    p.wake.notify_one();
}

bool tex_prep_take_raw(const Texture& t, const uint8_t* backing, uint32_t width, uint32_t height, uint32_t depth,
                       uint32_t levels, uint32_t layers, bool volume, bool want_rgba, TexPrepResult& out) {
    if (!prep_enabled() || !backing || !t.storage_size) return false;
    const PrepKey key{t.memory, t.storage_size, t.format, width, height, depth, levels, layers,
                      t.block_height_gobs, t.block_depth_gobs, t.row_alignment_gobs, volume};
    ReadyEntry entry;
    {
        Pool& p = pool();
        std::lock_guard lk(p.lock);
        auto it = p.ready.find(key);
        if (it == p.ready.end()) return false;
        entry = std::move(*it->second);
        p.ready_bytes -= entry.total_bytes;
        p.lru.erase(it->second);
        p.ready.erase(it);
    }
    if (entry.snapshot.size() != t.storage_size ||
        std::memcmp(entry.snapshot.data(), backing, size_t(t.storage_size)) != 0) {
        Pool& p = pool();
        std::lock_guard lk(p.lock);
        p.stale++;
        return false;
    }
    const bool used_rgba = want_rgba && entry.result.has_rgba;
    {
        Pool& p = pool();
        std::lock_guard lk(p.lock);
        p.hits++;
        if (used_rgba) p.hits_rgba++;
        p.hit_bytes += used_rgba ? entry.result.rgba.size() : entry.result.linear.size();
    }
    out = std::move(entry.result);
    if (!used_rgba) {
        out.has_rgba = false;
        out.rgba.clear();
        out.rgba_levels.clear();
    }
    return true;
}

void tex_prep_wait_idle() {
    Pool& p = pool();
    std::unique_lock lk(p.lock);
    p.idle_cv.wait(lk, [&] { return p.jobs.empty() && p.active == 0; });
}

void tex_prep_reset_for_test() {
    tex_prep_wait_idle();
    Pool& p = pool();
    std::lock_guard lk(p.lock);
    p.ready.clear();
    p.lru.clear();
    p.ready_bytes = 0;
    p.submitted = p.dropped = p.hits = p.hits_rgba = p.stale = p.evicted = p.hit_bytes = 0;
}

void tex_prep_register() {
    TexPrepHooks& h = tex_prep_hooks();
    h.submit = submit_from_texture;
    h.take = tex_prep_take_raw;
    h.log_stats = log_stats;
}

}  // namespace nx::nvn
