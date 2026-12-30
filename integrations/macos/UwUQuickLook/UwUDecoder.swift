import CoreGraphics
import Foundation
import ImageIO

enum UwUDecoder {
    struct DecodeError: LocalizedError {
        let errorDescription: String?
    }

    /// Decodes a file, or only its small stored preview if that is at least `previewSize` pixels long.
    static func image(at url: URL, previewSize: Int? = nil) throws -> CGImage {
        let file = try Data(contentsOf: url, options: .mappedIfSafe)
        if let wanted = previewSize, let small = try? decode(file, preview: true), max(small.width, small.height) >= wanted {
            return small
        }
        return try decode(file, preview: false)
    }

    private static func decode(_ file: Data, preview: Bool) throws -> CGImage {
        var img = uwu_image()
        img.struct_size = UInt32(MemoryLayout<uwu_image>.size)
        let flags = UInt32(UWU_DECODE_8BIT.rawValue | UWU_DECODE_RGBA.rawValue | UWU_DECODE_UNTRUSTED.rawValue)
        let rc: Int32 = file.withUnsafeBytes { raw in
            let bytes = raw.bindMemory(to: UInt8.self).baseAddress
            return preview
                ? uwu_decode_preview_c(bytes, raw.count, flags, &img)
                : uwu_decode_any_c(bytes, raw.count, 0, 64_000_000, flags, &img)
        }
        guard rc == 0, let pixels = img.pixels else {
            throw DecodeError(errorDescription: String(cString: codec_last_error()))
        }
        defer { codec_free(pixels) }

        let data = Data(bytes: pixels, count: Int(img.size)) as CFData
        guard let provider = CGDataProvider(data: data),
              let image = CGImage(
                width: Int(img.width), height: Int(img.height), bitsPerComponent: 8, bitsPerPixel: 32,
                bytesPerRow: Int(img.stride), space: colorSpace(of: file, flags: img.flags),
                bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.last.rawValue),  // alpha not premultiplied
                provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent) else {
            throw DecodeError(errorDescription: "Could not create the picture")
        }
        return upright(image, orientation: img.orientation) ?? image
    }

    private static func colorSpace(of file: Data, flags: UInt32) -> CGColorSpace {
        var icc: UnsafeMutablePointer<UInt8>?
        var size = 0
        if flags & UInt32(UWU_HAS_ICC.rawValue) != 0,
           file.withUnsafeBytes({ uwu_get_chunk_c($0.bindMemory(to: UInt8.self).baseAddress, $0.count, "iccp", &icc, &size) }) == 0,
           let icc {
            defer { codec_free(icc) }
            if let space = CGColorSpace(iccData: Data(bytes: icc, count: size) as CFData), space.model == .rgb {
                return space
            }
        }
        return CGColorSpace(name: CGColorSpace.sRGB)!
    }

    /// Applies the EXIF orientation 2...8.
    private static func upright(_ image: CGImage, orientation: Int32) -> CGImage? {
        guard (2...8).contains(orientation), let space = image.colorSpace else { return nil }
        let w = CGFloat(image.width), h = CGFloat(image.height)
        let swapped = orientation >= 5
        guard let ctx = CGContext(data: nil, width: swapped ? image.height : image.width,
                                  height: swapped ? image.width : image.height, bitsPerComponent: 8, bytesPerRow: 0,
                                  space: space, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return nil }
        switch orientation {  // y goes up in CGContext
        case 2: ctx.concatenate(CGAffineTransform(a: -1, b: 0, c: 0, d: 1, tx: w, ty: 0))
        case 3: ctx.concatenate(CGAffineTransform(a: -1, b: 0, c: 0, d: -1, tx: w, ty: h))
        case 4: ctx.concatenate(CGAffineTransform(a: 1, b: 0, c: 0, d: -1, tx: 0, ty: h))
        case 5: ctx.concatenate(CGAffineTransform(a: 0, b: -1, c: -1, d: 0, tx: h, ty: w))
        case 6: ctx.concatenate(CGAffineTransform(a: 0, b: -1, c: 1, d: 0, tx: 0, ty: w))
        case 7: ctx.concatenate(CGAffineTransform(a: 0, b: 1, c: 1, d: 0, tx: 0, ty: 0))
        default: ctx.concatenate(CGAffineTransform(a: 0, b: 1, c: -1, d: 0, tx: h, ty: 0))
        }
        ctx.draw(image, in: CGRect(x: 0, y: 0, width: w, height: h))
        return ctx.makeImage()
    }
}
