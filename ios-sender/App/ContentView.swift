import ReplayKit
import SwiftUI

struct BroadcastPicker: UIViewRepresentable {
    let extensionBundleID: String

    func makeUIView(context: Context) -> RPSystemBroadcastPickerView {
        let picker = RPSystemBroadcastPickerView(frame: CGRect(x: 0, y: 0, width: 76, height: 76))
        picker.preferredExtension = extensionBundleID
        picker.showsMicrophoneButton = false
        for subview in picker.subviews {
            if let button = subview as? UIButton {
                button.imageView?.tintColor = .white
            }
        }
        return picker
    }

    func updateUIView(_ uiView: RPSystemBroadcastPickerView, context: Context) {}
}

struct ContentView: View {
    @State private var settings = MirrorSettings.load()

    private var extensionBundleID: String {
        let appID = Bundle.main.bundleIdentifier ?? "com.iosmirror.app"
        return "\(appID).BroadcastExtension"
    }

    private var bitrateTag: String {
        if settings.bitrateMbps <= 25 { return "Low Bandwidth" }
        if settings.bitrateMbps <= 50 { return "Balanced · 60fps" }
        if settings.bitrateMbps <= 75 { return "High Clarity" }
        return "Ultra · 4K Ready"
    }

    var body: some View {
        ZStack {
            LinearGradient(
                colors: [Color(red: 0.03, green: 0.04, blue: 0.07),
                         Color(red: 0.06, green: 0.09, blue: 0.14)],
                startPoint: .top,
                endPoint: .bottom
            )
            .ignoresSafeArea()

            Circle()
                .fill(Color(red: 0.16, green: 0.62, blue: 0.98).opacity(0.18))
                .frame(width: 320, height: 320)
                .blur(radius: 90)
                .offset(x: 0, y: -260)

            ScrollView(showsIndicators: false) {
                VStack(spacing: 18) {
                    headerView
                    broadcastHeroCard
                    streamSettingsCard
                    connectionCard
                    footerHint
                }
                .padding(.horizontal, 18)
                .padding(.top, 18)
                .padding(.bottom, 32)
            }
        }
        .preferredColorScheme(.dark)
        .onChange(of: settings.codec) { _ in settings.save() }
        .onChange(of: settings.fps) { _ in settings.save() }
        .onChange(of: settings.bitrateMbps) { _ in settings.save() }
        .onChange(of: settings.useWifi) { _ in settings.save() }
        .onChange(of: settings.targetHost) { _ in settings.save() }
    }

    private var headerView: some View {
        HStack(spacing: 12) {
            ZStack {
                RoundedRectangle(cornerRadius: 14, style: .continuous)
                    .fill(
                        LinearGradient(
                            colors: [Color(red: 0.14, green: 0.66, blue: 0.99),
                                     Color(red: 0.16, green: 0.85, blue: 0.56)],
                            startPoint: .topLeading,
                            endPoint: .bottomTrailing
                        )
                    )
                    .frame(width: 46, height: 46)
                Image(systemName: "play.tv.fill")
                    .font(.system(size: 19, weight: .bold))
                    .foregroundColor(.white)
            }

            VStack(alignment: .leading, spacing: 3) {
                Text("iOS Mirror 4K")
                    .font(.system(size: 24, weight: .bold, design: .rounded))
                    .foregroundColor(.white)
                Text("Zero-Latency USB Studio")
                    .font(.system(size: 13, weight: .medium))
                    .foregroundColor(Color.white.opacity(0.62))
            }

            Spacer()

            HStack(spacing: 5) {
                Circle()
                    .fill(Color(red: 0.18, green: 0.88, blue: 0.56))
                    .frame(width: 7, height: 7)
                Text(settings.useWifi ? "WI-FI" : "USB")
                    .font(.system(size: 11, weight: .bold))
                    .foregroundColor(Color(red: 0.18, green: 0.88, blue: 0.56))
            }
            .padding(.horizontal, 10)
            .padding(.vertical, 6)
            .background(Color(red: 0.18, green: 0.88, blue: 0.56).opacity(0.14))
            .clipShape(Capsule())
        }
        .padding(.top, 6)
    }

    private var broadcastHeroCard: some View {
        VStack(spacing: 16) {
            ZStack {
                Circle()
                    .stroke(
                        LinearGradient(
                            colors: [Color(red: 0.22, green: 0.74, blue: 0.98).opacity(0.65),
                                     Color(red: 0.18, green: 0.88, blue: 0.56).opacity(0.55)],
                            startPoint: .topLeading,
                            endPoint: .bottomTrailing
                        ),
                        lineWidth: 2
                    )
                    .frame(width: 108, height: 108)

                Circle()
                    .fill(Color.white.opacity(0.06))
                    .frame(width: 92, height: 92)

                BroadcastPicker(extensionBundleID: extensionBundleID)
                    .frame(width: 74, height: 74)
            }
            .shadow(color: Color(red: 0.16, green: 0.68, blue: 0.98).opacity(0.32), radius: 18, x: 0, y: 6)

            VStack(spacing: 5) {
                Text("Start Live Mirroring")
                    .font(.system(size: 18, weight: .semibold))
                    .foregroundColor(.white)
                Text(settings.useWifi
                     ? "Streams directly over local Wi-Fi to your PC"
                     : "Connect USB cable, then start Windows receiver")
                    .font(.system(size: 13))
                    .foregroundColor(Color.white.opacity(0.60))
                    .multilineTextAlignment(.center)
            }

            HStack(spacing: 8) {
                specPill(settings.codec == .hevc ? "HEVC" : "H.264")
                specPill("\(settings.fps) FPS")
                specPill("\(settings.bitrateMbps) Mbps")
            }
        }
        .frame(maxWidth: .infinity)
        .padding(.vertical, 24)
        .padding(.horizontal, 16)
        .background(glassCardBackground)
    }

    private var streamSettingsCard: some View {
        VStack(alignment: .leading, spacing: 18) {
            Text("VIDEO PIPELINE")
                .font(.system(size: 11, weight: .bold))
                .foregroundColor(Color.white.opacity(0.45))

            VStack(alignment: .leading, spacing: 8) {
                HStack {
                    Text("Codec")
                        .font(.system(size: 14, weight: .semibold))
                        .foregroundColor(.white)
                    Spacer()
                    Text(settings.codec == .h264 ? "Best compatibility" : "Needs Windows HEVC ext.")
                        .font(.system(size: 12))
                        .foregroundColor(Color.white.opacity(0.5))
                }
                Picker("Codec", selection: $settings.codec) {
                    Text("H.264 (AVC)").tag(MirrorProtocol.VideoCodec.h264)
                    Text("HEVC (H.265)").tag(MirrorProtocol.VideoCodec.hevc)
                }
                .pickerStyle(.segmented)
            }

            Divider().background(Color.white.opacity(0.08))

            VStack(alignment: .leading, spacing: 8) {
                Text("Frame Rate")
                    .font(.system(size: 14, weight: .semibold))
                    .foregroundColor(.white)
                Picker("Frame Rate", selection: $settings.fps) {
                    Text("30 fps").tag(30)
                    Text("60 fps").tag(60)
                    Text("120 fps").tag(120)
                }
                .pickerStyle(.segmented)
            }

            Divider().background(Color.white.opacity(0.08))

            VStack(alignment: .leading, spacing: 10) {
                HStack {
                    Text("Bitrate")
                        .font(.system(size: 14, weight: .semibold))
                        .foregroundColor(.white)
                    Spacer()
                    Text("\(settings.bitrateMbps) Mbps")
                        .font(.system(size: 14, weight: .bold, design: .monospaced))
                        .foregroundColor(Color(red: 0.22, green: 0.78, blue: 0.99))
                }
                Slider(
                    value: Binding(
                        get: { Double(settings.bitrateMbps) },
                        set: { settings.bitrateMbps = Int($0) }
                    ),
                    in: 10...100,
                    step: 5
                )
                .accentColor(Color(red: 0.22, green: 0.78, blue: 0.99))

                HStack {
                    Text("10 Mbps")
                    Spacer()
                    Text(bitrateTag)
                        .foregroundColor(Color.white.opacity(0.75))
                    Spacer()
                    Text("100 Mbps")
                }
                .font(.system(size: 11, weight: .medium))
                .foregroundColor(Color.white.opacity(0.42))
            }
        }
        .padding(18)
        .background(glassCardBackground)
    }

    private var connectionCard: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text("CONNECTION")
                .font(.system(size: 11, weight: .bold))
                .foregroundColor(Color.white.opacity(0.45))

            Picker("Mode", selection: $settings.useWifi) {
                Text("USB Cable").tag(false)
                Text("Wi-Fi Direct").tag(true)
            }
            .pickerStyle(.segmented)

            if settings.useWifi {
                HStack(spacing: 10) {
                    Image(systemName: "desktopcomputer")
                        .foregroundColor(Color(red: 0.22, green: 0.78, blue: 0.99))
                    TextField("Windows PC IP (e.g. 192.168.1.50)", text: $settings.targetHost)
                        .keyboardType(.decimalPad)
                        .font(.system(size: 14, design: .monospaced))
                        .foregroundColor(.white)
                }
                .padding(.horizontal, 12)
                .padding(.vertical, 10)
                .background(Color.black.opacity(0.32))
                .cornerRadius(10)
                .overlay(
                    RoundedRectangle(cornerRadius: 10)
                        .stroke(Color.white.opacity(0.10), lineWidth: 1)
                )
            } else {
                HStack(spacing: 10) {
                    Image(systemName: "cable.connector")
                        .font(.system(size: 16, weight: .semibold))
                        .foregroundColor(Color(red: 0.18, green: 0.88, blue: 0.56))
                    Text("Wired USB tunnel via port 9000 — lowest latency (~1 ms PC pipeline), charges while streaming.")
                        .font(.system(size: 12.5))
                        .foregroundColor(Color.white.opacity(0.68))
                }
            }
        }
        .padding(18)
        .background(glassCardBackground)
    }

    private var footerHint: some View {
        Text("Auto-rotates smoothly in landscape games & video.")
            .font(.system(size: 12))
            .foregroundColor(Color.white.opacity(0.38))
            .padding(.top, 2)
    }

    private func specPill(_ label: String) -> some View {
        Text(label)
            .font(.system(size: 11.5, weight: .semibold, design: .monospaced))
            .foregroundColor(Color.white.opacity(0.86))
            .padding(.horizontal, 10)
            .padding(.vertical, 5)
            .background(Color.white.opacity(0.08))
            .overlay(Capsule().stroke(Color.white.opacity(0.12), lineWidth: 0.75))
            .clipShape(Capsule())
    }

    private var glassCardBackground: some View {
        RoundedRectangle(cornerRadius: 20, style: .continuous)
            .fill(Color.white.opacity(0.055))
            .overlay(
                RoundedRectangle(cornerRadius: 20, style: .continuous)
                    .stroke(Color.white.opacity(0.11), lineWidth: 1)
            )
    }
}
