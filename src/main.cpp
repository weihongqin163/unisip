// unisip - command line entry point.
//
// Typical use:
//   unisip --uri "sip:3786582316*654321@zoomcrc.com" \
//          --pcm-in /tmp/mic.pcm --pcm-out /tmp/mix.pcm \
//          --yuv-in /tmp/cam.i420 --yuv-out /tmp/mix.i420
//
// The file based I/O is a development harness: it proves the raw data path
// end to end without dragging in the real upstream/downstream integration.
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

#include "unisip/config.hpp"
#include "unisip/media/null_vid_dev.hpp"
#include "unisip/sip/sip_client.hpp"

namespace {

std::atomic<bool> g_stop(false);

void onSignal(int) { g_stop.store(true); }

void printUsage() {
    std::cout <<
        "unisip - SIP dial-in gateway with raw PCM/YUV in and out\n"
        "\n"
        "  --uri <sip-uri>     meeting dial string, e.g.\n"
        "                      sip:3786582316*654321@zoomcrc.com\n"
        "  --registrar <uri>   optional registrar\n"
        "  --user <name>       auth user\n"
        "  --password <pass>   auth password\n"
        "  --local-port <n>    SIP listen port (default 5060)\n"
        "  --pcm-in <file>     16-bit LE PCM fed into the meeting\n"
        "  --pcm-out <file>    mixed PCM written out (appended)\n"
        "  --yuv-in <file>     raw I420 frames fed into the meeting\n"
        "  --yuv-out <file>    decoded I420 frames written out (appended)\n"
        "  --audio-rate <n>    conference clock rate (default 16000)\n"
        "  --width <n>         exact video width, overrides --tx-resolution\n"
        "  --height <n>        exact video height, overrides --tx-resolution\n"
        "  --fps <n>           video frame rate (default 25)\n"
        "  --video-streams <n> video m-lines to offer (default 1; 2 asks the\n"
        "                      gateway for a separate content/slides stream)\n"
        "  --log-level <n>     pjsua log level 0..6 (default 4)\n"
        "  --audio-codec <ids> audio codecs in preference order, comma separated\n"
        "                      (default g7221,g722,opus; lower ones are fallbacks)\n"
        "  --video-codec <ids> preferred video codecs (default H264)\n"
        "  --tx-resolution <r> size we send: 720p | 1080p | 640p (default 720p).\n"
        "                      Also sets the H.264 level and High profile we\n"
        "                      advertise, because the peer encodes from that.\n"
        "  --tx-bitrate <kbps>\n"
        "                      video bitrate budget, declared as b=TIAS. 0 (the\n"
        "                      default) picks 700/1300/2500 kbps from the\n"
        "                      resolution. This is a ceiling, not a fixed rate:\n"
        "                      a static scene uses far less. It also sets the\n"
        "                      inbound rate, because the peer sizes its encoder\n"
        "                      from the same value.\n"
        "  --force-tx-resolution\n"
        "                      send the requested size even when the peer's SDP\n"
        "                      declares a lower H.264 level. Some gateways advertise\n"
        "                      level 3.0 yet decode 720p/1080p fine; pjmedia otherwise\n"
        "                      downscales us to fit their declared level.\n"
        "  --rx-resolution <r> upper bound on what we receive: 720p | 1080p | 640p\n"
        "                      (default 720p; smaller sources are not upscaled).\n"
        "                      This is also the level we declare, and the peer\n"
        "                      only sends what that level allows -- 720p here is\n"
        "                      what makes the gateway send 720p instead of 4CIF.\n"
        "  --codec-fallback    keep non-preferred codecs enabled at low priority\n"
        "                      (on by default)\n"
        "  --no-codec-fallback disable everything outside --audio-codec and\n"
        "                      --video-codec; fail rather than fall back\n"
        "  --listen            stay up and answer inbound calls, do not dial\n"
        "  --help              this text\n";
}

bool parseUint(const std::string& s, unsigned* out) {
    try {
        *out = static_cast<unsigned>(std::stoul(s));
        return true;
    } catch (...) {
        return false;
    }
}

}  // namespace

int main(int argc, char* argv[]) {
    unisip::AppConfig cfg;

    std::string pcm_in, pcm_out, yuv_in, yuv_out;
    bool listen_only = false;
    // Track explicit numeric sizes so --tx-resolution does not silently
    // override an exact --width/--height request.
    bool force_tx_resolution = false;
    bool width_given = false;
    bool height_given = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&](std::string* dst) {
            if (i + 1 >= argc) return false;
            *dst = argv[++i];
            return true;
        };
        auto nextUint = [&](unsigned* dst) {
            std::string v;
            if (!next(&v)) return false;
            return parseUint(v, dst);
        };

        if (arg == "--help" || arg == "-h") {
            printUsage();
            return 0;
        } else if (arg == "--uri") {
            next(&cfg.sip.dial_uri);
        } else if (arg == "--registrar") {
            next(&cfg.sip.registrar);
        } else if (arg == "--user") {
            next(&cfg.sip.username);
        } else if (arg == "--password") {
            next(&cfg.sip.password);
        } else if (arg == "--local-port") {
            nextUint(&cfg.sip.local_port);
        } else if (arg == "--pcm-in") {
            next(&pcm_in);
        } else if (arg == "--pcm-out") {
            next(&pcm_out);
        } else if (arg == "--yuv-in") {
            next(&yuv_in);
        } else if (arg == "--yuv-out") {
            next(&yuv_out);
        } else if (arg == "--audio-rate") {
            nextUint(&cfg.audio.clock_rate);
        } else if (arg == "--width") {
            nextUint(&cfg.video.width);
            width_given = true;
        } else if (arg == "--height") {
            nextUint(&cfg.video.height);
            height_given = true;
        } else if (arg == "--fps") {
            nextUint(&cfg.video.fps_num);
        } else if (arg == "--log-level") {
            nextUint(&cfg.log_level);
        } else if (arg == "--audio-codec") {
            next(&cfg.audio.preferred_codecs);
        } else if (arg == "--video-codec") {
            next(&cfg.video.preferred_codecs);
        } else if (arg == "--tx-resolution") {
            next(&cfg.video.tx_resolution);
        } else if (arg == "--rx-resolution") {
            next(&cfg.video.rx_resolution);
        } else if (arg == "--video-streams") {
            nextUint(&cfg.video.video_streams);
        } else if (arg == "--tx-bitrate") {
            nextUint(&cfg.video.bitrate_kbps);
        } else if (arg == "--force-tx-resolution") {
            force_tx_resolution = true;
        } else if (arg == "--no-codec-fallback") {
            cfg.audio.fallback_allowed = false;
            cfg.video.fallback_allowed = false;
        } else if (arg == "--codec-fallback") {
            cfg.audio.fallback_allowed = true;
            cfg.video.fallback_allowed = true;
        } else if (arg == "--listen") {
            listen_only = true;
        } else {
            std::cerr << "unknown option: " << arg << "\n";
            printUsage();
            return 2;
        }
    }

    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    // Resolve the named resolutions into concrete sizes. --width/--height, when
    // given, win over --tx-resolution so exact (non-standard) sizes stay
    // expressible.
    {
        unsigned rw = 0, rh = 0;
        if (width_given || height_given) {
            std::cout << "note: --width/--height override --tx-resolution\n";
        } else if (!unisip::resolution_from_name(cfg.video.tx_resolution, rw, rh)) {
            std::cerr << "unknown --tx-resolution '" << cfg.video.tx_resolution
                      << "' (use 720p, 1080p or 640p)\n";
            return 2;
        } else {
            cfg.video.width = rw;
            cfg.video.height = rh;
        }

        if (!unisip::resolution_from_name(cfg.video.rx_resolution, rw, rh)) {
            std::cerr << "unknown --rx-resolution '" << cfg.video.rx_resolution
                      << "' (use 720p, 1080p or 640p)\n";
            return 2;
        }
        cfg.video.rx_width = rw;
        cfg.video.rx_height = rh;

        // pjmedia's H.264 default is 256 kbps for every size, which is fine for
        // 720x480@15 and far too low for 720p/1080p. Scale with the pixel count
        // unless the caller was explicit.
        if (cfg.video.bitrate_kbps == 0) {
            const unsigned px = cfg.video.width * cfg.video.height;
            if (px >= 1920 * 1080) {
                cfg.video.bitrate_kbps = 2500;
            } else if (px >= 1280 * 720) {
                cfg.video.bitrate_kbps = 1300;
            } else {
                cfg.video.bitrate_kbps = 700;
            }
        }
        std::cout << "video: send " << cfg.video.width << "x" << cfg.video.height
                  << " at up to " << cfg.video.bitrate_kbps << " kbps, receive cap "
                  << cfg.video.rx_width << "x" << cfg.video.rx_height << "\n";
    }

    // pjmedia's H.264 level clamp reads this once, on first use.
    if (force_tx_resolution) {
        setenv("UNISIP_IGNORE_H264_LEVEL", "1", 1);
        std::cout << "forcing the requested H.264 resolution, ignoring the peer's "
                     "declared level\n";
    }

    unisip::SipClient client(cfg);

    try {
        client.start();
    } catch (pj::Error& e) {
        std::cerr << "startup failed: " << e.info() << "\n";
        return 1;
    }

    // ---- attach file based taps now that the ports exist -------------------

    std::shared_ptr<std::ofstream> pcm_out_file;
    if (!pcm_out.empty()) {
        pcm_out_file = std::make_shared<std::ofstream>(
            pcm_out, std::ios::binary | std::ios::app);
        if (!*pcm_out_file) {
            std::cerr << "cannot open " << pcm_out << " for writing\n";
            client.stop();
            return 1;
        }
        auto port = client.audioPort();
        auto file = pcm_out_file;
        port->setRxCallback([file](const void* data, std::size_t bytes) {
            file->write(static_cast<const char*>(data),
                        static_cast<std::streamsize>(bytes));
            file->flush();
        });
    }

    if (!pcm_in.empty()) {
        // Feed PCM in real time from a background thread. The audio port pulls
        // 20 ms frames from its ring buffer on the media thread; we only have
        // to keep the ring topped up at roughly the same rate.
        static std::thread feeder;
        auto port = client.audioPort();
        const unsigned frame_bytes = cfg.audio.frame_bytes();
        const unsigned interval_ms = cfg.audio.ptime_ms;
        const std::string path = pcm_in;
        feeder = std::thread([port, path, frame_bytes, interval_ms]() {
            std::ifstream in(path, std::ios::binary);
            if (!in) {
                std::cerr << "cannot open " << path << " for reading\n";
                return;
            }
            std::vector<char> buf(frame_bytes);
            while (!g_stop.load()) {
                in.read(buf.data(), static_cast<std::streamsize>(frame_bytes));
                const std::streamsize got = in.gcount();
                if (got <= 0) {
                    in.clear();
                    in.seekg(0, std::ios::beg);  // loop the file
                    continue;
                }
                port->pushTx(buf.data(), static_cast<std::size_t>(got));
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(interval_ms));
            }
        });
        feeder.detach();
    }

    std::shared_ptr<std::ofstream> yuv_out_file;
    if (!yuv_out.empty()) {
        yuv_out_file = std::make_shared<std::ofstream>(
            yuv_out, std::ios::binary | std::ios::app);
        if (!*yuv_out_file) {
            std::cerr << "cannot open " << yuv_out << " for writing\n";
            client.stop();
            return 1;
        }
        auto file = yuv_out_file;
        unisip::NullVidDevHost::instance().setRxCallback(
            [file](const void* data, std::size_t bytes) {
                file->write(static_cast<const char*>(data),
                            static_cast<std::streamsize>(bytes));
                file->flush();
            });
    }

    if (!yuv_in.empty()) {
        auto& host = unisip::NullVidDevHost::instance();
        const unsigned frame_bytes = cfg.video.i420_bytes();
        const unsigned interval_ms =
            1000 * cfg.video.fps_denum / cfg.video.fps_num;
        const std::string path = yuv_in;
        std::thread([&host, path, frame_bytes, interval_ms]() {
            std::ifstream in(path, std::ios::binary);
            if (!in) {
                std::cerr << "cannot open " << path << " for reading\n";
                return;
            }
            std::vector<char> buf(frame_bytes);
            while (!g_stop.load()) {
                in.read(buf.data(), static_cast<std::streamsize>(frame_bytes));
                const std::streamsize got = in.gcount();
                if (got < static_cast<std::streamsize>(frame_bytes)) {
                    in.clear();
                    in.seekg(0, std::ios::beg);  // loop the file
                    continue;
                }
                host.pushTxFrame(buf.data(), buf.size());
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(interval_ms));
            }
        }).detach();
    }

    // ---- dial --------------------------------------------------------------

    bool ok = true;

    if (listen_only) {
        // Inbound mode: stay registered and wait for someone to call us. The
        // data callbacks installed above already cover whichever call arrives.
        std::cout << "listening for inbound calls; Ctrl-C to stop\n";
    } else if (cfg.sip.dial_uri.empty()) {
        std::cerr << "no --uri given and --listen not set; nothing to do\n";
        client.stop();
        return 2;
    } else {
        try {
            client.dial();
        } catch (pj::Error& e) {
            std::cerr << "dial failed: " << e.info() << "\n";
            client.stop();
            return 1;
        }

        ok = client.waitForMedia(cfg.sip.call_timeout_sec * 1000);
        std::cout << (ok ? "media established\n"
                         : "timeout waiting for media\n");
    }

    // Heartbeat: RTCP counters every few seconds. A gateway otherwise gives no
    // way to tell "the far end is quiet" from "we are not sending anything" --
    // txStat.pkt climbing is the only live proof that RTP is leaving.
    int tick = 0;
    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (++tick % 25 != 0) continue;  // ~5 s
        client.logStreamStats();
    }

    // Report what actually flowed. Without this the only evidence a run did
    // anything is the presence of output files, which cannot distinguish
    // "received real frames" from "received silence" or "sent nothing".
    // NOTE: the shared_ptr must die before client.stop(). Keeping an
    // AudioPort alive past libDestroy() means its destructor later calls
    // pjsua_conf_remove_port() with pjsua_var.mconf already NULL, which trips
    //     conference.c:1637: Assertion `conf && port < conf->max_ports' failed
    // pjsua_conf_remove_port() is synchronous, so this is not a race: the
    // ordering simply has to be right.
    {
        auto port = client.audioPort();
        if (port) {
            std::cout << "[stats] audio: tx=" << port->txFrames()
                      << " frames rx=" << port->rxFrames()
                      << " frames underruns=" << port->txUnderruns() << "\n";
        }
    }
    {
        auto& host = unisip::NullVidDevHost::instance();
        std::cout << "[stats] video: tx=" << host.txFrames()
                  << " frames rx=" << host.rxFrames() << " frames\n";
    }

    // Per-stream RTP counters. This is what proves the send direction really
    // transmitted: our own frame counters only show that we handed frames to
    // the encoder, not that packets left the machine.
    client.logStreamStats();

    client.stop();
    return ok ? 0 : 1;
}