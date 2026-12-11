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
            path: "Frameworks/LibSwipterm.xcframework"
        ),
        .binaryTarget(
            name: "LibSwiptermKernel",
            path: "Frameworks/LibSwiptermKernel.xcframework"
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
