/**
 * [INPUT]: depends on process arguments and HarnessRunner.
 * [OUTPUT]: provides HarnessInvocation parsing and dispatch (boot-test, mount-test, exec-file, make-root).
 * [POS]: command-line interface definition of the MinisHarness executable.
 * [PROTOCOL]: Update this header on change, then check CLAUDE.md
 */
import Foundation

enum InvocationParseError: Error {
    case help
    case usage(String)

    var message: String {
        switch self {
        case .help:
            "help"
        case let .usage(message):
            message
        }
    }
}

enum HarnessCommand {
    case bootTest(root: URL)
    case mountTest(root: URL, hostDirectory: URL)
    case execFile(root: URL, shellCommand: String)
    case makeRoot(root: URL, layers: [URL])
}

struct HarnessInvocation {
    static let usage = """
    usage: minis-harness [options] <command> [arguments]

    Commands:
      boot-test <root>
          Boot the root image and run a /bin/sh smoke test.

      mount-test <root> <hostdir>
          Mount <hostdir> at /run/minis-host/test and verify both directions.

      exec-file <root> <shell-command>
          Run one shell command through /bin/sh -c and print captured output.
          Prefer quoting the command as one argument. Multiple trailing arguments
          are joined with spaces for convenience.

      make-root <root> <layer.tar[.gz]>...
          Write a new root image from tar layers, the first one at the bottom
          (for example an Alpine minirootfs). <root> must not exist.

    Options:
      --boot-timeout <seconds>     Readiness timeout, default 30.
      --command-timeout <seconds>  Guest command timeout, default 20.
      --help                       Show this help.

    The root must contain swipterm.json metadata version 2 and root.ext4.
    """

    let command: HarnessCommand
    let bootTimeout: TimeInterval
    let commandTimeout: TimeInterval

    static func parse(_ arguments: [String]) throws(InvocationParseError) -> HarnessInvocation {
        var rest = Array(arguments.dropFirst())
        var bootTimeout = 30.0
        var commandTimeout = 20.0

        while let first = rest.first, first.hasPrefix("--") {
            switch first {
            case "--help":
                throw .help
            case "--boot-timeout", "--command-timeout":
                guard rest.count >= 2 else {
                    throw .usage("\(first) requires a value")
                }
                let valueText = rest[1]
                guard let value = Double(valueText), value.isFinite, value > 0, value <= 24 * 60 * 60 else {
                    throw .usage("\(first) requires a positive finite number of seconds up to 86400")
                }
                if first == "--boot-timeout" {
                    bootTimeout = value
                } else {
                    commandTimeout = value
                }
                rest.removeFirst(2)
            default:
                throw .usage("unknown option \(first)")
            }
        }

        guard let subcommand = rest.first else {
            throw .usage("missing command")
        }
        rest.removeFirst()

        let command: HarnessCommand
        switch subcommand {
        case "boot-test":
            guard rest.count == 1 else {
                throw .usage("boot-test requires exactly <root>")
            }
            command = .bootTest(root: absoluteFileURL(rest[0]))
        case "mount-test":
            guard rest.count == 2 else {
                throw .usage("mount-test requires exactly <root> <hostdir>")
            }
            command = .mountTest(root: absoluteFileURL(rest[0]), hostDirectory: absoluteFileURL(rest[1]))
        case "exec-file":
            guard rest.count >= 2 else {
                throw .usage("exec-file requires <root> and <shell-command>")
            }
            let shellCommand = rest.dropFirst().joined(separator: " ")
            guard !shellCommand.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else {
                throw .usage("exec-file requires a non-empty shell command")
            }
            command = .execFile(root: absoluteFileURL(rest[0]), shellCommand: shellCommand)
        case "make-root":
            guard rest.count >= 2 else {
                throw .usage("make-root requires <root> and at least one <layer>")
            }
            command = .makeRoot(root: absoluteFileURL(rest[0]), layers: rest.dropFirst().map(absoluteFileURL))
        case "help":
            throw .help
        default:
            throw .usage("unknown command \(subcommand)")
        }

        return HarnessInvocation(command: command, bootTimeout: bootTimeout, commandTimeout: commandTimeout)
    }

    func run() async throws -> Int32 {
        let runner = HarnessRunner(bootTimeout: bootTimeout, commandTimeout: commandTimeout)
        switch command {
        case let .bootTest(root):
            return try await runner.bootTest(root: root)
        case let .mountTest(root, hostDirectory):
            return try await runner.mountTest(root: root, hostDirectory: hostDirectory)
        case let .execFile(root, shellCommand):
            return try await runner.execFile(root: root, shellCommand: shellCommand)
        case let .makeRoot(root, layers):
            return try await runner.makeRoot(root: root, layers: layers)
        }
    }
}

func absoluteFileURL(_ path: String) -> URL {
    let expanded = (path as NSString).expandingTildeInPath
    let absolute: String
    if (expanded as NSString).isAbsolutePath {
        absolute = expanded
    } else {
        absolute = (FileManager.default.currentDirectoryPath as NSString).appendingPathComponent(expanded)
    }
    return URL(fileURLWithPath: (absolute as NSString).standardizingPath)
}
