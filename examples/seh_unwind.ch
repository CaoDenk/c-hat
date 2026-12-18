// SEH 后端：异常展开时的析构 + defer 顺序（原生产物）
//   期望退出码 103，b->value == 7291
class Box { int value; }
class C {
    Box^ p;
    C(Box^ q) { p = q; }
    ~C() { p->value = p->value * 10 + 9; }
}

func inner(Box^ b, int n) -> void {
    defer b->value = b->value * 10 + 7;
    throw n;
}

func work(Box^ b) -> int {
    defer b->value = b->value * 10 + 1;
    {
        C c = C(b);
        try {
            defer b->value = b->value * 10 + 2;
            inner(b, 3);
        } catch (int e) {
            throw e + 100;
        }
    }
    return 0;
}

func main() -> int {
    Box^ b = new Box();
    b->value = 0;
    int r = 0;
    try {
        work(b);
    } catch (int e) {
        r = e; // 103
    }
    // 7(inner defer) → 72(try 内 defer) → 729(析构) → 7291(work 的 defer)
    if (b->value != 7291) {
        return 90;
    }
    return r;
}