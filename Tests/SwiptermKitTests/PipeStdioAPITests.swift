import Foundation
import XCTest

import SwiptermKit

final class PipeStdioAPITests: XCTestCase {
    func testPipeConfigurationAndAccessorsCompile() {
        let configuration = LinuxProcess.Configuration(
            executablePath: "/bin/sh",
            arguments: ["-c", "cat"],
            environment: [:],
            standardInput: .pipe,
            standardOutput: .pipe,
            standardError: .pipe
        )
        _ = configuration

        let usePipes: (LinuxProcess) async throws -> Void = { process in
            if let input = process.standardInput {
                try await input.write(Data("input".utf8))
                input.close()
            }
            _ = try await process.standardOutput?.read()
            _ = try await process.standardError?.read()
        }
        _ = usePipes
    }

    func testExistingStdioCasesCompile() {
        let terminalIO: (LinuxTerminal) -> LinuxProcess.StandardIO = { .terminal($0) }
        _ = terminalIO
        _ = LinuxProcess.Configuration(
            executablePath: "/bin/true",
            environment: [:],
            standardInput: .null,
            standardOutput: .null,
            standardError: .null
        )
    }
}
