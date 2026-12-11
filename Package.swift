// swift-tools-version: 6.2

import PackageDescription

let package = Package(
    name: "SwiptermKit",
    platforms: [.iOS(.v15), .macOS(.v14)],
    products: [
        .library(name: "SwiptermKit", targets: ["SwiptermKit"]),
        .library(name: "SwiptermKernel", targets: ["SwiptermKernel"]),
    ],
    targets: [
        .binaryTarget(
            name: "LibSwipterm",
            url: "https://github.com/Snowyyyyyy1/kernelminis-engine/releases/download/binary.22817bf3266d/LibSwipterm.xcframework.zip",
            checksum: "0af678b186ca2e9202d490de96f5e3d243f0372003174d18732d500b1c625655"
        ),
        .binaryTarget(
            name: "LibSwiptermKernel",
            url: "https://github.com/Snowyyyyyy1/kernelminis-engine/releases/download/binary.22817bf3266d/LibSwiptermKernel.xcframework.zip",
            checksum: "856a4f1295e6a1327d965096ade9f19e4286ef3ab2bcf877881d4a338f225cd7"
        ),
        .target(
            name: "CSwiptermKit",
            dependencies: ["LibSwipterm"],
            path: "VMM/include/CSwiptermKit",
            publicHeadersPath: ".",
            linkerSettings: [
                .linkedLibrary("archive"),
                .linkedLibrary("z"),
            ]
        ),
        .target(
            name: "SwiptermKit",
            dependencies: ["CSwiptermKit", "LibSwipterm"]
        ),
        .target(
            name: "SwiptermKernel",
            dependencies: ["SwiptermKit", "LibSwiptermKernel"]
        ),
        .testTarget(
            name: "SwiptermKitTests",
            dependencies: ["SwiptermKit"]
        ),
    ]
)
