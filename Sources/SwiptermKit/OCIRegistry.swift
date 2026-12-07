import CryptoKit
import Foundation

public enum OCIError: LocalizedError, Hashable, Sendable {
    case invalidReference(String)
    case httpStatus(Int, URL)
    case authenticationRequired(String)
    case unsupportedManifest(String)
    case platformUnavailable([OCIPlatform])
    case multipleImages
    case digestMismatch(String)
    case unsupportedDigest(String)
    case notImageArchive
    case missingBlob(String)

    public var errorDescription: String? {
        switch self {
        case let .invalidReference(reference):
            "Invalid image reference: \(reference)."
        case let .httpStatus(status, url):
            "The registry returned HTTP \(status) for \(url.absoluteString)."
        case let .authenticationRequired(registry):
            "\(registry) requires authentication."
        case let .unsupportedManifest(mediaType):
            "Unsupported image manifest: \(mediaType)."
        case let .platformUnavailable(platforms):
            platforms.isEmpty
                ? "The image has no \(OCIPlatform.target) variant."
                : "The image has no \(OCIPlatform.target) variant. Available: \(platforms.map(\.description).joined(separator: ", "))."
        case .multipleImages:
            "The archive contains more than one image."
        case let .digestMismatch(digest):
            "The content does not match digest \(digest)."
        case let .unsupportedDigest(digest):
            "Unsupported digest algorithm: \(digest)."
        case .notImageArchive:
            "The archive is not a container image."
        case let .missingBlob(name):
            "The archive is missing \(name)."
        }
    }
}

public struct OCIReference: Hashable, Codable, Sendable, CustomStringConvertible {
    public let registry: String
    public let repository: String
    public let tag: String?
    public let digest: String?

    public init(parsing string: String) throws {
        var remainder = Substring(string.trimmingCharacters(in: .whitespaces))
        var digest: String?
        if let at = remainder.firstIndex(of: "@") {
            digest = String(remainder[remainder.index(after: at)...])
            remainder = remainder[..<at]
        }
        var tag: String?
        let lastSlash = remainder.lastIndex(of: "/") ?? remainder.startIndex
        if let colon = remainder[lastSlash...].lastIndex(of: ":") {
            tag = String(remainder[remainder.index(after: colon)...])
            remainder = remainder[..<colon]
        }
        var components = remainder.split(separator: "/", omittingEmptySubsequences: false).map(String.init)
        var registry = "docker.io"
        if components.count > 1, let first = components.first, first.contains(".") || first.contains(":") || first == "localhost" {
            registry = first == "index.docker.io" ? "docker.io" : first
            components.removeFirst()
        }
        if registry == "docker.io", components.count == 1 {
            components.insert("library", at: 0)
        }
        let port = registry.range(of: #"(?<=:)[0-9]+$"#, options: .regularExpression).map { registry[$0] }
        guard Self.matches(Self.registryPattern, registry),
              port.map({ (UInt16($0) ?? 0) > 0 }) != false,
              components.allSatisfy({ Self.matches(Self.repositoryPattern, $0) }),
              tag.map({ Self.matches(Self.tagPattern, $0) }) != false,
              digest.map({ Self.matches(Self.digestPattern, $0) }) != false
        else {
            throw OCIError.invalidReference(string)
        }
        self.registry = registry
        repository = components.joined(separator: "/")
        self.tag = tag ?? (digest == nil ? "latest" : nil)
        self.digest = digest
    }

    private static let registryPattern = try! NSRegularExpression(
        pattern: #"^(?:[A-Za-z0-9](?:[A-Za-z0-9-]*[A-Za-z0-9])?(?:\.[A-Za-z0-9](?:[A-Za-z0-9-]*[A-Za-z0-9])?)*|\[[0-9A-Fa-f:.]+\])(?::[0-9]{1,5})?$"#
    )
    private static let repositoryPattern = try! NSRegularExpression(pattern: #"^[a-z0-9]+(?:(?:[._]|__|-+)[a-z0-9]+)*$"#)
    private static let tagPattern = try! NSRegularExpression(pattern: #"^[A-Za-z0-9_][A-Za-z0-9_.-]{0,127}$"#)
    private static let digestPattern = try! NSRegularExpression(pattern: #"^[a-z0-9]+(?:[+._-][a-z0-9]+)*:[A-Za-z0-9=_-]+$"#)

    private static func matches(_ pattern: NSRegularExpression, _ string: String) -> Bool {
        pattern.firstMatch(in: string, range: NSRange(string.startIndex..., in: string)) != nil
    }

    public var description: String {
        var string = registry + "/" + repository
        if let tag {
            string += ":" + tag
        }
        if let digest {
            string += "@" + digest
        }
        return string
    }

    var host: String {
        registry == "docker.io" ? "registry-1.docker.io" : registry
    }

    func url(_ kind: String, _ selector: String) -> URL {
        URL(string: "https://\(host)/v2/\(repository)/\(kind)/\(selector)")!
    }
}

public struct OCIPlatform: Hashable, Codable, Sendable, CustomStringConvertible {
    public let architecture: String
    public let os: String
    public let variant: String?

    static let target = OCIPlatform(architecture: "arm64", os: "linux", variant: nil)

    public var description: String {
        [os, architecture, variant].compactMap(\.self).joined(separator: "/")
    }

    var isTarget: Bool {
        os == Self.target.os && architecture == Self.target.architecture
    }
}

public struct OCIDescriptor: Hashable, Codable, Sendable {
    public let mediaType: String?
    public let digest: String
    public let size: Int64
    public let platform: OCIPlatform?
    public let annotations: [String: String]?
}

public struct OCIImageConfiguration: Hashable, Codable, Sendable {
    public struct Config: Hashable, Codable, Sendable {
        public let environment: [String]?
        public let entrypoint: [String]?
        public let command: [String]?
        public let workingDirectory: String?
        public let user: String?

        enum CodingKeys: String, CodingKey {
            case environment = "Env"
            case entrypoint = "Entrypoint"
            case command = "Cmd"
            case workingDirectory = "WorkingDir"
            case user = "User"
        }
    }

    public let architecture: String
    public let os: String
    public let variant: String?
    public let config: Config?

    var platform: OCIPlatform {
        OCIPlatform(architecture: architecture, os: os, variant: variant)
    }
}

public struct OCIImage: Hashable, Codable, Sendable {
    public let reference: OCIReference
    public let digest: String
    public let manifestDigest: String
    public let layers: [OCIDescriptor]
    public let configuration: OCIImageConfiguration
}

struct OCIManifest: Decodable {
    static let imageIndexTypes: Set = [
        "application/vnd.oci.image.index.v1+json",
        "application/vnd.docker.distribution.manifest.list.v2+json",
    ]
    static let configTypes: Set = [
        "application/vnd.oci.image.config.v1+json",
        "application/vnd.docker.container.image.v1+json",
    ]

    let schemaVersion: Int?
    let mediaType: String?
    let config: OCIDescriptor?
    let layers: [OCIDescriptor]?
    let manifests: [OCIDescriptor]?

    static func decode(_ data: Data) throws -> OCIManifest {
        let manifest = try JSONDecoder().decode(OCIManifest.self, from: data)
        guard manifest.schemaVersion == 2, manifest.manifests != nil || manifest.config != nil && manifest.layers != nil else {
            throw OCIError.unsupportedManifest(manifest.mediaType ?? "schema \(manifest.schemaVersion ?? 0)")
        }
        if let config = manifest.config, let mediaType = config.mediaType, !configTypes.contains(mediaType) {
            throw OCIError.unsupportedManifest(mediaType)
        }
        return manifest
    }

    static func select(_ manifests: [OCIDescriptor], where available: (OCIDescriptor) -> Bool = { _ in true }) throws -> OCIDescriptor {
        let candidates = manifests.filter {
            $0.platform?.isTarget == true && $0.annotations?["vnd.docker.reference.type"] != "attestation-manifest" && available($0)
        }
        if let selected = candidates.first(where: { $0.platform?.variant == nil || $0.platform?.variant == "v8" }) ?? candidates.first {
            return selected
        }
        let unspecified = manifests.filter { $0.platform == nil && available($0) }
        if Set(unspecified.map(\.digest)).count > 1 {
            throw OCIError.multipleImages
        }
        if let selected = unspecified.first {
            return selected
        }
        var platforms: [OCIPlatform] = []
        for platform in manifests.compactMap(\.platform) where platform.os != "unknown" && !platforms.contains(platform) {
            platforms.append(platform)
        }
        throw OCIError.platformUnavailable(platforms)
    }
}

func ociDigest(of data: Data) -> String {
    "sha256:" + SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
}

func verify(_ data: Data, digest: String) throws {
    let hash: [UInt8]
    switch digest.prefix(while: { $0 != ":" }) {
    case "sha256":
        hash = Array(SHA256.hash(data: data))
    case "sha512":
        hash = Array(SHA512.hash(data: data))
    default:
        throw OCIError.unsupportedDigest(digest)
    }
    guard digest.drop(while: { $0 != ":" }).dropFirst() == hash.map({ String(format: "%02x", $0) }).joined() else {
        throw OCIError.digestMismatch(digest)
    }
}

public actor OCIRegistryClient {
    private static let manifestTypes = [
        "application/vnd.oci.image.index.v1+json",
        "application/vnd.docker.distribution.manifest.list.v2+json",
        "application/vnd.oci.image.manifest.v1+json",
        "application/vnd.docker.distribution.manifest.v2+json",
    ].joined(separator: ", ")
    private static let maximumManifestDepth = 4

    private var tokens: [String: String] = [:]

    public init() {}

    public func resolve(_ reference: OCIReference) async throws -> OCIImage {
        let (data, response) = try await manifest(reference.digest ?? reference.tag!, of: reference)
        let digest = reference.digest ?? response.value(forHTTPHeaderField: "Docker-Content-Digest") ?? ociDigest(of: data)
        var manifestData = data
        var manifestDigest = digest
        for _ in 0 ..< Self.maximumManifestDepth {
            let manifest = try OCIManifest.decode(manifestData)
            if let manifests = manifest.manifests {
                let descriptor = try OCIManifest.select(manifests)
                manifestDigest = descriptor.digest
                manifestData = try await self.manifest(descriptor.digest, of: reference).0
                continue
            }
            let configData = try await send(URLRequest(url: reference.url("blobs", manifest.config!.digest)), for: reference) {
                try await HTTPClient.data(for: $0)
            }.0
            try verify(configData, digest: manifest.config!.digest)
            let configuration = try JSONDecoder().decode(OCIImageConfiguration.self, from: configData)
            guard configuration.platform.isTarget else {
                throw OCIError.platformUnavailable([configuration.platform])
            }
            return OCIImage(
                reference: reference,
                digest: digest,
                manifestDigest: manifestDigest,
                layers: manifest.layers!,
                configuration: configuration
            )
        }
        throw OCIError.unsupportedManifest("nested image index")
    }

    public func latestDigest(of reference: OCIReference) async throws -> String {
        let selector = reference.tag ?? reference.digest!
        var request = URLRequest(url: reference.url("manifests", selector))
        request.httpMethod = "HEAD"
        request.setValue(Self.manifestTypes, forHTTPHeaderField: "Accept")
        let response = try await send(request, for: reference) { try await HTTPClient.data(for: $0) }.1
        if let digest = response.value(forHTTPHeaderField: "Docker-Content-Digest") {
            return digest
        }
        return try await ociDigest(of: manifest(selector, of: reference).0)
    }

    public func tags(of reference: OCIReference) async throws -> [String] {
        struct Page: Decodable {
            let tags: [String]?
        }
        var tags: [String] = []
        var next: URL? = reference.url("tags", "list")
        while let url = next {
            let (data, response) = try await send(URLRequest(url: url), for: reference) { try await HTTPClient.data(for: $0) }
            tags += try JSONDecoder().decode(Page.self, from: data).tags ?? []
            next = response.value(forHTTPHeaderField: "Link")
                .flatMap { $0.split(separator: ">", maxSplits: 1).first?.drop { $0 == "<" || $0 == " " } }
                .flatMap { URL(string: String($0), relativeTo: url)?.absoluteURL }
        }
        return tags
    }

    public func download(
        _ layer: OCIDescriptor,
        of reference: OCIReference,
        to destination: URL,
        progress: @escaping @Sendable (_ bytesWritten: Int64, _ totalBytes: Int64?) -> Void
    ) async throws {
        _ = try await send(URLRequest(url: reference.url("blobs", layer.digest)), for: reference) {
            try await ((), HTTPClient.download(for: $0, to: destination, digest: layer.digest, size: layer.size, progress: progress))
        }
    }

    private func manifest(_ selector: String, of reference: OCIReference) async throws -> (Data, HTTPURLResponse) {
        var request = URLRequest(url: reference.url("manifests", selector))
        request.setValue(Self.manifestTypes, forHTTPHeaderField: "Accept")
        let (data, response) = try await send(request, for: reference) { try await HTTPClient.data(for: $0) }
        if selector.contains(":") {
            try verify(data, digest: selector)
        }
        return (data, response)
    }

    private func send<Result>(
        _ request: URLRequest,
        for reference: OCIReference,
        _ perform: (URLRequest) async throws -> (Result, HTTPURLResponse)
    ) async throws -> (Result, HTTPURLResponse) {
        let key = reference.host + "/" + reference.repository
        var request = request
        if let token = tokens[key] {
            request.setValue("Bearer " + token, forHTTPHeaderField: "Authorization")
        }
        var (result, response) = try await perform(request)
        if response.statusCode == 401 {
            let token = try await authenticate(
                response.value(forHTTPHeaderField: "WWW-Authenticate"),
                from: request.url!,
                for: reference
            )
            tokens[key] = token
            request.setValue("Bearer " + token, forHTTPHeaderField: "Authorization")
            (result, response) = try await perform(request)
        }
        guard (200 ..< 300).contains(response.statusCode) else {
            throw OCIError.httpStatus(response.statusCode, request.url!)
        }
        return (result, response)
    }

    private func authenticate(_ challenge: String?, from url: URL, for reference: OCIReference) async throws -> String {
        guard let challenge, let parameters = Self.bearerParameters(challenge),
              let realm = parameters["realm"].flatMap({ URL(string: $0, relativeTo: url)?.absoluteURL }),
              var components = URLComponents(url: realm, resolvingAgainstBaseURL: false)
        else {
            throw OCIError.authenticationRequired(reference.registry)
        }
        var query = components.queryItems ?? []
        if let service = parameters["service"] {
            query.append(URLQueryItem(name: "service", value: service))
        }
        query.append(URLQueryItem(name: "scope", value: parameters["scope"] ?? "repository:\(reference.repository):pull"))
        components.queryItems = query
        components.percentEncodedQuery = components.percentEncodedQuery?.replacingOccurrences(of: "+", with: "%2B")
        let (data, response) = try await HTTPClient.data(for: URLRequest(url: components.url!, cachePolicy: .reloadIgnoringLocalCacheData))
        guard (200 ..< 300).contains(response.statusCode) else {
            throw response.statusCode == 401
                ? OCIError.authenticationRequired(reference.registry)
                : OCIError.httpStatus(response.statusCode, components.url!)
        }
        struct Token: Decodable {
            let token: String?
            let accessToken: String?

            enum CodingKeys: String, CodingKey {
                case token
                case accessToken = "access_token"
            }
        }
        let token = try JSONDecoder().decode(Token.self, from: data)
        guard let value = token.token ?? token.accessToken else {
            throw OCIError.authenticationRequired(reference.registry)
        }
        return value
    }

    private static func bearerParameters(_ challenge: String) -> [String: String]? {
        guard let scheme = challenge.range(of: "bearer ", options: .caseInsensitive) else {
            return nil
        }
        var parameters: [String: String] = [:]
        var scanner = challenge[scheme.upperBound...]
        while true {
            scanner = scanner.drop { $0 == " " || $0 == "," }
            guard let equals = scanner.firstIndex(of: "="),
                  !scanner[..<equals].contains(" ")
            else {
                return parameters
            }
            let name = scanner[..<equals].lowercased()
            scanner = scanner[scanner.index(after: equals)...]
            let value: Substring
            if scanner.first == "\"" {
                scanner = scanner.dropFirst()
                let end = scanner.firstIndex(of: "\"") ?? scanner.endIndex
                value = scanner[..<end]
                scanner = end < scanner.endIndex ? scanner[scanner.index(after: end)...] : scanner[end...]
            } else {
                let end = scanner.firstIndex(of: ",") ?? scanner.endIndex
                value = scanner[..<end]
                scanner = scanner[end...]
            }
            parameters[name] = String(value)
        }
    }
}
