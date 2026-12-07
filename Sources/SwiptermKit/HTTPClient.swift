import Foundation
import LibSwipterm

extension LibswiptermHTTPRequest: @retroactive @unchecked Sendable {}
extension LibswiptermHTTPResponse: @retroactive @unchecked Sendable {}

public enum HTTPClient {
    public static func data(from url: URL) async throws -> (Data, HTTPURLResponse) {
        try await data(for: URLRequest(url: url))
    }

    public static func data(for request: URLRequest) async throws -> (Data, HTTPURLResponse) {
        let (call, response, httpResponse) = try await execute(request)
        let data = try await perform(call) {
            var error: NSError?
            let body = LibswiptermReadHTTPResponseBody(response, &error)
            if let error {
                throw error
            }
            return body ?? Data()
        }
        return (data, httpResponse)
    }

    public static func download(
        from url: URL,
        to destination: URL,
        progress: @escaping @Sendable (_ bytesWritten: Int64, _ totalBytes: Int64?) -> Void
    ) async throws -> HTTPURLResponse {
        try await download(for: URLRequest(url: url), to: destination, progress: progress)
    }

    public static func download(
        for request: URLRequest,
        to destination: URL,
        digest: String? = nil,
        size: Int64? = nil,
        progress: @escaping @Sendable (_ bytesWritten: Int64, _ totalBytes: Int64?) -> Void
    ) async throws -> HTTPURLResponse {
        let (call, response, httpResponse) = try await execute(request)
        guard (200 ..< 300).contains(httpResponse.statusCode) else {
            response.close()
            return httpResponse
        }
        let handler = DownloadHandler(onProgress: progress)
        try await perform(call) {
            try response.download(destination.path, digest: digest ?? "", size: size ?? -1, handler: handler)
        }
        return httpResponse
    }

    private static func execute(_ request: URLRequest) async throws -> (LibswiptermHTTPRequest, LibswiptermHTTPResponse, HTTPURLResponse) {
        var error: NSError?
        guard let call = LibswiptermNewHTTPRequest(request.url!.absoluteString, &error) else {
            throw error!
        }
        if let method = request.httpMethod {
            call.setMethod(method)
        }
        for (name, value) in request.allHTTPHeaderFields ?? [:] {
            call.setHeader(name, value: value)
        }
        let response = try await perform(call) { try call.execute() }
        var headers: [String: String] = [:]
        for index in 0 ..< response.headerCount() {
            headers[response.headerName(index)] = response.headerValue(index)
        }
        let httpResponse = HTTPURLResponse(
            url: URL(string: response.url())!,
            statusCode: Int(response.statusCode()),
            httpVersion: nil,
            headerFields: headers
        )!
        return (call, response, httpResponse)
    }

    private static func perform<Result: Sendable>(
        _ call: LibswiptermHTTPRequest,
        _ body: @escaping @Sendable () throws -> Result
    ) async throws -> Result {
        do {
            return try await withTaskCancellationHandler {
                try await blocking(body)
            } onCancel: {
                call.cancel()
            }
        } catch {
            if Task.isCancelled {
                throw CancellationError()
            }
            if call.timedOut() {
                throw URLError(.timedOut)
            }
            if let code = POSIXErrorCode(rawValue: call.errorNumber()) {
                throw POSIXError(code, userInfo: [NSLocalizedDescriptionKey: error.localizedDescription])
            }
            throw error
        }
    }
}

private final class DownloadHandler: NSObject, LibswiptermHTTPDownloadHandlerProtocol, Sendable {
    private let onProgress: @Sendable (_ bytesWritten: Int64, _ totalBytes: Int64?) -> Void

    init(onProgress: @escaping @Sendable (_ bytesWritten: Int64, _ totalBytes: Int64?) -> Void) {
        self.onProgress = onProgress
    }

    func progress(_ written: Int64, total: Int64) {
        onProgress(written, total < 0 ? nil : total)
    }
}
