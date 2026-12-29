import java.util.Arrays;
import org.syntrel.MathCore;
import org.syntrel.Depth_Core;
import org.syntrel.FrameCore;

public class Check {
    private static void check(boolean ok) {
        if (!ok) throw new AssertionError();
    }

    public static void main(String[] args) {
        byte[] sum = {20,0,0,0,22,0,0,0};
        byte[] output = new byte[4];
        int[] site = {0};
        check(MathCore.call(sum, output) == MathCore.OK);
        check(Arrays.equals(output, new byte[]{42,0,0,0}));
        byte[] overflow = {-1,-1,-1,127,1,0,0,0};
        check(MathCore.limited(overflow, output, 1000, 100, site) == MathCore.OVERFLOW);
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
