import ReplayKit
import SwiftUI

struct BroadcastPicker: UIViewRepresentable {
    let extensionBundleID: String

    func makeUIView(context: Context) -> RPSystemBroadcastPickerView {
        let picker = RPSystemBroadcastPickerView(frame: CGRect(x: 0, y: 0, width: 64, height: 64))
        picker.preferredExtension = extensionBundleID
        picker.showsMicrophoneButton = false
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

    var body: some View {
        NavigationView {
            Form {
                Section("Stream Quality") {
                    Picker("Codec", selection: $settings.codec) {
                        Text("HEVC (H.265) — Best for 4K").tag(MirrorProtocol.VideoCodec.hevc)
                        Text("H.264 (AVC) — Widest Support").tag(MirrorProtocol.VideoCodec.h264)
                    }
                    Picker("Target FPS", selection: $settings.fps) {
                        Text("30 fps").tag(30)
                        Text("60 fps").tag(60)
                        Text("120 fps (ProMotion)").tag(120)
                    }
                    VStack(alignment: .leading) {
                        Text("Bitrate: \(settings.bitrateMbps) Mbps")
                        Slider(
                            value: Binding(
                                get: { Double(settings.bitrateMbps) },
                                set: { settings.bitrateMbps = Int($0) }
                            ),
                            in: 10...100,
                            step: 5
                        )
                    }
                }

                Section("Connection") {
                    Toggle("Wi-Fi Direct (instead of USB)", isOn: $settings.useWifi)
                    if settings.useWifi {
                        TextField("Windows PC IP (e.g. 192.168.1.50)", text: $settings.targetHost)
                            .keyboardType(.decimalPad)
                    } else {
                        Text("Connect iPhone via USB, start ios_mirror_receiver.exe --usbmux 9000 on Windows.")
                            .font(.footnote)
                            .foregroundColor(.secondary)
                    }
                }

                Section("Start Mirroring") {
                    HStack {
                        Spacer()
                        BroadcastPicker(extensionBundleID: extensionBundleID)
                            .frame(width: 72, height: 72)
                        Spacer()
                    }
                    Text("Tap the broadcast button above to start/stop ultra-low-latency streaming.")
                        .font(.footnote)
                        .foregroundColor(.secondary)
                        .multilineTextAlignment(.center)
                }
            }
            .navigationTitle("iOS Mirror 4K")
            .onChange(of: settings.codec) { _ in settings.save() }
            .onChange(of: settings.fps) { _ in settings.save() }
            .onChange(of: settings.bitrateMbps) { _ in settings.save() }
            .onChange(of: settings.useWifi) { _ in settings.save() }
            .onChange(of: settings.targetHost) { _ in settings.save() }
        }
    }
}
