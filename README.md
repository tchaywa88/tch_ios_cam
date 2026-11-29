# tch_ios_cam

Ultra-low-latency **iPhone (iOS) to Windows PC** camera tool supporting both **USB Cable (`usbmuxd`)** and **Wi-Fi (Bonjour/TCP)**, full native camera quality (up to **4K 60fps** H.264/HEVC), and a native Windows **DirectShow Virtual Camera** (`TCH iOS Cam`).

---

## Architecture

- **iOS (`ios/TchIosCam/`)** — Swift + `AVFoundation` + hardware `VideoToolbox` (RealTime, zero B-frames) + `Network.framework` TCP listener (`51234`) with Bonjour (`_tchioscam._tcp`).
- **Windows Core (`windows/core/`)** — Native C++20:
  - `usbmux_client`: Connects directly to Apple Mobile Device Service (`127.0.0.1:27015`) over USB cable (no external `iproxy` needed).
  - `wifi_discovery`: Zero-dependency mDNS/Bonjour listener (`224.0.0.251:5353`) for auto-discovering iPhones on Wi-Fi.
  - `video_decoder`: FFmpeg (`avcodec` + `D3D11VA` GPU hardware acceleration with automatic CPU fallback) + `swscale`.
- **Windows Virtual Camera (`windows/vcam/`)** — Native COM DirectShow Source Filter (`TchVirtualCam.ax`) reading lock-free double-buffered Shared Memory (`Local\TchIosCamFrameBuffer`). Works in **Discord, OBS, Zoom, Chrome, Edge, Teams**.
- **Windows App (`windows/app/`)** — Lightweight Win32 + Direct3D 11 + Dear ImGui preview & control UI.

---

## Build for FREE with GitHub Actions (Recommended)

1. Push `e:\Tools\tch_ios_cam` to a GitHub repository (public repo = unlimited free minutes).
2. Open the **Actions** tab on GitHub:
   - Run **Build iOS IPA** $\rightarrow$ download `TchIosCam.ipa`.
   - Run **Build Windows Setup** $\rightarrow$ download `tch_ios_cam-Setup.exe` (or `tch_ios_cam-win64-portable.zip`).

---

## Local Windows Build (Optional)

Requirements:
- Visual Studio 2022 (Desktop development with C++) + CMake 3.22+
- FFmpeg shared LGPL SDK (`C:\ffmpeg-sdk` with `include/`, `lib/`, `bin/`)

```powershell
cmake -S windows -B windows/build -A x64 -DFFMPEG_ROOT=C:/ffmpeg-sdk
cmake --build windows/build --config Release --parallel
```

Register the Virtual Camera once (as Administrator):
```powershell
regsvr32 windows\build\Release\TchVirtualCam.ax
```

---

## Install on iPhone (Free Apple ID)

1. Install **Sideloadly** or **AltStore** on Windows.
2. Connect your iPhone via USB and install `TchIosCam.ipa` using your free Apple ID.
3. On iPhone: **Settings $\rightarrow$ General $\rightarrow$ VPN & Device Management** $\rightarrow$ Trust your Apple ID certificate.

---

## Usage

1. For **USB Cable**: Ensure **Apple Devices** (Microsoft Store) or **iTunes** is installed on Windows so `Apple Mobile Device Service` (`usbmuxd`) runs.
2. Open **TCH iOS Cam** on your iPhone.
3. Open **TCH iOS Cam** on Windows, click **Connect USB** or **Connect Wi-Fi**.
4. In OBS / Discord / Zoom / Chrome, select **`TCH iOS Cam`** as your camera!
