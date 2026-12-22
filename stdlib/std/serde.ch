module std.serde;

// 基于静态反射的 JSON 序列化/反序列化。
// 支持字段类型：int / long / float / double / bool / byte![] / 枚举 / 任意 T[]（含结构体数组、枚举数组与递归嵌套数组）/ 嵌套 struct。
// byte![] 编码为 JSON 字符串，枚举默认编码为成员名字符串（反序列化也接受底层整数值），其余切片编码为 JSON 数组，结构体元素递归为对象。
// [Skip] 字段会被跳过（需先声明 attribute Skip {}）；默认跳过未知字段，严格模式拒绝未知字段并要求所有未跳过字段存在。
// 字段可用 [JsonField("wire_name")] 自定义 JSON 键名（需先声明 attribute JsonField {}）。
// float/double 写出最多 9 位小数并裁剪尾随零；NaN 或绝对值 >= 1e18 时置 writer.failed。
// 字符串写出会转义控制字符；读取支持标准转义与 \uXXXX（含代理对），
// 无转义的字符串保持零拷贝输入视图，有转义时在堆上解码。

public struct JsonWriter {
    public byte[] data;
    public long capacity;
    public long length;
    public bool failed;
    public bool first_field;
}

public struct JsonReader {
    public byte![] input;
    public long pos;
    public bool failed;
    public bool strict;
    public bool missing_field;
}

public func json_writer(byte[] data, long capacity) -> JsonWriter {
    return JsonWriter(data, capacity, 0, false, true);
}

public func json_reader(byte![] input) -> JsonReader {
    return JsonReader(input, 0, false, false, false);
}

// -------------------- Writer --------------------

func writer_put_byte(JsonWriter& w, byte c) -> void {
    if (w.length >= w.capacity) {
        w.failed = true;
        return;
    }
    w.data[w.length] = c;
    w.length = w.length + 1;
}

func writer_put_token(JsonWriter& w, byte![] token) -> void {
    long i = 0;
    while (i < token.len) {
        writer_put_byte(&w, token[i]);
        i = i + 1;
    }
}

func writer_put_digit(JsonWriter& w, int d) -> void {
    byte![] digits = "0123456789";
    writer_put_byte(&w, digits[d]);
}

func writer_put_hex_byte(JsonWriter& w, int value) -> void {
    byte![] hex = "0123456789abcdef";
    writer_put_byte(&w, hex[value / 16]);
    writer_put_byte(&w, hex[value % 16]);
}

func writer_put_long_digit(JsonWriter& w, long d) -> void {
    int idx = 0;
    long i = 0;
    while (i < d) {
        idx = idx + 1;
        i = i + 1;
    }
    writer_put_digit(&w, idx);
}

func writer_put_int(JsonWriter& w, int value) -> void {
    if (value == 0) {
        writer_put_digit(&w, 0);
        return;
    }
    int v = value;
    if (v < 0) {
        writer_put_token(&w, "-");
        v = 0 - v;
    }
    int[16] digits = [0; 16];
    int n = 0;
    while (v > 0) {
        int d = v % 10;
        digits[n] = d;
        n = n + 1;
        v = v / 10;
    }
    while (n > 0) {
        n = n - 1;
        writer_put_digit(&w, digits[n]);
    }
}

func writer_put_long(JsonWriter& w, long value) -> void {
    if (value == 0) {
        writer_put_digit(&w, 0);
        return;
    }
    long v = value;
    if (v < 0) {
        writer_put_token(&w, "-");
        v = 0 - v;
    }
    long[32] digits = [0; 32];
    int n = 0;
    while (v > 0) {
        long d = v % 10;
        digits[n] = d;
        n = n + 1;
        v = v / 10;
    }
    while (n > 0) {
        n = n - 1;
        writer_put_long_digit(&w, digits[n]);
    }
}

func writer_put_bool(JsonWriter& w, bool value) -> void {
    if (value) {
        writer_put_token(&w, "true");
    } else {
        writer_put_token(&w, "false");
    }
}

// 写出 JSON 浮点数：固定 9 位小数后裁剪尾随零，绝对值需小于 1e18。
func writer_put_double(JsonWriter& w, double value) -> void {
    if (w.failed) {
        return;
    }
    if (value != value) {
        w.failed = true;
        return;
    }
    if (value == 0.0) {
        writer_put_byte(&w, 48); // '0'
        return;
    }
    if (value < 0.0) {
        writer_put_byte(&w, 45); // '-'
        value = 0.0 - value;
    }
    double limit = 1.0;
    int li = 0;
    while (li < 18) {
        limit = limit * 10.0;
        li = li + 1;
    }
    if (value >= limit || value < 0.0000000001) {
        // 超出固定格式范围时避免误输出非法 JSON。
        if (value >= limit) {
            w.failed = true;
            return;
        }
        writer_put_byte(&w, 48);
        return;
    }
    // 四舍五入到 9 位小数，抵消二进制浮点反复相减的误差。
    value = value + 0.0000000005;
    double scale = 1.0;
    while (scale * 10.0 <= value && scale < limit) {
        scale = scale * 10.0;
    }
    while (scale >= 1.0) {
        int digit = 0;
        while (value >= scale) {
            value = value - scale;
            digit = digit + 1;
        }
        writer_put_byte(&w, 48 + digit);
        scale = scale / 10.0;
    }
    writer_put_byte(&w, 46); // '.'
    long dot_pos = w.length - 1;
    double frac_scale = 0.1;
    int digits = 0;
    while (digits < 9) {
        int digit = 0;
        while (value >= frac_scale) {
            value = value - frac_scale;
            digit = digit + 1;
        }
        writer_put_byte(&w, 48 + digit);
        frac_scale = frac_scale * 0.1;
        digits = digits + 1;
    }
    while (w.length > dot_pos + 1 && w.data[w.length - 1] == 48) {
        w.length = w.length - 1;
    }
    if (w.length == dot_pos + 1) {
        w.length = w.length - 1;
    }
}

func writer_put_float(JsonWriter& w, float value) -> void {
    double widened = value;
    writer_put_double(&w, widened);
}

func writer_put_json_string(JsonWriter& w, byte![] text) -> void {
    byte![] punct = "\"\\";
    byte quote = punct[0];
    byte backslash = punct[1];
    writer_put_byte(&w, quote);
    long i = 0;
    while (i < text.len) {
        byte c = text[i];
        if (c == quote) {
            writer_put_token(&w, "\\\"");
        } else if (c == backslash) {
            writer_put_token(&w, "\\\\");
        } else if (c == 10) {
            writer_put_token(&w, "\\n");
        } else if (c == 13) {
            writer_put_token(&w, "\\r");
        } else if (c == 9) {
            writer_put_token(&w, "\\t");
        } else if (c == 8) {
            writer_put_token(&w, "\\b");
        } else if (c == 12) {
            writer_put_token(&w, "\\f");
        } else if (c < 32) {
            writer_put_token(&w, "\\u00");
            writer_put_hex_byte(&w, c);
        } else {
            writer_put_byte(&w, c);
        }
        i = i + 1;
    }
    writer_put_byte(&w, quote);
}

func write_array_prefix(JsonWriter& w, bool first) -> void {
    if (!first) {
        writer_put_byte(&w, 44); // ','
    }
}

func writer_put_byte_value(JsonWriter& w, byte value) -> void {
    if (value < 0) {
        writer_put_int(&w, 256 + value);
    } else {
        writer_put_int(&w, value);
    }
}

// 枚举写出为成员名字符串；未知枚举值置失败。
func write_enum<T>(T value, JsonWriter& w) -> void {
    bool matched = false;
    comptime for (var f : @T.fields) {
        if (!matched && value == f.value) {
            writer_put_json_string(&w, f.name);
            matched = true;
        }
    }
    if (!matched && !w.failed) {
        w.failed = true;
    }
}

// 通用 JSON 数组写出：元素类型由 T 静态决定，结构体元素递归写出为对象。
func write_array<T>(T[] values, JsonWriter& w) -> void {
    writer_put_byte(&w, 91); // '['
    long i = 0;
    while (i < values.len) {
        write_array_prefix(&w, i == 0);
        T element = values[i];
        comptime if (@T.name == "byte") {
            writer_put_byte_value(&w, element);
        } else {
            comptime if (@T.name == "int") {
                writer_put_int(&w, element);
            } else {
                comptime if (@T.name == "long") {
                    writer_put_long(&w, element);
                } else {
                    comptime if (@T.name == "double") {
                        writer_put_double(&w, element);
                    } else {
                        comptime if (@T.name == "float") {
                            writer_put_float(&w, element);
                        } else {
                            comptime if (@T.name == "bool") {
                                writer_put_bool(&w, element);
                            } else {
                                comptime if (@T.is_enum) {
                                    write_enum(element, &w);
                                } else {
                                    comptime if (@T.is_slice) {
                                        write_array(element, &w);
                                    } else {
                                        write_object_body(element, &w);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        i = i + 1;
    }
    writer_put_byte(&w, 93); // ']'
}

func write_object_body<T>(T value, JsonWriter& w) -> void {
    bool outer_first = w.first_field;
    writer_put_byte(&w, 123); // '{'
    w.first_field = true;
    comptime for (var f : @T.fields) {
        comptime if (!f.has_attr("Skip")) {
            if (w.first_field) {
                w.first_field = false;
            } else {
                writer_put_byte(&w, 44); // ','
            }
            comptime if (f.has_attr("JsonField")) {
                writer_put_json_string(&w, f.attr_string("JsonField"));
            } else {
                writer_put_json_string(&w, f.name);
            }
            writer_put_byte(&w, 58); // ':'
            comptime if (f.type == typeof(int)) {
                writer_put_int(&w, value.[f]);
            } else {
                comptime if (f.type == typeof(long)) {
                    writer_put_long(&w, value.[f]);
                } else {
                    comptime if (f.type == typeof(double)) {
                        writer_put_double(&w, value.[f]);
                    } else {
                        comptime if (f.type == typeof(float)) {
                            writer_put_float(&w, value.[f]);
                        } else {
                            comptime if (f.type == typeof(bool)) {
                                writer_put_bool(&w, value.[f]);
                            } else {
                                comptime if (f.type == typeof(byte![])) {
                                    writer_put_json_string(&w, value.[f]);
                                } else {
                                    comptime if (f.type.is_enum) {
                                        write_enum(value.[f], &w);
                                    } else {
                                        comptime if (f.type.is_slice) {
                                            write_array(value.[f], &w);
                                        } else {
                                            write_object_body(value.[f], &w);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    writer_put_byte(&w, 125); // '}'
    w.first_field = outer_first;
}

public func to_json<T>(T value, JsonWriter& writer) -> void {
    writer.first_field = true;
    write_object_body(value, &writer);
    if (!writer.failed && writer.length < writer.capacity) {
        writer.data[writer.length] = 0;
    }
}

public func json_writer_matches(JsonWriter& writer, byte![] expected) -> bool {
    if (writer.length != expected.len) {
        return false;
    }
    long i = 0;
    while (i < expected.len) {
        if (writer.data[i] != expected[i]) {
            return false;
        }
        i = i + 1;
    }
    return true;
}

// -------------------- Reader --------------------

func bytes_equal(byte![] a, byte![] b) -> bool {
    if (a.len != b.len) {
        return false;
    }
    long i = 0;
    while (i < a.len) {
        if (a[i] != b[i]) {
            return false;
        }
        i = i + 1;
    }
    return true;
}

func is_ws_byte(byte c) -> bool {
    return c == 32 || c == 10 || c == 13 || c == 9;
}

func digit_value(byte c) -> int {
    byte![] digits = "0123456789";
    int i = 0;
    while (i < 10) {
        if (c == digits[i]) {
            return i;
        }
        i = i + 1;
    }
    return -1;
}

func hex_value(byte c) -> int {
    byte![] digits = "0123456789";
    byte![] lower = "abcdef";
    byte![] upper = "ABCDEF";
    int i = 0;
    while (i < 10) {
        if (c == digits[i]) {
            return i;
        }
        i = i + 1;
    }
    while (i < 16) {
        if (c == lower[i - 10] || c == upper[i - 10]) {
            return i;
        }
        i = i + 1;
    }
    return -1;
}

func parse_hex4(byte![] input, long pos) -> int {
    if (pos + 4 > input.len) {
        return -1;
    }
    int value = 0;
    int i = 0;
    while (i < 4) {
        int d = hex_value(input[pos + i]);
        if (d < 0) {
            return -1;
        }
        value = value * 16 + d;
        i = i + 1;
    }
    return value;
}

func reader_peek(JsonReader^ r) -> byte {
    if (r->pos >= r->input.len) {
        byte![] fallback = "x";
        return fallback[0];
    }
    return r->input[r->pos];
}

func reader_advance(JsonReader^ r) -> void {
    if (r->pos < r->input.len) {
        r->pos = r->pos + 1;
    }
}

func reader_skip_ws(JsonReader^ r) -> void {
    while (r->pos < r->input.len) {
        byte c = r->input[r->pos];
        if (is_ws_byte(c)) {
            r->pos = r->pos + 1;
        } else {
            break;
        }
    }
}

func reader_read_int(JsonReader^ r) -> int {
    reader_skip_ws(r);
    bool neg = false;
    if (reader_peek(r) == 45) { // '-'
        neg = true;
        reader_advance(r);
    }
    int value = 0;
    bool any = false;
    while (r->pos < r->input.len) {
        byte c = r->input[r->pos];
        int d = digit_value(c);
        if (d < 0) {
            break;
        }
        any = true;
        value = value * 10 + d;
        reader_advance(r);
    }
    if (!any) {
        r->failed = true;
        return 0;
    }
    if (neg) {
        return 0 - value;
    }
    return value;
}

func reader_read_long(JsonReader^ r) -> long {
    reader_skip_ws(r);
    bool neg = false;
    if (reader_peek(r) == 45) { // '-'
        neg = true;
        reader_advance(r);
    }
    long value = 0;
    bool any = false;
    while (r->pos < r->input.len) {
        byte c = r->input[r->pos];
        int d = digit_value(c);
        if (d < 0) {
            break;
        }
        any = true;
        long dl = d;
        value = value * 10 + dl;
        reader_advance(r);
    }
    if (!any) {
        r->failed = true;
        return 0;
    }
    if (neg) {
        return 0 - value;
    }
    return value;
}

func reader_read_double(JsonReader^ r) -> double {
    reader_skip_ws(r);
    bool neg = false;
    byte c0 = reader_peek(r);
    if (c0 == 45) { // '-'
        neg = true;
        reader_advance(r);
    } else if (c0 == 43) { // '+'
        reader_advance(r);
    }
    double value = 0.0;
    bool any = false;
    while (r->pos < r->input.len) {
        byte c = r->input[r->pos];
        int d = digit_value(c);
        if (d < 0) {
            break;
        }
        any = true;
        value = value * 10.0 + d;
        reader_advance(r);
    }
    if (reader_peek(r) == 46) { // '.'
        reader_advance(r);
        double frac_scale = 0.1;
        while (r->pos < r->input.len) {
            byte c = r->input[r->pos];
            int d = digit_value(c);
            if (d < 0) {
                break;
            }
            any = true;
            value = value + d * frac_scale;
            frac_scale = frac_scale * 0.1;
            reader_advance(r);
        }
    }
    if (!any) {
        r->failed = true;
        return 0.0;
    }
    if (reader_peek(r) == 101 || reader_peek(r) == 69) { // 'e' / 'E'
        reader_advance(r);
        bool exp_neg = false;
        byte es = reader_peek(r);
        if (es == 45) {
            exp_neg = true;
            reader_advance(r);
        } else if (es == 43) {
            reader_advance(r);
        }
        int exp = 0;
        bool exp_any = false;
        while (r->pos < r->input.len) {
            byte c = r->input[r->pos];
            int d = digit_value(c);
            if (d < 0) {
                break;
            }
            exp_any = true;
            if (exp < 1000000) {
                exp = exp * 10 + d;
            }
            reader_advance(r);
        }
        if (!exp_any) {
            r->failed = true;
            return 0.0;
        }
        if (exp > 400) {
            r->failed = true;
            return 0.0;
        }
        while (exp > 0) {
            if (exp_neg) {
                value = value / 10.0;
            } else {
                value = value * 10.0;
            }
            exp = exp - 1;
        }
    }
    if (neg) {
        return 0.0 - value;
    }
    return value;
}

func reader_read_float(JsonReader^ r) -> float {
    double parsed = reader_read_double(r);
    float result = parsed;
    return result;
}

func reader_read_bool(JsonReader^ r) -> bool {
    reader_skip_ws(r);
    byte![] t = "true";
    byte![] f = "false";
    byte c = reader_peek(r);
    if (c == 116) { // 't'
        if (r->pos + 4 > r->input.len) {
            r->failed = true;
            return false;
        }
        if (r->input[r->pos] != t[0] || r->input[r->pos + 1] != t[1] ||
            r->input[r->pos + 2] != t[2] || r->input[r->pos + 3] != t[3]) {
            r->failed = true;
            return false;
        }
        r->pos = r->pos + 4;
        return true;
    }
    if (r->pos + 5 > r->input.len) {
        r->failed = true;
        return false;
    }
    if (r->input[r->pos] != f[0] || r->input[r->pos + 1] != f[1] ||
        r->input[r->pos + 2] != f[2] || r->input[r->pos + 3] != f[3] ||
        r->input[r->pos + 4] != f[4]) {
        r->failed = true;
        return false;
    }
    r->pos = r->pos + 5;
    return false;
}

// 跳过 JSON 字符串字面量，不解码也不分配。
func reader_skip_string(JsonReader^ r) -> void {
    reader_skip_ws(r);
    if (reader_peek(r) != 34) { // '"'
        r->failed = true;
        return;
    }
    reader_advance(r);
    while (r->pos < r->input.len) {
        byte c = r->input[r->pos];
        if (c == 92) { // '\'
            if (r->pos + 1 >= r->input.len) {
                r->failed = true;
                return;
            }
            r->pos = r->pos + 2;
            continue;
        }
        if (c == 34) {
            reader_advance(r);
            return;
        }
        r->pos = r->pos + 1;
    }
    r->failed = true;
}

func reader_read_string(JsonReader^ r) -> byte![] {
    reader_skip_ws(r);
    if (reader_peek(r) != 34) { // '"'
        r->failed = true;
        byte![] empty = "";
        return empty;
    }
    reader_advance(r);
    long start = r->pos;
    long end = 0 - 1;
    bool has_escape = false;
    long scan = start;
    while (scan < r->input.len) {
        byte c = r->input[scan];
        if (c == 92) { // '\'
            has_escape = true;
            if (scan + 1 >= r->input.len) {
                r->failed = true;
                byte![] empty = "";
                return empty;
            }
            scan = scan + 2;
            continue;
        }
        if (c == 34) {
            end = scan;
            break;
        }
        scan = scan + 1;
    }
    if (end < 0) {
        r->failed = true;
        byte![] empty = "";
        return empty;
    }
    r->pos = end + 1;
    if (!has_escape) {
        return r->input[start..end];
    }

    long max_len = end - start;
    var decoded = new byte[max_len];
    byte![] escs = "\"\\/bfnrtu";
    long si = start;
    long di = 0;
    while (si < end) {
        byte c = r->input[si];
        if (c != 92) {
            decoded[di] = c;
            di = di + 1;
            si = si + 1;
            continue;
        }
        si = si + 1;
        if (si >= end) {
            r->failed = true;
            byte![] empty = "";
            return empty;
        }
        byte esc = r->input[si];
        si = si + 1;
        if (esc == escs[0]) { // \"
            decoded[di] = 34;
            di = di + 1;
        } else if (esc == escs[1]) { // \\
            decoded[di] = 92;
            di = di + 1;
        } else if (esc == escs[2]) { // \/
            decoded[di] = 47;
            di = di + 1;
        } else if (esc == escs[3]) { // \b
            decoded[di] = 8;
            di = di + 1;
        } else if (esc == escs[4]) { // \f
            decoded[di] = 12;
            di = di + 1;
        } else if (esc == escs[5]) { // \n
            decoded[di] = 10;
            di = di + 1;
        } else if (esc == escs[6]) { // \r
            decoded[di] = 13;
            di = di + 1;
        } else if (esc == escs[7]) { // \t
            decoded[di] = 9;
            di = di + 1;
        } else if (esc == escs[8]) { // \uXXXX
            int cp = parse_hex4(r->input, si);
            if (cp < 0) {
                r->failed = true;
                byte![] empty = "";
                return empty;
            }
            si = si + 4;
            if (cp >= 55296 && cp <= 56319) { // 高代理项
                if (si + 6 > end || r->input[si] != 92 ||
                    r->input[si + 1] != escs[8]) {
                    r->failed = true;
                    byte![] empty = "";
                    return empty;
                }
                int low = parse_hex4(r->input, si + 2);
                if (low < 56320 || low > 57343) {
                    r->failed = true;
                    byte![] empty = "";
                    return empty;
                }
                si = si + 6;
                cp = 65536 + (cp - 55296) * 1024 + (low - 56320);
            } else if (cp >= 56320 && cp <= 57343) {
                r->failed = true;
                byte![] empty = "";
                return empty;
            }
            if (cp < 128) {
                decoded[di] = cp;
                di = di + 1;
            } else if (cp < 2048) {
                decoded[di] = 192 + cp / 64;
                decoded[di + 1] = 128 + cp % 64;
                di = di + 2;
            } else if (cp < 65536) {
                decoded[di] = 224 + cp / 4096;
                decoded[di + 1] = 128 + (cp / 64) % 64;
                decoded[di + 2] = 128 + cp % 64;
                di = di + 3;
            } else {
                decoded[di] = 240 + cp / 262144;
                decoded[di + 1] = 128 + (cp / 4096) % 64;
                decoded[di + 2] = 128 + (cp / 64) % 64;
                decoded[di + 3] = 128 + cp % 64;
                di = di + 4;
            }
        } else {
            r->failed = true;
            byte![] empty = "";
            return empty;
        }
    }
    return decoded[0..di];
}

// 枚举从成员名字符串或底层整数值读取；未知成员置失败。
func read_enum<T>(T seed, JsonReader^ r) -> T {
    T result = seed;
    reader_skip_ws(r);
    byte c = reader_peek(r);
    bool matched = false;
    if (c == 34) { // '"'
        byte![] name = reader_read_string(r);
        if (r->failed) {
            return result;
        }
        comptime for (var f : @T.fields) {
            if (!matched && bytes_equal(name, f.name)) {
                result = f.value;
                matched = true;
            }
        }
    } else {
        int raw = reader_read_int(r);
        if (r->failed) {
            return result;
        }
        comptime for (var f : @T.fields) {
            if (!matched && f.value == raw) {
                result = f.value;
                matched = true;
            }
        }
    }
    if (!matched) {
        r->failed = true;
    }
    return result;
}

func reader_skip_value(JsonReader^ r) -> void {
    reader_skip_ws(r);
    byte c = reader_peek(r);
    if (c == 34) { // string
        reader_skip_string(r);
        return;
    }
    if (c == 123 || c == 91) { // '{' / '['
        int depth = 0;
        while (r->pos < r->input.len) {
            byte ch = r->input[r->pos];
            if (ch == 34) {
                reader_skip_string(r);
                if (r->failed) {
                    return;
                }
                continue;
            }
            if (ch == 123 || ch == 91) {
                depth = depth + 1;
            } else if (ch == 125 || ch == 93) {
                depth = depth - 1;
                reader_advance(r);
                if (depth <= 0) {
                    return;
                }
                continue;
            }
            reader_advance(r);
        }
        r->failed = true;
        return;
    }
    while (r->pos < r->input.len) {
        byte ch = r->input[r->pos];
        if (ch == 44 || ch == 125 || ch == 93 || is_ws_byte(ch)) {
            break;
        }
        reader_advance(r);
    }
}

// 扫描数组并返回元素个数，当前位置推进到匹配的 ']' 之后。
func reader_count_array(JsonReader^ r) -> long {
    reader_skip_ws(r);
    if (reader_peek(r) != 91) { // '['
        r->failed = true;
        return 0 - 1;
    }
    reader_advance(r);
    reader_skip_ws(r);
    if (reader_peek(r) == 93) { // ']'
        reader_advance(r);
        return 0;
    }
    long count = 0;
    while (!r->failed) {
        reader_skip_ws(r);
        reader_skip_value(r);
        if (r->failed) {
            return 0 - 1;
        }
        count = count + 1;
        reader_skip_ws(r);
        byte sep = reader_peek(r);
        if (sep == 44) { // ','
            reader_advance(r);
            continue;
        }
        if (sep == 93) { // ']'
            reader_advance(r);
            return count;
        }
        r->failed = true;
        return 0 - 1;
    }
    return 0 - 1;
}

func reader_reset_to_array_start(JsonReader^ r, long start) -> bool {
    r->pos = start;
    reader_skip_ws(r);
    if (reader_peek(r) != 91) {
        r->failed = true;
        return false;
    }
    reader_advance(r);
    return true;
}

// 通用 JSON 数组读取：seed 仅用于从字段/实参推导元素类型 T。
func reader_read_array<T>(T[] seed, JsonReader^ r) -> T[] {
    reader_skip_ws(r);
    long start = r->pos;
    long count = reader_count_array(r);
    if (count < 0) {
        var empty = new T[0];
        return empty;
    }
    if (!reader_reset_to_array_start(r, start)) {
        var empty = new T[0];
        return empty;
    }
    var values = new T[count];
    if (count == 0) {
        reader_skip_ws(r);
        reader_advance(r);
        return values;
    }
    long i = 0;
    while (true) {
        comptime if (@T.name == "byte") {
            values[i] = reader_read_int(r);
        } else {
            comptime if (@T.name == "int") {
                values[i] = reader_read_int(r);
            } else {
                comptime if (@T.name == "long") {
                    values[i] = reader_read_long(r);
                } else {
                    comptime if (@T.name == "double") {
                        values[i] = reader_read_double(r);
                    } else {
                        comptime if (@T.name == "float") {
                            values[i] = reader_read_float(r);
                        } else {
                            comptime if (@T.name == "bool") {
                                values[i] = reader_read_bool(r);
                            } else {
                                comptime if (@T.is_enum) {
                                    T enum_item = values[i];
                                    values[i] = read_enum(enum_item, r);
                                } else {
                                    comptime if (@T.is_slice) {
                                        T nested = values[i];
                                        values[i] = reader_read_array(nested, r);
                                    } else {
                                        T item = values[i];
                                        values[i] = read_object_body(item, r);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        if (r->failed) {
            return values;
        }
        i = i + 1;
        reader_skip_ws(r);
        byte sep = reader_peek(r);
        if (sep == 44) {
            reader_advance(r);
            continue;
        }
        if (sep == 93) {
            reader_advance(r);
            break;
        }
        r->failed = true;
        break;
    }
    return values;
}

func read_object_body<T>(T seed, JsonReader^ r) -> T {
    T result = seed;
    int fieldCount = @T.field_count;
    var seen = new bool[fieldCount];
    int si = 0;
    while (si < fieldCount) {
        seen[si] = false;
        si = si + 1;
    }
    reader_skip_ws(r);
    if (reader_peek(r) != 123) { // '{'
        r->failed = true;
        return result;
    }
    reader_advance(r);
    reader_skip_ws(r);
    bool done = false;
    if (reader_peek(r) == 125) { // '}'
        reader_advance(r);
        done = true;
    }
    while (!r->failed && !done) {
        reader_skip_ws(r);
        byte![] key = reader_read_string(r);
        if (r->failed) {
            return result;
        }
        reader_skip_ws(r);
        if (reader_peek(r) != 58) { // ':'
            r->failed = true;
            return result;
        }
        reader_advance(r);
        reader_skip_ws(r);
        bool matched = false;
        comptime for (var f : @T.fields) {
            comptime if (!f.has_attr("Skip")) {
                bool key_match = bytes_equal(key, f.name);
                comptime if (f.has_attr("JsonField")) {
                    key_match = bytes_equal(key, f.attr_string("JsonField"));
                }
                if (key_match) {
                    matched = true;
                    seen[f.index] = true;
                    comptime if (f.type == typeof(int)) {
                        result.[f] = reader_read_int(r);
                    } else {
                        comptime if (f.type == typeof(long)) {
                            result.[f] = reader_read_long(r);
                        } else {
                            comptime if (f.type == typeof(double)) {
                                result.[f] = reader_read_double(r);
                            } else {
                                comptime if (f.type == typeof(float)) {
                                    result.[f] = reader_read_float(r);
                                } else {
                                    comptime if (f.type == typeof(bool)) {
                                        result.[f] = reader_read_bool(r);
                                    } else {
                                        comptime if (f.type == typeof(byte![])) {
                                            result.[f] = reader_read_string(r);
                                        } else {
                                            comptime if (f.type.is_enum) {
                                                result.[f] = read_enum(result.[f], r);
                                            } else {
                                                comptime if (f.type.is_slice) {
                                                    result.[f] = reader_read_array(result.[f], r);
                                                } else {
                                                    result.[f] = read_object_body(result.[f], r);
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        if (r->failed) {
            return result;
        }
        if (!matched) {
            if (r->strict) {
                r->failed = true;
                return result;
            }
            reader_skip_value(r);
        }
        if (r->failed) {
            return result;
        }
        reader_skip_ws(r);
        byte sep = reader_peek(r);
        if (sep == 44) { // ','
            reader_advance(r);
            continue;
        }
        if (sep == 125) { // '}'
            reader_advance(r);
            done = true;
            break;
        }
        r->failed = true;
        break;
    }
    if (r->strict && !r->failed) {
        comptime for (var f : @T.fields) {
            comptime if (!f.has_attr("Skip")) {
                if (!seen[f.index]) {
                    r->missing_field = true;
                    r->failed = true;
                }
            }
        }
    }
    return result;
}

public func new_json_reader(byte![] input) -> JsonReader^ {
    JsonReader^ r = new JsonReader();
    r->input = input;
    r->pos = 0;
    r->failed = false;
    r->strict = false;
    r->missing_field = false;
    return r;
}

public func new_strict_json_reader(byte![] input) -> JsonReader^ {
    JsonReader^ r = new_json_reader(input);
    r->strict = true;
    return r;
}

public func from_json_reader<T>(T seed, JsonReader^ r) -> T {
    return read_object_body(seed, r);
}

public func from_json<T>(T seed, byte![] input) -> T {
    JsonReader^ r = new_json_reader(input);
    return from_json_reader(seed, r);
}

public func from_json_strict<T>(T seed, byte![] input) -> T {
    JsonReader^ r = new_strict_json_reader(input);
    return from_json_reader(seed, r);
}

public func json_reader_failed(JsonReader^ r) -> bool {
    return r->failed;
}

public func json_reader_missing_field(JsonReader^ r) -> bool {
    return r->missing_field;
}
