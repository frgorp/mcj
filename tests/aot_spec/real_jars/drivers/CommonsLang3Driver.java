import org.apache.commons.lang3.ArrayUtils;
import org.apache.commons.lang3.StringUtils;
import org.apache.commons.lang3.math.NumberUtils;
import org.apache.commons.lang3.mutable.MutableInt;
import org.apache.commons.lang3.tuple.Pair;
import java.util.Arrays;

public class CommonsLang3Driver {
    public static void main(String[] args) {
        System.out.println("rev=" + StringUtils.reverse("mcj-aot"));
        System.out.println("cap=" + StringUtils.capitalize("android"));
        System.out.println("pad=" + StringUtils.leftPad("42", 5, '0'));
        System.out.println("join=" + StringUtils.join(new String[]{"a", "b", "c"}, ":"));
        System.out.println("abbr=" + StringUtils.abbreviate("abcdefghijklmno", 10));

        int[] nums = {3, 1, 4, 1, 5};
        ArrayUtils.reverse(nums);
        System.out.println("arr=" + Arrays.toString(nums));
        System.out.println("num=" + NumberUtils.toInt("1234", -1) + "," + NumberUtils.toInt("bad", -1));

        MutableInt mi = new MutableInt(10);
        mi.add(32);
        Pair<String, Integer> p = Pair.of("ans", mi.intValue());
        System.out.println("pair=" + p.getLeft() + "=" + p.getRight());
    }
}
