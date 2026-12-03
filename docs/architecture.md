# unisip 设计方案（Linux / pjproject 2.15.1）

## 1. 目标与硬约束

把外部业务的 PCM / YUV 裸数据送进 Zoom、腾讯会议等支持 SIP 入会的会议，并把会议
**合流后**的裸 PCM / YUV 取出来。

| 需求 | 落点 |
| --- | --- |
| SIP 入会（Zoom CRC / 腾讯会议 H.323·SIP 网关） | pjsua2 `Account` + `Call`，标准 INVITE/SDP/RTP |
| 取会议合流音频（裸 PCM） | pjsua 音频会议桥的 tap 端口，`onFrameReceived` |
| 取会议合流视频（裸 YUV） | pjsua 视频会议桥的 tap 端口，`put_frame` |
| 送外部 PCM 进会议 | tap 端口 `onFrameRequested` |
| 送外部 YUV 进会议 | 自定义虚拟摄像头设备 + 视频会议桥 `get_frame` |
| 无 GUI Linux 服务器运行 | 自定义视频设备工厂（null 渲染设备），`setNullDev()` |

关键前提：Zoom / 腾讯会议的 SIP 入会端到端就是**普通 SIP + RTP**，视频是 H.264，
音频是 G.711 / Opus。会议侧的"合流"由 MCU 完成，我们收到的就是已经混好的单路音视频。
所以本项目**不需要**做混音/混流，只需要解开 RTP 拿到裸数据，以及把裸数据编码回 RTP。
这大幅降低了复杂度。

## 2. 为什么是 pjsua2 而不是直接 pjmedia

- pjsua2 已经实现了 SIP 注册、呼叫、SDP 协商、RTP/RTCP、jitter buffer、编解码协商、
  ICE/DTLS、视频会议桥、音频会议桥的全部胶水。
- 裸数据进出只需要在**会议桥边界**挂自定义端口，属于 pjsua2 官方支持的扩展点
  （`AudioMediaPort` 是 public 虚函数；`VideoMedia::registerMediaPort` 是 protected，
  可被子类调用）。
- 用 pjsua2 的 C++ API 比 C API 少一半样板代码，且 `MediaFrame` / `vector` 免手工内存管理。

代价：pjsua2 的媒体管线有既定契约（见 §4），必须严格满足，否则数据会静默丢失。

## 3. 总体架构

```
                 ┌──────────────────────────────────────────────┐
                 │              应用层 (unisip)                  │
                 │                                              │
   外部 PCM ────►│  AudioInjector ──┐        ┌── AudioTap ──────┼───► 外部 PCM
   外部 YUV ────►│  VideoInjector ──┤        ├── VideoTap ──────┼───► 外部 YUV
                 │                  │        │                  │
                 │            ┌─────▼────────▼─────┐            │
                 │            │   pjsua2 Endpoint  │            │
                 │            └─────┬────────┬─────┘            │
                 └──────────────────┼────────┼──────────────────┘
                                    │        │
                        ┌───────────▼──┐  ┌──▼────────────┐
                        │ 音频会议桥    │  │ 视频会议桥     │
                        │ (pjmedia_conf)│  │ (vid_conf)    │
                        └───────┬──────┘  └──┬────────────┘
                                │            │
                    ┌───────────▼──┐  ┌──────▼────────┐
                    │ 音频 stream  │  │ 视频 stream    │
                    │ G.711/Opus   │  │ H.264          │
                    └───────┬──────┘  └──────┬────────┘
                            │                │
                            └────────┬───────┘
                                     │ SIP / RTP
                            ┌────────▼────────┐
                            │ Zoom / 腾讯会议  │
                            └─────────────────┘
```

## 4. 媒体桥的硬契约（这是整个方案最容易踩坑的地方）

以下全部来自 pjproject 2.15.1 源码核实，不是推测。

### 4.1 音频会议桥：会自动重采样，但 ptime 要整除

`pjmedia/src/pjmedia/conference.c` 的 `pjmedia_conf_add_port()` / `connect_port()`：

- **采样率不需要相同**。端口采样率与桥不同时，`add_port` 会自动为该端口创建
  rx/tx `pjmedia_resample`（`conference.c:480-511`）。所以 8k 的 G.711 和 48k 的
  Opus 可以共存于同一个桥。
- **必须一致**：`fmt.id`（都要是 `PJMEDIA_FORMAT_PCM`）、`avg_bps`、`channel_count`。
  不一致时 `connect_port` 返回 `PJMEDIA_ENOTCOMPATIBLE` / `PJMEDIA_ENCCHANNEL`。
- **ptime 必须相等或整数倍**，否则 `add_port` 直接返回 `PJMEDIA_ENCSAMPLESPFRAME`
  （`conference.c:2769`）。

> 注意：`conf_switch.c`（APS-Direct 交换板）确实要求 `fmt.id`/`clock_rate`/
> `channel_count` 全等，但它只在 `PJMEDIA_CONF_USE_SWITCH_BOARD=1` 时启用，
> pjsua 默认是 0。所以默认路径是 `conference.c`，可以重采样。

**结论**：我们的 PCM tap 端口按桥参数创建即可 —— `clock_rate = media_cfg.clockRate`
（默认 16000）、`channelCount = 1`、`frameTimeUsec = audioFramePtime*1000`（默认 20000）、
16 bit。这样和桥完全一致，连重采样都不触发，延迟最低。若外部 PCM 是 48k，
在应用层用 `pjmedia_resample` 自己转，不要依赖桥的隐式重采样（那会引入额外缓冲）。

### 4.2 视频会议桥：时钟驱动，帧长必须精确

`pjmedia/src/pjmedia/vid_conf.c` 的 `on_clock_tick()`：

- 桥有自己的时钟，周期 `1000000 / opt.frame_rate` 微秒（默认 25fps → 40000us）。
- 每个 tick 对每个 sink：先调 `src->get_frame()` 到一个**预分配好 `get_frm_size` 的
  缓冲**，然后 **`src->got_frame = (frame.size == get_frm_size)`**，
  只有 `got_frame` 为真才 `render_src_frame()`，否则送空帧保活。
- sink 端**无条件** `put_frame()`（零长帧 = 保活，不产生画面）。

**结论**：自定义视频 source 端口的 `get_frame()` **必须**返回 `frame.size`
恰好等于 `get_frm_size` 的完整帧，多一字节少一字节都会被判为无帧而丢弃。
这条不满足时的现象是"端口连上了但远端永远是黑屏/卡住"，非常难查。

### 4.3 视频 tag 端口用 `VideoMedia` 子类，不要自己造 `pjmedia_port`

`pjsua2` 的 `VideoMedia::registerMediaPort(MediaPort port, pj_pool_t* pool)` 是
`protected`，子类可以直接调，内部走 `pjsua_vid_conf_add_port()`。
`MediaPort` 就是 `pjmedia_port*`，所以子类自己 `PJ_POOL_ZALLOC` 一个 `pjmedia_port`
并挂 `get_frame`/`put_frame` 即可，然后 `registerMediaPort()` 注册进视频桥。

注意 `VideoMedia::registerMediaPort` 要求 `id == PJSUA_INVALID_ID`（未被占用），
且 `pool` 必须非空。注销用 `unregisterMediaPort()`。

### 4.4 pjsua 的 RX 视频管线：**无窗口也必须要 render 设备**

这是 headless 部署的**最大陷阱**。`pjsua_vid.c` 的 `pjsua_vid_channel_update()` 里，
只要 SDP 协商出 `PJMEDIA_DIR_DECODING`，就会**无条件**调用 `create_vid_win()`：

```c
if (si->dir & PJMEDIA_DIR_DECODING) {
    ...
    status = create_vid_win(PJSUA_WND_TYPE_STREAM, &media_port->info.fmt,
                            call_med->strm.v.rdr_dev, ..., &wid);
```

而 `create_vid_win()` 会真的去 `pjmedia_vid_port_create()` 一个
`PJMEDIA_DIR_RENDER` 的设备。`acc->cfg.vid_in_auto_show`（即
`autoShowIncoming`）只决定窗口是否**显示**，不决定是否**创建**。

所以在没有显示设备的 Linux 服务器上，必须注册一个**自定义视频设备工厂**，
提供至少一个 RENDER 设备（丢弃所有帧、不输出任何东西）。工程里就是
`NvNullVidDev`（`src/media/null_vid_dev.cpp`）。

同理，TX 方向要送外部 YUV，需要一个 CAPTURE 设备。`PJMEDIA_VIDEO_DEV_HAS_CBAR_SRC`
默认开着，但彩条不是我们要的数据。所以同一个工厂再提供一个 **CAPTURE 设备**，
`get_frame()` 从环形缓冲取外部注入的 YUV。

### 4.5 音视频的 RX slot / TX slot 怎么拿

- 音频：`Call::getAudioMedia(idx)` 直接返回 `AudioMedia`（内含 conf slot）。
- 视频解码端口：`Call::getDecodingVideoMedia(idx)`（可能无效，取决于是否协商出 RX）。
- 视频编码端口：`Call::getEncodingVideoMedia(idx)`。
- 这两个都要等 `onCallMediaState` 里 `ci.media[idx].status == PJSUA_CALL_MEDIA_ACTIVE`
  之后再取，并且 **`onCallMediaState` 里拿到的 `VideoWindow` 不能假设存在**。

拿到 `VideoMedia` 之后 `VideoMedia::startTransmit()` 就是
`pjsua_vid_conf_connect()`，直接把解码端口连到我们的 tap 端口；把我们的 source
端口连到编码端口就是注入。

## 5. 各模块设计

### 5.1 `AsyncRingBuffer<T>`（`src/core/ring_buffer.hpp`）

- 单生产者单消费者即可满足音频/视频注入与抽取。
- 音频：`float` 或 `int16` 采样；视频：整帧 YUV420P（含宽高）。
- **视频必须按整帧入队**，不能按字节流，否则 `get_frame` 拿不到完整帧。
- 满了丢**最旧**帧（实时优先），空了返回静音帧 / 上一帧（或黑帧），never block。
  会议场景宁可丢数据也不能卡住媒体线程。

### 5.2 `PcmAudioPort`（`src/media/audio_port.{hpp,cpp}`）

继承 `pjua2::AudioMediaPort`：

```cpp
class PcmAudioPort : public pj::AudioMediaPort {
public:
    void onFrameRequested(pj::MediaFrame& f) override; // TX: 取外部 PCM
    void onFrameReceived (pj::MediaFrame& f) override; // RX: 送外部 PCM
};
```

- `onFrameRequested` 里 `frame.buf.assign(...)` 填满，`frame.type = PJMEDIA_FRAME_TYPE_AUDIO`。
  注意 `pjsua2` 的 `get_frame` 会 `frame->size = PJ_MIN(frame_.buf.size(), frame_.size)`
  （`media.cpp:325`），所以 buf 必须填够。
- `onFrameReceived` 直接拿到会议桥混好的 PCM。
- 创建的格式必须按 §4.1 对齐桥参数。

### 5.3 `YuvVideoSource` / `YuvVideoSink`（`src/media/video_port.{hpp,cpp}`）

两个 `VideoMedia` 子类，各自持有一个 `pjmedia_port`：

- `YuvVideoSource`：`get_frame` 从环形缓冲取一帧完整 I420；没有新帧时返回
  `PJ_EPENDING`（或返回上一帧/黑帧，配置可选）。**必须**保证 `frame->size == get_frm_size`。
- `YuvVideoSink`：`put_frame` 把收到的 I420 帧推给回调。

关键：`pjmedia_port_info_init2(&port->info, ..., PJMEDIA_SIG_CLASS_PORT_VID_...,
PJMEDIA_DIR_ENCODING_DECODING, &fmt)`，`fmt` 的 `det.vid.size` 和 `fps` 要和
视频桥/编码器协商的一致，否则 `get_frm_size` 会对不上。

### 5.4 `NvNullVidDev`（`src/media/null_vid_dev.{hpp,cpp}`）

自定义 `pjmedia_vid_dev_factory`，提供两个设备：

| 设备 | 方向 | 行为 |
| --- | --- | --- |
| `unisip-capture` | `PJMEDIA_DIR_CAPTURE` | `has_callback=0`（passive），`get_frame` 从注入队列取 YUV；无数据返回黑帧 |
| `unisip-render` | `PJMEDIA_DIR_RENDER` | `put_frame` 直接丢弃（或转给 tap） |

`has_callback` 必须是 `PJ_FALSE`：这样 `pjmedia_vid_port` 会走 passive 分支并用
自己的时钟拉帧（`vid_port.c:597`），正好是我们要的"按 25fps 稳定出帧"。
如果设成 `PJ_TRUE`，我们还得自己起线程按 40ms 推帧，没必要。

注册时机：`pjsua2::Endpoint::libCreate()` 之前调
`pjmedia_vid_dev_subsys_init()` + `pjmedia_vid_register_factory()`，
因为 pjsua 的 `pjsua_vid_subsys_init()` 会再调一次 subsys_init（引用计数，
安全），但注册工厂必须在 pjsua 枚举设备之前完成。
更稳的做法是在 `libCreate()` 之后、`libInit()` 之前插入，见实现。

渲染设备存在之后，`create_vid_win()` 就能成功，pjsua 的 RX 管线打通；
我们再把这个 render 的解码端口连到自己的 tap 端口取裸 YUV。

### 5.5 `SipClient` / `MeetingCall`（`src/sip/`）

- `Account` 子类：`onRegState`、`onIncomingCall`（可选，做被叫）。
- `Call` 子类：`onCallState`、`onCallMediaState`。
- `onCallMediaState` 里做全部端口接线（音频双向、视频双向）。
- 拨号串：`sip:3786582316*654321@host:5060` —— `*` 是会议号与密码的分隔符，
  **不要**做 URL 转义，否则 `*` 会变成 `%2A` 导致入会失败（东风案例已确认）。

## 6. 目录结构

```
unisip/
├── CMakeLists.txt
├── cmake/
│   └── FindPJProject.cmake
├── docs/
│   └── architecture.md          ← 本文件
├── include/unisip/
│   ├── core/ring_buffer.hpp
│   ├── media/audio_port.hpp
│   ├── media/video_port.hpp
│   ├── media/null_vid_dev.hpp
│   ├── sip/sip_client.hpp
│   └── config.hpp
├── src/
│   ├── core/ring_buffer.cpp
│   ├── media/audio_port.cpp
│   ├── media/video_port.cpp
│   ├── media/null_vid_dev.cpp
│   ├── sip/sip_client.cpp
│   └── main.cpp
├── third_party/pjproject/       ← 已编译
└── tools/
    └── pcm_yuv_io.md            ← 裸数据的文件格式约定
```

## 7. 构建

Linux（部署目标）：

```bash
# pjproject 需要 ALSA 头文件；视频用 v4l2 但我们可以关掉，用自定义设备
./configure --prefix=/usr/local \
    --disable-sdl --disable-qt --disable-ffmpeg \
    --enable-v4l2=0
```

`--disable-ffmpeg` 会去掉 ffmpeg 视频设备（我们不需要）和 ffmpeg 编解码器。
**但 H.264 编解码必须有**，二选一：
- `--with-openh264=/path` （推荐，纯软编，无 license 问题）
- `--with-ffmpeg=/path` （用 ffmpeg 的 libavcodec）

macOS（仅本地编译验证）：

```bash
./configure --with-ffmpeg=/opt/homebrew/opt/ffmpeg --disable-sdl --disable-qt \
    --disable-openh264
```

## 8. 验证路径

1. 单元级：本地 SIP 回环（同一台机器起两个实例，互相拨），验证 PCM/YUV 双向。
2. 设备级：`pjsua` 命令行工具入会，抓包确认 SDP 协商。
3. 会议级：接 Zoom/腾讯会议，验证合流画面和声音。

## 9. 待确认（需要用户输入）

- Zoom / 腾讯会议的具体入会域名与账号体系（CRC / SIP 网关地址）。
- 目标分辨率与帧率（会议侧通常 720p@25 或 1080p@15）。
- 单进程并发路数（决定 `PJSUA_MAX_CALLS` 与端口数）。

**这几项不阻塞骨架开发**，端口都是运行时配置，先按 720p@25 / 16k 单声道开发。
---

## 10. 实测踩坑记录（2026-11-30，macOS arm64 编译验证）

这一节全部是**实际跑出来的**，不是推演。Linux 部署会碰到同样的前 5 条。

### 10.1 `PJMEDIA_HAS_VIDEO` 默认是 0，视频被编成空壳

pjproject 的 autoconf 会探测 `darwin_dev` / `v4l2_dev` 等视频设备并生成 `.o`，
但 `PJMEDIA_HAS_VIDEO` 默认值仍是 0，导致这些 `.o` 都是空模块。

判别方法：

```bash
ls -la pjmedia/lib/libpjmedia-videodev-*.a     # 正常 >100KB，坏的是 ~5KB
nm -g  pjmedia/lib/libpjmedia-videodev-*.a | grep -c " T "   # 坏的返回 0
```

修复：写 `pjlib/include/pj/config_site.h` 定义 `PJMEDIA_HAS_VIDEO 1` 等开关，
然后 **`make clean` 全量重编**（增量编译不会重编已有 `.o`）。

### 10.2 ffmpeg 7 被误判成旧版

`configure` 检查 `enum AVPixelFormat` 时用的编译命令没带 ffmpeg 的 include
路径，探测失败后退化成 `-DPJMEDIA_USE_OLD_FFMPEG=1`，于是
`converter_libswscale.c` 报 `incomplete type 'enum PixelFormat'`。

修复：configure 时显式传 include 路径：

```bash
./configure --with-ffmpeg=/opt/homebrew/opt/ffmpeg \
    CPPFLAGS="-I/opt/homebrew/include" LDFLAGS="-L/opt/homebrew/lib"
```

Linux 上 ffmpeg 头文件一般在 `/usr/include`，通常不会触发；若装在 `/usr/local`
或自建前缀，同样用 `CPPFLAGS` 传进去。

### 10.3 OpenSSL 头文件找不到

configure 探测到 OpenSSL 后编译 `ssl_sock_ossl.c` 失败。若不需要 TLS，
直接 `--disable-ssl`（注意**不是** `--disable-openssl`，后者是无效参数且只
打印 warning，容易误以为已生效）。

> 注意：Zoom/腾讯会议 SIP 网关可能要求 TLS。届时需要给 OpenSSL 传对
> `--with-ssl=DIR`，而不是禁用。

### 10.4 opus / vpx 的 include 路径没进 CFLAGS

`configure` 用 `CPPFLAGS` 探测到了 `opus/opus.h`，但没把 include 目录写进
`build.mak` 的 CFLAGS，编译 `pjmedia-codec/opus.c` 时报头文件找不到。

修复：利用 pjproject 官方的扩展点 `user.mak`（顶层 Makefile 有 `-include user.mak`）：

```make
EXTRA_INCLUDE_DIRS := /opt/homebrew/include /usr/local/include
PJ_EXTRA_CFLAGS := $(addprefix -I,$(wildcard $(EXTRA_INCLUDE_DIRS)))
CFLAGS += $(PJ_EXTRA_CFLAGS)
CXXFLAGS += $(PJ_EXTRA_CFLAGS)
```

### 10.5 CMake 侧两个必踩的坑

1. **必须定义 `PJ_AUTOCONF=1`**。pjlib 的 `config.h` 只有在这个宏存在时才会
   include 自动生成的 `compat/m_auto.h`，否则报
   `Endianness must be declared for this processor`。
2. **绝不能把 `pjmedia/include/pjmedia-videodev` 加进 `-I` 路径**。该目录下有个
   `errno.h`，会遮蔽系统 `<errno.h>`，导致整个 libc++ 报
   `use of undeclared identifier 'EINVAL'`。正确写法是
   `#include <pjmedia-videodev/videodev.h>`。

### 10.6 自定义视频设备工厂的注册时机（会 segfault / assert）

两个顺序错误都会崩：

| 做法 | 现象 | 原因 |
|---|---|---|
| `registerFactory(nullptr)` | segfault in `pj_pool_create`（地址 0x20） | `pjmedia_vid_dev_subsys_init()` 把 pool factory 原样存下，后续解引用空指针 |
| 在 `libInit()` **之前**注册 | assert `video_format_mgr_instance != NULL` | `pjsua_vid_subsys_init()` 先建 format_mgr / converter_mgr / vid_codec_mgr / vid_conf，最后才初始化 vid_dev 子系统 |

正确顺序：

```
libCreate()  →  libInit()  →  registerFactory(pjsua_get_pool_factory())  →  create(acc)  →  libStart()
```

`pjmedia_vid_dev_subsys_init()` 是引用计数的，`libInit()` 之后再调是安全的，
`pjmedia_vid_register_factory()` 会把驱动追加到已初始化的列表里。

### 10.7 少了 `libStart()` 导致媒体初始化 `PJ_EBUSY`

现象：`makeCall()` 返回成功，但日志里是

```
Error initializing media channel: Object is busy (PJ_EBUSY) [status=70011]
```

原因：`pjsua_media_channel_init()` 里有

```c
if (pjsua_get_state() != PJSUA_STATE_RUNNING) return PJ_EBUSY;
```

而 `PJSUA_STATE_RUNNING` 只在 `pjsua_start()` 里设置，pjsua2 对应 `Endpoint::libStart()`。
很多示例代码省略了这一步，因为它们的 `create()` 内部会处理；我们的调用顺序
要求显式调用。

正确的状态机日志应该是：

```
NULL --> CREATED --> INIT --> STARTING --> RUNNING
```

### 10.8 PCM 双向实测方法（可复现）

用 pjproject 自带的 `pjsua` 当对端，关键是 `--auto-loop`（把收到的音频原样回送）：

```bash
# 对端：6500 端口，空音频设备，自动接听，回环
pjsua --local-port 6500 --null-audio --auto-answer 200 \
      --id "sip:peer@127.0.0.1" --no-tcp --add-codec pcmu --auto-loop

# 被测端：注入 440Hz 正弦，抓回环后的 PCM
unisip --uri sip:peer@127.0.0.1:6500 --local-port 5095 \
       --pcm-in tone.pcm --pcm-out rx.pcm
```

判读 `rx.pcm`：

| 场景 | RMS | 峰值 |
|---|---|---|
| 对端不发声（`--null-audio` 无 loop） | ~0.9 | ~4 |
| 对端 `--auto-loop` | **~8218** | **~17423** |

注入源振幅是 12000，回来 RMS 8218 / 峰值 17423，证明
`pushTx → onFrameRequested → 会议桥 → RTP → 对端 → 回声 → onFrameReceived → 文件`
整条链路真实传输成功。

> 在 Linux 上跑对端时去掉 `--null-audio` 或改用 `--playback-dev`/`--capture-dev`
> 指向 `/dev/null` 之类；`--auto-loop` 是关键开关。

---

### 10.9 Linux 部署：`config_site.h` 被 configure 抢先建空（视频又变空壳）

移植到 Ubuntu 24.04 时，**同样的源码、同样的脚本，视频又变成 0 符号**：

```
libpjmedia-videodev-x86_64-unknown-linux-gnu.a  9028 bytes, 0 T symbols
```

原因不是脚本忘了写，而是**写入顺序被 `configure` 打乱**。`pjproject` 的
`configure` 在找不到 `config_site.h` 时会**主动创建一个空文件**。而构建脚本
当时的判断是：

```sh
if ! grep -q "UNISIP_CONFIG_SITE_H" "$SITE" 2>/dev/null; then
    # 写配置
fi
```

空文件让 `grep -q` 返回失败，看似会写入 —— 但只要 `configure` 在脚本写完之后
再跑一次（重跑、或失败重试），空文件就在，`grep` 在空文件上失败**和**在
「没有标记的正确文件」上失败长得一模一样，这个判断无法区分两种状态。

修法：**不再判断，直接覆盖**。配置内容抽到 `tools/config_site.h.template`，
脚本无脑 `cp` 并立即校验：

```sh
cp "$TEMPLATES/config_site.h.template" "$SITE"
if ! grep -q "PJMEDIA_HAS_VIDEO 1" "$SITE"; then
    echo "error: does not enable PJMEDIA_HAS_VIDEO" >&2; exit 1
fi
```

顺带消掉了另一类隐患：以前模板内容在脚本里以 heredoc 内嵌了一份，
`tools/` 下又有一份，两份会漂移。现在只有一份真源。

### 10.10 V4L2 默认必须关掉（`libv4l2.h` 找不到）

`config_site.h` 里按「Linux 就该开 V4L2」的思路写了：

```c
#if defined(__linux__)
#   define PJMEDIA_VIDEO_DEV_HAS_V4L2 1
#endif
```

编译直接失败：

```
../src/pjmedia-videodev/v4l2_dev.c:31:10: fatal error: libv4l2.h: 没有那个文件或目录
```

需要 `libv4l-dev` 才能编。但 unisip **根本不需要真实摄像头** —— 视频从我们
自己的设备工厂进，往我们自己的渲染设备出，部署目标是无声卡无摄像头的服务器。
为一个用不到的后端引入编译依赖是纯负担。

现在 `config_site.h.template` 里这段被 `#if 0` 包住，并写清了理由。真要从
`/dev/video*` 读帧时，自行打开即可。

### 10.11 CMake 的库名 glob 会静默连错库（最隐蔽的一个）

`find_pj_lib()` 原本这样找库：

```cmake
file(GLOB _found ".../lib/${basename}-*.a")
```

`basename` 是 `libpjmedia` 时，`libpjmedia-*.a` 同时匹配到：

- `libpjmedia-x86_64-unknown-linux-gnu.a`      ← 想要的
- `libpjmedia-audiodev-...a`
- `libpjmedia-videodev-...a`
- `libpjmedia-codec-...a`

`list(GET _found 0)` 取第一个，**排序结果决定连哪个**。于是：

- 想要 `libpjmedia`，实际连了 `libpjmedia-audiodev`
- 想要 `libpjsip`，实际连了 `libpjsip-simple`
- 想要 `libpj`，实际连了 `libpjlib-util`

表现是**一大堆看似无关的 undefined reference**：

```
undefined reference to `pjmedia_format_init_video'
undefined reference to `pjsip_param_clone'
undefined reference to `pjsip_rx_data_get_info'
```

`pjmedia_format_init_video` 明明在库里有（`nm` 能查到 5 处），却链接失败 ——
因为**那个库压根没上链接行**。

修法：先按已知 triple 精确拼路径，再退化为「排除其它库名前缀」的过滤，
绝不靠排序猜。

> 教训：链接错误不一定是「缺库」，也可能是「连错库」。用
> `grep 'libXXX-' build/CMakeFiles/unisip.dir/link.txt` 确认实际连的到底是哪一个。

### 10.12 文件系统异常导致 `[ -f ]` 判定失真

在 10.200.0.85 上出现过极不寻常的现象：

```sh
$ ls -la /path/pjproject/aconfigure     # 正常，365868 字节
$ [ -f /path/pjproject/aconfigure ]     # 失败
$ ls /path/pjproject/aconfigure         # "没有那个文件或目录"
$ ls /path/pjproject                    # 列表里明明有 aconfigure
```

**同一个目录里，只有 `aconfigure` 这一个条目无法用绝对路径访问**，其它文件
（`aconfigure.ac`、`build.mak.in`、`pjlib`）全部正常。重建该文件（`cp` 出新
inode）后立刻恢复。

不深究内核层原因（疑似目录项损坏），工程上的处理是**不把可用性押在单个文件上**：

```sh
if ! ls "$PJDIR/aconfigure.ac" >/dev/null 2>&1 ||
   ! ls "$PJDIR/build.mak.in"  >/dev/null 2>&1; then
```

同一类问题还导致 `nm ... | grep -q SYMBOL` 在符号**存在**时返回失败，构建末尾
误报 `pjmedia_format_init_video missing`。改成计数比较：

```sh
FMT_SYMS=$(nm -g ... | grep -c pjmedia_format_init_video || true)
if [ "${FMT_SYMS:-0}" -lt 1 ]; then
```

> 教训：在不明环境上，`grep -q` 的退出码和 `[ -f ]` 的结果都可能不可靠。
> 校验逻辑要么多路冗余，要么用计数/输出比较这类「有内容可核对」的方式。

### 10.13 全新 clone 才暴露：`libwebrtc` 被无条件依赖

上面所有验证都是在一个「已经成功构建过」的目录里做的，因此掩盖了一个问题：
**全新 clone 直接 `cmake` 会失败**。

```
CMake Error at CMakeLists.txt:92 (message):
  pjproject library 'libwebrtc' not found under
  .../third_party/pjproject/third_party/lib.  Build pjproject first.
```

但 pjproject **构建完全正常**。真正的原因是：`tools/build_pjproject.sh` 用
`--disable-libwebrtc`（混音桥不需要回声消除），所以 pjproject **根本不会生成**
`libwebrtc-*.a`；而 `CMakeLists.txt` 里那张第三方库清单是无条件遍历的：

```cmake
foreach(_base srtp resample gsmcodec speex ilbccodec g7221codec yuv webrtc)
    find_pj_lib(_lib "third_party" "lib${_base}")   # 找不到就 FATAL_ERROR
```

旧目录之所以能过，是因为那是我在 macOS 上编的另一套产物，`libwebrtc` 恰好在。

修法：先探测再决定，缺失就跳过并打印一行说明。

```cmake
file(GLOB _cand ".../third_party/lib/lib${_base}-*.a")
if(_cand)
    find_pj_lib(...)
else()
    message(STATUS "pjproject: lib${_base} not built, skipping")
endif()
```

> 教训：**验证必须在全新 clone 上做**。增量构建的旧目录会保留历史产物，
> 把「依赖了不该存在的东西」这类问题全部藏起来。这一条比它看起来重要得多 ——
> 前 12 条坑都在旧目录里被发现，唯独这条只有干净 clone 才现形。

### 10.14 退出时 `pjmedia_conf_remove_port` 断言（两个独立成因）

接真实会议时，呼叫和媒体都正常，**但进程退出时 SIGABRT**：

```
unisip: ../src/pjmedia/conference.c:1637: pjmedia_conf_remove_port:
  Assertion `conf && port < conf->max_ports' failed.
```

`pjsua_conf_remove_port()` 是**同步**的（`pjsua_aud.c:987`）：

```c
status = pjmedia_conf_remove_port(pjsua_var.mconf, (unsigned)id);
```

所以断言的含义很明确：**在 `pjsua_var.mconf` 已经为 NULL 之后还去移除端口**。
这背后其实是两个互不相关的错误，先后各犯了一次。

**成因一：不挂断就直接 `libDestroy()`。**

`~Call` 只删除 pjsua2 的包装对象，底层 pjsua call 仍在运行。于是
`libDestroy()` 拆除呼叫媒体时，调 `pjsua_conf_remove_port(call_med->conf_slot)`
（`pjsua_aud.c:583`），而会议桥已经先一步被销毁 → `conf == NULL`。

修法：`stop()` 里先 `hangup()`，并**轮询等待** `DISCONNECTED` 再继续销毁。

> 轮询必须在锁外做。`onCallState()` 在 pjsua 线程上跑、也要拿同一把
> `call_mutex_`，持锁睡眠会直接死锁。

**成因二：AudioPort 活过了 `libDestroy()`（自己写统计代码时踩的）。**

为了打印收发计数，`main()` 里写了：

```cpp
auto port = client.audioPort();   // shared_ptr，作用域到 main 结束
... 打印统计 ...
client.stop();                    // 内部 libDestroy()
return 0;                         // ← 这里 port 才析构
```

`port` 的析构发生在 `stop()` **之后**，此时 `pjsua_var.mconf` 已是 NULL，
`~AudioMediaPort` → `pjsua_conf_remove_port()` → 断言。

修法：把统计代码放进独立作用域，保证 `shared_ptr` 在 `stop()` 之前释放。

只要把这两处都修掉，退出就干净了 —— 这不是竞态，纯粹是顺序问题。

### 10.15 真实会议实测：`sip:123456@47.94.100.64`

上面的验证都是实例互拨。这里记录一次真实 SIP 网关的接入结果（Ubuntu
24.04，`10.200.0.85` → `47.94.100.64`）。

呼叫流程正常：

```
CALLING → EARLY → CONNECTING → CONFIRMED
SDP negotiation done: Success
Audio updated, stream #0: opus (sendrecv)
Video updated, stream #1: H264 (sendrecv)
```

**收**：32 秒内收到 PCM 1,027,200 字节（RMS 1012、峰值 20288、非零 92.4%，
是真人声而非静音），YUV 486 帧且多数帧亮度直方图丰富（真实画面）。

**发**：注入 660 Hz 正弦 + 纯色交替帧。仅凭我们自己的计数器（`tx=746 帧`）
还不足以证明发出去 —— 那只说明「我们把帧交给了编码器」。改用 RTCP 计数器：

```
rtp audio stream 0: tx=1505 pkt / 184 KB, rx=1487 pkt / 232 KB
rtp video stream 1: tx=3188 pkt / 60 KB,  rx=888 pkt / 638 KB
```

`txStat.pkt` 非零才真正说明 RTP 包离开了本机。

> 视频 tx 有 3188 包却只有 60 KB，是因为注入的是**纯色帧**，H.264 压得极狠
> （约 16 字节/帧）。如果是真实摄像头画面，这个比例会完全不同。

结论：`--pcm-in/--pcm-out/--yuv-in/--yuv-out` 四个方向在真实网关上成立。

> 注意 `--yuv-out` 输出的是**裸 I420**，30 秒就是 600+ MB。抓包时留意磁盘。

### 10.16 限制/优选 codec：G722 + H264

需求是「限制自己接收的语音，优先用 G722；视频优先用 H.264」。实现要点：

**音频**用 pjsua2 的 `codecEnum2()` + `codecSetPriority()` 就够了。注意
`pjsua_enum_codecs()` 内部走 `pjmedia_codec_mgr`（`pjsua_media.c:4602`），
**只列音频 codec**。

**视频没有等价的 pjsua2 API** —— pjsua2 只暴露了音频的枚举，`pjsua.h` 里也
只有 `pjsua_vid_codec_set_priority()` 而没有 `pjsua_vid_codec_get_info()`。
要枚举必须下到 pjmedia 层：

```cpp
pjmedia_vid_codec_mgr *mgr = pjmedia_vid_codec_mgr_instance();
pjmedia_vid_codec_info infos[32]; unsigned count = PJ_ARRAY_SIZE(infos);
pjmedia_vid_codec_mgr_enum_codecs(mgr, &count, infos, nullptr);
pjmedia_vid_codec_info_to_id(&infos[i], idbuf, sizeof(idbuf));   // "H264/..."
pjmedia_vid_codec_mgr_set_codec_priority(mgr, &id, prio);
```

> 注意 codec ID 的实际取值和直觉不同：G.722 在 pjmedia 里是 **`G722/16000/1`**
> （G.722 本身就是 16 kHz 采样），虽然 SDP 里按 RFC 3551 写作 `G722/8000`。
> 视频侧 `pjmedia_vid_codec_info_to_id()` 产出的是 `H264/100` 这类形式，不带
> 时钟率。所以匹配只能按 **"/" 之前的部分**（encoding name）做，不能整串比较。

**"限制" 的实现**：首选 codec 给 255，同类型其余 codec 设 0（禁用）。加
`--codec-fallback` 时改为设 1，保留连通性。`telephone-event` 单独保到 128 ——
否则会议里的 IVR 按键（RFC 4733）会失效。

效果（真实会议 `sip:123456@47.94.100.64`）：

| | 改之前 | 改之后 |
|---|---|---|
| audio offer | `RTP/AVP 96 97 98 99 3 0 8 9 100 120-123`（11 种） | `RTP/AVP 9 120`（G722 + DTMF） |
| video offer | `RTP/AVP 100 104 107 96`（H264/VP8/VP9/H263） | `RTP/AVP 100`（H264） |
| 协商结果 | opus + H264 | **G722 + H264** |

带宽可以互相印证：opus 时约 124 B/包（≈50 kbps），换成 G722 后
196 KB / 1255 包 = **159.9 B/包**，正是 G.722 的固定 64 kbps。

**另一个发现**：即使不传 `--yuv-in`，视频 RTP 依然在发 —— 我们的采集设备在
队列空时返回**黑帧**，编码器照常以 25fps 编码并发送（2266 包只有 26 KB，
黑帧压缩率极高）。这是有意的设计，避免视频流停发导致对端判定超时。

### 10.17 接收分辨率不跟随解码器（1080p 只部分满足）

需求「发送保持 720p、接收可以到 1080p」。发送侧没问题（采集设备就是 720p），
接收侧存在结构性问题。

pjsua 创建视频窗口时，传给渲染端口的格式是**解码端口当时的快照**：

```c
/* pjsua_vid.c:1220 */
status = create_vid_win(PJSUA_WND_TYPE_STREAM,
                        &media_port->info.fmt,   /* ← 快照，不是后续跟踪 */
                        call_med->strm.v.rdr_dev, ...);
```

而 pjproject 2.15.1 的 `pjsua_vid.c` 里**没有任何 `PJMEDIA_EVENT_FMT_CHANGED`
处理**（grep 无匹配）。后果是：解码器后来学到更大的分辨率，渲染端口也不会
重新协商，vid_conf 一直按旧尺寸转换。

实测两个反向案例：

| 场景 | 源分辨率 | 我们收到 | 结论 |
|---|---|---|---|
| 本地直连 | 1920×1080 | **720×480**（518,400 B） | 被钉在占位格式 |
| 真实会议 | 会议自适应 | 640×360（345,600 B） | 跟随成功 |

差别在于「窗口创建时机」：如果解码器在窗口创建前已经学到真实尺寸，就能拿到
原生分辨率；如果窗口先创建（拿到 720×480 这种编码器默认值），就永远停在
那里。所以**能否拿到 1080p 取决于竞态**，不可依赖。

诊断用的日志（排查这类问题必需，否则只有「收到多少字节」无从判断分辨率）：

```
video RX port opened at 576x384 I420, 15/1 fps          ← 创建时的占位格式
video RX first frame: 345600 bytes (port declared 345600)  ← 第一帧真实尺寸
video RX resolution changed: ...                        ← 中途变化时
```

修法需要给 pjproject 打补丁：订阅 `PJMEDIA_EVENT_FMT_CHANGED`，在回调里对渲染
端口调 `pjmedia_vid_port_change_format()` 并 `pjmedia_vid_conf_update_port()`。
这意味着要改 `third_party/pjproject` 源码，并让 `tools/build_pjproject.sh`
可重复地应用补丁（现在是每次重新 `git clone`，手改会被冲掉）。

### 10.18 启动失败路径的 pjlib 断言

端口被占用时启动失败，进程退出时又炸了一次：

```
bind() error: Address already in use [status=120098]
startup failed: pjsua_transport_create(...) error: Address already in use
unisip: ../src/pj/timer.c:726: schedule_w_grp_lock_dbg:
  Assertion `entry->cb != ((void *)0)' failed.
```

原因是 `libCreate()`/`libInit()` 部分成功后走了失败分支，析构时又调用了一次
`libDestroy()`。错误路径必须保证 `libDestroy()` 只调用一次。

> 相关运维细节：`pkill -x unisip` 发 SIGTERM 会走优雅停机（挂断 + 轮询等待），
> 期间 UDP 端口仍被占用，紧接着重启会 bind 失败。重启前要么等它退干净，要么
> 用 `pkill -9`。

### 10.19 编码分辨率由 codec param 决定，不是采集设备

这是本项目里最反直觉的一点，一开始直接踩坑。

改 `--width/--height` 只改了**采集设备**的格式，编码器完全不理它：

```
Encoding channel created 720x480 I420->H264 15/1(~15)fps   ← 编码器按编解码器默认值
Opening device unisip-cam for capture: ... size=720x480     ← 我们的 720p 被缩放到这里
```

`707x480@15` 是 H.264 编解码器参数的默认值。要控制发送分辨率必须改
`VidCodecParam::encFmt`：

```cpp
pj::VidCodecParam p = ep_.getVideoCodecParam(video_codec_id_);
p.encFmt.width = 1280; p.encFmt.height = 720;
p.encFmt.fpsNum = 25;  p.encFmt.fpsDenum = 1;
ep_.setVideoCodecParam(video_codec_id_, p);
```

`pjsua2` 只能通过 `codecEnum2()` 枚举**音频** codec，视频 codec 的 id 要自己从
`pjmedia_vid_codec_mgr_enum_codecs()` 拿（本项目存到 `video_codec_id_`，实测是
`H264/100` 这种带 PT 的形式）。

> 踩坑记录：`SipClient` 构造时**拷贝**了 `AppConfig`，而分辨率解析最初放在构造
> 之后，导致 `--tx-resolution 1080p` 根本没生效。命令行解析必须在构造之前完成。

### 10.20 pjmedia 会按对端声明的 H.264 level 压缩分辨率

即使 `encFmt` 设成 1280x720，实际编码出来的是 768x432。原因在
`pjmedia/src/pjmedia/vid_codec_util.c:674` 的 `pjmedia_vid_codec_h264_apply_fmtp`：

```c
mb   = CALC_H264_MB_NUM(vfd->size);
mbps = CALC_H264_MBPS(vfd->size, vfd->fps);
if (mb > fmtp.max_fs || mbps > fmtp.max_mbps) {
    find_highest_res(&fmtp, &vfd->fps, &r, &vfd->size, PJ_FALSE);   /* 降分辨率 */
}
```

`fmtp` 来自**远端 SDP 的 profile-level-id**（`param->enc_fmtp`，是远端对我们编码
方向的要求）。换算关系：

| 目标 | 宏块数 | 需要的 level |
|---|---|---|
| 640x360@25 | 920 | ≥ 2.2 |
| 1280x720@25 | 3600 | ≥ 3.1 |
| 1920x1080@25 | 8160 | ≥ 4.0 |

真实网关 `47.94.100.64` 在 answer 里给的是 `profile-level-id=42801e`（level 3.0，
max-fs=1620），所以 720p（3600）被降到 **768x432**，1080p 同样会被降。这与我们
自己的 offer 无关，改 `encFmt` 也没用。

突破办法是给 pjmedia 打补丁：`patches/pjproject/0001-skip-h264-level-downscale.patch`
把那段降分辨率改成可开关，开关通过环境变量 `UNISIP_IGNORE_H264_LEVEL=1` 传入，
命令行对应 `--force-tx-resolution`。补丁默认不生效，不设变量时行为和原版完全一致。

补丁由 `tools/build_pjproject.sh` 在构建前自动应用（`git apply`，失败则回退
`patch -p1`，已打过则跳过）。这一步必须放在脚本里：pjproject 目录是 gitignore 的，
手工改 `third_party/pjproject` 在下一次 clone 时会无声消失。

实测（`--force-tx-resolution`，真实网关）：

```
--tx-resolution 720p  -> Encoding channel created 1280x720  I420->H264 25/1(~25)fps
--tx-resolution 1080p -> Encoding channel created 1920x1080 I420->H264 25/1(~25)fps
```

720p 连跑 55 秒稳定（tx 4229 pkt，rx 461 pkt，无报错），1080p 连跑 32 秒稳定
（tx 12795 pkt / 223 KB，rx 2052 pkt / 1490 KB）。说明这个网关虽然宣告 level 3.0，
实际能接受 720p 和 1080p 的码流。

**注意**：这个开关是"信任对端能解"，不是保证。如果换成真的只支持 level 3.0 的
对端，强制高分辨率会导致它解码失败或直接丢帧，此时不加开关即可回到保守行为。

### 10.21 真实入会验证：720p 双向 + G.722.1（可复现记录）

```bash
./build/unisip --uri 'sip:123456@47.94.100.64' --local-port 5290 \
  --tx-resolution 720p --force-tx-resolution --rx-resolution 720p \
  --audio-codec g7221 \
  --pcm-in /tmp/tone.pcm --yuv-in /tmp/pat720.i420 \
  --pcm-out /tmp/rx.pcm --yuv-out /tmp/rx.yuv --log-level 4
```

协商结果与实测尺寸（日志原文）：

```
Audio updated, stream #0: G7221 (sendrecv)
Video updated, stream #1: H264 (sendrecv)
Opening device unisip-cam for capture:  size=1280x720 @25:1 fps   <- 发送真是 720p
video RX port opened at 1280x720 I420, 25/1 fps                    <- 接收上限 720p
video RX first frame: 608256 bytes                                 <- 实际收到 704x576
```

50 秒通话的收发计数：

| 方向 | 结果 |
|---|---|
| 发送音频 | G.722.1，2505 包 / 195 KB（约 32 kbps） |
| 发送视频 | H.264 1280x720@25，13791 包 / 1444 KB（约 231 kbps） |
| 接收音频 | G.722.1，2480 包 / 193 KB |
| 接收视频 | H.264 704x576@25，1734 帧（1084715904 字节，正好 1734×608256） |

**怎么判断"真的收到了"**（不靠肉眼，靠数据）：

- 视频：Y 均值 139 / 标准差 45~50（纯黑是 16/0，纯色标准差接近 0）；相邻帧
  平均 |dY| 在 0~5.8 之间跳动，说明画面有运动而不是冻结；色度 U=120 / V=132，
  接近中性 128，不是花屏。
- 音频：50.1 秒里 46% 的时间可听（RMS>200），最响的 100ms 窗口 RMS≈16000，
  能量集中在 300 Hz 附近（G300 达 3192），是典型语音频谱。
- **注入的 660/880 Hz 提示音没有回传**：全程 G660/G880 能量最高只有 104，远低于
  语音的 3000+。说明网关是 mix-minus，不会把我们自己的声音混回来——所以收到的
  音频确实来自会场其他参与者。

文件换算：`rx.pcm` 1603200 字节 = 801600 采样 = 50.1 秒 @16 kHz；`rx.yuv`
1054715904 字节 ÷ 608256 = 1734 帧整数，说明接收帧尺寸全程稳定在 704x576
（低于 720p 上限，按"只缩不放"原则原样收，没有放大）。

退出时日志里有一条 `pjsua_call_get_info ... INVITE session already terminated`，
是 pjsua2 在挂断后查询已终止呼叫的自打印，发生在 `PJSUA state changed:
CLOSING` 之前，之后正常销毁，不影响退出。

### 10.22 接收分辨率取决于我们声明的 H.264 level（结论修正）

最初收到 704x576，我先判断成"网关只配了 4CIF 档位"。这个结论是**错的**，真正的原因
在我们自己的 offer 里。

`--rx-resolution` 只做本地封顶并不够。SDP 里能表达"我能收多大"的只有 H.264 的
`profile-level-id` / `max-fs`，而 pjproject 把 `42e01e`（Baseline，level 3.0，
max-fs 1620）写死在 ffmpeg 编解码器的默认参数里（`ffmpeg_vid_codecs.c:302`），
我们从来没改过它。于是每次 offer 都在告诉网关："我最多只能收 1620 个宏块"。
网关很配合——按这个档位发 4CIF。

证据链：

| 观察 | 说明 |
|---|---|
| offer 恒为 `42e01e` | 默认参数，未随 `--rx-resolution` 变化 |
| answer 为 `42801e` / `428016`，且带 `max-fs=1584` | 1584 正好是 704x576 的宏块数，即"照你给的档位发" |
| offer 改成 `42e01f`（3.1）后 | answer 变 `42801f`，**接收帧立刻变成 1280x720** |
| `--rx-resolution 1080p` 声明 `640028`（4.0）后 | 网关仍只答 `64001f`（3.1）并发 720p |

同一个网关、同一个会议，唯一变量是我们声明的 level，结果就从 4CIF 变成 720p。
最后一行同时说明 **720p 是网关的上限**，与真实硬件设备入会显示 "720HP" 一致。

因此 `--rx-resolution` 现在有两个作用：本地缩放的上限，以及对外声明的 H.264 档位
（`h264_level_for()` 按 w/h/fps 取最小够用的 level）。想收多大的画面，就得先声明
自己收得下多大。

### 10.23 用 High Profile，而不是 Baseline

`42e01e` 里的 `42` 是 Baseline profile。真实设备入同一个会议显示 "720HP"，也就是
High profile（`64`）。网关会镜像我们声明的 profile，而 pjmedia 又会拿远端 fmtp
里的 profile_idc 去设置自己的编码器（`ffmpeg_vid_codecs.c:527`，遇到 baseline 就
显式切 `profile=baseline`）。所以：

- offer `42e01f`（Baseline 3.1）→ answer `42801f` → 双方都退到 Baseline，同码率下
  画质明显更差
- offer `64001f`（High 3.1）→ answer `64001f` → 编码器保持 High

level 表因此统一成 `64 00 <level>`（profile_idc 0x64 = High，约束位 0x00）。实测：
双向 720p、High profile、`Encoding channel created 1280x720`、接收 1008 帧
1280x720。

一个坑：**不要手工往 fmtp 里塞 `packetization-mode`**。pjmedia 自己会写这一项，
重复添加会生成畸形行 `packetization-mode=1;packetization-mode=1`。现在只替换
`profile-level-id`。

**补记**：把 level 声明修正之后，720p 不再需要 `--force-tx-resolution` 了。
720p = 3600 宏块，正好等于 level 3.1 的 max-fs，pjmedia 的降分辨率判断
（`mb > max_fs`）不成立，直接按 1280x720 编码。实测不带该开关也是
`Encoding channel created 1280x720`。这个开关现在只在"要发的尺寸超过协商到的
level"时才需要，例如向一个只答 level 3.1 的网关发 1080p。

### 10.24 发送分辨率可以自己定，码率不行

发送侧现在完全由我们决定，但只有分辨率/帧率/profile 是我们说了算，码率不是。

**能控制**：`VidCodecParam::encFmt` 里的宽高和帧率。实测三档都成立：

| `--tx-resolution` | 编码器实际输出 | 需要 `--force-tx-resolution` |
|---|---|---|
| 640p | 640x360 | 不需要 |
| 720p | 1280x720 | 不需要（3600 = level 3.1 的 max-fs） |
| 1080p | 1920x1080 | **需要**（8160 > 3600，对端只答 3.1） |

**不能控制**：码率。网关在 answer 里给 `b=TIAS:256000`，pjmedia 会拿它覆盖我们的
编码目标（`vid_stream_info.c`）：

```c
if (!enc_vfd->avg_bps || enc_vfd->avg_bps > bandw)
    enc_vfd->avg_bps = bandw * 3 / 4;      /* 256k -> 192k */
if (!enc_vfd->max_bps || enc_vfd->max_bps > bandw)
    enc_vfd->max_bps = bandw;              /* 256k */
```

所以即使设了更高的目标码率也会被压回来。实测量到 720p 发送约 226 kbps，正好在
256 kbps 的上限附近、高于 192 kbps 的目标值。

这也意味着：**1080p 在 256 kbps 预算下会比 720p 更糊**。能发不等于更好看，码率不
够时提分辨率只会摊薄每个像素的比特。

### 10.25 码率也是我们声明的——256 kbps 是 pjproject 的默认值

上一节说"码率不能控制"，这个结论同样**说早了**。真实设备能跑 967 kbps，说明网关
不是只肯给 256 kbps，而是**照着我们声明的带宽给**。

源头还是 pjproject 的硬编码（`ffmpeg_vid_codecs.c:298`）：

```c
{720, 480}, {15, 1}, 256000, 256000,    /* H.264 默认 720x480@15, 256kbps */
```

`max_bps` 被 `endpoint.c:891` 拿去生成 offer 里的 `b=TIAS`，于是我们一直在说
"我这条视频流只要 256 kbps"。网关把这个值原样抄回 answer，然后 pjmedia 用对端
TIAS 覆盖我们自己的编码目标（`vid_stream_info.c`，`avg = 3/4 × bandw`）。所以：
**声明 256k → 实际编码目标 192k → 实测约 226k**。整条链路上没人限制我们，是我们
自己写低了。

现在按分辨率给默认值，并可用 `--tx-bitrate` 覆盖：

| 分辨率 | 默认声明 | 编码器拿到 |
|---|---|---|
| 640p | 700 kbps | 525 kbps |
| 720p | 1300 kbps | 975 kbps |
| 1080p | 2500 kbps | 1875 kbps |

实测（720p，声明 1300 kbps）：

```
offer:  b=TIAS:1300000
answer: b=TIAS:1300000        <- 网关原样镜像
encoder: 975 kbps avg / 1300 kbps max
发送实测 ~512 kbps（测试图接近静态，用不满预算）
```

**接收侧也一起变好了**：同一段测试图，声明 256k 时接收约 182 kbps，声明 1300k
后接收约 **1269 kbps**。因为网关的编码器也是按我们声明的带宽配的。这一条比发送
码率更影响观感——之前觉得远处画面糊，根子在这里。

注意实际发送码率取决于画面复杂度：给 1300 kbps 的预算，静态测试图只用约 512
kbps，动态画面才会顶到预算附近。声明超过链路能力则可能引起丢包，用
`--tx-bitrate` 收敛即可。


---

## 音频编解码支持

pjmedia 自带的编码器全部可用，包括 G.711。默认 offer 里就有，只是优先级排在我们
偏好的三个之后。

| 编码 | 载荷类型 | 采样率 | 状态 |
|---|---|---|---|
| PCMU（G.711 µ-law） | 0 | 8 kHz | 内置，随 offer 发出 |
| PCMA（G.711 A-law） | 8 | 8 kHz | 内置，随 offer 发出 |
| G.722 | 9 | 16 kHz | 内置，随 offer 发出 |
| G.722.1 | 98/99 等 | 16/32 kHz | 需 `PJMEDIA_HAS_G7221_CODEC 1`（模板已开） |
| opus | 96 等 | 48 kHz | 内置 |
| GSM / iLBC / speex / L16 | 3 / 97 / 96 等 | 8~44.1 kHz | 内置，优先级最低 |

`codecEnum2()` 实际枚举到的顺序（构建机日志原文）：

```
speex/16000/1, speex/8000/1, speex/32000/1, iLBC/8000/1, GSM/8000/1,
PCMU/8000/1, PCMA/8000/1, G722/16000/1, G7221/16000/1, G7221/16000/1,
G7221/32000/1, G7221/32000/1, G7221/32000/1, opus/48000/2,
L16/44100/2, L16/44100/1
```

（G7221 出现多次是 pjmedia 的重复枚举，我们的优先级排序按编码名去重，不受影响。）

### 怎么指定

```bash
--audio-codec g7221,g722,opus     # 默认：按这个顺序给最高优先级
--audio-codec pcma,pcmu           # 强制走 G.711
--no-codec-fallback               # 关掉列表之外的编码，只用指定的
```

### 实测：强制 G.711 能通

```bash
./build/unisip --uri 'sip:123456@47.94.100.64' --local-port 5400 \
  --audio-codec pcma,pcmu --no-codec-fallback
```

```
audio preference applied: PCMU/8000/1=254, PCMA/8000/1=255
Audio updated, stream #0: PCMA (sendrecv)
网关 answer: m=audio 30368 RTP/AVP 8 120     <- 只剩 PCMA + telephone-event
rtp audio stream 0: tx=1105 pkt / 172 KB, rx=1100 pkt / 171 KB
```

22 秒里双向各约 172 KB，折算约 62 kbps，正是 G.711 的码率，说明媒体真的在流，
不是只协商成功。网关在 PCMU 和 PCMA 之间选了 PCMA。

**采样率**：G.711 是 8 kHz，而会议时钟默认 16 kHz（`--audio-rate 16000`），中间由
pjmedia 重采样，实测没有报错也没有告警。如果想要端到端不重采样，把
`--audio-rate 8000` 一起设上。

---

## 内容流（双流 / slides）支持分析

**结论：双流没有成功，看到的是 MCU 的降级混流。**

标准做法和我们实际拿到的，是两件不同的事，必须分开说：

| 层面 | 说法 |
|---|---|
| 标准 SIP | 屏幕共享走 BFCP（RFC 4582 楼层控制 + RFC 4583 SDP），并用 RFC 4796 的 `a=content:slides` 标注第二条视频 m-line，靠它指定接收屏幕流的端口。所以"接收内容需要 BFCP"这句话在标准层面是对的 |
| 实际部署 | 终端不支持 BFCP，或 NAT 没有 ALG 导致 content 端口不可达时，MCU 会把屏幕和视频**合流成一路**，用 SDP 里现有的 video 端口发出来。这是工程手段的降级，不是双流 |

我们遇到的是后者：`47.94.100.64` 这个网关把共享屏幕混进了主视频流，双流本身
**没有建立**。所以现在的状态是——

| 能力 | 现状 |
|---|---|
| 收到底有内容的画面 | **可以**，但它是一路混流 |
| 发送内容 | **可以**，用 `--yuv-in` 喂什么发什么；只是一路主视频 |
| 真正的双流（人像 + 内容两条独立流） | **没有成功**，需要 BFCP + `a=content`，且 content 端口要能被对端访问到 |

下面先讲理论上的缺口，再用实测数据说明这次实际走的是哪条路。

### 静态分析：pjproject 2.15.1 里没有 BFCP

内容共享在 SIP 会议里几乎都是 BFCP（RFC 4582 楼层控制 + RFC 4583 SDP），外加
RFC 4796 的 `a=content:slides` 标记第二条视频流。在整棵 pjproject 源码里：

```bash
grep -rn 'BFCP' --include='*.[ch]' .        # 0 处
grep -rn 'a=content\|content:slides' .      # 0 处
```

也就是说既没有楼层控制的状态机，也没有生成/解析 BFCP m-line 的代码。`pjmedia` 的
媒体类型枚举里有 `PJMEDIA_TYPE_APPLICATION`，但 pjsua 只在 dump 时打印它
（`pjsua_dump.c:259`），不会为它建立传输。

我们能做的只有"多条视频流"这一层：pjsua 的 `pjsua_call_setting.vid_cnt` 支持
多个视频 m-line（`pjsua_media.c` 里有完整的 `vid_cnt` 循环），所以理论上可以让
offer 里出现第二条 `m=video`。

### 实测：网关不接受第二条视频流

为此加了 `--video-streams <n>`（默认 1），用它向真实网关发一个带两条视频流的
offer：

```
我们的 offer:
  m=audio 4000 RTP/AVP 96 97 98 ...
  m=video 4002 RTP/AVP 100 96 107 104
  m=video 4004 RTP/AVP 100 96 107 104      <- 第二条

网关的 answer:
  m=audio 30358 RTP/AVP 98 120
  m=video 30118 RTP/AVP 100                <- 只剩一条
```

pjmedia 的协商结果直接印证：

```
Video updated, stream #1: H264 (sendrecv)
Video updated, stream #2:  (inactive)
```

第二条被整个丢掉（不是置 0 端口，是从 answer 里消失）。所以这个网关的内容流
不走"第二条视频 m-line"这条路，只能走 BFCP。

顺带在 answer 里看到两个非标准扩展，值得留意：

```
a=rtcp-fb:100 hxm-cc        <- 厂商自定义拥塞控制
a=res-neg                   <- 分辨率协商（大概替代 imageattr）
```

### 实测确认：这个网关就是单流内容（2026-12-03）

在会议 `883241` 里待了约 5 分钟，中途有人在会中共享屏幕，全程 `--log-level 5`。

**SDP 层面没有任何变化**：

```
re-INVITE / UPDATE 数量        0
m= 行总数                      4（我们 2 条 + 网关 2 条，始终 1 条视频）
BFCP / a=content / slides      0
```

**内容确实到了**：共享开始后抓到的画面是真的共享内容（由人眼确认），特征是
近灰度（Cb 129.5 / Cr 126.3，中性 128）、帧间差异仅 1.5~2.6 灰度级、6x8 亮度网格
呈 UI 布局（右下整条亮带 86~147、右上亮面板、中部偏暗）。约 3 分钟后第二次抓取，
画面仍是同一内容，说明共享持续期间主视频流一直是它。

**切换的旁证**：共享开始时网关连发 3 条 RFC 5168 媒体控制 INFO：

```xml
<media_control><vc_primitive><to_encoder><picture_fast_update/></to_encoder></vc_primitive></media_control>
```

`picture_fast_update` 就是关键帧请求——切换视频源后对端必须马上拿到 I 帧。时机吻合。

**所以**：双流协商没有发生，网关按上文说的降级策略把屏幕混进了主视频流。这不是
"这个网关不支持双流"，而是"对我们这个没有 BFCP 的端点，它选择了混流"——换成支持
BFCP 的终端，同一个网关大概率会开出第二条 content 流。

有两个后果值得记住：

1. **混流是 MCU 侧决定的合成方式**。我们看到的画面里可能已经包含了人像小窗（这次
   抓到的画面右上角就有一块异常亮的区域，很可能是人像 PiP），具体布局不受我们控制。
2. **SDP 里没有任何"当前是内容"的标记**（降级模式下网关不发 `a=content`），想靠画面
   特征反推不可靠，不建议依赖。

要拿到真正的双流，必须自己实现 BFCP 客户端并让 content 端口可达（NAT 场景下还要
处理 ICE/TURN 或依赖网关 ALG），这就是上面那张表里最后一行的工作量。


### 要支持内容流，缺什么

| 缺的东西 | 工作量 |
|---|---|
| BFCP 客户端（TCP 上的楼层请求/释放/状态机） | 大，pjproject 无参考实现 |
| SDP 里的 `m=application 9 TCP/BFCP` + `a=floorctrl/confid/userid/floorid` | 中，需绕开 pjmedia 的 SDP 生成 |
| 第二条 `m=video` + `a=content:slides` 标记 | 中，pjmedia 不建模该属性 |
| 把第二条视频流接到收流/发流通道 | 中，我们的 `null_vid_dev` 目前只处理一条 |
| 网关是否真的对第三方 SIP 端点开放 BFCP 内容 | **未知，需向厂商确认** |

最后一条是前提。在没确认之前投入做 BFCP 风险很大——很可能做完发现网关只对自家
客户端开放内容通道。

### 建议的下一步（成本最低的先做）

**观察真实的内容共享**。我们的日志在 `--log-level 5` 下会打印完整 SDP，所以只要
在有人共享内容的时候入会待着，看网关会不会发 re-INVITE / UPDATE，以及里面出现的是
`m=application ... BFCP` 还是第二条 `m=video`。这一步不需要写任何代码，却能把
"网关到底怎么表达内容流"这个前提确定下来。

拿到那个 SDP 之后再决定要不要做 BFCP，以及做到什么程度。


---

## 从零构建验证（可复现性）

要求是：换一台机器、重新 clone、重新编译，当前所有改动都能恢复。2026-12-02 在
Linux 构建机上实测通过。

```bash
git clone git@github.com:weihongqin163/unisip.git /tmp/fresh-unisip
cd /tmp/fresh-unisip
./tools/build_pjproject.sh                                  # clone 2.15.1 + 打补丁 + 全量编译
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j32
```

| 检查项 | 结果 |
|---|---|
| 补丁是否自动应用 | `grep -c UNISIP_IGNORE_H264_LEVEL` = 2 |
| G.722.1 是否编进去 | `config_site.h` 有 `PJMEDIA_HAS_G7221_CODEC 1`，`libpjmedia-codec.a` 里有 `T pjmedia_codec_g7221_init` |
| 二进制 | 10.8 MB，`--help` 列出全部 4 个新视频参数 |
| 音频协商 | `Audio updated, stream #0: G7221 (sendrecv)` |
| 视频协商 | offer `64001f` ↔ answer `64001f`（High / level 3.1） |
| 发送尺寸 | `Encoding channel created 1280x720` |
| 接收尺寸 | 首帧 1382400 字节 = 1280x720 |
| 带宽声明 | `b=TIAS:1300000`（默认 1300 kbps） |
| 工作区 | `68dc064`，`git status` 干净 |

能够复现的关键是**改动都落在仓库里，而不是散落在被忽略的目录**：

| 仓库里的东西 | 作用 |
|---|---|
| `patches/pjproject/0001-skip-h264-level-downscale.patch` | 唯一一处对 pjproject 源码的修改 |
| `tools/config_site.h.template` | 视频开关、G.722.1 开关、混音桥配置 |
| `tools/user.mak.template` | 编译选项 |
| `tools/build_pjproject.sh` | 固定 2.15.1、自动 clone、自动打补丁、`make clean` 后全量编译 |

`third_party/pjproject` 和 `build` 是按上表重新生成的产物，所以不进仓库。
脚本在 `make` 之前总是先 `make clean`，因此 `config_site.h` 这类头文件改动一定会
生效（pjproject 不跟踪头文件依赖，增量编译会静默保留旧目标文件，G.722.1 那次就是
这么被骗过去的）。

**依赖不在仓库里，需要宿主机自备**：gcc/clang、cmake、`libavcodec-dev`（或
`libopenh264-dev`）用于 H.264、`libssl-dev`（走 TLS 时）、以及 clone pjproject 时
到 github 的网络。缺少 H.264 后端时脚本会打印警告而不是静默产出无视频的二进制。


---

## TODO/Optimizing

使用 `--tx-bitrate` 时有两件事必须记住，它们不是 bug，是这个协商模型的固有性质。

### 1. 声明的是上限，不是实际码率

`--tx-bitrate` 写进 `b=TIAS` 和 `encFmt.max_bps`，是**预算**而不是恒定输出。编码器
按画面复杂度决定实际用多少：静态画面给 1300 kbps 预算也只发约 512 kbps，动态画面
才会接近顶到预算。

所以：

- 设了 2000 不等于就在发 2000，看实测计数（心跳日志里的 `rtp video stream`）。
- 觉得画质不够时，先确认是"预算不够"还是"实际没吃满预算"，两者的处理方向相反。
- 反过来，声明值超过链路能力不会自动降码率，会直接丢包，需要用 `--tx-bitrate`
  往下收。

### 2. 码率声明同时影响接收

网关拿我们声明的 `b=TIAS` 去配置它自己的编码器，所以调低 `--tx-bitrate` 会把收到的
画面一起调糊。实测同一段测试图：声明 256 kbps 时接收约 182 kbps，声明 1300 kbps
时接收约 1269 kbps（7 倍差距）。

**这是有意保留的设计**。理论上可以拆成"发送预算"和"接收期望"两个独立声明，但那要
手工改写 SDP 的 `b=TIAS`，偏离标准协商行为，而且大多数网关本来就按同一个值配置
双向。所以决定不拆：需要降带宽时整条流一起降，语义更一致，也更容易解释。
