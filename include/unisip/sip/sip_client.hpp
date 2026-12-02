// unisip - SIP account / call driver built on pjsua2.
//
// Responsibilities:
//   - bring up the pjsua2 endpoint headlessly (null audio device, custom
//     video device factory);
//   - register an account if the deployment needs it;
//   - place the dial-in call (sip:<meeting>*<pin>@<host>);
//   - wire the raw PCM / YUV ports into both directions of the call.
#ifndef UNISIP_SIP_CLIENT_HPP
#define UNISIP_SIP_CLIENT_HPP

#include <pjsua2.hpp>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>

#include "unisip/config.hpp"
#include "unisip/media/audio_port.hpp"
#include "unisip/media/null_vid_dev.hpp"

namespace unisip {

// Media currently attached to a call, plus the taps we own.
class CallSession : public pj::Call {
public:
    CallSession(pj::Account& acc, const AppConfig& cfg,
                std::shared_ptr<AudioPort> audio_port,
                int call_id = PJSUA_INVALID_ID);

    void onCallState(pj::OnCallStateParam& prm) override;
    void onCallMediaState(pj::OnCallMediaStateParam& prm) override;

    // True once at least one bidirectional media stream is wired up.
    bool mediaReady() const { return media_ready_.load(); }

    // True once the call reached CONFIRMED.
    bool connected() const { return connected_.load(); }

private:
    void wireAudio(pj::CallInfo& ci);
    void wireVideo(pj::CallInfo& ci);

    AppConfig cfg_;
    std::shared_ptr<AudioPort> audio_port_;

    std::atomic<bool> media_ready_;
    std::atomic<bool> connected_;

    // Guards video wiring, which can be re-entered on re-INVITE.
    std::mutex media_mutex_;

    bool audio_wired_;
    bool video_in_wired_;
    bool video_out_wired_;
};

class SipClient : public pj::Account {
public:
    explicit SipClient(const AppConfig& cfg);
    ~SipClient() override;

    // Create the endpoint, register the video device factory, initialise the
    // account and optionally register with a registrar.
    void start();

    // Tear everything down. Safe to call once.
    void stop();

    // Dial the configured meeting. Returns immediately; use waitForMedia().
    void dial();

    // Block until the call has bidirectional media or the timeout expires.
    bool waitForMedia(unsigned timeout_ms);

    // The audio tap/inject port. Valid after start().
    std::shared_ptr<AudioPort> audioPort() const { return audio_port_; }

    // Print per-media RTP counters (packets/bytes in each direction) via
    // RTCP. Must be called before stop(): afterwards the streams are gone.
    void logStreamStats();

    // Build the SDP codec offer from AppConfig::preferred_codecs.
    // Must run after libInit() (the codec managers exist by then)
    // and before the account/call is created.
    void applyCodecPreferences();

    // Push the configured sending size into the H.264 codec parameter. Must run
    // before the call: it configures the encoder, not just the capture device.
    void applyVideoFormat();

    // Codec ID of the video codec we selected, e.g. "H264/100". Needed because
    // getVideoCodecParam() takes the id, and pjsua2 offers no way to enumerate
    // video codecs.
    std::string video_codec_id_;

    // ---- pj::Account callbacks -------------------------------------------

    void onRegState(pj::OnRegStateParam& prm) override;
    void onIncomingCall(pj::OnIncomingCallParam& prm) override;

private:
    AppConfig cfg_;
    pj::Endpoint ep_;
    std::shared_ptr<AudioPort> audio_port_;

    std::mutex call_mutex_;
    std::unique_ptr<CallSession> call_;

    std::atomic<bool> started_;
    std::atomic<bool> registered_;
};

}  // namespace unisip

#endif  // UNISIP_SIP_CLIENT_HPP