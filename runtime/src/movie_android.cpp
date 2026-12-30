// Android hardware video decode for the cutscene path: the libmediandk half of movie_android.h.
//
// The shape of the job is fixed by movie.cpp: produce NV12 (w*h luma, then w*h/2 interleaved chroma) and hand it
// over one frame at a time. MediaCodec decoders on Android return either semi-planar NV12 (0x15) or planar I420/YV12
// (0x13 on MediaTek / Codec2 software VP9) in ByteBuffer mode, alongside optional MediaImage2 ("image-data") plane
// descriptors and crop/stride padding — movie_android_yuv.h normalizes all of those layouts into tight NV12.
//
// Device behavior can vary:
//   * AMediaExtractor_setDataSource(path) may fail, so the file is opened and handed to setDataSourceFd instead.
//   * Output format changes can alter the padded stride and slice height; honor the current format for each buffer.
#include "movie_android.h"
#include "movie_android_yuv.h"

#include <android/log.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>

#include <nx/runtime.h>

namespace nx::movie_android {
namespace {

// The container's own frame rate, used only for movie.cpp's wall-clock pacing. These movies are 30 fps and most
// webm tracks do not carry a rational rate, so 30 is the honest fallback rather than a divide-by-zero.
double read_fps(AMediaFormat* f) {
    int32_t num = 0;
    if (!AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_FRAME_RATE, &num) || num <= 0) return 30.0;
    return double(num);
}

class MediaCodecStream final : public Stream {
  public:
    MediaCodecStream() = default;
    ~MediaCodecStream() override { close(); }

    bool start(const std::string& host_path, uint32_t want_w, uint32_t want_h) {
        const int fd = ::open(host_path.c_str(), O_RDONLY);
        if (fd < 0) {
            log_line("open failed (errno %d)", errno);
            return false;
        }
        struct stat sb {};
        if (fstat(fd, &sb) != 0 || sb.st_size <= 0) {
            ::close(fd);
            log_line("fstat failed or empty file");
            return false;
        }
        ex_ = AMediaExtractor_new();
        if (!ex_) {
            ::close(fd);
            return false;
        }
        // setDataSourceFd, not setDataSource: the path-based call returns -10002 on this device.
        const media_status_t ext = AMediaExtractor_setDataSourceFd(ex_, fd, 0, off64_t(sb.st_size));
        ::close(fd);  // the extractor dup()s what it needs
        if (ext != AMEDIA_OK) {
            log_line("setDataSourceFd failed (%d)", int(ext));
            return false;
        }

        AMediaFormat* track = nullptr;
        for (size_t i = 0; i < AMediaExtractor_getTrackCount(ex_); i++) {
            AMediaFormat* f = AMediaExtractor_getTrackFormat(ex_, i);
            const char* mime = nullptr;
            if (f) AMediaFormat_getString(f, AMEDIAFORMAT_KEY_MIME, &mime);
            if (mime && std::strncmp(mime, "video/", 6) == 0) {
                const media_status_t sel = AMediaExtractor_selectTrack(ex_, i);
                if (sel == AMEDIA_OK) {
                    track = f;
                    break;
                }
            }
            if (f) AMediaFormat_delete(f);
        }
        if (!track) {
            log_line("no video track");
            return false;
        }
        const char* mime = nullptr;
        AMediaFormat_getString(track, AMEDIAFORMAT_KEY_MIME, &mime);
        int32_t coded_w = 0, coded_h = 0;
        AMediaFormat_getInt32(track, AMEDIAFORMAT_KEY_WIDTH, &coded_w);
        AMediaFormat_getInt32(track, AMEDIAFORMAT_KEY_HEIGHT, &coded_h);
        if (coded_w <= 0 || coded_h <= 0) {
            log_line("track has no usable size (%dx%d)", coded_w, coded_h);
            AMediaFormat_delete(track);
            return false;
        }
        src_w_ = uint32_t(coded_w);
        src_h_ = uint32_t(coded_h);
        out_w_ = want_w ? want_w : src_w_;
        out_h_ = want_h ? want_h : src_h_;
        fps_ = read_fps(track);
        codec_ = AMediaCodec_createDecoderByType(mime);
        if (!codec_) {
            log_line("no decoder for %s", mime ? mime : "?");
            AMediaFormat_delete(track);
            return false;
        }
        // No surface: ByteBuffer output is what gives us CPU-readable NV12 on this device.
        const media_status_t cfg = AMediaCodec_configure(codec_, track, nullptr, nullptr, 0);
        AMediaFormat_delete(track);
        if (cfg != AMEDIA_OK) {
            log_line("configure failed (%d)", int(cfg));
            return false;
        }
        if (AMediaCodec_start(codec_) != AMEDIA_OK) {
            log_line("start failed");
            return false;
        }
        started_ = true;
        log_line("decoding %s: %ux%u -> requested %ux%u @ %.3f fps", host_path.c_str(), src_w_, src_h_, out_w_,
                 out_h_, fps_);
        return true;
    }

    bool next(std::vector<uint8_t>& nv12, int64_t& pts_us) override {
        if (output_eos_) return false;
        for (int guard = 0; guard < 6000; guard++) {
            if (stopped_.load(std::memory_order_relaxed)) return false;
            if (!input_done_) feed_input();
            if (stopped_.load(std::memory_order_relaxed)) return false;
            AMediaCodecBufferInfo info{};
            const ssize_t ob = AMediaCodec_dequeueOutputBuffer(codec_, &info, 5000);
            if (ob == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                refresh_format();
                continue;
            }
            if (ob == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED || ob == AMEDIACODEC_INFO_TRY_AGAIN_LATER) continue;
            if (ob < 0) return false;
            const bool eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
            if (eos) output_eos_ = true;
            if (info.size <= 0) {
                AMediaCodec_releaseOutputBuffer(codec_, size_t(ob), false);
                if (eos) return false;
                continue;
            }
            if (!has_layout_) refresh_format();
            size_t cap = 0;
            uint8_t* buf = AMediaCodec_getOutputBuffer(codec_, size_t(ob), &cap);
            const bool valid_off = buf && info.offset >= 0 && size_t(info.offset) < cap;
            const bool ok = valid_off &&
                            yuv::convert_to_nv12(buf + size_t(info.offset), cap - size_t(info.offset), layout_, out_w_,
                                                 out_h_, nv12);
            pts_us = int64_t(info.presentationTimeUs);
            AMediaCodec_releaseOutputBuffer(codec_, size_t(ob), false);  // no render: this is not a screen
            if (ok) return true;
            if (eos) return false;
            // A frame we cannot lay out is skipped rather than ending playback: the next one may be fine.
        }
        return false;
    }

    bool rewind() override {
        if (!ex_ || !codec_) return false;
        if (AMediaExtractor_seekTo(ex_, 0, AMEDIAEXTRACTOR_SEEK_CLOSEST_SYNC) != AMEDIA_OK) return false;
        AMediaCodec_flush(codec_);
        input_done_ = false;
        output_eos_ = false;
        return true;
    }

    void stop() override {
        stopped_.store(true, std::memory_order_relaxed);
        // Stopping the codec is what wakes a next() blocked in dequeueOutputBuffer. It runs once: Session::stop()
        // calls this and then destroys the stream, so close() must not stop it again.
        if (started_) {
            started_ = false;
            AMediaCodec_stop(codec_);
        }
    }

    uint32_t width() const override { return src_w_; }
    uint32_t height() const override { return src_h_; }

  private:
    void log_line(const char* fmt, ...) __attribute__((format(printf, 2, 3))) {
        char msg[512];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(msg, sizeof msg, fmt, ap);
        va_end(ap);
        nx::log("movie(android): %s", msg);
    }

    void feed_input() {
        const ssize_t ib = AMediaCodec_dequeueInputBuffer(codec_, 5000);
        if (ib < 0) return;
        size_t cap = 0;
        uint8_t* buf = AMediaCodec_getInputBuffer(codec_, size_t(ib), &cap);
        const ssize_t n = AMediaExtractor_readSampleData(ex_, buf, cap);
        const int64_t pts = AMediaExtractor_getSampleTime(ex_);
        if (n < 0) {
            AMediaCodec_queueInputBuffer(codec_, size_t(ib), 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
            input_done_ = true;
            return;
        }
        AMediaCodec_queueInputBuffer(codec_, size_t(ib), 0, size_t(n), uint64_t(pts < 0 ? 0 : pts), 0);
        AMediaExtractor_advance(ex_);
    }

    void refresh_format() {
        AMediaFormat* of = AMediaCodec_getOutputFormat(codec_);
        if (!of) return;
        int32_t cf = -1, w = 0, h = 0, stride = 0, slice = 0;
        AMediaFormat_getInt32(of, AMEDIAFORMAT_KEY_COLOR_FORMAT, &cf);
        AMediaFormat_getInt32(of, AMEDIAFORMAT_KEY_WIDTH, &w);
        AMediaFormat_getInt32(of, AMEDIAFORMAT_KEY_HEIGHT, &h);
        if (!AMediaFormat_getInt32(of, AMEDIAFORMAT_KEY_STRIDE, &stride) || stride <= 0) stride = w;
        if (!AMediaFormat_getInt32(of, AMEDIAFORMAT_KEY_SLICE_HEIGHT, &slice) || slice <= 0) slice = h;

        yuv::FormatInfo fi{};
        fi.width = w > 0 ? uint32_t(w) : src_w_;
        fi.height = h > 0 ? uint32_t(h) : src_h_;
        fi.stride = stride > 0 ? uint32_t(stride) : fi.width;
        fi.slice_height = slice > 0 ? uint32_t(slice) : fi.height;
        fi.color_format = cf >= 0 ? uint32_t(cf) : yuv::kColorYUV420SemiPlanar;

        int32_t cl = 0, ct = 0, cr = 0, cb = 0;
        if (AMediaFormat_getInt32(of, "crop-left", &cl) && AMediaFormat_getInt32(of, "crop-top", &ct) &&
            AMediaFormat_getInt32(of, "crop-right", &cr) && AMediaFormat_getInt32(of, "crop-bottom", &cb)) {
            fi.has_crop = true;
            fi.crop_left = cl;
            fi.crop_top = ct;
            fi.crop_right = cr;
            fi.crop_bottom = cb;
        }
        void* img = nullptr;
        size_t img_size = 0;
        if (AMediaFormat_getBuffer(of, "image-data", &img, &img_size) && img && img_size > 0) {
            fi.image_data = img;
            fi.image_data_size = img_size;
        }

        layout_ = yuv::resolve_layout(fi);
        has_layout_ = layout_.width > 0 && layout_.height > 0;
        AMediaFormat_delete(of);

        stride_ = fi.stride;
        slice_ = fi.slice_height;
        if (layout_.width > 0 && layout_.height > 0) {
            src_w_ = layout_.width;
            src_h_ = layout_.height;
        }
        if (!layout_.known_color)
            log_line("warning: unknown color format 0x%x; falling back to semi-planar NV12", unsigned(cf));
        log_line("output %ux%u stride %u slice %u (color 0x%x, %s)", src_w_, src_h_, stride_, slice_, unsigned(cf),
                 layout_.kind);
    }

    void close() {
        stopped_.store(true, std::memory_order_relaxed);
        if (codec_) {
            if (started_) AMediaCodec_stop(codec_);
            AMediaCodec_delete(codec_);
            codec_ = nullptr;
        }
        if (ex_) {
            AMediaExtractor_delete(ex_);
            ex_ = nullptr;
        }
    }

    AMediaExtractor* ex_ = nullptr;
    AMediaCodec* codec_ = nullptr;
    bool started_ = false;
    bool input_done_ = false;
    bool output_eos_ = false;
    bool has_layout_ = false;
    uint32_t src_w_ = 0, src_h_ = 0, out_w_ = 0, out_h_ = 0;
    uint32_t stride_ = 0, slice_ = 0;
    yuv::Layout layout_{};
    double fps_ = 30.0;
    std::atomic<bool> stopped_{false};
};

}  // namespace

bool probe(const std::string& host_path, uint32_t& w, uint32_t& h, double& fps) {
    const int fd = ::open(host_path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    struct stat sb {};
    if (fstat(fd, &sb) != 0 || sb.st_size <= 0) {
        ::close(fd);
        return false;
    }
    AMediaExtractor* ex = AMediaExtractor_new();
    if (!ex) {
        ::close(fd);
        return false;
    }
    const media_status_t st = AMediaExtractor_setDataSourceFd(ex, fd, 0, off64_t(sb.st_size));
    ::close(fd);
    if (st != AMEDIA_OK) {
        AMediaExtractor_delete(ex);
        return false;
    }
    bool ok = false;
    for (size_t i = 0; i < AMediaExtractor_getTrackCount(ex); i++) {
        AMediaFormat* f = AMediaExtractor_getTrackFormat(ex, i);
        if (!f) continue;
        const char* mime = nullptr;
        AMediaFormat_getString(f, AMEDIAFORMAT_KEY_MIME, &mime);
        int32_t tw = 0, th = 0;
        AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_WIDTH, &tw);
        AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_HEIGHT, &th);
        if (mime && std::strncmp(mime, "video/", 6) == 0 && tw > 0 && th > 0) {
            w = uint32_t(tw);
            h = uint32_t(th);
            fps = read_fps(f);
            ok = true;
            AMediaFormat_delete(f);
            break;
        }
        AMediaFormat_delete(f);
    }
    AMediaExtractor_delete(ex);
    return ok;
}

std::unique_ptr<Stream> open(const std::string& host_path, uint32_t want_w, uint32_t want_h) {
    auto s = std::make_unique<MediaCodecStream>();
    if (!s->start(host_path, want_w, want_h)) return nullptr;
    return s;
}

}  // namespace nx::movie_android
