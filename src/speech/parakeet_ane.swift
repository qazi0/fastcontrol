import CoreML
import Darwin
import Foundation

// Bare-metal Apple Neural Engine (CoreML) runner + warm 5-min idle AF_UNIX daemon
// for Moondream Parakeet Ultra / NVIDIA Parakeet TDT 0.6B v3.
// Zero GPU contention (cpuAndNeuralEngine), reuses existing FluidAudio / OpenSuperWhisper or MachDesk models.

private let kSampleRate = 16_000
private let kChunkSamples = 240_000 // 15.0 s CoreML static window
private let kSplitSearchStart = 192_000 // 12.0 s tail search start
private let kSplitWindowSamples = 800 // 50 ms RMS silence window
private let kBlankId: Int32 = 8192
private let kHiddenLayers = 2
private let kHiddenSize = 640
private let kEncoderDim = 1024
private let kMaxSymbolsPerStep = 10
private let kDaemonIdleSeconds: Int32 = 300

private func defaultSocketPath() -> String {
    let dir = FileManager.default.homeDirectoryForCurrentUser
        .appendingPathComponent(".fastcontrol")
    try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
    chmod(dir.path, 0o700)
    return dir.appendingPathComponent("parakeet_ane.sock").path
}

private func findModelDirectory(explicit: String?) -> URL? {
    let fm = FileManager.default
    var candidates: [URL] = []
    if let explicit = explicit, !explicit.isEmpty {
        candidates.append(URL(fileURLWithPath: explicit))
    }
    let home = fm.homeDirectoryForCurrentUser
    candidates.append(home.appendingPathComponent(".fastcontrol/models/parakeet-ultra"))
    candidates.append(home.appendingPathComponent("Library/Application Support/LightDesk/models/parakeet-ultra"))
    candidates.append(home.appendingPathComponent("Library/Application Support/MachDesk/models/parakeet-ultra"))
    candidates.append(home.appendingPathComponent("Library/Application Support/FluidAudio/Models/parakeet-ultra"))
    candidates.append(home.appendingPathComponent("Library/Application Support/FluidAudio/Models/parakeet-tdt-0.6b-v3"))

    for dir in candidates {
        let enc = dir.appendingPathComponent("Encoder.mlmodelc").path
        let pre = dir.appendingPathComponent("Preprocessor.mlmodelc").path
        let dec = dir.appendingPathComponent("Decoder.mlmodelc").path
        let jnt = dir.appendingPathComponent("JointDecisionv3.mlmodelc").path
        if fm.fileExists(atPath: enc) &&
           fm.fileExists(atPath: pre) &&
           fm.fileExists(atPath: dec) &&
           fm.fileExists(atPath: jnt) {
            return dir
        }
    }
    return nil
}

private func loadVocab(from dir: URL) throws -> [Int: String] {
    let fm = FileManager.default
    let v3 = dir.appendingPathComponent("parakeet_v3_vocab.json")
    let v0 = dir.appendingPathComponent("parakeet_vocab.json")
    let path = fm.fileExists(atPath: v3.path) ? v3 : v0
    let data = try Data(contentsOf: path)
    let raw = try JSONSerialization.jsonObject(with: data)
    var out: [Int: String] = [:]
    if let dict = raw as? [String: String] {
        for (k, v) in dict {
            if let idx = Int(k) {
                out[idx] = v
            }
        }
    } else if let arr = raw as? [String] {
        for (idx, v) in arr.enumerated() {
            out[idx] = v
        }
    }
    return out
}

private func readWavPcm16Mono(_ url: URL) throws -> [Float] {
    let data = try Data(contentsOf: url)
    guard data.count >= 44 else {
        throw NSError(domain: "ParakeetANE", code: 1, userInfo: [NSLocalizedDescriptionKey: "WAV too short"])
    }
    var offset = 12
    var sampleRate = kSampleRate
    var channels = 1
    var bitsPerSample = 16
    var pcmRange: Range<Int>? = nil

    while offset + 8 <= data.count {
        let chunkId = String(bytes: data[offset..<(offset + 4)], encoding: .ascii) ?? ""
        let chunkSize = Int(data.withUnsafeBytes { raw in
            raw.loadUnaligned(fromByteOffset: offset + 4, as: UInt32.self).littleEndian
        })
        let bodyStart = offset + 8
        let bodyEnd = min(bodyStart + chunkSize, data.count)
        if chunkId == "fmt " && bodyEnd - bodyStart >= 16 {
            channels = Int(data.withUnsafeBytes { raw in
                raw.loadUnaligned(fromByteOffset: bodyStart + 2, as: UInt16.self).littleEndian
            })
            sampleRate = Int(data.withUnsafeBytes { raw in
                raw.loadUnaligned(fromByteOffset: bodyStart + 4, as: UInt32.self).littleEndian
            })
            bitsPerSample = Int(data.withUnsafeBytes { raw in
                raw.loadUnaligned(fromByteOffset: bodyStart + 14, as: UInt16.self).littleEndian
            })
        } else if chunkId == "data" {
            pcmRange = bodyStart..<bodyEnd
            break
        }
        offset = bodyStart + chunkSize + (chunkSize & 1)
    }

    guard let range = pcmRange, bitsPerSample == 16, channels >= 1 else {
        throw NSError(domain: "ParakeetANE", code: 2, userInfo: [NSLocalizedDescriptionKey: "Unsupported WAV format"])
    }

    let frameBytes = channels * 2
    let frameCount = (range.upperBound - range.lowerBound) / frameBytes
    var mono = [Float](repeating: 0, count: frameCount)
    data.withUnsafeBytes { raw in
        for i in 0..<frameCount {
            let base = range.lowerBound + i * frameBytes
            var sum: Float = 0
            for ch in 0..<channels {
                let s = Int16(littleEndian: raw.loadUnaligned(fromByteOffset: base + ch * 2, as: Int16.self))
                sum += Float(s) / 32768.0
            }
            mono[i] = sum / Float(channels)
        }
    }

    if sampleRate == kSampleRate || frameCount == 0 {
        return mono
    }
    let ratio = Double(kSampleRate) / Double(sampleRate)
    let outCount = max(1, Int(Double(frameCount) * ratio))
    var resampled = [Float](repeating: 0, count: outCount)
    for i in 0..<outCount {
        let srcPos = Double(i) / ratio
        let i0 = min(Int(srcPos), frameCount - 1)
        let i1 = min(i0 + 1, frameCount - 1)
        let frac = Float(srcPos - Double(i0))
        resampled[i] = mono[i0] * (1.0 - frac) + mono[i1] * frac
    }
    return resampled
}

private func makeFloatArray(_ shape: [NSNumber]) throws -> MLMultiArray {
    let arr = try MLMultiArray(shape: shape, dataType: .float32)
    memset(arr.dataPointer, 0, arr.count * MemoryLayout<Float>.size)
    return arr
}

private func makeInt32Array(_ shape: [NSNumber], fill: Int32 = 0) throws -> MLMultiArray {
    let arr = try MLMultiArray(shape: shape, dataType: .int32)
    let ptr = arr.dataPointer.bindMemory(to: Int32.self, capacity: arr.count)
    for i in 0..<arr.count {
        ptr[i] = fill
    }
    return arr
}

private func readIntScalar(_ arr: MLMultiArray) -> Int32 {
    switch arr.dataType {
    case .int32:
        return arr.dataPointer.bindMemory(to: Int32.self, capacity: 1)[0]
    case .float32:
        return Int32(arr.dataPointer.bindMemory(to: Float.self, capacity: 1)[0])
    default:
        return Int32(arr[0].intValue)
    }
}

private final class ParakeetEngine {
    let vocab: [Int: String]
    let preprocessor: MLModel
    let encoder: MLModel
    let decoder: MLModel
    let joint: MLModel

    // Pre-allocated reusable MLMultiArray buffers across chunks and requests.
    let audioArr: MLMultiArray
    let audioLenArr: MLMultiArray
    let targetLenArr: MLMultiArray
    let targetArr: MLMultiArray
    let encStep: MLMultiArray

    init(modelDir: URL) throws {
        self.vocab = try loadVocab(from: modelDir)
        let aneCfg = MLModelConfiguration()
        aneCfg.computeUnits = .cpuAndNeuralEngine
        let cpuCfg = MLModelConfiguration()
        cpuCfg.computeUnits = .cpuOnly

        self.preprocessor = try MLModel(contentsOf: modelDir.appendingPathComponent("Preprocessor.mlmodelc"), configuration: cpuCfg)
        self.encoder = try MLModel(contentsOf: modelDir.appendingPathComponent("Encoder.mlmodelc"), configuration: aneCfg)
        self.decoder = try MLModel(contentsOf: modelDir.appendingPathComponent("Decoder.mlmodelc"), configuration: cpuCfg)
        self.joint = try MLModel(contentsOf: modelDir.appendingPathComponent("JointDecisionv3.mlmodelc"), configuration: cpuCfg)

        self.audioArr = try makeFloatArray([1, NSNumber(value: kChunkSamples)])
        self.audioLenArr = try makeInt32Array([1], fill: 0)
        self.targetLenArr = try makeInt32Array([1], fill: 1)
        self.targetArr = try makeInt32Array([1, 1], fill: kBlankId)
        self.encStep = try makeFloatArray([1, NSNumber(value: kEncoderDim), 1])
    }

    func transcribe(wavPath: String) throws -> String {
        let samples: [Float] = try autoreleasepool {
            try readWavPcm16Mono(URL(fileURLWithPath: wavPath))
        }
        if samples.isEmpty {
            return ""
        }
        var allTokens: [Int] = []
        var start = 0
        while start < samples.count {
            let end = nextChunkEnd(samples: samples, start: start)
            let toks: [Int] = try autoreleasepool {
                try decodeChunk(samples: samples[start..<end])
            }
            allTokens.append(contentsOf: toks)
            start = end
        }
        return tokensToText(allTokens)
    }

    private func nextChunkEnd(samples: [Float], start: Int) -> Int {
        let remaining = samples.count - start
        if remaining <= kChunkSamples {
            return samples.count
        }
        // Search the 12.0s..15.0s tail window (192,000..240,000) for the 50ms (800 samples)
        // window with the lowest RMS energy and split at that silence valley.
        let searchStart = start + kSplitSearchStart
        let searchLen = kChunkSamples - kSplitSearchStart
        let maxOffset = searchLen - kSplitWindowSamples

        var bestOffset = maxOffset
        samples.withUnsafeBufferPointer { buf in
            guard let base = buf.baseAddress else { return }
            let ptr = base.advanced(by: searchStart)
            var prefix = [Double](repeating: 0.0, count: searchLen + 1)
            var acc = 0.0
            for i in 0..<searchLen {
                let s = Double(ptr[i])
                acc += s * s
                prefix[i + 1] = acc
            }
            var bestEnergy = Double.greatestFiniteMagnitude
            for offset in 0...maxOffset {
                let energy = prefix[offset + kSplitWindowSamples] - prefix[offset]
                if energy <= bestEnergy {
                    bestEnergy = energy
                    bestOffset = offset
                }
            }
        }
        return searchStart + bestOffset + (kSplitWindowSamples / 2)
    }

    private func decodeChunk(samples: ArraySlice<Float>) throws -> [Int] {
        let audioPtr = audioArr.dataPointer.bindMemory(to: Float.self, capacity: kChunkSamples)
        let sampleCount = min(samples.count, kChunkSamples)
        samples.withUnsafeBufferPointer { buf in
            if let base = buf.baseAddress, sampleCount > 0 {
                memcpy(audioPtr, base, sampleCount * MemoryLayout<Float>.size)
            }
        }
        if sampleCount < kChunkSamples {
            memset(audioPtr.advanced(by: sampleCount), 0, (kChunkSamples - sampleCount) * MemoryLayout<Float>.size)
        }
        audioLenArr.dataPointer.bindMemory(to: Int32.self, capacity: 1)[0] = Int32(sampleCount)

        let preOut = try preprocessor.prediction(from: MLDictionaryFeatureProvider(dictionary: [
            "audio_signal": audioArr,
            "audio_length": audioLenArr,
        ]))
        guard let mel = preOut.featureValue(for: "mel")?.multiArrayValue,
              let melLen = preOut.featureValue(for: "mel_length")?.multiArrayValue else {
            throw NSError(domain: "ParakeetANE", code: 3, userInfo: [NSLocalizedDescriptionKey: "Preprocessor output missing"])
        }

        let encOut = try encoder.prediction(from: MLDictionaryFeatureProvider(dictionary: [
            "mel": mel,
            "mel_length": melLen,
        ]))
        guard let encTensor = encOut.featureValue(for: "encoder")?.multiArrayValue,
              let encLenArr = encOut.featureValue(for: "encoder_length")?.multiArrayValue else {
            throw NSError(domain: "ParakeetANE", code: 4, userInfo: [NSLocalizedDescriptionKey: "Encoder output missing"])
        }

        let totalFrames = min(Int(readIntScalar(encLenArr)), encTensor.shape[2].intValue)
        if totalFrames <= 0 {
            return []
        }

        let encStrides = encTensor.strides.map { $0.intValue }
        let sDim = encStrides[1]
        let sTime = encStrides[2]
        let encFloatPtr = encTensor.dataType == .float32
            ? encTensor.dataPointer.bindMemory(to: Float.self, capacity: encTensor.count)
            : nil

        var hState = try makeFloatArray([NSNumber(value: kHiddenLayers), 1, NSNumber(value: kHiddenSize)])
        var cState = try makeFloatArray([NSNumber(value: kHiddenLayers), 1, NSNumber(value: kHiddenSize)])
        targetLenArr.dataPointer.bindMemory(to: Int32.self, capacity: 1)[0] = 1
        let targetPtr = targetArr.dataPointer.bindMemory(to: Int32.self, capacity: 1)
        let encStepPtr = encStep.dataPointer.bindMemory(to: Float.self, capacity: kEncoderDim)

        func runDecoder(token: Int32, h: MLMultiArray, c: MLMultiArray) throws -> (MLMultiArray, MLMultiArray, MLMultiArray) {
            return try autoreleasepool {
                targetPtr[0] = token
                let out = try decoder.prediction(from: MLDictionaryFeatureProvider(dictionary: [
                    "targets": targetArr,
                    "target_length": targetLenArr,
                    "h_in": h,
                    "c_in": c,
                ]))
                guard let dec = out.featureValue(for: "decoder")?.multiArrayValue,
                      let hOut = out.featureValue(for: "h_out")?.multiArrayValue,
                      let cOut = out.featureValue(for: "c_out")?.multiArrayValue else {
                    throw NSError(domain: "ParakeetANE", code: 5, userInfo: [NSLocalizedDescriptionKey: "Decoder output missing"])
                }
                return (dec, hOut, cOut)
            }
        }

        var (decOut, nextH, nextC) = try runDecoder(token: kBlankId, h: hState, c: cState)
        var tokens: [Int] = []
        var t = 0
        var symbolsOnStep = 0

        while t < totalFrames {
            if let ptr = encFloatPtr {
                for d in 0..<kEncoderDim {
                    encStepPtr[d] = ptr[d * sDim + t * sTime]
                }
            } else {
                for d in 0..<kEncoderDim {
                    encStepPtr[d] = encTensor[[0, NSNumber(value: d), NSNumber(value: t)]].floatValue
                }
            }

            let (tokenId, duration): (Int32, Int) = try autoreleasepool {
                let jointOut = try joint.prediction(from: MLDictionaryFeatureProvider(dictionary: [
                    "encoder_step": encStep,
                    "decoder_step": decOut,
                ]))
                guard let tokArr = jointOut.featureValue(for: "token_id")?.multiArrayValue,
                      let durArr = jointOut.featureValue(for: "duration")?.multiArrayValue else {
                    throw NSError(domain: "ParakeetANE", code: 6, userInfo: [NSLocalizedDescriptionKey: "Joint output missing"])
                }
                return (readIntScalar(tokArr), max(0, Int(readIntScalar(durArr))))
            }

            if tokenId == kBlankId {
                t += max(duration, 1)
                symbolsOnStep = 0
            } else {
                tokens.append(Int(tokenId))
                hState = nextH
                cState = nextC
                let nextDec = try runDecoder(token: tokenId, h: hState, c: cState)
                decOut = nextDec.0
                nextH = nextDec.1
                nextC = nextDec.2
                if duration > 0 {
                    t += duration
                    symbolsOnStep = 0
                } else {
                    symbolsOnStep += 1
                    if symbolsOnStep >= kMaxSymbolsPerStep {
                        t += 1
                        symbolsOnStep = 0
                    }
                }
            }
        }
        return tokens
    }

    private func tokensToText(_ tokens: [Int]) -> String {
        var raw = ""
        for id in tokens {
            guard let piece = vocab[id] else { continue }
            if piece.hasPrefix("<|") && piece.hasSuffix("|>") { continue }
            if piece == "<unk>" || piece == "<pad>" { continue }
            raw.append(piece)
        }
        let spaced = raw.replacingOccurrences(of: "\u{2581}", with: " ")
        return spaced.components(separatedBy: .whitespacesAndNewlines)
            .filter { !$0.isEmpty }
            .joined(separator: " ")
            .trimmingCharacters(in: .whitespacesAndNewlines)
    }
}

private enum QueryResult {
    case ok(String)
    case daemonError(String)
    case connectFailed
}

private func makeUnixAddr(_ path: String) -> sockaddr_un? {
    var addr = sockaddr_un()
    addr.sun_family = sa_family_t(AF_UNIX)
    let bytes = Array(path.utf8)
    let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
    guard bytes.count < maxLen else { return nil }
    withUnsafeMutablePointer(to: &addr.sun_path) { ptr in
        ptr.withMemoryRebound(to: UInt8.self, capacity: maxLen) { dst in
            for i in 0..<bytes.count { dst[i] = bytes[i] }
            dst[bytes.count] = 0
        }
    }
    return addr
}

private func sendAll(fd: Int32, bytes: [UInt8]) -> Bool {
    return bytes.withUnsafeBytes { buf in
        guard let base = buf.baseAddress else { return false }
        var sent = 0
        while sent < bytes.count {
            let n = send(fd, base.advanced(by: sent), bytes.count - sent, 0)
            if n < 0 {
                if errno == EINTR { continue }
                return false
            }
            if n == 0 { return false }
            sent += n
        }
        return true
    }
}

private func queryDaemon(sockPath: String, request: String, readTimeoutSec: Int?) -> QueryResult {
    guard var addr = makeUnixAddr(sockPath) else { return .connectFailed }
    let fd = socket(AF_UNIX, SOCK_STREAM, 0)
    guard fd >= 0 else { return .connectFailed }
    defer { close(fd) }

    var noSigPipe: Int32 = 1
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, socklen_t(MemoryLayout<Int32>.size))

    var sndTv = timeval(tv_sec: readTimeoutSec ?? 30, tv_usec: 0)
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sndTv, socklen_t(MemoryLayout<timeval>.size))
    if let rcvSec = readTimeoutSec {
        var rcvTv = timeval(tv_sec: rcvSec, tv_usec: 0)
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcvTv, socklen_t(MemoryLayout<timeval>.size))
    }

    let rc = withUnsafePointer(to: &addr) { ptr in
        ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
            connect(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
        }
    }
    guard rc == 0 else { return .connectFailed }

    let msg = Array((request + "\n").utf8)
    guard sendAll(fd: fd, bytes: msg) else { return .connectFailed }

    var resp = Data()
    var tmp = [UInt8](repeating: 0, count: 16384)
    var sawNewline = false
    while true {
        let n = recv(fd, &tmp, tmp.count, 0)
        if n < 0 {
            if errno == EINTR { continue }
            break
        }
        if n == 0 { break }
        if let nlIdx = tmp[0..<n].firstIndex(of: 10) {
            resp.append(contentsOf: tmp[0..<nlIdx])
            sawNewline = true
            break
        }
        resp.append(contentsOf: tmp[0..<n])
    }
    guard sawNewline, let line = String(data: resp, encoding: .utf8) else {
        return .connectFailed
    }
    if line.hasPrefix("OK:") {
        return .ok(String(line.dropFirst(3)))
    }
    if line.hasPrefix("ERR:") {
        return .daemonError(String(line.dropFirst(4)))
    }
    return .daemonError("Unexpected daemon reply")
}

private func runDaemon(modelDir: URL, sockPath: String) -> Int32 {
    _ = setsid()
    signal(SIGPIPE, SIG_IGN)
    let lockPath = sockPath + ".lock"
    let lockFd = open(lockPath, O_CREAT | O_RDWR | O_CLOEXEC, 0o600)
    guard lockFd >= 0 else { return 2 }
    if flock(lockFd, LOCK_EX | LOCK_NB) != 0 {
        // Another daemon already owns this socket; exit quietly without leaking ANE models.
        close(lockFd)
        return 0
    }
    defer {
        _ = flock(lockFd, LOCK_UN)
        close(lockFd)
    }
    do {
        let engine = try ParakeetEngine(modelDir: modelDir)
        unlink(sockPath)
        guard var addr = makeUnixAddr(sockPath) else { return 2 }
        let sfd = socket(AF_UNIX, SOCK_STREAM, 0)
        guard sfd >= 0 else { return 2 }
        _ = fcntl(sfd, F_SETFD, FD_CLOEXEC)
        defer {
            close(sfd)
            unlink(sockPath)
        }
        let brc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                bind(sfd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard brc == 0 else { return 2 }
        chmod(sockPath, 0o600)
        guard listen(sfd, 8) == 0 else { return 2 }

        while true {
            var pfd = pollfd(fd: sfd, events: Int16(POLLIN), revents: 0)
            let pr = poll(&pfd, 1, kDaemonIdleSeconds * 1000)
            if pr < 0 && errno == EINTR { continue }
            if pr <= 0 {
                // Idle timeout (5 minutes) -> cleanly release ANE/RAM until next dictation.
                break
            }
            let cfd = accept(sfd, nil, nil)
            if cfd < 0 { continue }
            var noSigPipe: Int32 = 1
            setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, socklen_t(MemoryLayout<Int32>.size))
            var rcvTv = timeval(tv_sec: 5, tv_usec: 0)
            setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rcvTv, socklen_t(MemoryLayout<timeval>.size))
            var sndTv = timeval(tv_sec: 30, tv_usec: 0)
            setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &sndTv, socklen_t(MemoryLayout<timeval>.size))

            var reqData = Data()
            var buf = [UInt8](repeating: 0, count: 1024)
            while reqData.count < 65536 {
                let n = recv(cfd, &buf, buf.count, 0)
                if n < 0 {
                    if errno == EINTR { continue }
                    break
                }
                if n == 0 { break }
                if let nlIdx = buf[0..<n].firstIndex(of: 10) {
                    reqData.append(contentsOf: buf[0..<nlIdx])
                    break
                }
                reqData.append(contentsOf: buf[0..<n])
            }
            let path = (String(data: reqData, encoding: .utf8) ?? "")
                .trimmingCharacters(in: .whitespacesAndNewlines)
            let reply: String
            if path == "__PING__" {
                reply = "OK:PONG\n"
            } else if path == "__QUIT__" {
                _ = sendAll(fd: cfd, bytes: Array("OK:BYE\n".utf8))
                close(cfd)
                break
            } else if path.isEmpty {
                reply = "ERR:Empty audio path\n"
            } else {
                do {
                    let text: String = try autoreleasepool {
                        try engine.transcribe(wavPath: path)
                    }
                    reply = "OK:\(text)\n"
                } catch {
                    let cleanErr = error.localizedDescription
                        .replacingOccurrences(of: "\r", with: " ")
                        .replacingOccurrences(of: "\n", with: " ")
                    reply = "ERR:\(cleanErr)\n"
                }
            }
            _ = sendAll(fd: cfd, bytes: Array(reply.utf8))
            close(cfd)
        }
        return 0
    } catch {
        fputs("parakeet-ane daemon error: \(error.localizedDescription)\n", stderr)
        return 1
    }
}

private func spawnWarmDaemon(modelDir: URL, sockPath: String) {
    let exe = CommandLine.arguments[0]
    let proc = Process()
    proc.executableURL = URL(fileURLWithPath: exe)
    proc.arguments = ["--daemon", "--model-dir", modelDir.path, "--socket", sockPath]
    proc.standardInput = FileHandle.nullDevice
    proc.standardOutput = FileHandle.nullDevice
    proc.standardError = FileHandle.nullDevice
    try? proc.run()
}

signal(SIGPIPE, SIG_IGN)
let args = CommandLine.arguments
var explicitModelDir: String? = nil
if let idx = args.firstIndex(of: "--model-dir"), idx + 1 < args.count {
    explicitModelDir = args[idx + 1]
}
guard let modelDir = findModelDirectory(explicit: explicitModelDir) else {
    fputs("Parakeet CoreML model directory not found\n", stderr)
    exit(3)
}
var explicitSockPath: String? = nil
if let sidx = args.firstIndex(of: "--socket"), sidx + 1 < args.count {
    explicitSockPath = args[sidx + 1]
}
let sockPath = explicitSockPath ?? defaultSocketPath()

if args.contains("--daemon") {
    exit(runDaemon(modelDir: modelDir, sockPath: sockPath))
}

if args.count < 2 {
    fputs("usage: parakeet-ane <wav_path> [--model-dir <path>] | --daemon\n", stderr)
    exit(2)
}
let wavPath = args[1]

// 1. Fast-path: hit already-warm ANE daemon with no read timeout.
switch queryDaemon(sockPath: sockPath, request: wavPath, readTimeoutSec: nil) {
case .ok(let text):
    print(text)
    exit(0)
case .daemonError(let msg):
    fputs("parakeet-ane error: \(msg)\n", stderr)
    exit(1)
case .connectFailed:
    break
}

// 2. Cold start: spawn persistent 5-min idle daemon, poll __PING__ until ready, then send wavPath ONCE.
spawnWarmDaemon(modelDir: modelDir, sockPath: sockPath)
let deadline = Date().addingTimeInterval(25.0)
var daemonReady = false
while Date() < deadline {
    if case .ok(let pong) = queryDaemon(sockPath: sockPath, request: "__PING__", readTimeoutSec: 2),
       pong == "PONG" {
        daemonReady = true
        break
    }
    usleep(100_000)
}
if daemonReady {
    switch queryDaemon(sockPath: sockPath, request: wavPath, readTimeoutSec: nil) {
    case .ok(let text):
        print(text)
        exit(0)
    case .daemonError(let msg):
        fputs("parakeet-ane error: \(msg)\n", stderr)
        exit(1)
    case .connectFailed:
        break
    }
}

// 3. Fallback direct one-shot if daemon failed to bind.
do {
    let engine = try ParakeetEngine(modelDir: modelDir)
    print(try engine.transcribe(wavPath: wavPath))
} catch {
    fputs("parakeet-ane error: \(error.localizedDescription)\n", stderr)
    exit(1)
}
