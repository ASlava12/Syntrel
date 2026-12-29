import StationsCore
import GroupsCore
import SamplesCore
import AppendCore
import RepeatCore
import RowsCore
import MatrixCore
import BatchCore
import WordsCore
import UpdateCore
import PickCore
import InspectCore
import TransferCore
import RequiredCore
import DecodeCore
import MaybeCore
import CheckCore
import LookupCore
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

let reading = StationsCoreItem2(10, "°C", Data(repeating: 1, count: 5000), -2)
let north = StationsCoreItem("北", ["", "λ"], [reading], [-5, 10], [[], [Data([0, 255]), Data()]])
let south = StationsCoreItem("Юг", [], [], [0, 40], [])
let stations = StationsCoreOutcome.evaluate([south, north, south])
precondition(stations.status == StationsCore_OK && stations.value?.count == 3)
precondition(stations.value![0].field_readings.isEmpty && stations.value![2].field_name == "Юг")
let station = stations.value![1]
precondition(station.field_tags == north.field_tags && station.field_bounds == north.field_bounds)
precondition(station.field_packets == north.field_packets)
precondition(station.field_readings[0].field_label == "°C" && station.field_readings[0].field_data == reading.field_data)
for invalid in [StationsCoreItem("", [], [], [0], []),
                StationsCoreItem("", [String](repeating: "", count: 65537), [], [0, 0], [])] {
    precondition(StationsCoreOutcome.evaluate([invalid]).status == StationsCore_BAD_ARGUMENT)
}

let manyReadings = [StationsCoreItem2](repeating: StationsCoreItem2(0, "", Data(), 0), count: 65536)
let fullStation = StationsCoreItem("", [], manyReadings, [0, 0], [])
precondition(StationsCoreOutcome.evaluate([fullStation, fullStation]).status == StationsCore_BAD_ARGUMENT)

let groups = GroupsCoreOutcome.evaluate([[], [GroupsCoreItem(255, "last")]],
                                        [GroupsCoreItem2(true, -1), GroupsCoreItem2(false, 42)])
precondition(groups.status == GroupsCore_OK && groups.field_rows![0].isEmpty)
precondition(groups.field_rows![1][0].field_0 == 255 && groups.field_rows![1][0].field_1 == "last")
precondition(groups.field_ends![0].field_0 && groups.field_ends![1].field_1 == 42)

let sample = SamplesCoreItem(.max, "\u{FEFF}Я😀\0", Data(repeating: 255, count: 5000), .min)
let samples = SamplesCoreOutcome.evaluate([sample, SamplesCoreItem(0, "", Data(), 42)])
precondition(samples.status == SamplesCore_OK && samples.value?.count == 2)
let firstSample = samples.value![0]
precondition(firstSample.field_seq == .max && firstSample.field_label == sample.field_label)
precondition(firstSample.field_data == sample.field_data && firstSample.field_value == .min)
precondition(samples.value![1].field_value == 42 && samples.value![1].field_data.isEmpty)
precondition(SamplesCoreOutcome.evaluate([]).value?.isEmpty == true)

let fits = RepeatCoreOutcome.evaluate([NSNumber](repeating: 0, count: 50000))
precondition(fits.status == RepeatCore_OK && fits.value?.count == 8 && fits.value?[7].count == 50000)
let excess = RepeatCoreOutcome.evaluate([NSNumber](repeating: 0, count: 65536))
precondition(excess.status == RepeatCore_LIST_MEMORY && excess.value == nil)
let packedRow = [NSNumber](repeating: 0, count: 15)
let rowsAtLimit = [[NSNumber]](repeating: packedRow, count: 32768)
precondition(AppendCoreOutcome.evaluate(rowsAtLimit, true).status == AppendCore_LIST_MEMORY)
precondition(AppendCoreOutcome.evaluate(rowsAtLimit + [packedRow], false).status == AppendCore_BAD_ARGUMENT)
precondition(AppendCoreOutcome.evaluate([packedRow, packedRow], true).value?.count == 3)
let grid: [[NSNumber]] = [[0, 1], [255, 254]]
let cell = MatrixCoreOutcome.evaluate(grid, 1, 0, 7)
precondition(cell.status == MatrixCore_OK && cell.value == [[0, 1], [7, 254]] && grid[1][0] == 255)
for invalid: [[NSNumber]] in [[[0, 1]], [[0], [2, 3]], [[0, 1], [2, 256]]] {
    precondition(MatrixCoreOutcome.evaluate(invalid, 1, 0, 7).status == MatrixCore_BAD_ARGUMENT)
}
let labels = [[], ["Я\0🌍", ""], [String(repeating: "Я", count: 8193)]]
let blocks = [[], [Data(), Data([255, 0, 4])]]
let sizes: [[NSNumber]] = [[0, 65535], [1, 2], [3, 4]]
let rows = RowsCoreOutcome.evaluate(labels, blocks, sizes, UInt32.max)
precondition(rows.status == RowsCore_OK && rows.field_tail == UInt32.max)
precondition(rows.field_names == labels && rows.field_data == blocks && rows.field_sizes == sizes)
precondition(RowsCoreOutcome.evaluate([], blocks, [], 0).field_names == [])
let words: [NSNumber] = [0, 32768, 65535]
precondition(WordsCoreOutcome.evaluate(words).value == words)
for invalid: [NSNumber] in [[0, 1], [0, 1, 2, 3], [0, 1, -1], [0, 1, 65536], [0, 1, 1.5]] {
    precondition(WordsCoreOutcome.evaluate(invalid).status == WordsCore_BAD_ARGUMENT)
}
let update = UpdateCoreOutcome.evaluate([1, 2, 3])
precondition(update.status == UpdateCore_OK && update.field_1 == 0)
precondition(update.field_0 == [14, 3, 3])
precondition(UpdateCoreOutcome.evaluate([]).status != UpdateCore_OK)
var boundary = [NSNumber](repeating: 0, count: 65536)
boundary[65535] = NSNumber(value: Int32.min)
let large = UpdateCoreOutcome.evaluate(boundary)
precondition(large.status == UpdateCore_OK && large.field_0?.count == boundary.count)
precondition(large.field_0?.first == 11 && large.field_0?.last == boundary.last)
boundary.append(0)
precondition(UpdateCoreOutcome.evaluate(boundary).status == UpdateCore_BAD_ARGUMENT)
let ids: [NSNumber] = [0, NSNumber(value: UInt64.max)]
let names = ["", "Я\0🌍", String(repeating: "Я", count: 8193)]
let chunks = [Data(), Data([255,0,3])]
let flags: [NSNumber] = [true, false]
let weights: [NSNumber] = [-1.25, 2.5]
let batch = BatchCoreOutcome.evaluate(ids, names, chunks, flags, weights, [], 253)
precondition(batch.status == BatchCore_OK && batch.field_end == 253 && batch.field_empty == [])
precondition(batch.field_ids == ids && batch.field_names == names && batch.field_chunks == chunks)
precondition(batch.field_flags == flags && batch.field_weights == weights)
precondition(BatchCoreOutcome.evaluate([-1], [], chunks, [], weights, [], 1).status == BatchCore_BAD_ARGUMENT)
let emptyBatch = BatchCoreOutcome.evaluate([], [], chunks, [], weights, [], 1)
precondition(emptyBatch.status == BatchCore_OK && emptyBatch.field_ids == [] && emptyBatch.field_names == [])
let picked = PickCoreOutcome.evaluate(true, 10)
precondition(picked.isSome && picked.field_0 == 10 && picked.field_1 == "yes")
precondition(PickCoreOutcome.evaluate(false, 0).isNone)
for line in ["", "x", "Я\0🌍", String(repeating: "Я", count: 8193)] {
    let info = InspectCoreOutcome.evaluate(line)
    let binary = Data(line.utf8)
    precondition(info.status == InspectCore_OK && info.field_binary == binary)
    precondition(info.field_bytes == binary.count && info.field_scalars == line.unicodeScalars.count)
    let packet = TransferCoreOutcome.evaluate(line, binary, UInt64.max, true, true)
    precondition(packet.status == TransferCore_OK && packet.isOk && packet.field_packet_label_)
    precondition(packet.field_packet_label == line && packet.field_packet_data == binary)
    precondition(packet.field_packet_status == UInt64.max)
}
let denied = TransferCoreOutcome.evaluate("x", Data(), 0, true, false)
precondition(denied.isErr && denied.error == "rejected" && denied.field_packet_label == nil)
precondition(RequiredCoreOutcome.evaluate("abc").isOk)
precondition(RequiredCoreOutcome.evaluate("").errorCase == "Empty")
precondition(RequiredCoreOutcome.evaluate("abcdef").errorCase == "TooLong")
let good = DecodeCoreOutcome.evaluate(Data([65, 0, 66]))
precondition(good.status == DecodeCore_OK && good.isOk && !good.isErr && good.value == "A\0B!")
precondition(good.errorCase == nil && !good.hasErrorValue)
for bytes: [UInt8] in [[65, 128], [65, 195, 40], [65, 237, 160, 128], [65, 240]] {
    let bad = DecodeCoreOutcome.evaluate(Data(bytes))
    precondition(bad.status == DecodeCore_OK && bad.isErr && !bad.isOk && bad.value == nil)
    precondition(bad.errorCase == "InvalidUtf8" && bad.hasErrorValue && bad.error == 1)
}
let overflow = CheckCoreOutcome.evaluate(Int32.max)
precondition(overflow.status == CheckCore_OVERFLOW && overflow.site != 0 && !overflow.isOk && !overflow.isErr)
precondition(CheckCoreOutcome.evaluate(41).value == 42 && CheckCoreOutcome.evaluate(-1).error == "negative")
let none = MaybeCoreOutcome.evaluate(1, false)
precondition(none.status == MaybeCore_OK && none.isNone && !none.isSome)
let some = MaybeCoreOutcome.evaluate(0, true)
precondition(some.status == MaybeCore_OK && some.isSome && !some.isNone && some.value == 0)
let missing = LookupCoreOutcome.evaluate("")
precondition(missing.isErr && missing.errorCase == "Missing" && !missing.hasErrorValue && missing.error == nil)
let longKey = String(repeating: "Я", count: 8192)
let invalidKey = LookupCoreOutcome.evaluate(longKey)
precondition(invalidKey.isErr && invalidKey.errorCase == "Invalid" && invalidKey.hasErrorValue)
precondition(invalidKey.error == longKey && LookupCoreOutcome.evaluate("known").value)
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
