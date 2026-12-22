// swift-tools-version: 6.0
import Foundation
import PackageDescription

let here = URL(fileURLWithPath: #filePath).deletingLastPathComponent().path

let package = Package(
    name: "FairySpikes",
    platforms: [.iOS(.v17)],
    products: [
        .library(name: "FairySpikes", targets: ["FairySpikes"]),       // the app
        .library(name: "FairySpikesS5", targets: ["FairySpikesS5"]),   // S5 app extension
    ],
    targets: [
        // Vendor/ comes from fetch_angle.sh (S9, gitignored).
        .binaryTarget(name: "libEGL", path: "Vendor/libEGL.xcframework"),
        .binaryTarget(name: "libGLESv2", path: "Vendor/libGLESv2.xcframework"),
        // Vendor/SwiftTerm comes from fetch_swiftterm.sh (MIT, gitignored).
        .target(name: "SwiftTerm", path: "Vendor/SwiftTerm", exclude: ["LICENSE.txt"]),
        // Vendor/capstone comes from fetch_capstone.sh (BSD-3-Clause, gitignored): core + AArch64 only.
        .target(name: "Capstone", path: "Vendor/capstone", exclude: ["LICENSE.TXT", "LICENSE_LLVM.TXT"],
                publicHeadersPath: "include",
                cSettings: [.define("CAPSTONE_HAS_ARM64"), .define("CAPSTONE_USE_SYS_DYN_MEM"),
                            .unsafeFlags(["-O2", "-w"])]),
        .target(name: "Spikes", dependencies: ["libEGL", "libGLESv2", "Capstone"],
                // RFC_3542 (IPV6_PKTINFO in net.c): a #define in the source does not reach the SDK's clang modules
                cSettings: [.unsafeFlags(["-std=c17", "-fobjc-arc", "-D__APPLE_USE_RFC_3542", "-I\(here)/Vendor/angle-include",
                                            "-I\(here)/../../tools/lxconv", "-I\(here)/../../tools/lxconv/darwin", "-I\(here)/../../runtime/include", "-I\(here)/../../runtime/lxk", "-O2"])],
                linkerSettings: [.linkedFramework("Metal"), .linkedFramework("QuartzCore"),
                                 .linkedFramework("IOSurface"), .linkedFramework("UIKit"), .linkedFramework("AVFAudio"),
                                 .linkedFramework("AudioToolbox"), .linkedLibrary("resolv")]),
        // Resources/dev.p12 comes from make_p12.sh (gitignored).
        .target(name: "SpikeKit", dependencies: ["Spikes"], resources: [.copy("Resources")]),
        .target(name: "FairySpikes", dependencies: ["Spikes", "SpikeKit", "SwiftTerm"],
                // S5Context is named only in the extension's Info.plist (NSExtensionContextHostClass).
                linkerSettings: [.unsafeFlags(["-Xlinker", "-u", "-Xlinker", "_OBJC_CLASS_$_S5Context"])]),
        .target(name: "FairySpikesS5", dependencies: ["Spikes", "SpikeKit"],
                // Entry is Foundation's _NSExtensionMain and S5Handler is named only in Info.plist, so LLD dead-strips
                // all our code (it ignores __attribute__((used)) no-dead-strip marks). -u makes the class a live root.
                linkerSettings: [.unsafeFlags(["-Xlinker", "-u", "-Xlinker", "_OBJC_CLASS_$_S5Handler",
                                               "-Xlinker", "-u", "-Xlinker", "_OBJC_CLASS_$_S5Context"])]),
    ],
    swiftLanguageModes: [.v5]
)
