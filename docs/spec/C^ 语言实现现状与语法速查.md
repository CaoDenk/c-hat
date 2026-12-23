# C^ 语言实现现状与语法速查

> 本文以**当前编译器实现**为准，不是未来设计稿。
> 规范/设计文档里的示例如果与本文冲突，以本文和测试代码为准。
> 目的：避免“文档写了一套、parser 认另一套、codegen 只认第三套”。

最后更新：2026-11-01

> **设计评审进行中**：核心设计决策已确认，正在按阶段落地。
> 已确认决策：[设计决策-2026-10-31](../design/设计决策-2026-10-31.md)
> ADR 草案：[008 类型与代码生成边界](../choose/008_类型与代码生成边界.md)、[009 内存与资源模型](../choose/009_内存与资源模型.md)、[010 OOP 派发模型](../choose/010_OOP派发模型.md)、[011 错误处理模型](../choose/011_错误处理模型.md)、[012 未初始化变量与 late 语义](../choose/012_未初始化变量与late语义.md)、[013 语法 canonical form](../choose/013_语法canonical form.md)、[014 模块 ABI 与标准库](../choose/014_模块ABI与标准库.md)、[015 编译器运行时与标准库边界](../choose/015_编译器运行时与标准库边界.md)、[016 数组/切片/元组值语义](../choose/016_数组切片与元组值语义.md)、[017 泛型与 concept 模型](../choose/017_泛型与concept模型.md)、[018 FFI 与 ABI 细节](../choose/018_FFI与ABI细节.md)、[019 反射/comptime/协程范围](../choose/019_反射comptime与协程范围.md)、[020 工具链/构建/包管理](../choose/020_工具链构建与包管理.md)
> 设计冻结清单：[设计冻结清单](../design/设计冻结清单.md)
> 评审草案：
> - [设计评审：类型与代码生成边界](../design/设计评审-类型与代码生成边界.md)
> - [设计评审：内存与资源模型](../design/设计评审-内存与资源模型.md)
> 未落地前，新增语法/高级特性默认冻结。

---

## 1. 入口与函数

```c^
func add(int a, int b) -> int {
    return a + b;
}

func main() -> int {
    return add(20, 22);
}
```

- 函数声明统一用 `func`，返回类型后置：`-> T`。
- 表达式函数体：`func f(int x) -> int => x * 2;`
- 无返回值时写 `-> void`，或省略返回类型。
- 当前**没有**内建 `print` / `println`。要么 `extern "C"` 调 `puts`/`printf`，要么导入标准库模块。

```c^
extern "C" {
    func puts(byte!^ s) -> int;
}

func main() -> int {
    puts("hello");
    return 0;
}
```

## 2. 类、构造、析构、继承

### 2.1 构造函数与类同名

构造函数**不是** `func init`，而是和类同名。下面两种写法 parser 都接受，推荐第一种：

```c^
class Person {
public:
    string name;
    int age;

    // 推荐：无 func，类名即构造函数
    Person(string n, int a) {
        name = n;
        age = a;
    }

    // 也接受：显式 func + 类名
    func Person() {
        name = "Unknown";
        age = 0;
    }
}
```

- 构造函数不能写返回类型。
- 构造函数可以重载（参数列表不同）。
- `new Person("Alice", 30)` 会查找 `Person` 的构造函数。
- class 字段会在构造函数体之前按声明顺序调用默认构造函数，支持多维数组字段。
- class 字段支持显式初始化器 `int x = 40;`，在构造函数体之前执行。
- 字段或基类需要默认构造而类没有显式构造函数时，会自动合成构造函数。

### 2.2 析构函数是 `~ClassName()`

```c^
class Resource {
    void^ handle;

public:
    Resource() {
        handle = allocate_resource();
    }

    ~Resource() {
        if (handle != null) {
            free_resource(handle);
            handle = null;
        }
    }
}
```

- 析构函数必须写 `~` + 类名，不能写匿名 `~ { ... }`。
- 析构函数不能有返回类型，也不能有参数。

### 2.3 继承与基类调用

```c^
class Animal {
public:
    string name;
    Animal(string n) { name = n; }
    func speak() -> void { }
}

class Dog : Animal {
public:
    Dog(string n) : base(n) { }   // 基类构造用 base(...)

    override func speak() -> void {
        base.speak();              // 基类成员用 base.
    }
}
```

- 继承写 `: Base`，**不写** `: public Base`。
- 基类构造调用写 `: base(args)`；`super` 已移除。
- 访问基类成员写 `base.member` / `base.method()`。
- 多接口：`class Shape : Drawable, Resizable { ... }`。

### 2.4 成员函数与 `self`

`self` 是隐式注入的，可以省略；也可以显式写 `self` / `self!`：

```c^
class Counter {
    int value;

public:
    func inc() -> void { value += 1; }          // 隐式 self
    func get(self!) -> int => self.value;       // 只读 self
}
```

- `self`：可变接收者（默认）。
- `self!`：只读接收者，已强制检查：禁止修改 `self` 字段/元素、复合赋值，以及把 `self` 成员取可变引用/地址传给可变 `T&` 参数；只读访问仍正常。
- `self~`：移动接收者 v1（experimental）：调用点必须是可移动的普通变量；调用后接收者进入 moved 状态并关闭调用方自动析构 flag，方法返回/清理时自动析构接收者一次；`self~` 方法间可转发 `self`；`let`/const/只读 `self!` 与非 `self~` 方法中的 `self` 均拒绝。
- **`this` 不是 C^ 关键字**：源码中的 `this` 会被当作普通标识符，通常报“未声明标识符”；请统一写 `self`。
- 只读方法也可以写成参数列表后的 `!`：`func length()! -> int`。
- `get` / `set` 是属性关键字，普通方法不要叫 `get` / `set`；用 `get_value` / `set_value`。

## 3. 变量与类型

```c^
var x = 10;          // 可变，类型推导
let y = 20;          // 不可重绑定
const int N = 32;    // 编译期常量
late File file;      // 延迟初始化

int[5] arr = [1, 2, 3, 4, 5];   // 固定数组，字面量用 []
int[] slice = arr;              // 切片
int![] ro = arr;                // 只读切片
int^ ptr = ^x;                  // 非空指针，取地址用 ^
int& ref = x;                   // 引用
string? maybe = null;           // 可空类型（如果解析器已支持该写法）
```

- 数组字面量只支持 `[...]`，**不支持** `{1, 2, 3}` 作为数组字面量。
- `int[5]` 是固定长度数组；`int[]` 是切片；`int![]` 是只读切片。
- 只读只能“加”，不能“去”：`T[] -> T![]` 合法；`T![] -> T[]` 应当被拒绝。
- 字符串字面量的类型是 `literalview`；它可以转成 `byte!^` / `byte![]`，**不能**转成可写 `byte^` / `byte[]`。

## 4. 堆内存

```c^
int^ p = new int(42);
Point^ pt = new Point(1.0, 2.0);
int[] arr = new int[10];

delete p;
delete[] arr;
```

- 单对象 `new T(...)` 返回 `T^`。
- 数组 `new T[n]` 返回 `T[]`。
- `delete[]` 已在 parser/AST 中支持；建议数组统一写 `delete[]`。

## 5. 控制流

### 5.1 if / while / for

```c^
if (x > 0) { ... } else { ... }

while (running) { ... }

for (int i = 0; i < 10; i++) { ... }
```

### 5.2 foreach

```c^
foreach (var item : items) {
    // ...
}

foreach (var i : 0..10) {   // 0..9，半开
    // ...
}

foreach (var i : 0..=10) {  // 0..10，闭区间
    // ...
}
```

- 当前关键字是 `foreach`，分隔符是 `:`。
- **不是** `for (var x : ...)`，也**不是** `for (var x in ...)`。
- `foreach` 的 `a..b` 与切片 `arr[a..b]` 都按**半开区间**处理（不包含 `b`）。
- `a..=b` 是**闭区间**（包含 `b`），`foreach` 和切片都支持。

### 5.3 match

match 同时支持**语句**和**表达式**：

```c^
match (code) {
    200 => { puts("OK"); }
    404 => { puts("Not Found"); }
    _   => { puts("Unknown"); }
}

var doubled = match (n) {
    0            => 10,
    1 | 2        => 20,
    k if k > 10  => k * 2,
    _            => -1
};
```

- 模式直接写，不加 `case`。
- 默认分支是 `_`，不是 `default`。
- 支持整数字面量、字符串字面量、布尔/字符/null、标识符绑定、`_`、守卫 `if`。
- 语句分支体是 `{ ... }` 或一条以 `;` 结尾的语句；表达式分支体必须是单个表达式（写成 `pattern => expr`，不能带 `{}` 或 `;`）。
- 支持 `p1 | p2 | ...` 多模式（任一备选命中即可，可与 `if` 守卫组合；绑定模式不能与 `|` 混用）。
- 支持结构解构 `Point(x, 0)` / `Point(_, y)`（按字段声明顺序，字段模式可为绑定、通配符、字面量/枚举、嵌套结构模式，如 `Segment(Point(0, 0), Point(x, y))`，字段内字面量/枚举多模式 `Point(0 | 1, y)`，以及整个结构模式之间的多模式 `Point(0, 0) | Point(1, 1)`；含绑定的结构模式不能与 `|` 混用）。
- match 表达式要求所有 arm 类型兼容（数值 arm 可按 `int < float < double` 自动提升到更宽类型），且至少有一个无守卫的兜底 arm（`_` 或裸标识符绑定）；arm 不能返回 `void`。结果以值形式返回，可用于 `return`、赋值、运算或函数实参。

## 6. 泛型

```c^
func max<T>(T a, T b) -> T where Comparable<T> {
    return a > b ? a : b;
}

class Box<T> {
    T value;
}

func main() -> int {
    return max<int>(1, 2);
}
```

- 类型参数写在**函数名/类名之后**：`func foo<T>`、`class Box<T>`。
- **不是** `func<T> foo(...)`。
- 关联类型用 `T.Item`，不是 `T::Item`。
- 泛型函数/类在调用点做单态化：`id<int>` 生成 `id__int`，`Box<int>` 生成 `Box__int`。
- 支持显式类型实参；也支持按形参类型模式推导（如 `id(42)`、`first(a)` 从 `T[]` 推导元素类型；模板参数不必位于第 i 个实参位置，支持 `T` / `T[]` / `T![]` / `T^` / `T&` 等模式）。
- `concept X<T> = requires (T a, T b) { { a + b } -> T; };` 已能解析并参与检查。
- 泛型结构体也支持单态化：`struct Point<T>` → `Point__int`，字段/方法可用。
- 类声明上的 `where` 约束会在实例化时检查，例如 `class Box<T> where Comparable<T>`。
- 泛型类显式值构造 `Box<int>(42)` 与省略类型参数构造 `Box(42)`（从构造函数参数反推 T，可配合 `let b = Box(42);` 或 `Box<int> b = Box(42);`；支持嵌套 `Box(Box(42))`）均已可用；也可继续使用 `new Box<int>(...)`。嵌套泛型 `Box<Box<int>>` 通过拆分 `>>` 支持；泛型结构体同样支持从构造参数反推（`let p = Point(40, 2);`）。
- 限制：
  - concept 检查目前覆盖常见内置概念和 requires 中的二元运算/成员方法；关联类型、嵌套 requires、复杂表达式还不完整。
  - 推导按形参类型模式匹配，不根据返回类型/上下文推导；复杂嵌套泛型类型拆解仍有限。

## 7. 模块与 FFI

```c^
module app.main;

import std.io.Console;
public import std.core.Types;

extern "C" {
    func puts(byte!^ s) -> int;
}
```

- 模块声明：`module a.b.c;`
- 导入：`import a.b.c;`，别名 `import a.b.c as x;`
- 导出：`public import ...`
- C 互操作：`extern "C" { ... }`

## 8. 已实现 / 未实现（重要）

> 下面的“端到端”指 `--run` 或“生成 .o → 链接 → 运行”实际跑通，不只是 parser/semantic 单元测试通过。

### 端到端可用（2026-10-31 实测）

- 函数定义/调用（整数参数）、`return`
- 引用参数 `T&` / `T!&`、局部引用、`&x` 取地址、通过引用读写
- `out T&` 初始化引用：标量、固定数组；调用点 `fill(&a)`，正常返回后标记实参已初始化
- 变量声明、算术/比较/逻辑表达式；`&&` / `||` 支持短路求值；非 `late` 局部变量必须初始化
- 顶层 `var` 全局变量支持字面量初始化、读取和赋值
- `late`：仅限局部变量、必须有显式类型、不能带初始化器；`late let int x;` 通过 out 首次初始化；初始化检查是变量级
- `T x = T(...)` 直接构造到 `x`；`late T t; t = T(...)` 首次赋值直接构造到预留存储
- 顶层函数和非虚 class 方法返回 class 时使用隐藏 sret 返回槽；`T x = factory()`、`late T t; t = factory()` 可直接构造到目标存储
- 非虚 class 方法的 sret 返回也支持直接传入变量或 late 存储
- virtual/override 方法和接口方法返回 class 时也使用 sret 间接调用
- virtual/interface 方法返回值赋给变量或 late 存储时，返回槽直接使用目标存储
- `return T(...)` 在 sret 函数中直接构造到返回槽
- `sizeof(Type)`：编译期返回 `long` 类型大小（含固定数组/POD struct）
- 数组字面量 `[...]`：固定数组上下文生成真正的数组值；切片上下文生成视图
- 重复数组字面量 `[value; N]`：N 支持整数常量表达式（字面量、`const int` 标识符及算术/位运算折叠），批量初始化标量/指针元素（大 N 生成循环）；固定数组长度 `int[N]` 同样支持常量整数表达式
- 固定数组下标读写、数组复制初始化、数组整体赋值、按值传参；数组实参传给 `T[]` 形参时自动构造切片视图
- 字符串字面量可传给 `byte![]` 形参（按 NUL 终止计算长度）
- 数组/切片属性 `.len` / `.ptr`；`.len` 类型为 `long`，切片 ABI 长度字段为 `long`，固定数组 `.ptr` 取原数组存储地址（支持左值写入和实参传出，不再复制临时数组），切片区间 `a[start..end]` / `a[start..=end]`
- 数组变量赋予切片时保留 backing array 别名；支持 `out int[]&` 初始化切片描述符
- `new T[n]` 返回切片、支持运行时整数 n，`delete[]` 释放底层数组（动态长度本次修复）
- 元组下标 `t[N]`、解构、作为函数参数/返回值（本次修复）；命名元组字段访问 `(int x, int y) p = (1, 2); p.x; p.x = 3;` 已支持读写
- `if/else`
- `while` / `for` / `do-while`（`do-while` 本次修复）
- `goto` / label（本次修复）
- 枚举成员访问 `Color.Green` / `Color::Green`（本次修复）
- `+=` / `-=` / `*=` / `++` / `--`（本次修复）
- `extern "C"` 调用 libc（如 `puts`）
- `import` 模块递归加载并合并到主程序；支持限定函数/变量访问 `A.foo()` / `A.g` 和别名 `X.foo()`（基础 whole-program 模式，无独立模块 ABI）
- 标准库模块已可导入并测试：`std.core`（min/max/abs/clamp）、`std.core.Types`、`std.math.basic`、`std.mem`（zero/copy/fill/equal）、`std.string`（length/equal/find/starts_with/ends_with）、`std.io.Console`（println/print_int/println_int/print_bool/print_long/println_long/print_double/println_double）、`std.text`（字符串插值 Handler 协议默认实现 `TextHandler`：`append_literal` + `append_value_int/long/char/bool/string/bytes/float/double` + `result()`，通过 `extension string` 的静态 `operator "$"(literal_len, hole_count)` 接入 1024 字节缓冲文本拼接；浮点经 `snprintf("%g")` 格式化，布尔经 `append_literal` 写入）、`std.serde`（静态反射 JSON 序列化/反序列化：`JsonWriter` / `json_writer` / `to_json` / `json_writer_matches`、`JsonReader` / `new_json_reader` / `new_strict_json_reader` / `from_json` / `from_json_reader` / `from_json_strict` / `json_reader_failed` / `json_reader_missing_field`；支持 `int` / `long` / `float` / `double` / `bool` / `byte![]` / 枚举 / `T[]`（含结构体数组与枚举数组）/ 嵌套 struct，`[Skip]`，默认跳过未知字段，严格模式拒绝未知字段并要求所有未跳过字段存在（缺失字段置 `missing_field` 与 `failed`），支持 `[JsonField("wire_name")]` 自定义 JSON 键名；枚举字段与枚举数组元素序列化为成员名字符串，反序列化同时接受成员名与枚举底层整数值，未知成员置失败；`float`/`double` 写出裁剪尾随零的最多 9 位小数并支持读取小数与指数形式（NaN 或绝对值 >= 1e18 置失败）；`byte![]` 为 JSON 字符串且写出转义控制字符，读取支持标准转义与 `\uXXXX` 代理对解码，有转义时堆上解码、无转义保持零拷贝视图；其它切片经泛型 `write_array<T>` / `reader_read_array<T>` 写出为 JSON 数组，支持结构体元素与递归嵌套数组（如 `int[][]` / `Point[][]`），解析时按运行时长度分配）
- `new T(args)` 会把构造参数传给构造函数（本次修复）
- 类方法调用 `p.m()` / `p->m()`、裸字段名与 `self.x` 访问（本次修复）
- 属性 getter/setter：`public get x -> T` / `public set x(value: T)`（本次修复）
- 单继承：基类字段布局、`: base(...)`、`override`、继承方法调用；`virtual` / `override` 方法通过 vptr + vtable 动态派发；接口指针按固定接口槽位动态派发
- `static` 成员变量与静态方法：`Counter.count` / `Counter.method()`（本次修复）
- 显式 `delete` 调用析构函数；`virtual ~ClassName()` 通过 vtable 派发
- 派生类析构函数在函数体结束后自动调用基类析构函数
- 带析构函数的类会在析构时逆序析构 class 类型字段
- 类字段或基类需要析构而类没有显式析构函数时，会自动合成析构函数
- 固定数组 class 字段按元素逆序逐个析构，支持多维数组字段
- 栈上 class 值在块退出、return、throw 时自动析构；`late` 对象整体赋值后也注册析构
- 固定数组元素按逆序自动析构；`[C(x), ...]` 数组字面量与 lambda 捕获已区分
- `new C[n]` 对带默认构造的 class 逐元素构造，`delete[]` 逐元素析构
- defer 与析构共用注册序列，严格按注册顺序 LIFO 执行
- 结构体字段赋值/读取 `p.x = 7; return p.x;`
- POD struct 值构造 `P(40, 2)` / 泛型结构体值构造 `Point<int>(40, 2)`
- `match`：整数/字符/布尔/字符串、`_` 默认、`if` 守卫、标识符绑定、结构解构与多模式；支持 match 语句和 match 表达式（要求兼容返回类型和兜底 arm，数值结果按更宽类型提升）；语义分析会检查守卫类型、绑定作用域和基础模式类型
- `foreach`：数组、切片、`a..b` / `a..=b` 范围、可选的 index 变量
- `try/catch/throw`：基础抛出/捕获、跨函数抛出、嵌套 try、`catch (...)`、按类型顺序匹配 catch、未匹配继续向外抛；catch 外 defer/析构不会被提前执行（本版为 setjmp/longjmp 实现）
- `defer`：块级作用域；支持表达式和多语句块；正常块退出、return、throw 时按 LIFO 执行；含 defer 的中间函数也会在异常穿过时执行清理
- 泛型函数单态化：`id<int>` / `max_of(40, 42)` / `first(a)` / 递归泛型；隐式推导按形参类型模式匹配（`T` 不必位于第 i 个实参位置，支持 `T[]`/`T![]`/`T^`/`T&` 解包）
- 泛型类单态化：`Box<int>` / `Box<double>`（字段、构造、方法、类级 `where`、显式/隐式值构造 `Box<int>(42)` / `Box(42)`、嵌套泛型 `Box<Box<int>>`）
- 泛型结构体单态化：`Point<int>` / `Pair<int, double>`（字段、方法、值构造 `Point<int>(...)`）
- concept 检查：`Addable` / `Comparable` 等内置概念，以及自定义 `requires` 的基础能力检查

### 只有 parser/semantic 覆盖，codegen 仍不完整

| 功能 | 现状 |
|---|---|
| `defer` | 块级作用域，语义以 C26 defer TS 25755 为基线：正常退出、return、throw、break、continue、goto 跳出块时执行本层 defer；支持 `defer expr;`、`defer { ... }` 与嵌套 defer（在 deferred block 结束时递归 LIFO）；defer 体内禁止逃出 deferred block 的 return/break/continue/goto/throw，但允许 defer 内部循环自己的 break/continue；禁止 goto 跳入 defer 语句体或其后作用域；if/循环/match 的无花括号子语句按独立块处理；goto 清理按作用域栈 LCA 计算（兄弟块跳转正确清理）；同块 goto 回跳到 defer 之前按词法位置区间识别被离开的 defer 并在 goto 点立即执行，符合 C26 时机（清理代码已按作用域树共享为 `ret.cleanup` 与每层循环的 `loop.*.cleanup`） |
| `out T&` | 已实现标量/固定数组/POD struct/普通 class、带析构对象、late let 首次初始化及 return 路径检查；FFI out 待扩展 |
| `[value; N]` | 已实现整数常量 N（字面量、`const int` 与常量算术表达式）；支持标量/指针、struct/class/tuple、嵌套固定数组 `[[...]; N]` 等元素。表达式以标识符/二元表达式开头时不会被误判为 lambda 捕获列表；嵌套数组逐元素递归初始化；class 构造调用逐元素构造（每个元素独立拥有对象并逐元素析构），带拷贝构造的可寻址值逐元素拷贝构造，不再只求值一次后按位复制 |
| `late` 数组整体赋值 | 已实现：整体赋值/批量初始化后可用；逐元素写入仍报未初始化 |
| `comptime { ... }` 块 | 已可解析并执行；普通块当前仍按运行时语句生成，不作为稳定语义承诺 |
| `comptime if (const_expr)` | 语义阶段常量折叠，只分析/生成选中分支，未选分支不参与语义检查与 codegen；条件必须为常量布尔表达式（字面量、`const bool`、整数常量比较/逻辑运算、字段/方法名字符串比较、`@T.name` / `field.type.name` 字符串比较及 `@T.is_*` 类型谓词） |
| `comptime for` | 语义阶段展开为独立迭代块 `{ const int i = k; body }`；普通计数循环要求 init 为常量整数变量声明、条件可常量求值、update 支持 `i = expr`、复合赋值与 `i++/++i/i--/--i`；范围 foreach 支持 `comptime for (let i : a..b)` / `..=` 与 `comptime foreach (var idx, var v : a..b)`（可带索引变量），上下界须为常量整数表达式；上限 4096 次；展开后 `comptime if` 可读取当轮常量循环变量。支持作用于 comptime 循环的 `break/continue`（通过每轮运行时保护标志与包装 do-while 实现，不影响嵌套运行时/嵌套 comptime 循环自身的跳转）。支持 `comptime for (var x : pack)` / `comptime foreach (var idx, var x : pack)` 遍历具名变参 pack（语义单态化阶段展开，支持嵌套遍历与循环内 `break/continue`）；反射元组遍历，以及 `@T.fields.map(...)` / `@T.fields.reduce(...)` 元编程管道 |
| 编译期反射元数据 `@T.xxx` | `@T.size` / `@T.align` / `@T.field_count` / `@T.method_count` / `@T.name` / `@T.is_struct` / `@T.is_class` / `@T.is_enum` / `@T.is_primitive` / `@T.is_integer` / `@T.is_float` / `@T.is_pointer` / `@T.is_reference` / `@T.is_nullable` / `@T.is_slice` 在语义期（供泛型单态化后的 `comptime if`）与 codegen 直接折叠为常量；基础类型的 `@T.name` 也可折叠；同时支持 `@typeof(expr).xxx` 与 `@T.field_count()` 调用形态 |
| 编译期反射元组 `@T.fields` / `@T.methods`、`@typeof(expr).fields` | `comptime for/foreach (var f : @T.fields)` 与 `@T.methods` 在语义期展开为独立迭代块；字段元对象支持 `.name` / `.type` / `.type.name`（类型名字符串）/ `.type.is_slice`（是否为切片，含只读切片）/ `.type.is_enum`（是否为枚举）/ `.value`（枚举成员的枚举常量表达式，可用于比较与赋值）/ `.offset` / `.index` / `.is_public` / `.is_mutable` / `.attr_count` / `.attrs` / `.has_attr("Name")` / `.attr_string("Name" [, "arg" | index])` / `.attr_int("Name" [, "arg" | index])` / `.attr_bool("Name" [, "arg" | index])`，方法元对象支持 `.name` / `.param_count` / `.index` / `.is_public` / `.is_static` / `.is_virtual` / `.attr_count` / `.attrs` / `.has_attr("Name")` / `.attr_string("Name" [, "arg" | index])` / `.attr_int("Name" [, "arg" | index])` / `.attr_bool("Name" [, "arg" | index])`（特性元数据记录应用在字段/方法声明上的 `[Attr]` 名称以及字符串/整数/布尔参数值，支持按位置或命名参数读取）；`obj.[field]` 改写为具名字段访问（可读写）；`comptime if` 支持字段/方法名字符串 `==`/`!=` 比较，以及 `field.type == typeof(int)` / `typeof(long) == field.type` 这类内置类型比较（`typeof(内置类型关键字)` 解析为类型目标）。支持 `@T.fields.map(f => expr)` / `@T.methods.map(m => expr)` 与 `@typeof(expr).fields` 展开为表达式元组（单元素退化为表达式），以及 `reduce(init, (acc, f) => expr)` 左折叠（空反射元组返回初始值）；lambda 支持单条表达式或单条 `return` 块体，元字段属性在语义期折叠为常量，`acc` 按迭代展开替换；支持 `map(...).map(...)` 链式映射与 `map(...).reduce(init, ...)` 链式折叠（reduce 的第二个 lambda 参数为映射后的项表达式），move capture `[=x]` 报语义错误（具名变参 pack 见下一行） |
| 具名变参 pack / `Fold` / `Expansion` | 支持 `func f(int... xs)`、`func f<T...>(T... xs)`（可带固定前导参数）；折叠 `(... + xs)` / `(xs - ...)`（以及 `- * / % & | ^ << >> < <= > >= == != && ||`）与初始化左折叠 `(init op ... op pack)`（空 pack 得到 `init`）；左/右一元折叠在空 pack 时仅允许 `&&`（恒等元 `true`）与 `||`（恒等元 `false`）；调用实参展开 `g(xs...)`；支持显式模板实参调用如 `f<int>(...)` / 空 pack `f<int>()` 并校验实参与显式类型一致；语义阶段按实参数量和类型单态化为普通固定参数函数，泛型类型 pack 要求同质实参并从首个实参或显式模板实参推导；允许 `g()` 空 pack 调用；支持 `comptime for` / `comptime foreach` 遍历 pack；支持类/结构体成员方法中的 pack（调用点按接收者静态类型绑定到宿主方法单态化，支持 Fold、初始化 Fold、空 pack、调用实参展开、固定前导参数、同名方法分布于不同类/结构体）；支持在类/结构体方法内转发 pack 到其他函数；支持编译期 `.count`/`.len` 获取 pack 元素数（替换为整数常量）与编译期常量下标 `xs[I]`（含 `xs[xs.count - 1]`、常量算术表达式，支持泛型/结构体元素及下标元素的读写与方法调用）；非常量下标或越界报语义错误；支持 pack 直接作为值（多元素展开为元素元组，单元素退化为该元素，可赋值/返回/传给固定元组参数；空 pack 作为值报语义错误）；支持无捕获 lambda `x => expr` / `(a, b) => expr`（也支持单条 `return` 的 `{ ... }` 块体）以及带捕获列表的 `[x] (a) => expr` / `[&x] x => expr` 内联 lambda（捕获列表仅作词法捕获并允许访问外层变量，不创建运行时闭包对象、不执行按值拷贝快照；移动捕获 `[=x]` 报语义错误），配合 pack 编译期链式方法 `xs.map(x => expr)`、`xs.reduce((a, b) => expr)`、`xs.reduce(init, (a, b) => expr)`：`map` 展开为映射后表达式元组（单元素退化为表达式），可继续 `.map(...)` 或 `.reduce(...)` 链式组合；`reduce` 左折叠 pack，单元素直接返回该元素，带初始化值时允许空 pack；lambda 参数在语义单态化阶段按值内联替换，该内联路径不创建运行时闭包对象（通用运行时 lambda / 闭包 / 函数指针见下一行）；空 pack `map` 与无初始化值的空 pack `reduce` 报语义错误 |
| 运行时 lambda / 闭包 / 函数指针 | 支持无捕获与捕获运行时 lambda：`var f = [](int a, int b) => a + b;`、块体 `[](int a, int b) { return a + b; }`、`[x](int y) => x + y`（按值快照，可在创建点后修改外层变量且逃逸返回后仍可调用）、`[&x](int y) { x = x + 1; return x + y; }`（按引用捕获，lambda 内修改直接作用到外层变量），支持多捕获、捕获 lambda 作为高阶函数实参；参数必须显式标注类型，返回类型由表达式体或所有 `return` 语句推导，允许 void 函数体；函数值统一采用闭包 ABI `{ fnptr, envptr }`，所有 lambda 与具名函数 thunk 首参为隐藏 env 指针，`^func` 在语义期解析唯一具名函数 mangled 符号并由 codegen 生成 thunk，支持显式 `func(int, int) -> int op = ^add;`、推断 `var op = ^add;` 以及局部变量/函数形参中的函数指针间接调用 `f(x)`；间接调用支持聚合 class/struct 按值返回，具名 sret 函数的 `^func` thunk 在闭包 ABI 中桥接 sret 槽并按值返回聚合值，与返回聚合值的 lambda 统一。`[=x](int y) { x = x + y; return x; }`（移动捕获，源变量进入 moved 状态，所有权转移到闭包环境；当前仅允许非析构类型，拒绝 const/let/引用/只读及带析构函数 class）。当前边界：捕获非变量报错；按值/移动捕获环境使用 `malloc` 分配且尚无闭包析构/free 机制（按引用捕获逃逸时仍受外层变量生命周期约束）；未标注参数类型报错 |
| 协程 `await/yield` | 只有部分语法/分析 |

### 数组 / 元组 / 控制流当前边界

- 多维数组/切片的**嵌套字面量初始化**已支持：固定数组 `int[2][2] m = [[1, 2], [3, 4]]`、二维/三维切片 `int[][] s = [[1, 2], [3, 4]]`、`int[][][] cube = [...]`，以及不等长 ragged 切片 `int[][] r = [[1], [2, 3, 4], []]`；声明类型会作为期望类型递归校验每层元素，固定数组每维长度不匹配或切片元素类型不匹配会在语义阶段报错。嵌套切片字面量现在支持变量声明初始化、切片/数组赋值（如 `s = [[1, 2], [3, 4]]`）以及实参位置（单候选函数形参提供期望类型，如 `sum2d([[1, 2], [3, 4]])`）；切片字面量数据区位于当前栈帧，返回切片字面量会作为局部栈视图逃逸在语义阶段报错。嵌套切片下标读取/赋值（如 `s[i][j] = x`）和 `.len` 可用。
- 固定数组的常量下标有编译期越界检查；固定数组/切片下标和切片区间有运行时边界检查。
- `a[start..end]` 半开，`a[start..=end]` 闭区间。
- 元组整体赋值与 `==` / `!=` 已支持（逐字段递归比较，支持嵌套元组与浮点字段）；元组有序比较 `<` / `<=` / `>` / `>=` 已支持（按元素顺序的字典序递归比较，支持嵌套元组与浮点字段，要求两侧为相同元组类型且元素类型可排序）；命名元组字段访问已支持：类型语法 `(int x, int y)`，可通过 `.x`/`.y` 读写（含局部变量、函数形参和返回值变量，支持复合赋值、下标访问与解构混用）；字段名必须全有或全无且不可重复，字段访问要求类型带有该字段名，未命名元组或不存在的字段会报语义错误；命名元组与同元素类型无名元组按布局兼容。
- `new T[n]` / `new T[]{...}`：POD 元素在 `new T[n]{}` / `new T[]{(), ...}` 时零初始化；class 元素逐元素构造并初始化虚表。语法统一使用花括号，禁止 `new T[n](...)` / `new T[n]()`（解析阶段直接拒绝，避免与数组结果再调用混淆）：`new T[n]`（默认构造）、`new T[n]{}`（默认构造，无显式构造的 POD/class 零初始化）、`new T[]{ (args0), (args1), ... }`（由列表项数推导长度，逐元素调用对应构造；空 `()` 表示默认构造，POD 元素零初始化）、`new T[n]{ (args0), ... }`（`n` 必须为与列表项数一致的编译期常量）；每个元素组支持 `(x, ...)` 普通构造、`(a)` 拷贝构造、`(a~)` 移动构造并关闭源对象析构 flag；非 class 元素只允许空元素组 `()`；`delete[]` 逐元素析构后释放内存。
- `late int[N] a;` 必须通过整体赋值或 `out T&` 初始化；逐元素写入不视为整体初始化。
- class 返回 sret ABI 覆盖顶层函数、class 方法和接口/virtual 派发；virtual/interface 返回值可直接落到变量/late 目标存储。
- 拷贝/移动构造与赋值 v1 已实现（experimental）：
  - 语法：`C(C& other)` 拷贝构造、`C(C~ other)` 移动构造（`~` 作为类型后缀解析为移动引用；构造函数符号独立为 `C__copy_ctor` / `C__move_ctor`，不覆盖普通构造 `C_C`）；`operator=(C& other)` 拷贝赋值、`operator=(C~ other)` 移动赋值（独立方法键 `C__copy_assign` / `C__move_assign`）。
  - 构造触发点：`C b = a;`、`C b = C(a);` 调用拷贝构造；`C b = a~;`、`C b = C(a~);` 调用移动构造并关闭源对象自动析构 flag；`return a;` / `return a~;` 直接构造到 sret 返回槽；派生类拷贝/移动构造自动调用基类对应构造（基类未定义时回退默认基类构造）。
  - RVO / 拷贝消除：NRVO 在函数或类方法的所有 `return` 都返回同一个局部 class 变量（`!late`、非 `static`/`const`、类型与返回类型一致、无同名遮蔽）时启用：该变量直接构造在 sret 返回槽中，`return` 时关闭并跳过它的析构标志，由调用方接收返回值并析构一次；`Buf b = make()` / `Buf b = C(x)`、`return C(x)`、`return make()` 也直接构造到 sret 返回目标，不产生中间临时对象的拷贝/移动；`return a~;` 仍按显式移动构造语义处理，不启用 NRVO。
  - 赋值触发点：`dst = src;` 调用拷贝赋值；`dst = src~;` 调用移动赋值并关闭源对象自动析构 flag；左值目标支持变量与引用参数，拷贝赋值右侧支持变量/成员/下标等可寻址对象，移动赋值右侧当前限局部变量标识符。
  - 右值临时赋值：`dst = C(...)` / `dst = make()`（返回同类型 class 的调用）先构造到临时存储，存在 `operator=(C~)` 时优先调用移动赋值，否则若存在 `operator=(C&)` 调用拷贝赋值，随后立即析构临时对象；`late` 变量首次赋值仍直接构造到目标存储。
  - 堆对象构造触发点：`new C(a)` 在存在拷贝构造时调用 `C__copy_ctor`；`new C(a~)` 在存在移动构造时调用 `C__move_ctor` 并关闭源对象自动析构 flag；`new C(x)` 仍调用普通构造 `C_C`；`new C[]{ (args0), (args1), ... }` 按元素分别选择普通/拷贝/移动构造。
  - 按值 class 形参：调用点对可寻址实参（变量/成员/下标）在类定义拷贝构造时构造参数副本，`arg~` 在类定义移动构造时调用移动构造并关闭源对象自动析构标志；覆盖普通函数、直接方法、虚方法派发、接口指针派发和接口 fat value 派发；函数/方法形参在本函数退出、提前 `return` 与异常展开路径按 LIFO 注册并执行析构；临时构造实参直接按值传入，由被调函数析构参数一次。
  - 未定义拷贝/移动构造或赋值时保持原有按位复制/移动语义；重复定义拷贝或移动构造/赋值报语义错误；赋值运算符暂不自动链式调用基类赋值。
- `[value; N]` 与固定数组长度 `T[N]` 的 N 支持整数常量表达式（字面量、`const int` 标识符、基本算术/位运算）；非常量表达式会在语义阶段报错。
- 引用参数/局部引用/`out T&` 已端到端可用（标量、固定数组）。
- `out T&` 已覆盖 POD struct/class、带析构对象、out 数组元素析构和 extern C 基础调用（gettimeofday 测试）。
- 结构体按值传参与 `p^` 解引用已补齐基础 codegen。
- 不引入 `mut`：调用点 `&x` 表示可变引用/初始化引用，只读引用可隐式传递。
- 枚举是名义类型：枚举变量与 `int` 不能隐式互转；支持 `Color.Green` / `Color::Green`、枚举比较、运行时 `match` 派发和穷尽性检查。

### 模块当前边界

- 当前是 whole-program 合并：import 的声明会加入主程序一起分析/codegen。
- 模块自由函数、类/结构体、接口、枚举、类型别名、顶层变量使用模块前缀 mangling；不同模块同名函数/类型/枚举/别名/变量可按限定形式共存。
- 模块内部使用非限定名时优先解析到本模块的前缀符号；主程序访问同名符号需要限定形式。
- 分析顺序为：先注册 import 模块符号，再分析导入模块声明，最后分析主程序其余声明。
- `A.foo()` 与 `import A as X; X.foo()` 已支持；唯一短名也支持非限定调用。
- 类/结构体唯一短名会生成类型别名，支持 `P p = D.make();`。
- 不同模块同名类型/接口/枚举/类型别名可用限定形式 `D.P` / `D.I` / `D.Color` / `D.Alias` / `new D.P()` 使用；限定枚举模式 `D.Color.Member` 支持 `match`；模块内部非限定类型优先解析为本模块类型。
- 模块顶层变量唯一短名支持非限定访问；不同模块同名变量可用限定形式 `A.g` / `B.g` 共存。
- 同名变量不会生成短名别名；模块内部优先解析为本模块变量，主程序需要使用限定名。
- 还没有独立编译对象、完整稳定 ABI 或增量编译。

### OOP 当前边界

- 单继承的 `virtual` / `override` 方法已实现 vptr + vtable 动态派发：`Animal^ a = new Dog(...); a->speak()` 会调用 `Dog_speak`。
- 虚表由根类引入；基类已有虚表时派生类继承并扩展槽位。
- 未标记 `virtual` / `override` 的方法仍按静态类型直接调用。
- 暂不支持从非虚基类在派生类新增虚方法（会改变基类字段偏移）；`override` 单独写在非虚基类方法上仍按静态派发。
- 接口方法已支持动态派发：`Drawable^ d = new Circle(); d->draw()` 按接口槽位调用实现类方法。
- 接口值 `Drawable d = new Circle()` 使用 `{data, vtable}` fat pointer，支持初始化、赋值、参数、返回值和 `.method()` 调用。
- 接口方法可带默认实现；未实现的接口方法会在实现类中展开为具体方法。
- 接口值使用 fat pointer；跨模块接口值 ABI 和接口值布局稳定性仍需继续验证。
- 虚析构已支持；接口类型已支持模块前缀、限定形式、默认实现和接口值。
- 派生类构造函数支持 `: base(...)`（当前支持 0 或 1 个参数）；基类字段会展开到派生类布局中。
- `static` 字段初始化目前只支持字面量；静态方法不能访问实例成员（语义层会检查）。
- 栈上 class 值、`late` 对象、固定数组元素已支持自动析构；defer/析构统一 LIFO；`new T[n]` 的元素由 `delete[]` 逐元素析构，切片视图本身不自动释放底层数组（需显式 `delete[]`）。
- 多继承、跨模块接口值 ABI、属性与继承的复杂交互仍不完整。

### 异常实现限制（v1）

- 有两条后端，用 `--eh` 选择，默认 `auto`（Windows 原生产物选 `seh`，`--run` 的 JIT 与非 Windows 构建选 `setjmp`）；也可显式 `--eh=setjmp` / `--eh=seh`，其他取值编译器报错退出 1：
  - `--eh=setjmp`（JIT 唯一可选）：`_setjmp` 帧 + 全局 handler 链 + `longjmp` 传播异常，不是文档里描述的零开销表驱动模型。
  - `--eh=seh`（仅 Windows x64 原生产物）：`invoke` + `landingpad` + Windows `__C_specific_handler` personality，由系统做真栈展开。JIT 无法注册 `.pdata`，所以 `--eh=seh` 与 `--run` 互斥（编译器直接报错）；非 Windows 构建也直接报错。
- Windows x64 的 UCRT `_setjmp` 有一个隐藏的 `Frame` 参数，`longjmp` 会拿它和 CET shadow stack 指针比较：不一致时走 `RtlUnwind` 逐帧展开，而 LLVM 生成的函数（prologue 可能是 `lea rbp,[rsp+N]`）无法可靠提供精确目标帧，嵌套 try 会报 `STATUS_BAD_STACK`。生成代码固定传 `null`，让 `_longjmp` 始终走"直接恢复寄存器并跳转"的快速路径；defer/析构清理本来就由生成代码显式完成，不依赖 unwind 回调。系统强制开启 CET 影子栈时这条快速路径仍可能触发 `RtlUnwind` 崩溃——这正是引入 SEH 后端的原因。
- SEH 后端要点：try 区域内的可抛调用转成 `invoke`（intrinsic 与 `nounwind` 调用不转）；landing pad 是 catch-all（`catchswitch within none` → `catchpad [ptr null]` → `catchret`），真正处理代码在 `catchret` 之后的普通块，因此清理代码不需要 `"funclet"` bundle；dispatch 用 `llvm.eh.exceptioncode` 区分本语言异常（`0xE0000CA7`）与外部异常，外部异常原码继续抛；含 defer/析构的函数整体是一个 catch-all 区域，异常穿过时执行清理后用原码重抛。
- 异步 SEH（硬件 / 非本语言异常穿帧）：模块带 `"eh-asynch"=1`，函数入口与 try 体前用 `invoke llvm.seh.try.begin()`、try 正常落出用 `invoke llvm.seh.try.end()`，嵌套 try 的内层 `catchswitch` 以 `unwind` 目标挂到外层 pad。空指针访问违例（`0xC0000005`）这类在普通 load/store 上触发的故障会按基本块 IP 区间落进对应 landing pad，按展开顺序执行各层 try defer、函数级 defer 与析构；外部异常码仍不进入 `catch (...)`（dispatch 原码重抛）。返回清理与 defer 抛异常：共享清理链每条 defer 先把计数减一再执行 defer 体（抛异常后再次进入清理链不会重跑已执行的 defer）；try 体内直接 `return` 走 `ret.cleanup`（异步状态取父级），返回清理阶段 defer 抛出的异常不被本 try 捕获而是向外传播，未捕获时终止码与普通未捕获 throw 相同（setjmp 后端行为一致）；try 正常落出时 defer 在 `seh.try.end` 前执行，抛异常仍由本 try 捕获。析构清理同理：块退出/正常路径析构抛异常按普通异常传播（析构标志先清再调用，只执行一次）；异常展开期间（已有异常在传播）defer/析构再抛异常两后端统一 terminate（模块内全局 `c_hat_exception_unwinding` 标志：throw 先检查，已展开直接 abort，匹配到 catch 进入 catch 体才复位；Windows 退出码 0xC0000409）。
- `--eh` 解析逻辑在 `src/EhModel.h` 的纯函数 `resolveEhModel(ehModel, runJIT, hostIsWindows)` 中，便于在 Windows 上单测非 Windows 分支：显式 `--eh=seh` 在非 Windows 构建必须报错，`auto` 回落 setjmp。
- 该实现已在四条路径验证：CLI `--run`（JIT，setjmp）、原生 exe（内嵌 lld-link，默认 SEH / 显式 setjmp 两套）、Catch2 集成测试；嵌套 try、跨函数 throw、catch 内重抛均正常。Windows 上集成测试的原生用例会调真实编译器进程生成 exe 再运行（`-DC_HAT_COMPILER_EXE` 由 CMake 注入）：默认 `--eh` 走 SEH 与 `--eh=seh`/`--eh=setjmp` 退出码一致（103），另覆盖硬件 AV 穿帧（defer 退出 41）、多层 try/函数级 defer 展开顺序（2143）与嵌套 try/catch 嵌套语义（2516）；非 Windows 构建这些原生用例不编译。
- 原生 SEH 产物在 PE 头里能看到 `.pdata` + Exception Directory，展开由 PE 加载器自动注册，无需手工 `RtlAddFunctionTable`。
- `catch (T e)` 按书写顺序匹配：数值类型精确匹配；类指针支持派生类到基类匹配；接口指针支持实现类/子接口匹配；`catch (...)` 接受所有异常。
- 类/接口指针抛出时记录对象 vtable；带 vtable 的对象按动态类型匹配，不再局限于 throw 的静态指针类型。无 vtable 的类仍退化为静态类型标签。
- 仍不做隐式数值转换匹配（例如 `throw 1` 不会命中 `catch (long e)`）。
- 含 `defer` 的函数会安装函数级清理帧。throw 所在函数以及异常穿过的、含 defer 的中间函数会执行已注册的 defer（LIFO）；运行时 flag 避免执行未进入分支的 defer。
- `defer` 已按块级作用域执行：正常块退出、return、throw 会执行本层 defer；循环体内 defer 每轮执行。
- 嵌套 `defer` 在 deferred block 结束时递归 LIFO 执行；defer 体内的嵌套 defer 不进入函数级 defer 列表。
- `if`/循环/`match` 分支不带花括号的单条子语句按独立块处理，其中的 defer 在子语句结束时执行（循环体每轮执行）。
- `goto` 清理基于活跃词法作用域栈与目标 label 作用域路径的最近公共祖先计算，可正确清理兄弟块和被离开的内层块。
- 同一块内 `goto` 回跳到 defer/带析构变量声明之前时，按词法位置区间判断已离开作用域的 defer 和析构项，并在 `goto` 点立即执行清理（之后再次经过声明/defer 时重新注册）。
- 语义层按 C26 TS 25755 约束：禁止逃出 defer 体的 `return/break/continue/goto/throw`（defer 体内自身循环的 `break/continue` 和自身 `try` 捕获的 `throw` 除外）；`goto` 不能跳入 defer 语句体，也不能从外部跳入 defer 语句之后的作用域。
- `throw` 只清理到最近 try 的清理起点；catch 之外的 defer/析构会等到真正离开作用域时执行。
- 清理代码按作用域树共享，不再在每个出口克隆展开：函数级只有一条 `ret.cleanup`（按 LIFO 执行全部清理项）→ `ret.exit`（`load` 返回槽并 `ret`）链路，所有 `return` 与函数体正常落出都汇入它；每层循环的 `break`/`continue` 各共用一个 `loop.*.cleanup` 块。5 个 defer + 7 个出口的函数现在只生成 10 份清理块（异常链 5 + 共享链 5），此前是 40 份以上。清理项仍由运行时 flag 保护，语义等价。`throw` 与 `goto` 仍按需内联展开（出口稀疏）。
- 共享链在函数末尾才生成 defer 体，因此注册 defer 时会快照当时的词法绑定（`deferBindings_`）；同名变量被后续声明遮蔽时仍解析到注册点可见的那一份，稍后才声明的变量按当前绑定兜底。
- `for` 循环有独立的 `forstep` 块执行 `update`：正常落出和 `continue` 都先走 `forstep` 再回条件块（此前 `continue` 直跳条件块会跳过 `update`，循环体里有 defer 时直接死循环）。
- 栈上 class 值与整体赋值的 `late` 对象会自动析构；数组元素和堆对象的完整 RAII 仍待实现。
- 异常值按 64 位字传递，适合 int/char/bool/指针/类指针；结构体/数组/切片按值异常会把值复制到模块内 4096 字节全局异常存储槽（超过报错），catch 按值参数从该槽加载副本；catch 内重新 `throw;` 仍可被外层按值 catch 匹配。
- 嵌套 try / `catch (...)` / catch 内再次 throw 已可用。

### 单元测试覆盖

现有单元测试主要验证 lexer/parser/semantic/AST 形状；`tests/integration` 已有 137 个端到端用例（函数、循环、类、结构体、match 语句与 match 表达式、foreach、异常、catch 类型匹配、结构体按值异常与重新抛出、defer 展开、SEH IR 形态、原生 exe 默认 SEH 展开、异步 SEH 硬件异常穿帧、defer/析构清理期抛异常与 `--eh` 解析矩阵、数组/切片（含运行时长度 `new T[n]`、`new T[]{ (args), ... }` 逐元素构造/拷贝/移动、`new C[n]{}` 与 `delete[]` 析构、多维/嵌套切片字面量初始化（含赋值与调用实参上下文）、数组/切片下标元素成员访问与方法调用）、元组（含有序比较、命名元组字段访问）、do-while/goto/enum、属性/继承/static/析构、虚方法/接口/模块、字符串插值（含 `as string` 与 string 变量插值、自定义 `static operator "$"` Handler 协议与 `std.text` 默认 Handler，支持 `append_value_<type>` 后缀方法适配类型化值）、`as` 安全转换（含数值标量转换）、拷贝/移动构造函数与赋值运算符、右值临时移动/拷贝赋值及临时析构、`new C(a)` 堆拷贝/移动构造、按值 class 形参拷贝/移动构造与参数析构（含虚方法/接口派发）、NRVO/URVO 拷贝消除与异常清理路径、泛型按形参模式推导与隐式构造、comptime for/foreach 展开（含 pack 遍历）、编译期反射元数据常量与 `@T.fields`/`@T.methods` 元组展开（含字段/方法 `[Attr]` 特性元数据 `attr_count`/`attrs`/`has_attr`、泛型单态化后的 `@T.name`/`@T.is_*` 折叠与 `field.type.name`/`field.type.is_slice`/`field.type.is_enum`/枚举成员 `f.value`）、具名变参 pack 的 Fold/Expansion（左/右折叠、初始化折叠、空 pack 恒等元与初始化折叠、调用实参展开、显式模板实参调用、泛型同质类型 pack 推导与错误诊断、类/结构体方法和数组元素接收者、pack 编译期 `.count`/`.len` 与常量下标 `xs[I]` 含泛型/结构体元素读写与方法调用及越界/非常量诊断、pack 直接作为元组值（含单元素退化、局部保存与解构、传给固定元组参数、空 pack 诊断）、pack `map`/`reduce` 链式方法（无捕获/带捕获列表 lambda 解析与语义内联、映射元组、初始化值 reduce、链式 map/reduce、块体 return lambda、参数个数与空 pack 诊断）以及 `.len` 等 long 值在返回/初始化/实参上下文向 int 等窄整数隐式收窄）、方法接收者取地址直接修改原对象（临时值仍按副本调用）、运行期反射 `[Reflectable]`/`obj.rtti.name` 多态动态类型名（含虚表/继承）、运行期反射元数据枚举（`field_count`/`method_count` 属性与方法调用形式、`field_name(i)`/`method_name(i)`/`field_type_name(i)` 按索引返回名字或字段类型名 literalview、`method_param_count(i)` 返回参数个数、`field_offset(i)`/`field_size(i)` 返回目标 ABI 字段字节偏移/大小（含注入 rtti 槽位与继承前缀）、`has_field(name)`/`has_method(name)` 返回 bool、`find_field(name)`/`find_method(name)` 返回索引或 -1、越界空 literalview、继承字段/方法元数据与动态派发查询及参数诊断）与 literalview 值插值、`std.serde` 静态反射 JSON 序列化/反序列化（嵌套结构体、`[Skip]`、未知字段、数组字段含结构体数组与嵌套数组、特性参数反射与 `[JsonField(...)]` 自定义键名、double/float 字段与数组、枚举字段与枚举数组、严格模式与缺失字段诊断、转义与 Unicode 解码、错误状态）、`std.text` 插值 `float`/`double`/`bool` 格式化和 `TextHandler` 方法适配、`literalview` 方法实参 ABI 转换（含 `self.method("literal")`）、固定数组 `.ptr` 左值写回（直接写入及作为实参传出）、反射元组 `@T.fields`/`@T.methods` 的 `map`/`reduce` 元编程管道（含 `@typeof(expr).fields`、`map` 链与 `map`→`reduce` 链式折叠、空元组 reduce 初始值、属性元数据折叠与参数错误诊断）、运行时 lambda / 闭包与函数指针（无捕获与 `[x]`/`[&x]` 捕获、按值快照/按引用修改与按值逃逸返回、多捕获、高阶函数传参、表达式体/块体与 void、多返回类型推导、统一 `{fnptr, envptr}` 闭包 ABI、`^func` thunk、显式/推断函数指针变量及调用、返回 struct/class 聚合值的具名函数指针与捕获/非捕获 lambda 间接调用、`[=x]` 移动捕获与 moved 源检查、重复数组 `[value; N]` 的复杂元素与嵌套数组逐元素构造/析构，`[x + 1; 3]` 标识符表达式解析），共 490 条断言）；`tests/type_lowering` 另有 4 个用例 / 54 条断言覆盖 `TypeLowering`（ADR 008）。`Integration: FFI out reference` 依赖 POSIX `gettimeofday`，仅在非 Windows 构建启用。不要把“单测通过”等同于“端到端可用”。

### 文档里出现过、但当前实现不支持

| 写法 | 现状 / 建议 |
|---|---|
| `func init(...)` 作为构造函数 | 改为 `ClassName(...)` 或 `func ClassName(...)` |
| `base.init(...)` | 基类构造写 `: base(...)`；基类成员写 `base.x` |
| `~ { ... }` 匿名析构 | 改为 `~ClassName()` |
| `: public Base` | 改为 `: Base` |
| `func<T> foo(...)` | 改为 `func foo<T>(...)` |
| `T::Item` | 改为 `T.Item` |
| `case x => ...` / `default => ...` | 改为 `x => ...` / `_ => ...` |
| `for (var x in xs)` / `for (var x : xs)` | 改为 `foreach (var x : xs)` |
| 数组字面量 `{1, 2, 3}` | 改为 `[1, 2, 3]` |
| `$"Hello {name}"` 字符串插值 | v1 experimental 已实现：内建回退路径支持整数/char/bool/浮点（`float`/`double`/`float16`/`bf16`，`float` 用 `%.9g`、`double` 用 `%.15g` 经 `snprintf` 格式化）/`literalview`/`byte![]`/`byte^`/`string`，`{{`/`}}` 转义，洞内支持嵌套表达式与引号；无 Handler 时结果类型为 `byte![]`，栈上 1024 字节缓冲（当前函数帧内有效）。Handler 协议已接入：目标 class/struct 自身或 extension 可定义 `static func operator "$"(int literal_len, int hole_count) -> Handler`，Handler 需提供 `append_literal(literalview)`、`append_value(value[, format])` 或方法名后缀适配 `append_value_<int/long/char/bool/string/bytes/float/double/...>`（绕过同名方法不可重载限制）、`result() -> 目标类型`；支持变量初始化/赋值/函数返回目标类型推导；`std.text` 提供默认 `TextHandler` 与 `extension string` 的 `operator "$"`（导入后生效，1024 字节缓冲，`append_value_float`/`append_value_double` 经 `snprintf("%g")` 格式化、`append_value_bool` 经 `append_literal` 写入，`result()` 返回指向缓冲区的 `string` 视图）。`string`/`literalview` 提供 `.ptr`（只读 byte 指针）与 `.len`（long）；`as string` 已接入（标量/literalview/byte 切片/byte 指针，标量复用插值格式化到当前栈帧缓冲，byte 切片直接零拷贝视图） |
| `x as T` 安全转换 | v1 已实现（experimental）：多态类指针 checked downcast/crosscast（vtable 运行时校验，失败返回 null，空指针保持 null）；向上转型与同类型为 no-op；接口指针/fat 接口值与类之间转换；`literalview` → `byte![]` / `byte!^`；标量数值转换（整数/浮点/char/bool 之间显式 `as`，按目标类型做截断、扩展、符号/无符号转换与浮点截断）；优先级与关系运算同级左结合（`x as int < 10` → `(x as int) < 10`）。结果类型为 `T^`（非 `T?`）；非多态类向下转换语义报错；目标 `string` 支持标量数值/char/bool、literalview、byte 切片/指针转换为 literalview 布局字符串视图（标量格式化到当前函数栈帧 1024 字节缓冲），其他类型语义报错 |
| `self~` 移动接收者 | v1 已实现（experimental：消费调用方变量并关闭其析构 flag，方法内可从 self~ 转发到 self~） |
| `obj.@[field]` | 当前文档/实现使用 `obj.[field]` |
| 运行期反射 `[Reflectable]` + `obj.rtti` | v1 experimental 已实现：`[Reflectable]` 类自动注入公开 `rtti: literalview` 字段（基类已有则复用继承槽位），各构造函数（含虚表/派生类覆盖）写入当前动态类型名；`obj.rtti.name` 返回类型名 `literalview`（`literalview.name` 返回自身，可用于字符串插值/比较），`obj.rtti.field_count`/`method_count` 属性（及同名 0 参方法调用）返回 long，`obj.rtti.field_name(i)`/`method_name(i)`/`field_type_name(i)` 按索引返回名字或字段类型名 literalview（越界返回空 literalview），`method_param_count(i)` 返回方法参数个数（越界 0），`field_offset(i)`/`field_size(i)` 按目标 DataLayout 返回字段字节偏移与分配大小（含注入的 rtti 槽位及继承前缀，越界 0），`has_field(name)`/`has_method(name)` 返回 bool，`find_field(name)`/`find_method(name)` 返回索引或 -1，支持继承字段与方法元数据及动态类型派发查询；未标注类型访问 `rtti` 报编译错误；暂不支持完整类型表、成员访问句柄及更多元数据查询 |
| C 预处理器 `#define` | 不是 C^ 语法 |

## 9. Linux 构建

依赖（Ubuntu/Debian）：

```bash
sudo apt install cmake llvm-21-dev liblld-21-dev libpolly-21-dev \
                 libzstd-dev libcatch2-dev libargparse-dev
```

配置与构建：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

产物：

- 编译器：`build/src/c_hat_compiler`
- 测试：`build/tests/**/**_catch2_test`

运行：

```bash
./build/src/c_hat_compiler hello.ch --run          # JIT，直接跑
./build/src/c_hat_compiler hello.ch                # 生成 hello.o，再链接成 hello
./build/src/c_hat_compiler hello.ch --eh=seh       # 强制 SEH（Windows 原生默认已是 seh，显式写可用于跨平台脚本）
./build/src/c_hat_compiler hello.ch --eh=setjmp    # 强制 setjmp/longjmp 后端
./build/src/c_hat_compiler hello.ch --emit-llvm    # 生成 hello.ll
./build/src/c_hat_compiler hello.ch --emit-asm     # 生成 hello.s
./build/src/c_hat_compiler hello.ch --dump-ir --no-verify  # 调试非法 IR
```

平台差异：

- Windows：对象文件 `.obj`，可执行文件 `.exe`，默认 `lld-link` / `link.exe`。
- Linux/macOS：对象文件 `.o`，可执行文件无扩展名，默认用 `$CXX` 或 `c++` 链接。
- Linux 上生成的当前是非 PIC 目标文件，链接时自动加 `-no-pie`。


