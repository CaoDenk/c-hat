module std.text;

extern "C" {
    func snprintf(byte^ buf, ulong count, byte!^ format, ...) -> int;
}

// 字符串插值 Handler 实现：把字面量和常见标量/文本值格式化到固定缓冲区，
// result() 返回指向缓冲区的 string 视图。
public struct TextHandler {
    public byte[1024] buf;
    public long len;

    public TextHandler(int unused) {
        len = 0;
    }

    public func append_literal(literalview s) {
        long i = 0;
        while (i < s.len && len < 1024) {
            buf[len] = s.ptr[i];
            len = len + 1;
            i = i + 1;
        }
    }

    public func append_value_string(string s) {
        long i = 0;
        while (i < s.len && len < 1024) {
            buf[len] = s.ptr[i];
            len = len + 1;
            i = i + 1;
        }
    }

    public func append_value_bytes(byte![] s) {
        long i = 0;
        while (i < s.len && len < 1024) {
            buf[len] = s[i];
            len = len + 1;
            i = i + 1;
        }
    }

    public func append_value_int(int v) {
        if (len >= 1023) { return; }
        if (v < 0) {
            buf[len] = 45 as byte;
            len = len + 1;
            if (v == -2147483648) {
                buf[len] = 50 as byte;
                len = len + 1;
                v = 147483648;
            } else {
                v = -v;
            }
        }
        byte[16] digits = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0];
        int n = 0;
        if (v == 0) {
            digits[0] = 48 as byte;
            n = 1;
        } else {
            while (v > 0) {
                digits[n] = (48 + v % 10) as byte;
                v = v / 10;
                n = n + 1;
            }
        }
        while (n > 0) {
            n = n - 1;
            if (len < 1024) {
                buf[len] = digits[n];
                len = len + 1;
            }
        }
    }

    public func append_value_long(long v) {
        if (len >= 1023) { return; }
        if (v < 0) {
            buf[len] = 45 as byte;
            len = len + 1;
            v = -v;
        }
        byte[32] digits = [
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
        ];
        int n = 0;
        if (v == 0) {
            digits[0] = 48 as byte;
            n = 1;
        } else {
            while (v > 0) {
                digits[n] = (48 + (v % 10) as int) as byte;
                v = v / 10;
                n = n + 1;
            }
        }
        while (n > 0) {
            n = n - 1;
            if (len < 1024) {
                buf[len] = digits[n];
                len = len + 1;
            }
        }
    }

    public func append_value_char(char c) {
        if (len < 1024) {
            buf[len] = c as byte;
            len = len + 1;
        }
    }

    public func append_formatted_double(double v) {
        if (len >= 1023) { return; }
        byte[64] tmp = [0; 64];
        int n = snprintf(tmp.ptr, 64 as ulong, "%g", v);
        if (n <= 0) { return; }
        int i = 0;
        while (i < n && len < 1024) {
            buf[len] = tmp[i];
            len = len + 1;
            i = i + 1;
        }
    }

    public func append_value_float(float v) {
        self.append_formatted_double(v as double);
    }

    public func append_value_double(double v) {
        self.append_formatted_double(v);
    }

    public func append_value_bool(bool v) {
        if (v) {
            self.append_literal("true");
        } else {
            self.append_literal("false");
        }
    }

    public func result() -> string {
        return self.buf[0..self.len] as string;
    }
}

extension string {
    public static func operator "$"(int literal_len, int hole_count) -> TextHandler {
        return TextHandler(0);
    }
}