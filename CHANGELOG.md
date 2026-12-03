# 更新日志

本文件记录 unisip 的版本变更。格式参考 [Keep a Changelog](https://keepachangelog.com/zh-CN/1.1.0/)，
版本号遵循 [语义化版本](https://semver.org/lang/zh-CN/)。

## [未发布]

暂无。

## [1.0.0] - 2026-12-03

首个可用版本：通过 SIP 加入 Zoom / 腾讯会议等支持 SIP 入会的会议，输入端喂原始
PCM 和 I420，输出端拿回混音 PCM 和解码后的 I420。

### 新增

**媒体**
- 四路数据通路：`--pcm-in` / `--pcm-out` / `--yuv-in` / `--yuv-out`，全部是裸流，
  不依赖调用方做任何编解码。
- 视频收发统一 H.264，编码器尺寸由 SDP 参数决定而非采集设备，因此
  `--tx-resolution` 能精确控制发送分辨率。
- 接收分辨率在 sink 侧封顶（`--rx-resolution`，默认 720p）：大画面用双线性缩小，
  小画面保持原样，只缩不放。
- 分辨率可用名字指定：`720p` → 1280x720、`1080p` → 1920x1080、`640p` → 640x360；
  `--width` / `--height` 作为精确覆盖。
- 音频优先级 `g7221,g722,opus`（默认），G.711 / PCMA / PCMU 常驻低优先级备选，
  可随时用 `--audio-codec` 调整。
- `--tx-bitrate` 控制对外声明的带宽（写入 `b=TIAS`），默认按分辨率取
  700 / 1300 / 2500 kbps。
- `--force-tx-resolution`：对端声明的 H.264 level 偏低但仍能解码时，强制按请求
  分辨率编码。
- `--video-streams`：可让 offer 携带多条视频 m-line（内容流探测用，默认 1）。

**观测**
- 5 秒一次 RTP 收发心跳：`rtp video stream 1: tx=N pkt / N KB, rx=...`。
- 视频端口几何信息、接收首帧字节数、接收流超上限时的缩放日志。
- 视频参数写入后的回读校验（`video param readback`）。

**构建与文档**
- `tools/build_pjproject.sh`：固定 pjproject 2.15.1，自动 clone、应用
  `patches/pjproject/*.patch`、写入 `config_site.h` / `user.mak` 后全量编译。
- `tools/config_site.h.template`：开启视频、G.722.1、关掉 SDL 与 libwebrtc。
- `docs/architecture.md`：环境搭建、四个数据通路、分辨率与码率的协商机制、
  可复现构建验证、内容流分析。
- `downloads/`：一次真实入会的收发素材（音频、画面、注入的测试图与提示音）。

### 修复

- 构建在 Ubuntu 24.04 上失败（缺依赖、target 名推导错误）。
- CMake 不必要地要求 libwebrtc，与构建脚本的 `--disable-libwebrtc` 冲突。
- 退出时的断言失败。
- 手工往 fmtp 里塞 `packetization-mode` 导致畸形 SDP
  （`packetization-mode=1;packetization-mode=1`）。pjmedia 自己会写，现在只替换
  `profile-level-id`。
- `--tx-resolution` 在 `SipClient` 构造之后才生效，导致参数被静默忽略。
- 音频优先级重复：`codecEnum2()` 会重复枚举同一编码（G7221 出现 2~3 次），
  改为按编码名去重后排名。
- pjmedia 会把编码器降到对端声明的 H.264 level 所能容纳的尺寸（`--tx-resolution
  1080p` 被静默改成 768x432），通过补丁 + `--force-tx-resolution` 解决。

### 变更

- **接收分辨率的关键修正**：过去只收到 704x576，原因是我们在 offer 里沿用了
  pjproject 的默认 `profile-level-id=42e01e`（Baseline，level 3.0，max-fs 1620），
  网关据此只发 4CIF。改为按 `--rx-resolution` 声明 level 并统一使用 High profile
  （720p → `64001f`）后，同一个网关、同一个会议立刻变成 1280x720。
- 带宽声明同理：pjproject 的 H.264 默认只声明 256 kbps，是画面发软的直接原因。
- 顺带发现：声明 level 3.1 之后，720p 发送不再需要 `--force-tx-resolution`
  （720p = 3600 宏块，正好等于 level 3.1 的 max-fs）。

### 已知限制

- **不支持真正的双流（人像 + 内容两路）**。标准做法是 BFCP（RFC 4582/4583）加
  RFC 4796 的 `a=content:slides`，而 pjproject 2.15.1 里没有任何 BFCP 实现。
  实测该网关在我们这种无 BFCP 的端点入会时，会把屏幕合流进主视频流——能看到
  内容，但布局由 MCU 决定，也无法同时拿到人像。
- pjproject 不支持 `imageattr`，所以接收分辨率只能通过声明 H.264 level 间接表达。
- 向只答 level 3.1 的网关发送 1080p 需要 `--force-tx-resolution`，属于"信任对端
  能解码"的行为。
- `--tx-bitrate` 同时影响接收码率（网关按我们的 `b=TIAS` 配置自己的编码器），
  两者无法拆开，详见 `docs/architecture.md` 的 TODO/Optimizing。

### 验证

- 真实网关 `47.94.100.64`：双向 720p、H.264 High profile、G.722.1、`b=TIAS` 双方
  一致；收到 1008 帧 1280x720。
- 强制 G.711：`PCMA (sendrecv)`，22 秒双向各 172 KB（约 62 kbps）。
- 内容共享：共享期间 re-INVITE / BFCP / `a=content` 均为 0，画面确认是共享内容。
- 从零 clone + 构建 + 入会复现（补丁自动应用、G.722.1 在库、720p 双向）。

[未发布]: https://github.com/weihongqin163/unisip/compare/v1.0.0...HEAD
[1.0.0]: https://github.com/weihongqin163/unisip/releases/tag/v1.0.0
