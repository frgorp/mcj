// EXPECT_ERROR: yield outside
public class YieldOutsideSwitch {
    void f() { int x = 1; yield x; }
}
