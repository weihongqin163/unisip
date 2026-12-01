#include "unisip/media/audio_port.hpp"

#include <pjmedia/format.h>

#include <algorithm>
#include <cstring>

namespace unisip {

AudioPort::AudioPort(const AudioConfig& cfg)
    : cfg_(cfg),
      tx_ring_(cfg.frame_bytes() * 8),  // ~160 ms of headroom at 20 ms/frame
      rx_frames_(0),
      tx_frames_(0),
      tx_underruns_(0),
      created_(false) {}

AudioPort::~AudioPort() {
    // pj::AudioMediaPort's destructor unregisters the port from the
    // conference bridge, so there is nothing to do here. Kept explicit to
    // document the intent.
    created_ = false;
}

void AudioPort::create(const std::string& name) {
    if (created_) return;

    pj::MediaFormatAudio fmt;
    fmt.init(PJMEDIA_FORMAT_PCM,
             cfg_.clock_rate,
             cfg_.channel_count,
             static_cast<int>(cfg_.ptime_ms * 1000),
             static_cast<int>(cfg_.bits_per_sample));

    createPort(name, fmt);
    created_ = true;
}

void AudioPort::pushTx(const void* data, std::size_t bytes) {
    if (bytes == 0) return;
    tx_ring_.write(data, bytes);
}

void AudioPort::setRxCallback(RxCallback cb) {
    std::lock_guard<std::mutex> lock(rx_mutex_);
    rx_cb_ = std::move(cb);
}

void AudioPort::onFrameRequested(pj::MediaFrame& frame) {
    // The bridge asks for exactly cfg_.frame_bytes() bytes. pjsua2's internal
    // get_frame() copies min(frame_.buf.size(), frame_.size) bytes, so the
    // vector must be resized to the requested capacity before filling it.
    const std::size_t want =
        frame.size ? frame.size : static_cast<std::size_t>(cfg_.frame_bytes());

    frame.buf.resize(want);
    const std::size_t got = tx_ring_.read(frame.buf.data(), want);
    if (got < want) {
        // read() already zero-filled the remainder (silence). Count it so the
        // application can detect a starved upstream.
        tx_underruns_.fetch_add(1);
    }

    frame.type = PJMEDIA_FRAME_TYPE_AUDIO;
    frame.size = static_cast<unsigned>(want);
    tx_frames_.fetch_add(1);
}

void AudioPort::onFrameReceived(pj::MediaFrame& frame) {
    rx_frames_.fetch_add(1);

    RxCallback cb;
    {
        std::lock_guard<std::mutex> lock(rx_mutex_);
        cb = rx_cb_;
    }
    if (!cb) return;

    const std::size_t bytes =
        frame.size ? frame.size : static_cast<std::size_t>(frame.buf.size());
    if (bytes == 0 || frame.buf.empty()) return;

    cb(frame.buf.data(), bytes);
}

}  // namespace unisip