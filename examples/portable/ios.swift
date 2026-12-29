import MathCore

struct SyntrelError: Error {
    let code: Int32
    let site: UInt32
}

func add(_ x: Int32, _ y: Int32) throws -> Int32 {
    var output: Int32 = 0
    var site: UInt32 = 0
    let status = [x.littleEndian, y.littleEndian].withUnsafeBytes { input in
        withUnsafeMutableBytes(of: &output) { result in
            MathCore_call(input.bindMemory(to: UInt8.self).baseAddress, UInt64(input.count),
                          result.bindMemory(to: UInt8.self).baseAddress, UInt64(result.count), &site)
        }
    }
    guard status == MathCore_OK else { throw SyntrelError(code: status, site: site) }
    return Int32(littleEndian: output)
}
