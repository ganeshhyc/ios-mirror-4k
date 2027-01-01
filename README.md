# iOS Mirror 4K

Ultra-low-latency iOS-to-Windows screen mirroring (up to **4K60+**) built around:
- **Windows Receiver (`windows-receiver/`)**: Native **C++20**, **Direct3D 11** zero-copy GPU rendering, **Media Foundation** hardware low-latency **H.264 / HEVC** decoder, **WASAPI** low-latency audio, **`usbmuxd`** wired USB iPhone client, and live FPS/bitrate/latency HUD.
- **4K Hardware Test Sender (`test_sender.exe`)**: Generates an animated 1080p/1440p/4K test pattern encoded with Media Foundation hardware low-latency H.264/HEVC so you can verify and benchmark the entire pipeline *before* connecting an iPhone.
- **iOS Companion Sender (`ios-sender/`)**: Ready-to-build SwiftUI + **ReplayKit Broadcast Upload Extension** using **VideoToolbox** hardware encoding (zero B-frames, real-time mode, Annex-B start codes, <50 MB memory discipline) over USB (`NWListener` on port `9000` for `usbmuxd`) or direct Wi-Fi.
- **Shared Wire Protocol (`protocol/PROTOCOL.md`)**: Minimal 16-byte framed binary protocol.

## Quick Test on Windows (No iPhone / Mac Required)

1. Build:
   ```powershell
   cmake -S windows-receiver -B windows-receiver/build -DCMAKE_BUILD_TYPE=Release
   cmake --build windows-receiver/build --config Release
   ```
2. Run the receiver:
   ```powershell
   .\windows-receiver\build\Release\ios_mirror_receiver.exe --listen 9000
   ```
3. In another terminal, stream a live 4K60 H.264 test pattern:
   ```powershell
   .\windows-receiver\build\Release\test_sender.exe --codec h264 --width 3840 --height 2160 --fps 60 --bitrate-mbps 50
   ```
   Or simply run `.\windows-receiver\run_4k_demo.ps1`. (For `--codec hevc`, make sure **HEVC Video Extensions** from the Microsoft Store is installed on Windows.)

## Controls (Receiver Window)
- **`F11`** — Toggle borderless fullscreen (OBS-friendly)
- **`T`** — Toggle Always-on-Top
- **`H`** — Toggle on-screen performance & latency HUD
- **`K`** — Request immediate keyframe (IDR)
- **`Esc`** — Exit fullscreen (or quit if windowed)

## Connecting a Real iPhone Over USB (Later)
1. Install **Apple Devices** or **iTunes** on Windows so `AppleMobileDeviceService` (`usbmuxd` on `127.0.0.1:27015`) is running.
2. Build & sign `ios-sender/` on a Mac (or GitHub Actions macOS runner) and install on your iPhone.
3. Plug the iPhone into your Windows PC via USB and tap **Trust**.
4. Start the receiver in USB mode:
   ```powershell
   .\windows-receiver\build\Release\ios_mirror_receiver.exe --usbmux 9000
   ```
5. Start the broadcast in the iOS app.
