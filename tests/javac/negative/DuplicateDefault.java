// EXPECT_ERROR: duplicate default
public class DuplicateDefault {
    void f(int x) {
        switch (x) {
            default: break;
            default: break;
        }
    }
}
