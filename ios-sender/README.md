# iOS Mirror 4K — iOS Sender (ReplayKit + VideoToolbox)

This companion app uses Apple's official **ReplayKit Broadcast Upload Extension** and hardware **VideoToolbox** encoder (`RealTime = true`, `AllowFrameReordering = false`, Annex-B start codes with VPS/SPS/PPS before every IDR) to stream directly over USB (`usbmuxd` → TCP port `9000`) or local Wi-Fi.

It also includes automatic **audio endianness/format conversion** (`big-endian Int16` or `Float32` → `little-endian PCM16`) so ReplayKit game audio plays cleanly on Windows WASAPI.

## Option A: Build Without a Mac (GitHub Actions Cloud Mac)

A ready-to-run workflow is included at [`.github/workflows/build-ios.yml`](../.github/workflows/build-ios.yml).

1. Create a new GitHub repository (public or private) and push this folder:
   ```powershell
   cd C:\Users\Administrator\Desktop\ios-mirror
   git init
   git add .
   git commit -m "Initial iOS Mirror 4K"
   git branch -M main
   git remote add origin https://github.com/<YOUR_USER>/<YOUR_REPO>.git
   git push -u origin main
   ```
2. On GitHub, open the **Actions** tab → select **Build iOS Sender (.ipa)** (it runs automatically on push, or click **Run workflow**).
3. Wait ~3–5 minutes for the `macos-15` runner to finish, then download the **`IosMirror4K-unsigned-ipa`** artifact and unzip it to get **`IosMirror4K-unsigned.ipa`**.

### Install the `.ipa` on your iPhone from Windows
Use **Sideloadly** (recommended on Windows) or **AltStore**:
1. Install **Apple Devices** or **iTunes** on Windows (required for both Sideloadly and `usbmuxd` USB mirroring).
2. Plug your iPhone into your Windows PC via USB and tap **Trust**.
3. Open **Sideloadly**, drag in `IosMirror4K-unsigned.ipa`, enter your Apple ID (free Apple ID works; apps last 7 days before refreshing), and click **Start**.
4. On your iPhone: **Settings → General → VPN & Device Management** → trust your Apple ID developer certificate.

> **Free Apple ID note:** Re-signing with a free Apple ID may alter App Group IDs. If settings don't persist between the app and extension, the extension automatically uses rock-solid defaults (**H.264, 60 fps, 40 Mbps, wired USB port `9000`**).

## Option B: Build on a Mac (with XcodeGen)
```bash
cd ios-sender
brew install xcodegen
xcodegen generate
open IosMirror4K.xcodeproj
```
Set your Apple Developer **Signing Team** on both `IosMirrorApp` and `BroadcastExtension` targets (with App Group `group.com.iosmirror.shared`), then build & run on your iPhone (iOS 15+).

## Connect to Windows Receiver via USB
1. Ensure **Apple Devices** or **iTunes** is installed so `AppleMobileDeviceService` listens on `127.0.0.1:27015`.
2. Plug in your iPhone via USB cable and tap **Trust**.
3. On Windows:
   ```powershell
   .\windows-receiver\build\Release\ios_mirror_receiver.exe --usbmux 9000
   ```
4. On iPhone: open **iOS Mirror 4K** and tap the **Broadcast** button → **Start Broadcast**.
