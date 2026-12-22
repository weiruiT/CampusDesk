# CampusDesk

CampusDesk 是一套面向校园网 / 局域网的超低延迟 WebRTC 远程桌面，专门服务于写代码、看文档等办公场景：

- **Windows C++20 原生 Host**：DXGI Desktop Duplication 抓屏 + Media Foundation H.264 硬件编码（不可用时自动回退软件 MFT）+ `libdatachannel`（WebRTC / DataChannel），负责注入键鼠、Unicode 文本与双向剪贴板；**无音频依赖**。
- **Python 信令与静态站点**：Python 3.13 + FastAPI + uvicorn，仅中继 JSON 信令并托管 `web/` 静态文件，不转发任何媒体流。
- **零构建 Web / iPad PWA**：原生 HTML / CSS / JS，Windows 浏览器和 iPadOS Safari 打开即用，支持“添加到主屏幕”全屏 PWA、触控板/直触双模式、编程快捷栏、中文输入法与剪贴板同步。
- **局域网 100% 直连**：默认空 ICE 服务器，只用 WebRTC host 候选，不依赖任何外部 STUN/TURN 或公网服务。

协议与接口细节见 [`docs/PROTOCOL.md`](docs/PROTOCOL.md)。

---

## 目录结构

```text
.
├─ host/                     Windows C++20 Host
│  ├─ src/
│  │  ├─ main.cpp            命令行入口、信令连接、主循环
│  │  ├─ capture/            DXGI Desktop Duplication 抓屏
│  │  ├─ encode/             Media Foundation H.264 编码器
│  │  ├─ input/              键鼠 / Unicode / 剪贴板注入
│  │  └─ rtc/                libdatachannel 会话（视频轨 + DataChannel）
│  ├─ cmake/                 MbedTLS 配置
│  ├─ CMakeLists.txt
│  └─ build.cmd              一键构建脚本（Release / Ninja / MSVC）
├─ server/                   Python 信令与静态服务器
│  ├─ main.py                FastAPI 应用、WebSocket /ws、/api/health、/api/config
│  ├─ gen_cert.py            生成自签 TLS 证书（server/cert.pem、key.pem）
│  ├─ test_signaling.py      信令单元测试
│  └─ requirements.txt
├─ web/                      零构建 Web / iPad PWA 客户端
│  ├─ index.html  app.js  style.css  manifest.json  icon.svg
├─ scripts/
│  ├─ start_campusdesk.ps1   Windows 一键启动器（PowerShell 5.1+）
│  └─ e2e_verify.py          真实 Server + C++ Host 端到端联调验证
├─ docs/
│  └─ PROTOCOL.md            信令 / 媒体 / DataChannel 协议契约
├─ .venv/                    Python 虚拟环境（本地生成，不提交）
└─ README.md
```

---

## 快速开始

### 1) 构建 C++ Host

前置要求：**Visual Studio 2022**，安装“使用 C++ 的桌面开发”工作负载（含 MSVC、Windows SDK、CMake、Ninja）。构建脚本使用固定路径 `C:\Program Files\Microsoft Visual Studio\2022\Community\...`，其他版本/版本号请相应调整 `host\build.cmd`。

```powershell
cd E:\workspace\远控
.\host\build.cmd
```

成功后生成 `host\build\campusdesk_host.exe`。可先跑离线自检（抓屏 / 编码器 / 按键映射）：

```powershell
.\host\build\campusdesk_host.exe --self-test
```

### 2) 配置 Python 环境

```powershell
cd E:\workspace\远控
python -m venv .venv
.\.venv\Scripts\python.exe -m pip install -r server\requirements.txt
```

依赖：`fastapi`、`uvicorn[standard]`、`websockets`、`cryptography`（`pytest`、`httpx` 用于单元测试）。

### 3) 一键启动

```powershell
# HTTP 模式（默认端口 8080，Token 默认 campusdesk）
.\scripts\start_campusdesk.ps1

# HTTPS 模式（自动生成自签证书 server\cert.pem / server\key.pem，常用端口 8443）
.\scripts\start_campusdesk.ps1 -Https -Port 8443

# 仅启动信令 / 静态服务器（不启动 Host）
.\scripts\start_campusdesk.ps1 -ServerOnly
```

若遇到 PowerShell 执行策略限制：

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\start_campusdesk.ps1 -Https -Port 8443
```

启动器会：

1. 检查 `.venv\Scripts\python.exe` 与 `host\build\campusdesk_host.exe`（缺失时给出创建/构建指引）。
2. `-Https` 时若 `server\cert.pem` / `server\key.pem` 不存在，自动调用 `.venv\Scripts\python.exe server\gen_cert.py` 生成（SAN 包含 `localhost`、`127.0.0.1`、`::1` 及本机所有本地 IPv4/IPv6）。
3. 启动 Python 信令服务器，并打印本机所有网卡的 **可点击 IPv4 / IPv6 访问地址**（带网卡别名，方便区分校园网 / 代理 / Tailscale）。
4. 以 `ws://127.0.0.1:<端口>/ws`（HTTP 模式）或 `wss://127.0.0.1:<端口>/ws`（HTTPS 模式）启动 C++ Host。
5. 按 `Ctrl+C` 时在 `finally` 中停止 Host 与服务器子进程。

参数一览：

| 参数 | 默认值 | 说明 |
| --- | --- | --- |
| `-Token` | `campusdesk` | 共享认证 Token，浏览器端需输入相同值 |
| `-Port` | `8080` | Web + 信令监听端口（HTTPS 常用 `8443`） |
| `-Https` | 关 | 启用 TLS，自动生成/使用 `server/cert.pem`、`server/key.pem`，Host 改用 `wss://` |
| `-Fps` | `60` | Host 采集/编码目标帧率 |
| `-Bitrate` | `10000` | Host 目标码率（kbps） |
| `-Monitor` | `0` | 抓取的显示器序号（多屏时从 0 开始） |
| `-Stun` | 无 | 可选 STUN/TURN URL（逗号分隔），同时传给服务器与 Host |
| `-ServerOnly` | 关 | 只启动 Python 服务器，不启动 Host |

### 4) 端到端联调验证（可选）

在 Host 构建完成后，可用脚本验证 `server/main.py` + 真实 `campusdesk_host.exe` 的完整信令与 Offer 链路：

```powershell
.\.venv\Scripts\python.exe scripts\e2e_verify.py
```

脚本会自动挑选空闲端口、启动服务器与真实 Host、以 WebSocket 客户端完成 `auth` → 发现 `e2e-host`（校验屏幕尺寸 > 0）→ `connect` → 校验真实 SDP Offer（`m=video` + `H264/90000` + `a=sendonly`、`m=application` + `webrtc-datachannel`、`a=fingerprint:`）→ 3 秒内收到 Host 的 ICE 候选 → `disconnect` 并清理子进程；全部通过退出码为 0，否则非 0 并打印两端日志尾部。

---

## iPad Safari 使用指南

### 局域网访问

1. 确保 iPad 与 Windows 主机连接在**同一校园网 / Wi-Fi 网段**。
2. Safari 打开启动器打印的地址，例如 `http://192.168.x.x:8080/` 或 `https://192.168.x.x:8443/`（IPv6 地址需带方括号）。
3. 输入 Token（默认 `campusdesk`）→ **Connect to Server**。
4. 在 “Online Hosts” 列表中点 **Connect** 即可看到远程画面。

### 添加到主屏幕（PWA 全屏）

Safari 打开页面后：点击 **分享** 按钮 → **添加到主屏幕** → 添加。之后从主屏幕图标启动会以独立全屏窗口运行（`manifest.json` 中 `display: standalone`），没有地址栏干扰，更适合远程办公。

### HTTPS 自签证书信任（网页剪贴板 API 等）

自签证书直接访问会提示“此连接非专用连接”；网页剪贴板（读取/写入系统剪贴板）等安全上下文能力也需要受信任的 HTTPS。一次性信任步骤：

1. 将电脑上的 `server\cert.pem` 传到 iPad（隔空投送、iCloud 云盘、邮件附件等）。
2. iPad 打开 **设置** → 顶部 **已下载描述文件** → **安装**（需输入锁屏密码，安装的是证书描述文件，不是应用）。
3. 打开 **设置** → **通用** → **关于本机** → **证书信任设置** → 打开 **CampusDesk Local Server** 的“完全信任”开关。
4. 重启 Safari，重新访问 `https://<电脑IP>:8443/`。

> 临时替代方案：在证书警告页点“显示详细信息 → 访问此网站”也能进入页面，但剪贴板 API 可能被 Safari 拦截；此时可使用快捷栏里的 Clipboard 输入框手动粘贴发送，或点击远端剪贴板横幅上的 Copy 手动保存。  
> 自签证书的 SAN 在生成时写入当时的本机 IP；切换网络 / IP 变化后，删除 `server\cert.pem` 与 `server\key.pem`，再用 `-Https` 启动即可重新生成。

### 触控与手势

默认触控设备进入**触控板模式**，可在 HUD 中点击 **Mode: Trackpad / Direct** 切换。

**触控板模式（Trackpad，默认）**

| 手势 | 效果 |
| --- | --- |
| 单指滑动 | 相对移动鼠标指针 |
| 单指轻点 | 左键单击 |
| 双击并按住（第二下不抬起） | 按住左键拖拽（如移动窗口、框选） |
| 双指滑动 | 滚轮滚动（含横向） |
| 双指轻点 | 右键单击 |

**直触模式（Direct）**

| 手势 | 效果 |
| --- | --- |
| 单指点按 | 绝对定位到点击位置并左键单击 |
| 单指按住拖动 | 左键按住并拖拽 |

> 直触模式适合点按钮 / 拖文件；写代码建议保持触控板模式（指针精度更高，且支持双指滚动）。

### 编程快捷栏与中文输入

HUD 中点 **Shortcuts** 展开快捷栏：

- **Modifiers**：`Ctrl` / `Alt` / `Shift` / `Win` 为粘滞式开关，点一下在宿主机上保持按下，再点一下释放（实际键盘组合可配合下方 Keys）。
- **Keys**：`Esc`、`Tab`、方向键、`Home`、`End`、`Backspace`、`Del`、`Enter`。
- **Combos**：`Ctrl+C`、`Ctrl+V`、`Ctrl+S`、`Ctrl+Z`、`Alt+Tab`，自动与已按下的粘滞修饰键联动。
- **Text / IME（中文输入 / 软键盘）**：点击文本输入框，用 iPad 自带软键盘或中文输入法任意组词、修改，点击 **Send**（或输入法未组词时按回车），CampusDesk 会把整段 Unicode 文本（DataChannel `{"t":"text","s":"..."}`）注入 Windows 当前焦点窗口；组词中的回车不会误触发发送。这解决了 iPad 外接/软键盘无法直接传递中文输入法的问题。
- **Clipboard（剪贴板同步）**：在输入框粘贴文本后点 **Send** 直接发送到宿主机剪贴板；**Read Local** 读取 iPad 本地剪贴板并发送。在宿主机复制文本时，页面顶部会弹出剪贴板横幅，点 **Copy** 写入 iPad 剪贴板（HTTPS 受信任时自动复制）。
- HUD 实时显示 **Route**（线路类型）、**RTT**、**FPS**、**码率**、**编码器**，并提供 **Keyframe**（强制 IDR 关键帧，画面花屏/卡住时点一下）、**Fullscreen**、**Disconnect**。

在 Windows 桌面浏览器上则是直接鼠标 + 键盘控制；窗口失去焦点或切到后台时会自动发送 `reset` 释放所有卡住的按键与鼠标键。

---

## 校园网与校外 / 出国使用技巧

### IPv4 / IPv6 直连优势

- 启动器和服务器横幅会列出本机所有本地 IPv4 / IPv6 地址；同一校园网内优先使用与客户端同网段的 IPv4。
- 若校园网原生双栈，可直接用 `http(s)://[IPv6]:端口/` 访问：WebRTC 的 host 候选同样包含 IPv6 地址，视频与 DataChannel 全程直连，不经过服务器中继。
- IPv6 地址在 URL 中必须写成方括号形式，例如 `http://[2001:db8::1]:8080/`。

### 代理软件（Clash / Clash Meta TUN 模式等）绕过校园网网段

代理的 **TUN 模式**会接管全局流量（包括局域网、校园网的 WebRTC host 候选），可能导致：
- 直连候选被劫持进代理节点，连接失败或延迟骤增；
- Host 采集到虚拟网卡地址，客户端无法路由；
- HTTP 页面能打开但视频黑屏 / 一直 “Connecting”。

建议配置：
- 将局域网与校园网段设为 `DIRECT` / 绕过，例如 `IP-CIDR,192.168.0.0/16,DIRECT`、`IP-CIDR,10.0.0.0/8,DIRECT`、`IP-CIDR,172.16.0.0/12,DIRECT`、`IP-CIDR,127.0.0.0/8,DIRECT`，以及 IPv6 的 `fc00::/7`、`fe80::/10`；使用 Tailscale 时同时绕过 `100.64.0.0/10`。
- 如果代理规则难以细分，临时关闭 TUN 改用系统代理模式，或将校园网网卡 / 本机浏览器流量排除在代理之外。

### 出国 / 校外使用

- **Tailscale（推荐，零公网端口）**：在 Windows 主机与 iPad（App Store 安装 Tailscale）登录同一 tailnet。用启动器打印的 Tailscale 网卡 IPv4（`100.x.y.z`）访问 `http://100.x.y.z:8080/` 或 `https://100.x.y.z:8443/`。Tailscale 虚拟网卡地址会作为普通 WebRTC host 候选被自动采集，媒体流直接经加密的 Tailscale 隧道点对点传输，无需 STUN/TURN，也无需在路由器上做端口映射。
- **部署 `server/main.py` + STUN/TURN**：在公网 VPS 上运行信令服务器（安装 `server/requirements.txt`），例如：
  ```bash
  python server/main.py --host 0.0.0.0 --port 8443 --token <强Token> \
      --ssl-cert server/cert.pem --ssl-key server/key.pem \
      --stun stun:stun.l.google.com:19302
  ```
  `--stun`（或环境变量 `CAMPUSDESK_STUN`，逗号分隔）会通过 `GET /api/config` 下发给浏览器端，Host 也需加同样的 `--stun` 并向 `--server ws(s)://<VPS>:<端口>/ws` 注册。若双方处于对称 NAT / 严格防火墙无法打洞，需要自建 coturn 等 TURN 服务，并在 `server/main.py` 的 `ice_servers` 中补充带凭据的 TURN 配置。公网部署请务必更换默认 Token 并启用 HTTPS/WSS。

---

## 故障排查

### 双显卡笔记本（核显 + 独显）

- 现象：抓屏黑屏、`DXGI capture init failed`、编码器初始化失败或帧率/画质异常。
- 处理：打开 Windows **设置 → 系统 → 屏幕 → 显示卡（图形设置）**，为 `campusdesk_host.exe` 指定合适的 GPU（若是混合输出导致抓到黑屏，尝试另一块 GPU）；更新显卡驱动。
- 用 `.\host\build\campusdesk_host.exe --self-test` 快速定位是 DXGI 抓屏还是 Media Foundation 编码环节的问题；Host 会优先尝试硬件 MFT，不可用时自动回退软件编码。多显示器可用 `-Monitor 1`（或 `--monitor 1`）选择要捕获的屏幕。

### 虚拟显示器 / 无头主机（Headless PC）

- DXGI Desktop Duplication 需要处于**活动状态的已登录桌面会话**。没有接显示器、锁屏、或 RDP 断开后，可能出现 `no active desktop outputs` / 抓屏失败 / 黑屏。
- 处理：接入 HDMI 诱骗器（dummy plug），或安装虚拟显示器驱动（如 IddSampleDriver / 虚拟显示器驱动）并保持控制台会话已登录、未自动锁屏；在虚拟显示器上设置常规分辨率（如 1920x1080）。
- 不要仅依赖已断开的 RDP 会话作为被控桌面。

### 防火墙 / 端口（HTTP 8080，HTTPS 8443）

- 首次启动时 Windows Defender 防火墙会弹窗，请对 `python.exe`（或实际 `.venv\Scripts\python.exe`）与 `campusdesk_host.exe` 都勾选“允许访问”。
- 管理员 PowerShell 一键放行入站 TCP 端口（按实际使用的端口调整）：
  ```powershell
  New-NetFirewallRule -DisplayName "CampusDesk" -Direction Inbound -Protocol TCP -LocalPort 8080,8443 -Action Allow
  ```
- WebRTC 媒体与 DataChannel 走 UDP（随机端口），由连接跟踪/程序出站发起；若网页能打开且能看到 Online Hosts，但一直连不上画面，优先检查代理 TUN 模式与 UDP 是否被安全软件拦截。
- 启动器启动服务器后会等待端口就绪；若提示端口无法监听或进程立即退出，通常是端口被占用，换一个 `-Port` 即可。
