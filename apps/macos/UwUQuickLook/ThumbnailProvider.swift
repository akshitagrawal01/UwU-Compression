import CoreGraphics
import QuickLookThumbnailing

final class ThumbnailProvider: QLThumbnailProvider {
    override func provideThumbnail(for request: QLFileThumbnailRequest,
                                   _ handler: @escaping (QLThumbnailReply?, Error?) -> Void) {
        do {
            let longest = max(request.maximumSize.width, request.maximumSize.height) * request.scale
            let image = try UwUDecoder.image(at: request.fileURL, previewSize: Int(longest))
            let w = CGFloat(image.width), h = CGFloat(image.height)
            let scale = min(request.maximumSize.width / w, request.maximumSize.height / h, 1)
            let size = CGSize(width: max(1, (w * scale).rounded()), height: max(1, (h * scale).rounded()))
            // The context has size * request.scale pixels.
            handler(QLThumbnailReply(contextSize: size, drawing: { ctx in
                ctx.interpolationQuality = .high
                ctx.draw(image, in: CGRect(x: 0, y: 0, width: ctx.width, height: ctx.height))
                return true
            }), nil)
        } catch {
            handler(nil, error)
        }
    }
}
