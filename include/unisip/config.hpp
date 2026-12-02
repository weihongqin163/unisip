// unisip - SIP gateway for Zoom / Tencent Meeting dial-in
// Configuration types shared by all modules.
#ifndef UNISIP_CONFIG_HPP
#define UNISIP_CONFIG_HPP

#include <cstdint>
#include <string>

namespace unisip {

// ---------------------------------------------------------------------------
// Audio parameters. These MUST match pjsua's conference bridge (see
// docs/architecture.md §4.1), otherwise pjmedia rejects the port with
// PJMEDIA_ENCSAMPLESPFRAME / PJMEDIA_ENOTCOMPATIBLE.
// ---------------------------------------------------------------------------
struct AudioConfig {
    // Conference bridge clock rate. pjsua's MediaConfig::clockRate default is
    // 16000. Keep them equal so our tap port triggers no resampling at all.
    unsigned clock_rate = 16000;

    // Number of channels. Must equal MediaConfig::channelCount.
    unsigned channel_count = 1;

    // Frame duration in milliseconds. Must equal MediaConfig::audioFramePtime.
    unsigned ptime_ms = 20;

    unsigned bits_per_sample = 16;

    // Codec preference list, comma separated ("G722" or "G722,opus").
    //
    // The first entry becomes the most preferred codec; everything else of the
    // same media type is disabled unless fallback_allowed is set. This is what
    // "restrict the audio we send/receive" means in practice: the SDP offer
    // then advertises only these codecs.
    std::string preferred_codecs = "G722";

    // false (default): disable every other audio codec, so the offer contains
    //                  only preferred_codecs. A peer that supports none of them
    //                  rejects the call.
    // true:            keep the others enabled at a lower priority, so the call
    //                  still succeeds but the preferred codec wins whenever the
    //                  peer also supports it.
    bool fallback_allowed = false;

    // Bytes in one frame as seen by the conference bridge.
    unsigned frame_bytes() const {
        return clock_rate * ptime_ms / 1000 * channel_count *
               (bits_per_sample / 8);
    }

    // Samples (per channel) in one frame.
    unsigned samples_per_frame() const {
        return clock_rate * ptime_ms / 1000;
    }
};

// ---------------------------------------------------------------------------
// Video parameters.
// ---------------------------------------------------------------------------
struct VideoConfig {
    unsigned width = 1280;
    unsigned height = 720;
    unsigned fps_num = 25;
    unsigned fps_denum = 1;

    // Same semantics as AudioConfig::preferred_codecs. Note that some gateways
    // advertise an H.264 level below what our resolution needs (e.g.
    // max-fs=1584 at 720p); see docs/architecture.md section 10.15.
    std::string preferred_codecs = "H264";
    bool fallback_allowed = false;

    // Size in bytes of one I420 frame.
    unsigned i420_bytes() const {
        return width * height * 3 / 2;
    }

    unsigned frame_interval_usec() const {
        return fps_denum * 1000000u / fps_num;
    }
};

// ---------------------------------------------------------------------------
// SIP account / call parameters.
// ---------------------------------------------------------------------------
struct SipConfig {
    // Local SIP listen port. 0 lets the OS pick.
    unsigned local_port = 5060;

    // Transport: "udp", "tcp", "tls", "udp6", "tcp6", "tls6".
    std::string transport = "udp";

    // Numerical pjsip_transport_type_e for `transport`, resolved at runtime in
    // sip_client.cpp. Keeping it as an int here means this header stays free of
    // pjsip dependencies, so the config types can be used (and unit tested)
    // without linking pjproject.
    int transport_type() const;

    // Optional registrar / proxy, e.g. "sip:registrar.example.com".
    // Leave empty for direct dial-in (Zoom CRC, Tencent gateway).
    std::string registrar;

    std::string username;   // auth user, if the gateway requires auth
    std::string password;

    std::string realm = "*";

    // Dial string, e.g. "sip:3786582316*654321@zoomcrc.com".
    // NOTE: '*' must NOT be percent-escaped; it separates meeting id and
    // password for most MCUs (verified against the Dongfeng/Acano capture).
    std::string dial_uri;

    // Seconds to wait for call establishment before giving up.
    unsigned call_timeout_sec = 45;
};

// ---------------------------------------------------------------------------
// Top level application configuration.
// ---------------------------------------------------------------------------
struct AppConfig {
    AudioConfig audio;
    VideoConfig video;
    SipConfig sip;

    // Log verbosity for pjsua (0..6).
    unsigned log_level = 4;

    // Directory for pjsua log file; empty means stderr.
    std::string log_file;

    // Maximum concurrent calls.
    unsigned max_calls = 4;
};

}  // namespace unisip

#endif  // UNISIP_CONFIG_HPP