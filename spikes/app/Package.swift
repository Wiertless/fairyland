// swift-tools-version: 6.0
import PackageDescription

let package = Package(
    name: "FairySpikes",
    platforms: [.iOS(.v17)],
    products: [.library(name: "FairySpikes", targets: ["FairySpikes"])],
    targets: [
        .target(name: "Spikes", cSettings: [.unsafeFlags(["-std=c17"])]),
        .target(name: "FairySpikes", dependencies: ["Spikes"], resources: [.copy("Resources")]),  // Resources/dev.p12: make_p12.sh
    ],
    swiftLanguageModes: [.v5]
)
