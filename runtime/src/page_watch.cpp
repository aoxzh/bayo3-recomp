// Page watches (the kept vertex and index buffers, nvn_kept.cpp). POSIX: mprotect, the fault from the crash handler
// through write_watch_fault (write_watch.cpp). Windows: VirtualProtect, the fault from a vectored exception handler
// (platform_win.cpp, page_watch_win_handler).
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <new>

#include "platform.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace nx::plat {

namespace {

uint64_t page_size() {
#if defined(_WIN32)
    return 4096;
#else
    static const uint64_t p = uint64_t(sysconf(_SC_PAGESIZE));
    return p;
#endif
}

bool set_prot(uint64_t addr, uint64_t size, bool writable) {
#if defined(_WIN32)
    DWORD old = 0;
    return VirtualProtect(reinterpret_cast<void*>(addr), size_t(size), writable ? PAGE_READWRITE : PAGE_READONLY, &old) != 0;
#else
    return mprotect(reinterpret_cast<void*>(addr), size, writable ? PROT_READ | PROT_WRITE : PROT_READ) == 0;
#endif
}

}  // namespace

// Witch-Time's write-watch question (GetWriteWatch on Windows) made with page protection: any number of ranges, one
// state word per page. A watched page is read-only; the first store into it faults, and the fault records "written
// at sequence s" and makes the page writable again. A range is unchanged since its stamp while every one of its
// pages is still read-only and holds no write at or after the stamp.
//   - protect and the fault's unprotect take one spin lock, so a page is never left writable while marked read-only
//     (the order of the two mprotect calls is the order of the two state changes);
//   - commit/decommit (memory.cpp) forget the pages they change, under the same lock;
//   - a host read into guest memory (hle_fs.cpp) unprotects first: the kernel cannot write a read-only page (EFAULT).
// No allocation, getenv or logging on the fault path; the tables are made by protect, on the replay thread.
namespace {
constexpr uint64_t kPwProt = 1ull << 63, kPwTrack = 1ull << 62, kPwSeq = kPwTrack - 1;
constexpr uint64_t kPwChunkBits = 30;  // one table per GB of guest addresses
constexpr int kPwChunks = 1024;        // 40-bit addresses
std::atomic<std::atomic<uint64_t>*> g_pw_chunks[kPwChunks];
std::atomic<uint64_t> g_pw_seq{1};
std::atomic<bool> g_pw_lock{false}, g_pw_used{false};
std::atomic<uint64_t> g_pw_faults{0}, g_pw_protects{0}, g_pw_failed{0};

uint32_t page_shift() {
    static const uint32_t s = uint32_t(__builtin_ctzll(page_size()));
    return s;
}

struct PwLock {
    PwLock() {
        while (g_pw_lock.exchange(true, std::memory_order_acquire))
            while (g_pw_lock.load(std::memory_order_relaxed)) {
#if defined(__aarch64__)
                asm volatile("yield" ::: "memory");
#endif
            }
    }
    ~PwLock() { g_pw_lock.store(false, std::memory_order_release); }
    PwLock(const PwLock&) = delete;
    PwLock& operator=(const PwLock&) = delete;
};

std::atomic<uint64_t>* pw_entry(uint64_t page, bool make) {
    const uint64_t top = page >> kPwChunkBits;
    if (top >= uint64_t(kPwChunks)) return nullptr;
    std::atomic<uint64_t>* c = g_pw_chunks[top].load(std::memory_order_acquire);
    if (!c && make) {
        const size_t n = size_t(1) << (kPwChunkBits - page_shift());
        c = new (std::nothrow) std::atomic<uint64_t>[n]();
        if (!c) return nullptr;
        std::atomic<uint64_t>* expected = nullptr;
        if (!g_pw_chunks[top].compare_exchange_strong(expected, c)) delete[] c, c = expected;
    }
    return c ? &c[(page & ((1ull << kPwChunkBits) - 1)) >> page_shift()] : nullptr;
}

// Under the lock: the tracked pages of [b, e) are written now and no longer read-only or tracked (`untrack`), or
// written and writable but still tracked. Returns whether any page there was read-only (the caller's mprotect).
bool pw_release_locked(uint64_t b, uint64_t e, bool untrack) {
    const uint64_t ps = page_size(), now = g_pw_seq.fetch_add(1) + 1;
    bool any = false;
    for (uint64_t p = b; p < e; p += ps) {
        std::atomic<uint64_t>* ent = pw_entry(p, false);
        if (!ent) {
            p = ((p >> kPwChunkBits) + 1) << kPwChunkBits;  // no table for this GB: nothing tracked in it
            p -= ps;
            continue;
        }
        const uint64_t v = ent->load(std::memory_order_relaxed);
        if (!(v & kPwTrack)) continue;
        any |= (v & kPwProt) != 0;
        ent->store(untrack ? (now & kPwSeq) : (kPwTrack | (now & kPwSeq)), std::memory_order_release);
    }
    return any;
}

}  // namespace

bool page_watch_fault(uint64_t page) {
    if (!g_pw_used.load(std::memory_order_relaxed)) return false;
    std::atomic<uint64_t>* ent = pw_entry(page, false);
    if (!ent || !(ent->load(std::memory_order_acquire) & kPwTrack)) return false;
    PwLock lock;
    const uint64_t v = ent->load(std::memory_order_relaxed);
    // Re-check under PwLock: a concurrent decommit/forget may have cleared kPwTrack and applied PROT_NONE
    // while we waited for the lock. Never silently restore RW on a forgotten/decommitted page.
    if (!(v & kPwTrack)) return false;
    ent->store(kPwTrack | (g_pw_seq.load(std::memory_order_relaxed) & kPwSeq), std::memory_order_release);
    set_prot(page, page_size(), true);
    g_pw_faults.fetch_add(1, std::memory_order_relaxed);
    return true;
}


bool page_watch_on() {
    static const bool on = [] {
        const char* e = std::getenv("NX_PAGE_WATCH");
        const char* w = std::getenv("NX_WRITE_WATCH");
        return !late_guard_on() && !(e && e[0] == '0') && !(w && w[0] == '0');
    }();
    return on;
}

uint64_t page_watch_protect(uint64_t addr, uint64_t size) {
    if (!page_watch_on() || !addr || !size) return 0;
    const uint64_t ps = page_size(), b = addr & ~(ps - 1), e = (addr + size + ps - 1) & ~(ps - 1);
    PwLock lock;
    const uint64_t stamp = g_pw_seq.fetch_add(1) + 1;
    // Mark first, then protect the runs that were writable: a store between the two lands unseen, but it is older
    // than anything the caller copies after this returns. Track how far we progressed so a partial failure only
    // rolls back pages we touched (and falls back to per-page restore if a bulk VirtualProtect/mprotect spans
    // regions, never leaving a page read-only while untracked).
    uint64_t run = 0;
    uint64_t reached = b;
    bool ok = true;
    auto flush = [&](uint64_t end) {
        if (run && !set_prot(run, end - run, false)) ok = false;
        if (run) g_pw_protects.fetch_add(1, std::memory_order_relaxed);
        run = 0;
    };
    for (uint64_t p = b; p < e; p += ps) {
        std::atomic<uint64_t>* ent = pw_entry(p, true);
        if (!ent) {
            flush(p);
            ok = false;
            break;
        }
        const uint64_t v = ent->load(std::memory_order_relaxed);
        if ((v & (kPwProt | kPwTrack)) == (kPwProt | kPwTrack)) {
            flush(p);
            reached = p + ps;
            continue;
        }
        ent->store(kPwProt | kPwTrack | (v & kPwSeq), std::memory_order_release);
        if (!run) run = p;
        reached = p + ps;
    }
    flush(reached);
    if (!ok) {
        // Restore writable access on the prefix we touched, keeping kPwTrack set so any concurrent fault on a
        // page shared with another range is still handled safely rather than crashing.
        if (reached > b && pw_release_locked(b, reached, false)) {
            if (!set_prot(b, reached - b, true)) {
                for (uint64_t p = b; p < reached; p += ps) set_prot(p, ps, true);
            }
        }
        g_pw_failed.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    g_pw_used.store(true, std::memory_order_relaxed);
    return stamp;
}

bool page_watch_written(uint64_t addr, uint64_t size, uint64_t stamp) {
    if (!stamp || !size) return true;
    const uint64_t ps = page_size(), b = addr & ~(ps - 1), e = (addr + size + ps - 1) & ~(ps - 1);
    for (uint64_t p = b; p < e; p += ps) {
        std::atomic<uint64_t>* ent = pw_entry(p, false);
        if (!ent) return true;
        const uint64_t v = ent->load(std::memory_order_acquire);
        if ((v & (kPwProt | kPwTrack)) != (kPwProt | kPwTrack) || (v & kPwSeq) >= stamp) return true;
    }
    return false;
}

void page_watch_lock() {
    while (g_pw_lock.exchange(true, std::memory_order_acquire))
        while (g_pw_lock.load(std::memory_order_relaxed)) {
        }
}
void page_watch_unlock() { g_pw_lock.store(false, std::memory_order_release); }

void page_watch_forget_locked(uint64_t addr, uint64_t size) {
    if (!g_pw_used.load(std::memory_order_relaxed) || !size) return;
    const uint64_t ps = page_size(), b = addr & ~(ps - 1), e = (addr + size + ps - 1) & ~(ps - 1);
    const bool was_read_only = pw_release_locked(b, e, true);
#if defined(_WIN32)
    // MEM_COMMIT over committed pages keeps their protection: a page left read-only and no longer tracked would
    // crash at its next store. (On a decommit this fails: nothing is committed there.)
    if (was_read_only) set_prot(b, e - b, true);
#else
    (void)was_read_only;  // commit made them writable, decommit inaccessible: either is right
#endif
}

void page_watch_host_write(const void* p, uint64_t size) {
    if (!g_pw_used.load(std::memory_order_relaxed) || !p || !size) return;
    const uint64_t ps = page_size(), addr = reinterpret_cast<uint64_t>(p);
    const uint64_t b = addr & ~(ps - 1), e = (addr + size + ps - 1) & ~(ps - 1);
    PwLock lock;
    if (pw_release_locked(b, e, false)) set_prot(b, e - b, true);
}

PageWatchStats page_watch_stats() {
    return {g_pw_faults.exchange(0), g_pw_protects.exchange(0), g_pw_failed.exchange(0)};
}

#if defined(_WIN32)
// Vectored exception handler (platform_win.cpp registers it first): a store into a watched page.
long page_watch_win_handler(void* info) {
    auto* e = static_cast<EXCEPTION_POINTERS*>(info);
    const EXCEPTION_RECORD* r = e->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2 || r->ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;
    const uint64_t a = uint64_t(r->ExceptionInformation[1]);
    return page_watch_fault(a & ~(page_size() - 1)) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}
#endif

}  // namespace nx::plat
