// SEH 后端行为验证（原生产物；Windows 上 --eh 默认即 seh）
//   期望退出码 308
int g_defer_ran = 0;

func boom(int n) -> void {
    throw n;
}

func with_defer(int n) -> int {
    defer {
        g_defer_ran = g_defer_ran + 1;
    };
    throw n;
    return 1;
}

func main() -> int {
    int sum = 0;

    // 1) 同函数内 throw/catch
    try {
        throw 100;
    } catch (int e) {
        sum = sum + e; // 100
    }

    // 2) 跨函数传播 + 被调函数自己的 defer
    try {
        with_defer(200);
    } catch (int e) {
        sum = sum + e; // 300
    }

    // 3) 内层 catch 不匹配，继续向外抛，外层接住
    try {
        try {
            throw 5;
        } catch (char c) {
            sum = sum + 1000;
        }
    } catch (int e) {
        sum = sum + e; // 305
    }

    // 4) catch (...) 兜底
    try {
        boom(3);
    } catch (...) {
        sum = sum + 3; // 308
    }

    // 5) 被调函数的 defer 必须恰好执行一次
    if (g_defer_ran != 1) {
        return 90;
    }

    return sum;
}