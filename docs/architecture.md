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
