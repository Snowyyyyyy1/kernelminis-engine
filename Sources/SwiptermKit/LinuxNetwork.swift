import Foundation
import LibSwipterm

public struct LinuxPort: Hashable, Codable, Sendable {
    public enum TransportProtocol: String, Codable, Sendable {
        case tcp
        case udp
    }

    public let transportProtocol: TransportProtocol
    public let number: UInt16

    public init(_ transportProtocol: TransportProtocol, _ number: UInt16) {
        self.transportProtocol = transportProtocol
        self.number = number
    }
}

public struct LinuxNetworkStatus: Sendable, Equatable {
    public struct Port: Sendable, Equatable, Identifiable {
        public let id: LinuxPort
        public let isForwarded: Bool
        public let processes: [Process]
        public let bindings: [Binding]
    }

    public struct Process: Sendable, Equatable {
        public let address: String
        public let pid: Int32?
        public let name: String?
        public let isSession: Bool
    }

    public struct Binding: Sendable, Equatable {
        public enum State: Sendable, Equatable {
            case bound
            case pending
            case addressInUse
            case failed(String)
        }

        public let address: String
        public let state: State
    }

    public let ports: [Port]
}

extension LinuxRuntime {
    public var networkStatus: LinuxNetworkStatus {
        let status = network.status()!
        return LinuxNetworkStatus(
            ports: (0 ..< status.portCount()).map { index in
                let port = status.port(index)!
                return LinuxNetworkStatus.Port(
                    id: LinuxPort(port.udp ? .udp : .tcp, UInt16(port.port)),
                    isForwarded: port.forwarded,
                    processes: (0 ..< port.processCount()).map { index in
                        let process = port.process(index)!
                        return LinuxNetworkStatus.Process(
                            address: process.address,
                            pid: process.pid == 0 ? nil : process.pid,
                            name: process.name.isEmpty ? nil : process.name,
                            isSession: process.session
                        )
                    },
                    bindings: (0 ..< port.bindingCount()).map { index in
                        let binding = port.binding(index)!
                        let state: LinuxNetworkStatus.Binding.State = if binding.bound {
                            .bound
                        } else if binding.addressInUse {
                            .addressInUse
                        } else if !binding.error.isEmpty {
                            .failed(binding.error)
                        } else {
                            .pending
                        }
                        return LinuxNetworkStatus.Binding(address: binding.address, state: state)
                    }
                )
            }
        )
    }

    public func setForwarding(_ port: LinuxPort, enabled: Bool) {
        network.setForwarding(port.transportProtocol == .udp, port: Int32(port.number), enabled: enabled)
    }

    public func observeNetworkStatus(_ handler: @escaping @Sendable () -> Void) {
        network.setStatusHandler(NetworkStatusHandler(handler: handler))
    }
}

private final class NetworkStatusHandler: NSObject, LibswiptermNetworkStatusHandlerProtocol, Sendable {
    private let handler: @Sendable () -> Void

    init(handler: @escaping @Sendable () -> Void) {
        self.handler = handler
    }

    func statusChanged() {
        handler()
    }
}
