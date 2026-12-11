/**
 * [INPUT]: depends on HarnessInvocation for command parsing and execution.
 * [OUTPUT]: provides the executable entry point.
 * [POS]: top-level command-line shell of the MinisHarness executable.
 * [PROTOCOL]: Update this header on change, then check CLAUDE.md
 */
import Darwin
import Foundation

@main
struct MinisHarness {
    static func main() async {
        do {
            let invocation = try HarnessInvocation.parse(CommandLine.arguments)
            let status = try await invocation.run()
            exit(status)
        } catch InvocationParseError.help {
            print(HarnessInvocation.usage)
            exit(0)
        } catch let error as InvocationParseError {
            writeStandardError("error: \(error.message)\n\n\(HarnessInvocation.usage)\n")
            exit(2)
        } catch {
            writeStandardError("error: \(error.localizedDescription)\n")
            exit(1)
        }
    }
}

func writeStandardError(_ message: String) {
    FileHandle.standardError.write(Data(message.utf8))
}
