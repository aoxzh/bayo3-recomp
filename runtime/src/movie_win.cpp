// Windows video decode for the cutscene path: Media Foundation primary with an automatic bundled ffmpeg.exe
// fallback when the Microsoft Store "VP9 Video Extensions" (MSVP9DEC.dll) are not installed (0xc00d5212).
//
// movie.cpp hands off one frame at a time as NV12 (w*h luma, then w*h/2 interleaved chroma) and paces the ring
// with the guest's own presentation time. On Linux/macOS that job goes to an ffmpeg subprocess; Android does it
// through MediaCodec. On Windows, Media Foundation decodes VP9 in-process when VP9 Video Extensions are present;
// when they are missing (common on Windows LTSC, stripped installs, or offline systems), this falls back to the
// minimal static LGPL ffmpeg.exe/ffprobe.exe shipped in toolset/bin (or on PATH) with CREATE_NO_WINDOW and a
// kill-on-close Job Object so cutscenes play out of the box with no orphan processes.
#include "movie_win.h"

#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <string_view>
#include <thread>

#include <nx/runtime.h>

namespace nx::movie_win {
namespace {

enum class Backend { kAuto, kMfOnly, kFfmpegOnly };

Backend backend_mode() {
    static const Backend mode = [] {
        const char* e = std::getenv("NX_MOVIE_WIN_BACKEND");
        if (e && std::strcmp(e, "mf") == 0) return Backend::kMfOnly;
        if (e && std::strcmp(e, "ffmpeg") == 0) return Backend::kFfmpegOnly;
        return Backend::kAuto;
    }();
    return mode;
}

std::wstring widen(const std::string& utf8) {
    if (utf8.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(), out.data(), n);
    return out;
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), out.data(), n, nullptr, nullptr);
    return out;
}

// ---- Media Foundation backend ---------------------------------------------------------------------------------

// MFStartup is process-wide and refcounted internally, but the source reader is not thread-safe, and every
// session uses its own thread, so COM is initialised per thread in MTA.
std::once_flag g_mf_once;
bool g_mf_ok = false;

void ensure_mf() {
    std::call_once(g_mf_once, [] {
        const HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
        g_mf_ok = SUCCEEDED(hr);
        if (!g_mf_ok) nx::log("movie(win): MFStartup failed (0x%08lx)", (unsigned long)hr);
    });
}

// One CoInitializeEx per thread that touches the reader. RPC_E_CHANGED_MODE means the thread already joined
// another apartment, which is fine: the reader only needs COM present, not a particular model.
void ensure_com() {
    static thread_local bool done = false;
    if (done) return;
    done = true;
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    (void)hr;
}

// Open a source reader asking for NV12 at `want_w` x `want_h` (0 x 0 means "the stream's own size"). Returns null
// when the file has no decodable video stream on this machine.
IMFSourceReader* open_reader(const std::string& host_path, uint32_t want_w, uint32_t want_h,
                             HRESULT* fail_hr = nullptr, bool log_failure = true) {
    ensure_mf();
    if (!g_mf_ok) {
        if (fail_hr) *fail_hr = E_FAIL;
        return nullptr;
    }
    ensure_com();

    IMFAttributes* attrs = nullptr;
    if (FAILED(MFCreateAttributes(&attrs, 2)) || !attrs) {
        if (fail_hr) *fail_hr = E_FAIL;
        return nullptr;
    }
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

    IMFSourceReader* reader = nullptr;
    const std::wstring wpath = widen(host_path);
    HRESULT hr = MFCreateSourceReaderFromURL(wpath.c_str(), attrs, &reader);
    attrs->Release();
    if (FAILED(hr) || !reader) {
        if (fail_hr) *fail_hr = hr;
        if (log_failure)
            nx::log("movie(win): Media Foundation cannot open %s (0x%08lx); an N edition of Windows needs the Media "
                    "Feature Pack", host_path.c_str(), (unsigned long)hr);
        return nullptr;
    }

    IMFMediaType* want = nullptr;
    hr = MFCreateMediaType(&want);
    if (FAILED(hr) || !want) {
        if (fail_hr) *fail_hr = hr;
        reader->Release();
        return nullptr;
    }
    want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    want->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    if (want_w && want_h) MFSetAttributeSize(want, MF_MT_FRAME_SIZE, want_w, want_h);
    hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, want);
    want->Release();
    if (FAILED(hr)) {  // no NV12 for this stream (unknown codec, or the VP9 extension is missing)
        if (fail_hr) *fail_hr = hr;
        static bool said = false;
        if (log_failure && !said)
            nx::log("movie(win): no VP9 decoder for %s (0x%08lx): cutscenes stay blank until the \"VP9 Video "
                    "Extensions\" from the Microsoft Store are installed", host_path.c_str(), (unsigned long)hr),
                said = true;
        reader->Release();
        return nullptr;
    }
    return reader;
}

// The size and rate the reader will actually deliver, after any scaling it agreed to.
bool reader_format(IMFSourceReader* reader, uint32_t& w, uint32_t& h, double& fps) {
    IMFMediaType* got = nullptr;
    if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &got)) || !got) return false;
    UINT32 width = 0, height = 0, num = 0, den = 0;
    const bool sized = SUCCEEDED(MFGetAttributeSize(got, MF_MT_FRAME_SIZE, &width, &height));
    const bool rated = SUCCEEDED(MFGetAttributeRatio(got, MF_MT_FRAME_RATE, &num, &den));
    got->Release();
    if (!sized || width == 0 || height == 0) return false;
    w = width;
    h = height;
    // Most WebM tracks carry no rational rate; 30 fps is this game's movie rate and avoids a divide by zero.
    fps = (rated && den != 0 && num != 0) ? double(num) / double(den) : 30.0;
    return true;
}

// The container's nominal rate is not trustworthy for these files: every movie in this game reports
// MF_MT_FRAME_RATE 15/1 while actually delivering frames every 1/30 s (measured: ev0000/ev0005/ev0010 all give
// 59 frame steps spanning 1.967 s = 29.99 fps). movie.cpp uses this number to pace its frame ring, so a nominal 15
// would play the movie at half speed and drop every other frame. The rate is therefore measured from the samples
// themselves, and the header value is only the fallback when the stream yields too few timestamps to tell.
double measure_rate(IMFSourceReader* reader, double fallback) {
    LONGLONG prev = 0;
    bool have_prev = false;
    std::vector<int64_t> deltas;
    for (int i = 0; i < 6 && deltas.size() < 4; i++) {
        DWORD flags = 0;
        LONGLONG ts = 0;
        IMFSample* sample = nullptr;
        const HRESULT hr =
            reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &sample);
        if (sample) sample->Release();
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
        if (!sample) continue;
        if (have_prev && ts > prev) deltas.push_back(ts - prev);
        prev = ts;
        have_prev = true;
    }
    if (deltas.empty()) return fallback;
    // The median delta ignores the odd timestamp jump at a stream's start.
    std::sort(deltas.begin(), deltas.end());
    const int64_t delta = deltas[deltas.size() / 2];
    if (delta <= 0) return fallback;
    return 1e7 / double(delta);  // Media Foundation time units are 100 ns
}

// Nearest-neighbour is enough for the corrective path only: the reader already scales to whatever size was asked
// for, so this runs only if the transform produced something else.
void rescale_nv12(const std::vector<uint8_t>& src, uint32_t sw, uint32_t sh, std::vector<uint8_t>& dst,
                  uint32_t dw, uint32_t dh) {
    dst.resize(size_t(dw) * dh * 3 / 2);
    for (uint32_t y = 0; y < dh; y++) {
        const uint32_t sy = sh == dh ? y : (uint32_t)(uint64_t(y) * sh / dh);
        const uint8_t* srow = src.data() + size_t(sy) * sw;
        uint8_t* drow = dst.data() + size_t(y) * dw;
        for (uint32_t x = 0; x < dw; x++) drow[x] = srow[sw == dw ? x : (uint32_t)(uint64_t(x) * sw / dw)];
    }
    const uint32_t sch = sh / 2, dch = dh / 2;
    for (uint32_t y = 0; y < dch; y++) {
        const uint32_t sy = sch == dch ? y : (uint32_t)(uint64_t(y) * sch / dch);
        const uint8_t* srow = src.data() + size_t(sw) * sh + size_t(sy) * sw;
        uint8_t* drow = dst.data() + size_t(dw) * dh + size_t(y) * dw;
        for (uint32_t x = 0; x < dw; x++) drow[x] = srow[sw == dw ? x : (uint32_t)(uint64_t(x) * sw / dw)];
    }
}

class MfStream final : public Stream {
  public:
    MfStream(std::string host_path, uint32_t want_w, uint32_t want_h)
        : host_(std::move(host_path)), want_w_(want_w), want_h_(want_h) {}
    ~MfStream() override { stop(); }

    // First call does the actual open, on the reader thread: the source reader is used from exactly one thread
    // for its whole life, and movie.cpp's stop() -> join() relies on that.
    bool next(std::vector<uint8_t>& nv12, int64_t& pts_us) override {
        if (stopped_.load(std::memory_order_relaxed)) return false;
        if (!reader_) {
            IMFSourceReader* r = open_reader(host_, want_w_, want_h_);
            if (!r) return false;
            reader_ = r;
            if (!reader_format(reader_, w_, h_, fps_)) {
                stop();
                return false;
            }
            if (want_w_ && want_h_ && (w_ != want_w_ || h_ != want_h_)) scaled_ = true;
            nx::log("movie(win): Media Foundation opened %s at %ux%u @ %.3f fps (asked %ux%u)", host_.c_str(), w_,
                    h_, fps_, want_w_, want_h_);
        }

        DWORD flags = 0;
        LONGLONG ts = 0;
        IMFSample* sample = nullptr;
        const HRESULT hr = reader_->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &sample);
        if (FAILED(hr)) {
            if (sample) sample->Release();
            return false;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            if (sample) sample->Release();
            return false;
        }
        // A stream-type change (a resolution switch mid-movie) re-reads the size instead of reallocating from a
        // stale one.
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) reader_format(reader_, w_, h_, fps_);
        if (!sample) return true;  // a gap (no sample this call): not end of stream, just nothing to emit

        std::vector<uint8_t> tight;
        const bool ok = to_nv12(sample, tight);
        sample->Release();
        if (!ok) return false;

        const uint32_t out_w = want_w_ ? want_w_ : w_;
        const uint32_t out_h = want_h_ ? want_h_ : h_;
        if (scaled_ && (w_ != out_w || h_ != out_h)) {
            rescale_nv12(tight, w_, h_, nv12, out_w, out_h);
        } else {
            nv12 = std::move(tight);
        }
        pts_us = int64_t(ts / 10);  // Media Foundation timestamps are 100 ns units; the guest path wants µs
        return true;
    }

    // Looping title/background movies seek back to the first frame. A failed seek ends the session rather than
    // spinning on a stream that will never produce another frame.
    bool rewind() override {
        if (!reader_) return false;
        PROPVARIANT pos;
        PropVariantInit(&pos);
        pos.vt = VT_I8;
        pos.hVal.QuadPart = 0;
        // REFPROPVARIANT is a reference in the MinGW header and a pointer in the SDK one, so pass a dereferenced
        // value: both bind to it.
        const PROPVARIANT& ref = pos;
        HRESULT hr = reader_->SetCurrentPosition(GUID_NULL, ref);
        PropVariantClear(&pos);
        if (FAILED(hr)) return false;
        hr = reader_->Flush(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
        return SUCCEEDED(hr);
    }

    void stop() override {
        stopped_.store(true, std::memory_order_relaxed);
        if (reader_) {
            reader_->Release();
            reader_ = nullptr;
        }
    }

    uint32_t width() const override { return want_w_ ? want_w_ : w_; }
    uint32_t height() const override { return want_h_ ? want_h_ : h_; }

  private:
    // Copy one decoded NV12 sample into a tightly packed buffer (w*h luma + w*h/2 chroma). The locked buffer's
    // stride is derived from its length, because the video processor pads rows to its own alignment.
    bool to_nv12(IMFSample* sample, std::vector<uint8_t>& out) {
        IMFMediaBuffer* buffer = nullptr;
        if (FAILED(sample->ConvertToContiguousBuffer(&buffer)) || !buffer) return false;
        BYTE* data = nullptr;
        DWORD length = 0;
        if (FAILED(buffer->Lock(&data, nullptr, &length)) || !data || length == 0) {
            buffer->Release();
            return false;
        }
        const uint32_t w = w_, h = h_;
        const size_t tight = size_t(w) * h * 3 / 2;
        if (length < tight) {  // smaller than the frame it claims to be: nothing safe to copy
            buffer->Unlock();
            buffer->Release();
            return false;
        }
        const uint32_t stride = uint32_t(length / (size_t(h) * 3 / 2));
        if (stride == w || length == tight) {
            out.assign(data, data + tight);
        } else {
            out.resize(tight);
            for (uint32_t y = 0; y < h; y++)
                std::memcpy(out.data() + size_t(y) * w, data + size_t(y) * stride, w);
            for (uint32_t y = 0; y < h / 2; y++)
                std::memcpy(out.data() + size_t(w) * h + size_t(y) * w, data + size_t(y + h) * stride, w);
        }
        buffer->Unlock();
        buffer->Release();
        return true;
    }

    std::string host_;
    uint32_t want_w_ = 0, want_h_ = 0;
    IMFSourceReader* reader_ = nullptr;
    uint32_t w_ = 0, h_ = 0;
    double fps_ = 30.0;
    bool scaled_ = false;
    std::atomic<bool> stopped_{false};
};

// ---- Bundled ffmpeg.exe / ffprobe.exe fallback ----------------------------------------------------------------

bool file_exists(const std::wstring& path) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring find_tool(const char* env_var, const wchar_t* exe_name) {
    if (const char* ov = std::getenv(env_var); ov && *ov) {
        std::wstring w = widen(ov);
        if (file_exists(w)) return w;
    }
    wchar_t self[MAX_PATH * 4]{};
    const DWORD n = GetModuleFileNameW(nullptr, self, DWORD(std::size(self)));
    if (n > 0 && n < std::size(self)) {
        std::wstring dir(self, n);
        const size_t sep = dir.find_last_of(L"\\/");
        if (sep != std::wstring::npos) {
            std::wstring beside = dir.substr(0, sep + 1) + exe_name;
            if (file_exists(beside)) return beside;
        }
    }
    wchar_t found[MAX_PATH * 4]{};
    const DWORD m = SearchPathW(nullptr, exe_name, nullptr, DWORD(std::size(found)), found, nullptr);
    if (m > 0 && m < std::size(found)) return std::wstring(found, m);
    return {};
}

// Standard Windows CommandLineToArgvW quoting for spaces, quotes, and Unicode paths.
std::wstring quote_win_arg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
    std::wstring out;
    out.push_back(L'"');
    for (size_t i = 0; i < arg.size();) {
        size_t backslashes = 0;
        while (i < arg.size() && arg[i] == L'\\') {
            ++backslashes;
            ++i;
        }
        if (i == arg.size()) {
            out.append(backslashes * 2, L'\\');
        } else if (arg[i] == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            ++i;
        } else {
            out.append(backslashes, L'\\');
            out.push_back(arg[i]);
            ++i;
        }
    }
    out.push_back(L'"');
    return out;
}

std::wstring build_cmdline(const std::vector<std::wstring>& args) {
    std::wstring cmd;
    for (size_t i = 0; i < args.size(); i++) {
        if (i) cmd.push_back(L' ');
        cmd += quote_win_arg(args[i]);
    }
    return cmd;
}

// Windows equivalent of Linux PR_SET_PDEATHSIG: any ffmpeg/ffprobe child dies automatically if the game crashes or
// exits via TerminateProcess.
HANDLE child_job() {
    static HANDLE job = []() -> HANDLE {
        HANDLE h = CreateJobObjectW(nullptr, nullptr);
        if (!h) return nullptr;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(h, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
            CloseHandle(h);
            return nullptr;
        }
        return h;
    }();
    return job;
}

HANDLE open_nul_inheritable(DWORD access) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    return CreateFileW(L"NUL", access, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
}

bool create_pipe_pair(HANDLE& read_end, HANDLE& write_end, DWORD buf_size) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    if (!CreatePipe(&read_end, &write_end, &sa, buf_size)) return false;
    // The child must never inherit our read end; otherwise our close would not break its pipe.
    if (!SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0)) {
        CloseHandle(read_end);
        CloseHandle(write_end);
        read_end = write_end = nullptr;
        return false;
    }
    return true;
}

bool spawn_process(const std::wstring& exe, const std::vector<std::wstring>& args, HANDLE h_in, HANDLE h_out,
                   HANDLE h_err, HANDLE& out_proc, HANDLE& out_thread) {
    std::wstring cmdline = build_cmdline(args);
    std::vector<wchar_t> buf(cmdline.begin(), cmdline.end());
    buf.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = h_in;
    si.hStdOutput = h_out;
    si.hStdError = h_err;
    PROCESS_INFORMATION pi{};
    const DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED;
    if (!CreateProcessW(exe.c_str(), buf.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si, &pi))
        return false;
    if (HANDLE job = child_job()) AssignProcessToJobObject(job, pi.hProcess);
    out_proc = pi.hProcess;
    out_thread = pi.hThread;
    return true;
}

bool run_capture(const std::wstring& exe, const std::vector<std::wstring>& args, bool capture_stderr,
                 std::string& out, size_t max_bytes, DWORD timeout_ms) {
    HANDLE pipe_r = nullptr, pipe_w = nullptr;
    if (!create_pipe_pair(pipe_r, pipe_w, 16384)) return false;
    HANDLE nul_in = open_nul_inheritable(GENERIC_READ);
    HANDLE nul_other = open_nul_inheritable(GENERIC_WRITE);
    if (nul_in == INVALID_HANDLE_VALUE || nul_other == INVALID_HANDLE_VALUE) {
        if (nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
        if (nul_other != INVALID_HANDLE_VALUE) CloseHandle(nul_other);
        CloseHandle(pipe_r);
        CloseHandle(pipe_w);
        return false;
    }
    HANDLE proc = nullptr, thread = nullptr;
    const bool ok = spawn_process(exe, args, nul_in, capture_stderr ? nul_other : pipe_w,
                                  capture_stderr ? pipe_w : nul_other, proc, thread);
    CloseHandle(nul_in);
    CloseHandle(nul_other);
    CloseHandle(pipe_w);
    if (!ok) {
        CloseHandle(pipe_r);
        return false;
    }
    ResumeThread(thread);
    CloseHandle(thread);

    out.clear();
    char chunk[1024];
    DWORD got = 0;
    while (ReadFile(pipe_r, chunk, sizeof(chunk), &got, nullptr) && got > 0) {
        if (out.size() < max_bytes) {
            const size_t take = std::min(size_t(got), max_bytes - out.size());
            out.append(chunk, take);
        }
    }
    CloseHandle(pipe_r);
    if (WaitForSingleObject(proc, timeout_ms) == WAIT_TIMEOUT) TerminateProcess(proc, 1);
    CloseHandle(proc);
    return !out.empty();
}

bool parse_ffmpeg_banner_info(const std::string& text, uint32_t& w, uint32_t& h, double& fps) {
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        const std::string_view line(text.data() + pos, end - pos);
        pos = end + 1;
        const size_t v = line.find("Video:");
        if (v == std::string_view::npos) continue;
        const std::string_view rest = line.substr(v + 6);
        uint32_t pw = 0, ph = 0;
        for (size_t i = 1; i + 1 < rest.size(); i++) {
            if (rest[i] != 'x') continue;
            if (!std::isdigit(static_cast<unsigned char>(rest[i - 1])) ||
                !std::isdigit(static_cast<unsigned char>(rest[i + 1])))
                continue;
            size_t a = i;
            while (a > 0 && std::isdigit(static_cast<unsigned char>(rest[a - 1]))) --a;
            if (a > 0 && (std::isalnum(static_cast<unsigned char>(rest[a - 1])) || rest[a - 1] == '_')) continue;
            size_t b = i + 1;
            while (b < rest.size() && std::isdigit(static_cast<unsigned char>(rest[b]))) ++b;
            if (b < rest.size() && (std::isalnum(static_cast<unsigned char>(rest[b])) || rest[b] == '_')) continue;
            unsigned tw = 0, th = 0;
            const auto r1 = std::from_chars(rest.data() + a, rest.data() + i, tw);
            const auto r2 = std::from_chars(rest.data() + i + 1, rest.data() + b, th);
            if (r1.ec == std::errc{} && r2.ec == std::errc{} && tw >= 16 && th >= 16 && tw <= 16384 && th <= 16384) {
                pw = tw;
                ph = th;
                break;
            }
        }
        if (!pw || !ph) continue;
        double rate = 30.0;
        if (const size_t fp = rest.find(" fps"); fp != std::string_view::npos && fp > 0) {
            size_t s = fp;
            while (s > 0 && (std::isdigit(static_cast<unsigned char>(rest[s - 1])) || rest[s - 1] == '.')) --s;
            if (s < fp) {
                std::string num_s(rest.substr(s, fp - s));
                const double parsed = std::strtod(num_s.c_str(), nullptr);
                if (parsed > 1.0 && parsed <= 240.0) rate = parsed;
            }
        }
        w = pw;
        h = ph;
        fps = rate;
        return true;
    }
    return false;
}

bool ffmpeg_probe(const std::string& host_path, uint32_t& w, uint32_t& h, double& fps) {
    const std::wstring ffmpeg = find_tool("NX_FFMPEG", L"ffmpeg.exe");
    if (ffmpeg.empty()) return false;
    const std::wstring wpath = widen(host_path);

    const std::wstring ffprobe = find_tool("NX_FFPROBE", L"ffprobe.exe");
    if (!ffprobe.empty()) {
        std::string out;
        const std::vector<std::wstring> args = {
            ffprobe, L"-v", L"error", L"-select_streams", L"v:0", L"-show_entries",
            L"stream=width,height,avg_frame_rate", L"-of", L"csv=p=0", wpath,
        };
        if (run_capture(ffprobe, args, /*capture_stderr=*/false, out, 512, 5000)) {
            unsigned pw = 0, ph = 0, num = 0, den = 1;
            if (std::sscanf(out.c_str(), "%u,%u,%u/%u", &pw, &ph, &num, &den) >= 2 && pw && ph) {
                w = pw;
                h = ph;
                fps = (num && den) ? double(num) / double(den) : 30.0;
                return true;
            }
        }
    }

    // Fallback when ffmpeg.exe is available on PATH without ffprobe.exe.
    std::string err;
    const std::vector<std::wstring> args = {ffmpeg, L"-nostdin", L"-hide_banner", L"-i", wpath};
    if (run_capture(ffmpeg, args, /*capture_stderr=*/true, err, 8192, 5000))
        return parse_ffmpeg_banner_info(err, w, h, fps);
    return false;
}

template <typename T>
bool parse_int(std::string_view text, T& out) {
    if (text.empty()) return false;
    const char* first = text.data();
    const char* last = first + text.size();
    const auto r = std::from_chars(first, last, out, 10);
    return r.ec == std::errc{} && r.ptr == last;
}

bool pts_to_microseconds(int64_t pts, uint64_t num, uint64_t den, int64_t& out) {
    if (!num || !den) return false;
#if defined(__SIZEOF_INT128__)
    using Wide = unsigned __int128;
    constexpr Wide wide_max = ~Wide(0);
    const bool negative = pts < 0;
    const uint64_t mag = negative ? uint64_t(-(pts + 1)) + 1 : uint64_t(pts);
    Wide prod = Wide(mag) * Wide(num);
    if (prod > wide_max / 1000000u) return false;
    prod *= 1000000u;
    Wide q = prod / den;
    const Wide rem = prod % den;
    if (rem * 2 >= den) ++q;
    const Wide max_pos = uint64_t(std::numeric_limits<int64_t>::max());
    const Wide limit = max_pos + (negative ? 1 : 0);
    if (q > limit) return false;
    if (negative && q == max_pos + 1)
        out = std::numeric_limits<int64_t>::min();
    else
        out = negative ? -int64_t(q) : int64_t(q);
    return true;
#else
    const double us = double(pts) * (double(num) * 1e6 / double(den));
    if (us < double(std::numeric_limits<int64_t>::min()) || us >= double(std::numeric_limits<int64_t>::max()))
        return false;
    out = int64_t(us >= 0.0 ? us + 0.5 : us - 0.5);
    return true;
#endif
}

class FfmpegStream final : public Stream {
  public:
    FfmpegStream(std::string host_path, uint32_t want_w, uint32_t want_h, uint32_t src_w, uint32_t src_h)
        : host_(std::move(host_path)),
          out_w_(want_w ? want_w : src_w),
          out_h_(want_h ? want_h : src_h),
          frame_bytes_(size_t(out_w_) * out_h_ * 3 / 2) {}

    ~FfmpegStream() override {
        stop();
        cleanup();
    }

    bool next(std::vector<uint8_t>& nv12, int64_t& pts_us) override {
        if (stopped_.load(std::memory_order_relaxed)) return false;
        if (!started_) {
            if (!spawn()) return false;
            started_ = true;
        }
        if (!stdout_r_ || !frame_bytes_) return false;
        nv12.resize(frame_bytes_);
        size_t got = 0;
        while (got < frame_bytes_) {
            const DWORD want = DWORD(std::min<size_t>(frame_bytes_ - got, 65536));
            DWORD n = 0;
            if (!ReadFile(stdout_r_, nv12.data() + got, want, &n, nullptr) || n == 0) return false;
            got += size_t(n);
        }
        std::unique_lock lk(ts_m_);
        ts_cv_.wait(lk, [&] { return !timestamps_.empty() || ts_eof_ || ts_err_ || stopped_.load(); });
        if (timestamps_.empty()) return false;
        pts_us = timestamps_.front();
        timestamps_.pop_front();
        lk.unlock();
        ts_cv_.notify_one();
        return true;
    }

    bool rewind() override {
        if (stopped_.load(std::memory_order_relaxed)) return false;
        cleanup();
        {
            std::lock_guard lk(ts_m_);
            timestamps_.clear();
            ts_eof_ = false;
            ts_err_ = false;
            expected_ = 0;
        }
        started_ = spawn();
        return started_;
    }

    void stop() override {
        {
            std::lock_guard lk(proc_m_);
            stopped_.store(true, std::memory_order_relaxed);
            if (proc_) TerminateProcess(proc_, 1);
        }
        ts_cv_.notify_all();
    }

    uint32_t width() const override { return out_w_; }
    uint32_t height() const override { return out_h_; }

  private:
    static constexpr size_t kMaxTimestamps = 64;
    static constexpr size_t kMaxLine = 4096;

    bool parse_nxpts(std::string_view line, int64_t& pts_us) {
        if (line.size() < 6 || line.substr(0, 6) != "NXPTS ") return false;
        line.remove_prefix(6);
        std::array<std::string_view, 4> fields{};
        for (size_t i = 0; i < fields.size(); i++) {
            const size_t pos = line.find(' ');
            if (i + 1 == fields.size()) {
                if (pos != std::string_view::npos) return false;
                fields[i] = line;
            } else {
                if (pos == std::string_view::npos) return false;
                fields[i] = line.substr(0, pos);
                line.remove_prefix(pos + 1);
            }
        }
        uint64_t ordinal = 0, num = 0, den = 0, size = 0;
        int64_t pts = 0;
        const size_t slash = fields[2].find('/');
        if (slash == std::string_view::npos || fields[2].find('/', slash + 1) != std::string_view::npos ||
            !parse_int(fields[0], ordinal) || !parse_int(fields[1], pts) ||
            !parse_int(fields[2].substr(0, slash), num) || !parse_int(fields[2].substr(slash + 1), den) ||
            !parse_int(fields[3], size) || size != frame_bytes_ || ordinal != expected_ ||
            !pts_to_microseconds(pts, num, den, pts_us))
            return false;
        ++expected_;
        return true;
    }

    void read_stderr(HANDLE pipe) {
        std::string line;
        bool discarding = false;
        char buf[4096];
        DWORD got = 0;
        bool err = false;
        while (!err && ReadFile(pipe, buf, sizeof(buf), &got, nullptr) && got > 0) {
            for (DWORD i = 0; i < got; i++) {
                const char ch = buf[i];
                if (ch == '\r') continue;
                if (ch == '\n') {
                    if (!discarding && line.size() >= 5 && line.compare(0, 5, "NXPTS") == 0) {
                        int64_t us = 0;
                        if (!parse_nxpts(line, us)) {
                            err = true;
                            break;
                        }
                        std::unique_lock lk(ts_m_);
                        ts_cv_.wait(lk, [&] { return timestamps_.size() < kMaxTimestamps || stopped_.load(); });
                        if (stopped_.load()) {
                            err = true;
                            break;
                        }
                        timestamps_.push_back(us);
                        lk.unlock();
                        ts_cv_.notify_one();
                    }
                    line.clear();
                    discarding = false;
                } else if (!discarding) {
                    if (line.size() == kMaxLine) {
                        if (line.size() >= 5 && line.compare(0, 5, "NXPTS") == 0) {
                            err = true;
                            break;
                        }
                        line.clear();
                        discarding = true;
                    } else {
                        line.push_back(ch);
                    }
                }
            }
        }
        {
            std::lock_guard lk(ts_m_);
            if (err) ts_err_ = true;
            ts_eof_ = true;
        }
        ts_cv_.notify_all();
    }

    bool spawn() {
        if (!out_w_ || !out_h_ || !frame_bytes_) return false;
        const std::wstring exe = find_tool("NX_FFMPEG", L"ffmpeg.exe");
        if (exe.empty()) return false;

        HANDLE out_r = nullptr, out_w = nullptr, err_r = nullptr, err_w = nullptr;
        if (!create_pipe_pair(out_r, out_w, 1 << 20)) return false;
        if (!create_pipe_pair(err_r, err_w, 65536)) {
            CloseHandle(out_r);
            CloseHandle(out_w);
            return false;
        }
        HANDLE nul_in = open_nul_inheritable(GENERIC_READ);
        if (nul_in == INVALID_HANDLE_VALUE) {
            CloseHandle(out_r);
            CloseHandle(out_w);
            CloseHandle(err_r);
            CloseHandle(err_w);
            return false;
        }

        const std::wstring scale = L"scale=" + std::to_wstring(out_w_) + L":" + std::to_wstring(out_h_);
        const std::vector<std::wstring> args = {
            exe,
            L"-nostdin",
            L"-nostats",
            L"-copyts",
            L"-loglevel",
            L"error",
            L"-i",
            widen(host_),
            L"-map",
            L"0:v:0",
            L"-vf",
            scale,
            L"-pix_fmt",
            L"nv12",
            L"-fps_mode",
            L"passthrough",
            L"-enc_time_base",
            L"-1",
            L"-stats_mux_pre",
            L"pipe:2",
            L"-stats_mux_pre_fmt",
            L"NXPTS {n} {pts} {tb} {size}",
            L"-f",
            L"rawvideo",
            L"-",
        };

        HANDLE proc = nullptr, thread = nullptr;
        const bool ok = spawn_process(exe, args, nul_in, out_w, err_w, proc, thread);
        CloseHandle(nul_in);
        CloseHandle(out_w);
        CloseHandle(err_w);
        if (!ok) {
            CloseHandle(out_r);
            CloseHandle(err_r);
            return false;
        }

        {
            std::lock_guard lk(proc_m_);
            if (stopped_.load(std::memory_order_relaxed)) {
                TerminateProcess(proc, 1);
                CloseHandle(thread);
                CloseHandle(proc);
                CloseHandle(out_r);
                CloseHandle(err_r);
                return false;
            }
            proc_ = proc;
        }
        stdout_r_ = out_r;
        stderr_r_ = err_r;
        ResumeThread(thread);
        CloseHandle(thread);
        stderr_thread_ = std::thread(&FfmpegStream::read_stderr, this, stderr_r_);
        nx::log("movie(win): ffmpeg fallback opened %s at %ux%u (%s)", host_.c_str(), out_w_, out_h_,
                narrow(exe).c_str());
        return true;
    }

    void cleanup() {
        HANDLE proc = nullptr;
        {
            std::lock_guard lk(proc_m_);
            proc = proc_;
            if (proc) TerminateProcess(proc, 1);
        }
        ts_cv_.notify_all();
        if (stderr_thread_.joinable()) stderr_thread_.join();
        if (stdout_r_) {
            CloseHandle(stdout_r_);
            stdout_r_ = nullptr;
        }
        if (stderr_r_) {
            CloseHandle(stderr_r_);
            stderr_r_ = nullptr;
        }
        if (proc) {
            WaitForSingleObject(proc, 2000);
            std::lock_guard lk(proc_m_);
            CloseHandle(proc);
            proc_ = nullptr;
        }
    }

    std::string host_;
    uint32_t out_w_ = 0, out_h_ = 0;
    size_t frame_bytes_ = 0;
    bool started_ = false;
    std::atomic<bool> stopped_{false};
    std::mutex proc_m_;
    HANDLE proc_ = nullptr;
    HANDLE stdout_r_ = nullptr;
    HANDLE stderr_r_ = nullptr;
    std::thread stderr_thread_;
    std::mutex ts_m_;
    std::condition_variable ts_cv_;
    std::deque<int64_t> timestamps_;
    uint64_t expected_ = 0;
    bool ts_eof_ = false;
    bool ts_err_ = false;
};

struct ProbeCache {
    uint32_t w = 0, h = 0;
    bool use_ffmpeg = false;
};
std::mutex g_probe_m;
std::map<std::string, ProbeCache> g_probed;

void remember_probe(const std::string& host_path, uint32_t w, uint32_t h, bool use_ffmpeg) {
    std::lock_guard lk(g_probe_m);
    if (g_probed.size() >= 32) g_probed.erase(g_probed.begin());
    g_probed[host_path] = ProbeCache{w, h, use_ffmpeg};
}

}  // namespace

bool probe(const std::string& host_path, uint32_t& w, uint32_t& h, double& fps) {
    const Backend mode = backend_mode();
    const bool have_ffmpeg = mode != Backend::kMfOnly && !find_tool("NX_FFMPEG", L"ffmpeg.exe").empty();
    HRESULT mf_hr = S_OK;

    if (mode != Backend::kFfmpegOnly) {
        IMFSourceReader* reader = open_reader(host_path, 0, 0, &mf_hr, /*log_failure=*/!have_ffmpeg);
        if (reader) {
            const bool ok = reader_format(reader, w, h, fps);
            if (ok) fps = measure_rate(reader, fps);
            reader->Release();
            if (ok) {
                remember_probe(host_path, w, h, false);
                return true;
            }
        }
    }

    if (mode != Backend::kMfOnly && ffmpeg_probe(host_path, w, h, fps)) {
        static bool logged_fallback = false;
        if (!logged_fallback) {
            if (mode == Backend::kFfmpegOnly)
                nx::log("movie(win): using ffmpeg backend (NX_MOVIE_WIN_BACKEND=ffmpeg)");
            else
                nx::log("movie(win): Media Foundation VP9 decoder unavailable (0x%08lx); using bundled ffmpeg.exe "
                        "fallback", (unsigned long)mf_hr);
            logged_fallback = true;
        }
        remember_probe(host_path, w, h, true);
        return true;
    }

    return false;
}

std::unique_ptr<Stream> open(const std::string& host_path, uint32_t want_w, uint32_t want_h) {
    ProbeCache cached{};
    bool have_cache = false;
    {
        std::lock_guard lk(g_probe_m);
        if (auto it = g_probed.find(host_path); it != g_probed.end()) {
            cached = it->second;
            have_cache = true;
        }
    }
    const Backend mode = backend_mode();
    if (mode == Backend::kFfmpegOnly || (have_cache && cached.use_ffmpeg)) {
        uint32_t src_w = cached.w, src_h = cached.h;
        if (!want_w || !want_h) {
            if (!src_w || !src_h) {
                double fps = 30.0;
                ffmpeg_probe(host_path, src_w, src_h, fps);
            }
        }
        return std::make_unique<FfmpegStream>(host_path, want_w, want_h, src_w, src_h);
    }
    return std::make_unique<MfStream>(host_path, want_w, want_h);
}

}  // namespace nx::movie_win
