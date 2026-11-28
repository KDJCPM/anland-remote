# Anland Remote

[English](README.md)

将 [Anland v3](https://github.com/SuperTurtleDev/anland) 的本地显示协议转换为网络协议：
Linux 主机上的 **`anland-re` 桥接器**作为 Anland v3 的 Consumer 接收合成器画面，
编码后通过 QUIC/UDP 发送；Android 12+ 客户端基于 Anland 原应用模板，负责解码显示与输入。

- `bridge/` — `anland-re`：Anland v3 Consumer、GBM 抓屏、GStreamer 编码、QUIC 服务、
  裸 UDP 触控、TCP 设置/前台调度；若 `--sock` 上没有已运行的 display_daemon，
  桥接器会在进程内自行承担 daemon 的 rendezvous 工作，因此单个二进制即可。
- `android/` — 基于 Anland `legacy` 分支应用模板的远程客户端，保留多点触控、
  触摸板模式、HUD/键盘绑定、分辨率预设、HDR 和沉浸模式；新增独立原生渲染线程和
  小型 PTS 抖动缓冲。
- `common/` — 两端共享的二进制协议。
- `docs/` — [架构](docs/ARCHITECTURE.md)、[协议](docs/PROTOCOL.md)、
  [构建](docs/BUILD.md)、[功能映射](docs/FEATURES.md)。

## 启动桥接器

```sh
anland-re --sock /run/display.sock --alre-ip 0.0.0.0 --alre-port 8080 --udp 8081
# 或紧凑写法：
anland-re -c sock:/run/display.sock,alre:"0.0.0.0\:8080",udp:8081
```

默认值：`sock:/run/display.sock`、`alre:"0.0.0.0:8080"`、`udp:8081`。
QUIC 和 TCP 设置监听使用同一个 `alre` 端口号（UDP/TCP 各自独立），
触控 UDP 端口由桥接器通过 QUIC `HELLO_RESP` 返回给 App。

## Android

安装 APK 后，在 **设置 → 连接** 中填写 `quic://<主机>:8080`，然后打开桌面。
`设置` 中与桥接器交互的部分通过同一端口号的 TCP 私有控制协议传输；
键盘/文本走 TCP 控制通道；剪贴板走 QUIC 可靠双向流；非关键视频帧走 QUIC Datagram；
关键帧和 HDR 元数据走 QUIC 可靠视频流；触控、指针、手写笔事件走裸 UDP。

## 构建

全部由 GitHub Actions 构建：
[`.github/workflows/build.yml`](.github/workflows/build.yml) 会产出
`anland-re-linux-x86_64.tar.gz`、debug APK 和已签名的 release APK。
不在本机编译。首次构建会从源码编译 MsQuic 和其内置 OpenSSL，耗时较长。

## 范围说明

本版本移除了声音、麦克风和摄像头；沉浸模式的本地 root 输入接管仍保留，
远端前台调度则由桥接器执行。协议 v1 仅支持 IPv4。
