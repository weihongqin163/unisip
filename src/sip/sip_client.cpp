// unisip - SIP account / call driver (see sip_client.hpp).
#include "unisip/sip/sip_client.hpp"

#include <pj/log.h>
#include <pjmedia-videodev/videodev.h>
#include <pjmedia/codec.h>
#include <pjmedia/vid_codec.h>
#include <pjsua-lib/pjsua.h>

#include <chrono>
#include <cstring>
#include <iostream>
#include <thread>

namespace unisip {

namespace {

void logInfo(const std::string& msg) {
    std::cerr << "[unisip] " << msg << std::endl;
}

// pjmedia_vid_dev_lookup() needs the driver name only, but pjsua works with
// global device indices. Resolve once at start-up.
bool lookupVidDev(const char* name, pjmedia_vid_dev_index* id) {
    pj_status_t status =
        pjmedia_vid_dev_lookup(reinterpret_cast<const char*>("UnisipNullDev"),
                               name, id);
    if (status != PJ_SUCCESS) {
        logInfo(std::string("video device lookup failed for ") + name);
        return false;
    }
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// CallSession
// ---------------------------------------------------------------------------

CallSession::CallSession(pj::Account& acc, const AppConfig& cfg,
                         std::shared_ptr<AudioPort> audio_port, int call_id)
    : pj::Call(acc, call_id),
      cfg_(cfg),
      audio_port_(std::move(audio_port)),
      media_ready_(false),
      connected_(false),
      audio_wired_(false),
      video_in_wired_(false),
      video_out_wired_(false) {}

void CallSession::onCallState(pj::OnCallStateParam&) {
    pj::CallInfo ci = getInfo();
    logInfo("call state: " + ci.stateText);

    switch (ci.state) {
        case PJSIP_INV_STATE_CONFIRMED:
            connected_.store(true);
            break;
        case PJSIP_INV_STATE_DISCONNECTED:
            connected_.store(false);
            media_ready_.store(false);
            break;
        default:
            break;
    }
}

void CallSession::onCallMediaState(pj::OnCallMediaStateParam&) {
    pj::CallInfo ci;
    try {
        ci = getInfo();
    } catch (pj::Error& e) {
        logInfo(std::string("getInfo failed: ") + e.info());
        return;
    }

    std::lock_guard<std::mutex> lock(media_mutex_);

    wireAudio(ci);
    wireVideo(ci);

    media_ready_.store(audio_wired_);
}

void CallSession::wireAudio(pj::CallInfo& ci) {
    if (audio_wired_ || !audio_port_) return;

    for (unsigned i = 0; i < ci.media.size(); ++i) {
        const pj::CallMediaInfo& mi = ci.media[i];
        if (mi.type != PJMEDIA_TYPE_AUDIO) continue;
        if (mi.status != PJSUA_CALL_MEDIA_ACTIVE &&
            mi.status != PJSUA_CALL_MEDIA_REMOTE_HOLD) {
            continue;
        }

        try {
            pj::AudioMedia aud = getAudioMedia(static_cast<int>(i));

            // meeting -> us
            aud.startTransmit(*audio_port_);
            // us -> meeting
            audio_port_->startTransmit(aud);

            audio_wired_ = true;
            logInfo("audio wired on media " + std::to_string(i) +
                    " (tx/rx both directions)");
            return;
        } catch (pj::Error& e) {
            logInfo(std::string("audio wiring failed: ") + e.info());
        }
    }
}

void CallSession::wireVideo(pj::CallInfo& ci) {
    // RX: decoded frames from the meeting. The custom render device receives
    // them through its put_frame(); pjsua already registered it as the render
    // window for this call, so nothing has to be connected here.
    //
    // TX: the encoder pulls frames from the capture device, which is our
    // unisip-cam device. pjsua wires cap_slot -> strm_enc_slot itself once the
    // account's autoTransmitOutgoing / vidSetStream path runs.
    //
    // We only report the state here; the actual data path is the device
    // factory. Keeping this explicit avoids fighting pjsua's own conf wiring.
    for (unsigned i = 0; i < ci.media.size(); ++i) {
        const pj::CallMediaInfo& mi = ci.media[i];
        if (mi.type != PJMEDIA_TYPE_VIDEO) continue;
        if (mi.status != PJSUA_CALL_MEDIA_ACTIVE) continue;

        if ((mi.videoIncomingWindowId != PJSUA_INVALID_ID) &&
            !video_in_wired_) {
            video_in_wired_ = true;
            logInfo("video RX window " +
                    std::to_string(mi.videoIncomingWindowId) +
                    " -> unisip-sink device");
        }
        if (!video_out_wired_) {
            video_out_wired_ = true;
            logInfo("video TX: unisip-cam device feeds encoder");
        }
    }
}

// ---------------------------------------------------------------------------
// SipClient
// ---------------------------------------------------------------------------

SipClient::SipClient(const AppConfig& cfg)
    : cfg_(cfg), started_(false), registered_(false) {}

SipClient::~SipClient() { stop(); }

void SipClient::start() {
    if (started_.load()) return;

    // 1. Create the endpoint. libCreate() brings up pjlib and pjsua's core,
    //    giving us a live pool factory.
    ep_.libCreate();

    // 2. Configure logging and the endpoint.
    pj::EpConfig ep_cfg;
    ep_cfg.logConfig.level = cfg_.log_level;
    ep_cfg.logConfig.consoleLevel = cfg_.log_level;
    if (!cfg_.log_file.empty()) ep_cfg.logConfig.filename = cfg_.log_file;

    ep_cfg.uaConfig.maxCalls = cfg_.max_calls;
    ep_cfg.uaConfig.threadCnt = 1;

    // Mirror our media parameters into pjsua's conference bridge so that the
    // tap port needs no resampling (docs/architecture.md §4.1).
    ep_cfg.medConfig.clockRate = cfg_.audio.clock_rate;
    ep_cfg.medConfig.sndClockRate = cfg_.audio.clock_rate;
    ep_cfg.medConfig.channelCount = cfg_.audio.channel_count;
    ep_cfg.medConfig.audioFramePtime = cfg_.audio.ptime_ms;
    ep_cfg.medConfig.noVad = true;
    ep_cfg.medConfig.ecTailLen = 0;

    ep_.libInit(ep_cfg);

    // Restrict/prefer codecs before any account or call exists, so the very
    // first SDP offer already reflects the preference.
    applyCodecPreferences();
    applyVideoFormat();

    // 3. Register our video device factory.
    //
    //    Order matters: pjsua_vid_subsys_init() first creates
    //    pjmedia_video_format_mgr / converter_mgr / vid_codec_mgr / vid_conf
    //    and only then calls pjmedia_vid_dev_subsys_init() + driver_init() for
    //    every built-in device. Registering before libInit() therefore trips
    //    the "video_format_mgr_instance != NULL" assertion inside
    //    pjmedia_format_init_video(), because no format manager exists yet.
    //
    //    Registering after libInit() is safe: pjmedia_vid_dev_subsys_init() is
    //    reference counted and pjmedia_vid_register_factory() appends our
    //    driver to the already initialised list, so pjsua can still resolve it
    //    via pjmedia_vid_dev_lookup() / as a default device.
    NullVidDevHost::instance().configure(cfg_.video);
    pj_status_t status =
        NullVidDevHost::registerFactory(pjsua_get_pool_factory());
    if (status != PJ_SUCCESS) {
        logInfo("warning: failed to register the unisip video device factory");
    }

    // 4. Headless audio: no sound card at all. The conference bridge is then
    //    driven by the null sound device's master port.
    ep_.audDevManager().setNullDev();

    // 5. Create the audio tap port after the bridge exists.
    audio_port_ = std::make_shared<AudioPort>(cfg_.audio);
    audio_port_->create("unisip-audio");

    // 6. Account.
    // Build a sane local identity. Without a registrar we still need a valid
    // AoR; use the configured username or a generic one.
    pj::AccountConfig acc_cfg;
    std::string user = cfg_.sip.username.empty() ? "unisip" : cfg_.sip.username;
    acc_cfg.idUri = "sip:" + user + "@" +
                    (cfg_.sip.registrar.empty() ? std::string("localhost")
                                                : cfg_.sip.registrar);

    if (!cfg_.sip.registrar.empty()) {
        acc_cfg.regConfig.registrarUri = cfg_.sip.registrar;
        acc_cfg.regConfig.registerOnAdd = true;
    } else {
        acc_cfg.regConfig.registerOnAdd = false;
    }

    if (!cfg_.sip.username.empty()) {
        pj::AuthCredInfo cred("digest", cfg_.sip.realm, cfg_.sip.username, 0,
                              cfg_.sip.password);
        acc_cfg.sipConfig.authCreds.push_back(cred);
    }

    // Video: never show windows, and let us drive TX explicitly.
    acc_cfg.videoConfig.autoShowIncoming = false;
    acc_cfg.videoConfig.autoTransmitOutgoing = true;

    pjmedia_vid_dev_index cam_id = PJMEDIA_VID_DEFAULT_CAPTURE_DEV;
    pjmedia_vid_dev_index sink_id = PJMEDIA_VID_DEFAULT_RENDER_DEV;
    if (lookupVidDev(kNullVidCamName, &cam_id)) {
        acc_cfg.videoConfig.defaultCaptureDevice = cam_id;
    }
    if (lookupVidDev(kNullVidSinkName, &sink_id)) {
        acc_cfg.videoConfig.defaultRenderDevice = sink_id;
    }

    // 4. Create the SIP transport. pjsua refuses to add an account without at
    //    least one transport (pjsua_acc.c asserts tpdata[0] is set), so this
    //    must happen before create(acc_cfg) below.
    pj::TransportConfig tp_cfg;
    tp_cfg.port = cfg_.sip.local_port;
    ep_.transportCreate(
        static_cast<pjsip_transport_type_e>(cfg_.sip.transport_type()),
        tp_cfg);

    logInfo("SIP transport " + cfg_.sip.transport + " listening on port " +
            std::to_string(cfg_.sip.local_port));

    create(acc_cfg);

    // 5. Flip pjsua into PJSUA_STATE_RUNNING.
    //
    //    Without this, makeCall() is accepted but media channel init bails out
    //    with PJ_EBUSY ("Object is busy"), because pjsua_media_channel_init()
    //    refuses to run unless pjsua_get_state() == PJSUA_STATE_RUNNING.
    //    libStart() is the pjsua2 wrapper around pjsua_start(), which performs
    //    that transition.
    ep_.libStart();

    started_.store(true);

    logInfo("endpoint started; dial target: " +
            (cfg_.sip.dial_uri.empty() ? std::string("<none>")
                                       : cfg_.sip.dial_uri));
}

namespace {

// Split "G722,opus" into {"G722","opus"}, trimming spaces and dropping empties.
std::vector<std::string> splitCodecList(const std::string& csv) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : csv) {
        if (c == ',') {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else if (c != ' ' && c != '\t') {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// Normalise an encoding name for comparison: lowercase, and drop the '.' and
// '_' separators so that "G.722.1", "g722.1" and "G7221" all compare equal.
// pjmedia's own encoding name for G.722.1 is "G7221" (see CODEC_TAG in
// pjmedia-codec/g7221.c), while users naturally write "g722.1".
std::string normalize_codec_name(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (char c : in) {
        if (c == '.' || c == '_' || c == '-' || c == ' ') continue;
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

// Codec IDs look like "G7221/16000/1" or "H264/100". Compare only the
// encoding-name part, normalised.
bool codecIdMatches(const std::string& codec_id, const std::string& wanted) {
    return normalize_codec_name(codec_id.substr(0, codec_id.find('/'))) ==
           normalize_codec_name(wanted);
}

constexpr pj_uint8_t kTopPriority = 255;
// Keep DTMF working even in strict mode: telephone-event carries the RFC 4733
// digits, and disabling it would break IVR navigation in the meeting.
constexpr pj_uint8_t kTelephoneEventPriority = 128;
bool isTelephoneEvent(const std::string& codec_id) {
    return codecIdMatches(codec_id, "telephone-event");
}

// Used only for the "requested codec not built in" diagnostic.
std::string allCodecIds(const pj::CodecInfoVector2& codecs) {
    std::string out;
    for (std::size_t i = 0; i < codecs.size(); ++i) {
        if (i) out += ", ";
        out += codecs[i].codecId;
    }
    return out.empty() ? "(none)" : out;
}

}  // namespace

void SipClient::applyCodecPreferences() {
    const std::vector<std::string> audio_pref =
        splitCodecList(cfg_.audio.preferred_codecs);
    const std::vector<std::string> video_pref =
        splitCodecList(cfg_.video.preferred_codecs);

    // ---- audio ---------------------------------------------------------
    // codecEnum2() enumerates the audio codec manager only (pjsua_enum_codecs
    // uses pjmedia_codec_mgr); video needs the separate pass below.
    if (!audio_pref.empty()) {
        try {
            pj::CodecInfoVector2 codecs = ep_.codecEnum2();
            logInfo("audio codecs available: " + allCodecIds(codecs));

            // Rank by encoding name rather than by list position, because the
            // codec manager enumerates some entries more than once (G7221/16000/1
            // twice and G7221/32000/1 three times were observed). Ranking by
            // name gives every duplicate the same priority instead of letting
            // them consume consecutive priority slots.
            std::map<std::string, int> rank;
            for (std::size_t i = 0; i < audio_pref.size(); ++i) {
                rank.emplace(normalize_codec_name(audio_pref[i]), static_cast<int>(i));
            }

            std::string applied;
            for (std::size_t i = 0; i < codecs.size(); ++i) {
                const std::string& id = codecs[i].codecId;
                const std::string name = normalize_codec_name(id.substr(0, id.find('/')));
                pj_uint8_t prio;
                auto it = rank.find(name);
                if (it != rank.end()) {
                    prio = static_cast<pj_uint8_t>(
                        kTopPriority - std::min<int>(it->second, 50));
                } else if (isTelephoneEvent(id)) {
                    prio = kTelephoneEventPriority;
                } else {
                    prio = cfg_.audio.fallback_allowed ? 1 : 0;
                }
                ep_.codecSetPriority(id, prio);
                if (it != rank.end()) {
                    applied += (applied.empty() ? "" : ", ") + id + "=" +
                               std::to_string(prio);
                }
            }
            logInfo("audio preference applied: " +
                    (applied.empty() ? std::string("none") : applied));

            for (const std::string& want : audio_pref) {
                bool found = false;
                for (std::size_t i = 0; i < codecs.size() && !found; ++i) {
                    found = codecIdMatches(codecs[i].codecId, want);
                }
                if (!found) {
                    logInfo("warning: requested audio codec '" + want +
                            "' is not built in");
                }
            }
        } catch (pj::Error& e) {
            logInfo(std::string("audio codec setup failed: ") + e.info());
        }
    }

    // ---- video ---------------------------------------------------------
    if (!video_pref.empty()) {
        pjmedia_vid_codec_mgr* mgr = pjmedia_vid_codec_mgr_instance();
        if (!mgr) {
            logInfo("warning: no video codec manager; skipping video preferences");
            return;
        }

        pjmedia_vid_codec_info infos[32];
        unsigned count = PJ_ARRAY_SIZE(infos);
        if (pjmedia_vid_codec_mgr_enum_codecs(mgr, &count, infos, nullptr)
                != PJ_SUCCESS) {
            logInfo("warning: cannot enumerate video codecs");
            return;
        }

        std::vector<bool> claimed(count, false);
        pj_uint8_t prio = kTopPriority;
        for (const std::string& want : video_pref) {
            bool found = false;
            for (unsigned i = 0; i < count; ++i) {
                if (claimed[i]) continue;
                char idbuf[64];
                pjmedia_vid_codec_info_to_id(&infos[i], idbuf, sizeof(idbuf));
                if (!codecIdMatches(idbuf, want)) continue;

                pj_str_t id = pj_str(idbuf);
                pjmedia_vid_codec_mgr_set_codec_priority(mgr, &id, prio);
                if (video_codec_id_.empty()) video_codec_id_ = idbuf;
                logInfo(std::string("video codec ") + idbuf +
                        " -> priority " + std::to_string(prio));
                claimed[i] = true;
                found = true;
                if (prio > 1) --prio;
            }
            if (!found) {
                logInfo("warning: requested video codec '" + want + "' is not built in");
            }
        }

        for (unsigned i = 0; i < count; ++i) {
            if (claimed[i]) continue;
            char idbuf[64];
            pjmedia_vid_codec_info_to_id(&infos[i], idbuf, sizeof(idbuf));
            pj_str_t id = pj_str(idbuf);
            pjmedia_vid_codec_mgr_set_codec_priority(
                mgr, &id, cfg_.video.fallback_allowed ? 1 : 0);
        }
    }
}


namespace {

// Our SDP offer used to advertise the ffmpeg H.264 default, profile-level-id
// 42e01e (level 3.0, max-fs 1620), no matter what we could actually receive.
// A gateway reads that as "this peer handles at most 1620 macroblocks" and
// answers accordingly: the one at 47.94.100.64 replies with max-fs=1584 and
// sends 704x576, while a hardware endpoint that offers a higher level gets
// 720p from the same gateway. So the declared level, not the gateway, was what
// capped our inbound resolution.
struct H264Level {
    unsigned max_fs;
    unsigned max_mbps;
    const char* id;  // profile-level-id, baseline profile
};

// profile_idc 0x64 = High, constraint flags 0x00. Baseline (0x42) is what
// pjproject defaults to, and it costs real quality at the bitrates these
// gateways run at -- a hardware endpoint joining the same meeting reports
// "720HP", i.e. High profile. The answer mirrors whatever we offer, so offering
// High is what gets us a High-profile stream in both directions.
const H264Level kH264Levels[] = {
    {510, 10800, "640015"},    // 2.1
    {1620, 39600, "640016"},   // 2.2
    {3600, 108000, "64001f"},  // 3.1
    {5120, 216000, "640020"},  // 3.2
    {8192, 245760, "640028"},  // 4.0
    {8704, 522240, "64002a"},  // 4.2
};

// Smallest level that can carry w x h at the given frame rate.
const char* h264_level_for(unsigned w, unsigned h, unsigned fps) {
    const unsigned mb = ((w + 15) / 16) * ((h + 15) / 16);
    const unsigned mbps = mb * (fps ? fps : 25);
    for (const H264Level& l : kH264Levels) {
        if (mb <= l.max_fs && mbps <= l.max_mbps) return l.id;
    }
    return "64002a";
}

// Replace (or add) an fmtp parameter in a pjsua2 CodecFmtpVector.
void setFmtp(pj::CodecFmtpVector& v, const std::string& name,
             const std::string& value) {
    for (pj::CodecFmtp& f : v) {
        if (f.name == name) {
            f.val = value;
            return;
        }
    }
    pj::CodecFmtp f;
    f.name = name;
    f.val = value;
    v.push_back(f);
}

}  // namespace

void SipClient::applyVideoFormat() {
    if (video_codec_id_.empty()) {
        logInfo("warning: no video codec selected; cannot set encoder format");
        return;
    }

    // The capture device size alone does NOT decide what gets encoded. pjmedia
    // inserts a converter between the capture port and the encoder, and the
    // encoder side is driven by the codec parameter's enc_fmt, whose pjproject
    // default is 720x480@15. Observed before this fix, with --width 1280
    // --height 720:
    //     Encoding channel created 720x480 I420->H264 15/1(~15)fps
    //     Opening device unisip-cam for capture: ... size=720x480
    // i.e. every "720p" frame was downscaled to 720x480 before encoding.
    try {
        pj::VidCodecParam param = ep_.getVideoCodecParam(video_codec_id_);
        param.encFmt.width = cfg_.video.width;
        param.encFmt.height = cfg_.video.height;
        param.encFmt.fpsNum = static_cast<int>(cfg_.video.fps_num);
        param.encFmt.fpsDenum = static_cast<int>(cfg_.video.fps_denum);

        // The offered b=TIAS comes from max_bps, and pjmedia then clamps our
        // encoder to 3/4 of whatever the peer echoes back. Declaring the target
        // here is therefore the only way to raise the bitrate: the H.264
        // descriptor hardcodes 256 kbps for every resolution.
        if (cfg_.video.bitrate_kbps) {
            const pj_uint32_t bps = cfg_.video.bitrate_kbps * 1000;
            param.encFmt.maxBps = bps;
            param.encFmt.avgBps = bps * 3 / 4;
        }

        // Advertise a level that matches the resolution we accept, so the peer
        // is willing to send it. Without this we keep announcing level 3.0 and
        // get 4CIF back however large --rx-resolution is.
        const char* level = h264_level_for(cfg_.video.rx_width,
                                           cfg_.video.rx_height,
                                           cfg_.video.fps_num);
        // Only the level is replaced here. pjmedia writes packetization-mode
        // itself, and adding a second copy produced a malformed
        // "packetization-mode=1;packetization-mode=1" fmtp line.
        for (pj::CodecFmtpVector* v : {&param.encFmtp, &param.decFmtp}) {
            setFmtp(*v, "profile-level-id", level);
        }
        logInfo(std::string("video offer advertises H.264 profile-level-id ") +
                level + " for a " + std::to_string(cfg_.video.rx_width) + "x" +
                std::to_string(cfg_.video.rx_height) + " receive cap");

        ep_.setVideoCodecParam(video_codec_id_, param);

        logInfo("video encoder set to " + std::to_string(cfg_.video.width) + "x" +
                std::to_string(cfg_.video.height) + "@" +
                std::to_string(cfg_.video.fps_num) + ", " +
                std::to_string(param.encFmt.avgBps / 1000) + " kbps avg / " +
                std::to_string(param.encFmt.maxBps / 1000) + " kbps max, on " +
                video_codec_id_);

        // Read back, because "set accepted" and "set stored" are not the same
        // thing and the encoder ends up using whatever is stored here.
        pj::VidCodecParam rb = ep_.getVideoCodecParam(video_codec_id_);
        logInfo("video param readback: enc=" + std::to_string(rb.encFmt.width) +
                "x" + std::to_string(rb.encFmt.height) + "@" +
                std::to_string(rb.encFmt.fpsNum) + " dec=" +
                std::to_string(rb.decFmt.width) + "x" +
                std::to_string(rb.decFmt.height));
    } catch (pj::Error& e) {
        logInfo("video encoder setup failed: " + e.info());
    }
}

void SipClient::logStreamStats() {
    CallSession* call = nullptr;
    {
        std::lock_guard<std::mutex> lock(call_mutex_);
        call = call_.get();
    }
    if (!call) {
        logInfo("rtp stats: no call");
        return;
    }

    // RTCP reports need a few seconds of traffic before they mean anything, so
    // early callers will see zeros rather than errors.
    pj::CallInfo ci;
    try {
        ci = call->getInfo();
    } catch (pj::Error& e) {
        logInfo(std::string("rtp stats: ") + e.info());
        return;
    }

    for (unsigned i = 0; i < ci.media.size(); ++i) {
        const bool is_video = (ci.media[i].type == PJMEDIA_TYPE_VIDEO);
        const std::string kind = is_video ? "video" : "audio";
        try {
            pj::StreamStat st = call->getStreamStat(i);
            // NOTE: pjsua2 exposes no stream format here (StreamInfo has no
            // localFmt/remoteFmt in 2.15.1, and CallMediaInfo has no
            // videoIncomingWidth). The authoritative log for the encoded size is
            // pjmedia's own "Encoding channel created WxH ..." at log level 5.
            logInfo("rtp " + kind + " stream " + std::to_string(i) +
                    ": tx=" + std::to_string(st.rtcp.txStat.pkt) + " pkt / " +
                    std::to_string(st.rtcp.txStat.bytes / 1024) + " KB" +
                    ", rx=" + std::to_string(st.rtcp.rxStat.pkt) + " pkt / " +
                    std::to_string(st.rtcp.rxStat.bytes / 1024) + " KB");
        } catch (pj::Error& e) {
            logInfo("rtp " + kind + " stream " + std::to_string(i) +
                    ": unavailable (" + e.info() + ")");
        }
    }
}

void SipClient::stop() {
    if (!started_.exchange(false)) return;

    // Hang up first, and wait for the INVITE to actually terminate.
    //
    // The order matters. ~Call only deletes the pjsua2 wrapper; the underlying
    // pjsua call keeps running, and its media channel stays connected to our
    // AudioPort. Destroying the port at that point removes a conference bridge
    // port that the call still references, and libDestroy then trips:
    //
    //   conference.c:1637: pjmedia_conf_remove_port:
    //     Assertion `conf && port < conf->max_ports' failed
    //
    // (Observed on a real gateway: the call worked, the captured PCM/YUV were
    // correct, but the process died with SIGABRT on shutdown.)
    CallSession* call = nullptr;
    {
        std::lock_guard<std::mutex> lock(call_mutex_);
        call = call_.get();
    }

    if (call) {
        try {
            if (call->getInfo().state != PJSIP_INV_STATE_DISCONNECTED) {
                pj::CallOpParam prm;  // statusCode 0 -> pjsua picks a default
                call->hangup(prm);
            }
        } catch (pj::Error& e) {
            logInfo(std::string("hangup: ") + e.info());
        }

        // Poll outside the lock: onCallState() runs on the pjsua thread and
        // needs the mutex, so holding it here would deadlock.
        for (int i = 0; i < 150; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            try {
                if (call->getInfo().state == PJSIP_INV_STATE_DISCONNECTED) break;
            } catch (pj::Error&) {
                break;  // already gone
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(call_mutex_);
        call_.reset();
    }
    audio_port_.reset();

    try {
        ep_.libDestroy();
    } catch (pj::Error& e) {
        logInfo(std::string("libDestroy failed: ") + e.info());
    }
}

void SipClient::dial() {
    if (!started_.load()) {
        logInfo("dial() called before start()");
        return;
    }
    if (cfg_.sip.dial_uri.empty()) {
        logInfo("dial() called with an empty dial URI");
        return;
    }

    pj::CallOpParam prm(true);  // use default call settings
    prm.opt.audioCount = 1;
    prm.opt.videoCount = cfg_.video.video_streams;

    std::lock_guard<std::mutex> lock(call_mutex_);
    call_.reset(new CallSession(*this, cfg_, audio_port_));

    logInfo("dialing " + cfg_.sip.dial_uri);
    call_->makeCall(cfg_.sip.dial_uri, prm);
}

bool SipClient::waitForMedia(unsigned timeout_ms) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard<std::mutex> lock(call_mutex_);
            if (call_ && call_->mediaReady()) return true;
            if (call_ && !call_->connected()) {
                // Still progressing (ringing / early media); keep waiting.
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

void SipClient::onRegState(pj::OnRegStateParam& prm) {
    pj::AccountInfo ai = getInfo();
    registered_.store(ai.regIsActive);
    logInfo(std::string("registration: ") +
            (ai.regIsActive ? "active" : "inactive") +
            (prm.code != 0 ? " code=" + std::to_string(prm.code) : ""));
}

void SipClient::onIncomingCall(pj::OnIncomingCallParam& iprm) {
    logInfo("incoming call " + std::to_string(iprm.callId) +
            " accepted (dial-in mode is primary, but we answer anyway)");

    std::lock_guard<std::mutex> lock(call_mutex_);
    // Bind the wrapper to the existing call id, then answer it. CallSession has
    // no default-constructed pjsua call of its own in this path.
    call_.reset(new CallSession(*this, cfg_, audio_port_, iprm.callId));

    try {
        pj::CallOpParam prm;
        prm.statusCode = PJSIP_SC_OK;
        prm.opt.audioCount = 1;
        prm.opt.videoCount = cfg_.video.video_streams;
        call_->answer(prm);
    } catch (pj::Error& e) {
        logInfo(std::string("answering the incoming call failed: ") +
                e.info());
    }
}

}  // namespace unisip
// ---------------------------------------------------------------------------
// SipConfig::transport_type
//
// Lives here rather than in the header so config.hpp stays free of pjsip
// includes and can be reused without linking pjproject.
// ---------------------------------------------------------------------------
namespace unisip {

int SipConfig::transport_type() const {
    if (transport == "tcp") return PJSIP_TRANSPORT_TCP;
    if (transport == "tls") return PJSIP_TRANSPORT_TLS;
    if (transport == "udp6") return PJSIP_TRANSPORT_UDP6;
    if (transport == "tcp6") return PJSIP_TRANSPORT_TCP6;
    if (transport == "tls6") return PJSIP_TRANSPORT_TLS6;
    return PJSIP_TRANSPORT_UDP;
}

}  // namespace unisip
