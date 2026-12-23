module std.text;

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

    public func append_value_bool(bool v) {
        if (len >= 1020) { return; }
        if (v) {
            self.buf[self.len] = 116 as byte; self.len = self.len + 1;
            self.buf[self.len] = 114 as byte; self.len = self.len + 1;
            self.buf[self.len] = 117 as byte; self.len = self.len + 1;
            self.buf[self.len] = 101 as byte; self.len = self.len + 1;
        } else {
            self.buf[self.len] = 102 as byte; self.len = self.len + 1;
            self.buf[self.len] = 97 as byte; self.len = self.len + 1;
            self.buf[self.len] = 108 as byte; self.len = self.len + 1;
            self.buf[self.len] = 115 as byte; self.len = self.len + 1;
            self.buf[self.len] = 101 as byte; self.len = self.len + 1;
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