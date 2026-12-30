public class ModernRecords {
    interface Describable {
        String describe();
    }

    record Point(int x, int y) implements Describable {
        Point {
            if (x < -1000 || y < -1000) throw new IllegalArgumentException("out of bounds");
        }
        @Override public String describe() { return "(" + x + "," + y + ")"; }
    }

    record Segment(Point start, Point end, String label) {}

    public static void main(String[] args) {
        Point p1 = new Point(3, 4);
        Point p2 = new Point(3, 4);
        Point p3 = new Point(5, 6);

        System.out.println("toString=" + p1);
        System.out.println("eq12=" + p1.equals(p2) + ",eq13=" + p1.equals(p3) + ",eqNull=" + p1.equals(null));
        System.out.println("hashMatch=" + (p1.hashCode() == p2.hashCode()));
        System.out.println("desc=" + p1.describe());

        Segment s1 = new Segment(p1, p3, "ab");
        Segment s2 = new Segment(p2, new Point(5, 6), "ab");
        System.out.println("seg=" + s1);
        System.out.println("segEq=" + s1.equals(s2) + ",segHash=" + (s1.hashCode() == s2.hashCode()));

        try {
            new Point(-5000, 0);
            System.out.println("FAIL");
        } catch (IllegalArgumentException e) {
            System.out.println("caught:" + e.getMessage());
        }
    }
}
