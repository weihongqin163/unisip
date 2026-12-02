// unisip - headless pjmedia video device factory (see null_vid_dev.hpp).
#include <cmath>
#include <algorithm>

#include "unisip/media/null_vid_dev.hpp"

#include <pj/assert.h>
#include <pj/log.h>
#include <pj/os.h>
#include <pj/pool.h>
#include <pjmedia-videodev/videodev.h>
#include <pjmedia-videodev/errno.h>
#include <pjmedia/errno.h>

#include <cstring>

namespace unisip {

const char* const kNullVidDriverName = "UnisipNullDev";
const char* const kNullVidCamName = "unisip-cam";
const char* const kNullVidSinkName = "unisip-sink";

#define THIS_FILE "null_vid_dev.cpp"

namespace {

// Local (factory-relative) device indices. Index 0 must be the capture device
// so pjsua's "default capture device" resolves to ours.
enum {
    DEV_CAM = 0,
    DEV_SINK = 1,
    DEV_COUNT = 2
};

struct NullFactory {
    pjmedia_vid_dev_factory base;
    pj_pool_t* pool;
    pj_pool_factory* pf;
    NullVidDevHost* host;
};

struct NullStream {
    pjmedia_vid_dev_stream base;
    pjmedia_vid_dev_param param;
    pj_pool_t* pool;
    NullVidDevHost* host;
    pjmedia_vid_dev_cb cb;
    void* user_data;

    // Exact number of bytes the video conference bridge expects per frame.
    // Any other size makes vid_conf drop the frame (architecture.md §4.2).
    pj_size_t frame_size;

    // One-shot flag: the first delivered frame is always logged, because the
    // port opens with a placeholder geometry that may happen to match the
    // decoded size, in which case the "changed" log below never fires.
    pj_bool_t logged_first;
};

pj_size_t i420_size(const pjmedia_format* fmt) {
    const pjmedia_video_format_detail* vfd =
        pjmedia_format_get_video_format_detail(fmt, PJ_TRUE);
    return static_cast<pj_size_t>(vfd->size.w) * vfd->size.h * 3 / 2;
}

// ---- factory ops ----------------------------------------------------------

pj_status_t factory_init(pjmedia_vid_dev_factory* f) {
    reinterpret_cast<NullFactory*>(f)->host = &NullVidDevHost::instance();
    return PJ_SUCCESS;
}

pj_status_t factory_destroy(pjmedia_vid_dev_factory* f) {
    NullFactory* nf = reinterpret_cast<NullFactory*>(f);
    if (nf->pool) {
        pj_pool_release(nf->pool);
        nf->pool = nullptr;
    }
    return PJ_SUCCESS;
}

pj_status_t factory_refresh(pjmedia_vid_dev_factory* f) {
    PJ_UNUSED_ARG(f);
    return PJ_SUCCESS;
}

unsigned factory_get_dev_count(pjmedia_vid_dev_factory* f) {
    PJ_UNUSED_ARG(f);
    return DEV_COUNT;
}

pj_status_t factory_get_dev_info(pjmedia_vid_dev_factory* f, unsigned index,
                                 pjmedia_vid_dev_info* info) {
    NullFactory* nf = reinterpret_cast<NullFactory*>(f);
    const VideoConfig& vc = nf->host->videoConfig();

    pj_bzero(info, sizeof(*info));
    info->id = static_cast<pjmedia_vid_dev_index>(index);
    pj_ansi_strxcpy(info->driver, kNullVidDriverName, sizeof(info->driver));

    if (index == DEV_CAM) {
        pj_ansi_strxcpy(info->name, kNullVidCamName, sizeof(info->name));
        info->dir = PJMEDIA_DIR_CAPTURE;
    } else {
        pj_ansi_strxcpy(info->name, kNullVidSinkName, sizeof(info->name));
        info->dir = PJMEDIA_DIR_RENDER;
    }

    // Passive device: pjmedia_vid_port drives us from its own clock, so we
    // never need a pacing thread of our own.
    info->has_callback = PJ_FALSE;
    info->caps = PJMEDIA_VID_DEV_CAP_FORMAT;

    pjmedia_format_init_video(&info->fmt[0], PJMEDIA_FORMAT_I420, vc.width,
                              vc.height, vc.fps_num, vc.fps_denum);
    info->fmt_cnt = 1;
    return PJ_SUCCESS;
}

pj_status_t factory_default_param(pj_pool_t* pool, pjmedia_vid_dev_factory* f,
                                  unsigned index,
                                  pjmedia_vid_dev_param* param) {
    NullFactory* nf = reinterpret_cast<NullFactory*>(f);
    const VideoConfig& vc = nf->host->videoConfig();
    PJ_UNUSED_ARG(pool);

    pj_bzero(param, sizeof(*param));
    if (index == DEV_CAM) {
        param->dir = PJMEDIA_DIR_CAPTURE;
        param->cap_id = static_cast<pjmedia_vid_dev_index>(index);
        param->rend_id = PJMEDIA_VID_INVALID_DEV;
    } else {
        param->dir = PJMEDIA_DIR_RENDER;
        param->cap_id = PJMEDIA_VID_INVALID_DEV;
        param->rend_id = static_cast<pjmedia_vid_dev_index>(index);
    }

    param->clock_rate = 90000;
    param->flags = PJMEDIA_VID_DEV_CAP_FORMAT;
    pjmedia_format_init_video(&param->fmt, PJMEDIA_FORMAT_I420, vc.width,
                              vc.height, vc.fps_num, vc.fps_denum);
    return PJ_SUCCESS;
}

// ---- stream ops -----------------------------------------------------------

pj_status_t stream_get_param(pjmedia_vid_dev_stream* strm,
                             pjmedia_vid_dev_param* param) {
    *param = reinterpret_cast<NullStream*>(strm)->param;
    return PJ_SUCCESS;
}

pj_status_t stream_get_cap(pjmedia_vid_dev_stream* strm,
                           pjmedia_vid_dev_cap cap, void* value) {
    NullStream* st = reinterpret_cast<NullStream*>(strm);
    if (cap == PJMEDIA_VID_DEV_CAP_FORMAT) {
        *static_cast<pjmedia_format*>(value) = st->param.fmt;
        return PJ_SUCCESS;
    }
    return PJMEDIA_EVID_INVCAP;
}

pj_status_t stream_set_cap(pjmedia_vid_dev_stream* strm,
                           pjmedia_vid_dev_cap cap, const void* value) {
    NullStream* st = reinterpret_cast<NullStream*>(strm);
    if (cap == PJMEDIA_VID_DEV_CAP_FORMAT) {
        st->param.fmt = *static_cast<const pjmedia_format*>(value);
        st->frame_size = i420_size(&st->param.fmt);
        return PJ_SUCCESS;
    }
    return PJMEDIA_EVID_INVCAP;
}

pj_status_t stream_start(pjmedia_vid_dev_stream* strm) {
    PJ_UNUSED_ARG(strm);
    return PJ_SUCCESS;
}

pj_status_t stream_get_frame(pjmedia_vid_dev_stream* strm,
                             pjmedia_frame* frame) {
    NullStream* st = reinterpret_cast<NullStream*>(strm);

    // The bridge preallocates exactly get_frm_size bytes and treats any other
    // size as "no frame produced". Always hand out a complete frame.
    const pj_size_t want = st->frame_size;
    if (frame->buf == nullptr || frame->size < want) {
        frame->size = 0;
        frame->type = PJMEDIA_FRAME_TYPE_NONE;
        return PJ_SUCCESS;
    }

    if (!st->host->popTxFrame(frame->buf) &&
        !st->host->peekLastTxFrame(frame->buf, want)) {
        // No picture has ever been queued: emit black so the encoder and the
        // far end still see a valid, moving stream.
        pjmedia_video_format_fill_black(&st->param.fmt, frame->buf, want);
    }

    frame->size = want;
    frame->type = PJMEDIA_FRAME_TYPE_VIDEO;
    return PJ_SUCCESS;
}

pj_status_t stream_put_frame(pjmedia_vid_dev_stream* strm,
                             const pjmedia_frame* frame) {
    NullStream* st = reinterpret_cast<NullStream*>(strm);

    // Zero-size frames are keep-alives from the bridge, not pictures.
    if (frame->size == 0) return PJ_SUCCESS;

    // The decoder may learn a new size mid-call; follow it so the stream keeps
    // flowing instead of stalling. pjsua builds the render port from the
    // decoder port's *actual* format (pjsua_vid.c:1220 passes
    // media_port->info.fmt), so whatever the far end sends arrives here at its
    // native resolution -- 1080p included -- regardless of what this device
    // declared at creation time.
    if (!st->logged_first) {
        st->logged_first = PJ_TRUE;
        PJ_LOG(3, (THIS_FILE,
                   "video RX first frame: %u bytes (port declared %u)",
                   static_cast<unsigned>(frame->size),
                   static_cast<unsigned>(st->frame_size)));
    }

    if (frame->size != st->frame_size) {
        // I420 needs w*h*3/2 bytes; recover the geometry for the log so the
        // negotiated resolution is visible without writing the raw stream out
        // (1080p is ~3 MB per frame, 78 MB/s at 25 fps).
        const unsigned long long px =
            static_cast<unsigned long long>(frame->size) * 2ULL / 3ULL;
        static const unsigned common[][2] = {
            {1920, 1080}, {1280, 720}, {960, 540}, {854, 480},
            {640, 480},   {640, 360},  {352, 288}, {320, 240},
        };
        unsigned w = 0, h = 0;
        for (const auto& c : common) {
            if (px == static_cast<unsigned long long>(c[0]) * c[1]) {
                w = c[0];
                h = c[1];
                break;
            }
        }
        PJ_LOG(3, (THIS_FILE,
                   "video RX resolution changed: %u bytes (~%ux%u I420, %u fps nominal)",
                   static_cast<unsigned>(frame->size), w, h,
                   static_cast<unsigned>(st->param.fmt.det.vid.fps.num)));
        st->frame_size = frame->size;
    }

    st->host->pushRxFrame(frame->buf, frame->size);
    return PJ_SUCCESS;
}

pj_status_t stream_stop(pjmedia_vid_dev_stream* strm) {
    PJ_UNUSED_ARG(strm);
    return PJ_SUCCESS;
}

pj_status_t stream_destroy(pjmedia_vid_dev_stream* strm) {
    NullStream* st = reinterpret_cast<NullStream*>(strm);
    if (st->pool) pj_pool_release(st->pool);
    return PJ_SUCCESS;
}

pj_status_t factory_create_stream(pjmedia_vid_dev_factory* f,
                                  pjmedia_vid_dev_param* param,
                                  const pjmedia_vid_dev_cb* cb, void* user_data,
                                  pjmedia_vid_dev_stream** p_strm) {
    NullFactory* nf = reinterpret_cast<NullFactory*>(f);

    pj_pool_t* pool = pj_pool_create(nf->pf, "nullvid%p", 1024, 1024, nullptr);
    if (!pool) return PJ_ENOMEM;

    NullStream* st = PJ_POOL_ZALLOC_T(pool, NullStream);

    // Log the geometry the port was actually created with. For the render side
    // this is the decoder's native format (pjsua_vid.c:1220), i.e. the far end's
    // resolution -- not the size this device advertised in get_info().
    if (param->dir & PJMEDIA_DIR_RENDER) {
        PJ_LOG(3, (THIS_FILE,
                   "video RX port opened at %ux%u I420, %u/%u fps",
                   param->fmt.det.vid.size.w, param->fmt.det.vid.size.h,
                   param->fmt.det.vid.fps.num, param->fmt.det.vid.fps.denum));
    } else if (param->dir & PJMEDIA_DIR_CAPTURE) {
        PJ_LOG(3, (THIS_FILE,
                   "video TX port opened at %ux%u I420, %u/%u fps",
                   param->fmt.det.vid.size.w, param->fmt.det.vid.size.h,
                   param->fmt.det.vid.fps.num, param->fmt.det.vid.fps.denum));
    }
    st->pool = pool;
    st->host = nf->host;
    st->param = *param;
    if (cb) st->cb = *cb;
    st->user_data = user_data;
    st->frame_size = i420_size(&st->param.fmt);

    static pjmedia_vid_dev_stream_op stream_op = {
        &stream_get_param, &stream_get_cap,   &stream_set_cap, &stream_start,
        &stream_get_frame, &stream_put_frame, &stream_stop,    &stream_destroy};
    st->base.op = &stream_op;

    *p_strm = &st->base;
    return PJ_SUCCESS;
}

pjmedia_vid_dev_factory_op g_factory_op = {
    &factory_init,         &factory_destroy,       &factory_get_dev_count,
    &factory_get_dev_info, &factory_default_param, &factory_create_stream,
    &factory_refresh};

}  // namespace

pjmedia_vid_dev_factory* null_vid_factory(pj_pool_factory* pf) {
    pj_pool_t* pool = pj_pool_create(pf, "nullvidfac", 1024, 1024, nullptr);
    if (!pool) return nullptr;

    NullFactory* nf = PJ_POOL_ZALLOC_T(pool, NullFactory);
    nf->pf = pf;
    nf->pool = pool;
    nf->base.op = &g_factory_op;
    return &nf->base;
}

// ---------------------------------------------------------------------------
// NullVidDevHost
// ---------------------------------------------------------------------------

NullVidDevHost& NullVidDevHost::instance() {
    static NullVidDevHost host;
    return host;
}

NullVidDevHost::NullVidDevHost()
    : tx_frames_(0),
      rx_frames_(0),
      tx_starved_(0),
      has_last_(false) {}

void NullVidDevHost::configure(const VideoConfig& cfg) {
    video_ = cfg;
    // 4 frames of latency at most; keep it shallow on purpose.
    tx_queue_.reset(new VideoFrameQueue(cfg.i420_bytes(), 4));
    last_tx_.assign(cfg.i420_bytes(), 0);
    has_last_ = false;
}

void NullVidDevHost::pushTxFrame(const void* i420, std::size_t bytes) {
    const std::size_t want = video_.i420_bytes();
    if (bytes < want) return;  // ignore short/garbage frames
    if (!tx_queue_) return;
    tx_queue_->write(i420);
    tx_frames_.fetch_add(1);
}

bool NullVidDevHost::popTxFrame(void* dst) {
    if (!tx_queue_) return false;
    if (!tx_queue_->read(dst)) return false;

    std::memcpy(last_tx_.data(), dst, video_.i420_bytes());
    has_last_ = true;
    return true;
}

bool NullVidDevHost::peekLastTxFrame(void* dst, std::size_t bytes) {
    const std::size_t want = video_.i420_bytes();
    if (!has_last_ || last_tx_.size() < want) return false;

    std::memcpy(dst, last_tx_.data(), bytes < want ? bytes : want);
    tx_starved_.fetch_add(1);
    return true;
}

void NullVidDevHost::setRxCallback(VideoRxCallback cb) {
    std::lock_guard<std::mutex> lock(rx_mutex_);
    rx_cb_ = std::move(cb);
}

namespace {

// Recover I420 geometry from a byte count. The frame queue carries raw bytes
// only, and the render port can deliver a size we did not anticipate, so the
// shape has to be inferred. Known conferencing sizes cover every case we have
// seen; anything else falls back to the aspect ratio we were configured with.
bool lookup_i420_dims(std::size_t bytes, unsigned fallback_w, unsigned fallback_h,
                      unsigned& w, unsigned& h) {
    static const unsigned known[][2] = {
        {1920, 1080}, {1600, 900}, {1280, 720}, {1024, 576}, {960, 540},
        {854, 480},   {800, 448},  {720, 480},  {640, 360},  {640, 480},
        {480, 270},   {426, 240},  {352, 288},  {320, 240},  {320, 180},
    };
    const std::size_t px = bytes * 2 / 3;
    for (const auto& k : known) {
        if (static_cast<std::size_t>(k[0]) * k[1] == px) {
            w = k[0];
            h = k[1];
            return true;
        }
    }
    if (fallback_w == 0 || fallback_h == 0) return false;
    const double aspect = static_cast<double>(fallback_w) / fallback_h;
    w = static_cast<unsigned>(std::lround(std::sqrt(px * aspect)));
    if (w == 0) return false;
    h = static_cast<unsigned>(px / w);
    return h != 0;
}

// Bilinear I420 downscale. Only ever shrinks (see the cap check in the caller),
// so every source pixel participates and no detail is invented.
void scale_i420_bilinear(const unsigned char* src, int sw, int sh,
                         unsigned char* dst, int dw, int dh) {
    const auto sample = [](const unsigned char* plane, int pw, int ph,
                           float sx, float sy) -> float {
        int x0 = static_cast<int>(sx);
        int y0 = static_cast<int>(sy);
        const float fx = sx - x0;
        const float fy = sy - y0;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        const int x1 = std::min(x0 + 1, pw - 1);
        const int y1 = std::min(y0 + 1, ph - 1);
        const float top = plane[y0 * pw + x0] * (1 - fx) + plane[y0 * pw + x1] * fx;
        const float bot = plane[y1 * pw + x0] * (1 - fx) + plane[y1 * pw + x1] * fx;
        return top * (1 - fy) + bot * fy;
    };

    for (int y = 0; y < dh; ++y) {
        const float sy = (y + 0.5f) * sh / dh - 0.5f;
        for (int x = 0; x < dw; ++x) {
            const float sx = (x + 0.5f) * sw / dw - 0.5f;
            dst[y * dw + x] = static_cast<unsigned char>(
                sample(src, sw, sh, sx, sy) + 0.5f);
        }
    }

    const int scw = sw / 2, sch = sh / 2, dcw = dw / 2, dch = dh / 2;
    const unsigned char* su = src + static_cast<std::size_t>(sw) * sh;
    const unsigned char* sv = su + static_cast<std::size_t>(scw) * sch;
    unsigned char* du = dst + static_cast<std::size_t>(dw) * dh;
    unsigned char* dv = du + static_cast<std::size_t>(dcw) * dch;
    for (int y = 0; y < dch; ++y) {
        const float sy = (y + 0.5f) * sch / dch - 0.5f;
        for (int x = 0; x < dcw; ++x) {
            const float sx = (x + 0.5f) * scw / dcw - 0.5f;
            du[y * dcw + x] = static_cast<unsigned char>(
                sample(su, scw, sch, sx, sy) + 0.5f);
            dv[y * dcw + x] = static_cast<unsigned char>(
                sample(sv, scw, sch, sx, sy) + 0.5f);
        }
    }
}

}  // namespace

void NullVidDevHost::pushRxFrame(const void* src, std::size_t bytes) {
    rx_frames_.fetch_add(1);

    VideoRxCallback cb;
    {
        std::lock_guard<std::mutex> lock(rx_mutex_);
        cb = rx_cb_;
    }
    if (!cb) return;

    // Apply the receive cap: scale down anything larger than the configured
    // size, pass anything smaller straight through (never upsample -- turning a
    // 360p tile into 1080p would only add interpolated pixels and 78 MB/s of
    // writes).
    const unsigned cap_w = video_.rx_width;
    const unsigned cap_h = video_.rx_height;
    unsigned w = 0, h = 0;
    if (cap_w == 0 || cap_h == 0 ||
        !lookup_i420_dims(bytes, cap_w, cap_h, w, h) || (w <= cap_w && h <= cap_h)) {
        cb(src, bytes);
        return;
    }

    const double scale = std::min(static_cast<double>(cap_w) / w,
                                  static_cast<double>(cap_h) / h);
    unsigned dw = static_cast<unsigned>(w * scale) & ~1u;
    unsigned dh = static_cast<unsigned>(h * scale) & ~1u;
    if (dw < 2 || dh < 2) { cb(src, bytes); return; }

    rx_scaled_.resize(static_cast<std::size_t>(dw) * dh * 3 / 2);
    scale_i420_bilinear(static_cast<const unsigned char*>(src), static_cast<int>(w),
                        static_cast<int>(h), rx_scaled_.data(),
                        static_cast<int>(dw), static_cast<int>(dh));

    if (rx_clamp_src_w_ != w || rx_clamp_src_h_ != h) {
        rx_clamp_src_w_ = w;
        rx_clamp_src_h_ = h;
        PJ_LOG(3, (THIS_FILE,
                   "video RX %ux%u exceeds the %ux%u cap, scaling to %ux%u",
                   w, h, cap_w, cap_h, dw, dh));
    }

    cb(rx_scaled_.data(), rx_scaled_.size());
}

pj_status_t NullVidDevHost::registerFactory(pj_pool_factory* pf) {
    // pjsua's pjsua_vid_subsys_init() will call pjmedia_vid_dev_subsys_init()
    // again later; that function is reference counted, so this early call is
    // safe and lets the factory be registered before pjsua enumerates devices.
    pj_status_t status = pjmedia_vid_dev_subsys_init(pf);
    if (status != PJ_SUCCESS) return status;

    return pjmedia_vid_register_factory(&null_vid_factory, nullptr);
}

}  // namespace unisip