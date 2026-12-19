# Fast P2P

> P2P 局域网传输

[![Platform: Windows](https://img.shields.io/badge/platform-Windows-0078D4.svg)](https://www.microsoft.com/windows)
[![C++](https://img.shields.io/badge/C%2B%2B-00599C?logo=cplusplus&logoColor=white)](https://isocpp.org/)
[![WebView2](https://img.shields.io/badge/UI-WebView2-0078D4.svg)](https://developer.microsoft.com/microsoft-edge/webview2/)
[![License: LGPL-2.1](https://img.shields.io/badge/License-LGPL--2.1-blue.svg)](https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html)

P2P 局域网传输是一个在 Windows 局域网内直接收发文件的工具。它使用 WebView2 显示 Material Design 界面，支持多连接并发传输、断点续传、UDP 设备发现和接收前确认。

> 本项目面向可信局域网内的文件传输，不提供加密和身份认证。请勿在不可信网络或需要保密性的场景中使用。

## 功能

- 通过 TCP 在局域网设备之间直接发送和接收文件。
- 支持 1–64 条工作连接并发传输，按文件大小自动分块。
- 支持断点续传：接收端保存 `.p2p.part` 和 `.p2p.resume`，中断后可继续。
- 使用 UDP 广播发现同一局域网内的设备，并显示设备名称和地址。
- 接收前弹出确认对话框，显示来源 IP、文件名和大小。
- 使用 CRC-32C 做端到端校验；CPU 支持 SSE4.2 时走 `_mm_crc32_u64` 硬件路径，否则回退软件查表。
- 使用本地 WebView2 页面显示接收、发送和设置界面。

## 使用方法

1. 从本仓库获取项目文件，并保持发布包中的文件和目录结构不变。
2. 运行 `p2p.exe`，在“接收”页选择保存目录并点击“开始监听”。
3. 在“发送”页填写接收端 IP、选择文件、设置工作连接数，点击“开始发送”。
4. 接收端收到请求后确认，即可开始传输。

运行程序需要[安装 Microsoft Edge WebView2 Evergreen Runtime](https://developer.microsoft.com/zh-cn/microsoft-edge/webview2/?form=MA13LH&cs=3397636917#download)，并将 `WebView2Loader.dll` 放在程序同目录。

## 从源码编译

本项目目前仅支持 Windows。使用 MinGW-w64 的 `g++` 编译，编译器需支持 C++17，并启用 SSE4.2：

```bat
g++ -std=c++17 -O2 -msse4.2 -mwindows main.cpp -o p2p.exe -lole32 -luuid -lws2_32
```

编译需要 WebView2 头文件；运行需要 `WebView2Loader.dll` 和 Microsoft Edge WebView2 Evergreen Runtime。

手动编译同样需要在 Windows 环境下使用支持 C++17 的 MinGW-w64 `g++`。其他编译器尚未验证。

## Linux 用户

本项目不支持 Linux。

## 依赖

- **Material Web：** [material-components/material-web](https://github.com/material-components/material-web)，用于界面的 Material Design 组件，采用 Apache-2.0 许可证。
- **Microsoft WebView2：** 本项目使用 WebView2 SDK 接口和 Microsoft 提供的 `WebView2Loader.dll`。相关许可与声明见 `WebView2/LICENSE.txt` 和 `WebView2/NOTICE.txt`。
- **思源黑体（Source Han Sans SC）：** 字体由 Adobe 提供，采用 SIL Open Font License 1.1；许可文本见 `assets/fonts/OFL.txt`。
- **Google Sans：** 项目文件中包含该字体，但当前文件未附带许可证。重新分发包含此字体的版本前，请先确认相关授权。

感谢以上项目、工具和资源的作者及维护者。更多第三方版权和许可信息请参阅 `THIRD_PARTY_NOTICES.txt` 及各组件目录中的许可文件。