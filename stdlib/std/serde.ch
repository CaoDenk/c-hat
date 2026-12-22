module std.serde;

// 基于静态反射的 JSON 序列化/反序列化。
// 支持字段类型：int / long / bool / byte![] / byte[] / int[] / long[] / bool[] / 嵌套 struct。
// byte![] 编码为 JSON 字符串，其余切片编码为 JSON 数组。
// [Skip] 字段会被跳过（需先声明 attribute Skip {}）；未知字段会被跳过。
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
}

public func json_writer(byte[] data, long capacity) -> JsonWriter {
    return JsonWriter(data, capacity, 0, false, true);
}

public func json_reader(byte![] input) -> JsonReader {
    return JsonReader(input, 0, false);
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

func write_byte_array(JsonWriter& w, byte[] values) -> void {
    writer_put_byte(&w, 91); // '['
    long i = 0;
    while (i < values.len) {
        write_array_prefix(&w, i == 0);
        writer_put_byte_value(&w, values[i]);
        i = i + 1;
    }
    writer_put_byte(&w, 93); // ']'
}

func write_int_array(JsonWriter& w, int[] values) -> void {
    writer_put_byte(&w, 91);
    long i = 0;
    while (i < values.len) {
        write_array_prefix(&w, i == 0);
        writer_put_int(&w, values[i]);
        i = i + 1;
    }
    writer_put_byte(&w, 93);
}

func write_long_array(JsonWriter& w, long[] values) -> void {
    writer_put_byte(&w, 91);
    long i = 0;
    while (i < values.len) {
        write_array_prefix(&w, i == 0);
        writer_put_long(&w, values[i]);
        i = i + 1;
    }
    writer_put_byte(&w, 93);
}

func write_bool_array(JsonWriter& w, bool[] values) -> void {
    writer_put_byte(&w, 91);
    long i = 0;
    while (i < values.len) {
        write_array_prefix(&w, i == 0);
        writer_put_bool(&w, values[i]);
        i = i + 1;
    }
    writer_put_byte(&w, 93);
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
            writer_put_json_string(&w, f.name);
            writer_put_byte(&w, 58); // ':'
            comptime if (f.type == typeof(int)) {
                writer_put_int(&w, value.[f]);
            } else {
                comptime if (f.type == typeof(long)) {
                    writer_put_long(&w, value.[f]);
                } else {
                    comptime if (f.type == typeof(bool)) {
                        writer_put_bool(&w, value.[f]);
                    } else {
                        comptime if (f.type == typeof(byte![])) {
                            writer_put_json_string(&w, value.[f]);
                        } else {
                            comptime if (f.type == typeof(byte[])) {
                                write_byte_array(&w, value.[f]);
                            } else {
                                comptime if (f.type == typeof(int[])) {
                                    write_int_array(&w, value.[f]);
                                } else {
                                    comptime if (f.type == typeof(long[])) {
                                        write_long_array(&w, value.[f]);
                                    } else {
                                        comptime if (f.type == typeof(bool[])) {
                                            write_bool_array(&w, value.[f]);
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

func reader_read_byte_array(JsonReader^ r) -> byte[] {
    reader_skip_ws(r);
    long start = r->pos;
    long count = reader_count_array(r);
    if (count < 0) {
        var empty = new byte[0];
        return empty;
    }
    if (!reader_reset_to_array_start(r, start)) {
        var empty = new byte[0];
        return empty;
    }
    var values = new byte[count];
    if (count == 0) {
        reader_skip_ws(r);
        reader_advance(r);
        return values;
    }
    long i = 0;
    while (true) {
        int value = reader_read_int(r);
        if (r->failed) {
            return values;
        }
        values[i] = value;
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

func reader_read_int_array(JsonReader^ r) -> int[] {
    reader_skip_ws(r);
    long start = r->pos;
    long count = reader_count_array(r);
    if (count < 0) {
        var empty = new int[0];
        return empty;
    }
    if (!reader_reset_to_array_start(r, start)) {
        var empty = new int[0];
        return empty;
    }
    var values = new int[count];
    if (count == 0) {
        reader_skip_ws(r);
        reader_advance(r);
        return values;
    }
    long i = 0;
    while (true) {
        int value = reader_read_int(r);
        if (r->failed) {
            return values;
        }
        values[i] = value;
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

func reader_read_long_array(JsonReader^ r) -> long[] {
    reader_skip_ws(r);
    long start = r->pos;
    long count = reader_count_array(r);
    if (count < 0) {
        var empty = new long[0];
        return empty;
    }
    if (!reader_reset_to_array_start(r, start)) {
        var empty = new long[0];
        return empty;
    }
    var values = new long[count];
    if (count == 0) {
        reader_skip_ws(r);
        reader_advance(r);
        return values;
    }
    long i = 0;
    while (true) {
        long value = reader_read_long(r);
        if (r->failed) {
            return values;
        }
        values[i] = value;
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

func reader_read_bool_array(JsonReader^ r) -> bool[] {
    reader_skip_ws(r);
    long start = r->pos;
    long count = reader_count_array(r);
    if (count < 0) {
        var empty = new bool[0];
        return empty;
    }
    if (!reader_reset_to_array_start(r, start)) {
        var empty = new bool[0];
        return empty;
    }
    var values = new bool[count];
    if (count == 0) {
        reader_skip_ws(r);
        reader_advance(r);
        return values;
    }
    long i = 0;
    while (true) {
        bool value = reader_read_bool(r);
        if (r->failed) {
            return values;
        }
        values[i] = value;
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
    reader_skip_ws(r);
    if (reader_peek(r) != 123) { // '{'
        r->failed = true;
        return result;
    }
    reader_advance(r);
    reader_skip_ws(r);
    if (reader_peek(r) == 125) { // '}'
        reader_advance(r);
        return result;
    }
    while (!r->failed) {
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
                if (bytes_equal(key, f.name)) {
                    matched = true;
                    comptime if (f.type == typeof(int)) {
                        result.[f] = reader_read_int(r);
                    } else {
                        comptime if (f.type == typeof(long)) {
                            result.[f] = reader_read_long(r);
                        } else {
                            comptime if (f.type == typeof(bool)) {
                                result.[f] = reader_read_bool(r);
                            } else {
                                comptime if (f.type == typeof(byte![])) {
                                    result.[f] = reader_read_string(r);
                                } else {
                                    comptime if (f.type == typeof(byte[])) {
                                        result.[f] = reader_read_byte_array(r);
                                    } else {
                                        comptime if (f.type == typeof(int[])) {
                                            result.[f] = reader_read_int_array(r);
                                        } else {
                                            comptime if (f.type == typeof(long[])) {
                                                result.[f] = reader_read_long_array(r);
                                            } else {
                                                comptime if (f.type == typeof(bool[])) {
                                                    result.[f] = reader_read_bool_array(r);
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
            break;
        }
        r->failed = true;
        break;
    }
    return result;
}

public func new_json_reader(byte![] input) -> JsonReader^ {
    JsonReader^ r = new JsonReader();
    r->input = input;
    r->pos = 0;
    r->failed = false;
    return r;
}

public func from_json_reader<T>(T seed, JsonReader^ r) -> T {
    return read_object_body(seed, r);
}

public func from_json<T>(T seed, byte![] input) -> T {
    JsonReader^ r = new_json_reader(input);
    return from_json_reader(seed, r);
}

public func json_reader_failed(JsonReader^ r) -> bool {
    return r->failed;
}
