// Hold an actual SwiftUI transition at a specified instant for CARenderer.
// The clip and placement belong to the wallpaper design. The two glass
// variants, presentation geometry, spring and filter inputs come from SwiftUI.
import AppKit
import QuartzCore
import SwiftUI

final class MotionState: ObservableObject {
    @Published var visible = false
}

struct Sample: CustomAnimation {
    let elapsed: Double

    func animate<V: VectorArithmetic>(
        value: V, time: TimeInterval, context: inout AnimationContext<V>
    ) -> V? {
        var result = value
        result.scale(by: Spring.smooth.value(target: 1.0, initialVelocity: 0.0, time: elapsed))
        return result
    }
}

struct Panel: View {
    @ObservedObject var state: MotionState
    let diameter: Double
    let style: Glass
    let scale: Double

    var body: some View {
        GlassEffectContainer {
            if state.visible {
                Color.clear.frame(width: diameter, height: diameter)
                    .glassEffect(style, in: Circle())
                    .glassEffectTransition(.materialize)
            }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .environment(\.appearsActive, true)
        .environment(\.displayScale, scale)
    }
}

func layers(_ root: CALayer) -> [CALayer] {
    [root] + (root.sublayers ?? []).flatMap(layers)
}

func wallpaper(_ path: String, _ w: Int, _ h: Int, _ scale: CGFloat) throws -> CALayer {
    let data = try Data(contentsOf: URL(fileURLWithPath: path))
    precondition(data.count == 4 * w * h)
    let layer = CALayer()
    layer.frame = CGRect(x: 0, y: 0, width: CGFloat(w) / scale, height: CGFloat(h) / scale)
    layer.contentsScale = scale
    layer.contents = CGImage(
        width: w, height: h, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: 4 * w,
        space: CGColorSpace(name: CGColorSpace.sRGB)!,
        bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
        provider: CGDataProvider(data: data as CFData)!, decode: nil, shouldInterpolate: false,
        intent: .defaultIntent)!
    return layer
}

@main struct Motion {
    @MainActor static func main() throws {
        let a = CommandLine.arguments
        let app = NSApplication.shared
        app.setActivationPolicy(.accessory)
        app.finishLaunching()
        app.appearance = NSAppearance(named: a[1].contains("dark") ? .darkAqua : .aqua)
        let w = Int(a[2])!, h = Int(a[3])!, scale = Double(a[4])!
        let bounds = CGRect(x: 0, y: 0, width: Double(w) / scale, height: Double(h) / scale)
        let diameter = Double(a[5])!, elapsed = Double(a[6])!
        let center = CGPoint(x: Double(a[7])!, y: bounds.height - Double(a[8])!)
        let window = motionWindow(bounds, scale)
        let state = MotionState()
        let atRest = abs(elapsed) >= Spring.smooth.settlingDuration
        state.visible = atRest || elapsed < 0
        var style: Glass = a[1].contains("clear") ? .clear : .regular
        if a[1].contains("tint") {
            style = style.tint(Color(.sRGB, red: 83.0 / 255, green: 117.0 / 255,
                                     blue: 112.0 / 255, opacity: 180.0 / 255))
        }
        let host = NSHostingView(rootView: Panel(
            state: state, diameter: diameter, style: style, scale: scale))
        host.sizingOptions = []
        let root = NSView(frame: bounds)
        root.wantsLayer = true
        host.frame = bounds
        root.addSubview(host)
        window.contentView = root
        window.orderBack(nil)
        RunLoop.current.run(until: Date().addingTimeInterval(0.13))
        if !atRest {
            withAnimation(Animation(Sample(elapsed: abs(elapsed)))) { state.visible.toggle() }
            RunLoop.current.run(until: Date().addingTimeInterval(0.15))
        }
        CATransaction.flush()
        let panel = root.layer!
        guard let back = layers(panel).first(where: { layer in
            layer.filters?.contains(where: {
                ($0 as? NSObject)?.value(forKey: "type") as? String == "glassBackground"
            }) ?? false
        }) else { exit(3) }
        let rect = back.convert(back.bounds, to: panel)
        let filter = back.filters!.first! as! NSObject
        let keys = ["FaceOpacity", "InnerRefractionAmount", "InnerRefractionHeight",
                    "BlurRadius", "BlurOpacity0", "BlurOpacity1", "BlurOpacity2",
                    "BlurFillBlurRadius", "BlurFillNormalOpacity", "BlurFillLightenOpacity",
                    "BlurFillDarkenOpacity", "FaceColorMatrixMaxLumaSDR", "RingShadowMask"]
        var report = ["diameter": rect.width, "opacity": Double(back.opacity),
                      "scale": (back.value(forKey: "scale") as! NSNumber).doubleValue]
        for key in keys {
            report[key] = (filter.value(forKey: "input" + key) as! NSNumber).doubleValue
        }
        let path = a[9]
        try JSONSerialization.data(withJSONObject: report, options: .sortedKeys)
            .write(to: URL(fileURLWithPath: path + ".json"))
        // Keep both images at their final pixel positions while only
        // the bounds of the reveal and the glass change.
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        let backing = CALayer()
        backing.frame = bounds
        backing.addSublayer(try wallpaper("a.rgba", w, h, scale))
        let incoming = try wallpaper("b.rgba", w, h, scale)
        let clip = CALayer()
        clip.frame = CGRect(x: center.x - rect.width / 2, y: center.y - rect.height / 2,
                            width: rect.width, height: rect.height)
        clip.cornerRadius = rect.width / 2
        clip.masksToBounds = true
        incoming.frame.origin = CGPoint(x: -clip.frame.minX, y: -clip.frame.minY)
        clip.addSublayer(incoming)
        backing.addSublayer(clip)
        panel.frame = bounds.offsetBy(dx: center.x - rect.midX, dy: center.y - rect.midY)
        backing.addSublayer(panel)
        CATransaction.commit()
        captureGlass(backing, Int32(w), Int32(h), path)
    }
}
