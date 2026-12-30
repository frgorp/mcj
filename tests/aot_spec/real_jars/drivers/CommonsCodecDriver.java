import org.apache.commons.codec.binary.Base32;
import org.apache.commons.codec.binary.Base64;
import org.apache.commons.codec.binary.Hex;
import org.apache.commons.codec.digest.MurmurHash3;
import java.nio.charset.StandardCharsets;

public class CommonsCodecDriver {
    public static void main(String[] args) throws Exception {
        byte[] raw = "Hello, Commons Codec AOT!".getBytes(StandardCharsets.UTF_8);
        String b64 = Base64.encodeBase64String(raw);
        String dec64 = new String(Base64.decodeBase64(b64), StandardCharsets.UTF_8);
        String hex = Hex.encodeHexString(raw);
        String decHex = new String(Hex.decodeHex(hex), StandardCharsets.UTF_8);
        Base32 b32 = new Base32();
        String enc32 = b32.encodeToString(raw);
        String dec32 = new String(b32.decode(enc32), StandardCharsets.UTF_8);
        int h32 = MurmurHash3.hash32x86(raw, 0, raw.length, 0);

        System.out.println("b64=" + b64);
        System.out.println("dec64=" + dec64);
        System.out.println("hex=" + hex);
        System.out.println("decHex=" + decHex);
        System.out.println("b32=" + enc32);
        System.out.println("dec32=" + dec32);
        System.out.println("murmur32=" + h32);
    }
}
