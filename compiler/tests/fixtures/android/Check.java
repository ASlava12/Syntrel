import org.syntrel.StationsCore;
import org.syntrel.GroupsCore;
import org.syntrel.SamplesCore;
import org.syntrel.AppendCore;
import org.syntrel.RepeatCore;
import org.syntrel.RowsCore;
import org.syntrel.MatrixCore;
import org.syntrel.BatchCore;
import org.syntrel.WordsCore;
import org.syntrel.UpdateCore;
import org.syntrel.PickCore;
import org.syntrel.InspectCore;
import org.syntrel.TransferCore;
import org.syntrel.RequiredCore;
import org.syntrel.DecodeCore;
import org.syntrel.MaybeCore;
import org.syntrel.CheckCore;
import org.syntrel.LookupCore;
import org.syntrel.EchoCore;
import java.util.Arrays;
import org.syntrel.MathCore;
import org.syntrel.TextCore;
import org.syntrel.BlobCore;
import org.syntrel.MixedCore;
import org.syntrel.WordCore;
import org.syntrel.ReadyCore;
import org.syntrel.FloatCore;
import java.math.BigInteger;
import org.syntrel.Depth_Core;
import org.syntrel.FrameCore;

public class Check {
    private static void check(boolean ok) {
        if (!ok) throw new AssertionError();
    }

    public static void main(String[] args) {
        StationsCore.Item2 reading = new StationsCore.Item2(BigInteger.TEN, "°C", new byte[5000], -2);
        StationsCore.Item north = new StationsCore.Item("北", new String[]{"", "λ"},
                new StationsCore.Item2[]{reading}, new int[]{-5, 10}, new byte[][][]{{}, {{0, -1}, {}}});
        StationsCore.Item south = new StationsCore.Item("Юг", new String[0],
                new StationsCore.Item2[0], new int[]{0, 40}, new byte[0][][]);
        StationsCore.Outcome stations = StationsCore.evaluate(new StationsCore.Item[]{south, north, south});
        check(stations.status == StationsCore.OK && stations.value.length == 3);
        check(stations.value[0].field_readings.length == 0 && stations.value[2].field_name.equals("Юг"));
        StationsCore.Item station = stations.value[1];
        check(Arrays.equals(station.field_tags, north.field_tags) && Arrays.equals(station.field_bounds, north.field_bounds));
        check(Arrays.deepEquals(station.field_packets, north.field_packets));
        check(station.field_readings[0].field_label.equals("°C") && station.field_readings[0].field_data.length == 5000);
        for (StationsCore.Item invalid : new StationsCore.Item[]{
                new StationsCore.Item("", new String[0], north.field_readings, new int[1], north.field_packets),
                new StationsCore.Item("", new String[65537], north.field_readings, north.field_bounds, north.field_packets),
                new StationsCore.Item("", new String[]{null}, north.field_readings, north.field_bounds, north.field_packets)}) {
            try { StationsCore.evaluate(new StationsCore.Item[]{invalid}); throw new AssertionError(); }
            catch (IllegalArgumentException expected) {}
        }
        StationsCore.Item2[] many = new StationsCore.Item2[65536];
        Arrays.fill(many, new StationsCore.Item2(BigInteger.ZERO, "", new byte[0], 0));
        StationsCore.Item full = new StationsCore.Item("", south.field_tags, many, south.field_bounds, south.field_packets);
        try { StationsCore.evaluate(new StationsCore.Item[]{full, full}); throw new AssertionError(); }
        catch (IllegalArgumentException expected) {}
        GroupsCore.Item[][] groups = {{}, {new GroupsCore.Item(255, "last")}};
        GroupsCore.Item2[] ends = {new GroupsCore.Item2(true, -1), new GroupsCore.Item2(false, 42)};
        GroupsCore.Outcome grouped = GroupsCore.evaluate(groups, ends);
        check(grouped.status == GroupsCore.OK && grouped.field_rows[0].length == 0);
        check(grouped.field_rows[1][0].field_0 == 255 && grouped.field_rows[1][0].field_1.equals("last"));
        check(grouped.field_ends[0].field_0 && grouped.field_ends[1].field_1 == 42);
        BigInteger seq = BigInteger.ONE.shiftLeft(64).subtract(BigInteger.ONE);
        SamplesCore.Item sample = new SamplesCore.Item(seq, "\uFEFFЯ😀\0", new byte[5000], Integer.MIN_VALUE);
        sample.field_data[4999] = -1;
        SamplesCore.Item blank = new SamplesCore.Item(BigInteger.ZERO, "", new byte[0], 42);
        SamplesCore.Outcome batchResult = SamplesCore.evaluate(new SamplesCore.Item[]{sample, blank});
        check(batchResult.status == SamplesCore.OK && batchResult.value.length == 2);
        SamplesCore.Item firstSample = batchResult.value[0];
        check(firstSample.field_seq.equals(seq) && firstSample.field_label.equals(sample.field_label));
        check(Arrays.equals(firstSample.field_data, sample.field_data) && firstSample.field_value == Integer.MIN_VALUE);
        check(batchResult.value[1].field_value == 42 && batchResult.value[1].field_data.length == 0);
        check(SamplesCore.evaluate(new SamplesCore.Item[0]).value.length == 0);
        for (SamplesCore.Item bad : new SamplesCore.Item[]{null,
                new SamplesCore.Item(seq, "\uD800", new byte[0], 0),
                new SamplesCore.Item(seq.add(BigInteger.ONE), "", new byte[0], 0)}) {
            try { SamplesCore.evaluate(new SamplesCore.Item[]{bad}); throw new AssertionError(); }
            catch (IllegalArgumentException expected) {}
        }
        RepeatCore.Outcome fits = RepeatCore.evaluate(new int[50000]);
        check(fits.status == RepeatCore.OK && fits.value.length == 8 && fits.value[7].length == 50000);
        RepeatCore.Outcome excess = RepeatCore.evaluate(new int[65536]);
        check(excess.status == RepeatCore.LIST_MEMORY && excess.value == null);
        int[][] rowsAtLimit = new int[32768][15];
        check(AppendCore.evaluate(rowsAtLimit, true).status == AppendCore.LIST_MEMORY);
        int[][] tooMany = Arrays.copyOf(rowsAtLimit, 32769);
        tooMany[32768] = new int[15];
        try {
            AppendCore.evaluate(tooMany, false);
            throw new AssertionError("nested input budget ignored");
        } catch (IllegalArgumentException expected) {}
        check(AppendCore.evaluate(new int[2][15], true).value.length == 3);
        int[][] grid = {{0, 1}, {255, 254}};
        MatrixCore.Outcome cell = MatrixCore.evaluate(grid, 1, 0, 7);
        check(cell.status == MatrixCore.OK && grid[1][0] == 255);
        check(Arrays.deepEquals(cell.value, new int[][]{{0, 1}, {7, 254}}));
        for (int[][] invalid : new int[][][]{{{0, 1}}, {{0, 1}, null}, {{0}, {2, 3}}, {{0, 1}, {2, 256}}}) {
            try {
                MatrixCore.evaluate(invalid, 1, 0, 7);
                throw new AssertionError("invalid matrix");
            } catch (IllegalArgumentException expected) {}
        }
        String[][] labels = {{}, {"Я\0🌍", ""}, {new String(new char[8193])}};
        byte[][][] blocks = {{}, {{}, {-1, 0, 4}}};
        int[][] sizes = {{0, 65535}, {1, 2}, {3, 4}};
        RowsCore.Outcome rows = RowsCore.evaluate(labels, blocks, sizes, 4294967295L);
        check(rows.status == RowsCore.OK && rows.field_tail == 4294967295L);
        check(Arrays.deepEquals(rows.field_names, labels) && Arrays.deepEquals(rows.field_data, blocks));
        check(Arrays.deepEquals(rows.field_sizes, sizes));
        check(RowsCore.evaluate(new String[0][], blocks, new int[0][], 0).field_names.length == 0);
        int[] words = {0, 32768, 65535};
        check(Arrays.equals(WordsCore.evaluate(words).value, words));
        for (int[] invalid : new int[][]{{0,1},{0,1,2,3},{0,1,-1},{0,1,65536}}) {
            try {
                WordsCore.evaluate(invalid);
                throw new AssertionError("invalid UInt16 array");
            } catch (IllegalArgumentException expected) {}
        }
        int[] original = {1, 2, 3};
        UpdateCore.Outcome update = UpdateCore.evaluate(original);
        check(update.status == UpdateCore.OK && update.field_1 == 0);
        check(Arrays.equals(update.field_0, new int[]{14, 3, 3}) && original[0] == 1 && original[1] == 2);
        check(UpdateCore.evaluate(new int[0]).status != UpdateCore.OK);
        int[] boundary = new int[65536];
        boundary[65535] = Integer.MIN_VALUE;
        UpdateCore.Outcome large = UpdateCore.evaluate(boundary);
        check(large.status == UpdateCore.OK && large.field_0.length == boundary.length);
        check(large.field_0[0] == 11 && large.field_0[65535] == Integer.MIN_VALUE);
        try {
            UpdateCore.evaluate(new int[65537]);
            throw new AssertionError("oversized list");
        } catch (IllegalArgumentException expected) {}
        BigInteger[] ids = {BigInteger.ZERO, BigInteger.ONE.shiftLeft(64).subtract(BigInteger.ONE)};
        String[] names = {"", "Я\0🌍", new String(new char[8193])};
        byte[][] chunks = {{}, {-1, 0, 3}};
        boolean[] flags = {true, false};
        double[] weights = {-1.25, 2.5};
        BatchCore.Outcome batch = BatchCore.evaluate(ids, names, chunks, flags, weights, new byte[0], 253);
        check(batch.status == BatchCore.OK && batch.field_end == 253 && batch.field_empty.length == 0);
        check(Arrays.equals(ids, batch.field_ids) && Arrays.equals(names, batch.field_names));
        check(Arrays.deepEquals(chunks, batch.field_chunks) && Arrays.equals(flags, batch.field_flags));
        check(Arrays.equals(weights, batch.field_weights));
        BatchCore.Outcome empty = BatchCore.evaluate(new BigInteger[0], new String[0], chunks,
                                                    new boolean[0], weights, new byte[0], 1);
        check(empty.status == BatchCore.OK && empty.field_ids.length == 0 && empty.field_names.length == 0);
        for (BigInteger invalid : new BigInteger[]{BigInteger.valueOf(-1), BigInteger.ONE.shiftLeft(64), null}) {
            try {
                BatchCore.evaluate(new BigInteger[]{invalid}, names, chunks, flags, weights, new byte[0], 1);
                throw new AssertionError("invalid UInt64 element");
            } catch (IllegalArgumentException expected) {}
        }
        PickCore.Outcome picked = PickCore.evaluate(true, BigInteger.TEN);
        check(picked.isSome && BigInteger.TEN.equals(picked.field_0) && "yes".equals(picked.field_1));
        check(PickCore.evaluate(false, BigInteger.ZERO).isNone);
        for (String line : new String[]{"", "x", "Я\0🌍", new String(new char[8193])}) {
            InspectCore.Outcome info = InspectCore.evaluate(line);
            byte[] binary = line.getBytes(java.nio.charset.StandardCharsets.UTF_8);
            check(info.status == InspectCore.OK && Arrays.equals(info.field_binary, binary));
            check(BigInteger.valueOf(binary.length).equals(info.field_bytes));
            check(BigInteger.valueOf(line.codePointCount(0, line.length())).equals(info.field_scalars));
            BigInteger sequence = BigInteger.ONE.shiftLeft(64).subtract(BigInteger.ONE);
            TransferCore.Outcome packet = TransferCore.evaluate(line, binary, sequence, true, true);
            check(packet.status == TransferCore.OK && packet.isOk && packet.field_packet_label_);
            check(line.equals(packet.field_packet_label) && Arrays.equals(binary, packet.field_packet_data));
            check(sequence.equals(packet.field_packet_status));
        }
        TransferCore.Outcome denied = TransferCore.evaluate("x", new byte[0], BigInteger.ZERO, true, false);
        check(denied.isErr && "rejected".equals(denied.error) && denied.field_packet_label == null);
        check(RequiredCore.evaluate("abc").isOk);
        check("Empty".equals(RequiredCore.evaluate("").errorCase));
        check("TooLong".equals(RequiredCore.evaluate("abcdef").errorCase));
        DecodeCore.Outcome good = DecodeCore.evaluate(new byte[]{65, 0, 66});
        check(good.status == DecodeCore.OK && good.isOk && !good.isErr && "A\0B!".equals(good.value));
        check(good.errorCase == null && !good.hasErrorValue && good.error == null);
        for (byte[] invalid : new byte[][]{{65, -128}, {65, -61, 40}, {65, -19, -96, -128}, {65, -16}}) {
            DecodeCore.Outcome bad = DecodeCore.evaluate(invalid);
            check(bad.status == DecodeCore.OK && bad.isErr && !bad.isOk && bad.value == null);
            check("InvalidUtf8".equals(bad.errorCase) && bad.hasErrorValue && BigInteger.ONE.equals(bad.error));
        }
        CheckCore.Outcome overflow = CheckCore.evaluate(Integer.MAX_VALUE);
        check(overflow.status == CheckCore.OVERFLOW && overflow.site != 0 && !overflow.isOk && !overflow.isErr);
        check(CheckCore.evaluate(41).value == 42 && "negative".equals(CheckCore.evaluate(-1).error));
        MaybeCore.Outcome none = MaybeCore.evaluate(BigInteger.ONE, false);
        check(none.status == MaybeCore.OK && none.isNone && !none.isSome && none.value == null);
        MaybeCore.Outcome some = MaybeCore.evaluate(BigInteger.ZERO, true);
        check(some.status == MaybeCore.OK && some.isSome && !some.isNone && BigInteger.ZERO.equals(some.value));
        LookupCore.Outcome missing = LookupCore.evaluate("");
        check(missing.isErr && "Missing".equals(missing.errorCase) && !missing.hasErrorValue && missing.error == null);
        String longKey = new String(new char[8192]);
        LookupCore.Outcome invalidKey = LookupCore.evaluate(longKey);
        check(invalidKey.isErr && "Invalid".equals(invalidKey.errorCase) && invalidKey.hasErrorValue);
        check(longKey.equals(invalidKey.error) && LookupCore.evaluate("known").value);
        MathCore.Outcome result = MathCore.evaluate(20, 22);
        check(result.status == MathCore.OK && result.site == 0 && result.value == 42);
        result = MathCore.evaluate(Integer.MAX_VALUE, 1);
        check(result.status == MathCore.OVERFLOW && result.site != 0);
        check(ReadyCore.evaluate().value);
        check(FloatCore.evaluate(3.0).value == 1.5);
        BigInteger max = BigInteger.ONE.shiftLeft(64).subtract(BigInteger.ONE);
        MixedCore.Outcome mixed = MixedCore.evaluate(true, (byte)-128, (short)-12345, -4294967297L,
                                                    255, 65535, 4294967295L, max, 1.5f);
        check(mixed.status == MixedCore.OK && max.equals(mixed.value));
        try {
            MixedCore.evaluate(true, (byte)0, (short)0, 0, 0, 0, 0, max.add(BigInteger.ONE), 0);
            throw new AssertionError("UInt64 truncation");
        } catch (IllegalArgumentException expected) {}
        for (long word : new long[]{0L, 2147483647L, 2147483648L, 4294967295L}) {
            WordCore.Outcome bits = WordCore.evaluate(word);
            check(bits.status == WordCore.OK && bits.value == word);
        }
        for (long invalid : new long[]{-1L, 4294967296L}) {
            try {
                WordCore.evaluate(invalid);
                throw new AssertionError("UInt32 truncation");
            } catch (IllegalArgumentException expected) {}
        }
        byte[] sum = {20,0,0,0,22,0,0,0};
        byte[] output = new byte[4];
        int[] site = {0};
        check(MathCore.call(sum, output) == MathCore.OK);
        check(Arrays.equals(output, new byte[]{42,0,0,0}));
        byte[] overflowArgs = {-1,-1,-1,127,1,0,0,0};
        check(MathCore.limited(overflowArgs, output, 1000, 100, site) == MathCore.OVERFLOW);
        check(site[0] != 0);
        check(MathCore.call(null, output) == MathCore.BAD_ARGUMENT);
        check(MathCore.call(sum, sum) == MathCore.BAD_ARGUMENT);
        check(MathCore.limited(sum, output, -1, 10, site) == MathCore.BAD_ARGUMENT);
        check(MathCore.limited(sum, output, 10, 10, null) == MathCore.BAD_ARGUMENT);
        check(MathCore.limited(sum, output, 10, 10, new int[0]) == MathCore.BAD_ARGUMENT);
        check(MathCore.limited(sum, output, 0, 10, site) == MathCore.STEP_LIMIT);

        byte[] deep = {-128,-106,-104,0};
        check(Depth_Core.limited(deep, output, Long.MAX_VALUE, 5, site) == Depth_Core.DEPTH_LIMIT);
        check(Depth_Core.limited(deep, output, Long.MAX_VALUE, Long.MAX_VALUE, site) == Depth_Core.STACK_LIMIT);
        check(Arrays.equals(output, new byte[]{42,0,0,0}));

        byte[] frame = {11,0,0,0,0,0,0,0,-127,-123,55,-6,33,61,127,-97,77,81,88};
        byte[] wire = Arrays.copyOfRange(frame, 8, frame.length);
        FrameCore.Outcome message = FrameCore.evaluate(wire);
        check(message.status == FrameCore.OK && message.tag == 1);
        check(Arrays.equals(message.value, new byte[]{72,101,108,108,111}));
        message = FrameCore.evaluate(new byte[0]);
        check(message.status == FrameCore.OK && message.tag == 0 && message.value.length == 0);
        check(BlobCore.evaluate(wire).value.equals(BigInteger.valueOf(wire.length)));
        for (String text : new String[]{"", "\uFEFF\0", "\uFEFF\uFEFFx", "A\0\uD83C\uDF0D\u0301", new String(new char[8192])}) {
            check(text.equals(EchoCore.evaluate(text, true).value));
            check("".equals(EchoCore.evaluate(text, false).value));
            TextCore.Outcome greeting = TextCore.evaluate(text);
            check(greeting.status == TextCore.OK && greeting.value.equals("Привет, " + text + "!"));
        }
        for (String malformed : new String[]{"\uD800", "\uDC00", "a\uD800b"}) {
            try {
                TextCore.evaluate(malformed);
                throw new AssertionError("invalid UTF-16 accepted");
            } catch (IllegalArgumentException expected) {}
        }
        byte[] small = new byte[13];
        Arrays.fill(small, (byte)-91);
        check(FrameCore.call(frame, small) == FrameCore.OUTPUT_SIZE);
        for (byte b : small) check(b == -91);
        byte[] decoded = new byte[16];
        Arrays.fill(decoded, (byte)-91);
        check(FrameCore.call(frame, decoded) == FrameCore.OK);
        check(Arrays.equals(decoded, new byte[]{1,5,0,0,0,0,0,0,0,72,101,108,108,111,-91,-91}));
        System.out.println("Android JNI OK");
    }
}
