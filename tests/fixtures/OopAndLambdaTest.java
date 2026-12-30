package test;

import java.util.ArrayList;
import java.util.List;

interface Greeter {
    String greet(String who);
}

enum Color {
    RED(1), GREEN(2), BLUE(3);
    private final int code;
    Color(int code) { this.code = code; }
    public int getCode() { return code; }
}

public class OopAndLambdaTest {
    private final String prefix;

    public OopAndLambdaTest(String prefix) {
        this.prefix = prefix;
    }

    public String runAll() {
        // Anonymous class capturing local & outer this
        final String bang = "!";
        Greeter anon = new Greeter() {
            @Override
            public String greet(String who) {
                return prefix + " " + who + bang;
            }
        };

        // Lambda desugared to synthetic class (Android DEX ready!)
        Greeter lam = (who) -> prefix + ":" + who + bang;

        // Enum + values() + switch
        int enumSum = 0;
        for (Color c : Color.values()) {
            switch (c) {
                case RED: enumSum += c.getCode(); break;
                case GREEN: enumSum += c.getCode() * 10; break;
                case BLUE: enumSum += c.getCode() * 100; break;
            }
        }

        // Generics + Iterable for-each + autoboxing
        List<Integer> nums = new ArrayList<>();
        nums.add(7);
        nums.add(8);
        int listSum = 0;
        for (Integer n : nums) {
            listSum += n;
        }

        return anon.greet("Android") + "|" + lam.greet("DEX") + "|" + enumSum + "|" + listSum;
    }

    public static void main(String[] args) {
        OopAndLambdaTest t = new OopAndLambdaTest("Hi");
        String res = t.runAll();
        if (!res.equals("Hi Android!|Hi:DEX!|321|15")) {
            throw new RuntimeException("Unexpected result: " + res);
        }
        System.out.println("OOP_OK:" + res);
    }
}
