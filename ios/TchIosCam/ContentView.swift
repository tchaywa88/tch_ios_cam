import SwiftUI
import UIKit
import AVFoundation

struct CameraPreviewView: UIViewRepresentable {
    let session: AVCaptureSession

    final class PreviewUIView: UIView {
        override class var layerClass: AnyClass { AVCaptureVideoPreviewLayer.self }
        var previewLayer: AVCaptureVideoPreviewLayer { layer as! AVCaptureVideoPreviewLayer }
    }

    func makeUIView(context: Context) -> PreviewUIView {
        let view = PreviewUIView()
        view.backgroundColor = .black
        view.previewLayer.session = session
        view.previewLayer.videoGravity = .resizeAspectFill
        return view
    }

    func updateUIView(_ uiView: PreviewUIView, context: Context) {
        if uiView.previewLayer.session !== session {
            uiView.previewLayer.session = session
        }
    }
}

struct ContentView: View {
    @StateObject private var capture: CameraCapture
    @StateObject private var server: StreamServer
    @State private var dimScreen = false

    init() {
        let cap = CameraCapture()
        _capture = StateObject(wrappedValue: cap)
        _server = StateObject(wrappedValue: StreamServer(capture: cap))
    }

    var body: some View {
        ZStack {
            Color.black.ignoresSafeArea()

            CameraPreviewView(session: capture.session)
                .ignoresSafeArea()
                .opacity(dimScreen ? 0.04 : 1.0)

            if dimScreen {
                VStack(spacing: 12) {
                    Image(systemName: "moon.fill")
                        .font(.system(size: 32))
                        .foregroundColor(.gray.opacity(0.6))
                    Text("Streaming in Power-Save Mode")
                        .font(.subheadline)
                        .foregroundColor(.gray.opacity(0.7))
                    Text("Tap anywhere to wake preview")
                        .font(.caption)
                        .foregroundColor(.gray.opacity(0.5))
                }
                .contentShape(Rectangle())
                .onTapGesture {
                    dimScreen = false
                }
            } else {
                VStack {
                    topBar
                    Spacer()
                    bottomBar
                }
                .padding()
            }
        }
        .preferredColorScheme(.dark)
        .onAppear {
            UIApplication.shared.isIdleTimerDisabled = true
            capture.start()
            server.start()
        }
        .onDisappear {
            UIApplication.shared.isIdleTimerDisabled = false
            server.stop()
            capture.stop()
        }
    }

    private var topBar: some View {
        HStack(spacing: 10) {
            HStack(spacing: 6) {
                Circle()
                    .fill(server.isConnected ? Color.green : Color.orange)
                    .frame(width: 10, height: 10)
                Text(server.isConnected ? "STREAMING" : "WAITING FOR PC")
                    .font(.caption.bold())
            }
            .padding(.horizontal, 12)
            .padding(.vertical, 7)
            .background(.ultraThinMaterial, in: Capsule())

            Spacer()

            VStack(alignment: .trailing, spacing: 2) {
                Text("\(capture.activeWidth)x\(capture.activeHeight) @ \(capture.activeFps)fps")
                    .font(.caption.bold().monospacedDigit())
                if let ip = server.localIPs.first {
                    Text("Wi-Fi: \(ip):\(TchProtocol.port)  |  USB Ready")
                        .font(.caption2.monospacedDigit())
                        .foregroundColor(.secondary)
                } else {
                    Text("USB Ready (Port \(TchProtocol.port))")
                        .font(.caption2.monospacedDigit())
                        .foregroundColor(.secondary)
                }
            }
            .padding(.horizontal, 12)
            .padding(.vertical, 6)
            .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 12))
        }
    }

    private var bottomBar: some View {
        HStack(spacing: 12) {
            // Lens switcher
            HStack(spacing: 6) {
                ForEach(capture.availableLenses, id: \.rawValue) { lens in
                    Button {
                        let preset: TchProtocol.ResolutionPreset =
                            capture.activeWidth >= 3840 ? .p2160 :
                            (capture.activeWidth >= 1920 ? .p1080 : .p720)
                        capture.setConfig(preset: preset, fps: capture.activeFps, lens: lens)
                    } label: {
                        Text(lens.label)
                            .font(.caption.bold())
                            .padding(.horizontal, 10)
                            .padding(.vertical, 7)
                            .background(capture.activeLens == lens ? Color.yellow : Color.white.opacity(0.15))
                            .foregroundColor(capture.activeLens == lens ? .black : .white)
                            .clipShape(Capsule())
                    }
                }
            }

            Spacer()

            // Torch toggle
            Button {
                capture.applyControl(
                    torch: !capture.isTorchOn,
                    mirror: false,
                    orientation: .landscapeRight,
                    autoFocusTrigger: false,
                    zoom: 1.0
                )
            } label: {
                Image(systemName: capture.isTorchOn ? "flashlight.on.fill" : "flashlight.off.fill")
                    .font(.body)
                    .padding(10)
                    .background(capture.isTorchOn ? Color.yellow : Color.white.opacity(0.15))
                    .foregroundColor(capture.isTorchOn ? .black : .white)
                    .clipShape(Circle())
            }

            // OLED Dim button
            Button {
                dimScreen = true
            } label: {
                Image(systemName: "moon.fill")
                    .font(.body)
                    .padding(10)
                    .background(Color.white.opacity(0.15))
                    .foregroundColor(.white)
                    .clipShape(Circle())
            }
        }
        .padding(.horizontal, 14)
        .padding(.vertical, 10)
        .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 20))
    }
}
