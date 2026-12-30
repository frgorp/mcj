import com.google.gson.*;

public class GsonDriver {
    public static void main(String[] args) {
        String input = "{\"name\":\"mcj\",\"version\":4,\"tags\":[\"android\",\"aot\",\"jvm\"],\"ok\":true}";
        JsonObject obj = JsonParser.parseString(input).getAsJsonObject();
        System.out.println("name=" + obj.get("name").getAsString());
        System.out.println("version=" + obj.get("version").getAsInt());
        System.out.println("ok=" + obj.get("ok").getAsBoolean());
        JsonArray tags = obj.getAsJsonArray("tags");
        System.out.println("tagsCount=" + tags.size() + ",first=" + tags.get(0).getAsString());

        JsonObject out = new JsonObject();
        out.addProperty("sum", 1 + 2 + 3);
        out.add("tags", tags);
        System.out.println("out=" + out.toString());
    }
}
