// Performance hints (docs/archive/nvn/ANDROID-PORT.md A5, DEBUG-2.md #84):
// - On Android the threads that make a frame (guest submit/present and the NVN replay worker) join an ADPF session
//   (APerformanceHint, Android 13+) with a 16.7 ms target and report each frame's duration.
// - On heterogeneous CPUs (Android big/little ARM cores, Linux big/little, Windows hybrid P/E cores), frame-critical
//   threads are also steered off the slowest efficiency-core class (NX_PCORES=0 leaves placement to the OS; inspired
//   by Witch-Time's display_perf_thread).
// NX_ADPF=0 disables ADPF; NX_PCORES=0 disables performance-core placement.
#include "platform.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <vector>

#include <nx/runtime.h>

#if defined(__linux__) || defined(__ANDROID__)
#include <sched.h>
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#if defined(__ANDROID__)
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>

#include <cerrno>
#include <unistd.h>
#endif

namespace nx::plat {

namespace {

bool pcores_enabled() {
    static const bool on = [] {
        const char* e = std::getenv("NX_PCORES");
        return !(e && e[0] == '0' && !e[1]);
    }();
    return on;
}

#if defined(__linux__) || defined(__ANDROID__)
struct PerfCoreSet {
    cpu_set_t set{};
    int count = 0;
};

const PerfCoreSet& perf_core_set() {
    static const PerfCoreSet s = [] {
        PerfCoreSet out;
        CPU_ZERO(&out.set);
        if (!pcores_enabled()) return out;
        long cap[CPU_SETSIZE] = {};
        long lo = -1;
        int ncpu = 0;
        for (int i = 0; i < CPU_SETSIZE; ++i) {
            char path[96];
            std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpu_capacity", i);
            FILE* f = std::fopen(path, "r");
            if (!f) {
                std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
                f = std::fopen(path, "r");
            }
            if (!f) {
                if (i >= 8) break;
                continue;
            }
            long v = 0;
            if (std::fscanf(f, "%ld", &v) == 1 && v > 0) {
                cap[i] = v;
                ncpu++;
                if (lo < 0 || v < lo) lo = v;
            }
            std::fclose(f);
        }
        int nfast = 0;
        for (int i = 0; i < CPU_SETSIZE; ++i) {
            if (cap[i] > lo) {
                CPU_SET(i, &out.set);
                nfast++;
            }
        }
        if (nfast > 0 && nfast < ncpu) {
            out.count = nfast;
            log("perf: CPU placement: %d of %d cores above slowest class (NX_PCORES=0 to disable)", nfast, ncpu);
        }
        return out;
    }();
    return s;
}

void pin_perf_cores() {
    const PerfCoreSet& s = perf_core_set();
    if (s.count > 0) sched_setaffinity(0, sizeof s.set, &s.set);
}
#elif defined(_WIN32)
struct PerfCpuSets {
    std::vector<ULONG> ids;
};

const PerfCpuSets& perf_cpu_sets() {
    static const PerfCpuSets s = [] {
        PerfCpuSets out;
        if (!pcores_enabled()) return out;
        HMODULE k32 = GetModuleHandleA("kernel32.dll");
        if (!k32) return out;
        using GetCpuSetsFn = BOOL(WINAPI*)(PSYSTEM_CPU_SET_INFORMATION, ULONG, PULONG, HANDLE, ULONG);
        auto get_sets = reinterpret_cast<GetCpuSetsFn>(GetProcAddress(k32, "GetSystemCpuSetInformation"));
        if (!get_sets) return out;
        ULONG len = 0;
        get_sets(nullptr, 0, &len, GetCurrentProcess(), 0);
        if (!len) return out;
        std::vector<uint8_t> buf(len);
        if (!get_sets(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buf.data()), len, &len, GetCurrentProcess(), 0))
            return out;
        BYTE min_eff = 255, max_eff = 0;
        size_t total = 0;
        for (ULONG off = 0; off < len;) {
            auto* info = reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buf.data() + off);
            if (!info->Size) break;
            if (info->Type == CpuSetInformation) {
                BYTE eff = info->CpuSet.EfficiencyClass;
                min_eff = std::min(min_eff, eff);
                max_eff = std::max(max_eff, eff);
                total++;
            }
            off += info->Size;
        }
        if (max_eff > min_eff) {
            for (ULONG off = 0; off < len;) {
                auto* info = reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buf.data() + off);
                if (!info->Size) break;
                if (info->Type == CpuSetInformation && info->CpuSet.EfficiencyClass > min_eff)
                    out.ids.push_back(info->CpuSet.Id);
                off += info->Size;
            }
            if (!out.ids.empty() && out.ids.size() < total)
                log("perf: CPU placement: %zu of %zu logical CPUs above lowest efficiency class (NX_PCORES=0 to disable)",
                    out.ids.size(), total);
            else
                out.ids.clear();
        }
        return out;
    }();
    return s;
}

void pin_perf_cores() {
    const PerfCpuSets& s = perf_cpu_sets();
    if (s.ids.empty()) return;
    using SetThreadCpuSetsFn = BOOL(WINAPI*)(HANDLE, const ULONG*, ULONG);
    static auto set_fn = reinterpret_cast<SetThreadCpuSetsFn>(
        GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetThreadSelectedCpuSets"));
    if (set_fn) set_fn(GetCurrentThread(), s.ids.data(), ULONG(s.ids.size()));
}
#else
void pin_perf_cores() {}
#endif

}  // namespace

#if defined(__ANDROID__)
namespace {

using GetManager = void* (*)();
using CreateSession = void* (*)(void*, const int32_t*, size_t, int64_t);
using ReportActual = int (*)(void*, int64_t);
using CloseSession = void (*)(void*);

struct Api {
    GetManager get_manager = nullptr;
    CreateSession create = nullptr;
    ReportActual report = nullptr;
    CloseSession close = nullptr;
    bool ok = false;
};

const Api& api() {
    static const Api a = [] {
        Api x;
        const char* e = std::getenv("NX_ADPF");
        if (e && e[0] == '0') return x;
        void* lib = dlopen("libandroid.so", RTLD_NOW);
        if (!lib) return x;
        x.get_manager = reinterpret_cast<GetManager>(dlsym(lib, "APerformanceHint_getManager"));
        x.create = reinterpret_cast<CreateSession>(dlsym(lib, "APerformanceHint_createSession"));
        x.report = reinterpret_cast<ReportActual>(dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
        x.close = reinterpret_cast<CloseSession>(dlsym(lib, "APerformanceHint_closeSession"));
        x.ok = x.get_manager && x.create && x.report && x.close;
        return x;
    }();
    return a;
}

std::mutex g_lock;
std::vector<int32_t> g_tids;
void* g_session = nullptr;
bool g_dirty = false;
int64_t g_target_ns = [] {
    const char* cap = std::getenv("NX_FPS_CAP");
    const int fps = cap ? std::atoi(cap) : 0;
    const char* hz_env = std::getenv("NX_DISPLAY_HZ");
    const int hz = hz_env ? std::atoi(hz_env) : 0;
    const int eff = (fps > 0 && fps < 60) ? fps : (hz >= 30 && hz < 60 ? hz : 0);
    return eff > 0 ? 1'000'000'000ll / int64_t(eff) : 16'666'667ll;
}();

}  // namespace

// NX_GPU_TURBO=1 (an experiment, off by default): the Adreno kernel driver's power control off, so the GPU runs at its
// highest clock (thermal limits still apply). The idea is libadrenotools' adrenotools_set_turbo (BSD-2-Clause); this
// is written from the kernel's msm_kgsl UAPI: IOCTL_KGSL_SETPROPERTY (type 0x09, nr 0x32) with KGSL_PROP_PWRCTRL (0xE)
// and the value 0. The 30-fps lock lowered the GPU clock and frames then took longer (MEASUREMENTS.md, phase 4).
// The setting outlives the process (the GPU stayed at its top clock with the game closed), so every start sets it:
// off with NX_GPU_TURBO=1, back on (the driver's normal clock control) otherwise.
void gpu_turbo() {
    const char* e = std::getenv("NX_GPU_TURBO");
    const bool turbo = e && e[0] == '1';
    struct Property {
        unsigned int type;
        void* value;
        size_t sizebytes;
    };
    int fd = open("/dev/kgsl-3d0", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        log("gpu turbo: /dev/kgsl-3d0 not opened (errno %d)", errno);
        return;
    }
    unsigned int enable = turbo ? 0 : 1;
    Property p{0xE, &enable, sizeof enable};
    int r = ioctl(fd, _IOW(0x09, 0x32, Property), &p);
    log("gpu turbo: KGSL power control %s: %s (errno %d)", turbo ? "off (NX_GPU_TURBO=1)" : "on (normal)",
        r == 0 ? "done" : "refused", r == 0 ? 0 : errno);
    if (!turbo) close(fd);
    // The descriptor stays open: the driver ties the setting to it.
}

void perf_hint_thread() {
    thread_local bool joined = false;
    if (joined) return;
    joined = true;
    pin_perf_cores();
    if (!api().ok) return;
    std::lock_guard lk(g_lock);
    int32_t tid = int32_t(syscall(SYS_gettid));
    if (g_tids.size() < 8 && std::find(g_tids.begin(), g_tids.end(), tid) == g_tids.end())
        g_tids.push_back(tid), g_dirty = true;
}

void perf_hint_frame(int64_t ns) {
    const Api& a = api();
    if (!a.ok || ns <= 0) return;
    std::lock_guard lk(g_lock);
    if (g_dirty && !g_tids.empty()) {  // a new thread or target rate: a session with all active frame threads
        if (g_session) a.close(g_session);
        g_session = a.create(a.get_manager(), g_tids.data(), g_tids.size(), g_target_ns);
        g_dirty = false;
        log("adpf: %s for %zu threads (target %.1f ms)", g_session ? "session made" : "no session", g_tids.size(),
            double(g_target_ns) / 1e6);
    }
    if (g_session) a.report(g_session, ns);
}

void perf_hint_set_fps_cap(int fps) {
    const int64_t target = (fps > 0 && fps < 60) ? (1'000'000'000ll / int64_t(fps)) : 16'666'667ll;
    std::lock_guard lk(g_lock);
    if (g_target_ns != target) {
        g_target_ns = target;
        g_dirty = true;
    }
}
#else
void gpu_turbo() {}
void perf_hint_thread() {
    thread_local bool joined = false;
    if (joined) return;
    joined = true;
    pin_perf_cores();
}
void perf_hint_frame(int64_t) {}
void perf_hint_set_fps_cap(int) {}
#endif

}  // namespace nx::plat
