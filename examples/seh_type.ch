// SEH 后端：类异常的类型匹配 + 继承 + 重抛
//   期望 52
class A { }
class B : A { }
class E { int code; E(int c) { code = c; } }

func deeper() -> void {
    throw new E(8);
}

func thrower() -> void {
    try {
        deeper();
    } catch (A^ e) {
        // 类型不匹配，不会走到这里
        throw 1;
    }
}

func main() -> int {
    int r = 0;

    // 1) 基类指针匹配派生类异常
    try {
        throw new B();
    } catch (A^ e) {
        r = r + 42; // 42
    }

    // 2) 类异常穿过两层函数，被具体类型接住
    try {
        thrower();
    } catch (E^ e) {
        r = r + 10; // 52
    }

    // 3) 数值异常按精确类型匹配
    try {
        throw 3.5;
    } catch (int e) {
        r = r + 1000;
    } catch (...) {
        r = r + 0;
    }

    return r;
}