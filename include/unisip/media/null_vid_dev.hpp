// unisip - custom pjmedia video device factory for headless operation.
//
// Why this is mandatory (verified in pjsua_vid.c, docs/architecture.md §4.4):
// as soon as SDP negotiates PJMEDIA_DIR_DECODING, pjsua unconditionally calls
// create_vid_win(), which really opens a PJMEDIA_DIR_RENDER device. The
// account's autoShowIncoming only hides the window, it does not skip creation.
// On a Linux server with no display that fails and RX video is silently lost.
//
// This factory provides two devices:
//
//   unisip-cam    CAPTURE  application -> meeting (raw I420 pulled by the
//                          video conference bridge at 1/fps)
//   unisip-sink   RENDER   meeting -> application (frames pushed in and
//                          forwarded to a sink callback)
//
// has_callback is PJ_FALSE for both, so pjmedia_vid_port treats them as
// "passive" and drives get_frame()/put_frame() from its own clock. That is
// exactly what we want: we never have to run a pacing thread ourselves.
#ifndef UNISIP_NULL_VID_DEV_HPP
#define UNISIP_NULL_VID_DEV_HPP

#include <pj/pool.h>
#include <pjmedia-videodev/videodev_imp.h>
#include <pjmedia/format.h>
#include <pjmedia/types.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "unisip/config.hpp"
#include "unisip/core/ring_buffer.hpp"

namespace unisip {

// Names as reported by pjmedia_vid_dev_lookup(); keep in sync with
// null_vid_dev.cpp.
extern const char* const kNullVidDriverName;
extern const char* const kNullVidCamName;
extern const char* const kNullVidSinkName;

// Called from the media thread for every frame coming from the meeting
// (uncompressed I420, exactly video.i420_bytes() long).
using VideoRxCallback =
    std::function<void(const void* i420, std::size_t bytes)>;

// ---------------------------------------------------------------------------
// Process-wide glue shared between the factory and its device streams.
// A singleton is required because pjmedia gives the factory no user pointer
// and several streams (RX render + TX capture) must share one application
// facing API.
// ---------------------------------------------------------------------------
class NullVidDevHost {
public:
    static NullVidDevHost& instance();

    // Must be called before the factory is used so the devices advertise the
    // right resolution/framerate.
    void configure(const VideoConfig& cfg);

    // ---- application side -------------------------------------------------

    // Queue one whole I420 frame to be sent into the meeting.
    void pushTxFrame(const void* i420, std::size_t bytes);

    // Install a sink for video frames coming from the meeting.
    void setRxCallback(VideoRxCallback cb);

    // ---- statistics -------------------------------------------------------

    std::uint64_t txFrames() const { return tx_frames_.load(); }
    std::uint64_t rxFrames() const { return rx_frames_.load(); }
    std::uint64_t txStarved() const { return tx_starved_.load(); }

    // ---- used by the device stream implementation -------------------------

    // Copy the next queued TX frame into dst. Returns false when empty.
    bool popTxFrame(void* dst);

    // Copy the most recent TX frame without consuming it, so a slow producer
    // results in a repeated picture instead of a frozen or black stream.
    bool peekLastTxFrame(void* dst, std::size_t bytes);

    // Called from a render stream with a decoded frame from the meeting.
    void pushRxFrame(const void* src, std::size_t bytes);

    const VideoConfig& videoConfig() const { return video_; }

    // Register the factory with the video device subsystem. `pf` must be a
    // live pool factory (pjsua's, or pjmedia's subsystem factory).
    static pj_status_t registerFactory(pj_pool_factory* pf);

private:
    NullVidDevHost();

    VideoConfig video_;
    std::unique_ptr<VideoFrameQueue> tx_queue_;
    // Scratch buffer for RX cap downscaling, reused to avoid a 3 MB allocation
    // per frame.
    std::vector<unsigned char> rx_scaled_;
    unsigned rx_clamp_src_w_ = 0;
    unsigned rx_clamp_src_h_ = 0;
    std::vector<unsigned char> last_tx_;
    bool has_last_;
    std::mutex rx_mutex_;
    VideoRxCallback rx_cb_;
    std::atomic<std::uint64_t> tx_frames_;
    std::atomic<std::uint64_t> rx_frames_;
    std::atomic<std::uint64_t> tx_starved_;
};

// Factory creation entry point matching pjmedia_vid_dev_factory_create_func_ptr.
pjmedia_vid_dev_factory* null_vid_factory(pj_pool_factory* pf);

}  // namespace unisip

#endif  // UNISIP_NULL_VID_DEV_HPP