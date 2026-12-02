# unisip

通过 SIP 协议加入 Zoom / 腾讯会议等支持 SIP 入会的会议，并在这条链路上做
**裸数据双向收发**：

- 把会议合流后的音频取出来，交给上层的是 **裸 PCM**（16-bit LE，16 kHz 单声道）；
- 把会议合流后的画面取出来，交给上层的是 **裸 YUV**（I420）；
- 反过来，把外部产生的 **PCM / YUV** 注入到会议里。

部署目标是 Linux 服务器，无图形界面、无独立声卡。

---

## 为什么是自己写而不是用现成方案

| 需求 | 现成 SIP 客户端 | unisip 的做法 |
|---|---|---|
| 取合流音频裸数据 | 大多只给扬声器输出 | `AudioMediaPort` 挂在 pjsua 会议桥上，`onFrameReceived` 直接拿到混音结果 |
| 注入裸音频 | 需要虚拟声卡 | 同一个端口的 `onFrameRequested` 被会议桥按帧拉取，写 ring buffer 即可 |
| 取解码后 YUV | 一般只渲染到窗口 | 自定义 `pjmedia` 视频设备工厂，渲染设备的 `put_frame` 就是解码后的 I420 |
| 注入 YUV | 需要虚拟摄像头 | 同一个工厂里的采集设备，pjsua 自动把采集端口接到编码器 |
| 无图形界面 | 崩在创建窗口 | 渲染设备由我们的工厂提供，不依赖 X11/Wayland |

核心难点是**无头环境下的视频**。pjsua 在 SDP 协商出 `PJMEDIA_DIR_DECODING` 后
会**无条件**调用 `create_vid_win()`，即使 `autoShowIncoming = false` 也只是把窗口
隐藏，设备仍然要真的打开。所以必须自己提供视频设备工厂。

---

## 目录结构

```
unisip/
├── CMakeLists.txt
├── docs/architecture.md          # 设计文档 + 实测踩坑记录
├── include/unisip/
│   ├── config.hpp                # 音频/视频/SIP 参数
│   ├── core/ring_buffer.hpp      # 无锁 SPSC 音频环 + 整帧视频队列
│   ├── media/
│   │   ├── audio_port.hpp        # PCM 抽出/注入
│   │   └── null_vid_dev.hpp      # 自定义视频设备工厂
│   └── sip/sip_client.hpp        # Endpoint / Account / Call
├── src/
│   ├── main.cpp
│   ├── media/{audio_port,null_vid_dev}.cpp
│   └── sip/sip_client.cpp
└── tools/
    └── build_pjproject.sh        # 一键构建开了视频的 pjproject
```

---

## 构建

### 1. 编译 pjproject

**不要跳过这一步走系统包管理器的 pjproject**：发行版预编译的版本
`PJMEDIA_HAS_VIDEO` 基本是 0，视频设备库是空壳，症状是链接失败或运行时
拿不到任何 YUV。

```bash
git clone --depth 1 --branch 2.15.1 \
    https://github.com/pjsip/pjproject.git third_party/pjproject

./tools/build_pjproject.sh
```

脚本会：写 `config_site.h` 打开视频 → 写 `user.mak` 补第三方 include 路径 →
configure → **clean** 全量编译 → 校验视频符号真的存在。

依赖（Debian/Ubuntu）：

```bash
sudo apt install build-essential cmake pkg-config \
    libasound2-dev libssl-dev \
    libopenh264-dev        # 或 libavcodec-dev，二选一，用于 H.264
```

### 2. 编译 unisip

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

产物：`build/unisip`。

---

## 运行

```bash
./build/unisip \
    --uri "sip:3786582316*654321@zoomcrc.com" \
    --pcm-in  /tmp/mic.pcm \
    --pcm-out /tmp/mix.pcm \
    --yuv-in  /tmp/cam.i420 \
    --yuv-out /tmp/mix.i420
```

| 参数 | 说明 |
|---|---|
| `--uri` | 入会地址，格式 `sip:<会议号>*<密码>@<域名>` |
| `--registrar` / `--user` / `--password` | 需要注册鉴权时使用 |
| `--local-port` | 本地 SIP 监听端口，默认 5060 |
| `--pcm-in` | 注入会议的 PCM（16-bit LE，与 `--audio-rate` 一致） |
| `--pcm-out` | 会议合流后的 PCM 输出（追加写） |
| `--yuv-in` | 注入会议的 I420 帧（严格 `w*h*3/2` 字节/帧） |
| `--yuv-out` | 会议解码后的 I420 输出（追加写） |
| `--audio-rate` / `--width` / `--height` / `--fps` | 媒体格式，默认 16000 / 1280 / 720 / 25 |
| `--audio-codec` | 音频 codec 优先级列表，默认 `G722`；其余默认**禁用** |
| `--video-codec` | 视频 codec 优先级列表，默认 `H264` |
| `--codec-fallback` | 其余 codec 改为低优先级保留（不满足首选时仍可接通） |
| `--listen` | 只应答入站呼叫，不主动拨号 |

> **`*` 不要做百分号转义**。`sip:123*456@host` 里的 `*` 是会议号和密码的
> 分隔符，写成 `%2A` 会直接入会失败。

`--pcm-in` / `--yuv-in` 目前从文件循环读取并按实时节奏推入，这是一个开发
用的验证通道；接真实上游时把 `AudioPort::pushTx()` 和
`NullVidDevHost::pushTxFrame()` 换成你自己的数据源即可，接口是线程安全的。

---

## 作为库使用

`src/main.cpp` 只是一个演示驱动。核心接口：

```cpp
unisip::SipClient client(cfg);
client.start();

// 会议 -> 你（合流后的裸 PCM）
client.audioPort()->setRxCallback([](const void* pcm, size_t n) { /* ... */ });

// 你 -> 会议
client.audioPort()->pushTx(pcm_ptr, pcm_bytes);

// 视频同理，走 NullVidDevHost 单例
unisip::NullVidDevHost::instance().setRxCallback(
    [](const void* i420, size_t n) { /* ... */ });
unisip::NullVidDevHost::instance().pushTxFrame(i420_ptr, i420_bytes);

client.dial();
```

---

## 验证

`docs/architecture.md` 第 10 节记录了所有实测踩过的坑（`PJMEDIA_HAS_VIDEO`
空壳、ffmpeg 版本误判、OpenSSL 头文件、视频工厂注册时机、`libStart()` 缺失等），
以及可复现的 PCM 双向验证方法。

全部四个方向都已在 **Ubuntu 24.04 x86_64** 上端到端跑通（两个 unisip 实例
互拨，不使用任何现成 pjsua 对端）：

| 方向 | 参数 | 实测结果 |
|---|---|---|
| 注入 PCM | `--pcm-in` | 注入 440 Hz 正弦，对端捕获 **437.8 Hz**（过零率估算），RMS 8576 |
| 抽取 PCM | `--pcm-out` | 25 秒收到 803,200 字节，非零样本 99.6% |
| 注入 YUV | `--yuv-in` | 注入黑白交替帧，对端还原出 `235/16/128` 亮度序列 |
| 抽取 YUV | `--yuv-out` | 45 整帧 × 1,382,400 字节，H.264 `sendrecv` |

视频用的判据不是「有没有字节」，而是**注入内容能否在对端被认出来**：喂进去
的偶数帧近白（Y=235）、奇数帧近黑（Y=16），接收端解出来的亮度序列是
`235, 128, 16, 16, 128, 235, ...` —— 图案完全对应，说明裸 YUV 是逐帧透传的，
而不是黑屏占位。

设备选择也在运行时日志里得到确认：

```
[unisip] audio wired on media 0 (tx/rx both directions)
[unisip] video RX window 0 -> unisip-sink device
[unisip] video TX: unisip-cam device feeds encoder
```

即 pjsua 确实把解码结果送进了我们自己的 `unisip-sink`，编码器也确实从
`unisip-cam` 拉帧。

---

## 待确认

以下不阻塞开发（都是运行时参数），但会影响默认值：

- Zoom CRC / 腾讯会议 SIP 网关的具体域名与鉴权方式；
- 会议侧目标分辨率与帧率；
- 单进程并发入会路数（影响 `PJSUA_MAX_CALLS` 与端口规划）。