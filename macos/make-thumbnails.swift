// The system picker reads these static bundle images, independently of live preview.
import AppKit

let args = CommandLine.arguments
guard args.count == 3 else { fatalError("usage: make-thumbnails.swift <image.png|-> <resources>") }
let source = args[1] == "-" ? nil : NSImage(contentsOfFile: args[1])
let output = URL(fileURLWithPath: args[2], isDirectory: true)
try FileManager.default.createDirectory(at: output, withIntermediateDirectories: true)
for scale in [1, 2] {
    let width = 180 * scale, height = 116 * scale
    let bitmap = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: width, pixelsHigh: height,
        bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
        colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)!
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: bitmap)
    let canvas = NSRect(x: 0, y: 0, width: width, height: height)
    NSColor(calibratedRed: 0.02, green: 0.03, blue: 0.05, alpha: 1).setFill()
    canvas.fill()
    if let image = source {
        let ratio = max(CGFloat(width) / image.size.width, CGFloat(height) / image.size.height)
        let size = NSSize(width: image.size.width * ratio, height: image.size.height * ratio)
        image.draw(in: NSRect(x: (CGFloat(width) - size.width) / 2,
                             y: (CGFloat(height) - size.height) / 2,
                             width: size.width, height: size.height))
    } else {
        let label = "FURIA-LWP" as NSString
        let attributes: [NSAttributedString.Key: Any] = [
            .font: NSFont.boldSystemFont(ofSize: CGFloat(23 * scale)),
            .foregroundColor: NSColor(calibratedRed: 0.3, green: 0.85, blue: 1, alpha: 1)]
        let size = label.size(withAttributes: attributes)
        label.draw(at: NSPoint(x: (CGFloat(width) - size.width) / 2,
                               y: (CGFloat(height) - size.height) / 2), withAttributes: attributes)
    }
    NSGraphicsContext.restoreGraphicsState()
    let name = scale == 1 ? "thumbnail.png" : "thumbnail@2x.png"
    try bitmap.representation(using: .png, properties: [:])!.write(to: output.appendingPathComponent(name))
}
