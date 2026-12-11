/**
 * [INPUT]: depends on LinuxRuntime, LinuxProcess, LinuxRootImage, LinuxRootImageBuilder, and LinuxSignal from SwiptermKit/SwiptermKernel.
 * [OUTPUT]: provides HarnessRunner, CapturedExecution, and HarnessError.
 * [POS]: integration layer that builds root images from tar layers, boots the guest, runs file-captured commands, verifies virtiofs, and shuts the runtime down.
 * [PROTOCOL]: Update this header on change, then check CLAUDE.md
 */
import Foundation
import SwiptermKernel
import SwiptermKit

enum HarnessError: LocalizedError {
    case invalidRoot(String)
    case invalidHostDirectory(String)
    case testFailed(String)

    var errorDescription: String? {
        switch self {
        case let .invalidRoot(path):
            "invalid SwiptermKit root image at \(path): expected swipterm.json metadata version 2 and root.ext4"
        case let .invalidHostDirectory(path):
            "invalid host directory at \(path): expected an existing directory"
        case let .testFailed(message):
            message
        }
    }
}

struct CapturedExecution {
    let termination: LinuxProcess.Termination
    let timedOut: Bool
    let duration: TimeInterval
    let stdout: Data
    let stderr: Data
}

struct HarnessRunner {
    private static let guestMountPoint = "/run/minis-host/test"
    private static let environment: [String: String] = [
        "HOME": "/root",
        "LANG": "C.UTF-8",
        "PATH": "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
        "TERM": "linux",
    ]

    let bootTimeout: TimeInterval
    let commandTimeout: TimeInterval

    func bootTest(root: URL) async throws -> Int32 {
        try validateRoot(root)
        print("root: \(root.path)")
        print("boot configuration: init=.managed kernel=.native(.swipterm)")
        return try await withRuntime(root: root) { runtime in
            let command = """
            printf 'harness-boot-ok\\n'
            uname -a
            id
            printf 'harness-stderr-ok\\n' >&2
            if [ -r /etc/os-release ]; then head -n 2 /etc/os-release; fi
            """
            let captured = try await runCaptured(runtime: runtime, shellCommand: command)
            printCaptured(captured, heading: "boot smoke command")

            var failures: [String] = []
            if case .exited(0) = captured.termination {
            } else {
                failures.append("guest command did not exit with status 0")
            }
            if captured.timedOut {
                failures.append("guest command timed out")
            }
            let stdout = String(decoding: captured.stdout, as: UTF8.self)
            let stderr = String(decoding: captured.stderr, as: UTF8.self)
            if !stdout.contains("harness-boot-ok") {
                failures.append("stdout capture is missing harness-boot-ok")
            }
            if !stdout.contains("Linux") {
                failures.append("stdout capture is missing uname Linux output")
            }
            if !stdout.contains("uid=") {
                failures.append("stdout capture is missing id output")
            }
            if !stderr.contains("harness-stderr-ok") {
                failures.append("stderr capture is missing harness-stderr-ok")
            }
            guard failures.isEmpty else {
                throw HarnessError.testFailed("boot-test failed: \(failures.joined(separator: "; "))")
            }
            print("boot-test: PASS")
            return 0
        }
    }

    func mountTest(root: URL, hostDirectory: URL) async throws -> Int32 {
        try validateRoot(root)
        try validateHostDirectory(hostDirectory)

        let unique = UUID().uuidString.lowercased()
        let hostProbeName = "minis-harness-host-\(unique).txt"
        let guestProbeName = "minis-harness-guest-\(unique).txt"
        let hostProbeURL = hostDirectory.appendingPathComponent(hostProbeName)
        let guestProbeURL = hostDirectory.appendingPathComponent(guestProbeName)
        defer {
            try? FileManager.default.removeItem(at: hostProbeURL)
            try? FileManager.default.removeItem(at: guestProbeURL)
        }

        print("root: \(root.path)")
        print("host directory: \(hostDirectory.path)")
        print("boot configuration: init=.managed kernel=.native(.swipterm)")
        return try await withRuntime(root: root) { runtime in
            try await runtime.mount(hostDirectory, at: Self.guestMountPoint, readOnly: false)
            print("mount: \(hostDirectory.path) -> \(Self.guestMountPoint)")

            let hostToken = "host-to-guest-\(unique)"
            let guestToken = "guest-to-host-\(unique)"
            try hostToken.write(to: hostProbeURL, atomically: true, encoding: .utf8)

            let guestHostProbePath = "\(Self.guestMountPoint)/\(hostProbeName)"
            let guestGuestProbePath = "\(Self.guestMountPoint)/\(guestProbeName)"

            let hostToGuest = try await runCaptured(
                runtime: runtime,
                shellCommand: "cat \(shellQuote(guestHostProbePath))"
            )
            printCaptured(hostToGuest, heading: "host-to-guest probe")

            let writeProbe = try await runCaptured(
                runtime: runtime,
                shellCommand: "printf '%s' \(shellQuote(guestToken)) > \(shellQuote(guestGuestProbePath))"
            )
            printCaptured(writeProbe, heading: "guest-to-host write probe")

            var failures: [String] = []
            if case .exited(0) = hostToGuest.termination {
            } else {
                failures.append("host-to-guest read did not exit with status 0")
            }
            if hostToGuest.stdout != Data(hostToken.utf8) {
                failures.append("guest did not read the exact host-written token")
            }
            if case .exited(0) = writeProbe.termination {
            } else {
                failures.append("guest-to-host write did not exit with status 0")
            }
            let hostVisibleGuestData = try Data(contentsOf: guestProbeURL)
            if hostVisibleGuestData != Data(guestToken.utf8) {
                failures.append("host did not see the exact guest-written token")
            }
            guard failures.isEmpty else {
                throw HarnessError.testFailed("mount-test failed: \(failures.joined(separator: "; "))")
            }

            try await runtime.unmount(at: Self.guestMountPoint)
            print("unmount: ok")
            print("host-to-guest visibility: PASS")
            print("guest-to-host visibility: PASS")
            print("mount-test: PASS")
            return 0
        }
    }

    func makeRoot(root: URL, layers: [URL]) async throws -> Int32 {
        guard !FileManager.default.fileExists(atPath: root.path) else {
            throw HarnessError.testFailed("make-root: \(root.path) already exists")
        }
        let builder = try LinuxRootImageBuilder(root: root)
        let sized = try layers.map { url in
            let size = try url.resourceValues(forKeys: [.fileSizeKey]).fileSize ?? 0
            return LinuxRootLayer(url: url, size: Int64(size))
        }
        try await builder.addLayers(sized) { _ in }
        try await builder.finish()
        print("make-root: wrote \(root.path) from \(layers.count) layer(s)")
        return 0
    }

    func execFile(root: URL, shellCommand: String) async throws -> Int32 {
        try validateRoot(root)
        print("root: \(root.path)")
        print("shell command: \(shellCommand)")
        print("boot configuration: init=.managed kernel=.native(.swipterm)")
        return try await withRuntime(root: root) { runtime in
            // MINIS_HARNESS_HOSTDIR=<dir> mounts a host directory at /run/minis-host/work (read-write)
            // so a workload suite can be run without copying it into the root image.
            if let hostPath = ProcessInfo.processInfo.environment["MINIS_HARNESS_HOSTDIR"], !hostPath.isEmpty {
                try await runtime.mount(URL(fileURLWithPath: hostPath, isDirectory: true), at: "/run/minis-host/work", readOnly: false)
                print("mount: \(hostPath) -> /run/minis-host/work")
            }
            let captured = try await runCaptured(runtime: runtime, shellCommand: shellCommand)
            printCaptured(captured, heading: "exec-file command")
            switch captured.termination {
            case let .exited(status):
                if status == 0 {
                    print("exec-file: PASS")
                } else {
                    print("exec-file: guest command exited with status \(status)")
                }
                return status
            case let .signaled(signal):
                print("exec-file: guest command was signaled \(signal.rawValue)")
                return 1
            }
        }
    }

    private func validateRoot(_ root: URL) throws {
        guard LinuxRootImage.isInstalled(at: root) else {
            throw HarnessError.invalidRoot(root.path)
        }
    }

    private func validateHostDirectory(_ directory: URL) throws {
        var isDirectory: ObjCBool = false
        guard FileManager.default.fileExists(atPath: directory.path, isDirectory: &isDirectory), isDirectory.boolValue else {
            throw HarnessError.invalidHostDirectory(directory.path)
        }
    }

    private func withRuntime<Result>(
        root: URL,
        operation: (LinuxRuntime) async throws -> Result
    ) async throws -> Result {
        let configuration = LinuxRuntime.Configuration(
            root: root,
            initMode: .managed,
            kernel: .native(.swipterm),
            hostname: "minis-harness",
            forwarding: [:],
            blocksDevicePairing: true
        )
        let environment = ProcessInfo.processInfo.environment
        if environment["MINIS_HARNESS_JIT"] == "1" {
            try LinuxRuntime.prepareJIT()
            LinuxRuntime.isJITEnabled = true
        }
        print("jit: prepared=\(LinuxRuntime.isJITPrepared) enabled=\(LinuxRuntime.isJITEnabled)")
        let bootStarted = Date()
        let runtime = try await LinuxRuntime.boot(configuration) { _ in }
        do {
            try await runtime.waitReady(timeout: bootTimeout)
            print("runtime ready: \(formatSeconds(Date().timeIntervalSince(bootStarted)))s")
            let result = try await operation(runtime)
            let aot = LinuxRuntime.aotStatistics
            print("aot: enabled=\(LinuxRuntime.isAOTEnabled) table=\(aot.tablePages)p/\(aot.tableBlocks)b decoded=\(aot.decodedPages)p bound=\(aot.boundPages)p/\(aot.boundBlocks)b jitcompiled=\(aot.jitBlocks)b family=\(aot.familyPages)p/\(aot.familyBlocks)b")
            runtime.shutdown()
            print("runtime shutdown: complete")
            return result
        } catch {
            runtime.shutdown()
            print("runtime shutdown: complete")
            throw error
        }
    }

    private func runCaptured(runtime: LinuxRuntime, shellCommand: String) async throws -> CapturedExecution {
        let unique = UUID().uuidString.lowercased()
        let stdoutPath = "/tmp/minis-harness-\(unique).stdout"
        let stderrPath = "/tmp/minis-harness-\(unique).stderr"
        let redirectedCommand = """
        (
        \(shellCommand)
        ) >\(shellQuote(stdoutPath)) 2>\(shellQuote(stderrPath))
        """

        let started = Date()
        let process = try await runtime.spawn(LinuxProcess.Configuration(
            executablePath: "/bin/sh",
            arguments: ["-c", redirectedCommand],
            environment: Self.environment,
            workingDirectory: "/",
            standardInput: .null,
            standardOutput: .null,
            standardError: .null
        ))
        let (termination, timedOut) = await waitForTermination(of: process, timeout: commandTimeout)
        let duration = Date().timeIntervalSince(started)
        let stdout = try await readGuestFileIfPresent(runtime: runtime, path: stdoutPath)
        let stderr = try await readGuestFileIfPresent(runtime: runtime, path: stderrPath)
        try? await runtime.fileSystem.removeFile(stdoutPath)
        try? await runtime.fileSystem.removeFile(stderrPath)
        return CapturedExecution(
            termination: termination,
            timedOut: timedOut,
            duration: duration,
            stdout: stdout,
            stderr: stderr
        )
    }

    private func readGuestFileIfPresent(runtime: LinuxRuntime, path: String) async throws -> Data {
        do {
            return try await runtime.fileSystem.contents(of: path)
        } catch let error as LinuxError where error == .ENOENT {
            return Data()
        }
    }

    private func waitForTermination(
        of process: LinuxProcess,
        timeout: TimeInterval
    ) async -> (termination: LinuxProcess.Termination, timedOut: Bool) {
        let timeoutState = TimeoutState()
        let timeoutNanoseconds = UInt64(timeout * 1_000_000_000)
        let killer = Task {
            try? await Task.sleep(nanoseconds: timeoutNanoseconds)
            guard !Task.isCancelled else { return }
            do {
                try process.send(.kill)
                timeoutState.markFired()
            } catch {
                // The process may already have exited. Its termination result remains authoritative.
            }
        }
        let termination = await process.termination
        killer.cancel()
        return (termination, timeoutState.didFire)
    }

    private func printCaptured(_ captured: CapturedExecution, heading: String) {
        let suffix = captured.timedOut ? " after timeout kill" : ""
        print("\(heading) termination: \(terminationDescription(captured.termination)) in \(formatSeconds(captured.duration))s\(suffix)")
        print("\(heading) stdout bytes: \(captured.stdout.count)")
        print("--- \(heading) stdout ---")
        print(displayString(captured.stdout))
        print("\(heading) stderr bytes: \(captured.stderr.count)")
        print("--- \(heading) stderr ---")
        print(displayString(captured.stderr))
    }

    private func terminationDescription(_ termination: LinuxProcess.Termination) -> String {
        switch termination {
        case let .exited(status):
            "exited(\(status))"
        case let .signaled(signal):
            "signaled(\(signal.rawValue))"
        }
    }

    private func displayString(_ data: Data) -> String {
        data.isEmpty ? "<empty>" : String(decoding: data, as: UTF8.self)
    }

    private func formatSeconds(_ seconds: TimeInterval) -> String {
        String(format: "%.2f", seconds)
    }
}

private final class TimeoutState: @unchecked Sendable {
    private let lock = NSLock()
    private var fired = false

    func markFired() {
        lock.lock()
        fired = true
        lock.unlock()
    }

    var didFire: Bool {
        lock.lock()
        defer { lock.unlock() }
        return fired
    }
}

private func shellQuote(_ value: String) -> String {
    "'" + value.replacingOccurrences(of: "'", with: "'\\''") + "'"
}
