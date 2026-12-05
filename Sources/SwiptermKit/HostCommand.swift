import CSwiptermKit
import Foundation

public struct HostCommandInvocation: Sendable {
    public let arguments: [String]
    public let environment: [String: String]
    public let workingDirectory: String
    public let standardInput: LinuxPipeReader
    public let standardOutput: LinuxPipeWriter
    public let standardError: LinuxPipeWriter
    public let terminalResizes: AsyncStream<LinuxTerminal.Size>
    let handle: UnsafeSendable<OpaquePointer>

    public func enableRawTerminal() async throws -> LinuxTerminal.Size? {
        let handle = handle
        return try await blocking {
            var columns: UInt16 = 0
            var rows: UInt16 = 0
            let status = swipterm_invocation_raw_tty(handle.value, &columns, &rows)
            if status == -LinuxError.ENOTTY.rawValue {
                return nil
            }
            try check(status)
            return LinuxTerminal.Size(columns: columns, rows: rows)
        }
    }
}

final class CommandBox: Sendable {
    let name: String
    let handler: @Sendable (HostCommandInvocation) async throws -> Int32

    init(name: String, handler: @escaping @Sendable (HostCommandInvocation) async throws -> Int32) {
        self.name = name
        self.handler = handler
    }

    func start(
        _ invocation: OpaquePointer,
        arguments: [String],
        environment: [String: String],
        workingDirectory: String,
        descriptors: (Int32, Int32, Int32)
    ) -> InvocationBox {
        let (resizes, resizeContinuation) = AsyncStream.makeStream(
            of: LinuxTerminal.Size.self,
            bufferingPolicy: .bufferingNewest(1)
        )
        let context = HostCommandInvocation(
            arguments: arguments,
            environment: environment,
            workingDirectory: workingDirectory,
            standardInput: LinuxPipeReader(fileDescriptor: descriptors.0),
            standardOutput: LinuxPipeWriter(fileDescriptor: descriptors.1),
            standardError: LinuxPipeWriter(fileDescriptor: descriptors.2),
            terminalResizes: resizes,
            handle: UnsafeSendable(value: invocation)
        )
        let handle = context.handle
        let task = Task { [name, handler] in
            var status: Int32
            do {
                status = try await handler(context)
            } catch is CancellationError {
                status = 1
            } catch {
                status = 1
                try? await context.standardError.write(Data("\(name): \(error.localizedDescription)\n".utf8))
            }
            resizeContinuation.finish()
            context.standardInput.close()
            context.standardOutput.close()
            context.standardError.close()
            swipterm_invocation_finish(handle.value, status)
            swipterm_invocation_release(handle.value)
        }
        return InvocationBox(task: task, resizes: resizeContinuation)
    }
}

final class InvocationBox: Sendable {
    let task: Task<Void, Never>
    let resizes: AsyncStream<LinuxTerminal.Size>.Continuation

    init(task: Task<Void, Never>, resizes: AsyncStream<LinuxTerminal.Size>.Continuation) {
        self.task = task
        self.resizes = resizes
    }
}
