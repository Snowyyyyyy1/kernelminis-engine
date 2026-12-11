// swift-tools-version: 6.2

import Foundation
import PackageDescription

func resolvedSwiptermKitPath() -> String {
    let configured = ProcessInfo.processInfo.environment["SWIPTERM_KIT_PATH"] ?? "../.."
    let expanded = (configured as NSString).expandingTildeInPath
    if (expanded as NSString).isAbsolutePath {
        return (expanded as NSString).standardizingPath
    }
    let packageDirectory = URL(fileURLWithPath: #filePath).deletingLastPathComponent().path
    return ((packageDirectory as NSString).appendingPathComponent(expanded) as NSString).standardizingPath
}

let swiptermKitPath = resolvedSwiptermKitPath()
let swiptermKitPackageName = URL(fileURLWithPath: swiptermKitPath).lastPathComponent

let package = Package(
    name: "MinisHarness",
    platforms: [.macOS(.v14)],
    products: [
        .executable(name: "minis-harness", targets: ["MinisHarness"]),
    ],
    dependencies: [
        .package(path: swiptermKitPath),
    ],
    targets: [
        .executableTarget(
            name: "MinisHarness",
            dependencies: [
                .product(name: "SwiptermKit", package: swiptermKitPackageName),
                .product(name: "SwiptermKernel", package: swiptermKitPackageName),
            ]
        ),
    ]
)
