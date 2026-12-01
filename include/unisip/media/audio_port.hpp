// unisip - raw PCM tap / inject port for pjsua's audio conference bridge.
//
// This is the audio half of the "裸数据" requirement:
//   - meeting -> application : conference bridge mixes all participants and
//     hands the result to onFrameReceived();
//   - application -> meeting : onFrameRequested() is pulled by the bridge and
//     whatever we put in frame.buf is sent to the meeting.
//
// Contract (verified against pjproject 2.15.1, see docs/architecture.md §4.1):
//   the port format must use the same fmt.id (PJMEDIA_FORMAT_PCM), avg_bps and
//   channel_count as the bridge, and its ptime must equal (or be an integer
//   multiple of) the bridge's. Creating it with AudioConfig (which mirrors
//   MediaConfig) satisfies all of this and triggers no resampling.
#ifndef UNISIP_AUDIO_PORT_HPP
#define UNISIP_AUDIO_PORT_HPP

#include <pjsua2.hpp>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

#include "unisip/config.hpp"
#include "unisip/core/ring_buffer.hpp"

namespace unisip {

class AudioPort : public pj::AudioMediaPort {
public:
    // Called from the media thread with the mixed PCM of the meeting.
    // `data` is `bytes` long, 16-bit little endian, `channel_count` channels.
    using RxCallback = std::function<void(const void* data, std::size_t bytes)>;

    explicit AudioPort(const AudioConfig& cfg);
    ~AudioPort() override;

    // Create + register the port in the conference bridge.
    void create(const std::string& name);

    // ---- application side -------------------------------------------------

    // Queue PCM to be sent into the meeting. Thread-safe, never blocks the
    // caller beyond a short memcpy. `bytes` need not be frame aligned.
    void pushTx(const void* data, std::size_t bytes);

    // Install a sink for audio coming from the meeting.
    void setRxCallback(RxCallback cb);

    // Number of bytes the bridge asks for per frame. Exposed so callers can
    // chunk their writes accordingly.
    std::size_t frameBytes() const { return cfg_.frame_bytes(); }

    // Statistics, useful for health endpoints.
    std::uint64_t rxFrames() const { return rx_frames_.load(); }
    std::uint64_t txFrames() const { return tx_frames_.load(); }
    std::uint64_t txUnderruns() const { return tx_underruns_.load(); }

    // ---- pj::AudioMediaPort ----------------------------------------------

    // Pull: fill the frame the bridge is about to send into the meeting.
    void onFrameRequested(pj::MediaFrame& frame) override;

    // Push: the bridge delivered a mixed frame from the meeting.
    void onFrameReceived(pj::MediaFrame& frame) override;

private:
    AudioConfig cfg_;
    AudioRing tx_ring_;

    std::mutex rx_mutex_;
    RxCallback rx_cb_;

    std::atomic<std::uint64_t> rx_frames_;
    std::atomic<std::uint64_t> tx_frames_;
    std::atomic<std::uint64_t> tx_underruns_;

    bool created_;
};

}  // namespace unisip

#endif  // UNISIP_AUDIO_PORT_HPP