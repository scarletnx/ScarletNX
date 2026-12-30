// ocr.swift IMAGE...: the text of the bottom third of each image (the dialog box of a game), one JSON line each:
// {"path": ..., "text": ...}. The OCR of macOS (Vision), with no package to install (Fernando, 2026-11-10: the lines of
// the dialogs sync the captures of a run with a gameplay video). Build it one time: swiftc -O ocr.swift -o bin/ocr
import Foundation
import Vision
import ImageIO

for path in CommandLine.arguments.dropFirst() {
    var text = ""
    if let src = CGImageSourceCreateWithURL(URL(fileURLWithPath: path) as CFURL, nil),
       let img = CGImageSourceCreateImageAtIndex(src, 0, nil) {
        let req = VNRecognizeTextRequest()
        req.recognitionLevel = .accurate
        req.usesLanguageCorrection = false
        req.regionOfInterest = CGRect(x: 0, y: 0, width: 1, height: 0.34)   // Vision's origin is the bottom left
        try? VNImageRequestHandler(cgImage: img, options: [:]).perform([req])
        text = (req.results ?? []).compactMap { $0.topCandidates(1).first?.string }.joined(separator: " ")
    }
    let line = try! JSONSerialization.data(withJSONObject: ["path": path, "text": text])
    print(String(data: line, encoding: .utf8)!)
}
