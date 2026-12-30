import com.google.re2j.Matcher;
import com.google.re2j.Pattern;

public class Re2jDriver {
    public static void main(String[] args) {
        Pattern p = Pattern.compile("([a-z]+)=([0-9]+)");
        Matcher m = p.matcher("foo=12, bar=345, baz=6");
        StringBuilder sb = new StringBuilder();
        while (m.find()) {
            if (sb.length() > 0) sb.append(';');
            sb.append(m.group(1)).append(':').append(m.group(2));
        }
        System.out.println("matches=" + sb);
        System.out.println("replaced=" + p.matcher("x=1 y=22").replaceAll("$1[$2]"));
        System.out.println("full=" + Pattern.matches("^[A-Z][a-z]+\\d+$", "Mcj2026"));
    }
}
