import Foundation
import Network

final class USBTransport {
    var onClientConnected: (() -> Void)?
    var onKeyframeRequested: (() -> Void)?

    private let queue = DispatchQueue(label: "com.iosmirror.transport", qos: .userInteractive)
    private let stateLock = NSLock()
    private var listener: NWListener?
    private var connection: NWConnection?
    private var rxBuffer = Data()
    private var sendInFlight = 0
    private let maxInFlightFrames = 2  // Strict ReplayKit RAM protection (<50 MB limit)

    func startListening(port: UInt16) {
        stop()
        let params = makeLowLatencyTCPParameters()
        guard let nwPort = NWEndpoint.Port(rawValue: port),
              let newListener = try? NWListener(using: params, on: nwPort) else {
            return
        }
        newListener.newConnectionHandler = { [weak self] conn in
            self?.attachConnection(conn)
        }
        newListener.start(queue: queue)
        stateLock.lock()
        listener = newListener
        stateLock.unlock()
    }

    func connectDirect(host: String, port: UInt16) {
        stop()
        let params = makeLowLatencyTCPParameters()
        guard let nwPort = NWEndpoint.Port(rawValue: port) else { return }
        let conn = NWConnection(host: NWEndpoint.Host(host), port: nwPort, using: params)
        attachConnection(conn)
    }

    func sendRaw(_ packet: Data, isVideoFrame: Bool = false) -> Bool {
        stateLock.lock()
        guard let conn = connection, conn.state == .ready else {
            stateLock.unlock()
            return false
        }
        if isVideoFrame {
            // Never queue multiple encoded frames inside ReplayKit extension memory.
            if sendInFlight >= maxInFlightFrames {
                stateLock.unlock()
                return false
            }
            sendInFlight += 1
        }
        stateLock.unlock()

        conn.send(content: packet, completion: .contentProcessed { [weak self] _ in
            if isVideoFrame, let self {
                self.stateLock.lock()
                self.sendInFlight = max(0, self.sendInFlight - 1)
                self.stateLock.unlock()
            }
        })
        return true
    }

    func stop() {
        stateLock.lock()
        let oldConn = connection
        let oldListener = listener
        connection = nil
        listener = nil
        rxBuffer.removeAll(keepingCapacity: false)
        sendInFlight = 0
        stateLock.unlock()

        oldConn?.cancel()
        oldListener?.cancel()
    }

    private func makeLowLatencyTCPParameters() -> NWParameters {
        let tcp = NWProtocolTCP.Options()
        tcp.noDelay = true
        tcp.enableKeepalive = true
        tcp.keepaliveIdle = 2
        return NWParameters(tls: nil, tcp: tcp)
    }

    private func attachConnection(_ conn: NWConnection) {
        stateLock.lock()
        let oldConn = connection
        rxBuffer.removeAll(keepingCapacity: false)
        sendInFlight = 0
        connection = conn
        stateLock.unlock()

        oldConn?.cancel()

        conn.stateUpdateHandler = { [weak self] state in
            guard let self else { return }
            switch state {
            case .ready:
                self.onClientConnected?()
                self.receiveLoop(conn)
            case .failed, .cancelled:
                self.stateLock.lock()
                if self.connection === conn {
                    self.connection = nil
                    self.rxBuffer.removeAll(keepingCapacity: false)
                    self.sendInFlight = 0
                }
                self.stateLock.unlock()
            default:
                break
            }
        }
        conn.start(queue: queue)
    }

    private func receiveLoop(_ conn: NWConnection) {
        conn.receive(minimumIncompleteLength: 1, maximumLength: 4096) { [weak self] data, _, isComplete, error in
            guard let self else { return }
            if let data, !data.isEmpty {
                self.rxBuffer.append(data)
                self.parseIncomingPackets()
            }
            if !isComplete && error == nil {
                self.receiveLoop(conn)
            }
        }
    }

    private func parseIncomingPackets() {
        while rxBuffer.count >= 16 {
            guard let magic: UInt16 = MirrorProtocol.readLE(rxBuffer, offset: 0),
                  magic == MirrorProtocol.magic,
                  let payloadSize: UInt64 = MirrorProtocol.readLE(rxBuffer, offset: 8) else {
                rxBuffer.removeAll(keepingCapacity: false)
                return
            }
            let total = 16 + Int(payloadSize)
            guard rxBuffer.count >= total else { return }

            let rawType = rxBuffer[3]
            let payload = rxBuffer.subdata(in: 16..<total)
            rxBuffer.removeSubrange(0..<total)

            if let type = MirrorProtocol.PacketType(rawValue: rawType) {
                switch type {
                case .requestKeyframe:
                    onKeyframeRequested?()
                case .ping:
                    if let tSender: UInt64 = MirrorProtocol.readLE(payload, offset: 0) {
                        var body = Data(capacity: 8)
                        MirrorProtocol.appendLE(MirrorProtocol.nowNanoseconds(), to: &body)
                        let pong = MirrorProtocol.makeTimedPacket(type: .pong, flags: 0, timestampNs: tSender, body: body)
                        _ = sendRaw(pong)
                    }
                default:
                    break
                }
            }
        }
    }
}
