// IntegrationTest.cpp - 端到端编译流水线测试
// 测试 parser → semantic → LLVM codegen → JIT 执行 完整链路
#include "../src/parser/Parser.h"
#include "../src/semantic/SemanticAnalyzer.h"
#include "../src/semantic/ModuleLoader.h"
#include "../src/llvm/LLVMCodeGenerator.h"
#include "../src/EhModel.h"
#include <catch2/catch_test_macros.hpp>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <llvm/Support/raw_ostream.h>
#include <string>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace c_hat;

static bool parseRejects(const std::string &source) {
  try {
    parser::Parser parser(source);
    auto program = parser.parseProgram();
    return !program;
  } catch (...) {
    return true;
  }
}

static int compileAndRun(const std::string &source) {
  parser::Parser parser(source);
  auto program = parser.parseProgram();
  if (!program) return -1;

  semantic::SemanticAnalyzer analyzer("", false);
  analyzer.analyze(*program);
  if (analyzer.hasError()) return -2;

  llvm_codegen::LLVMCodeGenerator codeGen("test_module");
  codeGen.setSemanticModel(&analyzer.getSemanticModel());
  codeGen.generate(std::move(program));
  if (!codeGen.verifyIR()) return -3;
  if (!codeGen.hasJIT()) return -4;

  codeGen.addExternalSymbol("printf", (void *)&std::printf);
  return codeGen.runJIT("main");
}


static int compileAndRunWithModules(const std::string &source,
                                    const std::string &moduleDir) {
  parser::Parser parser(source);
  auto program = parser.parseProgram();
  if (!program) return -1;

  semantic::ModuleLoader moduleLoader(std::vector<std::string>{moduleDir});
  semantic::loadImportsInto(*program, moduleLoader);

  semantic::SemanticAnalyzer analyzer(std::vector<std::string>{moduleDir}, false);
  analyzer.setModuleFunctionAliases(moduleLoader.getFunctionAliases());
  analyzer.setModuleTypeAliases(moduleLoader.getTypeAliases());
  analyzer.setModuleVariableAliases(moduleLoader.getVariableAliases());
  analyzer.analyze(*program);
  if (analyzer.hasError()) return -2;

  llvm_codegen::LLVMCodeGenerator codeGen("test_module_imports");
  codeGen.setSemanticModel(&analyzer.getSemanticModel());
  codeGen.generate(std::move(program));
  if (!codeGen.verifyIR()) return -3;
  if (!codeGen.hasJIT()) return -4;
  return codeGen.runJIT("main");
}

// 只生成 IR 不执行：用于检查异常后端生成的代码形态。
static std::string compileToIR(const std::string &source, bool seh) {
  parser::Parser parser(source);
  auto program = parser.parseProgram();
  if (!program) return "";
  semantic::SemanticAnalyzer analyzer("", false);
  analyzer.analyze(*program);
  if (analyzer.hasError()) return "";
  llvm_codegen::LLVMCodeGenerator codeGen("seh_module");
  codeGen.setSemanticModel(&analyzer.getSemanticModel());
  codeGen.setSehExceptionModel(seh);
  codeGen.generate(std::move(program));
  if (!codeGen.verifyIR()) return "";
  std::string text;
  llvm::raw_string_ostream os(text);
  codeGen.getModule()->print(os, nullptr);
  os.flush();
  return text;
}

TEST_CASE("Integration: global variables", "[integration][global]") {
  REQUIRE(compileAndRun(
      "var g = 40;\n"
      "func main() -> int {\n"
      "    g = g + 2;\n"
      "    return g;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "var a = 40;\n"
      "var b = 2;\n"
      "func main() -> int { return a + b; }\n") == 42);
}

TEST_CASE("Integration: main returns constant", "[integration][e2e]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: logical short circuit", "[integration][logic]") {
  REQUIRE(compileAndRun(
      "class Box { int value; }\n"
      "func touch(Box^ b) -> bool { b->value = b->value + 1; return true; }\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    if (false && touch(b)) { return 1; }\n"
      "    if (true || touch(b)) { }\n"
      "    return b->value + 42;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    long a = 4;\n"
      "    long b = 8;\n"
      "    if (a == 4 && b == 8) { return 42; }\n"
      "    return 0;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: sizeof", "[integration][sizeof]") {
  REQUIRE(compileAndRun(
      "struct P { int x; int y; }\n"
      "func main() -> int {\n"
      "    long a = sizeof(int);\n"
      "    long b = sizeof(long);\n"
      "    long c = sizeof(int[3]);\n"
      "    long d = sizeof(P);\n"
      "    if (a != 4) { return 1; }\n"
      "    if (b != 8) { return 2; }\n"
      "    if (c != 12) { return 3; }\n"
      "    if (d != 8) { return 4; }\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: computed value", "[integration][e2e]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var x = 10;\n"
      "    var y = 32;\n"
      "    return x + y;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: nested expression", "[integration][e2e]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    return (1 + 2) * (3 + 4) - 5;\n"
      "}\n") == 16);
}

TEST_CASE("Integration: if-else", "[integration][e2e]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var x = 5;\n"
      "    if (x > 3) {\n"
      "        return 100;\n"
      "    } else {\n"
      "        return -1;\n"
      "    }\n"
      "}\n") == 100);
}

TEST_CASE("Integration: function call", "[integration][e2e]") {
  REQUIRE(compileAndRun(
      "func add(int a, int b) -> int {\n"
      "    return a + b;\n"
      "}\n"
      "func main() -> int {\n"
      "    var r = add(20, 22);\n"
      "    return r;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: compound assignment and increment", "[integration][ops]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var x = 40;\n"
      "    x += 2;\n"
      "    return x;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var i = 0;\n"
      "    i++;\n"
      "    ++i;\n"
      "    return i;\n"
      "}\n") == 2);
}

TEST_CASE("Integration: constructor receives arguments", "[integration][class]") {
  REQUIRE(compileAndRun(
      "class P {\n"
      "    int x;\n"
      "    P(int v) { x = v; }\n"
      "}\n"
      "func main() -> int {\n"
      "    P^ p = new P(42);\n"
      "    return 0;\n"
      "}\n") == 0);
}

TEST_CASE("Integration: while and for loops", "[integration][loop]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var i = 0;\n"
      "    var s = 0;\n"
      "    while (i < 3) {\n"
      "        s = s + i;\n"
      "        i++;\n"
      "    }\n"
      "    return s;\n"
      "}\n") == 3);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var s = 0;\n"
      "    for (int i = 0; i < 3; i++) {\n"
      "        s += i;\n"
      "    }\n"
      "    return s;\n"
      "}\n") == 3);
}

TEST_CASE("Integration: class method and self field", "[integration][class]") {
  REQUIRE(compileAndRun(
      "class P {\n"
      "    int x;\n"
      "    P(int v) { x = v; }\n"
      "    func add(int d) -> int {\n"
      "        x = x + d;\n"
      "        return x;\n"
      "    }\n"
      "    func get_x(self!) -> int { return self.x; }\n"
      "}\n"
      "func main() -> int {\n"
      "    P^ p = new P(40);\n"
      "    p->add(2);\n"
      "    return p->get_x();\n"
      "}\n") == 42);
}

TEST_CASE("Integration: virtual dispatch", "[integration][class][virtual]") {
  REQUIRE(compileAndRun(
      "class Animal {\n"
      "    public int x;\n"
      "    public Animal() { x = 0; }\n"
      "    public virtual func speak() -> int { return 1; }\n"
      "    public virtual func eat() -> int { return 2; }\n"
      "    public func describe() -> int { return self.speak(); }\n"
      "}\n"
      "class Dog : Animal {\n"
      "    public Dog() : base() { }\n"
      "    public override func speak() -> int { return x + 10; }\n"
      "}\n"
      "class Cow : Animal {\n"
      "    public Cow() : base() { }\n"
      "    public override func eat() -> int { return 29; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Animal^ d = new Dog();\n"
      "    Animal^ c = new Cow();\n"
      "    return d->describe() + d->eat() + c->speak() + c->eat();\n"
      "}\n") == 42);
}

TEST_CASE("Integration: interface dispatch", "[integration][class][interface]") {
  REQUIRE(compileAndRun(
      "interface Drawable { func draw() -> int; }\n"
      "interface Named { func name() -> int; }\n"
      "class A : Drawable, Named {\n"
      "    public func draw() -> int { return 10; }\n"
      "    public func name() -> int { return 1; }\n"
      "}\n"
      "class B : Drawable {\n"
      "    public func draw() -> int { return 31; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Drawable^ a = new A();\n"
      "    Drawable^ b = new B();\n"
      "    Named^ n = new A();\n"
      "    return a->draw() + b->draw() + n->name();\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "interface I { func ia() -> int; }\n"
      "class A : I {\n"
      "    public virtual func va() -> int { return 1; }\n"
      "    public func ia() -> int { return 20; }\n"
      "}\n"
      "class B : A {\n"
      "    public override func va() -> int { return 2; }\n"
      "    public override func ia() -> int { return 40; }\n"
      "}\n"
      "func main() -> int {\n"
      "    I^ x = new B();\n"
      "    A^ y = new B();\n"
      "    return x->ia() + y->va();\n"
      "}\n") == 42);
}

TEST_CASE("Integration: struct field assignment", "[integration][struct]") {
  REQUIRE(compileAndRun(
      "struct P { int x; }\n"
      "func main() -> int {\n"
      "    P^ p = new P();\n"
      "    p->x = 7;\n"
      "    return p->x;\n"
      "}\n") == 7);
}

TEST_CASE("Integration: match statement", "[integration][match]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var total = 0;\n"
      "    for (int i = 0; i < 4; i++) {\n"
      "        match (i) {\n"
      "            0 => { total = total + 1; }\n"
      "            1 => { total = total + 10; }\n"
      "            _ => { total = total + 100; }\n"
      "        }\n"
      "    }\n"
      "    return total;\n"
      "}\n") == 211);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var n = 5;\n"
      "    var r = 0;\n"
      "    match (n) {\n"
      "        x if x > 10 => { r = 1; }\n"
      "        x if x > 3  => { r = 2; }\n"
      "        _           => { r = 3; }\n"
      "    }\n"
      "    return r;\n"
      "}\n") == 2);

  // 多模式 `p1 | p2 | ...`：任一备选匹配即进入分支，可与守卫组合。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var x = 20;\n"
      "    match (x) {\n"
      "        1 | 2 | 3 => { return 1; }\n"
      "        10 | 20 => { return 42; }\n"
      "        _ => { return 0; }\n"
      "    }\n"
      "    return 0;\n"
      "}\n") == 42);
  REQUIRE(compileAndRun(
      "func classify(int x) -> int {\n"
      "    match (x) {\n"
      "        1 | 2 if x == 2 => { return 42; }\n"
      "        _ => { return 0; }\n"
      "    }\n"
      "    return 0;\n"
      "}\n"
      "func main() -> int { return classify(2) + classify(1); }\n") == 42);
  REQUIRE(compileAndRun(
      "enum Color { Red, Green, Blue }\n"
      "func main() -> int {\n"
      "    Color c = Color.Blue;\n"
      "    match (c) {\n"
      "        Color.Red | Color.Green => { return 1; }\n"
      "        Color.Blue => { return 42; }\n"
      "    }\n"
      "    return 0;\n"
      "}\n") == 42);
  // 绑定模式不能与 `|` 混用。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var x = 1;\n"
      "    match (x) {\n"
      "        y | 1 => { return y; }\n"
      "        _ => { return 0; }\n"
      "    }\n"
      "    return 0;\n"
      "}\n") == -2);
}

TEST_CASE("Integration: match expression", "[integration][match]") {
  // 基础返回值、多模式、绑定守卫、通配分支。
  REQUIRE(compileAndRun(
      "func classify(int x) -> int {\n"
      "    return match (x) {\n"
      "        0 => 10,\n"
      "        1 | 2 => 20,\n"
      "        y if y > 10 => y * 2,\n"
      "        _ => -1\n"
      "    };\n"
      "}\n"
      "func main() -> int {\n"
      "    if (classify(0) != 10) { return 1; }\n"
      "    if (classify(2) != 20) { return 2; }\n"
      "    if (classify(12) != 24) { return 3; }\n"
      "    if (classify(5) != -1) { return 4; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 裸标识符模式作为兜底分支并可在 arm 中读取绑定值。
  REQUIRE(compileAndRun(
      "func f(int x) -> int {\n"
      "    return match (x) {\n"
      "        1 => 10,\n"
      "        n => n + 100\n"
      "    };\n"
      "}\n"
      "func main() -> int { return f(5); }\n") == 105);

  // 数值臂统一提升到更宽类型，match 表达式作为子表达式参与运算。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    double d = 1.5 + match (3) {\n"
      "        1 => 1,\n"
      "        3 => 2.5,\n"
      "        _ => 0.0\n"
      "    };\n"
      "    if (d != 4.0) { return 1; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 没有兜底分支的 match 表达式不是穷尽的。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int x = 1;\n"
      "    return match (x) { 1 => 1 };\n"
      "}\n") == -2);

  // 不同类型（数值/非数值）的臂不能合并。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int x = 1;\n"
      "    return match (x) { 1 => 1, _ => true };\n"
      "}\n") == -2);

  // arm 不能返回 void。
  REQUIRE(compileAndRun(
      "func noop() -> void {}\n"
      "func main() -> int {\n"
      "    int x = 1;\n"
      "    return match (x) { 1 => noop(), _ => 1 };\n"
      "}\n") == -2);
}

TEST_CASE("Integration: comptime if selects branch at compile time",
          "[integration][comptime]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    comptime if (true) { return 42; } else { return 0; }\n"
      "    return 0;\n"
      "}\n") == 42);
  // 未选中分支中的非法标识符不参与语义分析，证明是编译期消除。
  REQUIRE(compileAndRun(
      "const bool FLAG = 1 + 1 == 2;\n"
      "func main() -> int {\n"
      "    comptime if (FLAG) { return 42; } else { return missing; }\n"
      "    return 0;\n"
      "}\n") == 42);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    comptime if (false) { return missing; } else { return 42; }\n"
      "}\n") == 42);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int x = 1;\n"
      "    comptime if (x) { return 42; }\n"
      "    return 0;\n"
      "}\n") == -2);
}

TEST_CASE("Integration: comptime for unrolls iterations at semantic time",
          "[integration][comptime]") {
  // 循环体可在语义期展开，comptime if 能看到每次迭代的常量循环变量。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int sum = 0;\n"
      "    comptime for (let i = 0; i < 4; i += 2) {\n"
      "        sum += i;\n"
      "        comptime if (i == 0) { sum += 10; }\n"
      "        else { comptime if (i == 2) { sum += 20; } }\n"
      "    }\n"
      "    return sum;\n"
      "}\n") == 32);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int sum = 0;\n"
      "    comptime for (let i = 0; i < 3; i++) {\n"
      "        comptime if (i == 2) { sum = 7; }\n"
      "    }\n"
      "    return sum;\n"
      "}\n") == 7);
  // 条件不是常量整数表达式时必须拒绝。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int n = 3;\n"
      "    comptime for (let i = 0; i < n; i++) { }\n"
      "    return 0;\n"
      "}\n") == -2);
  // 常量范围 foreach 也支持编译期展开与可选索引变量。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int sum = 0;\n"
      "    comptime for (let i : 1..=3) {\n"
      "        comptime if (i == 2) { sum += 40; } else { sum += i; }\n"
      "    }\n"
      "    return sum;\n"
      "}\n") == 44);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int sum = 0;\n"
      "    comptime foreach (var idx, var v : 2..5) {\n"
      "        sum += idx * 10 + v;\n"
      "    }\n"
      "    return sum;\n"
      "}\n") == 39);
  // break / continue 作用于 comptime 循环本身，不影响嵌套的运行时循环。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int sum = 0;\n"
      "    comptime for (let i = 0; i < 5; i++) {\n"
      "        sum += i;\n"
      "        if (i == 2) { break; }\n"
      "    }\n"
      "    return sum;\n"
      "}\n") == 3);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int sum = 0;\n"
      "    comptime for (let i = 0; i < 5; i++) {\n"
      "        if (i == 1) { continue; }\n"
      "        if (i == 3) { continue; }\n"
      "        sum += i;\n"
      "    }\n"
      "    return sum;\n"
      "}\n") == 6);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int sum = 0;\n"
      "    comptime for (let i = 0; i < 3; i++) {\n"
      "        int inner = 0;\n"
      "        while (inner < 5) {\n"
      "            if (inner == 1) { break; }\n"
      "            inner++;\n"
      "        }\n"
      "        sum += inner + i;\n"
      "    }\n"
      "    return sum;\n"
      "}\n") == 6);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int sum = 0;\n"
      "    comptime for (let i = 0; i < 3; i++) {\n"
      "        comptime for (let j = 0; j < 3; j++) {\n"
      "            if (j == 1) { continue; }\n"
      "            sum += i * 10 + j;\n"
      "        }\n"
      "    }\n"
      "    return sum;\n"
      "}\n") == 66);
}

TEST_CASE("Integration: compile-time reflection metadata constants",
          "[integration][reflection][comptime]") {
  REQUIRE(compileAndRun(
      "struct Point {\n"
      "    int x;\n"
      "    int y;\n"
      "    func sum() -> int { return x + y; }\n"
      "}\n"
      "class Holder {\n"
      "    int v;\n"
      "}\n"
      "func main() -> int {\n"
      "    int r = @Point.field_count;\n"
      "    if (@Point.is_struct) { r += 4; }\n"
      "    if (!@Point.is_class) { r += 8; }\n"
      "    if (@int.is_integer) { r += 16; }\n"
      "    if (@Point.size == 8) { r += 32; }\n"
      "    if (@Point.field_count() == 2) { r += 64; }\n"
      "    if (@Holder.is_class) { r += 128; }\n"
      "    Point p = Point(1, 2);\n"
      "    if (@typeof(p).is_struct) { r += 256; }\n"
      "    return r;\n"
      "}\n") == 2 + 4 + 8 + 16 + 32 + 64 + 128 + 256);
}

TEST_CASE("Integration: comptime unrolls @T.fields and @T.methods",
          "[integration][reflection][comptime]") {
  // @T.fields 展开为字段元组；obj.[field] 改写为具名字段访问（读写均可）。
  REQUIRE(compileAndRun(
      "struct Point {\n"
      "    int x;\n"
      "    int y;\n"
      "}\n"
      "func main() -> int {\n"
      "    Point p = Point(10, 20);\n"
      "    int sum = 0;\n"
      "    comptime for (var f : @Point.fields) {\n"
      "        sum += p.[f];\n"
      "        if (f.is_public && f.is_mutable) {\n"
      "            p.[f] = p.[f] + f.index;\n"
      "        }\n"
      "    }\n"
      "    return sum * 100 + p.x * 10 + p.y;\n"
      "}\n") == 3121);

  // @T.methods 展开为方法元组；constructor 也计入 methods。
  REQUIRE(compileAndRun(
      "class Box {\n"
      "    int v;\n"
      "    Box(int x) { v = x; }\n"
      "    func value() -> int { return v; }\n"
      "    func add(int d) -> int { return v + d; }\n"
      "}\n"
      "func main() -> int {\n"
      "    int r = 0;\n"
      "    comptime for (var m : @Box.methods) {\n"
      "        comptime if (m.is_public && !m.is_static) {\n"
      "            r += m.index * 10 + m.param_count + 1;\n"
      "        }\n"
      "    }\n"
      "    return r;\n"
      "}\n") == 35);

  // @typeof(expr).fields 与编译期字符串比较（comptime if (field.name == "x")）。
  REQUIRE(compileAndRun(
      "struct Point {\n"
      "    int x;\n"
      "    int y;\n"
      "}\n"
      "func main() -> int {\n"
      "    Point p = Point(10, 20);\n"
      "    int r = 0;\n"
      "    comptime for (var f : @typeof(p).fields) {\n"
      "        comptime if (f.name == \"x\") { r += p.[f]; }\n"
      "        comptime if (f.name == \"y\") { r += p.[f] * 2; }\n"
      "        comptime if (f.name != \"z\") { r += 1; }\n"
      "    }\n"
      "    return r;\n"
      "}\n") == 52);

  // field.type 与 typeof(内置类型) 的编译期比较。
  REQUIRE(compileAndRun(
      "struct Point {\n"
      "    int x;\n"
      "    long y;\n"
      "}\n"
      "func main() -> int {\n"
      "    int r = 0;\n"
      "    comptime for (var f : @Point.fields) {\n"
      "        comptime if (f.type == typeof(int)) { r += 10; }\n"
      "        comptime if (typeof(long) == f.type) { r += 20; }\n"
      "        comptime if (f.type != typeof(int)) { r += 1; }\n"
      "    }\n"
      "    return r;\n"
      "}\n") == 31);

  // 字段/方法上的 [Attr] 特性元数据：attr_count / attrs / has_attr()。
  REQUIRE(compileAndRun(
      "attribute Serial { id: int }\n"
      "attribute Tag {}\n"
      "struct Point {\n"
      "    [Serial] int x;\n"
      "    int y;\n"
      "    [Serial] [Tag] int z;\n"
      "}\n"
      "class Box {\n"
      "    [Serial] func value() -> int { return 7; }\n"
      "    func other() -> int { return 1; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Point p = Point(1, 2, 3);\n"
      "    int r = 0;\n"
      "    comptime for (var f : @Point.fields) {\n"
      "        if (f.attr_count > 0) { r += 10; }\n"
      "        comptime if (f.has_attr(\"Serial\")) { r += p.[f]; }\n"
      "        comptime if (f.attrs == \"Serial,Tag\") { r += 100; }\n"
      "        comptime if (f.has_attr(\"Missing\")) { r += 1000; }\n"
      "    }\n"
      "    comptime for (var m : @Box.methods) {\n"
      "        comptime if (m.has_attr(\"Serial\")) { r += 1000; }\n"
      "    }\n"
      "    return r;\n"
      "}\n") == 1124);
}

TEST_CASE("Integration: reflection tuple map and reduce pipelines",
          "[integration][reflection][comptime]") {
  REQUIRE(compileAndRun(
      "attribute Tag {}\n"
      "struct Point { [Tag] int x; int y; }\n"
      "class Box {\n"
      "    int v;\n"
      "    Box(int x) { v = x; }\n"
      "    func value() -> int { return v; }\n"
      "    func add(int d) -> int { return v + d; }\n"
      "}\n"
      "func main() -> int {\n"
      "    (int, int) idx = @Point.fields.map(f => f.index + 1);\n"
      "    if (idx[0] != 1 || idx[1] != 2) { return 1; }\n"
      "    int total = @Point.fields.reduce(0, (acc, f) => acc + f.index + 1);\n"
      "    if (total != 3) { return 2; }\n"
      "    int mtotal = @Box.methods.reduce(10, (acc, m) => acc + m.param_count);\n"
      "    if (mtotal != 12) { return 3; }\n"
      "    (int, int, int) mparams = @Box.methods.map(m => m.param_count);\n"
      "    if (mparams[0] != 1 || mparams[1] != 0 || mparams[2] != 1) { return 4; }\n"
      "    Point p = Point(4, 5);\n"
      "    int tidx = @typeof(p).fields.reduce(0, (acc, f) => acc + f.index);\n"
      "    if (tidx != 1) { return 5; }\n"
      "    int attrs = @Point.fields.reduce(0, (acc, f) => acc + f.attr_count);\n"
      "    if (attrs != 1) { return 6; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // map 链式组合与 map -> reduce 链式折叠。
  REQUIRE(compileAndRun(
      "struct Point { int x; int y; }\n"
      "class Box {\n"
      "    int v;\n"
      "    Box(int x) { v = x; }\n"
      "    func value() -> int { return v; }\n"
      "    func add(int d) -> int { return v + d; }\n"
      "}\n"
      "func main() -> int {\n"
      "    (int, int) a = @Point.fields.map(f => f.index).map(x => x * 10 + 1);\n"
      "    if (a[0] != 1 || a[1] != 11) { return 1; }\n"
      "    int s = @Point.fields.map(f => f.index + 1).reduce(0, (acc, x) => acc + x * x);\n"
      "    if (s != 5) { return 2; }\n"
      "    int t = @Point.fields.map(f => f.index).map(x => x + 3).reduce(10, (acc, x) => acc + x);\n"
      "    if (t != 17) { return 3; }\n"
      "    int m = @Box.methods.map(m => m.param_count).reduce(0, (acc, c) => acc + c);\n"
      "    if (m != 2) { return 4; }\n"
      "    return 42;\n"
      "}\n") == 42);
  REQUIRE(compileAndRun(
      "struct Point { int x; int y; }\n"
      "func main() -> int {\n"
      "    return @Point.fields.map(f => f.index).reduce(0, x => x);\n"
      "}\n") == -2);

  // 空反射元组：带初始值的 reduce 返回初始值；map 无元素可映射报错。
  REQUIRE(compileAndRun(
      "struct Empty { }\n"
      "func main() -> int {\n"
      "    return @Empty.fields.reduce(7, (acc, f) => acc + f.index);\n"
      "}\n") == 7);
  REQUIRE(compileAndRun(
      "struct Empty { }\n"
      "func main() -> int { return @Empty.fields.map(f => f.index); }\n") ==
          -2);
  // 参数个数错误 / 缺少初始值 / move capture 必须被拒绝。
  REQUIRE(compileAndRun(
      "struct Point { int x; int y; }\n"
      "func main() -> int {\n"
      "    return @Point.fields.reduce(0, f => f.index);\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "struct Point { int x; int y; }\n"
      "func main() -> int { return @Point.fields.reduce(f => f.index); }\n") ==
          -2);
  REQUIRE(compileAndRun(
      "struct Point { int x; int y; }\n"
      "func main() -> int {\n"
      "    int x = 1;\n"
      "    (int, int) t = @Point.fields.map([=x] f => f.index + x);\n"
      "    return t[0];\n"
      "}\n") == -2);
}

TEST_CASE("Integration: generic comptime reflection constants and field type metadata",
          "[integration][reflection][comptime][generic]") {
  REQUIRE(compileAndRun(
      "struct Point { int x; int y; }\n"
      "struct Box { int[] xs; byte![] name; Point[] pts; int n; }\n"
      "func tag<T>() -> int {\n"
      "    comptime if (@T.name == \"int\") { return 10; }\n"
      "    else { comptime if (@T.name == \"Point\") { return 20; } else { return 30; } }\n"
      "}\n"
      "func int_like<T>() -> int {\n"
      "    comptime if (@T.is_integer) { return 1; } else { return 0; }\n"
      "}\n"
      "func slice_like<T>() -> int {\n"
      "    comptime if (@T.is_slice) { return 1; } else { return 0; }\n"
      "}\n"
      "func inspect_fields<T>() -> int {\n"
      "    int r = 0;\n"
      "    comptime for (var f : @T.fields) {\n"
      "        comptime if (f.type.is_slice) { r += 1; }\n"
      "        comptime if (f.type.name == \"byte![]\") { r += 100; }\n"
      "        comptime if (f.type.name == \"int[]\") { r += 10; }\n"
      "    }\n"
      "    return r;\n"
      "}\n"
      "func main() -> int {\n"
      "    return tag<int>() + tag<Point>() + tag<long>()\n"
      "        + int_like<long>() + int_like<bool>() + slice_like<int[]>()\n"
      "        + slice_like<int>() + inspect_fields<Box>();\n"
      "}\n") == 10 + 20 + 30 + 1 + 0 + 1 + 0 + 3 + 100 + 10);
}

TEST_CASE("Integration: foreach", "[integration][foreach]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int[3] a = [1, 2, 3];\n"
      "    var s = 0;\n"
      "    foreach (var x : a) { s += x; }\n"
      "    return s;\n"
      "}\n") == 6);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var s = 0;\n"
      "    foreach (var i : 0..4) { s += i; }\n"
      "    return s;\n"
      "}\n") == 6);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var s = 0;\n"
      "    foreach (var i : 0..=4) { s += i; }\n"
      "    return s;\n"
      "}\n") == 10);
}

TEST_CASE("Integration: array and slice properties", "[integration][array]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int[3] a = [0, 0, 0];\n"
      "    a[0] = 20;\n"
      "    a[1] = 22;\n"
      "    int^ p = a.ptr;\n"
      "    long l = a.len;\n"
      "    int extra = 0;\n"
      "    if (l > 0) { extra = 3; }\n"
      "    return p[0] + p[1] + extra;\n"
      "}\n") == 45);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int[4] a = [10, 20, 12, 0];\n"
      "    int[] s = a[1..3];\n"
      "    s[0] = 40;\n"
      "    int^ p = s.ptr;\n"
      "    long l = a.len + s.len;\n"
      "    int extra = 0;\n"
      "    if (l > 0) { extra = 6; }\n"
      "    return p[0] + p[1] + extra;\n"
      "}\n") == 58);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int[3] a = [20, 22, 3];\n"
      "    long l = a.len + 1;\n"
      "    if (l == 4) { return a[0] + a[1] + 3; }\n"
      "    return 0;\n"
      "}\n") == 45);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int[4] a = [10, 20, 12, 0];\n"
      "    int[] s = a[1..=3];\n"
      "    long l = s.len;\n"
      "    int extra = 0;\n"
      "    if (l > 0) { extra = 3; }\n"
      "    return s[0] + s[2] + extra;\n"
      "}\n") == 23);

  // .len 为 long，但返回/初始化/实参上下文允许隐式收窄为 int 等更窄整数类型。
  REQUIRE(compileAndRun(
      "func len_plus(int[] a) -> int { return a.len + 39; }\n"
      "func len_exact(int[] a) -> int { return a.len; }\n"
      "func take_int(int n) -> int { return n * 10; }\n"
      "func main() -> int {\n"
      "    int[] a = [1, 2, 3];\n"
      "    if (len_plus(a) != 42) { return 1; }\n"
      "    if (len_exact(a) != 3) { return 2; }\n"
      "    int n = a.len;\n"
      "    int m = a.len + 2;\n"
      "    if (n != 3 || m != 5) { return 3; }\n"
      "    if (take_int(a.len) != 30) { return 4; }\n"
      "    return a.len + 39;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: struct value construction", "[integration][struct]") {
  REQUIRE(compileAndRun(
      "struct P { int x; int y; }\n"
      "func main() -> int {\n"
      "    P p = P(40, 2);\n"
      "    return p.x + p.y;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "struct Point<T> { T x; T y; }\n"
      "func main() -> int {\n"
      "    Point<int> p = Point<int>(40, 2);\n"
      "    return p.x + p.y;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: stack object destructors", "[integration][raii]") {
  REQUIRE(compileAndRun(
      "class Box { int value; }\n"
      "class C {\n"
      "    Box^ p;\n"
      "    C(Box^ q) { p = q; }\n"
      "    ~C() { p->value = 42; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    { C c = C(b); }\n"
      "    return b->value;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "class Box { int value; }\n"
      "class C {\n"
      "    Box^ p;\n"
      "    C(Box^ q) { p = q; }\n"
      "    ~C() { p->value = 42; }\n"
      "}\n"
      "func f(Box^ b) -> int {\n"
      "    { C c = C(b); return 0; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    f(b);\n"
      "    return b->value;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "class Box { int value; }\n"
      "class C {\n"
      "    Box^ p;\n"
      "    C(Box^ q) { p = q; }\n"
      "    ~C() { p->value = 42; }\n"
      "}\n"
      "func f(Box^ b) -> void {\n"
      "    C c = C(b);\n"
      "    throw 3;\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    try { f(b); } catch (int e) { }\n"
      "    return b->value;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "class Box { int value; }\n"
      "class C {\n"
      "    Box^ p;\n"
      "    C(Box^ q) { p = q; }\n"
      "    ~C() { p->value = 42; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    {\n"
      "        late C c;\n"
      "        c = C(b);\n"
      "    }\n"
      "    return b->value;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "class Box { int value; }\n"
      "class C {\n"
      "    Box^ p;\n"
      "    C(Box^ q) { p = q; }\n"
      "    ~C() { p->value = p->value + 1; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    { C[3] arr = [C(b), C(b), C(b)]; }\n"
      "    return b->value;\n"
      "}\n") == 3);

  REQUIRE(compileAndRun(
      "class Box { int value; }\n"
      "class C {\n"
      "    Box^ p;\n"
      "    C(Box^ q) { p = q; }\n"
      "    ~C() { p->value = p->value + 1; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    {\n"
      "        late C[2] arr;\n"
      "        arr = [C(b), C(b)];\n"
      "    }\n"
      "    return b->value;\n"
      "}\n") == 2);
}

TEST_CASE("Integration: goto defer registration count", "[integration][goto][defer]") {
  REQUIRE(compileAndRun(
      "class Box { int value; }\n"
      "func f(Box^ b) -> void {\n"
      "    var i = 0;\n"
      "start:\n"
      "    i = i + 1;\n"
      "    defer b->value = b->value + 1;\n"
      "    if (i < 3) { goto start; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    f(b);\n"
      "    return b->value;\n"
      "}\n") == 3);
}

TEST_CASE("Integration: goto cleanup", "[integration][goto][raii]") {
  REQUIRE(compileAndRun(
      "class Box { int value; }\n"
      "func f(Box^ b) -> void {\n"
      "    {\n"
      "        defer b->value = 42;\n"
      "        goto done;\n"
      "    }\n"
      "done:\n"
      "    return;\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    f(b);\n"
      "    return b->value;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "class Box { int value; }\n"
      "class C {\n"
      "    Box^ p;\n"
      "    C(Box^ q) { p = q; }\n"
      "    ~C() { p->value = 42; }\n"
      "}\n"
      "func f(Box^ b) -> void {\n"
      "    {\n"
      "        C c = C(b);\n"
      "        goto done;\n"
      "    }\n"
      "done:\n"
      "    return;\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    f(b);\n"
      "    return b->value;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: out array element destructor", "[integration][out][raii]") {
  REQUIRE(compileAndRun(
      "class Box { int value; }\n"
      "class C {\n"
      "    Box^ p;\n"
      "    C(Box^ q) { p = q; }\n"
      "    ~C() { p->value = p->value + 1; }\n"
      "}\n"
      "func fill(out C[2]& dst, Box^ b) { dst = [C(b), C(b)]; }\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    {\n"
      "        late C[2] arr;\n"
      "        fill(&arr, b);\n"
      "    }\n"
      "    return b->value;\n"
      "}\n") == 2);
}

TEST_CASE("Integration: out object destructor", "[integration][out][raii]") {
  REQUIRE(compileAndRun(
      "class Box { int value; }\n"
      "class C {\n"
      "    Box^ p;\n"
      "    C(Box^ q) { p = q; }\n"
      "    ~C() { p->value = 42; }\n"
      "}\n"
      "func fill(out C& c, Box^ b) { c = C(b); }\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    {\n"
      "        late C c;\n"
      "        fill(&c, b);\n"
      "    }\n"
      "    return b->value;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: unified cleanup order", "[integration][raii][defer]") {
  REQUIRE(compileAndRun(
      "class Box { int value; }\n"
      "class C {\n"
      "    Box^ p;\n"
      "    C(Box^ q) { p = q; }\n"
      "    ~C() { p->value = p->value * 10 + 1; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    {\n"
      "        C c = C(b);\n"
      "        defer b->value = b->value * 10 + 2;\n"
      "    }\n"
      "    return b->value + 20;\n"
      "}\n") == 41);

  REQUIRE(compileAndRun(
      "class Box { int value; }\n"
      "class C {\n"
      "    Box^ p;\n"
      "    C(Box^ q) { p = q; }\n"
      "    ~C() { p->value = p->value * 10 + 1; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    {\n"
      "        defer b->value = b->value * 10 + 2;\n"
      "        C c = C(b);\n"
      "    }\n"
      "    return b->value + 20;\n"
      "}\n") == 32);
}

#ifndef _WIN32
// gettimeofday 是 POSIX 接口，Windows CRT 未导出同名符号，JIT 无法解析。
// Windows 下的 out 参数/结构体传址已由后续 "Integration: out parameters"
// 等用例覆盖。
TEST_CASE("Integration: FFI out reference", "[integration][ffi][out]") {
  REQUIRE(compileAndRun(
      "struct Timeval { long tv_sec; long tv_usec; }\n"
      "extern \"C\" func gettimeofday(out Timeval& tv, byte^ tz) -> int;\n"
      "func main() -> int {\n"
      "    late Timeval tv;\n"
      "    gettimeofday(&tv, null);\n"
      "    if (tv.tv_sec > 0) { return 42; }\n"
      "    return 0;\n"
      "}\n") == 42);
}
#endif

TEST_CASE("Integration: out parameters", "[integration][out]") {
  REQUIRE(compileAndRun(
      "func assign_out(out int& x) { x = 42; }\n"
      "func main() -> int {\n"
      "    late int a;\n"
      "    assign_out(&a);\n"
      "    return a;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func fill(out int[5]& dst) {\n"
      "    dst = [0; 5];\n"
      "    dst[0] = 7;\n"
      "}\n"
      "func main() -> int {\n"
      "    late int[5] a;\n"
      "    fill(&a);\n"
      "    return a[0] + a[1] + 35;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func bad(out int& x) { }\n"
      "func main() -> int {\n"
      "    late int a;\n"
      "    bad(&a);\n"
      "    return 0;\n"
      "}\n") == -2);

  REQUIRE(compileAndRun(
      "func bad_return(out int& x, bool c) -> int {\n"
      "    if (c) { return 0; }\n"
      "    x = 1;\n"
      "    return 0;\n"
      "}\n"
      "func main() -> int {\n"
      "    late int a;\n"
      "    bad_return(&a, true);\n"
      "    return 0;\n"
      "}\n") == -2);

  REQUIRE(compileAndRun(
      "func good(out int& x) -> int {\n"
      "    x = 42;\n"
      "    return 0;\n"
      "}\n"
      "func main() -> int {\n"
      "    late int a;\n"
      "    good(&a);\n"
      "    return a;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "struct P { int x; int y; }\n"
      "func copy_out(out P& dst, P src) { dst = src; }\n"
      "func main() -> int {\n"
      "    P^ s = new P();\n"
      "    s->x = 40;\n"
      "    s->y = 2;\n"
      "    late P dst;\n"
      "    copy_out(&dst, s^);\n"
      "    return dst.x + dst.y;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "struct P { int x; int y; }\n"
      "func bad(out P& dst) { }\n"
      "func main() -> int {\n"
      "    late P p;\n"
      "    bad(&p);\n"
      "    return 0;\n"
      "}\n") == -2);

  REQUIRE(compileAndRun(
      "struct P { int x; int y; }\n"
      "func fill(out P& dst) { dst = P(40, 2); }\n"
      "func main() -> int {\n"
      "    late P p;\n"
      "    fill(&p);\n"
      "    return p.x + p.y;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func assign_out(out int& x) { x = 42; }\n"
      "func main() -> int {\n"
      "    late let int a;\n"
      "    assign_out(&a);\n"
      "    return a;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func assign_out(out int& x) { x = 42; }\n"
      "func main() -> int {\n"
      "    let a = 0;\n"
      "    assign_out(&a);\n"
      "    return a;\n"
      "}\n") == -2);

  REQUIRE(compileAndRun(
      "class C { int x; }\n"
      "func copy_out(out C& dst, C src) { dst = src; }\n"
      "func main() -> int {\n"
      "    C^ s = new C();\n"
      "    s->x = 42;\n"
      "    late C dst;\n"
      "    copy_out(&dst, s^);\n"
      "    return dst.x;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: references", "[integration][reference]") {
  REQUIRE(compileAndRun(
      "func increment(int& x) { x = x + 1; }\n"
      "func main() -> int {\n"
      "    int a = 41;\n"
      "    increment(&a);\n"
      "    return a;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int a = 42;\n"
      "    int& r = &a;\n"
      "    r = r + 1;\n"
      "    return a - 1;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func read(int!& x) -> int { return x; }\n"
      "func main() -> int {\n"
      "    int a = 42;\n"
      "    return read(a);\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func set_element(int[3]& a) { a[1] = 42; }\n"
      "func main() -> int {\n"
      "    int[3] a = [0, 0, 0];\n"
      "    set_element(&a);\n"
      "    return a[1];\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int[3] a = [10, 20, 42];\n"
      "    int i = 1;\n"
      "    int& r = &i;\n"
      "    return a[r + 1];\n"
      "}\n") == 42);
}

TEST_CASE("Integration: array to slice assignment", "[integration][array]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int[3] a = [10, 20, 12];\n"
      "    late int[] s;\n"
      "    s = a;\n"
      "    s[0] = 40;\n"
      "    if (s.len == 3) { return a[0] + 2; }\n"
      "    return 0;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func bind(out int[]& s, int[] src) { s = src; }\n"
      "func main() -> int {\n"
      "    int[3] a = [10, 20, 12];\n"
      "    late int[] s;\n"
      "    bind(&s, a);\n"
      "    return s[0] + s[2] + 20;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: byte slice string reassignment updates length", "[integration][array][slice]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    byte![] x = \"id\";\n"
      "    if (x.len != 2) { return 1; }\n"
      "    x = \"user_id\";\n"
      "    if (x.len != 7) { return 2; }\n"
      "    if (x[0] != 117 || x[2] != 101 || x[6] != 100) { return 3; }\n"
      "    x = \"a\\nb\";\n"
      "    if (x.len != 3) { return 4; }\n"
      "    if (x[0] != 97 || x[1] != 10 || x[2] != 98) { return 5; }\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: float primitive conversions", "[integration][numeric][float]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    float f = 1.5;\n"
      "    if (f < 1.49 || f > 1.51) { return 1; }\n"
      "    double d = f;\n"
      "    if (d < 1.49 || d > 1.51) { return 2; }\n"
      "    float g = d;\n"
      "    if (g < 1.49 || g > 1.51) { return 3; }\n"
      "    double sum = d + f;\n"
      "    if (sum < 2.99 || sum > 3.01) { return 4; }\n"
      "    float[2] arr = [0.5, 2.5];\n"
      "    if (arr[0] < 0.49 || arr[1] > 2.51) { return 5; }\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: fixed array value semantics", "[integration][array]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int[3] a = [1, 2, 3];\n"
      "    int[3] b = a;\n"
      "    b[0] = 9;\n"
      "    return a[0] + b[0] + 32;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func change(int[3] x) -> int { x[0] = 9; return x[0]; }\n"
      "func main() -> int {\n"
      "    int[3] a = [1, 2, 3];\n"
      "    int[3] b = [0, 0, 0];\n"
      "    b = a;\n"
      "    b[1] = 8;\n"
      "    var y = change(a);\n"
      "    return a[0] + a[1] + b[1] + y + 22;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: late array whole assignment", "[integration][array][late]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    late int[5] a;\n"
      "    a = [1, 2, 3, 4, 5];\n"
      "    return a[0] + a[4] + 36;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    late int[100] a;\n"
      "    a = [0; 100];\n"
      "    a[0] = 20;\n"
      "    a[99] = 22;\n"
      "    return a[0] + a[99];\n"
      "}\n") == 42);
}

TEST_CASE("Integration: new array element lifecycle", "[integration][array][raii]") {
  REQUIRE(compileAndRun(
      "class Box { int value; }\n"
      "class C {\n"
      "    static Box^ target;\n"
      "    Box^ p;\n"
      "    C() { p = target; }\n"
      "    ~C() { p->value = p->value + 1; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    C.target = b;\n"
      "    C[] a = new C[3];\n"
      "    delete[] a;\n"
      "    return b->value;\n"
      "}\n") == 3);
}

TEST_CASE("Integration: new array constructor arguments",
          "[integration][array][ctor][copy][move][raii]") {
  // 逐元素构造实参组：new T[]{ (args0), (args1), ... }。
  REQUIRE(compileAndRun(
      "var copies = 0;\n"
      "var moves = 0;\n"
      "var closed = 0;\n"
      "var total = 0;\n"
      "class C {\n"
      "    public int v;\n"
      "    public C(int x) { v = x; total = total + x; }\n"
      "    public C(C& other) { copies = copies + 1; v = other.v + 10; total = total + v; }\n"
      "    public C(C~ other) { moves = moves + 1; v = other.v + 20; total = total + v; other.v = 0; }\n"
      "    public ~C() { closed = closed + 1; }\n"
      "}\n"
      "func main() -> int {\n"
      "    {\n"
      "        C[] a = new C[]{(7), (7), (7)};\n"
      "        if (a.len != 3 || total != 21) { return 1; }\n"
      "        delete[] a;\n"
      "        if (closed != 3) { return 2; }\n"
      "        total = 0;\n"
      "        C src = C(5);\n"
      "        C[] b = new C[2]{(src), (src)};\n"
      "        if (b.len != 2 || copies != 2 || src.v != 5 || total != 35) { return 3; }\n"
      "        delete[] b;\n"
      "        if (closed != 5) { return 4; }\n"
      "        C tmp = C(1);\n"
      "        C[] one = new C[]{(tmp~)};\n"
      "        if (one.len != 1 || moves != 1 || total != 57) { return 5; }\n"
      "        delete[] one;\n"
      "        if (closed != 6) { return 6; }\n"
      "    }\n"
      "    if (closed != 7) { return 7; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 空元素组 () 调用默认构造。
  REQUIRE(compileAndRun(
      "var dclosed = 0;\n"
      "var dsum = 0;\n"
      "class D {\n"
      "    public int v;\n"
      "    public D() { v = 5; dsum = dsum + v; }\n"
      "    public ~D() { dclosed = dclosed + 1; }\n"
      "}\n"
      "func main() -> int {\n"
      "    D[] d = new D[]{(), (), ()};\n"
      "    if (d.len != 3 || dsum != 15) { return 1; }\n"
      "    delete[] d;\n"
      "    if (dclosed != 3) { return 2; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 非 class 元素的空元素组 () 做零初始化。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var a = new int[]{(), (), ()};\n"
      "    if (a.len != 3) { return 1; }\n"
      "    if (a[0] != 0 || a[1] != 0 || a[2] != 0) { return 2; }\n"
      "    a[1] = 7;\n"
      "    delete[] a;\n"
      "    return 42;\n"
      "}\n") == 42);

  // 空花括号对 POD 元素做零初始化。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var a = new int[3]{};\n"
      "    if (a[0] != 0 || a[1] != 0 || a[2] != 0) { return 1; }\n"
      "    a[1] = 7;\n"
      "    delete[] a;\n"
      "    return 42;\n"
      "}\n") == 42);

  // 列表长度与显式数组长度不一致时报错。
  REQUIRE(compileAndRun(
      "class C {\n"
      "    public int v;\n"
      "    public C(int x) { v = x; }\n"
      "}\n"
      "func main() -> int {\n"
      "    C[] s = new C[3]{(1), (2)};\n"
      "    delete[] s;\n"
      "    return 0;\n"
      "}\n") == -2);

  // 显式长度不是编译期常量时不能带逐元素列表。
  REQUIRE(compileAndRun(
      "class C {\n"
      "    public int v;\n"
      "    public C(int x) { v = x; }\n"
      "}\n"
      "func main() -> int {\n"
      "    int n = 2;\n"
      "    C[] s = new C[n]{(1), (2)};\n"
      "    delete[] s;\n"
      "    return 0;\n"
      "}\n") == -2);

  // 数组 new 后禁止圆括号，避免与数组结果再调用混淆。
  REQUIRE(parseRejects(
      "class C {\n"
      "    public int v;\n"
      "    public C(int x) { v = x; }\n"
      "}\n"
      "func main() -> int {\n"
      "    C[] s = new C[2](7);\n"
      "    delete[] s;\n"
      "    return 0;\n"
      "}\n"));
  REQUIRE(parseRejects(
      "class C {\n"
      "    public int v;\n"
      "    public C() { v = 0; }\n"
      "}\n"
      "func main() -> int {\n"
      "    C[] s = new C[2]();\n"
      "    delete[] s;\n"
      "    return 0;\n"
      "}\n"));

  // new T[] 由列表推导长度，至少需要一个元素组。
  REQUIRE(compileAndRun(
      "class C {\n"
      "    public int v;\n"
      "    public C() { v = 0; }\n"
      "}\n"
      "func main() -> int {\n"
      "    C[] s = new C[]{};\n"
      "    delete[] s;\n"
      "    return 0;\n"
      "}\n") == -2);

  // 非 class 元素不支持非空构造参数。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var s = new int[]{(3), (3)};\n"
      "    delete[] s;\n"
      "    return 0;\n"
      "}\n") == -2);
}

TEST_CASE("Integration: repeat array initializer", "[integration][array]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int[10000] a = [0; 10000];\n"
      "    a[0] = 1;\n"
      "    a[9999] = 2;\n"
      "    return a[0] + a[9999] + 39;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int[3] a = [5; 3];\n"
      "    return a[0] + a[2] + 32;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int[] s = [5; 4];\n"
      "    if (s.len == 4) { return s[0] + s[3] + 32; }\n"
      "    return 0;\n"
      "}\n") == 42);

  // 重复表达式以标识符/二元表达式开头时不能被误判为 lambda 捕获列表。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int v = 5;\n"
      "    int[3] a = [v + 1; 3];\n"
      "    return a[0] + a[2] + 30;\n"
      "}\n") == 42);

  // struct 元素可省略期望类型，由重复表达式推导数组类型。
  REQUIRE(compileAndRun(
      "struct P { int x; int y; P(int a, int b) { x = a; y = b; } }\n"
      "func main() -> int {\n"
      "    var arr = [P(7, 2); 3];\n"
      "    return arr[0].x + arr[2].y + 33;\n"
      "}\n") == 42);

  // 嵌套固定数组重复初始化：内层字面量逐元素递归初始化。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int[2][3] m = [[1, 2]; 3];\n"
      "    return m[0][0] + m[1][1] + m[2][0] + m[2][1] + 36;\n"
      "}\n") == 42);

  // class 元素构造调用逐元素构造并逐元素析构（运行时循环路径覆盖 N > 8）。
  REQUIRE(compileAndRun(
      "class Box { int ctor; int dtor; }\n"
      "class C {\n"
      "    Box^ p;\n"
      "    C(Box^ q) { p = q; p->ctor = p->ctor + 1; }\n"
      "    ~C() { p->dtor = p->dtor + 1; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->ctor = 0; b->dtor = 0;\n"
      "    { C[10] arr = [C(b); 10]; }\n"
      "    if (b->ctor == 10 && b->dtor == 10) { return 42; }\n"
      "    return b->ctor * 10 + b->dtor;\n"
      "}\n") == 42);

  // 带拷贝构造的 class 元素逐元素拷贝构造，源对象与数组元素各析构一次。
  REQUIRE(compileAndRun(
      "class Box { int copies; int dtors; }\n"
      "class C {\n"
      "    Box^ p;\n"
      "    C(Box^ q) { p = q; }\n"
      "    C(C& o) { p = o.p; p->copies = p->copies + 1; }\n"
      "    ~C() { p->dtors = p->dtors + 1; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->copies = 0; b->dtors = 0;\n"
      "    {\n"
      "        late C c;\n"
      "        c = C(b);\n"
      "        late C[3] arr;\n"
      "        arr = [c; 3];\n"
      "    }\n"
      "    if (b->copies == 3 && b->dtors == 4) { return 42; }\n"
      "    return b->copies * 10 + b->dtors;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: new array and delete[]", "[integration][array]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var a = new int[3];\n"
      "    a[0] = 20;\n"
      "    a[1] = 22;\n"
      "    long l = a.len;\n"
      "    int extra = 0;\n"
      "    if (l > 0) { extra = 3; }\n"
      "    var r = a[0] + a[1] + extra;\n"
      "    delete[] a;\n"
      "    return r;\n"
      "}\n") == 45);

  // 运行时大小的 new T[n]：分配、写入、返回切片并释放。
  REQUIRE(compileAndRun(
      "func make_fill(byte fill, long n) -> byte[] {\n"
      "    var a = new byte[n];\n"
      "    long i = 0;\n"
      "    while (i < n) { a[i] = fill; i = i + 1; }\n"
      "    return a;\n"
      "}\n"
      "func main() -> int {\n"
      "    long n = 33;\n"
      "    var a = new byte[n];\n"
      "    a[0] = 65;\n"
      "    a[32] = 66;\n"
      "    if (a.len != 33 || a[0] != 65 || a[32] != 66) { return 1; }\n"
      "    var b = make_fill(67, 4);\n"
      "    if (b.len != 4 || b[0] != 67 || b[3] != 67) { return 2; }\n"
      "    delete[] a;\n"
      "    delete[] b;\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: semantic expression types", "[integration][types]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    double[2] a = [1.5, 2.5];\n"
      "    var x = a[0] + a[1];\n"
      "    if (x > 3.9) { return 42; }\n"
      "    return 0;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    double[2] a = [1.5, 2.5];\n"
      "    double^ p = a.ptr;\n"
      "    var x = p[0] + p[1];\n"
      "    if (x > 3.9) { return 42; }\n"
      "    return 0;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "struct P { double x; }\n"
      "func main() -> int {\n"
      "    P^ p = new P();\n"
      "    p->x = 42.0;\n"
      "    var y = p->x;\n"
      "    if (y > 41.0) { return 42; }\n"
      "    return 0;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    double[2][2] a = [[1.5, 2.5], [3.5, 4.5]];\n"
      "    a[1][0] = a[1][0] + 0.5;\n"
      "    if (a[1][0] > 3.9 && a[0][1] > 2.4) { return 42; }\n"
      "    return 0;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    double a = 41.5;\n"
      "    double& r = &a;\n"
      "    r = r + 0.5;\n"
      "    if (a > 41.9) { return 42; }\n"
      "    return 0;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: const integer expressions in array sizes and repeat counts",
          "[integration][array][const]") {
  REQUIRE(compileAndRun(
      "const int N = 3;\n"
      "const int M = N + 1;\n"
      "func main() -> int {\n"
      "    int[N] a = [1, 2, 3];\n"
      "    int[M] b = [7; M];\n"
      "    return a[2] + b[3] + b[0];\n"
      "}\n") == 17);
  REQUIRE(compileAndRun(
      "const int N = 2;\n"
      "func main() -> int {\n"
      "    int[N * 2] a = [0; N * 2];\n"
      "    long s = sizeof(int[N * 2]);\n"
      "    if (s != 16) { return 1; }\n"
      "    return 42;\n"
      "}\n") == 42);
  // 非常量大小 / 重复次数必须被拒绝。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int n = 3;\n"
      "    int[n] a;\n"
      "    return 0;\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int n = 3;\n"
      "    int[3] a = [1; n];\n"
      "    return 0;\n"
      "}\n") == -2);
}

TEST_CASE("Integration: explicit move semantics v1", "[integration][move]") {
  // 移动后源对象的自动析构标志被关闭：只有接收者析构一次。
  REQUIRE(compileAndRun(
      "var count = 0;\n"
      "class Res {\n"
      "    public int id;\n"
      "    public Res(int i) { id = i; }\n"
      "    public ~Res() { count = count + 1; }\n"
      "}\n"
      "func main() -> int {\n"
      "    {\n"
      "        Res r = Res(40);\n"
      "        Res r2 = r~;\n"
      "        if (r2.id != 40) { return 99; }\n"
      "    }\n"
      "    return count;\n"
      "}\n") == 1);

  // 标量移动等价于取值。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int x = 42;\n"
      "    return x~;\n"
      "}\n") == 42);

  // 不可变绑定、只读/引用、字面量均不能移动。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    let x = 42;\n"
      "    return x~;\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    return 42~;\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "func f(int& r) -> int { return r~; }\n"
      "func main() -> int {\n"
      "    int x = 1;\n"
      "    return f(&x);\n"
      "}\n") == -2);

  // 移动后源变量不可再使用（包括再次移动）。
  REQUIRE(compileAndRun(
      "class Res { public int id; public Res(int i) { id = i; } }\n"
      "func main() -> int {\n"
      "    Res r = Res(1);\n"
      "    Res r2 = r~;\n"
      "    return r.id;\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "class Res { public int id; public Res(int i) { id = i; } }\n"
      "func main() -> int {\n"
      "    Res r = Res(1);\n"
      "    Res r2 = r~;\n"
      "    Res r3 = r~;\n"
      "    return 0;\n"
      "}\n") == -2);

  // 重新赋值让变量恢复可用，并重新开启自动析构。
  REQUIRE(compileAndRun(
      "class Res { public int id; public Res(int i) { id = i; } }\n"
      "func main() -> int {\n"
      "    Res r = Res(1);\n"
      "    Res r2 = r~;\n"
      "    r = Res(42);\n"
      "    return r.id;\n"
      "}\n") == 42);
  REQUIRE(compileAndRun(
      "var count = 0;\n"
      "class Res {\n"
      "    public int id;\n"
      "    public Res(int i) { id = i; }\n"
      "    public ~Res() { count = count + 1; }\n"
      "}\n"
      "func main() -> int {\n"
      "    {\n"
      "        Res r = Res(1);\n"
      "        Res r2 = r~;\n"
      "        r = Res(41);\n"
      "    }\n"
      "    return count;\n"
      "}\n") == 2);

  // 移动结果可直接作为按值实参传递。
  REQUIRE(compileAndRun(
      "class Res { public int id; public Res(int i) { id = i; } }\n"
      "func consume(Res r) -> int { return r.id; }\n"
      "func main() -> int {\n"
      "    Res r = Res(42);\n"
      "    return consume(r~);\n"
      "}\n") == 42);
}

TEST_CASE("Integration: self~ movable receiver v1", "[integration][move][self]") {
  // 调用 self~ 方法会消费接收者变量，并关闭调用方自动析构标志；
  // 接收者在 self~ 方法返回时自动析构一次。
  REQUIRE(compileAndRun(
      "var destroyed = 0;\n"
      "class Res {\n"
      "    public int id;\n"
      "    public Res(int i) { id = i; }\n"
      "    public ~Res() { destroyed = destroyed + 1; }\n"
      "    public func consume(self~) -> int { return self.id; }\n"
      "}\n"
      "func main() -> int {\n"
      "    {\n"
      "        Res r = Res(42);\n"
      "        if (r.consume() != 42) { return 1; }\n"
      "    }\n"
      "    return destroyed;\n"
      "}\n") == 1);

  // 消费后的接收者不能再次使用。
  REQUIRE(compileAndRun(
      "class Res {\n"
      "    public int id;\n"
      "    public Res(int i) { id = i; }\n"
      "    public func consume(self~) -> int { return self.id; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Res r = Res(1);\n"
      "    r.consume();\n"
      "    return r.id;\n"
      "}\n") == -2);

  // 不可变绑定 / let 不能作为移动接收者。
  REQUIRE(compileAndRun(
      "class Res {\n"
      "    public int id;\n"
      "    public Res(int i) { id = i; }\n"
      "    public func consume(self~) -> int { return self.id; }\n"
      "}\n"
      "func main() -> int {\n"
      "    let r = Res(1);\n"
      "    return r.consume();\n"
      "}\n") == -2);

  // 普通方法不能在 self 上调用 self~ 方法；self! 只读接收者也不行。
  REQUIRE(compileAndRun(
      "class Res {\n"
      "    public int id;\n"
      "    public Res(int i) { id = i; }\n"
      "    public func consume(self~) -> int { return self.id; }\n"
      "    public func forward() -> int { return self.consume(); }\n"
      "}\n"
      "func main() -> int { Res r = Res(1); return r.forward(); }\n") == -2);
  REQUIRE(compileAndRun(
      "class Res {\n"
      "    public int id;\n"
      "    public Res(int i) { id = i; }\n"
      "    public func consume(self~) -> int { return self.id; }\n"
      "    public func forward(self!) -> int { return self.consume(); }\n"
      "}\n"
      "func main() -> int { Res r = Res(1); return r.forward(); }\n") == -2);

  // self~ 方法可以把 self 继续转发给另一个 self~ 方法，调用方同样被消费，
  // 且接收者析构只发生一次（在最终消费它的 self~ 方法返回时）。
  REQUIRE(compileAndRun(
      "var destroyed = 0;\n"
      "class Res {\n"
      "    public int id;\n"
      "    public Res(int i) { id = i; }\n"
      "    public ~Res() { destroyed = destroyed + 1; }\n"
      "    public func publish(self~) -> int { return self.id; }\n"
      "    public func forward(self~) -> int { return self.publish(); }\n"
      "}\n"
      "func main() -> int {\n"
      "    {\n"
      "        Res r = Res(42);\n"
      "        if (r.forward() != 42) { return 1; }\n"
      "    }\n"
      "    return destroyed;\n"
      "}\n") == 1);
  // self~ 方法提前 return 时接收者仍只析构一次。
  REQUIRE(compileAndRun(
      "var destroyed = 0;\n"
      "class Res {\n"
      "    public int id;\n"
      "    public Res(int i) { id = i; }\n"
      "    public ~Res() { destroyed = destroyed + 1; }\n"
      "    public func consume(self~) -> int {\n"
      "        if (self.id == 0) { return 0; }\n"
      "        return self.id;\n"
      "    }\n"
      "}\n"
      "func main() -> int {\n"
      "    {\n"
      "        Res r = Res(5);\n"
      "        if (r.consume() != 5) { return 1; }\n"
      "    }\n"
      "    return destroyed;\n"
      "}\n") == 1);
}

TEST_CASE("Integration: copy and move constructors v1",
          "[integration][ctor][copy][move]") {
  // 拷贝构造 C(C& other)：C b = a; 与 C b = C(a); 均调用拷贝构造，
  // 源对象保持不变，且源/目标都正常参与析构。
  REQUIRE(compileAndRun(
      "var closed = 0;\n"
      "class Buf {\n"
      "    public int val;\n"
      "    public Buf(int v) { val = v; }\n"
      "    public Buf(Buf& other) { val = other.val + 100; }\n"
      "    public ~Buf() { closed = closed + 1; }\n"
      "}\n"
      "func main() -> int {\n"
      "    {\n"
      "        Buf a = Buf(5);\n"
      "        Buf b = a;\n"
      "        if (b.val != 105) { return 1; }\n"
      "        if (a.val != 5) { return 2; }\n"
      "        Buf c = Buf(a);\n"
      "        if (c.val != 105) { return 3; }\n"
      "    }\n"
      "    return 20 + closed;\n"
      "}\n") == 23);

  // 拷贝构造参数是可变引用：可通过 other 修改源对象字段。
  REQUIRE(compileAndRun(
      "class Buf {\n"
      "    public int val;\n"
      "    public Buf(int v) { val = v; }\n"
      "    public Buf(Buf& other) { val = other.val; other.val = 77; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Buf a = Buf(5);\n"
      "    Buf b = a;\n"
      "    if (b.val != 5) { return 1; }\n"
      "    if (a.val != 77) { return 2; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 移动构造 C(C~ other)：a~ 触发移动构造，源对象的自动析构被关闭，
  // 连续移动只析构最终接收者一次。
  REQUIRE(compileAndRun(
      "var closed = 0;\n"
      "var moved = 0;\n"
      "class Res {\n"
      "    public int val;\n"
      "    public Res(int v) { val = v; }\n"
      "    public Res(Res~ other) { moved = moved + 1; val = other.val; other.val = 0; }\n"
      "    public ~Res() { closed = closed + 1; }\n"
      "}\n"
      "func main() -> int {\n"
      "    {\n"
      "        Res a = Res(41);\n"
      "        Res b = a~;\n"
      "        if (b.val != 41) { return 1; }\n"
      "        Res c = Res(b~);\n"
      "        if (c.val != 41) { return 2; }\n"
      "    }\n"
      "    return moved * 10 + closed;\n"
      "}\n") == 21);

  // return 局部变量：NRVO 直接构造到 sret 返回槽，省去返回拷贝；
  // return a~ 触发移动构造且不再析构局部源对象。
  REQUIRE(compileAndRun(
      "var copies = 0;\n"
      "var closed = 0;\n"
      "class Buf {\n"
      "    public int val;\n"
      "    public Buf(int v) { val = v; }\n"
      "    public Buf(Buf& other) { copies = copies + 1; val = other.val + 1; }\n"
      "    public ~Buf() { closed = closed + 1; }\n"
      "}\n"
      "func make(Buf& src) -> Buf { Buf b = src; return b; }\n"
      "func main() -> int {\n"
      "    {\n"
      "        Buf a = Buf(5);\n"
      "        Buf c = make(&a);\n"
      "        if (c.val != 6) { return 1; }\n"
      "    }\n"
      "    if (copies != 1) { return 2; }\n"
      "    if (closed != 2) { return 3; }\n"
      "    return 42;\n"
      "}\n") == 42);
  REQUIRE(compileAndRun(
      "var moved = 0;\n"
      "var closed = 0;\n"
      "class Res {\n"
      "    public int val;\n"
      "    public Res(int v) { val = v; }\n"
      "    public Res(Res~ other) { moved = moved + 1; val = other.val; other.val = 0; }\n"
      "    public ~Res() { closed = closed + 1; }\n"
      "}\n"
      "func make() -> Res { Res a = Res(41); return a~; }\n"
      "func main() -> int {\n"
      "    {\n"
      "        Res b = make();\n"
      "        if (b.val != 41) { return 1; }\n"
      "    }\n"
      "    if (moved != 1) { return 2; }\n"
      "    if (closed != 1) { return 3; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 派生类拷贝构造自动调用基类拷贝构造（基类子对象在偏移 0）。
  REQUIRE(compileAndRun(
      "var baseCopies = 0;\n"
      "class Base {\n"
      "    public int x;\n"
      "    public Base(int v) { x = v; }\n"
      "    public Base(Base& other) { baseCopies = baseCopies + 1; x = other.x + 1; }\n"
      "}\n"
      "class Derived : Base {\n"
      "    public int y;\n"
      "    public Derived(int a, int b) : base(a) { y = b; }\n"
      "    public Derived(Derived& other) { y = other.y + 10; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Derived d = Derived(1, 2);\n"
      "    Derived e = d;\n"
      "    if (e.x != 2) { return 1; }\n"
      "    if (e.y != 12) { return 2; }\n"
      "    if (baseCopies != 1) { return 3; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 重复定义拷贝构造函数报语义错误。
  REQUIRE(compileAndRun(
      "class X {\n"
      "    public int v;\n"
      "    public X(int x) { v = x; }\n"
      "    public X(X& a) { v = a.v; }\n"
      "    public X(X& b) { v = b.v; }\n"
      "}\n"
      "func main() -> int { return 0; }\n") == -2);
}

TEST_CASE("Integration: copy and move assignment operators v1",
          "[integration][assign][copy][move]") {
  REQUIRE(compileAndRun(
      "var assigned = 0;\n"
      "var closed = 0;\n"
      "class Buf {\n"
      "    public int val;\n"
      "    public Buf(int v) { val = v; }\n"
      "    public operator=(Buf& other) { assigned = assigned + 1; val = other.val + 20; }\n"
      "    public operator=(Buf~ other) { assigned = assigned + 10; val = other.val + 30; other.val = 0; }\n"
      "    public ~Buf() { closed = closed + 1; }\n"
      "}\n"
      "func copy_to(Buf& dst, Buf& src) { dst = src; }\n"
      "func main() -> int {\n"
      "    {\n"
      "        Buf a = Buf(5);\n"
      "        Buf b = Buf(7);\n"
      "        b = a;\n"
      "        if (b.val != 25 || assigned != 1) { return 1; }\n"
      "        copy_to(&b, &a);\n"
      "        if (b.val != 25 || assigned != 2) { return 2; }\n"
      "        b = a~;\n"
      "        if (b.val != 35 || assigned != 12) { return 3; }\n"
      "    }\n"
      "    if (closed != 1) { return 4; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 未定义赋值运算符时保持原有按位赋值语义。
  REQUIRE(compileAndRun(
      "class Plain {\n"
      "    public int v;\n"
      "    public Plain(int x) { v = x; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Plain a = Plain(40);\n"
      "    Plain b = Plain(0);\n"
      "    b = a;\n"
      "    if (b.v != 40) { return 1; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 重复定义拷贝赋值运算符报语义错误。
  REQUIRE(compileAndRun(
      "class X {\n"
      "    public int v;\n"
      "    public X(int x) { v = x; }\n"
      "    public operator=(X& a) { v = a.v; }\n"
      "    public operator=(X& b) { v = b.v; }\n"
      "}\n"
      "func main() -> int { return 0; }\n") == -2);
}

TEST_CASE("Integration: new expression copy and move construction",
          "[integration][new][copy][move]") {
  REQUIRE(compileAndRun(
      "var copies = 0;\n"
      "var moves = 0;\n"
      "var closed = 0;\n"
      "class C {\n"
      "    public int v;\n"
      "    public C(int x) { v = x; }\n"
      "    public C(C& other) { copies = copies + 1; v = other.v + 100; }\n"
      "    public C(C~ other) { moves = moves + 1; v = other.v + 200; other.v = 0; }\n"
      "    public ~C() { closed = closed + 1; }\n"
      "}\n"
      "func main() -> int {\n"
      "    {\n"
      "        C a = C(5);\n"
      "        C^ p = new C(a);\n"
      "        if (p->v != 105 || copies != 1) { return 1; }\n"
      "        C^ q = new C(a~);\n"
      "        if (q->v != 205 || moves != 1) { return 2; }\n"
      "        C^ r = new C(7);\n"
      "        if (r->v != 7) { return 3; }\n"
      "        delete p;\n"
      "        delete q;\n"
      "        delete r;\n"
      "    }\n"
      "    if (closed != 3) { return 4; }\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: temporary assignment selects move/copy operator and destroys temporary",
          "[integration][assign][move][temporary]") {
  REQUIRE(compileAndRun(
      "var closed = 0;\n"
      "var assignC = 0;\n"
      "var assignM = 0;\n"
      "class C {\n"
      "    public int v;\n"
      "    public C(int x) { v = x; }\n"
      "    public operator=(C& other) { assignC = assignC + 1; v = other.v + 10; }\n"
      "    public operator=(C~ other) { assignM = assignM + 1; v = other.v + 20; other.v = 0; }\n"
      "    public ~C() { closed = closed + 1; }\n"
      "}\n"
      "func make_c(int x) -> C { return C(x); }\n"
      "class OnlyCopy {\n"
      "    public int v;\n"
      "    public OnlyCopy(int x) { v = x; }\n"
      "    public operator=(OnlyCopy& other) { assignC = assignC + 1; v = other.v + 5; }\n"
      "}\n"
      "func main() -> int {\n"
      "    {\n"
      "        C a = C(1);\n"
      "        a = C(5);\n"
      "        if (a.v != 25 || assignM != 1) { return 1; }\n"
      "        a = make_c(7);\n"
      "        if (a.v != 27 || assignM != 2) { return 2; }\n"
      "        OnlyCopy b = OnlyCopy(1);\n"
      "        b = OnlyCopy(4);\n"
      "        if (b.v != 9 || assignC != 1) { return 3; }\n"
      "    }\n"
      "    if (closed != 3) { return 4; }\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: by-value class parameter copy/move and destructor",
          "[integration][parameter][copy][move][raii]") {
  REQUIRE(compileAndRun(
      "var copies = 0;\n"
      "var moves = 0;\n"
      "var closed = 0;\n"
      "class C {\n"
      "    public int v;\n"
      "    public C(int x) { v = x; }\n"
      "    public C(C& other) { copies = copies + 1; v = other.v + 10; }\n"
      "    public C(C~ other) { moves = moves + 1; v = other.v + 20; other.v = 0; }\n"
      "    public ~C() { closed = closed + 1; }\n"
      "}\n"
      "func read(C c) -> int {\n"
      "    if (c.v < 0) { return -1; }\n"
      "    return c.v;\n"
      "}\n"
      "func throw_with(C c) -> int {\n"
      "    throw 7;\n"
      "    return c.v;\n"
      "}\n"
      "class Holder {\n"
      "    public int offset;\n"
      "    public Holder(int b) { offset = b; }\n"
      "    public func take(C c) -> int { return offset + c.v; }\n"
      "}\n"
      "func main() -> int {\n"
      "    {\n"
      "        C a = C(5);\n"
      "        if (read(a) != 15 || copies != 1) { return 1; }\n"
      "        if (read(C(7)) != 7) { return 2; }\n"
      "        Holder h = Holder(10);\n"
      "        if (h.take(a) != 25 || copies != 2) { return 3; }\n"
      "        C b = C(3);\n"
      "        if (read(b~) != 23 || moves != 1) { return 4; }\n"
      "        try {\n"
      "            throw_with(a);\n"
      "        } catch (int e) {\n"
      "            if (e != 7 || copies != 3) { return 5; }\n"
      "        }\n"
      "    }\n"
      "    if (closed != 6) { return 6; }\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: by-value class parameter through virtual and interface dispatch",
          "[integration][interface][virtual][parameter][copy][move][raii]") {
  REQUIRE(compileAndRun(
      "var copies = 0;\n"
      "var moves = 0;\n"
      "var closed = 0;\n"
      "class C {\n"
      "    public int v;\n"
      "    public C(int x) { v = x; }\n"
      "    public C(C& other) { copies = copies + 1; v = other.v + 10; }\n"
      "    public C(C~ other) { moves = moves + 1; v = other.v + 20; other.v = 0; }\n"
      "    public ~C() { closed = closed + 1; }\n"
      "}\n"
      "interface BaseI { func take(C c) -> int; }\n"
      "interface I : BaseI { func extra() -> int; }\n"
      "class Impl : I {\n"
      "    public int off;\n"
      "    public Impl(int o) { off = o; }\n"
      "    public func take(C c) -> int { return off + c.v; }\n"
      "    public func extra() -> int { return 1; }\n"
      "}\n"
      "class Base {\n"
      "    public int off;\n"
      "    public Base(int o) { off = o; }\n"
      "    public virtual func take(C c) -> int { return off + c.v; }\n"
      "}\n"
      "class Derived : Base {\n"
      "    public Derived(int o) : base(o) {}\n"
      "    public override func take(C c) -> int { return off + c.v + 1000; }\n"
      "}\n"
      "func main() -> int {\n"
      "    {\n"
      "        C a = C(5);\n"
      "        I^ i = new Impl(10);\n"
      "        if (i->take(a) != 25) { return 1; }\n"
      "        if (copies != 1) { return 2; }\n"
      "        Base^ b = new Derived(20);\n"
      "        if (b->take(a) != 1035) { return 3; }\n"
      "        if (copies != 2) { return 4; }\n"
      "        C tmp = C(1);\n"
      "        if (i->take(tmp~) != 31) { return 5; }\n"
      "        if (moves != 1) { return 6; }\n"
      "        I val = new Impl(10);\n"
      "        if (val.take(a) != 25) { return 7; }\n"
      "        if (copies != 3) { return 8; }\n"
      "    }\n"
      "    if (closed != 5) { return 9; }\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: NRVO and copy elision",
          "[integration][rvo][copy][move][ctor]") {
  // NRVO：返回局部对象时直接构造在 sret 返回槽中，调用方的接收变量
  // 也直接共用该槽；工厂转发同样零拷贝、零移动。
  REQUIRE(compileAndRun(
      "var copies = 0;\n"
      "var moves = 0;\n"
      "var closed = 0;\n"
      "class C {\n"
      "    public int v;\n"
      "    public C(int x) { v = x; }\n"
      "    public C(C& other) { copies = copies + 1; v = other.v + 1; }\n"
      "    public C(C~ other) { moves = moves + 1; v = other.v + 2; other.v = 0; }\n"
      "    public ~C() { closed = closed + 1; }\n"
      "}\n"
      "func make(int x) -> C { C b = C(x); return b; }\n"
      "func relay(int x) -> C { return make(x); }\n"
      "func main() -> int {\n"
      "    {\n"
      "        C a = make(5);\n"
      "        if (a.v != 5) { return 1; }\n"
      "        C b = relay(7);\n"
      "        if (b.v != 7) { return 2; }\n"
      "    }\n"
      "    if (copies != 0) { return 3; }\n"
      "    if (moves != 0) { return 4; }\n"
      "    if (closed != 2) { return 5; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 多个 return 都返回同一个局部变量、类方法返回局部对象也走 NRVO；
  // 返回对象只由调用方析构一次。
  REQUIRE(compileAndRun(
      "var copies = 0;\n"
      "var moves = 0;\n"
      "var closed = 0;\n"
      "class C {\n"
      "    public int v;\n"
      "    public C(int x) { v = x; }\n"
      "    public C(C& other) { copies = copies + 1; v = other.v + 1; }\n"
      "    public C(C~ other) { moves = moves + 1; v = other.v + 2; other.v = 0; }\n"
      "    public ~C() { closed = closed + 1; }\n"
      "}\n"
      "class Maker {\n"
      "    public int off;\n"
      "    public Maker(int o) { off = o; }\n"
      "    public func pick(int x) -> C {\n"
      "        C b = C(x + off);\n"
      "        if (x < 0) { b.v = b.v + 1; return b; }\n"
      "        b.v = b.v + 10;\n"
      "        return b;\n"
      "    }\n"
      "}\n"
      "func maybe(int x) -> C {\n"
      "    C b = C(x);\n"
      "    if (x > 0) { b.v = b.v + 100; return b; }\n"
      "    return b;\n"
      "}\n"
      "func main() -> int {\n"
      "    {\n"
      "        Maker m = Maker(10);\n"
      "        C a = m.pick(-3);\n"
      "        if (a.v != 8) { return 1; }\n"
      "        C b = m.pick(5);\n"
      "        if (b.v != 25) { return 2; }\n"
      "        C c = maybe(2);\n"
      "        if (c.v != 102) { return 3; }\n"
      "        C d = maybe(-2);\n"
      "        if (d.v != -2) { return 4; }\n"
      "    }\n"
      "    if (copies != 0 || moves != 0) { return 5; }\n"
      "    if (closed != 4) { return 6; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // URVO：return C(x) 直接构造进 sret，不产生临时对象。
  REQUIRE(compileAndRun(
      "var copies = 0;\n"
      "var moves = 0;\n"
      "var closed = 0;\n"
      "class C {\n"
      "    public int v;\n"
      "    public C(int x) { v = x; }\n"
      "    public C(C& other) { copies = copies + 1; v = other.v + 1; }\n"
      "    public C(C~ other) { moves = moves + 1; v = other.v + 2; other.v = 0; }\n"
      "    public ~C() { closed = closed + 1; }\n"
      "}\n"
      "func temp_ret(int x) -> C { return C(x); }\n"
      "func main() -> int {\n"
      "    {\n"
      "        C a = temp_ret(11);\n"
      "        if (a.v != 11) { return 1; }\n"
      "    }\n"
      "    if (copies != 0 || moves != 0) { return 2; }\n"
      "    if (closed != 1) { return 3; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // NRVO 对象在 throw 展开时仍由被调函数清理一次。
  REQUIRE(compileAndRun(
      "var closed = 0;\n"
      "class C {\n"
      "    public int v;\n"
      "    public C(int x) { v = x; }\n"
      "    public ~C() { closed = closed + 1; }\n"
      "}\n"
      "func boom(int x) -> C { C b = C(x); throw 7; return b; }\n"
      "func main() -> int {\n"
      "    try {\n"
      "        C x = boom(3);\n"
      "    } catch (int e) {\n"
      "        if (e != 7) { return 1; }\n"
      "    }\n"
      "    if (closed != 1) { return 2; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 返回表达式不一致时保守放弃 NRVO，原有拷贝/析构语义保持正确。
  REQUIRE(compileAndRun(
      "var copies = 0;\n"
      "var closed = 0;\n"
      "class C {\n"
      "    public int v;\n"
      "    public C(int x) { v = x; }\n"
      "    public C(C& other) { copies = copies + 1; v = other.v + 1; }\n"
      "    public ~C() { closed = closed + 1; }\n"
      "}\n"
      "func choose(int x) -> C {\n"
      "    if (x > 0) {\n"
      "        C b = C(x);\n"
      "        return b;\n"
      "    }\n"
      "    return C(9);\n"
      "}\n"
      "func main() -> int {\n"
      "    {\n"
      "        C a = choose(1);\n"
      "        if (a.v != 2) { return 1; }\n"
      "        C b = choose(-1);\n"
      "        if (b.v != 9) { return 2; }\n"
      "    }\n"
      "    if (copies != 1) { return 3; }\n"
      "    if (closed != 3) { return 4; }\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: returning views of local stack storage is rejected",
          "[integration][lifetime]") {
  // 局部数组返回为切片 / 切片区间 / .ptr 指针。
  REQUIRE(compileAndRun(
      "func f() -> int[] {\n"
      "    int[3] a = [1, 2, 3];\n"
      "    return a;\n"
      "}\n"
      "func main() -> int { return 0; }\n") == -2);
  REQUIRE(compileAndRun(
      "func f() -> int[] {\n"
      "    int[3] a = [1, 2, 3];\n"
      "    return a[0..2];\n"
      "}\n"
      "func main() -> int { return 0; }\n") == -2);
  REQUIRE(compileAndRun(
      "func f() -> int^ {\n"
      "    int[3] a = [1, 2, 3];\n"
      "    return a.ptr;\n"
      "}\n"
      "func main() -> int { return 0; }\n") == -2);
  // 返回局部变量的地址 / 指针。
  REQUIRE(compileAndRun(
      "func f() -> int^ {\n"
      "    int x = 1;\n"
      "    return ^x;\n"
      "}\n"
      "func main() -> int { return 0; }\n") == -2);

  // 经中间 slice / 指针变量转发的局部栈视图。
  REQUIRE(compileAndRun(
      "func f() -> int[] {\n"
      "    int[3] a = [1, 2, 3];\n"
      "    int[] s = a;\n"
      "    return s;\n"
      "}\n"
      "func main() -> int { return 0; }\n") == -2);
  REQUIRE(compileAndRun(
      "func f() -> int[] {\n"
      "    int[3] a = [1, 2, 3];\n"
      "    int[] s = a[0..2];\n"
      "    return s;\n"
      "}\n"
      "func main() -> int { return 0; }\n") == -2);
  REQUIRE(compileAndRun(
      "func f() -> int^ {\n"
      "    int[3] a = [1, 2, 3];\n"
      "    int^ p = a.ptr;\n"
      "    return p;\n"
      "}\n"
      "func main() -> int { return 0; }\n") == -2);

  // 经字段 / 数组元素 / 堆对象构造参数转发。
  REQUIRE(compileAndRun(
      "struct Holder { int^ p; }\n"
      "func f() -> int^ {\n"
      "    int x = 1;\n"
      "    Holder h = Holder(^x);\n"
      "    return h.p;\n"
      "}\n"
      "func main() -> int { return 0; }\n") == -2);
  REQUIRE(compileAndRun(
      "struct Holder { int^ p; }\n"
      "func f() -> Holder {\n"
      "    int x = 1;\n"
      "    Holder h = Holder(^x);\n"
      "    return h;\n"
      "}\n"
      "func main() -> int { return 0; }\n") == -2);
  REQUIRE(compileAndRun(
      "struct Holder { int^ p; }\n"
      "func f() -> Holder {\n"
      "    int x = 1;\n"
      "    Holder[1] hs = [Holder(^x)];\n"
      "    return hs[0];\n"
      "}\n"
      "func main() -> int { return 0; }\n") == -2);
  REQUIRE(compileAndRun(
      "class Box {\n"
      "    public int^ p;\n"
      "    public Box(int^ q) { p = q; }\n"
      "}\n"
      "func f() -> Box^ {\n"
      "    int x = 1;\n"
      "    Box^ b = new Box(^x);\n"
      "    return b;\n"
      "}\n"
      "func main() -> int { return 0; }\n") == -2);

  // 安全路径：按值返回局部数组、返回参数切片、返回堆内存仍合法。
  REQUIRE(compileAndRun(
      "func f() -> int[3] {\n"
      "    int[3] a = [40, 1, 1];\n"
      "    return a;\n"
      "}\n"
      "func main() -> int {\n"
      "    int[3] a = f();\n"
      "    return a[0] + a[1] + a[2];\n"
      "}\n") == 42);
  REQUIRE(compileAndRun(
      "func first(int[] s) -> int {\n"
      "    int[] view = s;\n"
      "    return view[0];\n"
      "}\n"
      "func main() -> int {\n"
      "    int[3] a = [42, 0, 0];\n"
      "    return first(a);\n"
      "}\n") == 42);
  REQUIRE(compileAndRun(
      "func rebound(int[] p) -> int[] {\n"
      "    int[3] a = [1, 2, 3];\n"
      "    int[] s = a;\n"
      "    s = p;\n"
      "    return s;\n"
      "}\n"
      "func main() -> int {\n"
      "    int[3] b = [42, 0, 0];\n"
      "    return rebound(b)[0];\n"
      "}\n") == 42);
  REQUIRE(compileAndRun(
      "class Box { public int v; public Box(int x) { v = x; } }\n"
      "func f() -> Box^ {\n"
      "    Box^ p = new Box(42);\n"
      "    return p;\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ p = f();\n"
      "    return p->v;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: aggregate ABI signatures are frozen",
          "[integration][abi]") {
  std::string ir = compileToIR(
      "struct Pair { int a; double b; }\n"
      "func add_pair(Pair p) -> Pair { p.a = p.a + 1; return p; }\n"
      "func sum_arr(int[3] a) -> int { return a[0] + a[1] + a[2]; }\n"
      "func sum_slice(int[] s) -> int { return s[0]; }\n"
      "func make_tuple() -> (int, double) { return (1, 2.5); }\n"
      "func main() -> int { return 0; }\n",
      false);
  REQUIRE(!ir.empty());
  // 布局：结构体字段顺序、切片 {ptr, i64}。
  REQUIRE(ir.find("%Pair = type { i32, double }") != std::string::npos);
  REQUIRE(ir.find("%Slice_int = type { ptr, i64 }") != std::string::npos);
  // 类型：结构体按值参数 + sret 返回；固定数组按值；切片按值；元组按值返回。
  REQUIRE(ir.find("define void @\"add_pair@Pair\"(ptr %sret, %Pair %p)") !=
          std::string::npos);
  REQUIRE(ir.find("define i32 @\"sum_arr@int[3]\"([3 x i32] %a)") !=
          std::string::npos);
  REQUIRE(ir.find("define i32 @\"sum_slice@int[]\"(%Slice_int %s)") !=
          std::string::npos);
  REQUIRE(ir.find("define { i32, double } @make_tuple()") !=
          std::string::npos);

  // 结构体按值传递/返回（含嵌套结构体与 double 字段）端到端行为一致。
  REQUIRE(compileAndRun(
      "struct Inner { double x; double y; }\n"
      "struct Outer { Inner a; Inner b; }\n"
      "func make_outer() -> Outer {\n"
      "    return Outer(Inner(20.5, 1.0), Inner(19.5, 1.0));\n"
      "}\n"
      "func sum_outer(Outer o) -> double {\n"
      "    return o.a.x + o.a.y + o.b.x + o.b.y;\n"
      "}\n"
      "func main() -> int {\n"
      "    Outer o = make_outer();\n"
      "    var s = sum_outer(o);\n"
      "    if (s > 41.9) { return 42; }\n"
      "    return 0;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: tuple access and destructuring", "[integration][tuple]") {
  REQUIRE(compileAndRun(
      "func pair() -> (int, int) { return (20, 22); }\n"
      "func main() -> int {\n"
      "    var (a, b) = pair();\n"
      "    var t = (1, 2);\n"
      "    return a + b + t[0] + t[1];\n"
      "}\n") == 45);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var t = (20, 22);\n"
      "    var u = (1, 1);\n"
      "    t = u;\n"
      "    if (t == u && t != (1, 2)) { return 42; }\n"
      "    return 0;\n"
      "}\n") == 42);
  REQUIRE(compileAndRun(
      "func pair() -> (int, int) { return (20, 22); }\n"
      "func main() -> int {\n"
      "    if (pair() == (20, 22)) {\n"
      "        var a = (1, (2, 2.5));\n"
      "        var b = (1, (2, 2.5));\n"
      "        var c = (1, (2, 3.5));\n"
      "        if (a == b && a != c) { return 42; }\n"
      "    }\n"
      "    return 0;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: nested slice literals", "[integration][array]") {
  // 二维切片字面量：外层切片元素为内层切片结构体。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int[][] s = [[1, 2], [3, 4]];\n"
      "    if (s[0][0] != 1) { return 1; }\n"
      "    if (s[0][1] != 2) { return 2; }\n"
      "    if (s[1][0] != 3) { return 3; }\n"
      "    if (s[1][1] != 4) { return 4; }\n"
      "    s[1][0] = 9;\n"
      "    if (s[1][0] != 9) { return 5; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 三维切片 + 不等长行（ragged）+ 取出行切片复用。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int[][][] cube = [[[1, 2], [3, 4]], [[5, 6], [7, 8]]];\n"
      "    if (cube[0][1][0] != 3) { return 1; }\n"
      "    if (cube[1][0][1] != 6) { return 2; }\n"
      "    if (cube[1][1][1] != 8) { return 3; }\n"
      "    int[][] ragged = [[1], [2, 3, 4], []];\n"
      "    if (ragged[0][0] != 1) { return 4; }\n"
      "    if (ragged[1][2] != 4) { return 5; }\n"
      "    ragged[1][2] = 7;\n"
      "    if (ragged[1][2] != 7) { return 6; }\n"
      "    int[] row = ragged[1];\n"
      "    if (row.len != 3 || row[0] != 2 || row[2] != 7) { return 7; }\n"
      "    int[] empty = ragged[2];\n"
      "    if (empty.len != 0) { return 8; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 赋值与调用实参上下文中的嵌套切片字面量：借助目标/形参类型确定切片类型。
  REQUIRE(compileAndRun(
      "func sum2d(int[][] m) -> int {\n"
      "    return m[0][0] + m[1][1];\n"
      "}\n"
      "func main() -> int {\n"
      "    int[][] s = [[1, 2], [3, 4]];\n"
      "    s = [[5, 6], [7, 8]];\n"
      "    if (s.len != 2 || s[0][0] != 5 || s[1][1] != 8) { return 1; }\n"
      "    int[] flat = [1, 2];\n"
      "    flat = [7];\n"
      "    if (flat.len != 1 || flat[0] != 7) { return 2; }\n"
      "    if (sum2d([[10, 20], [30, 40]]) != 50) { return 3; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 切片字面量底层数据在当前栈帧，返回它会产生悬垂切片，必须拒绝。
  REQUIRE(compileAndRun(
      "func bad() -> int[] { return [1, 2]; }\n"
      "func main() -> int { return 0; }\n") == -2);

  // 固定二维数组维度不一致、切片字面量元素类型不匹配均报错。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int[2][2] m = [[1, 2], [3]];\n"
      "    return 0;\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int[][] s = [[1, 2], 3];\n"
      "    return 0;\n"
      "}\n") == -2);
}

TEST_CASE("Integration: member access on subscript elements",
          "[integration][array][member]") {
  REQUIRE(compileAndRun(
      "struct P { int x; }\n"
      "func read(P& r) -> int { return r.x; }\n"
      "func main() -> int {\n"
      "    P[2] ps = [P(9), P(10)];\n"
      "    if (ps[1].x != 10) { return 1; }\n"
      "    ps[0].x = 7;\n"
      "    if (ps[0].x != 7) { return 2; }\n"
      "    if (read(ps[1]) != 10) { return 3; }\n"
      "    P[] sp = new P[2]{};\n"
      "    sp[1].x = 11;\n"
      "    if (sp[1].x != 11) { return 4; }\n"
      "    P[2][2] grid = [[P(1), P(2)], [P(3), P(4)]];\n"
      "    grid[1][0].x = 13;\n"
      "    if (grid[1][0].x != 13) { return 5; }\n"
      "    return 42;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "class C {\n"
      "    int x;\n"
      "    C(int v) { x = v; }\n"
      "    func value() -> int { return x; }\n"
      "}\n"
      "func main() -> int {\n"
      "    late C[2] arr;\n"
      "    arr = [C(9), C(10)];\n"
      "    if (arr[1].x != 10) { return 1; }\n"
      "    arr[0].x = 7;\n"
      "    if (arr[0].x != 7) { return 2; }\n"
      "    if (arr[0].value() != 7) { return 3; }\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: named tuple field access", "[integration][tuple]") {
  REQUIRE(compileAndRun(
      "func sum((int a, int b) p) -> int {\n"
      "    return p.a + p.b;\n"
      "}\n"
      "func make() -> (int x, int y) { return (10, 20); }\n"
      "func main() -> int {\n"
      "    (int x, int y) p = (10, 20);\n"
      "    if (p.x != 10) { return 1; }\n"
      "    if (p.y != 20) { return 2; }\n"
      "    if (p[0] != 10) { return 3; }\n"
      "    if (p[1] != 20) { return 4; }\n"
      "    p.x = 30;\n"
      "    p.y += 2;\n"
      "    if (p.x != 30) { return 5; }\n"
      "    if (p.y != 22) { return 6; }\n"
      "    if (sum((1, 2)) != 3) { return 7; }\n"
      "    var q = make();\n"
      "    if (q.x != 10) { return 8; }\n"
      "    if (q.y != 20) { return 9; }\n"
      "    if (sum(q) != 30) { return 10; }\n"
      "    var (a, b) = q;\n"
      "    if (a != 10 || b != 20) { return 11; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 函数形参上的命名元组字段可读写。
  REQUIRE(compileAndRun(
      "func bump((int a, int b) p) -> int {\n"
      "    p.a = p.a + 1;\n"
      "    return p.a * 10 + p.b;\n"
      "}\n"
      "func main() -> int { return bump((1, 2)); }\n") == 22);

  // 未知字段名、无名元组字段访问、重复字段名均报错。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    (int x, int y) p = (1, 2);\n"
      "    return p.z;\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var p = (1, 2);\n"
      "    return p.x;\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    (int x, int x) p = (1, 2);\n"
      "    return p.x;\n"
      "}\n") == -2);
  REQUIRE(parseRejects(
      "func main() -> int {\n"
      "    (int x, int) p = (1, 2);\n"
      "    return 0;\n"
      "}\n"));
}

TEST_CASE("Integration: tuple ordered comparison", "[integration][tuple]") {
  // 逐元素字典序：先比较第一个不同元素，包含嵌套元组与浮点字段。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var a = (1, 2);\n"
      "    var b = (1, 3);\n"
      "    if (!(a < b)) { return 1; }\n"
      "    if (!(a <= b)) { return 2; }\n"
      "    if (b <= a) { return 3; }\n"
      "    if (!(b > a)) { return 4; }\n"
      "    if (!(b >= a)) { return 5; }\n"
      "    if (a >= b) { return 6; }\n"
      "    var c = (1, 2);\n"
      "    if (a < c) { return 7; }\n"
      "    if (!(a <= c)) { return 8; }\n"
      "    if (!(a >= c)) { return 9; }\n"
      "    if (a > c) { return 10; }\n"
      "    return 42;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var n1 = ((1, 2), 5);\n"
      "    var n2 = ((1, 2), 6);\n"
      "    if (!(n1 < n2)) { return 1; }\n"
      "    if (!(n2 > n1)) { return 2; }\n"
      "    if (n1 >= n2) { return 3; }\n"
      "    if (!(n1 <= n1)) { return 4; }\n"
      "    var f1 = (1, 2.5);\n"
      "    var f2 = (1, 2.5);\n"
      "    if (!(f1 <= f2)) { return 5; }\n"
      "    if (!(f1 >= f2)) { return 6; }\n"
      "    if (f1 < f2) { return 7; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 元组有序比较要求两侧是相同元组类型。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var a = (1, 2);\n"
      "    if (a < 1) { return 1; }\n"
      "    return 0;\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var a = (1, 2);\n"
      "    var b = (1, 2, 3);\n"
      "    if (a < b) { return 1; }\n"
      "    return 0;\n"
      "}\n") == -2);

  // 元素不可排序（如 literalview 字符串）时拒绝。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var a = (1, \"a\");\n"
      "    var b = (1, \"b\");\n"
      "    if (a < b) { return 1; }\n"
      "    return 0;\n"
      "}\n") == -2);
}

TEST_CASE("Integration: match struct destructuring", "[integration][match]") {
  REQUIRE(compileAndRun(
      "struct Point { int x; int y; }\n"
      "func classify(Point p) -> int {\n"
      "    match (p) {\n"
      "        Point(0, 0) => { return 0; }\n"
      "        Point(x, 0) => { return x; }\n"
      "        Point(0, y) => { return y; }\n"
      "        Point(x, y) => { return x * 10 + y; }\n"
      "    }\n"
      "    return -1;\n"
      "}\n"
      "func main() -> int {\n"
      "    if (classify(Point(4, 2)) != 42) { return 1; }\n"
      "    if (classify(Point(0, 7)) != 7) { return 2; }\n"
      "    if (classify(Point(5, 0)) != 5) { return 3; }\n"
      "    if (classify(Point(0, 0)) != 0) { return 4; }\n"
      "    return 42;\n"
      "}\n") == 42);
  // 嵌套结构解构。
  REQUIRE(compileAndRun(
      "struct Point { int x; int y; }\n"
      "struct Segment { Point a; Point b; }\n"
      "func classify(Segment s) -> int {\n"
      "    match (s) {\n"
      "        Segment(Point(0, 0), Point(x, y)) => { return x * 10 + y; }\n"
      "        Segment(Point(x1, y1), Point(x2, y2)) => {\n"
      "            return x1 * 1000 + y1 * 100 + x2 * 10 + y2;\n"
      "        }\n"
      "    }\n"
      "    return -1;\n"
      "}\n"
      "func main() -> int {\n"
      "    if (classify(Segment(Point(0, 0), Point(3, 4))) != 34) { return 1; }\n"
      "    if (classify(Segment(Point(1, 2), Point(3, 4))) != 1234) { return 2; }\n"
      "    return 42;\n"
      "}\n") == 42);
  // 字段内多模式 `0 | 1`。
  REQUIRE(compileAndRun(
      "struct Point { int x; int y; }\n"
      "func classify(Point p) -> int {\n"
      "    match (p) {\n"
      "        Point(0 | 1, y) => { return y; }\n"
      "        Point(2 | 3, y) => { return 10 + y; }\n"
      "        Point(x, y) => { return 100 + x * 10 + y; }\n"
      "    }\n"
      "    return -1;\n"
      "}\n"
      "func main() -> int {\n"
      "    if (classify(Point(0, 5)) != 5) { return 1; }\n"
      "    if (classify(Point(1, 6)) != 6) { return 2; }\n"
      "    if (classify(Point(2, 7)) != 17) { return 3; }\n"
      "    if (classify(Point(3, 8)) != 18) { return 4; }\n"
      "    if (classify(Point(4, 9)) != 149) { return 5; }\n"
      "    return 42;\n"
      "}\n") == 42);
  // 嵌套结构字段中也可以用多模式。
  REQUIRE(compileAndRun(
      "struct Point { int x; int y; }\n"
      "struct Segment { Point a; Point b; }\n"
      "func classify(Segment s) -> int {\n"
      "    match (s) {\n"
      "        Segment(Point(0 | 1, y), Point(_, _)) => { return y; }\n"
      "        _ => { return 99; }\n"
      "    }\n"
      "    return -1;\n"
      "}\n"
      "func main() -> int {\n"
      "    if (classify(Segment(Point(1, 7), Point(2, 3))) != 7) { return 1; }\n"
      "    if (classify(Segment(Point(2, 7), Point(2, 3))) != 99) { return 2; }\n"
      "    return 42;\n"
      "}\n") == 42);
  // 字段绑定不能与 '|' 混用（解析阶段拒绝并抛异常）。
  bool rejectedBindingWithOr = false;
  try {
    compileAndRun(
        "struct Point { int x; int y; }\n"
        "func main() -> int {\n"
        "    Point p = Point(1, 2);\n"
        "    match (p) {\n"
        "        Point(x | 1, y) => { return x + y; }\n"
        "        _ => { return 0; }\n"
        "    }\n"
        "    return 0;\n"
        "}\n");
  } catch (...) {
    rejectedBindingWithOr = true;
  }
  REQUIRE(rejectedBindingWithOr);
  // 整个结构模式之间的多模式。
  REQUIRE(compileAndRun(
      "struct Point { int x; int y; }\n"
      "func classify(Point p) -> int {\n"
      "    match (p) {\n"
      "        Point(0, 0) | Point(1, 1) => { return 7; }\n"
      "        Point(x, y) => { return x * 10 + y; }\n"
      "    }\n"
      "    return -1;\n"
      "}\n"
      "func main() -> int {\n"
      "    if (classify(Point(0, 0)) != 7) { return 1; }\n"
      "    if (classify(Point(1, 1)) != 7) { return 2; }\n"
      "    if (classify(Point(2, 3)) != 23) { return 3; }\n"
      "    return 42;\n"
      "}\n") == 42);
  // 嵌套结构模式之间多模式。
  REQUIRE(compileAndRun(
      "struct Point { int x; int y; }\n"
      "struct Segment { Point a; Point b; }\n"
      "func classify(Segment s) -> int {\n"
      "    match (s) {\n"
      "        Segment(Point(0, 0), Point(1, 1)) | Segment(Point(1, 1), Point(0, 0)) => { return 7; }\n"
      "        _ => { return 99; }\n"
      "    }\n"
      "    return -1;\n"
      "}\n"
      "func main() -> int {\n"
      "    if (classify(Segment(Point(0, 0), Point(1, 1))) != 7) { return 1; }\n"
      "    if (classify(Segment(Point(1, 1), Point(0, 0))) != 7) { return 2; }\n"
      "    if (classify(Segment(Point(2, 2), Point(0, 0))) != 99) { return 3; }\n"
      "    return 42;\n"
      "}\n") == 42);
  // 结构模式绑定不能与 '|' 混用（语义拒绝）。
  REQUIRE(compileAndRun(
      "struct Point { int x; int y; }\n"
      "func classify(Point p) -> int {\n"
      "    match (p) {\n"
      "        Point(x, 0) | Point(0, y) => { return x + y; }\n"
      "        _ => { return 0; }\n"
      "    }\n"
      "    return 0;\n"
      "}\n"
      "func main() -> int { return classify(Point(1, 1)); }\n") == -2);
  // 字段数量不匹配要被语义拒绝。
  REQUIRE(compileAndRun(
      "struct Point { int x; int y; }\n"
      "func main() -> int {\n"
      "    Point p = Point(1, 2);\n"
      "    match (p) {\n"
      "        Point(x) => { return x; }\n"
      "        _ => { return 0; }\n"
      "    }\n"
      "    return 0;\n"
      "}\n") == -2);
}

TEST_CASE("Integration: enum match dispatch", "[integration][match][enum]") {
  REQUIRE(compileAndRun(
      "enum Color { Red, Green }\n"
      "func main() -> int {\n"
      "    Color c = Color.Green;\n"
      "    match (c) {\n"
      "        Color.Red => { return 1; }\n"
      "        Color.Green => { return 42; }\n"
      "    }\n"
      "    return 0;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: do-while goto and enum", "[integration][control]") {
  REQUIRE(compileAndRun(
      "enum Color { Red, Green, Blue }\n"
      "func main() -> int {\n"
      "    var i = 0;\n"
      "    do { i = i + 1; } while (i < 3);\n"
      "    goto done;\n"
      "    i = 99;\n"
      "done:\n"
      "    Color c = Color.Green;\n"
      "    if (c == Color.Green) { return i + 1; }\n"
      "    return 0;\n"
      "}\n") == 4);
}

TEST_CASE("Integration: properties", "[integration][class]") {
  REQUIRE(compileAndRun(
      "class Counter {\n"
      "    private int _count;\n"
      "    public set count(value: int) { _count = value; }\n"
      "    public get count -> int { return _count; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Counter^ c = new Counter();\n"
      "    c->count = 42;\n"
      "    return c->count;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: self! immutable receiver is enforced",
          "[integration][class][self]") {
  REQUIRE(compileAndRun(
      "class Counter {\n"
      "    int x;\n"
      "    Counter() { x = 0; }\n"
      "    func bad(self!) -> int { self.x = 42; return self.x; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Counter^ c = new Counter();\n"
      "    return c->bad();\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "class Counter {\n"
      "    int x;\n"
      "    Counter() { x = 40; }\n"
      "    func bump(self!) -> int { self.x += 1; return self.x; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Counter^ c = new Counter();\n"
      "    return c->bump();\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "func bump_ref(int& r) { r = r + 1; }\n"
      "class Counter {\n"
      "    int x;\n"
      "    Counter() { x = 40; }\n"
      "    func bad(self!) -> int { bump_ref(&self.x); return self.x; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Counter^ c = new Counter();\n"
      "    return c->bad();\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "class Counter {\n"
      "    int x;\n"
      "    Counter() { x = 42; }\n"
      "    func read(self!) -> int { return self.x; }\n"
      "    func assign(int v) { self.x = v; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Counter^ c = new Counter();\n"
      "    int a = c->read();\n"
      "    c->assign(42);\n"
      "    return a + c->read() - 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: inheritance", "[integration][class]") {
  REQUIRE(compileAndRun(
      "class Animal {\n"
      "    int x;\n"
      "    Animal(int v) { x = v; }\n"
      "    func speak() -> int { return x; }\n"
      "}\n"
      "class Dog : Animal {\n"
      "    Dog(int v) : base(v) { }\n"
      "    override func speak() -> int { return base.speak() + 1; }\n"
      "    func base_x() -> int { return base.x; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Dog^ d = new Dog(41);\n"
      "    return d->speak() + d->base_x() - 41;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: static members", "[integration][class]") {
  REQUIRE(compileAndRun(
      "class Counter {\n"
      "    public static int count = 40;\n"
      "    public static func get_count() -> int { return count; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Counter.count = 40;\n"
      "    return Counter.get_count() + 2;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: interface values", "[integration][class][interface]") {
  REQUIRE(compileAndRun(
      "interface I { func value() -> int; }\n"
      "class C : I { public func value() -> int { return 1; } }\n"
      "class D : I { public func value() -> int { return 42; } }\n"
      "func main() -> int {\n"
      "    I c = new C();\n"
      "    c = new D();\n"
      "    return c.value();\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "interface I { func value() -> int; }\n"
      "class C : I { public func value() -> int { return 42; } }\n"
      "func take(I i) -> int { return i.value(); }\n"
      "func make() -> I { return new C(); }\n"
      "func main() -> int {\n"
      "    I c = make();\n"
      "    return take(c) + take(new C()) - 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: prvalue construction elision",
          "[integration][class]") {
  REQUIRE(compileAndRun(
      "var value = 0;\n"
      "class Part { public Part() { value = value + 1; } }\n"
      "class Holder {\n"
      "    public Part p;\n"
      "    public Holder() { value = value + 10; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Holder h = Holder();\n"
      "    return value;\n"
      "}\n") == 11);

  REQUIRE(compileAndRun(
      "var value = 0;\n"
      "class Part { public Part() { value = value + 1; } }\n"
      "class Holder {\n"
      "    public Part p;\n"
      "    public Holder() { value = value + 10; }\n"
      "}\n"
      "func main() -> int {\n"
      "    late Holder h;\n"
      "    h = Holder();\n"
      "    return value;\n"
      "}\n") == 11);

  REQUIRE(compileAndRun(
      "var value = 0;\n"
      "class Part { public Part() { value = value + 1; } }\n"
      "class Holder {\n"
      "    public Part p;\n"
      "    public Holder() { value = value + 10; }\n"
      "}\n"
      "func getT() -> Holder { return Holder(); }\n"
      "func main() -> int {\n"
      "    Holder h = getT();\n"
      "    late Holder l;\n"
      "    l = getT();\n"
      "    return value;\n"
      "}\n") == 22);

  REQUIRE(compileAndRun(
      "var value = 0;\n"
      "class Part { public Part() { value = value + 1; } }\n"
      "class Holder {\n"
      "    public Part p;\n"
      "    public Holder() { value = value + 10; }\n"
      "}\n"
      "class Factory {\n"
      "    public Factory() { }\n"
      "    public func make() -> Holder { return Holder(); }\n"
      "}\n"
      "func main() -> int {\n"
      "    Factory f = Factory();\n"
      "    Holder h = f.make();\n"
      "    return value;\n"
      "}\n") == 11);

  REQUIRE(compileAndRun(
      "var value = 0;\n"
      "class Part { public Part() { value = value + 1; } }\n"
      "class Holder {\n"
      "    public Part p;\n"
      "    public Holder() { value = value + 10; }\n"
      "}\n"
      "class Factory {\n"
      "    public Factory() { }\n"
      "    public func make() -> Holder { return Holder(); }\n"
      "}\n"
      "func main() -> int {\n"
      "    Factory f = Factory();\n"
      "    late Holder h;\n"
      "    h = f.make();\n"
      "    return value;\n"
      "}\n") == 11);

  REQUIRE(compileAndRun(
      "class Holder { public int x; public Holder() { x = 0; } }\n"
      "class A {\n"
      "    public A() { }\n"
      "    public virtual func make() -> Holder {\n"
      "        Holder h = Holder(); h.x = 1; return h;\n"
      "    }\n"
      "}\n"
      "class B : A {\n"
      "    public B() : base() { }\n"
      "    public override func make() -> Holder {\n"
      "        Holder h = Holder(); h.x = 42; return h;\n"
      "    }\n"
      "}\n"
      "func main() -> int {\n"
      "    A^ a = new B();\n"
      "    Holder h = a->make();\n"
      "    return h.x;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "class Holder { public int x; public Holder() { x = 0; } }\n"
      "interface I { func make() -> Holder; }\n"
      "class C : I {\n"
      "    public func make() -> Holder {\n"
      "        Holder h = Holder(); h.x = 42; return h;\n"
      "    }\n"
      "}\n"
      "func main() -> int {\n"
      "    I^ i = new C();\n"
      "    Holder h = i->make();\n"
      "    return h.x;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: class field initializers", "[integration][class]") {
  REQUIRE(compileAndRun(
      "class C {\n"
      "    public int x = 40;\n"
      "    public int y = 2;\n"
      "}\n"
      "func main() -> int {\n"
      "    C c = C();\n"
      "    return c.x + c.y;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "var value = 0;\n"
      "class C {\n"
      "    public int x = 40;\n"
      "    public C() { value = x; }\n"
      "}\n"
      "func main() -> int { C c = C(); return value + c.x - 38; }\n") == 42);
}

TEST_CASE("Integration: class field constructors", "[integration][class]") {
  REQUIRE(compileAndRun(
      "var value = 0;\n"
      "class Part { public Part() { value = value + 1; } }\n"
      "class Holder {\n"
      "    public Part p;\n"
      "    public Holder() { value = value + 10; }\n"
      "}\n"
      "func main() -> int { Holder h = Holder(); return value; }\n") == 11);

  REQUIRE(compileAndRun(
      "var value = 0;\n"
      "class Part { public Part() { value = value + 1; } }\n"
      "class Holder { public Part p; }\n"
      "func main() -> int {\n"
      "    { Holder h = Holder(); }\n"
      "    return value;\n"
      "}\n") == 1);

  REQUIRE(compileAndRun(
      "var value = 0;\n"
      "class Part { public Part() { value = value + 1; } }\n"
      "class Holder { public Part[2][3] p; }\n"
      "func main() -> int {\n"
      "    { Holder h = Holder(); }\n"
      "    return value;\n"
      "}\n") == 6);

  REQUIRE(compileAndRun(
      "var value = 0;\n"
      "class A { public A() { value = value + 1; } }\n"
      "class B : A { }\n"
      "func main() -> int {\n"
      "    { B b = B(); }\n"
      "    return value;\n"
      "}\n") == 1);
}

TEST_CASE("Integration: class field destructors", "[integration][class][raii]") {
  REQUIRE(compileAndRun(
      "var value = 0;\n"
      "class Part {\n"
      "    public Part() { }\n"
      "    public ~Part() { value = value + 1; }\n"
      "}\n"
      "class Holder {\n"
      "    public Part p;\n"
      "    public Holder() { }\n"
      "    public ~Holder() { value = value + 10; }\n"
      "}\n"
      "func main() -> int {\n"
      "    { Holder h = Holder(); }\n"
      "    return value;\n"
      "}\n") == 11);

  REQUIRE(compileAndRun(
      "var value = 0;\n"
      "class Part {\n"
      "    public Part() { }\n"
      "    public ~Part() { value = value + 1; }\n"
      "}\n"
      "class Holder {\n"
      "    public Part p;\n"
      "    public Holder() { }\n"
      "}\n"
      "func main() -> int {\n"
      "    { Holder h = Holder(); }\n"
      "    return value;\n"
      "}\n") == 1);

  REQUIRE(compileAndRun(
      "var value = 0;\n"
      "class A {\n"
      "    public A() { }\n"
      "    public ~A() { value = value + 1; }\n"
      "}\n"
      "class B : A {\n"
      "    public B() : base() { }\n"
      "}\n"
      "func main() -> int {\n"
      "    { B b = B(); }\n"
      "    return value;\n"
      "}\n") == 1);

  REQUIRE(compileAndRun(
      "var value = 0;\n"
      "class Part {\n"
      "    public Part() { }\n"
      "    public ~Part() { value = value + 1; }\n"
      "}\n"
      "class Holder {\n"
      "    public Part[3] p;\n"
      "    public Holder() { }\n"
      "}\n"
      "func main() -> int {\n"
      "    { Holder h = Holder(); }\n"
      "    return value;\n"
      "}\n") == 3);

  REQUIRE(compileAndRun(
      "var value = 0;\n"
      "class Part {\n"
      "    public Part() { }\n"
      "    public ~Part() { value = value + 1; }\n"
      "}\n"
      "class Holder {\n"
      "    public Part[2][3] p;\n"
      "    public Holder() { }\n"
      "}\n"
      "func main() -> int {\n"
      "    { Holder h = Holder(); }\n"
      "    return value;\n"
      "}\n") == 6);
}

TEST_CASE("Integration: interface default methods",
          "[integration][class][interface]") {
  REQUIRE(compileAndRun(
      "interface I {\n"
      "    func value() -> int;\n"
      "    func twice() -> int { return self.value() * 2; }\n"
      "}\n"
      "class C : I {\n"
      "    public func value() -> int { return 21; }\n"
      "}\n"
      "func main() -> int {\n"
      "    I^ c = new C();\n"
      "    return c->twice();\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "interface I {\n"
      "    func value() -> int { return 1; }\n"
      "    func twice() -> int { return self.value() * 2; }\n"
      "}\n"
      "class C : I { }\n"
      "class D : I {\n"
      "    public func value() -> int { return 10; }\n"
      "    public func twice() -> int { return 5; }\n"
      "}\n"
      "func main() -> int {\n"
      "    I^ c = new C();\n"
      "    I^ d = new D();\n"
      "    return c->twice() + d->twice() + c->value();\n"
      "}\n") == 8);
}

TEST_CASE("Integration: destructor chains", "[integration][class][raii]") {
  REQUIRE(compileAndRun(
      "var value = 0;\n"
      "class A { public virtual ~A() { value = value + 1; } }\n"
      "class B : A { public ~B() { value = value + 10; } }\n"
      "class C : B { public ~C() { value = value + 100; } }\n"
      "func main() -> int {\n"
      "    A^ a = new C();\n"
      "    delete a;\n"
      "    return value;\n"
      "}\n") == 111);

  REQUIRE(compileAndRun(
      "var value = 0;\n"
      "class A {\n"
      "    public A() { }\n"
      "    public ~A() { value = value + 1; }\n"
      "}\n"
      "class B : A {\n"
      "    public B() : base() { }\n"
      "    public ~B() { value = value + 10; }\n"
      "}\n"
      "func main() -> int {\n"
      "    { B b = B(); }\n"
      "    return value;\n"
      "}\n") == 11);
}

TEST_CASE("Integration: explicit delete calls destructor", "[integration][class]") {
  REQUIRE(compileAndRun(
      "class Box { int value; Box(int v) { value = v; } }\n"
      "class R {\n"
      "    Box^ box;\n"
      "    R(Box^ b) { box = b; }\n"
      "    ~R() { box->value = 42; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box(0);\n"
      "    R^ r = new R(b);\n"
      "    delete r;\n"
      "    return b->value;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: try/catch", "[integration][exception]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    try { throw 7; } catch (int e) { return e; }\n"
      "    return 0;\n"
      "}\n") == 7);

  REQUIRE(compileAndRun(
      "func boom() -> void { throw 9; }\n"
      "func main() -> int {\n"
      "    try { boom(); } catch (int e) { return e; }\n"
      "    return 0;\n"
      "}\n") == 9);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    try {\n"
      "        try { throw 3; } catch (int e) { r = e; }\n"
      "        throw 4;\n"
      "    } catch (int e) { r = r + e; }\n"
      "    return r;\n"
      "}\n") == 7);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    try { throw 1; } catch (...) { return 42; }\n"
      "    return 0;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: catch type matching", "[integration][exception]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    try { throw 42; }\n"
      "    catch (double e) { r = 100; }\n"
      "    catch (int e) { r = e; }\n"
      "    catch (...) { r = 200; }\n"
      "    return r;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    try { throw 2.5; }\n"
      "    catch (int e) { r = 1; }\n"
      "    catch (double e) { if (e > 2.0) { r = 7; } }\n"
      "    return r;\n"
      "}\n") == 7);

  REQUIRE(compileAndRun(
      "class ErrorA { int code; ErrorA(int c) { code = c; } }\n"
      "class ErrorB { int code; ErrorB(int c) { code = c; } }\n"
      "func main() -> int {\n"
      "    try { throw new ErrorB(5); }\n"
      "    catch (ErrorA^ e) { return 1; }\n"
      "    catch (ErrorB^ e) { return e->code + 2; }\n"
      "    return 0;\n"
      "}\n") == 7);

  // 结构体按值抛出/按值捕获：值被复制到全局异常存储，catch 参数加载出副本。
  REQUIRE(compileAndRun(
      "struct Err { int code; int extra; }\n"
      "func fail() { throw Err(40, 2); }\n"
      "func main() -> int {\n"
      "    try { fail(); }\n"
      "    catch (Err e) { return e.code + e.extra; }\n"
      "    return 1;\n"
      "}\n") == 42);

  // 结构体异常经 catch 重新抛出后，外层 catch 仍能读取完整的结构体值。
  REQUIRE(compileAndRun(
      "struct Err { int code; int extra; }\n"
      "func main() -> int {\n"
      "    try {\n"
      "        try { throw Err(20, 22); }\n"
      "        catch (Err e) { throw; }\n"
      "    } catch (Err e) { return e.code + e.extra; }\n"
      "    return 1;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: block scope restores outer binding",
          "[integration][scope]") {
  // 块内同名变量不能把外层绑定永久改掉（否则块外的赋值写进失效 alloca）。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var y = 7;\n"
      "    {\n"
      "        var y = 99;\n"
      "        y = 100;\n"
      "    }\n"
      "    y = y + 1;\n"
      "    return y;\n"
      "}\n") == 8);
}

TEST_CASE("Integration: defer reads current value",
          "[integration][defer][capture]") {
  // 引用语义：defer 读到清理时刻的最新值，不是注册时的值。
  REQUIRE(compileAndRun(
      "var seen = 0;\n"
      "func probe() -> void {\n"
      "    var x = 1;\n"
      "    defer seen = x;\n"
      "    x = 42;\n"
      "}\n"
      "func main() -> int { probe(); return seen; }\n") == 42);

  // 同名变量被内层块遮蔽时，外层 defer 仍读外层变量。
  REQUIRE(compileAndRun(
      "var seen = 0;\n"
      "func probe() -> void {\n"
      "    var y = 7;\n"
      "    defer seen = y;\n"
      "    {\n"
      "        var y = 99;\n"
      "        y = 100;\n"
      "    }\n"
      "    y = y + 1;\n"
      "}\n"
      "func main() -> int { probe(); return seen; }\n") == 8);
}

TEST_CASE("Integration: SEH exception model IR shape",
          "[integration][exception][seh]") {
  const std::string source =
      "func boom(int n) -> void { throw n; }\n"
      "func main() -> int {\n"
      "    int r = 0;\n"
      "    try {\n"
      "        defer r = r + 1;\n"
      "        boom(3);\n"
      "    } catch (int e) {\n"
      "        r = e;\n"
      "    }\n"
      "    return r;\n"
      "}\n";

  // SEH 后端：personality + invoke + catchswitch/catchpad/catchret，
  // 不再安装 setjmp 帧。
  const std::string sehIR = compileToIR(source, true);
  REQUIRE_FALSE(sehIR.empty());
  REQUIRE(sehIR.find("personality ptr @__C_specific_handler") !=
          std::string::npos);
  REQUIRE(sehIR.find("unwind label %catch.lpad") != std::string::npos);
  REQUIRE(sehIR.find("catchswitch within none") != std::string::npos);
  REQUIRE(sehIR.find("catchpad within") != std::string::npos);
  REQUIRE(sehIR.find("catchret from") != std::string::npos);
  REQUIRE(sehIR.find("llvm.eh.exceptioncode") != std::string::npos);
  REQUIRE(sehIR.find("@RaiseException") != std::string::npos);
  REQUIRE(sehIR.find("_setjmp") == std::string::npos);
  REQUIRE(sehIR.find("longjmp") == std::string::npos);

  // 默认 setjmp 后端保持不变。
  const std::string setjmpIR = compileToIR(source, false);
  REQUIRE_FALSE(setjmpIR.empty());
  REQUIRE(setjmpIR.find("_setjmp") != std::string::npos);
  REQUIRE(setjmpIR.find("__C_specific_handler") == std::string::npos);
  REQUIRE(setjmpIR.find("catchswitch") == std::string::npos);
}

TEST_CASE("Integration: --eh model resolution matrix",
          "[integration][exception][seh]") {
  // 非 Windows 构建显式 --eh=seh 必须报错，--eh=auto 回落 setjmp。
  auto nonWinSeh = resolveEhModel("seh", false, false);
  REQUIRE_FALSE(nonWinSeh.useSeh);
  REQUIRE(nonWinSeh.error.find("Windows x64") != std::string::npos);
  auto nonWinAuto = resolveEhModel("auto", false, false);
  REQUIRE(nonWinAuto.error.empty());
  REQUIRE_FALSE(nonWinAuto.useSeh);
  REQUIRE_FALSE(resolveEhModel("setjmp", false, false).useSeh);
  REQUIRE(resolveEhModel("setjmp", false, false).error.empty());
  // Windows：原生产物 auto→seh，JIT 回落 setjmp；显式 seh+JIT 报错。
  auto winAuto = resolveEhModel("auto", false, true);
  REQUIRE(winAuto.error.empty());
  REQUIRE(winAuto.useSeh);
  REQUIRE_FALSE(resolveEhModel("auto", true, true).useSeh);
  REQUIRE(resolveEhModel("auto", true, true).error.empty());
  REQUIRE(resolveEhModel("seh", false, true).useSeh);
  REQUIRE(resolveEhModel("seh", false, true).error.empty());
  auto sehJit = resolveEhModel("seh", true, true);
  REQUIRE_FALSE(sehJit.useSeh);
  REQUIRE(sehJit.error.find("--run") != std::string::npos);
  REQUIRE(resolveEhModel("setjmp", false, true).error.empty());
  // 非法取值直接报错。
  auto bogus = resolveEhModel("bogus", false, true);
  REQUIRE_FALSE(bogus.useSeh);
  REQUIRE(bogus.error.find("bogus") != std::string::npos);
  REQUIRE_FALSE(resolveEhModel("bogus", false, false).error.empty());
}

#ifdef _WIN32
// 用真实编译器进程生成原生 exe 再运行：JIT 走不到 SEH 路径（.pdata 由 PE
// 加载器注册），只有原生产物才能验证真实的栈展开。flags 为空即默认 --eh。
static int compileNativeAndRun(const std::string &source,
                               const std::string &flags,
                               const std::string &caseName,
                               std::string *compileLog = nullptr) {
  namespace fs = std::filesystem;
  fs::path dir = fs::temp_directory_path() / ("c_hat_native_" + caseName);
  std::error_code ec;
  fs::create_directories(dir, ec);
  fs::path src = dir / "case.ch";
  fs::path exe = dir / "case.exe";
  fs::path log = dir / "compile.log";
  {
    std::ofstream out(src, std::ios::binary | std::ios::trunc);
    out << source;
  }
  fs::remove(exe, ec);
  fs::remove(log, ec);

  // 命令以 cd 开头，system() 交给 cmd /c 时不会被剥引号；先切到临时目录，
  // 编译器顺手生成的 <stem>.obj 也就落在临时目录里。
  std::string compileCmd = "cd /d \"" + dir.string() + "\" && \"" +
                           std::string(C_HAT_COMPILER_EXE) + "\" \"" +
                           src.string() + "\" " + flags + " -o \"" +
                           exe.string() + "\" > \"" + log.string() + "\" 2>&1";
  int compileRc = std::system(compileCmd.c_str());
  if (compileLog) {
    std::ifstream in(log, std::ios::binary);
    compileLog->assign(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
  }
  if (compileRc != 0 || !fs::exists(exe)) return -1000 - compileRc;

  return std::system(("cmd /c \"\"" + exe.string() + "\"\"").c_str());
}
#endif

#ifdef _WIN32
TEST_CASE("Integration: native exe unwinds through SEH by default",
          "[integration][exception][seh][native]") {
  // 双层异常 + defer + 析构（同 examples/seh_unwind.ch）：
  // 默认 --eh=auto 在 Windows 原生产物上必须选 seh，行为与显式 --eh=seh、
  // --eh=setjmp 完全一致（退出码 103，b->value == 7291）。
  const std::string source =
      "class Box { int value; }\n"
      "class C {\n"
      "    Box^ p;\n"
      "    C(Box^ q) { p = q; }\n"
      "    ~C() { p->value = p->value * 10 + 9; }\n"
      "}\n"
      "func inner(Box^ b, int n) -> void {\n"
      "    defer b->value = b->value * 10 + 7;\n"
      "    throw n;\n"
      "}\n"
      "func work(Box^ b) -> int {\n"
      "    defer b->value = b->value * 10 + 1;\n"
      "    {\n"
      "        C c = C(b);\n"
      "        try {\n"
      "            defer b->value = b->value * 10 + 2;\n"
      "            inner(b, 3);\n"
      "        } catch (int e) {\n"
      "            throw e + 100;\n"
      "        }\n"
      "    }\n"
      "    return 0;\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    int r = 0;\n"
      "    try { work(b); } catch (int e) { r = e; }\n"
      "    if (b->value != 7291) { return 90; }\n"
      "    return r;\n"
      "}\n";

  // 默认即 SEH：IR 里能看到 personality/landingpad，且没有 setjmp 帧。
  std::string defaultLog;
  REQUIRE(compileNativeAndRun(source, "--dump-ir", "seh_default", &defaultLog) ==
          103);
  REQUIRE(defaultLog.find("__C_specific_handler") != std::string::npos);
  REQUIRE(defaultLog.find("catchswitch") != std::string::npos);
  REQUIRE(defaultLog.find("_setjmp") == std::string::npos);

  REQUIRE(compileNativeAndRun(source, "--eh=seh", "seh_explicit") == 103);
  REQUIRE(compileNativeAndRun(source, "--eh=setjmp", "setjmp_explicit") == 103);
}

TEST_CASE("Integration: SEH async unwinds hardware access violation",
          "[integration][exception][seh][native][async]") {
  // 非本语言抛出的硬件异常（空指针解引用 → 0xC0000005）也必须穿帧：
  // 普通 call 上的故障不在 .pdata 的 IP→state 表里，靠模块标志 eh-asynch
  // 让代码生成给含可能出错指令的整块打状态区间，才会落进 SEH landing pad。
  const std::string singleFrame =
      "extern \"C\" { func ExitProcess(int code) -> void; }\n"
      "func main() -> int {\n"
      "    defer ExitProcess(41);\n"
      "    int^ p = null;\n"
      "    var v = p^;\n"
      "    return 0;\n"
      "}\n";
  std::string asyncLog;
  REQUIRE(compileNativeAndRun(singleFrame, "--dump-ir", "seh_async_av",
                              &asyncLog) == 41);
  REQUIRE(asyncLog.find("eh-asynch") != std::string::npos);
  REQUIRE(asyncLog.find("llvm.seh.try.begin") != std::string::npos);

  // 多层 try / 函数级 defer 的展开顺序：内层 try defer(2) → 内层函数 defer(1)
  // → 外层 try defer(4) → 外层函数 defer(3)，累计成退出码 2143。
  const std::string multiFrame =
      "extern \"C\" { func ExitProcess(int code) -> void; }\n"
      "class Box { int value; }\n"
      "func inner(Box^ b) -> void {\n"
      "    defer b->value = b->value * 10 + 1;\n"
      "    try {\n"
      "        defer b->value = b->value * 10 + 2;\n"
      "        int^ p = null;\n"
      "        var v = p^;\n"
      "        b->value = 99;\n"
      "    } catch (...) {\n"
      "        b->value = 999;\n"
      "    }\n"
      "    b->value = 998;\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    defer ExitProcess(b->value);\n"
      "    defer b->value = b->value * 10 + 3;\n"
      "    try {\n"
      "        defer b->value = b->value * 10 + 4;\n"
      "        inner(b);\n"
      "        b->value = 997;\n"
      "    } catch (...) {\n"
      "        b->value = 996;\n"
      "    }\n"
      "    b->value = 995;\n"
      "    return 0;\n"
      "}\n";
  std::string orderLog;
  REQUIRE(compileNativeAndRun(multiFrame, "--dump-ir", "seh_async_av_order",
                              &orderLog) == 2143);
  // try 正常出口也要用 invoke 调 seh.try.end（退状态回父级）。
  REQUIRE(orderLog.find("llvm.seh.try.end") != std::string::npos);
}

TEST_CASE("Integration: SEH async keeps nested try/catch nesting",
          "[integration][exception][seh][native][async]") {
  // 异步状态下嵌套 try 的 catchswitch 通过 unwind 目标建立父子状态：
  // 内层 try defer(2) → catch(int e) 记 5 → throw 6 → 外层 try defer(1)
  // → 外层 catch e=6：251*10+6 = 2516。
  const std::string source =
      "class Box { int value; }\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    try {\n"
      "        defer b->value = b->value * 10 + 1;\n"
      "        try {\n"
      "            defer b->value = b->value * 10 + 2;\n"
      "            throw 5;\n"
      "        } catch (int e) {\n"
      "            b->value = b->value * 10 + e;\n"
      "            throw e + 1;\n"
      "        }\n"
      "        b->value = b->value * 10 + 9;\n"
      "    } catch (int e) {\n"
      "        return b->value * 10 + e;\n"
      "    }\n"
      "    return 0;\n"
      "}\n";
  REQUIRE(compileNativeAndRun(source, "", "seh_async_nested") == 2516);
}
#endif

TEST_CASE("Integration: catch base class and interface",
          "[integration][exception][oop]") {
  REQUIRE(compileAndRun(
      "class A { }\n"
      "class B : A { }\n"
      "func main() -> int {\n"
      "    try { throw new B(); }\n"
      "    catch (A^ e) { return 42; }\n"
      "    catch (...) { return 1; }\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "interface I { func value() -> int; }\n"
      "interface J : I { func other() -> int; }\n"
      "class C : J {\n"
      "    public func value() -> int { return 1; }\n"
      "    public func other() -> int { return 2; }\n"
      "}\n"
      "func main() -> int {\n"
      "    try { throw new C(); }\n"
      "    catch (I^ e) { return 42; }\n"
      "    catch (...) { return 1; }\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "class A { public virtual func value() -> int { return 1; } }\n"
      "class B : A {\n"
      "    public override func value() -> int { return 2; }\n"
      "}\n"
      "func main() -> int {\n"
      "    A^ a = new B();\n"
      "    try { throw a; }\n"
      "    catch (B^ e) { return 42; }\n"
      "    catch (...) { return 1; }\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "interface I { func value() -> int; }\n"
      "class C : I { public func value() -> int { return 42; } }\n"
      "func main() -> int {\n"
      "    I^ i = new C();\n"
      "    try { throw i; }\n"
      "    catch (C^ e) { return 42; }\n"
      "    catch (...) { return 1; }\n"
      "}\n") == 42);
}

TEST_CASE("Integration: catch fallthrough and rethrow", "[integration][exception]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    try {\n"
      "        try { throw 3.5; }\n"
      "        catch (int e) { r = 10; }\n"
      "        catch (...) { r = 7; }\n"
      "    } catch (...) { r = 99; }\n"
      "    return r;\n"
      "}\n") == 7);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    try {\n"
      "        try { throw 8; }\n"
      "        catch (double e) { r = 10; }\n"
      "    } catch (int e) { r = e; }\n"
      "    return r;\n"
      "}\n") == 8);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    try {\n"
      "        try { throw 8; }\n"
      "        catch (int e) { throw; }\n"
      "    } catch (int e) { r = e; }\n"
      "    return r;\n"
      "}\n") == 8);
}

TEST_CASE("Integration: try catch defer timing", "[integration][exception][defer]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    defer r = r + 100;\n"
      "    try {\n"
      "        defer r = r + 1;\n"
      "        throw 3;\n"
      "    } catch (int e) {\n"
      "        r = r + 10;\n"
      "    }\n"
      "    return r;\n"
      "}\n") == 11);

  REQUIRE(compileAndRun(
      "class Box { int value; }\n"
      "class C {\n"
      "    Box^ p;\n"
      "    C(Box^ q) { p = q; }\n"
      "    ~C() { p->value = 42; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    {\n"
      "        C c = C(b);\n"
      "        try { throw 3; } catch (int e) {\n"
      "            if (b->value != 0) { return 1; }\n"
      "        }\n"
      "    }\n"
      "    return b->value;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: defer on throw and return", "[integration][exception][defer]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    try {\n"
      "        defer r = 7;\n"
      "        throw 3;\n"
      "    } catch (int e) { r = r + e; }\n"
      "    return r;\n"
      "}\n") == 10);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    try {\n"
      "        defer r = r * 10 + 1;\n"
      "        defer r = r * 10 + 2;\n"
      "        throw 3;\n"
      "    } catch (int e) { r = r + 0; }\n"
      "    return r;\n"
      "}\n") == 21);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    try {\n"
      "        if (false) { defer r = 99; }\n"
      "        defer r = 5;\n"
      "        throw 3;\n"
      "    } catch (int e) { r = r + e; }\n"
      "    return r;\n"
      "}\n") == 8);
}

TEST_CASE("Integration: defer throwing during return cleanup",
          "[integration][exception][defer]") {
  // return 触发的清理里 defer 抛异常：defer 只执行一次（计数先消费再执行
  // defer 体），异常不再被自己的 try 捕获，而是从调用者 try 里接住。
  // boom: b = 0 → 7，throw 5；外层 catch 记 e=5 → 7*10+5 = 75。
  // 若本 try 误捕获得 175，若 defer 重跑一次得 775。
  const std::string returnCase =
      "class Box { int value; }\n"
      "func boom(Box^ b) -> void {\n"
      "    b->value = b->value * 10 + 7;\n"
      "    throw 5;\n"
      "}\n"
      "func inner(Box^ b) -> int {\n"
      "    try {\n"
      "        defer boom(b);\n"
      "        return 88;\n"
      "    } catch (int e) {\n"
      "        b->value = b->value * 10 + 100 + e;\n"
      "    }\n"
      "    return 0;\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    try {\n"
      "        var x = inner(b);\n"
      "    } catch (int e) {\n"
      "        b->value = b->value * 10 + e;\n"
      "    }\n"
      "    return b->value;\n"
      "}\n";
  REQUIRE(compileAndRun(returnCase) == 75);
#ifdef _WIN32
  REQUIRE(compileNativeAndRun(returnCase, "", "defer_return_throw") == 75);
#endif

  // try 正常落出时 defer 抛异常仍被本 try 捕获：b=1→17 后 *10+5 = 175。
  const std::string fallthroughCase =
      "class Box { int value; }\n"
      "func boom(Box^ b) -> void {\n"
      "    b->value = b->value * 10 + 7;\n"
      "    throw 5;\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    try {\n"
      "        defer boom(b);\n"
      "        b->value = b->value * 10 + 1;\n"
      "    } catch (int e) {\n"
      "        b->value = b->value * 10 + e;\n"
      "    }\n"
      "    return b->value;\n"
      "}\n";
  REQUIRE(compileAndRun(fallthroughCase) == 175);
#ifdef _WIN32
  REQUIRE(compileNativeAndRun(fallthroughCase, "", "defer_fallthrough_throw") ==
          175);
#endif
}

TEST_CASE("Integration: destructor throwing during cleanup",
          "[integration][exception][defer]") {
  // 正常块退出时析构抛异常：被本 try 捕获，析构只执行一次。
  // b=0 → 析构记 7 → catch 记 e=5 → 7*10+5 = 75；若析构重跑一次得 775。
  const std::string normalCase =
      "class Box { int value; }\n"
      "class D {\n"
      "public:\n"
      "    Box^ p;\n"
      "    D(Box^ q) { p = q; }\n"
      "    ~D() { p->value = p->value * 10 + 7; throw 5; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    try {\n"
      "        { D d = D(b); }\n"
      "    } catch (int e) {\n"
      "        b->value = b->value * 10 + e;\n"
      "    }\n"
      "    return b->value;\n"
      "}\n";
  REQUIRE(compileAndRun(normalCase) == 75);
#ifdef _WIN32
  REQUIRE(compileNativeAndRun(normalCase, "", "dtor_normal_throw") == 75);
  REQUIRE(compileNativeAndRun(normalCase, "--eh=setjmp",
                              "dtor_normal_throw_setjmp") == 75);
#endif

  // return 清理里的析构抛异常：不被本 try 捕获，由调用者 try 接住，只跑一次。
  const std::string returnCase =
      "class Box { int value; }\n"
      "class D {\n"
      "public:\n"
      "    Box^ p;\n"
      "    D(Box^ q) { p = q; }\n"
      "    ~D() { p->value = p->value * 10 + 7; throw 5; }\n"
      "}\n"
      "func inner(Box^ b) -> int {\n"
      "    try {\n"
      "        D d = D(b);\n"
      "        return 88;\n"
      "    } catch (int e) {\n"
      "        b->value = b->value * 10 + 100 + e;\n"
      "    }\n"
      "    return 0;\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    try {\n"
      "        var x = inner(b);\n"
      "    } catch (int e) {\n"
      "        b->value = b->value * 10 + e;\n"
      "    }\n"
      "    return b->value;\n"
      "}\n";
  REQUIRE(compileAndRun(returnCase) == 75);
#ifdef _WIN32
  REQUIRE(compileNativeAndRun(returnCase, "", "dtor_return_throw") == 75);
  REQUIRE(compileNativeAndRun(returnCase, "--eh=setjmp",
                              "dtor_return_throw_setjmp") == 75);
#endif

  // 异常展开期间 defer/析构再抛异常：不允许二次异常，两后端统一 terminate
  // （abort 的退出码 0xC0000409），不能替换原异常或逃进本 try 的 catch。
  const std::string deferDuringUnwind =
      "func boom() -> void { throw 5; }\n"
      "func main() -> int {\n"
      "    try {\n"
      "        defer boom();\n"
      "        throw 1;\n"
      "    } catch (int e) {\n"
      "        return e;\n"
      "    }\n"
      "    return 0;\n"
      "}\n";
  const std::string dtorDuringUnwind =
      "class D {\n"
      "public:\n"
      "    int v;\n"
      "    D() { v = 0; }\n"
      "    ~D() { throw 5; }\n"
      "}\n"
      "func main() -> int {\n"
      "    try {\n"
      "        D d = D();\n"
      "        throw 1;\n"
      "    } catch (int e) {\n"
      "        return e;\n"
      "    }\n"
      "    return 0;\n"
      "}\n";
#ifdef _WIN32
  REQUIRE(static_cast<uint32_t>(compileNativeAndRun(
              deferDuringUnwind, "", "defer_double_throw")) == 0xC0000409u);
  REQUIRE(static_cast<uint32_t>(compileNativeAndRun(
              deferDuringUnwind, "--eh=setjmp",
              "defer_double_throw_setjmp")) == 0xC0000409u);
  REQUIRE(static_cast<uint32_t>(compileNativeAndRun(
              dtorDuringUnwind, "", "dtor_double_throw")) == 0xC0000409u);
  REQUIRE(static_cast<uint32_t>(compileNativeAndRun(
              dtorDuringUnwind, "--eh=setjmp",
              "dtor_double_throw_setjmp")) == 0xC0000409u);
#endif
}

TEST_CASE("Integration: block-scoped defer", "[integration][defer]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    {\n"
      "        defer r = r + 1;\n"
      "        r = 10;\n"
      "    }\n"
      "    if (r == 11) { return 42; }\n"
      "    return 0;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    foreach (var i : 0..3) {\n"
      "        defer r = r + 1;\n"
      "    }\n"
      "    return r + 39;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    foreach (var i : 0..10) {\n"
      "        defer r = r + 1;\n"
      "        if (i == 2) { break; }\n"
      "    }\n"
      "    return r + 39;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    foreach (var i : 0..3) {\n"
      "        defer r = r + 1;\n"
      "        if (i == 1) { continue; }\n"
      "    }\n"
      "    return r + 39;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    {\n"
      "        defer {\n"
      "            r = r + 1;\n"
      "            r = r + 10;\n"
      "        }\n"
      "        r = 1;\n"
      "    }\n"
      "    return r + 30;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    try {\n"
      "        defer { r = r + 1; r = r + 10; }\n"
      "        throw 3;\n"
      "    } catch (int e) { r = r + e; }\n"
      "    return r + 28;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "class Box {\n"
      "    int value;\n"
      "    Box(int v) { value = v; }\n"
      "}\n"
      "func f(Box^ b) -> int {\n"
      "    {\n"
      "        defer b->value = 7;\n"
      "        return 0;\n"
      "    }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box(0);\n"
      "    var x = f(b);\n"
      "    return b->value + x;\n"
      "}\n") == 7);
}

TEST_CASE("Integration: deferred call keeps resolved mangled name",
          "[integration][defer]") {
  // 回归：清理链/块级清理生成 defer 体时会克隆 AST，克隆 CallExpr 曾丢掉
  // 语义分析填好的 resolvedMangledName，导致 tag("str") 按 LLVM 实参类型
  // 兜底拼成 tag@ptr 并报 Unknown function，defer 体被静默清空。
  REQUIRE(compileAndRun(
      "func tag(byte!^ s) -> int { return 3; }\n"
      "func tag(int x) -> int { return 9; }\n"
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    {\n"
      "        defer r = tag(\"str\");\n"
      "    }\n"
      "    return r;\n"
      "}\n") == 3);

  REQUIRE(compileAndRun(
      "class Box { int value; Box(int v) { value = v; } }\n"
      "func mark(byte!^ s, Box^ b) -> void { b->value = b->value * 10 + 7; }\n"
      "func main() -> int {\n"
      "    Box^ b = new Box(1);\n"
      "    {\n"
      "        defer { mark(\"body\", b); }\n"
      "    }\n"
      "    return b->value;\n"
      "}\n") == 17);
}

TEST_CASE("Integration: null literal lowers to null pointer",
          "[integration][pointer]") {
  // null 曾落进 generateLiteral 默认分支生成 i32 0：存进指针 alloca 只写低
  // 4 字节（高 4 字节是栈垃圾），实参位置还会被 coerceCallArgument 当成按
  // 引用传参包成 call.ref.tmp，传进去的是栈上临时变量地址而非空指针。
  REQUIRE(compileAndRun(
      "func check(void^ p) -> int {\n"
      "    if (p == null) { return 7; }\n"
      "    return 0;\n"
      "}\n"
      "func main() -> int {\n"
      "    int^ p = null;\n"
      "    if (p == null && check(null) == 7) { return 42; }\n"
      "    return 1;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: nested defer recursive LIFO", "[integration][defer]") {
  REQUIRE(compileAndRun(
      "class Box { int value; Box(int v) { value = v; } }\n"
      "func f(Box^ b) -> void {\n"
      "    defer {\n"
      "        defer b->value = b->value * 10 + 1;\n"
      "        b->value = b->value * 10 + 2;\n"
      "    }\n"
      "    b->value = 3;\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box(0);\n"
      "    f(b);\n"
      "    return b->value;\n"
      "}\n") == 321);
}

TEST_CASE("Integration: defer bare substatement scopes", "[integration][defer]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    {\n"
      "        if (true) defer r = r + 1;\n"
      "        r = 10;\n"
      "    }\n"
      "    return r;\n"
      "}\n") == 10);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var r = 0;\n"
      "    foreach (var i : 0..3)\n"
      "        defer r = r + 1;\n"
      "    return r + 39;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: goto sibling block defer cleanup", "[integration][goto][defer]") {
  REQUIRE(compileAndRun(
      "class Box { int value; Box(int v) { value = v; } }\n"
      "func f(Box^ b) -> void {\n"
      "    {\n"
      "        defer b->value = b->value + 1;\n"
      "        goto done;\n"
      "    }\n"
      "    {\n"
      "    done:\n"
      "        b->value = b->value * 10;\n"
      "    }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box(1);\n"
      "    f(b);\n"
      "    return b->value;\n"
      "}\n") == 20);
}

TEST_CASE("Integration: goto backward defer timing", "[integration][goto][defer]") {
  REQUIRE(compileAndRun(
      "class Box { int value; Box(int v) { value = v; } }\n"
      "func f(Box^ b) -> void {\n"
      "    var i = 0;\n"
      "start:\n"
      "    i = i + 1;\n"
      "    defer b->value = b->value * 10 + i;\n"
      "    if (i < 3) goto start;\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box(0);\n"
      "    f(b);\n"
      "    return b->value;\n"
      "}\n") == 123);
}

TEST_CASE("Integration: goto backward destructor timing", "[integration][goto]") {
  REQUIRE(compileAndRun(
      "class Box {\n"
      "    int value;\n"
      "}\n"
      "class C {\n"
      "    Box^ p;\n"
      "    C(Box^ q) { p = q; }\n"
      "    ~C() { p->value = p->value * 10 + 7; }\n"
      "}\n"
      "func f(Box^ p) -> void {\n"
      "    var i = 0;\n"
      "start:\n"
      "    i = i + 1;\n"
      "    C c = C(p);\n"
      "    if (i < 3) goto start;\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box();\n"
      "    b->value = 0;\n"
      "    f(b);\n"
      "    return b->value;\n"
      "}\n") == 777);
}

TEST_CASE("Integration: defer scope constraints rejected", "[integration][defer]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    goto target;\n"
      "    defer { var x = 1; }\n"
      "target:\n"
      "    return 0;\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    defer { return 0; }\n"
      "    return 1;\n"
      "}\n") == -2);
}

TEST_CASE("Integration: defer unwinds intermediate frames", "[integration][exception][defer]") {
  REQUIRE(compileAndRun(
      "class Box {\n"
      "    int value;\n"
      "    Box(int v) { value = v; }\n"
      "}\n"
      "func deep() -> void { throw 9; }\n"
      "func middle(Box^ b) -> void {\n"
      "    defer b->value = 5;\n"
      "    deep();\n"
      "}\n"
      "func main() -> int {\n"
      "    Box^ b = new Box(0);\n"
      "    try { middle(b); }\n"
      "    catch (int e) { return b->value + e; }\n"
      "    return 0;\n"
      "}\n") == 14);
}

TEST_CASE("Integration: generic function monomorphization", "[integration][generics]") {
  REQUIRE(compileAndRun(
      "func id<T>(T x) -> T { return x; }\n"
      "func main() -> int {\n"
      "    var i = id<int>(42);\n"
      "    var d = id<double>(3.5);\n"
      "    if (d > 3.0) { return i; }\n"
      "    return 0;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "func max_of<T>(T a, T b) -> T where Comparable<T> {\n"
      "    if (a > b) { return a; }\n"
      "    return b;\n"
      "}\n"
      "func main() -> int { return max_of<int>(40, 42); }\n") == 42);

  REQUIRE(compileAndRun(
      "func first<T>(T[] xs) -> T { return xs[0]; }\n"
      "func main() -> int {\n"
      "    int[3] a = [7, 8, 9];\n"
      "    return first(a);\n"
      "}\n") == 7);

  REQUIRE(compileAndRun(
      "func first<T>(T[] xs) -> T { return xs[0]; }\n"
      "func pair_of<T>(T a, T b) -> (T, T) { return (a, b); }\n"
      "func main() -> int {\n"
      "    double[2] a = [40.5, 2.5];\n"
      "    var x = first(a);\n"
      "    var (p, q) = pair_of<double>(x, 1.5);\n"
      "    if (p + q > 41.9) { return 42; }\n"
      "    return 0;\n"
      "}\n") == 42);

  // 模板参数不再要求与实参位置一一对应：按形参类型模式推导。
  REQUIRE(compileAndRun(
      "func pick<T>(int n, T value) -> T {\n"
      "    if (n > 0) { return value; }\n"
      "    return value;\n"
      "}\n"
      "func sum_with_bias<T>(int bias, T[] items) -> int {\n"
      "    int s = bias;\n"
      "    long i = 0;\n"
      "    while (i < items.len) { s = s + items[i]; i = i + 1; }\n"
      "    return s;\n"
      "}\n"
      "func main() -> int {\n"
      "    int a = pick(1, 20);\n"
      "    int[2] arr = [10, 12];\n"
      "    return a + sum_with_bias(0, arr);\n"
      "}\n") == 42);
}

TEST_CASE("Integration: generic class monomorphization", "[integration][generics]") {
  REQUIRE(compileAndRun(
      "class Box<T> {\n"
      "    T value;\n"
      "    Box(T v) { value = v; }\n"
      "    func get_value() -> T { return value; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box<int>^ b = new Box<int>(42);\n"
      "    return b->get_value();\n"
      "}\n") == 42);

  // 泛型类的显式值构造：Box<int>(42) 需单态化并绑定到特化类构造函数。
  REQUIRE(compileAndRun(
      "class Box<T> {\n"
      "    T value;\n"
      "    Box(T v) { value = v; }\n"
      "    func get_value() -> T { return value; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box<int> b = Box<int>(42);\n"
      "    return b.get_value();\n"
      "}\n") == 42);

  // 嵌套泛型 `>>` 拆分为两个闭合尖括号，且内外层均可构造。
  REQUIRE(compileAndRun(
      "class Box<T> {\n"
      "    T value;\n"
      "    Box(T v) { value = v; }\n"
      "    func get_value() -> T { return value; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box<Box<int>>^ b = new Box<Box<int>>(Box<int>(42));\n"
      "    return b->get_value().get_value();\n"
      "}\n") == 42);

  // 省略显式类型参数时，从构造函数实参反推 T（支持嵌套）。
  REQUIRE(compileAndRun(
      "class Box<T> {\n"
      "    T value;\n"
      "    Box(T v) { value = v; }\n"
      "    func get_value() -> T { return value; }\n"
      "}\n"
      "func main() -> int {\n"
      "    let b = Box(42);\n"
      "    return b.get_value();\n"
      "}\n") == 42);
  REQUIRE(compileAndRun(
      "class Box<T> {\n"
      "    T value;\n"
      "    Box(T v) { value = v; }\n"
      "    func get_value() -> T { return value; }\n"
      "}\n"
      "func main() -> int {\n"
      "    let b = Box(Box(42));\n"
      "    return b.get_value().get_value();\n"
      "}\n") == 42);
}

TEST_CASE("Integration: concept rejection", "[integration][generics]") {
  REQUIRE(compileAndRun(
      "concept Addable<T> = requires (T a, T b) {\n"
      "    { a + b } -> T;\n"
      "};\n"
      "func add<T>(T a, T b) -> T where Addable<T> { return a + b; }\n"
      "func main() -> int { return add<bool>(true, false); }\n") == -2);
}

TEST_CASE("Integration: generic struct monomorphization", "[integration][generics]") {
  REQUIRE(compileAndRun(
      "struct Point<T> {\n"
      "    T x;\n"
      "    T y;\n"
      "    func sum() -> T { return x + y; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Point<int>^ a = new Point<int>();\n"
      "    Point<double>^ b = new Point<double>();\n"
      "    a->x = 40;\n"
      "    a->y = 2;\n"
      "    b->x = 1.5;\n"
      "    b->y = 1.0;\n"
      "    if (b->sum() > 2.0) { return a->sum(); }\n"
      "    return 0;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "struct Point<T> {\n"
      "    T x;\n"
      "    T y;\n"
      "    func sum() -> T { return x + y; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Point<double> p = Point<double>(40.5, 1.5);\n"
      "    if (p.sum() > 41.9) { return 42; }\n"
      "    return 0;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: generic class where constraint", "[integration][generics]") {
  REQUIRE(compileAndRun(
      "class Box<T> where Comparable<T> {\n"
      "    T value;\n"
      "    Box(T v) { value = v; }\n"
      "    func get_value() -> T { return value; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box<int>^ b = new Box<int>(42);\n"
      "    return b->get_value();\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "class Box<T> where Comparable<T> {\n"
      "    T value;\n"
      "    Box(T v) { value = v; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Box<bool>^ b = new Box<bool>(true);\n"
      "    return 0;\n"
      "}\n") == -2);
}

TEST_CASE("Integration: struct value constructor", "[integration][generics]") {
  REQUIRE(compileAndRun(
      "struct Point<T> {\n"
      "    T x;\n"
      "    T y;\n"
      "    Point(T a, T b) { x = a; y = b; }\n"
      "    func sum() -> T { return x + y; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Point<int> p = Point<int>(40, 2);\n"
      "    return p.sum();\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "struct Point<T> {\n"
      "    T x;\n"
      "    T y;\n"
      "    Point(T a, T b) { x = a; y = b; }\n"
      "    func sum() -> T { return x + y; }\n"
      "}\n"
      "func main() -> int {\n"
      "    let p = Point(40, 2);\n"
      "    return p.sum();\n"
      "}\n") == 42);
}

TEST_CASE("Integration: stdlib modules", "[integration][stdlib]") {
  const std::string stdlibDir =
      std::string(C_HAT_SOURCE_DIR) + "/stdlib";

  REQUIRE(compileAndRunWithModules(
      "import std.math.basic;\n"
      "func main() -> int { return add(40, 2); }\n",
      stdlibDir) == 42);

  REQUIRE(compileAndRunWithModules(
      "import std.math.basic as math;\n"
      "func main() -> int { return math.multiply(21, 2); }\n",
      stdlibDir) == 42);

  REQUIRE(compileAndRunWithModules(
      "import std.core.Types;\n"
      "func main() -> int { return compare(40, 2) + 41; }\n",
      stdlibDir) == 42);

  REQUIRE(compileAndRunWithModules(
      "import std.mem;\n"
      "func main() -> int {\n"
      "    int[3] a = [1, 2, 3];\n"
      "    zero(a);\n"
      "    return a[0] + a[1] + a[2] + 42;\n"
      "}\n",
      stdlibDir) == 42);

  REQUIRE(compileAndRunWithModules(
      "import std.string;\n"
      "func main() -> int {\n"
      "    if (length(\"hello\") == 5) { return 42; }\n"
      "    return 0;\n"
      "}\n",
      stdlibDir) == 42);

  REQUIRE(compileAndRunWithModules(
      "import std.core;\n"
      "func main() -> int { return min(2, 42) + max(40, 0); }\n",
      stdlibDir) == 42);

  REQUIRE(compileAndRunWithModules(
      "import std.string;\n"
      "func main() -> int {\n"
      "    if (equal(\"abc\", \"abc\") && !equal(\"abc\", \"abd\")) { return 42; }\n"
      "    return 0;\n"
      "}\n",
      stdlibDir) == 42);

  REQUIRE(compileAndRunWithModules(
      "import std.string;\n"
      "func main() -> int {\n"
      "    if (find(\"hello\", \"ll\") != 2) { return 1; }\n"
      "    if (find(\"hello\", \"x\") != -1) { return 2; }\n"
      "    if (!starts_with(\"hello\", \"he\")) { return 3; }\n"
      "    if (!ends_with(\"hello\", \"lo\")) { return 4; }\n"
      "    return 42;\n"
      "}\n",
      stdlibDir) == 42);

  REQUIRE(compileAndRunWithModules(
      "import std.mem;\n"
      "func main() -> int {\n"
      "    int[3] src = [1, 2, 3];\n"
      "    int[3] dst = [0; 3];\n"
      "    copy(dst, src);\n"
      "    return dst[0] + dst[2] + 38;\n"
      "}\n",
      stdlibDir) == 42);

  REQUIRE(compileAndRunWithModules(
      "import std.mem;\n"
      "func main() -> int {\n"
      "    int[3] a = [0; 3];\n"
      "    int[3] b = [7, 7, 7];\n"
      "    fill(a, 7);\n"
      "    if (equal(a, b)) { return 42; }\n"
      "    return 1;\n"
      "}\n",
      stdlibDir) == 42);

  REQUIRE(compileAndRunWithModules(
      "import std.io.Console;\n"
      "func main() -> int {\n"
      "    print_int(42);\n"
      "    return 42;\n"
      "}\n",
      stdlibDir) == 42);

  REQUIRE(compileAndRunWithModules(
      "import std.io.Console;\n"
      "func main() -> int {\n"
      "    print_long(42);\n"
      "    println_double(2.5);\n"
      "    return 42;\n"
      "}\n",
      stdlibDir) == 42);
}

TEST_CASE("Integration: std.serde static reflection JSON",
          "[integration][stdlib][serde]") {
  const std::string stdlibDir =
      std::string(C_HAT_SOURCE_DIR) + "/stdlib";

  SECTION("basic serialization and deserialization") {
    REQUIRE(compileAndRunWithModules(
        R"CH(import std.serde;
struct Person {
    int id;
    bool active;
    byte![] name;
}
func main() -> int {
    Person p = Person(42, true, "Alice");
    var buf = new byte[256];
    JsonWriter w = json_writer(buf, 256);
    to_json(p, &w);
    if (!json_writer_matches(&w, "{\"id\":42,\"active\":true,\"name\":\"Alice\"}")) {
        return 1;
    }
    Person q = from_json(p, "{\"name\":\"Bob\",\"id\":7,\"active\":false}");
    if (q.id != 7) { return 2; }
    if (q.active) { return 3; }
    if (q.name.len != 3 || q.name[0] != 66) { return 4; }
    return 42;
}
)CH",
        stdlibDir) == 42);
  }

  SECTION("nested structs, Skip and unknown fields") {
    REQUIRE(compileAndRunWithModules(
        R"CH(import std.serde;
attribute Skip {}
struct Address {
    byte![] city;
    int zip;
}
struct User {
    int id;
    long score;
    bool active;
    byte![] name;
    Address addr;
    [Skip] int secret;
}
func main() -> int {
    var buf = new byte[512];
    JsonWriter w = json_writer(buf, 512);
    Address a = Address("Changsha", 410000);
    long big = 987654321;
    big = big * 1000;
    big = 0 - big;
    User u = User(-7, big, false, "Alice", a, 99);
    to_json(u, &w);
    if (!json_writer_matches(&w, "{\"id\":-7,\"score\":-987654321000,\"active\":false,\"name\":\"Alice\",\"addr\":{\"city\":\"Changsha\",\"zip\":410000}}")) {
        return 1;
    }
    User parsed = from_json(u, " { \"active\" : false, \"extra\" : {\"k\":[1,2,{\"z\":true}]}, \"secret\": 123, \"score\": -123456789012, \"id\": -9, \"name\":\"Bob\", \"addr\": { \"zip\": 10001, \"city\": \"NY\" } } ");
    if (parsed.id != -9) { return 2; }
    long want = 123456789;
    want = want * 1000 + 12;
    want = 0 - want;
    if (parsed.score != want) { return 3; }
    if (parsed.active) { return 4; }
    if (parsed.name.len != 3 || parsed.name[0] != 66) { return 5; }
    if (parsed.addr.zip != 10001) { return 6; }
    if (parsed.addr.city.len != 2 || parsed.addr.city[0] != 78) { return 7; }
    if (parsed.secret != 99) { return 8; }
    User emptyu = from_json(u, "{}");
    if (emptyu.id != -7 || emptyu.secret != 99) { return 9; }
    return 42;
}
)CH",
        stdlibDir) == 42);
  }

  SECTION("string escaping, buffer failure and reader error state") {
    REQUIRE(compileAndRunWithModules(
        R"CH(import std.serde;
struct Msg { byte![] text; }
struct P { int id; byte![] name; }
func main() -> int {
    var buf = new byte[256];
    JsonWriter w = json_writer(buf, 256);
    byte![] s = "a\"b\\c\nd";
    Msg m = Msg(s);
    to_json(m, &w);
    if (!json_writer_matches(&w, "{\"text\":\"a\\\"b\\\\c\\nd\"}")) { return 1; }
    Msg raw = from_json(m, "{\"text\":\"a\\\"b\"}");
    if (raw.text.len != 3 || raw.text[0] != 97 || raw.text[1] != 34 || raw.text[2] != 98) { return 2; }
    Msg back = from_json(m, "{\"text\":\"a\\\"b\\\\c\\nd\"}");
    if (back.text.len != 7 || back.text[3] != 92 || back.text[5] != 10 || back.text[6] != 100) { return 5; }
    var small = new byte[4];
    JsonWriter w2 = json_writer(small, 4);
    to_json(m, &w2);
    if (!w2.failed) { return 3; }
    P p = P(1, "a");
    JsonReader^ bad = new_json_reader("{\"id\": tru}");
    P q = from_json_reader(p, bad);
    if (!json_reader_failed(bad)) { return 4; }
    return 42;
}
)CH",
        stdlibDir) == 42);
  }

  SECTION("array fields and unicode string decoding") {
    REQUIRE(compileAndRunWithModules(
        R"CH(import std.serde;
struct Data {
    int[] ints;
    long[] longs;
    bool[] flags;
    byte[] bytes;
    byte![] text;
}
struct Wrap {
    int id;
    Data data;
}
func main() -> int {
    var ints = new int[3];
    ints[0] = 1; ints[1] = 0 - 2; ints[2] = 3;
    var longs = new long[2];
    longs[0] = 0 - 5;
    long big = 987654321;
    big = big * 1000;
    longs[1] = big;
    var flags = new bool[2];
    flags[0] = true; flags[1] = false;
    var bytes = new byte[3];
    bytes[0] = 65; bytes[1] = 0; bytes[2] = 255;
    Data d = Data(ints, longs, flags, bytes, "hi");
    Wrap wv = Wrap(9, d);
    var buf = new byte[512];
    JsonWriter w = json_writer(buf, 512);
    to_json(wv, &w);
    if (!json_writer_matches(&w, "{\"id\":9,\"data\":{\"ints\":[1,-2,3],\"longs\":[-5,987654321000],\"flags\":[true,false],\"bytes\":[65,0,255],\"text\":\"hi\"}}")) {
        return 1;
    }
    var e1 = new int[0]; var e2 = new long[0]; var e3 = new bool[0]; var e4 = new byte[0];
    Data seed = Data(e1, e2, e3, e4, "zz");
    Wrap parsed = from_json(Wrap(0, seed), "{\"data\":{\"text\":\"\\u4f60\\u597d \\uD83D\\uDE00 \\\"x\\\"\\n\",\"bytes\":[1, 2 , 3],\"flags\":[false,true,true],\"longs\":[-9,123],\"ints\":[ ]},\"id\":7}");
    if (parsed.id != 7) { return 2; }
    if (parsed.data.ints.len != 0) { return 3; }
    if (parsed.data.bytes.len != 3 || parsed.data.bytes[0] != 1 || parsed.data.bytes[2] != 3) { return 4; }
    if (parsed.data.longs.len != 2 || parsed.data.longs[0] != 0 - 9 || parsed.data.longs[1] != 123) { return 5; }
    if (parsed.data.flags.len != 3 || parsed.data.flags[0] || !parsed.data.flags[1] || !parsed.data.flags[2]) { return 6; }
    byte![] s = parsed.data.text;
    if (s.len != 16) { return 7; }
    if (s[0] != 0 - 28 || s[1] != 0 - 67 || s[2] != 0 - 96) { return 8; }
    if (s[3] != 0 - 27 || s[4] != 0 - 91 || s[5] != 0 - 67) { return 9; }
    if (s[6] != 32) { return 10; }
    if (s[7] != 0 - 16 || s[8] != 0 - 97 || s[9] != 0 - 104 || s[10] != 0 - 128) { return 11; }
    if (s[11] != 32 || s[12] != 34 || s[13] != 120 || s[14] != 34 || s[15] != 10) { return 12; }
    return 42;
}
)CH",
        stdlibDir) == 42);
  }

  SECTION("struct arrays and generic array dispatch") {
    REQUIRE(compileAndRunWithModules(
        R"CH(import std.serde;
struct Point { int x; int y; }
struct Path {
    byte![] label;
    Point[] points;
    int[] ids;
}
func main() -> int {
    var pts = new Point[2];
    pts[0] = Point(3, 4);
    pts[1] = Point(-5, 6);
    var ids = new int[3];
    ids[0] = 7; ids[1] = 8; ids[2] = 9;
    Path p = Path("route", pts, ids);
    var buf = new byte[512];
    JsonWriter w = json_writer(buf, 512);
    to_json(p, &w);
    if (w.failed) { return 1; }
    if (!json_writer_matches(&w, "{\"label\":\"route\",\"points\":[{\"x\":3,\"y\":4},{\"x\":-5,\"y\":6}],\"ids\":[7,8,9]}")) {
        return 2;
    }
    var emptyPts = new Point[0];
    var emptyIds = new int[0];
    Path seed = Path("", emptyPts, emptyIds);
    Path parsed = from_json(seed, "{\"ids\":[1,2,3,4],\"points\":[{\"y\":8,\"x\":7},{\"x\":-2,\"y\":5}],\"label\":\"back\"}");
    if (parsed.label.len != 4) { return 3; }
    if (parsed.points.len != 2) { return 4; }
    Point a = parsed.points[0];
    Point b = parsed.points[1];
    if (a.x != 7 || a.y != 8) { return 5; }
    if (b.x != 0 - 2 || b.y != 5) { return 6; }
    if (parsed.ids.len != 4) { return 7; }
    if (parsed.ids[0] != 1 || parsed.ids[3] != 4) { return 8; }
    Path empty = from_json(seed, "{\"label\":\"e\",\"points\":[],\"ids\":[ ]}");
    if (empty.points.len != 0 || empty.ids.len != 0) { return 9; }
    return 42;
}
)CH",
        stdlibDir) == 42);
  }

  SECTION("nested arrays") {
    REQUIRE(compileAndRunWithModules(
        R"CH(import std.serde;
struct Point { int x; int y; }
struct Grid {
    int[][] grid;
    Point[][] rows;
}
func main() -> int {
    var grid = new int[][2];
    var r0 = new int[3];
    r0[0] = 1; r0[1] = 2; r0[2] = 3;
    var r1 = new int[1];
    r1[0] = 7;
    grid[0] = r0;
    grid[1] = r1;
    var rows = new Point[][1];
    var row = new Point[2];
    row[0] = Point(1, 2);
    row[1] = Point(3, 4);
    rows[0] = row;
    Grid g = Grid(grid, rows);
    var buf = new byte[512];
    JsonWriter w = json_writer(buf, 512);
    to_json(g, &w);
    if (w.failed) { return 1; }
    if (!json_writer_matches(&w, "{\"grid\":[[1,2,3],[7]],\"rows\":[[{\"x\":1,\"y\":2},{\"x\":3,\"y\":4}]]}")) {
        return 2;
    }
    var emptyGrid = new int[][0];
    var emptyRows = new Point[][0];
    Grid parsed = from_json(Grid(emptyGrid, emptyRows), "{\"rows\":[[{\"y\":8,\"x\":7}]],\"grid\":[[9,8],[],[4,5,6]]}");
    if (parsed.grid.len != 3) { return 3; }
    int[] a = parsed.grid[0];
    int[] b = parsed.grid[1];
    int[] c = parsed.grid[2];
    if (a.len != 2 || a[0] != 9 || a[1] != 8) { return 4; }
    if (b.len != 0) { return 5; }
    if (c.len != 3 || c[0] != 4 || c[2] != 6) { return 6; }
    if (parsed.rows.len != 1) { return 7; }
    Point[] rowOut = parsed.rows[0];
    if (rowOut.len != 1) { return 8; }
    Point p = rowOut[0];
    if (p.x != 7 || p.y != 8) { return 9; }
    return 42;
}
)CH",
        stdlibDir) == 42);
  }

  SECTION("attribute argument reflection and JsonField rename") {
    REQUIRE(compileAndRunWithModules(
        R"CH(import std.serde;
attribute JsonField { name: byte![] }
attribute Range { min: int, max: int }
attribute Skip {}
struct User {
    [JsonField("user_id")] int id;
    [Range(min = 1, max = 9)] int level;
    [JsonField("display_name")] byte![] name;
    [Skip] int secret;
}
func inspect<T>() -> int {
    int r = 0;
    comptime for (var f : @T.fields) {
        comptime if (f.attr_string("JsonField") == "user_id") { r += 1; }
        comptime if (f.attr_string("JsonField", 0) == "user_id") { r += 10; }
        comptime if (f.attr_int("Range", "min") == 1) { r += 100; }
        comptime if (f.attr_int("Range", "max") == 9) { r += 1000; }
    }
    return r;
}
func main() -> int {
    User u = User(7, 3, "ann", 99);
    var buf = new byte[256];
    JsonWriter w = json_writer(buf, 256);
    to_json(u, &w);
    if (w.failed) { return 1; }
    if (!json_writer_matches(&w, "{\"user_id\":7,\"level\":3,\"display_name\":\"ann\"}")) { return 2; }
    User seed = User(0, 0, "", 0);
    User p = from_json(seed, "{\"display_name\":\"bob\",\"user_id\":11,\"level\":4}");
    if (p.id != 11 || p.level != 4) { return 3; }
    if (p.name.len != 3 || p.name[0] != 98 || p.name[2] != 98) { return 4; }
    if (inspect<User>() != 1111) { return 5; }
    return 42;
}
)CH",
        stdlibDir) == 42);
  }

  SECTION("double fields and arrays") {
    REQUIRE(compileAndRunWithModules(
        R"CH(import std.serde;
struct Metrics {
    double ratio;
    double offset;
    double[] samples;
}
func main() -> int {
    var samples = new double[4];
    samples[0] = 3.25;
    samples[1] = 0.0 - 0.5;
    samples[2] = 0.3;
    samples[3] = 3.14159265;
    Metrics m = Metrics(12.5, 0.0, samples);
    var buf = new byte[512];
    JsonWriter w = json_writer(buf, 512);
    to_json(m, &w);
    if (w.failed) { return 1; }
    if (!json_writer_matches(&w, "{\"ratio\":12.5,\"offset\":0,\"samples\":[3.25,-0.5,0.3,3.14159265]}")) {
        return 2;
    }
    var seedSamples = new double[0];
    Metrics seed = Metrics(0.0, 0.0, seedSamples);
    Metrics p = from_json(seed, "{\"samples\":[1.5e2, 0.001, -2.75, 42], \"offset\": -0.25, \"ratio\": 0.1}");
    if (p.ratio < 0.099999 || p.ratio > 0.100001) { return 3; }
    if (p.offset > -0.249999 || p.offset < -0.250001) { return 4; }
    if (p.samples.len != 4) { return 5; }
    if (p.samples[0] < 149.9 || p.samples[0] > 150.1) { return 6; }
    if (p.samples[1] < 0.000999 || p.samples[1] > 0.001001) { return 7; }
    if (p.samples[2] > -2.7499 || p.samples[2] < -2.7501) { return 8; }
    if (p.samples[3] < 41.9 || p.samples[3] > 42.1) { return 9; }
    return 42;
}
)CH",
        stdlibDir) == 42);
  }

  SECTION("enum fields and arrays") {
    REQUIRE(compileAndRunWithModules(
        R"CH(import std.serde;
enum Color { Red, Green, Blue }
enum Status { Ok = 200, NotFound = 404 }
struct Widget {
    Color color;
    Status status;
    Color[] palette;
}
func count_enum_fields<T>() -> int {
    int r = 0;
    comptime for (var f : @T.fields) {
        comptime if (f.type.is_enum) { r += 1; }
    }
    return r;
}
func is_enum_type<T>() -> int {
    comptime if (@T.is_enum) { return 1; }
    return 0;
}
func main() -> int {
    var pal = new Color[2];
    pal[0] = Color.Blue;
    pal[1] = Color.Red;
    Widget w = Widget(Color.Green, Status.NotFound, pal);
    var buf = new byte[512];
    JsonWriter writer = json_writer(buf, 512);
    to_json(w, &writer);
    if (writer.failed) { return 1; }
    if (!json_writer_matches(&writer, "{\"color\":\"Green\",\"status\":\"NotFound\",\"palette\":[\"Blue\",\"Red\"]}")) {
        return 2;
    }
    var emptyPal = new Color[0];
    Widget seed = Widget(Color.Red, Status.Ok, emptyPal);
    Widget p = from_json(seed, "{\"palette\":[\"Blue\",\"Green\"],\"status\":\"NotFound\",\"color\":\"Green\"}");
    if (p.color != Color.Green) { return 3; }
    if (p.status != Status.NotFound) { return 4; }
    if (p.palette.len != 2) { return 5; }
    if (p.palette[0] != Color.Blue || p.palette[1] != Color.Green) { return 6; }
    Widget q = from_json(seed, "{\"color\":2,\"status\":404,\"palette\":[1,0]}");
    if (q.color != Color.Blue) { return 7; }
    if (q.status != Status.NotFound) { return 8; }
    if (q.palette[0] != Color.Green || q.palette[1] != Color.Red) { return 9; }
    JsonReader^ bad = new_json_reader("{\"color\":\"Purple\"}");
    Widget b = from_json_reader(seed, bad);
    if (!json_reader_failed(bad)) { return 10; }
    if (count_enum_fields<Widget>() != 2) { return 11; }
    if (is_enum_type<Color>() != 1 || is_enum_type<Widget>() != 0) { return 12; }
    return 42;
}
)CH",
        stdlibDir) == 42);
  }

  SECTION("attribute bool reflection") {
    REQUIRE(compileAndRunWithModules(
        R"CH(attribute Flag { enabled: bool }
struct Item {
    [Flag(enabled = true)] int a;
    [Flag(false)] int b;
    int c;
}
func inspect<T>() -> int {
    int r = 0;
    comptime for (var f : @T.fields) {
        comptime if (f.attr_bool("Flag")) { r += 1; }
        comptime if (f.attr_bool("Flag", 0)) { r += 10; }
        comptime if (f.attr_bool("Flag", "enabled")) { r += 100; }
        comptime if (!f.attr_bool("Flag", "missing")) { r += 1000; }
    }
    return r;
}
func main() -> int {
    if (inspect<Item>() != 3111) { return 1; }
    return 42;
}
)CH",
        stdlibDir) == 42);
  }

  SECTION("float fields and arrays") {
    REQUIRE(compileAndRunWithModules(
        R"CH(import std.serde;
struct Metrics {
    float ratio;
    double offset;
    float[] samples;
}
func main() -> int {
    var samples = new float[3];
    samples[0] = 0.25;
    samples[1] = 0.0 - 2.5;
    samples[2] = 3.0;
    Metrics m = Metrics(1.5, 2.25, samples);
    var buf = new byte[512];
    JsonWriter w = json_writer(buf, 512);
    to_json(m, &w);
    if (w.failed) { return 1; }
    if (!json_writer_matches(&w, "{\"ratio\":1.5,\"offset\":2.25,\"samples\":[0.25,-2.5,3]}")) {
        return 2;
    }
    var emptySamples = new float[0];
    Metrics seed = Metrics(0.0, 0.0, emptySamples);
    Metrics p = from_json(seed, "{\"samples\":[1.5e1,0.5,-1.25],\"offset\":-0.5,\"ratio\":4.75}");
    if (p.ratio < 4.74 || p.ratio > 4.76) { return 3; }
    if (p.offset > -0.499 || p.offset < -0.501) { return 4; }
    if (p.samples.len != 3) { return 5; }
    if (p.samples[0] < 14.99 || p.samples[0] > 15.01) { return 6; }
    if (p.samples[1] < 0.499 || p.samples[1] > 0.501) { return 7; }
    if (p.samples[2] > -1.249 || p.samples[2] < -1.251) { return 8; }
    return 42;
}
)CH",
        stdlibDir) == 42);
  }

  SECTION("strict JSON reader and missing fields") {
    REQUIRE(compileAndRunWithModules(
        R"CH(import std.serde;
struct Config {
    int id;
    byte![] name;
    bool enabled;
}
func main() -> int {
    Config seed = Config(0, "", false);
    JsonReader^ ok = new_strict_json_reader("{\"name\":\"a\",\"enabled\":true,\"id\":7}");
    Config c = from_json_reader(seed, ok);
    if (json_reader_failed(ok) || json_reader_missing_field(ok)) { return 1; }
    if (c.id != 7 || c.name.len != 1 || c.name[0] != 97 || !c.enabled) { return 2; }
    JsonReader^ missing = new_strict_json_reader("{\"id\":7}");
    Config m = from_json_reader(seed, missing);
    if (!json_reader_failed(missing)) { return 3; }
    if (!json_reader_missing_field(missing)) { return 4; }
    JsonReader^ empty = new_strict_json_reader("{}");
    Config e = from_json_reader(seed, empty);
    if (!json_reader_failed(empty) || !json_reader_missing_field(empty)) { return 5; }
    JsonReader^ unknown = new_strict_json_reader("{\"id\":1,\"name\":\"b\",\"enabled\":false,\"extra\":9}");
    Config u = from_json_reader(seed, unknown);
    if (!json_reader_failed(unknown)) { return 6; }
    if (json_reader_missing_field(unknown)) { return 7; }
    JsonReader^ loose = new_json_reader("{\"id\":1,\"extra\":9}");
    Config l = from_json_reader(seed, loose);
    if (json_reader_failed(loose)) { return 8; }
    if (l.id != 1) { return 9; }
    JsonReader^ strictFrom = new_strict_json_reader("{\"id\":2,\"name\":\"c\",\"enabled\":true}");
    Config s = from_json_reader(seed, strictFrom);
    if (json_reader_failed(strictFrom) || s.id != 2) { return 10; }
    return 42;
}
)CH",
        stdlibDir) == 42);
  }
}

TEST_CASE("Integration: module imports", "[integration][module]") {
  namespace fs = std::filesystem;
  fs::path dir = fs::temp_directory_path() / "c_hat_module_test";
  fs::remove_all(dir);
  fs::create_directories(dir);
  {
    std::ofstream a(dir / "A.ch");
    a << "module A;\npublic func foo() -> int { return 42; }\n"
         "public class C { public int x; }\n";
  }
  {
    std::ofstream b(dir / "B.ch");
    b << "module B;\nimport A;\n"
         "public func bar() -> int { return foo(); }\n";
  }
  {
    std::ofstream c(dir / "C.ch");
    c << "module C;\npublic func foo() -> int { return 10; }\n"
         "public class C { public int x; }\n";
  }
  {
    std::ofstream d(dir / "D.ch");
    d << "module D;\npublic struct P { int x; int y; }\n"
         "public func make() -> P { return P(40, 2); }\n";
  }
  {
    std::ofstream v(dir / "V.ch");
    v << "module V;\npublic var g = 40;\n"
         "public class C {\n"
         "    public int x;\n"
         "    public C() { x = 0; }\n"
         "    public func bump() { g = g + 2; x = g; }\n"
         "}\n"
         "public func helper() -> int { return 0; }\n"
         "public func add(a: int, b: int) -> int {\n"
         "    return a + b + helper();\n"
         "}\n"
         "public func make() -> C { C c = C(); c.x = 40; return c; }\n";
  }
  {
    std::ofstream x(dir / "X.ch");
    x << "module X;\npublic var g = 0;\n"
         "public class C {\n"
         "    public int x;\n"
         "    public C() { x = 0; }\n"
         "}\n"
         "public func helper() -> int { return 0; }\n"
         "public func add(a: int, b: int) -> int {\n"
         "    return a + b + helper();\n"
         "}\n"
         "public func make() -> C { C c = C(); c.x = 0; return c; }\n";
  }
  {
    std::ofstream i(dir / "I.ch");
    i << "module I;\n"
         "public interface Drawable {\n"
         "    func draw() -> int;\n"
         "    func twice() -> int { return self.draw(); }\n"
         "}\n"
         "public class Circle : Drawable {\n"
         "    public func draw() -> int { return 40; }\n"
         "}\n"
         "public func test() -> int {\n"
         "    Drawable^ d = new Circle();\n"
         "    return d->draw() + 2;\n"
         "}\n";
  }
  {
    std::ofstream e(dir / "E.ch");
    e << "module E;\n"
         "public enum Color { Red, Green }\n"
         "public func pick() -> int {\n"
         "    Color c = Color.Green;\n"
         "    if (c == Color.Green) { return 20; }\n"
         "    return 0;\n"
         "}\n";
  }
  {
    std::ofstream f(dir / "F.ch");
    f << "module F;\n"
         "public enum Color { Blue, Red }\n"
         "public func other() -> int { return 22; }\n";
  }
  {
    std::ofstream m(dir / "M.ch");
    m << "module M;\n"
         "public class C { public int x; public C(int v) { x = v; } }\n"
         "public using Alias = C;\n"
         "public func make() -> Alias { return C(40); }\n";
  }
  {
    std::ofstream n(dir / "N.ch");
    n << "module N;\n"
         "public class C { public int x; public C(int v) { x = v; } }\n"
         "public using Alias = C;\n"
         "public func make() -> Alias { return C(2); }\n";
  }
  int result = compileAndRunWithModules(
      "import B;\nfunc main() -> int { return bar(); }\n", dir.string());
  REQUIRE(result == 42);

  result = compileAndRunWithModules(
      "import A;\nfunc main() -> int { return A.foo(); }\n",
      dir.string());
  REQUIRE(result == 42);

  result = compileAndRunWithModules(
      "import A as X;\nfunc main() -> int { return X.foo(); }\n",
      dir.string());
  REQUIRE(result == 42);

  result = compileAndRunWithModules(
      "import A;\nimport C;\n"
      "func main() -> int { return A.foo() + C.foo() - 10; }\n",
      dir.string());
  REQUIRE(result == 42);

  result = compileAndRunWithModules(
      "import D;\n"
      "func main() -> int { P p = D.make(); return p.x + p.y; }\n",
      dir.string());
  REQUIRE(result == 42);

  result = compileAndRunWithModules(
      "import A;\nimport C;\n"
      "func main() -> int {\n"
      "    A.C^ a = new A.C();\n"
      "    C.C^ c = new C.C();\n"
      "    a->x = 40;\n"
      "    c->x = 2;\n"
      "    return a->x + c->x;\n"
      "}\n",
      dir.string());
  REQUIRE(result == 42);

  result = compileAndRunWithModules(
      "import V;\n"
      "func main() -> int {\n"
      "    g = g + 2;\n"
      "    return g;\n"
      "}\n",
      dir.string());
  REQUIRE(result == 42);

  result = compileAndRunWithModules(
      "import V;\nimport X;\n"
      "func main() -> int {\n"
      "    V.g = V.g + 2;\n"
      "    return V.g + X.g;\n"
      "}\n",
      dir.string());
  REQUIRE(result == 42);

  result = compileAndRunWithModules(
      "import V;\nimport X;\n"
      "func main() -> int {\n"
      "    V.C c = V.make();\n"
      "    c.bump();\n"
      "    return V.g + X.g + V.add(0, 0) + X.add(0, 0);\n"
      "}\n",
      dir.string());
  REQUIRE(result == 42);

  result = compileAndRunWithModules(
      "import I;\n"
      "func main() -> int {\n"
      "    I.Drawable^ d = new I.Circle();\n"
      "    return d->draw() + 2;\n"
      "}\n",
      dir.string());
  REQUIRE(result == 42);

  result = compileAndRunWithModules(
      "import I;\n"
      "func main() -> int { return test(); }\n",
      dir.string());
  REQUIRE(result == 42);

  result = compileAndRunWithModules(
      "import I;\n"
      "func main() -> int {\n"
      "    I.Drawable^ d = new I.Circle();\n"
      "    return d->twice() + 2;\n"
      "}\n",
      dir.string());
  REQUIRE(result == 42);

  result = compileAndRunWithModules(
      "import I;\n"
      "func main() -> int {\n"
      "    I.Drawable d = new I.Circle();\n"
      "    return d.draw() + 2;\n"
      "}\n",
      dir.string());
  REQUIRE(result == 42);

  result = compileAndRunWithModules(
      "import E;\nimport F;\n"
      "func main() -> int {\n"
      "    E.Color c = E.Color.Green;\n"
      "    F.Color f = F.Color.Red;\n"
      "    if (c == E.Color.Green && f == F.Color.Red) {\n"
      "        return pick() + other();\n"
      "    }\n"
      "    return 1;\n"
      "}\n",
      dir.string());
  REQUIRE(result == 42);

  result = compileAndRunWithModules(
      "import E;\n"
      "func main() -> int {\n"
      "    E.Color c = E.Color.Green;\n"
      "    match (c) {\n"
      "        E.Color.Red => { return 1; }\n"
      "        E.Color.Green => { return 42; }\n"
      "    }\n"
      "}\n",
      dir.string());
  REQUIRE(result == 42);

  result = compileAndRunWithModules(
      "import M;\nimport N;\n"
      "func main() -> int {\n"
      "    M.Alias a = M.make();\n"
      "    N.Alias b = N.make();\n"
      "    return a.x + b.x;\n"
      "}\n",
      dir.string());
  fs::remove_all(dir);
  REQUIRE(result == 42);
}

#ifndef _WIN32
static void expectAbort(const std::string &source) {
  pid_t pid = fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    std::signal(SIGABRT, SIG_DFL);
    int result = compileAndRun(source);
    _exit(result);
  }
  int status = 0;
  REQUIRE(waitpid(pid, &status, 0) == pid);
  REQUIRE(WIFSIGNALED(status));
  REQUIRE(WTERMSIG(status) == SIGABRT);
}

TEST_CASE("Integration: runtime bounds abort", "[integration][bounds]") {
  expectAbort(
      "func main() -> int {\n"
      "    int[3] a = [1, 2, 3];\n"
      "    var i = 3;\n"
      "    return a[i];\n"
      "}\n");

  expectAbort(
      "func main() -> int {\n"
      "    int[4] a = [1, 2, 3, 4];\n"
      "    var e = 5;\n"
      "    int[] s = a[1..e];\n"
      "    return s[0];\n"
      "}\n");
}
#endif

TEST_CASE("Integration: string interpolation basic",
          "[integration][string][interpolation]") {
  const std::string stdlibDir =
      std::string(C_HAT_SOURCE_DIR) + "/stdlib";
  REQUIRE(compileAndRunWithModules(
      "import std.string;\n"
      "func main() -> int {\n"
      "    var s = $\"Hello {42} {-7} {true} {false} {'A'} {{ok}}\";\n"
      "    if (!equal(s, \"Hello 42 -7 true false A {ok}\")) { return 1; }\n"
      "    if (!equal($\"calc {(1 + 2) * 3}\", \"calc 9\")) { return 2; }\n"
      "    long big = 1000000;\n"
      "    big = big * 1234567;\n"
      "    big = 0 - big;\n"
      "    if (!equal($\"n={big}\", \"n=-1234567000000\")) { return 3; }\n"
      "    if (!equal($\"s={\"xy\"}!\", \"s=xy!\")) { return 4; }\n"
      "    return 42;\n"
      "}\n",
      stdlibDir) == 42);
}

TEST_CASE("Integration: string interpolation custom operator $ handler",
          "[integration][string][interpolation][handler]") {
  REQUIRE(compileAndRun(
      "struct Query { int total; }\n"
      "struct QueryHandler {\n"
      "    int total;\n"
      "    int literals;\n"
      "    public func append_literal(literalview s) { literals += 1; }\n"
      "    public func append_value(int v) { total += v; }\n"
      "    public func result() -> Query { return Query(total + literals); }\n"
      "}\n"
      "extension Query {\n"
      "    public static func operator \"$\"(int literal_len, int hole_count) -> QueryHandler {\n"
      "        QueryHandler h = QueryHandler(0, 0);\n"
      "        h.total = literal_len * 1000 + hole_count * 100;\n"
      "        h.literals = 0;\n"
      "        return h;\n"
      "    }\n"
      "}\n"
      "func make_query() -> Query { return $\"x {7}\"; }\n"
      "func main() -> int {\n"
      "    Query s = $\"abc {1} de {2}\";\n"
      "    if (s.total != 8205) { return 1; }\n"
      "    Query t = Query(0);\n"
      "    t = $\"y {3}\";\n"
      "    if (t.total != 2104) { return 2; }\n"
      "    if (make_query().total != 2108) { return 3; }\n"
      "    return 42;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "struct Plain { int x; }\n"
      "func main() -> int {\n"
      "    Plain p = $\"x\";\n"
      "    return 0;\n"
      "}\n") == -2);
}

TEST_CASE("Integration: std.text interpolation handler",
          "[integration][string][interpolation][std.text]") {
  const std::string stdlibDir =
      std::string(C_HAT_SOURCE_DIR) + "/stdlib";
  REQUIRE(compileAndRunWithModules(
      "import std.text;\n"
      "func main() -> int {\n"
      "    string s = $\"abc {12} de {34}\";\n"
      "    if (s.len != 12) { return 1; }\n"
      "    if (s.ptr[0] != 'a' || s.ptr[4] != '1' || s.ptr[5] != '2') { return 2; }\n"
      "    if (s.ptr[11] != '4') { return 3; }\n"
      "    string name = \"world\" as string;\n"
      "    bool ok = true;\n"
      "    long big = 1234567890;\n"
      "    big = big * 1000;\n"
      "    string t = $\"hi {name}! {-105} {ok} {big} {'Z'}\";\n"
      "    if (t.len != 35) { return 4; }\n"
      "    if (t.ptr[10] != '-' || t.ptr[15] != 't' || t.ptr[34] != 'Z') { return 5; }\n"
      "    if (t.ptr[20] != '1' || t.ptr[32] != '0') { return 6; }\n"
      "    byte![] raw = \"xy\";\n"
      "    string bs = $\"raw={raw}\";\n"
      "    if (bs.len != 6 || bs.ptr[4] != 'x' || bs.ptr[5] != 'y') { return 7; }\n"
      "    return 42;\n"
      "}\n",
      stdlibDir) == 42);
}

TEST_CASE("Integration: std.text interpolation float double bool",
          "[integration][string][interpolation][std.text]") {
  const std::string stdlibDir =
      std::string(C_HAT_SOURCE_DIR) + "/stdlib";
  REQUIRE(compileAndRunWithModules(
      "import std.text;\n"
      "func main() -> int {\n"
      "    float f = 1.5;\n"
      "    double d = -2.25;\n"
      "    bool ok = true;\n"
      "    bool no = false;\n"
      "    string s = $\"f={f} d={d} ok={ok} no={no}\";\n"
      "    if (s.len != 30) { return 1; }\n"
      "    if (s.ptr[0] != 'f' || s.ptr[2] != '1' || s.ptr[3] != '.' || s.ptr[4] != '5') { return 2; }\n"
      "    if (s.ptr[8] != '-' || s.ptr[9] != '2' || s.ptr[10] != '.' || s.ptr[11] != '2' || s.ptr[12] != '5') { return 3; }\n"
      "    if (s.ptr[17] != 't' || s.ptr[20] != 'e') { return 4; }\n"
      "    if (s.ptr[25] != 'f' || s.ptr[29] != 'e') { return 5; }\n"
      "    float whole = 2.0;\n"
      "    double neg = -0.5;\n"
      "    string w = $\"w={whole} n={neg}\";\n"
      "    if (w.len != 10) { return 6; }\n"
      "    if (w.ptr[2] != '2' || w.ptr[6] != '-' || w.ptr[9] != '5') { return 7; }\n"
      "    TextHandler h = TextHandler(0);\n"
      "    h.append_value_float(3.5);\n"
      "    h.append_value_double(-0.25);\n"
      "    h.append_value_bool(false);\n"
      "    string v = h.result();\n"
      "    if (v.len != 13) { return 8; }\n"
      "    if (v.ptr[0] != '3' || v.ptr[3] != '-' || v.ptr[7] != '5' || v.ptr[8] != 'f') { return 9; }\n"
      "    return 42;\n"
      "}\n",
      stdlibDir) == 42);
}

TEST_CASE("Integration: literalview method argument coercion",
          "[integration][literalview][method]") {
  REQUIRE(compileAndRun(
      "struct Sink {\n"
      "    public byte[16] buf;\n"
      "    public int count;\n"
      "    public Sink(int unused) { count = 0; }\n"
      "    public func take(literalview s) -> int {\n"
      "        int i = 0;\n"
      "        while (i < s.len && count < 16) {\n"
      "            buf[count] = s.ptr[i];\n"
      "            count += 1;\n"
      "            i += 1;\n"
      "        }\n"
      "        return count;\n"
      "    }\n"
      "    public func take_self(literalview s) -> int {\n"
      "        return self.take(s);\n"
      "    }\n"
      "    public func take_literal() -> int {\n"
      "        return self.take(\"ef\");\n"
      "    }\n"
      "}\n"
      "func take_fn(literalview s) -> int { return s.len; }\n"
      "func main() -> int {\n"
      "    Sink s = Sink(0);\n"
      "    if (s.take(\"abcd\") != 4) { return 1; }\n"
      "    if (s.take_literal() != 6) { return 2; }\n"
      "    if (s.take_self(\"gh\") != 8) { return 3; }\n"
      "    if (s.buf[0] != 'a' || s.buf[3] != 'd' || s.buf[5] != 'f' || s.buf[7] != 'h') { return 4; }\n"
      "    if (take_fn(\"hello\") != 5) { return 5; }\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: array ptr lvalue write",
          "[integration][array][pointer]") {
  REQUIRE(compileAndRun(
      "func fill_two(byte^ p) {\n"
      "    p[0] = 65 as byte;\n"
      "    p[1] = 66 as byte;\n"
      "}\n"
      "func main() -> int {\n"
      "    byte[4] a = [0, 0, 0, 0];\n"
      "    a.ptr[2] = 67 as byte;\n"
      "    fill_two(a.ptr);\n"
      "    if (a[0] != 'A' || a[1] != 'B' || a[2] != 'C') { return 1; }\n"
      "    if (a.len != 4) { return 2; }\n"
      "    byte[4] b = [0, 0, 0, 0];\n"
      "    byte[] view = b[0..4];\n"
      "    view[3] = 68 as byte;\n"
      "    if (b[3] != 'D') { return 3; }\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: string interpolation byte slice",
          "[integration][string][interpolation]") {
  const std::string stdlibDir =
      std::string(C_HAT_SOURCE_DIR) + "/stdlib";
  REQUIRE(compileAndRunWithModules(
      "import std.string;\n"
      "func greet(byte![] name, int n) -> int {\n"
      "    var msg = $\"Hello {name}! n={n}\";\n"
      "    if (!equal(msg, \"Hello C^! n=42\")) { return 1; }\n"
      "    if (length(msg) != 14) { return 2; }\n"
      "    if (msg.len != 14) { return 3; }\n"
      "    return 42;\n"
      "}\n"
      "func main() -> int { return greet(\"C^\", 42); }\n",
      stdlibDir) == 42);
}

TEST_CASE("Integration: string interpolation float and double",
          "[integration][string][interpolation]") {
  const std::string stdlibDir =
      std::string(C_HAT_SOURCE_DIR) + "/stdlib";
  REQUIRE(compileAndRunWithModules(
      "import std.string;\n"
      "func main() -> int {\n"
      "    float f = 1.5;\n"
      "    double d = 2.25;\n"
      "    if (!equal($\"f={f} d={d}\", \"f=1.5 d=2.25\")) { return 1; }\n"
      "    double whole = 2.0;\n"
      "    if (!equal($\"w={whole}\", \"w=2\")) { return 2; }\n"
      "    float neg = -0.5;\n"
      "    if (!equal($\"n={neg}\", \"n=-0.5\")) { return 3; }\n"
      "    if (!equal($\"calc={1.5 + 2.0}\", \"calc=3.5\")) { return 4; }\n"
      "    return 42;\n"
      "}\n",
      stdlibDir) == 42);
}

TEST_CASE("Integration: as string conversion",
          "[integration][string][cast]") {
  const std::string stdlibDir =
      std::string(C_HAT_SOURCE_DIR) + "/stdlib";
  REQUIRE(compileAndRunWithModules(
      "import std.string;\n"
      "func main() -> int {\n"
      "    string s = 42 as string;\n"
      "    if (!equal($\"{s}\", \"42\")) { return 1; }\n"
      "    if (!equal($\"[{(0 - 7) as string}]\", \"[-7]\")) { return 2; }\n"
      "    string f = 1.5 as string;\n"
      "    if (!equal($\"{f}\", \"1.5\")) { return 3; }\n"
      "    string w = \"hi\" as string;\n"
      "    if (!equal($\"{w}!\", \"hi!\")) { return 4; }\n"
      "    byte![] raw = \"xyz\";\n"
      "    string v = raw as string;\n"
      "    if (!equal($\"{v}\", \"xyz\")) { return 5; }\n"
      "    return 42;\n"
      "}\n",
      stdlibDir) == 42);

  // 不支持格式化的聚合类型转 string 必须在语义阶段拒绝。
  REQUIRE(compileAndRun(
      "struct P { int x; }\n"
      "func main() -> int {\n"
      "    P p = P(1);\n"
      "    string s = p as string;\n"
      "    return 0;\n"
      "}\n") == -2);
}

TEST_CASE("Integration: variadic pack initializer fold and explicit args",
          "[integration][generics][fold][expansion]") {
  REQUIRE(compileAndRun(
      "func sum_init(int... xs) -> int {\n"
      "    return (100 + ... + xs);\n"
      "}\n"
      "func sub_init(int... xs) -> int {\n"
      "    return (10 - ... - xs);\n"
      "}\n"
      "func all_true(bool... flags) -> bool {\n"
      "    return (flags && ...);\n"
      "}\n"
      "func any_true(bool... flags) -> bool {\n"
      "    return (flags || ...);\n"
      "}\n"
      "func add_all<T...>(T... values) -> T {\n"
      "    return (0 + ... + values);\n"
      "}\n"
      "func sum_generic<T...>(T... values) -> T {\n"
      "    return (values + ...);\n"
      "}\n"
      "func main() -> int {\n"
      "    if (sum_init(1, 2, 3) != 106) { return 1; }\n"
      "    if (sum_init() != 100) { return 2; }\n"
      "    if (sub_init(3, 2) != 5) { return 3; }\n"
      "    if (!all_true()) { return 4; }\n"
      "    if (any_true()) { return 5; }\n"
      "    int z = add_all<int>();\n"
      "    if (z != 0) { return 6; }\n"
      "    int s = add_all<int>(1, 2, 3);\n"
      "    if (s != 6) { return 7; }\n"
      "    if (sum_generic<int>(1, 2, 3) != 6) { return 8; }\n"
      "    double d = sum_generic<double>(1.5, 2.25);\n"
      "    if (d < 3.74 || d > 3.76) { return 9; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 显式模板实参必须与实参类型一致。
  REQUIRE(compileAndRun(
      "func sum_generic<T...>(T... values) -> T {\n"
      "    return (values + ...);\n"
      "}\n"
      "func main() -> int {\n"
      "    double d = sum_generic<int>(1, 2.0);\n"
      "    return 0;\n"
      "}\n") == -2);
  // 显式模板实参数量必须匹配。
  REQUIRE(compileAndRun(
      "func sum_generic<T...>(T... values) -> T {\n"
      "    return (values + ...);\n"
      "}\n"
      "func main() -> int {\n"
      "    int d = sum_generic<int, int>(1, 2);\n"
      "    return 0;\n"
      "}\n") == -2);
  // 无初始值的空 pack 折叠仅允许 &&/||。
  REQUIRE(compileAndRun(
      "func product(int... xs) -> int { return (xs * ...); }\n"
      "func main() -> int { return product(); }\n") == -2);
}

TEST_CASE("Integration: runtime reflection rtti",
          "[integration][reflection][rtti]") {
  const std::string stdlibDir =
      std::string(C_HAT_SOURCE_DIR) + "/stdlib";

  REQUIRE(compileAndRunWithModules(
      "import std.string;\n"
      "[Reflectable] class Animal {\n"
      "    public int id;\n"
      "    public Animal() {}\n"
      "    public virtual func speak() -> int { return 1; }\n"
      "}\n"
      "[Reflectable] class Dog : Animal {\n"
      "    public int age;\n"
      "    public Dog() : base() {}\n"
      "    public override func speak() -> int { return 2; }\n"
      "    public func bark(int v) -> int { return v + 3; }\n"
      "}\n"
      "[Reflectable] class Cat : Animal {\n"
      "    public Cat() : base() {}\n"
      "    public override func speak() -> int { return 3; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Animal a = Animal();\n"
      "    if (!equal($\"{a.rtti.name}\", \"Animal\")) { return 1; }\n"
      "    Dog d = Dog();\n"
      "    if (!equal($\"{d.rtti.name}\", \"Dog\")) { return 2; }\n"
      "    Animal^ p = new Dog();\n"
      "    if (p->speak() != 2) { return 3; }\n"
      "    if (!equal($\"{p.rtti.name}\", \"Dog\")) { return 4; }\n"
      "    Animal^ c = new Cat();\n"
      "    if (c->speak() != 3) { return 5; }\n"
      "    if (!equal($\"{c.rtti.name}\", \"Cat\")) { return 6; }\n"
      "    if (d.rtti.field_count != 2 || d.rtti.field_count() != 2) { return 7; }\n"
      "    if (d.rtti.method_count != 2 || d.rtti.method_count() != 2) { return 8; }\n"
      "    if (!equal($\"{d.rtti.field_name(0)}\", \"id\")) { return 9; }\n"
      "    if (!equal($\"{d.rtti.field_name(1)}\", \"age\")) { return 10; }\n"
      "    if (d.rtti.field_name(2).len != 0) { return 11; }\n"
      "    if (!equal($\"{d.rtti.method_name(0)}\", \"speak\")) { return 12; }\n"
      "    if (!equal($\"{d.rtti.method_name(1)}\", \"bark\")) { return 13; }\n"
      "    var info = d.rtti;\n"
      "    if (info.field_count() != 2) { return 14; }\n"
      "    if (!equal($\"{p->rtti.field_name(1)}\", \"age\")) { return 15; }\n"
      "    if (!equal($\"{p->rtti.method_name(1)}\", \"bark\")) { return 16; }\n"
      "    if (!d.rtti.has_field(\"id\") || !d.rtti.has_field(\"age\")) { return 17; }\n"
      "    if (d.rtti.has_field(\"missing\")) { return 18; }\n"
      "    if (d.rtti.find_field(\"age\") != 1 || d.rtti.find_field(\"x\") != -1) { return 19; }\n"
      "    if (!d.rtti.has_method(\"speak\") || !d.rtti.has_method(\"bark\")) { return 20; }\n"
      "    if (d.rtti.has_method(\"nope\")) { return 21; }\n"
      "    if (d.rtti.find_method(\"bark\") != 1 || d.rtti.find_method(\"nope\") != -1) { return 22; }\n"
      "    if (!equal($\"{d.rtti.field_type_name(0)}\", \"int\")) { return 23; }\n"
      "    if (!equal($\"{d.rtti.field_type_name(1)}\", \"int\")) { return 24; }\n"
      "    if (d.rtti.field_type_name(2).len != 0) { return 25; }\n"
      "    if (d.rtti.method_param_count(0) != 0 || d.rtti.method_param_count(1) != 1) { return 26; }\n"
      "    if (d.rtti.method_param_count(2) != 0) { return 27; }\n"
      "    if (!p->rtti.has_field(\"age\") || p->rtti.find_field(\"age\") != 1) { return 28; }\n"
      "    return 42;\n"
      "}\n",
      stdlibDir) == 42);

  // 未标注 [Reflectable] 的类不暴露 rtti。
  REQUIRE(compileAndRun(
      "class Plain { Plain() {} }\n"
      "func main() -> int {\n"
      "    Plain p = Plain();\n"
      "    return p.rtti.name;\n"
      "}\n") == -2);

  // [Reflectable] 类不能声明同名非 literalview 字段。
  REQUIRE(compileAndRun(
      "[Reflectable] class Bad {\n"
      "    int rtti;\n"
      "    Bad() {}\n"
      "}\n"
      "func main() -> int { return 0; }\n") == -2);

  // 运行期 RTTI 查询的参数类型/个数必须匹配。
  REQUIRE(compileAndRun(
      "[Reflectable] class Box {\n"
      "    public int x;\n"
      "    public Box() {}\n"
      "}\n"
      "func main() -> int {\n"
      "    Box b = Box();\n"
      "    return b.rtti.field_name(\"x\").len;\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "[Reflectable] class Box {\n"
      "    public int x;\n"
      "    public Box() {}\n"
      "}\n"
      "func main() -> int {\n"
      "    Box b = Box();\n"
      "    return b.rtti.method_count(1);\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "[Reflectable] class Box {\n"
      "    public int x;\n"
      "    public Box() {}\n"
      "}\n"
      "func main() -> int {\n"
      "    Box b = Box();\n"
      "    return b.rtti.has_field(1);\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "[Reflectable] class Box {\n"
      "    public int x;\n"
      "    public Box() {}\n"
      "}\n"
      "func main() -> int {\n"
      "    Box b = Box();\n"
      "    return b.rtti.field_type_name(\"x\").len;\n"
      "}\n") == -2);

  // 运行期 RTTI 字段布局：offset/size 使用目标 ABI 布局（含注入的 rtti 槽位）。
  REQUIRE(compileAndRun(
      "[Reflectable] class Layout {\n"
      "    public int a;\n"
      "    public long b;\n"
      "    public int c;\n"
      "    public Layout() {}\n"
      "}\n"
      "[Reflectable] class Ext : Layout {\n"
      "    public int d;\n"
      "    public Ext() : base() {}\n"
      "}\n"
      "func main() -> int {\n"
      "    Layout x = Layout();\n"
      "    if (x.rtti.field_offset(0) != 16 || x.rtti.field_size(0) != 4) { return 1; }\n"
      "    if (x.rtti.field_offset(1) != 24 || x.rtti.field_size(1) != 8) { return 2; }\n"
      "    if (x.rtti.field_offset(2) != 32 || x.rtti.field_size(2) != 4) { return 3; }\n"
      "    if (x.rtti.field_offset(3) != 0 || x.rtti.field_size(3) != 0) { return 4; }\n"
      "    Ext e = Ext();\n"
      "    if (e.rtti.field_offset(3) != 36 || e.rtti.field_size(3) != 4) { return 5; }\n"
      "    Layout^ p = new Ext();\n"
      "    if (p->rtti.field_offset(3) != 36 || p->rtti.field_size(2) != 4) { return 6; }\n"
      "    return 42;\n"
      "}\n") == 42);
  REQUIRE(compileAndRun(
      "[Reflectable] class Box {\n"
      "    public int x;\n"
      "    public Box() {}\n"
      "}\n"
      "func main() -> int {\n"
      "    Box b = Box();\n"
      "    return b.rtti.field_offset(\"x\");\n"
      "}\n") == -2);
}

TEST_CASE("Integration: method receiver lvalue mutation",
          "[integration][class][method]") {
  REQUIRE(compileAndRun(
      "class Counter {\n"
      "    int total;\n"
      "    Counter() { total = 0; }\n"
      "    func bump(int d) { total += d; }\n"
      "    func value() -> int { return total; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Counter c = Counter();\n"
      "    c.bump(5);\n"
      "    c.bump(7);\n"
      "    return c.value();\n"
      "}\n") == 12);

  // 临时接收者没有可取地址的存储，仍按值副本调用。
  REQUIRE(compileAndRun(
      "class Box {\n"
      "    int v;\n"
      "    Box(int x) { v = x; }\n"
      "    func value() -> int { return v; }\n"
      "}\n"
      "func main() -> int { return Box(9).value() * 4 + 6; }\n") == 42);
}

TEST_CASE("Integration: variadic pack methods",
          "[integration][generics][pack][method]") {
  REQUIRE(compileAndRun(
      "func first3(int a, int b, int c) -> int { return a * 100 + b * 10 + c; }\n"
      "func sum3(int a, int b, int c) -> int { return a + b + c; }\n"
      "struct S {\n"
      "    int total;\n"
      "    func add(int b, int... xs) -> int {\n"
      "        total += (b + ... + xs);\n"
      "        return total;\n"
      "    }\n"
      "    func forward(int... xs) -> int { return first3(xs...); }\n"
      "    func callSum(int... xs) -> int { return sum3(xs...); }\n"
      "}\n"
      "class C {\n"
      "    int total;\n"
      "    C() { total = 0; }\n"
      "    func add(int... xs) { total += (... + xs); }\n"
      "    func addInit(int b, int... xs) { total += (b + ... + xs); }\n"
      "    func sum() -> int { return total; }\n"
      "    func empty(int b, int... xs) -> int { return (b + ... + xs); }\n"
      "}\n"
      "func main() -> int {\n"
      "    S s = S(0);\n"
      "    if (s.add(5, 1, 2) != 8) { return 1; }\n"
      "    if (s.add(3) != 11) { return 2; }\n"
      "    if (s.forward(2, 4, 6) != 246) { return 3; }\n"
      "    if (s.callSum(10, 20, 30) != 60) { return 4; }\n"
      "    C c = C();\n"
      "    c.add(1, 2, 3);\n"
      "    c.addInit(10, 4, 5);\n"
      "    if (c.sum() != 25) { return 5; }\n"
      "    if (c.empty(7) != 7) { return 6; }\n"
      "    C[] cs = new C[2];\n"
      "    cs[1].add(40, 2);\n"
      "    if (cs[1].sum() != 42) { return 7; }\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: variadic pack compile-time index and count",
          "[integration][generics][pack][index]") {
  REQUIRE(compileAndRun(
      "struct P {\n"
      "    int x;\n"
      "    func getX() -> int { return x; }\n"
      "}\n"
      "struct S {\n"
      "    int total;\n"
      "    func sum(int... xs) -> int {\n"
      "        return xs.count * 10 + xs[0] + xs[xs.count - 1];\n"
      "    }\n"
      "}\n"
      "func sum_ends(int... xs) -> int {\n"
      "    return xs.count * 100 + xs[0] * 10 + xs[xs.count - 1];\n"
      "}\n"
      "func bump_first(int... xs) -> int {\n"
      "    xs[0] = xs[0] + 5;\n"
      "    return xs[0];\n"
      "}\n"
      "func pick(P... ps) -> int {\n"
      "    return ps[0].getX() * 10 + ps[ps.count - 1].x;\n"
      "}\n"
      "func bump_field(P... ps) -> int {\n"
      "    ps[0].x = 9;\n"
      "    return ps[0].x;\n"
      "}\n"
      "func empty_count(int... xs) -> int { return xs.count; }\n"
      "func count_if_two(int... xs) -> int {\n"
      "    comptime if (xs.count == 2) { return 42; }\n"
      "    return 1;\n"
      "}\n"
      "func first<T...>(T... xs) -> T { return xs[0]; }\n"
      "func last<T...>(T... xs) -> T { return xs[xs.count - 1]; }\n"
      "func main() -> int {\n"
      "    if (sum_ends(1, 2, 3) != 313) { return 1; }\n"
      "    if (sum_ends(7) != 177) { return 2; }\n"
      "    if (bump_first(3, 4) != 8) { return 3; }\n"
      "    if (pick(P(4), P(6)) != 46) { return 4; }\n"
      "    if (bump_field(P(1), P(2)) != 9) { return 5; }\n"
      "    if (empty_count() != 0) { return 6; }\n"
      "    if (count_if_two(9, 8) != 42) { return 7; }\n"
      "    if (first(7, 8) != 7) { return 8; }\n"
      "    if (last(7, 8, 9) != 9) { return 9; }\n"
      "    if (first(3.5, 1.5) != 3.5) { return 10; }\n"
      "    S s = S(0);\n"
      "    if (s.sum(1, 2) != 23) { return 11; }\n"
      "    if (s.sum(5) != 20) { return 12; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 越界、非常量下标以及不支持的 pack 成员都在语义阶段报错。
  REQUIRE(compileAndRun(
      "func f(int... xs) -> int { return xs[2]; }\n"
      "func main() -> int { return f(1, 2); }\n") == -2);
  REQUIRE(compileAndRun(
      "func f(int... xs) -> int {\n"
      "    int i = 0;\n"
      "    return xs[i];\n"
      "}\n"
      "func main() -> int { return f(1, 2); }\n") == -2);
  REQUIRE(compileAndRun(
      "func f(int... xs) -> int { return xs.map; }\n"
      "func main() -> int { return f(1, 2); }\n") == -2);
}

TEST_CASE("Integration: variadic pack as tuple value",
          "[integration][generics][pack][tuple]") {
  REQUIRE(compileAndRun(
      "func make_pair(int... xs) -> (int, int) { return xs; }\n"
      "func make_triple(int... xs) -> (int, int, int) { return xs; }\n"
      "func single_value(int... xs) -> int { return xs; }\n"
      "func consume_pair((int, int) p) -> int {\n"
      "    var (a, b) = p;\n"
      "    return a * 10 + b;\n"
      "}\n"
      "func forward_pair(int... xs) -> int { return consume_pair(xs); }\n"
      "func local_pair(int... xs) -> int {\n"
      "    var t = xs;\n"
      "    var (a, b) = t;\n"
      "    return a * 10 + b;\n"
      "}\n"
      "func main() -> int {\n"
      "    if (consume_pair(make_pair(1, 2)) != 12) { return 1; }\n"
      "    if (forward_pair(3, 4) != 34) { return 2; }\n"
      "    if (local_pair(5, 6) != 56) { return 3; }\n"
      "    var (a, b, c) = make_triple(7, 8, 9);\n"
      "    if (a * 100 + b * 10 + c != 789) { return 4; }\n"
      "    if (single_value(42) != 42) { return 5; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // 空 pack 不能直接作为值。
  REQUIRE(compileAndRun(
      "func bad(int... xs) -> int { return xs; }\n"
      "func main() -> int { return bad(); }\n") == -2);
}

TEST_CASE("Integration: variadic pack map and reduce",
          "[integration][generics][pack][map][reduce]") {
  REQUIRE(compileAndRun(
      "func sum(int... xs) -> int {\n"
      "    return xs.reduce((a, b) => a + b);\n"
      "}\n"
      "func sum_init(int... xs) -> int {\n"
      "    return xs.reduce(100, (a, b) => a + b);\n"
      "}\n"
      "func doubled_sum(int... xs) -> int {\n"
      "    return xs.map(x => x * 2).reduce((a, b) => a + b);\n"
      "}\n"
      "func chained(int... xs) -> int {\n"
      "    return xs.map(x => x + 1).map(y => y * y).reduce((a, b) => a + b);\n"
      "}\n"
      "func block_reduce(int... xs) -> int {\n"
      "    return xs.reduce((a, b) => { return a + b; });\n"
      "}\n"
      "func mapped_triple(int... xs) -> (int, int, int) {\n"
      "    return xs.map(x => x * x);\n"
      "}\n"
      "func single_map(int... xs) -> int {\n"
      "    return xs.map(x => x + 5);\n"
      "}\n"
      "func main() -> int {\n"
      "    if (sum(1, 2, 3, 4) != 10) { return 1; }\n"
      "    if (sum(7) != 7) { return 2; }\n"
      "    if (sum_init() != 100) { return 3; }\n"
      "    if (sum_init(1, 2) != 103) { return 4; }\n"
      "    if (doubled_sum(1, 2, 3) != 12) { return 5; }\n"
      "    if (chained(1, 2, 3) != 29) { return 6; }\n"
      "    if (block_reduce(4, 5, 6) != 15) { return 7; }\n"
      "    if (single_map(7) != 12) { return 8; }\n"
      "    var (a, b, c) = mapped_triple(2, 3, 4);\n"
      "    if (a * 100 + b * 10 + c != 506) { return 9; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // lambda 参数个数、空 pack map 以及无初始化值的空 pack reduce 均报语义错误。
  REQUIRE(compileAndRun(
      "func bad(int... xs) -> int {\n"
      "    return xs.map((a, b) => a + b);\n"
      "}\n"
      "func main() -> int { return bad(1, 2); }\n") == -2);
  REQUIRE(compileAndRun(
      "func bad(int... xs) -> int {\n"
      "    return xs.reduce(x => x);\n"
      "}\n"
      "func main() -> int { return bad(1, 2); }\n") == -2);
  REQUIRE(compileAndRun(
      "func bad(int... xs) -> int {\n"
      "    return xs.map(x => x + 1);\n"
      "}\n"
      "func main() -> int { return bad(); }\n") == -2);
  REQUIRE(compileAndRun(
      "func bad(int... xs) -> int {\n"
      "    return xs.reduce((a, b) => a + b);\n"
      "}\n"
      "func main() -> int { return bad(); }\n") == -2);
  REQUIRE(compileAndRun(
      "func bad(int... xs) -> int {\n"
      "    return xs.map(1);\n"
      "}\n"
      "func main() -> int { return bad(1, 2); }\n") == -2);
}

TEST_CASE("Integration: variadic pack inline lambda captures",
          "[integration][generics][pack][lambda][capture]") {
  REQUIRE(compileAndRun(
      "func sum_offset(int... xs) -> int {\n"
      "    int offset = 10;\n"
      "    return xs.map([offset] (x) => x + offset).reduce((a, b) => a + b);\n"
      "}\n"
      "func sum_offset_ref(int... xs) -> int {\n"
      "    int offset = 20;\n"
      "    return xs.map([&offset] x => x + offset).reduce((a, b) => a + b);\n"
      "}\n"
      "func reduce_bonus(int... xs) -> int {\n"
      "    int bonus = 2;\n"
      "    return xs.reduce([bonus] (a, b) => a + b + bonus);\n"
      "}\n"
      "func main() -> int {\n"
      "    if (sum_offset(1, 2, 3) != 36) { return 1; }\n"
      "    if (sum_offset_ref(1, 2) != 43) { return 2; }\n"
      "    if (reduce_bonus(1, 2) != 5) { return 3; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // pack 内联 lambda 不支持移动捕获语义。
  REQUIRE(compileAndRun(
      "func bad(int... xs) -> int {\n"
      "    int offset = 1;\n"
      "    return xs.map([=offset] (x) => x + offset).reduce((a, b) => a + b);\n"
      "}\n"
      "func main() -> int { return bad(1, 2); }\n") == -2);
}

TEST_CASE("Integration: non-capturing lambdas and function pointers",
          "[integration][lambda][function-pointer]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var add = [](int a, int b) => a + b;\n"
      "    return add(20, 22);\n"
      "}\n") == 42);

  // 块体 lambda 的控制流返回 + 外层局部变量在 lambda codegen 后仍然有效。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int seed = 40;\n"
      "    var f = [](int a) { if (a > 0) { return a + 2; } return 0; };\n"
      "    var r = f(seed);\n"
      "    return r + seed - 40;\n"
      "}\n") == 42);

  // void lambda 体含局部变量，调用后外层继续执行。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int outv = 0;\n"
      "    var noop = [](int v) { int tmp = v + 1; };\n"
      "    noop(10);\n"
      "    outv = 42;\n"
      "    return outv;\n"
      "}\n") == 42);

  // lambda 作为高阶函数的函数指针实参。
  REQUIRE(compileAndRun(
      "func apply(func(int) -> int f, int x) -> int { return f(x); }\n"
      "func main() -> int {\n"
      "    var inc = [](int v) { return v + 1; };\n"
      "    return apply(inc, 41);\n"
      "}\n") == 42);

  // 具名函数取地址与显式函数指针类型变量。
  REQUIRE(compileAndRun(
      "func add(int a, int b) -> int { return a + b; }\n"
      "func main() -> int {\n"
      "    func(int, int) -> int op = ^add;\n"
      "    var op2 = ^add;\n"
      "    return op(20, 21) + op2(1, 1) - 1;\n"
      "}\n") == 42);

  // 参数类型缺失和函数指针实参个数错误均被语义拒绝。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var f = [](a) => a + 1;\n"
      "    return f(1);\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var f = [](int a, int b) => a + b;\n"
      "    return f(1);\n"
      "}\n") == -2);
}

TEST_CASE("Integration: function pointers and lambdas returning aggregates",
          "[integration][lambda][function-pointer]") {
  REQUIRE(compileAndRun(
      "struct Pair { int a; int b; }\n"
      "func make_pair(int x) -> Pair { return Pair(x, 2); }\n"
      "func apply(func(int) -> Pair f, int x) -> int {\n"
      "    Pair p = f(x);\n"
      "    return p.a + p.b;\n"
      "}\n"
      "func main() -> int {\n"
      "    var named = ^make_pair;\n"
      "    Pair p = named(40);\n"
      "    if (p.a + p.b != 42) { return 1; }\n"
      "    var lam = [](int x) => Pair(x, 2);\n"
      "    Pair q = lam(40);\n"
      "    if (q.a + q.b != 42) { return 2; }\n"
      "    int k = 2;\n"
      "    var cap = [k](int x) => Pair(x, k);\n"
      "    if (apply(cap, 40) != 42) { return 3; }\n"
      "    if (apply(named, 40) != 42) { return 4; }\n"
      "    return 42;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "class Box {\n"
      "    public int v;\n"
      "    public Box(int x) { v = x; }\n"
      "}\n"
      "func make_box(int x) -> Box { return Box(x); }\n"
      "func main() -> int {\n"
      "    func(int) -> Box f = ^make_box;\n"
      "    Box b = f(42);\n"
      "    var l = [](int x) => Box(x);\n"
      "    Box c = l(42);\n"
      "    return b.v + c.v - 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: capturing runtime lambdas",
          "[integration][lambda][capture]") {
  // [x] 按值快照：创建后修改外层变量不影响 lambda 内的副本。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int x = 41;\n"
      "    var f = [x](int y) => x + y;\n"
      "    x = 0;\n"
      "    return f(1);\n"
      "}\n") == 42);

  // [&x] 按引用捕获：lambda 内修改直接作用到外层变量。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int x = 40;\n"
      "    var f = [&x](int y) { x = x + 1; return x + y; };\n"
      "    int r = f(0);\n"
      "    return r + x - 40;\n"
      "}\n") == 42);

  // 按值捕获环境堆分配，lambda 作为返回值逃逸后仍可调用。
  REQUIRE(compileAndRun(
      "func make_adder(int x) -> func(int) -> int {\n"
      "    var f = [x](int y) => x + y;\n"
      "    return f;\n"
      "}\n"
      "func main() -> int {\n"
      "    var add = make_adder(40);\n"
      "    return add(2);\n"
      "}\n") == 42);

  // 多捕获 + 作为高阶函数实参传递闭包。
  REQUIRE(compileAndRun(
      "func apply(func(int) -> int f, int x) -> int { return f(x); }\n"
      "func main() -> int {\n"
      "    int a = 40;\n"
      "    int b = 1;\n"
      "    var f = [a, b](int y) => a + y + b;\n"
      "    a = 0;\n"
      "    return apply(f, 1);\n"
      "}\n") == 42);

  // [=x] 移动捕获：源变量进入 moved 状态，闭包内可修改自己的副本并可逃逸。
  REQUIRE(compileAndRun(
      "func make_mover(int x) -> func(int) -> int {\n"
      "    var f = [=x](int y) { x = x + y; return x; };\n"
      "    return f;\n"
      "}\n"
      "func main() -> int {\n"
      "    var g = make_mover(37);\n"
      "    return g(5) + 0;\n"
      "}\n") == 42);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int x = 40;\n"
      "    var f = [=x](int y) => x + y;\n"
      "    return x;\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    let x = 40;\n"
      "    var f = [=x](int y) => x + y;\n"
      "    return f(2);\n"
      "}\n") == -2);
  REQUIRE(compileAndRun(
      "class Res {\n"
      "    public int v;\n"
      "    public Res(int x) { v = x; }\n"
      "    public ~Res() {}\n"
      "}\n"
      "func main() -> int {\n"
      "    Res r = Res(1);\n"
      "    var f = [=r](int y) => y;\n"
      "    return f(2);\n"
      "}\n") == -2);
  // 捕获非变量仍被语义拒绝。
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    var f = [nope](int y) => y;\n"
      "    return f(2);\n"
      "}\n") == -2);
}

TEST_CASE("Integration: variadic pack fold and expansion",
          "[integration][generics][fold][expansion]") {
  REQUIRE(compileAndRun(
      "func sum_ints(int... nums) -> int {\n"
      "    return (... + nums);\n"
      "}\n"
      "func sub_left(int... nums) -> int {\n"
      "    return (... - nums);\n"
      "}\n"
      "func sub_right(int... nums) -> int {\n"
      "    return (nums - ...);\n"
      "}\n"
      "func all_true(bool... flags) -> bool {\n"
      "    return (flags && ...);\n"
      "}\n"
      "func weighted(int a, int... nums) -> int {\n"
      "    return a + (... + nums);\n"
      "}\n"
      "func count(int... xs) -> int {\n"
      "    return 7;\n"
      "}\n"
      "func call_three(int a, int b, int c) -> int {\n"
      "    return a * 100 + b * 10 + c;\n"
      "}\n"
      "func forward(int... xs) -> int {\n"
      "    return call_three(xs...);\n"
      "}\n"
      "func sum_generic<T...>(T... values) -> T {\n"
      "    return (values + ...);\n"
      "}\n"
      "func main() -> int {\n"
      "    if (sum_ints(1, 2, 3) != 6) { return 1; }\n"
      "    if (sum_ints(10) != 10) { return 2; }\n"
      "    if (sub_left(10, 3, 2) != 5) { return 3; }\n"
      "    if (sub_right(10, 3, 2) != 9) { return 4; }\n"
      "    if (!all_true(true, true, true)) { return 5; }\n"
      "    if (all_true(true, false, true)) { return 6; }\n"
      "    if (weighted(10, 1, 2, 3) != 16) { return 7; }\n"
      "    if (weighted(5, 8) != 13) { return 8; }\n"
      "    if (count() != 7) { return 9; }\n"
      "    if (count(1, 2, 3) != 7) { return 10; }\n"
      "    if (forward(4, 2, 7) != 427) { return 11; }\n"
      "    if (sum_generic(1, 2, 3, 4) != 10) { return 12; }\n"
      "    double d = sum_generic(1.5, 2.25);\n"
      "    if (d < 3.74 || d > 3.76) { return 13; }\n"
      "    return 42;\n"
      "}\n") == 42);

  // pack 不能脱离开折叠或实参展开直接作为值使用。
  REQUIRE(compileAndRun(
      "func bad(int... xs) -> int { return xs; }\n"
      "func main() -> int { return bad(1, 2); }\n") == -2);
  REQUIRE(compileAndRun(
      "func bad(int... xs) -> int {\n"
      "    int y = xs...;\n"
      "    return y;\n"
      "}\n"
      "func main() -> int { return bad(1, 2); }\n") == -2);
  // 同质类型 pack 推导要求所有实参类型一致。
  REQUIRE(compileAndRun(
      "func sum_generic<T...>(T... values) -> T {\n"
      "    return (values + ...);\n"
      "}\n"
      "func main() -> int {\n"
      "    double d = sum_generic(1, 2.0);\n"
      "    return 0;\n"
      "}\n") == -2);
}

TEST_CASE("Integration: comptime for over variadic pack",
          "[integration][generics][pack][comptime]") {
  REQUIRE(compileAndRun(
      "func sum_pack(int... xs) -> int {\n"
      "    int sum = 0;\n"
      "    comptime for (var x : xs) {\n"
      "        sum += x;\n"
      "    }\n"
      "    return sum;\n"
      "}\n"
      "func weighted_pack(int... xs) -> int {\n"
      "    int sum = 0;\n"
      "    comptime foreach (var idx, var x : xs) {\n"
      "        sum += idx * 100 + x;\n"
      "    }\n"
      "    return sum;\n"
      "}\n"
      "func filtered_pack(int... xs) -> int {\n"
      "    int sum = 0;\n"
      "    comptime for (var x : xs) {\n"
      "        if (x == 2) { continue; }\n"
      "        if (x == 4) { break; }\n"
      "        sum += x;\n"
      "    }\n"
      "    return sum;\n"
      "}\n"
      "func nested_pack(int... xs) -> int {\n"
      "    int sum = 0;\n"
      "    comptime for (var x : xs) {\n"
      "        comptime for (var y : xs) {\n"
      "            sum += x * 10 + y;\n"
      "        }\n"
      "    }\n"
      "    return sum;\n"
      "}\n"
      "func empty_pack(int... xs) -> int {\n"
      "    int sum = 0;\n"
      "    comptime for (var x : xs) { sum += x; }\n"
      "    return sum;\n"
      "}\n"
      "func main() -> int {\n"
      "    if (sum_pack(1, 2, 3) != 6) { return 1; }\n"
      "    if (weighted_pack(7, 8) != 115) { return 2; }\n"
      "    if (filtered_pack(1, 2, 3, 4, 5) != 4) { return 3; }\n"
      "    if (nested_pack(1, 2, 3) != 198) { return 4; }\n"
      "    if (empty_pack() != 0) { return 5; }\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: as checked class downcast",
          "[integration][cast][class]") {
  REQUIRE(compileAndRun(
      "class Animal {\n"
      "    public int x;\n"
      "    public Animal() { x = 1; }\n"
      "    public virtual func speak() -> int { return 1; }\n"
      "}\n"
      "class Dog : Animal {\n"
      "    public Dog() : base() {}\n"
      "    public override func speak() -> int { return 2; }\n"
      "}\n"
      "class Cow : Animal {\n"
      "    public Cow() : base() {}\n"
      "    public override func speak() -> int { return 3; }\n"
      "}\n"
      "class Cat : Animal {\n"
      "    public Cat() : base() {}\n"
      "    public override func speak() -> int { return 4; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Animal^ a = new Dog();\n"
      "    Dog^ d = a as Dog;\n"
      "    if (d == null) { return 1; }\n"
      "    if (d->speak() != 2) { return 2; }\n"
      "    Animal^ c = new Cow();\n"
      "    Dog^ bad = c as Dog;\n"
      "    if (bad != null) { return 3; }\n"
      "    Animal^ other = new Cat();\n"
      "    if ((other as Cat) == null) { return 4; }\n"
      "    if ((other as Dog) != null) { return 5; }\n"
      "    Animal^ n = null;\n"
      "    Dog^ nd = n as Dog;\n"
      "    if (nd != null) { return 6; }\n"
      "    Dog^ dog = new Dog();\n"
      "    Animal^ up = dog as Animal;\n"
      "    if (up == null) { return 7; }\n"
      "    if ((up as Dog) == null) { return 8; }\n"
      "    if (up as Cow != null) { return 9; }\n"
      "    Animal^ up2 = dog as Animal^;\n"
      "    if (up2 == null) { return 10; }\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: as checked interface downcast and fat value",
          "[integration][cast][interface]") {
  REQUIRE(compileAndRun(
      "interface Drawable { func draw() -> int; }\n"
      "class Circle : Drawable {\n"
      "    public func draw() -> int { return 42; }\n"
      "}\n"
      "class Square : Drawable {\n"
      "    public func draw() -> int { return 7; }\n"
      "}\n"
      "func main() -> int {\n"
      "    Drawable^ d = new Circle();\n"
      "    Circle^ c = d as Circle;\n"
      "    if (c == null) { return 1; }\n"
      "    if (c->draw() != 42) { return 2; }\n"
      "    Drawable^ s = new Square();\n"
      "    if ((s as Circle) != null) { return 3; }\n"
      "    Drawable^ dn = d as Drawable^;\n"
      "    if (dn == null) { return 4; }\n"
      "    Drawable fat = new Circle() as Drawable;\n"
      "    Circle^ c2 = fat as Circle;\n"
      "    if (c2 == null) { return 5; }\n"
      "    if (c2->draw() != 42) { return 6; }\n"
      "    Drawable^ fatPtr = fat as Drawable^;\n"
      "    if (fatPtr == null) { return 7; }\n"
      "    if (fatPtr->draw() != 42) { return 8; }\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: as literalview to byte slice and pointer",
          "[integration][cast][literalview]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    byte![] s = \"hello\" as byte![];\n"
      "    if (s.len != 5) { return 1; }\n"
      "    if (s[0] != 'h') { return 2; }\n"
      "    byte!^ p = \"world\" as byte!^;\n"
      "    if (p == null) { return 3; }\n"
      "    return 42;\n"
      "}\n") == 42);
}

TEST_CASE("Integration: as cast precedence and errors",
          "[integration][cast][semantic]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int x = 5;\n"
      "    if (x as int < 10) { return 42; }\n"
      "    return 0;\n"
      "}\n") == 42);

  REQUIRE(compileAndRun(
      "class A { public A() {} }\n"
      "class B : A { public B() : base() {} }\n"
      "func main() -> int {\n"
      "    A^ a = new B();\n"
      "    B^ b = a as B;\n"
      "    return 0;\n"
      "}\n") == -2);

  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int[2] arr = [1, 2];\n"
      "    string s = arr as string;\n"
      "    return 0;\n"
      "}\n") == -2);
}

TEST_CASE("Integration: as numeric scalar conversions",
          "[integration][cast][numeric]") {
  REQUIRE(compileAndRun(
      "func main() -> int {\n"
      "    int i = -7;\n"
      "    long l = i as long;\n"
      "    if (l != -7) { return 1; }\n"
      "    int back = l as int;\n"
      "    if (back != -7) { return 2; }\n"
      "    int u = 300;\n"
      "    byte b = u as byte;\n"
      "    if ((b as int) != 44) { return 3; }\n"
      "    double d = i as double;\n"
      "    if (d != -7.0) { return 4; }\n"
      "    int di = d as int;\n"
      "    if (di != -7) { return 5; }\n"
      "    double dd = 3.9;\n"
      "    int t = dd as int;\n"
      "    if (t != 3) { return 6; }\n"
      "    bool bb = i as bool;\n"
      "    if (!bb) { return 7; }\n"
      "    int fromBool = bb as int;\n"
      "    if (fromBool != 1) { return 8; }\n"
      "    bool zb = 0 as bool;\n"
      "    if (zb) { return 9; }\n"
      "    char ch = 'A';\n"
      "    int code = ch as int;\n"
      "    if (code != 65) { return 10; }\n"
      "    char backCh = code as char;\n"
      "    if (backCh != 'A') { return 11; }\n"
      "    int big = 5;\n"
      "    float f = big as float;\n"
      "    if (f != 5.0) { return 12; }\n"
      "    return 42;\n"
      "}\n") == 42);
}
