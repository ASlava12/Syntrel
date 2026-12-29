import EchoCore
import Foundation
import TextCore
import MathCore
import FrameCore
import DepthCore
import BigCore
import BlobCore
import FloatCore

import MixedCore
import ReadyCore

let sum = MathCore_evaluate(20, 22)
precondition(sum.status == MathCore_OK && sum.value == 42 && sum.site == 0)
let failure = MathCore_evaluate(Int32.max, 1)
precondition(failure.status == MathCore_OVERFLOW && failure.site != 0)
let mixed = MixedCore_evaluate(true, -128, -12345, -4294967297, 255, 65535, UInt32.max, UInt64.max, 1.5)
precondition(mixed.status == MixedCore_OK && mixed.value == UInt64.max)
precondition(ReadyCore_evaluate().value)
precondition(FloatCore_evaluate(3.0).value == 1.5)
var site: UInt32 = 0
let args: [UInt8] = [20,0,0,0,22,0,0,0]
var output: [UInt8] = [42,0,0,0]
precondition(MathCore_limited(args, 8, &output, 4, 0, 10, &site) == MathCore_STEP_LIMIT)
precondition(output == [42,0,0,0])
let frame: [UInt8] = [11,0,0,0,0,0,0,0, 0x81,0x85,0x37,0xfa,0x21,0x3d,0x7f,0x9f,0x4d,0x51,0x58]
let wire = Data(frame.dropFirst(8))
let message = FrameCoreOutcome.evaluate(wire)
precondition(message.status == FrameCore_OK && message.tag == 1)
precondition(message.value == Data("Hello".utf8))
let incomplete = FrameCoreOutcome.evaluate(Data())
precondition(incomplete.status == FrameCore_OK && incomplete.tag == 0 && incomplete.value == Data())
precondition(BlobCoreOutcome.evaluate(wire).value == wire.count)
for text in ["", "\u{feff}\0", "\u{feff}\u{feff}x", "A\0🌍\u{301}", String(repeating: "Я", count: 8192)] {
    let echo = EchoCoreOutcome.evaluate(text, true)
    precondition(echo.status == EchoCore_OK && Array(echo.value!.utf8) == Array(text.utf8))
    precondition(EchoCoreOutcome.evaluate(text, false).value == "")
    let greeting = TextCoreOutcome.evaluate(text)
    precondition(greeting.status == TextCore_OK && greeting.value == "Привет, " + text + "!")
}
var decoded = [UInt8](repeating: 0xa5, count: 16)
precondition(FrameCore_call(frame, UInt64(frame.count), &decoded, 13, &site) == FrameCore_OUTPUT_SIZE)
precondition(decoded.allSatisfy { $0 == 0xa5 })
precondition(FrameCore_call(frame, UInt64(frame.count), &decoded, 16, &site) == FrameCore_OK)
precondition(decoded == [1,5,0,0,0,0,0,0,0,72,101,108,108,111,0xa5,0xa5])

let deep: [UInt8] = [128,150,152,0]
precondition(DepthCore_limited(deep, 4, &output, 4, UInt64.max, UInt64.max, &site) == DepthCore_STACK_LIMIT)
precondition(output == [42,0,0,0])
precondition(DepthCore_limited(deep, 4, &output, 4, UInt64.max, 5, &site) == DepthCore_DEPTH_LIMIT)
var bytes = [UInt8](repeating: 0, count: 8)
precondition(BlobCore_call(frame, UInt64(frame.count), &bytes, 8, &site) == BlobCore_OK)
precondition(bytes == [11,0,0,0,0,0,0,0])
precondition(BigCore_call([6,0,0,0,21], 5, &bytes, 8, &site) == BigCore_OK)
precondition(bytes == [7,0,0,0,42,0,0,0])
precondition(FloatCore_call([0,0,0,0,0,0,0,64], 8, &bytes, 8, &site) == FloatCore_OK)
precondition(bytes == [0,0,0,0,0,0,240,63])
print("Swift: arithmetic, limits, WebSocket, Int, Bytes, Float OK")
