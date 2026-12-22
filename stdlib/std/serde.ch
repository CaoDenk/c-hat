module std.serde;

// 基于静态反射的 JSON 序列化/反序列化 v1。
// 支持字段类型：int / long / bool / byte![] / 嵌套 struct。
// [Skip] 字段会被跳过（需先声明 attribute Skip {}）；未知字段会被跳过。
// 反序列化字符串目前为零拷贝视图，跳过转义但不会反转义。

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
    byte![] punct = "\"\\\n\r\t";
    byte quote = punct[0];
    byte backslash = punct[1];
    byte newline = punct[2];
    byte carriage = punct[3];
    byte tab = punct[4];
    writer_put_byte(&w, quote);
    long i = 0;
    while (i < text.len) {
        byte c = text[i];
        if (c == quote) {
            writer_put_token(&w, "\\\"");
        } else if (c == backslash) {
            writer_put_token(&w, "\\\\");
        } else if (c == newline) {
            writer_put_token(&w, "\\n");
        } else if (c == carriage) {
            writer_put_token(&w, "\\r");
        } else if (c == tab) {
            writer_put_token(&w, "\\t");
        } else {
            writer_put_byte(&w, c);
        }
        i = i + 1;
    }
    writer_put_byte(&w, quote);
}

func write_object_body<T>(T value, JsonWriter& w) -> void {
    bool outer_first = w.first_field;
    byte![] punct = "{,:}";
    writer_put_byte(&w, punct[0]);
    w.first_field = true;
    comptime for (var f : @T.fields) {
        comptime if (!f.has_attr("Skip")) {
            if (w.first_field) {
                w.first_field = false;
            } else {
                writer_put_byte(&w, punct[1]);
            }
            writer_put_json_string(&w, f.name);
            writer_put_byte(&w, punct[2]);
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
                            write_object_body(value.[f], &w);
                        }
                    }
                }
            }
        }
    }
    writer_put_byte(&w, punct[3]);
    w.first_field = outer_first;
}

public func to_json<T>(T value, JsonWriter& writer) -> void {
    writer.first_field = true;
    write_object_body(value, &writer);
    if (writer.length < writer.capacity) {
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
    byte![] ws = " \n\r\t";
    int i = 0;
    while (i < 4) {
        if (c == ws[i]) {
            return true;
        }
        i = i + 1;
    }
    return false;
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
    byte![] punct = "-";
    bool neg = false;
    if (reader_peek(r) == punct[0]) {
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
    byte![] punct = "-";
    bool neg = false;
    if (reader_peek(r) == punct[0]) {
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
    byte![] punct = "tf";
    byte![] t = "true";
    byte![] f = "false";
    byte c = reader_peek(r);
    if (c == punct[0]) {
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

func reader_read_string(JsonReader^ r) -> byte![] {
    reader_skip_ws(r);
    byte![] punct = "\"\\";
    byte quote = punct[0];
    byte backslash = punct[1];
    if (reader_peek(r) != quote) {
        r->failed = true;
        byte![] empty = "";
        return empty;
    }
    reader_advance(r);
    long start = r->pos;
    while (r->pos < r->input.len) {
        byte c = r->input[r->pos];
        if (c == backslash) {
            r->pos = r->pos + 2;
            continue;
        }
        if (c == quote) {
            long end = r->pos;
            reader_advance(r);
            return r->input[start..end];
        }
        r->pos = r->pos + 1;
    }
    r->failed = true;
    byte![] empty = "";
    return empty;
}

func reader_skip_value(JsonReader^ r) -> void {
    reader_skip_ws(r);
    byte![] punct = "\"{}[]:, ";
    byte quote = punct[0];
    byte c = reader_peek(r);
    if (c == quote) {
        byte![] ignored = reader_read_string(r);
        return;
    }
    if (c == punct[1] || c == punct[3]) {
        int depth = 0;
        while (r->pos < r->input.len) {
            byte ch = r->input[r->pos];
            if (ch == quote) {
                byte![] ignored = reader_read_string(r);
                continue;
            }
            if (ch == punct[1] || ch == punct[3]) {
                depth = depth + 1;
            } else if (ch == punct[2] || ch == punct[4]) {
                depth = depth - 1;
                reader_advance(r);
                if (depth <= 0) {
                    return;
                }
                continue;
            }
            reader_advance(r);
        }
        return;
    }
    while (r->pos < r->input.len) {
        byte ch = r->input[r->pos];
        if (ch == punct[5] || ch == punct[6] || ch == punct[2] || ch == punct[4] || is_ws_byte(ch)) {
            break;
        }
        reader_advance(r);
    }
}

func read_object_body<T>(T seed, JsonReader^ r) -> T {
    T result = seed;
    byte![] punct = "{}:,";
    reader_skip_ws(r);
    if (reader_peek(r) != punct[0]) {
        r->failed = true;
        return result;
    }
    reader_advance(r);
    reader_skip_ws(r);
    if (reader_peek(r) == punct[1]) {
        reader_advance(r);
        return result;
    }
    while (!r->failed) {
        reader_skip_ws(r);
        byte![] key = reader_read_string(r);
        reader_skip_ws(r);
        if (reader_peek(r) != punct[2]) {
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
                                    result.[f] = read_object_body(result.[f], r);
                                }
                            }
                        }
                    }
                }
            }
        }
        if (!matched) {
            reader_skip_value(r);
        }
        reader_skip_ws(r);
        byte sep = reader_peek(r);
        if (sep == punct[3]) {
            reader_advance(r);
            continue;
        }
        if (sep == punct[1]) {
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

