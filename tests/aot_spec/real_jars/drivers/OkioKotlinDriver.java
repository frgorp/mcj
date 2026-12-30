import okio.Buffer;
import okio.ByteString;

public class OkioKotlinDriver {
    public static void main(String[] args) throws Exception {
        Buffer buf = new Buffer();
        buf.writeUtf8("hello okio");
        buf.writeInt(0x01020304);
        buf.writeIntLe(0x05060708);
        System.out.println("size=" + buf.size());
        System.out.println("utf8=" + buf.readUtf8(10));
        System.out.println("be=" + Integer.toHexString(buf.readInt()));
        System.out.println("le=" + Integer.toHexString(buf.readIntLe()));

        ByteString bs = ByteString.encodeUtf8("mcj-aot-okio");
        System.out.println("hex=" + bs.hex());
        System.out.println("b64=" + bs.base64());
        System.out.println("dec=" + ByteString.decodeBase64(bs.base64()).utf8());
    }
}
