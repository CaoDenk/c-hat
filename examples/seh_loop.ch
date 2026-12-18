// SEH 后端：循环里的 try / continue / break / defer
//   期望 4004
func main() -> int {
    int sum = 0;
    for (int i = 0; i < 4; i = i + 1) {
        defer sum = sum + 1000;
        try {
            if (i == 1) {
                continue;
            }
            if (i == 3) {
                break;
            }
            throw i;
        } catch (int e) {
            sum = sum + e + 1;
        }
    }
    return sum;
}