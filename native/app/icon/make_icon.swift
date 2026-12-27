// SPDX-License-Identifier: GPL-2.0-only
// Draws the app icon: a generic 35 mm film scanner (the LS-40's proportions, 169 x 93 mm
// front, 315 mm deep, a dark front panel with the adapter slot, power button and status
// LED) with a strip of colour negative coming out of the slot. Original artwork, no
// manufacturer names, logos or markings.
//
//   swiftc -O make_icon.swift -o make_icon && ./make_icon out.png [size]
import AppKit
import CoreGraphics

let args = CommandLine.arguments
let out = args.count > 1 ? args[1] : "icon.png"
let size = args.count > 2 ? Int(args[2]) ?? 1024 : 1024
let S = CGFloat(size) / 1024  // everything below is drawn on a 1024 grid

let cs = CGColorSpace(name: CGColorSpace.sRGB)!
let ctx = CGContext(data: nil, width: size, height: size, bitsPerComponent: 8, bytesPerRow: 0, space: cs,
                    bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
ctx.scaleBy(x: S, y: S)
ctx.setShouldAntialias(true)
ctx.interpolationQuality = .high

// a colour from 0xRRGGBB and an alpha
func rgb(_ hex: UInt32, _ a: CGFloat = 1) -> CGColor {
    CGColor(srgbRed: CGFloat((hex >> 16) & 0xff) / 255, green: CGFloat((hex >> 8) & 0xff) / 255,
            blue: CGFloat(hex & 0xff) / 255, alpha: a)
}
// a closed polygon through the points
func poly(_ pts: [CGPoint]) -> CGPath {
    let p = CGMutablePath()
    p.addLines(between: pts)
    p.closeSubpath()
    return p
}
// fills a path with a linear gradient between two points
func fill(_ path: CGPath, _ colors: [CGColor], from: CGPoint, to: CGPoint) {
    ctx.saveGState()
    ctx.addPath(path)
    ctx.clip()
    let g = CGGradient(colorsSpace: cs, colors: colors as CFArray, locations: nil)!
    ctx.drawLinearGradient(g, start: from, end: to, options: [.drawsBeforeStartLocation, .drawsAfterEndLocation])
    ctx.restoreGState()
}
func fill(_ path: CGPath, _ color: CGColor) {
    ctx.addPath(path)
    ctx.setFillColor(color)
    ctx.fillPath()
}
func stroke(_ path: CGPath, _ color: CGColor, _ width: CGFloat) {
    ctx.addPath(path)
    ctx.setStrokeColor(color)
    ctx.setLineWidth(width)
    ctx.setLineJoin(.round)
    ctx.strokePath()
}
func P(_ x: CGFloat, _ y: CGFloat) -> CGPoint { CGPoint(x: x, y: y) }

// ---- background tile (macOS icon grid: 824 x 824 at 100, with a soft shadow)
let tile = CGPath(roundedRect: CGRect(x: 100, y: 100, width: 824, height: 824), cornerWidth: 186, cornerHeight: 186,
                  transform: nil)
ctx.saveGState()
ctx.setShadow(offset: CGSize(width: 0, height: -10), blur: 28, color: rgb(0x000000, 0.35))
fill(tile, rgb(0x1b2a41))
ctx.restoreGState()
fill(tile, [rgb(0x35577d), rgb(0x16233a)], from: P(512, 924), to: P(512, 100))
ctx.saveGState()
ctx.addPath(tile)
ctx.clip()

// a soft light behind the scanner
let glow = CGGradient(colorsSpace: cs, colors: [rgb(0x8fb8e0, 0.45), rgb(0x8fb8e0, 0)] as CFArray, locations: nil)!
ctx.drawRadialGradient(glow, startCenter: P(560, 600), startRadius: 0, endCenter: P(560, 600), endRadius: 430, options: [])

// ---- the scanner, lying flat: front face 460 x 250 (169:93), depth along (200, 150)
let fx0: CGFloat = 170, fx1: CGFloat = 630, fy0: CGFloat = 330, fy1: CGFloat = 580
let d = P(200, 150)
let front = CGRect(x: fx0, y: fy0, width: fx1 - fx0, height: fy1 - fy0)
let top = poly([P(fx0, fy1), P(fx1, fy1), P(fx1 + d.x, fy1 + d.y), P(fx0 + d.x, fy1 + d.y)])
let side = poly([P(fx1, fy0), P(fx1 + d.x, fy0 + d.y), P(fx1 + d.x, fy1 + d.y), P(fx1, fy1)])

// shadow on the "desk"
ctx.saveGState()
ctx.setShadow(offset: CGSize(width: 0, height: -18), blur: 40, color: rgb(0x000000, 0.5))
fill(poly([P(fx0, fy0), P(fx1, fy0), P(fx1 + d.x, fy0 + d.y), P(fx1 + d.x, fy1 + d.y), P(fx0 + d.x, fy1 + d.y), P(fx0, fy1)]),
     rgb(0x9a9ea4))
ctx.restoreGState()

fill(top, [rgb(0xf1f2f4), rgb(0xd5d8dc)], from: P(fx0, fy1), to: P(fx0 + d.x, fy1 + d.y))
fill(side, [rgb(0xa9adb3), rgb(0x8c9097)], from: P(fx1, fy0), to: P(fx1 + d.x, fy1))
fill(CGPath(rect: front, transform: nil), [rgb(0xd9dce0), rgb(0xbfc3c8)], from: P(fx0, fy1), to: P(fx0, fy0))
// ventilation grooves on the side
for i in 0..<5 {
    let t = 0.3 + CGFloat(i) * 0.1
    let a = P(fx1 + d.x * t, fy0 + d.y * t + 60), b = P(fx1 + d.x * t, fy0 + d.y * t + 190)
    let g = CGMutablePath()
    g.move(to: a)
    g.addLine(to: b)
    stroke(g, rgb(0x6f737a, 0.8), 6)
}
// edges
stroke(top, rgb(0xffffff, 0.6), 3)
stroke(CGPath(rect: front, transform: nil), rgb(0x7d8188, 0.7), 3)

// dark front panel (the cover over the adapter cavity)
let panel = CGPath(roundedRect: front.insetBy(dx: 26, dy: 26), cornerWidth: 18, cornerHeight: 18, transform: nil)
fill(panel, [rgb(0x3a3d42), rgb(0x1c1e21)], from: P(fx0, fy1 - 26), to: P(fx0, fy0 + 26))
stroke(panel, rgb(0x000000, 0.5), 3)

// the adapter slot, across the panel
let slotY: CGFloat = 470
let slot = CGPath(roundedRect: CGRect(x: fx0 + 60, y: slotY - 14, width: fx1 - fx0 - 120, height: 28), cornerWidth: 14,
                  cornerHeight: 14, transform: nil)
fill(slot, rgb(0x050607))
let lip = CGMutablePath()
lip.move(to: P(fx0 + 70, slotY - 16))
lip.addLine(to: P(fx1 - 70, slotY - 16))
stroke(lip, rgb(0x6a6e75, 0.8), 3)

// power button and status LED, lower right of the panel (clear of the film strip)
let btn = CGRect(x: fx1 - 54 - 44, y: fy0 + 48, width: 44, height: 44)
fill(CGPath(ellipseIn: btn, transform: nil), [rgb(0x5a5e65), rgb(0x2a2c30)], from: P(btn.midX, btn.maxY), to: P(btn.midX, btn.minY))
stroke(CGPath(ellipseIn: btn, transform: nil), rgb(0x000000, 0.6), 2)
let ring = CGMutablePath()
ring.addArc(center: P(btn.midX, btn.midY), radius: 11, startAngle: .pi * 0.62, endAngle: .pi * 0.38, clockwise: false)
stroke(ring, rgb(0xc9ccd1), 4)
let bar = CGMutablePath()
bar.move(to: P(btn.midX, btn.midY + 2))
bar.addLine(to: P(btn.midX, btn.midY + 15))
stroke(bar, rgb(0xc9ccd1), 4)
ctx.saveGState()
ctx.setShadow(offset: .zero, blur: 16, color: rgb(0x5cff8a, 0.9))
fill(CGPath(ellipseIn: CGRect(x: fx1 - 134, y: fy0 + 62, width: 16, height: 16), transform: nil), rgb(0x6dff97))
ctx.restoreGState()

// ---- a strip of colour negative coming out of the slot, toward the viewer
// It lies flat, so its sides recede along the depth direction.
let sx0: CGFloat = fx0 + 120, sx1: CGFloat = fx1 - 120  // strip width on the front plane
let out_ = P(-d.x * 1.9, -d.y * 1.9)                   // how far it comes out (runs off the tile)
let o = P(0, slotY - 4)
// a point on the strip: x across it at the slot, t along it (0 at the slot, 1 at the far end)
func S2(_ x: CGFloat, _ t: CGFloat) -> CGPoint { P(x + out_.x * t, o.y + out_.y * t) }
let strip = poly([S2(sx0, 0), S2(sx1, 0), S2(sx1, 1), S2(sx0, 1)])
ctx.saveGState()
ctx.setShadow(offset: CGSize(width: 0, height: -14), blur: 24, color: rgb(0x000000, 0.45))
fill(strip, rgb(0xb9662c))
ctx.restoreGState()
fill(strip, [rgb(0xd7894a), rgb(0xa9541f)], from: S2(sx0, 0), to: S2(sx0, 1))
// picture frames (darker) between the sprocket rows
let w = sx1 - sx0
let frameLen: CGFloat = 0.34, gap: CGFloat = 0.035
var t: CGFloat = 0.06
while t < 1.0 {
    let a = min(t + frameLen, 1.05)
    fill(poly([S2(sx0 + w * 0.2, t), S2(sx1 - w * 0.2, t), S2(sx1 - w * 0.2, a), S2(sx0 + w * 0.2, a)]),
         [rgb(0x7a3412, 0.85), rgb(0x9b4a1d, 0.75)], from: S2(sx0, t), to: S2(sx0, a))
    t = a + gap
}
// sprocket holes along both edges
var h: CGFloat = 0.02
while h < 1.0 {
    for (l, r) in [(0.06, 0.13), (0.87, 0.94)] as [(CGFloat, CGFloat)] {
        let hole = poly([S2(sx0 + w * l, h), S2(sx0 + w * r, h), S2(sx0 + w * r, h + 0.035), S2(sx0 + w * l, h + 0.035)])
        fill(hole, rgb(0xfbe3c8, 0.95))
    }
    h += 0.07
}
// edge highlight where the strip leaves the slot
let edge = CGMutablePath()
edge.move(to: S2(sx0, 0))
edge.addLine(to: S2(sx1, 0))
stroke(edge, rgb(0x000000, 0.55), 6)

ctx.restoreGState()  // tile clip
// a thin rim on the tile
stroke(tile, rgb(0xffffff, 0.12), 3)

let img = ctx.makeImage()!
let rep = NSBitmapImageRep(cgImage: img)
try! rep.representation(using: .png, properties: [:])!.write(to: URL(fileURLWithPath: out))
