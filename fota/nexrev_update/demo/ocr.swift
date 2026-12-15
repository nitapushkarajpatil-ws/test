// ocr.swift: print the text lines macOS Vision finds in images. Used by make_video.py.
//   ocr IMAGE...      for each image: a line "## IMAGE", then one line per text
//                     fragment: x  y  width  height  text  (pixels, origin top-left)
// Build: swiftc -O ocr.swift -o recordings/ocr
import AppKit
import Vision

for path in CommandLine.arguments.dropFirst() {
    print("## \(path)")
    guard let img = NSImage(contentsOf: URL(fileURLWithPath: path)) else { continue }
    var rect = CGRect(origin: .zero, size: img.size)
    guard let cg = img.cgImage(forProposedRect: &rect, context: nil, hints: nil) else { continue }
    let req = VNRecognizeTextRequest()
    req.recognitionLevel = .accurate
    req.usesLanguageCorrection = false
    try? VNImageRequestHandler(cgImage: cg).perform([req])
    let w = Double(cg.width), h = Double(cg.height)
    for o in req.results ?? [] {
        guard let t = o.topCandidates(1).first else { continue }
        let b = o.boundingBox
        print(String(format: "%.0f\t%.0f\t%.0f\t%.0f\t", b.minX * w, (1 - b.maxY) * h, b.width * w, b.height * h) + t.string)
    }
}
