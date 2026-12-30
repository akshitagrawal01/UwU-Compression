import Foundation
import ImageIO
import QuickLookUI
import UniformTypeIdentifiers

final class PreviewProvider: QLPreviewProvider, QLPreviewingController {
    func providePreview(for request: QLFilePreviewRequest) async throws -> QLPreviewReply {
        let image = try UwUDecoder.image(at: request.fileURL)
        let size = CGSize(width: image.width, height: image.height)
        return QLPreviewReply(dataOfContentType: .png, contentSize: size) { _ in
            let data = NSMutableData()
            guard let out = CGImageDestinationCreateWithData(data, UTType.png.identifier as CFString, 1, nil) else {
                throw UwUDecoder.DecodeError(errorDescription: "Could not create the preview")
            }
            CGImageDestinationAddImage(out, image, nil)
            guard CGImageDestinationFinalize(out) else {
                throw UwUDecoder.DecodeError(errorDescription: "Could not create the preview")
            }
            return data as Data
        }
    }
}
