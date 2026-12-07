import Foundation

struct OCIImageArchive: Sendable {
    private struct DockerManifest: Decodable {
        let config: String
        let layers: [String]

        enum CodingKeys: String, CodingKey {
            case config = "Config"
            case layers = "Layers"
        }
    }

    private static let metadataSizeLimit: Int64 = 1 << 20
    private static let maximumLinkDepth = 16

    let url: URL
    private var entries: [String: LinuxArchiveReader.Entry] = [:]
    private var contents: [String: Data] = [:]

    init(url: URL) throws {
        self.url = url
        let reader = try LinuxArchiveReader(contentsOf: url)
        while let entry = try reader.next() {
            let name = Self.normalize(entry.name)
            entries[name] = entry
            if entry.type == .regular, entry.hardLinkTarget == nil, entry.size <= Self.metadataSizeLimit,
               name.hasSuffix(".json") || name.hasPrefix("blobs/")
            {
                contents[name] = try reader.readToEnd()
            }
        }
    }

    func image() throws -> (configuration: OCIImageConfiguration, layers: [(name: String, entry: LinuxArchiveReader.Entry)]) {
        let (configuration, layers) = try imageLayout()
        return try (configuration, layers.map { try resolve($0) })
    }

    func extract(_ names: Set<String>, to directory: URL) throws -> [String: URL] {
        let reader = try LinuxArchiveReader(contentsOf: url)
        var files: [String: URL] = [:]
        while files.count < names.count, let entry = try reader.next() {
            let name = Self.normalize(entry.name)
            guard names.contains(name), files[name] == nil else {
                continue
            }
            let file = directory.appendingPathComponent(String(files.count))
            try reader.write(to: file)
            files[name] = file
        }
        if let missing = names.first(where: { files[$0] == nil }) {
            throw OCIError.missingBlob(missing)
        }
        return files
    }

    private func imageLayout() throws -> (OCIImageConfiguration, [String]) {
        if entries["index.json"] != nil {
            do {
                return try ociLayout()
            } catch OCIError.platformUnavailable where entries["manifest.json"] != nil {}
        }
        if entries["manifest.json"] != nil {
            return try dockerArchive()
        }
        throw OCIError.notImageArchive
    }

    private func ociLayout() throws -> (OCIImageConfiguration, [String]) {
        var data = try contents(of: "index.json")
        for _ in 0 ..< 4 {
            let manifest = try OCIManifest.decode(data)
            if let manifests = manifest.manifests {
                let descriptor = try OCIManifest.select(manifests) { entries[Self.blobName($0.digest)] != nil }
                data = try contents(of: Self.blobName(descriptor.digest))
                try verify(data, digest: descriptor.digest)
                continue
            }
            return try (configuration(Self.blobName(manifest.config!.digest)), manifest.layers!.map { Self.blobName($0.digest) })
        }
        throw OCIError.unsupportedManifest("nested image index")
    }

    private func dockerArchive() throws -> (OCIImageConfiguration, [String]) {
        let manifests = try JSONDecoder().decode([DockerManifest].self, from: contents(of: "manifest.json"))
        guard manifests.count == 1 else {
            throw manifests.isEmpty ? OCIError.notImageArchive : OCIError.multipleImages
        }
        return try (configuration(manifests[0].config), manifests[0].layers)
    }

    private func configuration(_ name: String) throws -> OCIImageConfiguration {
        let configuration = try JSONDecoder().decode(OCIImageConfiguration.self, from: contents(of: name))
        guard configuration.platform.isTarget else {
            throw OCIError.platformUnavailable([configuration.platform])
        }
        return configuration
    }

    private func contents(of name: String) throws -> Data {
        guard let data = try contents[resolve(name).name] else {
            throw OCIError.missingBlob(name)
        }
        return data
    }

    private func resolve(_ name: String) throws -> (name: String, entry: LinuxArchiveReader.Entry) {
        var current = Self.normalize(name)
        for _ in 0 ..< Self.maximumLinkDepth {
            guard let entry = entries[current] else {
                break
            }
            if let target = entry.hardLinkTarget {
                current = Self.normalize(target)
            } else if entry.type == .symbolicLink, let target = entry.symbolicLinkTarget {
                let directory = current.split(separator: "/").dropLast().joined(separator: "/")
                current = Self.normalize(target.hasPrefix("/") ? target : directory + "/" + target)
            } else if entry.type == .regular {
                return (current, entry)
            } else {
                break
            }
        }
        throw OCIError.missingBlob(name)
    }

    private static func blobName(_ digest: String) -> String {
        "blobs/" + digest.replacingOccurrences(of: ":", with: "/")
    }

    private static func normalize(_ path: String) -> String {
        var components: [Substring] = []
        for component in path.split(separator: "/") where component != "." {
            if component == ".." {
                _ = components.popLast()
            } else {
                components.append(component)
            }
        }
        return components.joined(separator: "/")
    }
}

extension LinuxRootImageBuilder {
    public func addImageArchive(at url: URL, progress: @escaping @Sendable (Double) -> Void) async throws -> OCIImageConfiguration {
        let (archive, image) = try await blocking {
            let archive = try OCIImageArchive(url: url)
            return try (archive, archive.image())
        }
        let layers = image.layers.filter { $0.entry.size > 0 }
        var extracted: [String: URL] = [:]
        let unaddressable = Set(layers.filter { $0.entry.dataOffset == nil }.map(\.name))
        var directory: URL?
        defer {
            if let directory {
                try? FileManager.default.removeItem(at: directory)
            }
        }
        if !unaddressable.isEmpty {
            let temporary = try FileManager.default.url(for: .itemReplacementDirectory, in: .userDomainMask, appropriateFor: root, create: true)
            directory = temporary
            extracted = try await blocking { try archive.extract(unaddressable, to: temporary) }
        }
        try await addLayers(layers.map { layer in
            if let file = extracted[layer.name] {
                return LinuxRootLayer(url: file, size: layer.entry.size)
            }
            let offset = layer.entry.dataOffset!
            return LinuxRootLayer(url: url, range: offset ..< offset + UInt64(layer.entry.size), size: layer.entry.size)
        }, progress: progress)
        return image.configuration
    }
}
