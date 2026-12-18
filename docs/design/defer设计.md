# Defer 关键字与资源清理设计文档

## 1. 核心概念

`defer` 是 C^ 语言中用于**确保代码块在作用域结束时执行**的关键字。它提供了一种轻量级的、非侵入式的资源管理机制，作为 RAII（资源获取即初始化）模式的有力补充。

设计灵感来源于 Go 语言的 `defer` 和 C++ 的 `ScopeGuard` 模式，但在语义上进行了更严格的界定，以适应 C^ 的高性能系统编程需求。

> **实现现状**：codegen 已改为共享清理块（作用域树）：每个函数只生成一条 `ret.cleanup → ret.exit` 清理链，所有 `return` 与函数体正常落出都汇入同一组块；每层循环的 `break`/`continue` 各共用一个清理块，块内容在循环体生成完后一次补齐。清理项由运行时 flag 保护，因此共享块与"在出口处按 LIFO 展开"语义等价，但清理代码从 O(出口×defer) 降为 O(循环数+1)。块级作用域、return、throw、break、continue、goto 跳出块均已支持，嵌套 defer 在 deferred block 结束时递归 LIFO 执行。
> 语义约束按 C26 defer TS（ISO/DIS TS 25755）对齐：defer 体内禁止逃出 deferred block 的 `return/break/continue/goto/throw`，但允许内部循环自己的 `break/continue` 和内部 try 捕获的 `throw`；`goto` 禁止跳入 defer 语句体或其作用域。if/循环/match 分支的不带花括号子语句已按独立块处理；goto 清理按活跃作用域栈的最近公共祖先计算，同一块内回跳到 defer/带析构的变量声明之前时，按词法位置区间识别被离开的 defer 和析构项，并在 goto 点立即清理（C26 时机）。函数体为块语句且正常落出时，由函数收尾的共享清理链统一负责，块本身不再重复展开一份 cleanup。共享清理块/作用域树重构已完成：`return` 统一到 `ret.cleanup`（执行全部清理项）→ `ret.exit`（`load` 返回槽后 `ret`），`break`/`continue` 统一到每层循环的 `loop.break.cleanup`/`loop.continue.cleanup`；defer 体在函数末尾才生成，因此注册 defer 时会快照当时的名词绑定（`deferBindings_`），避免同名变量被后续声明遮蔽后解析到错误的内存。`throw` 与 `goto` 仍按需内联展开（出口稀疏，共享收益有限）。详见《实现现状与语法速查》。

## 2. 设计规范

### 2.1 语法定义

`defer` 后面可以接单条语句或复合语句块。

```ebnf
defer_statement ::= 'defer' statement
                  | 'defer' compound_statement
```

示例：

```cpp
func process() {
    FILE^ f = fopen("data.txt", "r");
    if (f == null) return;
    
    // 注册清理操作：无论函数如何退出（return 或 throw），都会执行 fclose
    defer fclose(f);
    
    // 也可以是代码块
    defer {
        print("Exiting process scope");
    }
    
    // 业务逻辑...
}
```

### 2.2 作用域绑定 (Block Scoping)

与 Go 语言不同（Go 的 `defer` 是函数级作用域），**C^ 的 `defer` 是块级作用域 (Block Scope)**。这意味着 `defer` 语句会在**包含它的最近一层花括号 `}` 结束前**执行。

**设计理由**：
*   **确定性**：资源释放的时机更加精确，避免在长函数中持有资源过久。
*   **一致性**：与 C++ 的析构函数行为保持一致（离开作用域即销毁）。

```cpp
func scope_test() {
    {
        defer print("Inner scope exit");
        print("Inside inner");
    } // 这里打印 "Inner scope exit"
    
    print("Outside inner");
}
```

### 2.3 执行顺序 (LIFO)

当同一作用域内有多个 `defer` 语句时，它们按照**后进先出 (LIFO)** 的顺序执行。这对于处理有依赖关系的资源（如嵌套锁）非常关键。

```cpp
func order_test() {
    defer print("First defer");
    defer print("Second defer");
    
    print("Main body");
}
// 输出顺序：
// 1. Main body
// 2. Second defer
// 3. First defer
```

### 2.4 变量捕获 (Capture by Reference)

`defer` 代码块中的变量捕获采用**引用语义**。它直接访问当前上下文中的局部变量，而不是在注册 `defer` 时进行拷贝。

```cpp
func capture_test() {
    int x = 10;
    
    defer {
        print(x); // 打印的是 defer 执行时的值
    }
    
    x = 20;
} 
// 输出: 20
```

实现上是把**名字绑定到 alloca 指针**，清理时再从这块内存 `load`，
所以读到的一定是清理时刻的最新值（与 C26 TS 25755、Zig 的 `defer` 一致）。
注意和 Go 的区别：Go 的 `defer f(x)` 在注册点就把实参求值并拷贝，
所以两边踩的坑正好相反。

```cpp
func trap() {
    int fd = open("a");
    defer close(fd);
    fd = open("b");   // 引用语义：这里 leak a、close b
}
```

编译器还会在注册 `defer` 时快照一次"名字 → alloca"的映射（`deferBindings_`），
但那只是**绑定快照**，不是值快照：defer 体在函数末尾才生成，需要按注册点
的可见性解析名字，否则同名变量被后续声明遮蔽时会解析到错误的存储。
运行时读取的仍然是清理时刻的值。

对应地，块作用域进入/退出时必须恢复一次绑定表：块内 `int y = 99;` 不能把外层
`y` 的名字永久改指向块内那个（已失效的）alloca，否则块结束后 `y = y + 1;`
会写进死存储，外层变量被静默冻结。

## 3. 典型应用场景

### 3.1 遗留 C API 资源管理

在使用未封装 RAII 的 C 语言 API 时，`defer` 是防止内存泄漏的神器。

```cpp
func legacy_api_usage() {
    void^ ptr = malloc(1024);
    defer free(ptr); // 确保释放
    
    if (check_something()) {
        return; // 自动调用 free(ptr)
    }
    
    do_work(ptr);
}
```

### 3.2 事务回滚 (Transaction Rollback)

处理多步操作时，如果中途失败需要回滚之前的操作。

```cpp
func transfer_money(Account& from, Account& to, int amount) {
    from.lock();
    defer from.unlock(); // 确保解锁
    
    to.lock();
    defer to.unlock();   // 确保解锁
    
    if (from.balance < amount) {
        throw TransactionError("Insufficient funds");
        // 自动解锁 to，然后解锁 from
    }
    
    from.balance -= amount;
    to.balance += amount;
}
```

### 3.3 配对操作

对于 `open/close`, `lock/unlock`, `start/stop` 等成对出现的逻辑，`defer` 能让代码更加紧凑且不易出错。

```cpp
imgui.Begin("Window");
defer imgui.End(); // 保持 Begin 和 End 在视觉上靠近

if (imgui.Button("Click")) {
    // ...
}
```

## 4. 与 RAII 的对比与协作

C^ 是一门强 RAII 语言（支持析构函数），为什么还需要 `defer`？

| 特性 | RAII (析构函数) | Defer |
| :--- | :--- | :--- |
| **定义位置** | 类型定义中 (Class level) | 使用点 (Call site) |
| **主要用途** | 封装通用资源的生命周期 (如 `File`, `Socket`, `Lock`) | 处理一次性的、特定的清理逻辑 |
| **优势** | 自动化程度高，不易遗忘 | 灵活，无需定义新类即可实现清理 |
| **推荐场景** | 核心库、通用组件开发 | 业务逻辑、脚本式代码、调用 C API |

**最佳实践**：
*   对于通用的资源（如文件句柄），优先封装成 RAII 类。
*   对于临时的回调、日志记录或组合多个资源的复杂清理逻辑，使用 `defer`。

## 5. 异常安全性

`defer` 块中的代码**不应抛出异常**。如果 `defer` 是在栈展开（Stack Unwinding）过程中被调用的（即因为另一个异常而退出作用域），此时若 `defer` 内部再次抛出异常，将导致程序强制终止（类似 C++ 的 `std::terminate`）。

编译器会对 `defer` 块进行 `noexcept` 推导检查，并在可能抛出异常时发出警告。

## 6. 清理代码的生成策略

实现上清理只有**一份**，不存在"每个出口复制一遍 defer 体"的膨胀：

| 结构 | 共享块 | 说明 |
| :--- | :--- | :--- |
| 函数返回 | `ret.cleanup` / `ret.exit` | 所有 `return` 与函数落出都 `br` 到同一块，`ret` 只在 `ret.exit` 出现一次 |
| 循环 | `loop.break.cleanup` / `loop.continue.cleanup` | 惰性创建，块内容在循环体生成完后由 `materializeLoopCleanup` 一次补齐；`for` 的 `continue` 走 `forstep`（先跑 `update` 再回条件） |
| 异常（setjmp 后端） | 每层 try 一个清理点 | `longjmp` 回到 `_setjmp` 帧后按标记区间执行 |
| 异常（SEH 后端） | 每层 try 一个 landing pad + 函数级 catch-all 区域 | 见下节 |

`defer` 体到函数末尾才生成，因此注册时会快照当时的词法绑定（`deferBindings_`），
生成时以快照优先、当前绑定兜底，避免同名变量被后续声明遮蔽后解析到错误内存。
defer 体生成时会克隆原始 AST（`ast::cloneExprWithSubst` / `cloneStmtWithSubst`），
克隆必须保留语义分析填好的注解（`CallExpr::resolvedMangledName`、`MemberExpr`
的 `structName`/`memberIndex`/`resolvedGlobalName`/虚派发标志），否则代码生成
退回按 LLVM 实参类型兜底的 mangled 名（`byte!^` 参数变成 `@ptr`）而报
`Unknown function`，defer 体被静默清空。

## 7. 异常路径后端：setjmp 与 SEH

`--eh` 选择异常实现，默认 `auto`：Windows 原生产物自动选 `seh`，
`--run`（JIT）与非 Windows 构建选 `setjmp`。也可以显式指定
`--eh=setjmp` / `--eh=seh`，其他取值直接报错退出。

* `--eh=setjmp`（JIT 唯一可用）：`_setjmp` 帧 + 全局 handler 链 + `longjmp`。
  快，但 `longjmp` 是"跳转"而非"展开"，系统强制开启 CET 影子栈时会走
  `RtlUnwind` 并崩溃，且不会逐个栈帧调用清理。
* `--eh=seh`（仅 Windows x64 原生产物）：LLVM `invoke` + `landingpad` + Windows
  `__C_specific_handler` personality，由系统做真栈展开。JIT 无法注册
  `.pdata`，所以与 `--run` 互斥；非 Windows 构建也直接报错。

SEH 后端的形态：

1. try 区域内的可抛调用改成 `invoke ... unwind label %catch.lpad`；
   intrinsic 与带 `nounwind` 的调用不转换。
2. `catch.lpad` 是 catch-all：`catchswitch within none [label %catch.pad] unwind to caller`
   → `catchpad [ptr null]` → `catchret` 到 `catch.dispatch`。**真正的处理代码在
   `catchret` 之后的普通块里**，所以 defer/析构里的调用不需要 `"funclet"` bundle
   （这是选 SEH catch-all 而不是 C++ `__CxxFrameHandler3` 的原因）。
3. `catch.dispatch` 先用 `llvm.eh.exceptioncode` 判断是不是本语言异常
   （`RaiseException(0xE0000CA7, …)`）：不是就带着原异常码继续抛，是就执行
   try 块作用域的 defer/析构，再按既有类型标签/vtable 规则匹配 catch。
4. 含 defer 或栈对象析构的函数整体是一个 catch-all 区域：异常穿过时先
   `emitCombinedCleanup(0, 0, false)`（flag 已消费的 defer 不会重跑），
   再用原异常码 `RaiseException` 继续向外抛。已实测：从 handler funclet 里
   重新 `RaiseException` 不会被本帧二次捕获。
5. `throw` 只写异常全局 + `RaiseException` + `unreachable`，不在抛出点内联任何
   清理——清理交由最近区域的 dispatch 完成。
6. 异步展开（硬件 / 非本语言异常）：模块加 `!{i32 2, !"eh-asynch", i32 1}`。
   默认 SEH 状态表只覆盖 `invoke` 调用指令自身的 PC 区间，访问违例（空指针
   解引用 → 0xC0000005）这类在普通指令上触发的故障不会落进 landing pad；
   开 `eh-asynch` 后 LLVM 按基本块输出 IP→state 区间。为此函数入口用
   `invoke llvm.seh.try.begin()` 进入函数级清理状态（alloca 留在入口块），
   每层 try 在 try 体前 `invoke llvm.seh.try.begin()`、正常落出时
   `invoke llvm.seh.try.end()` 退回父状态；嵌套 try 的内层 `catchswitch`
   通过 `unwind` 目标挂到外层 landing pad，形成父子状态链。LLVM 18 的
   `CatchSwitchInst::setUnwindDest` 只对创建时带 unwind 目标的实例有效，
   `unwind to caller` 的必须重建同形状 `catchswitch` 并改 catchpad 的父引用。
   外部异常码仍不进 `catch (...)`（dispatch 见到非本语言码就带原码重抛），
   但各层 try defer / 函数级 defer / 析构会按展开顺序执行。
7. 返回清理与 defer 抛异常：共享清理链里每条 defer 先把注册计数减一再执行
   defer 体（`emitSingleDefer`）。defer 体抛异常后若异常被外层清理或调用者
   catch 接住、再次进入清理链，已执行的这条 defer 不会重跑（此前计数在体后
   才减，重入清理会重复执行同一条 defer 并最终变成未处理异常）。try 体内
   `return` 直接 `br ret.cleanup`，ret.cleanup 的异步状态取父级：返回清理阶段
   defer 抛出的异常不被本 try 捕获，而是向外传播（与 setjmp 后端先恢复 handler
   再清理一致；未捕获时终止码与普通未捕获 throw 相同，不是 double-run）。
   try 正常落出时 defer 在 `llvm.seh.try.end()` 之前执行，抛异常仍由本 try 的
   catch 捕获。另：try 体里无终止符的块必须在接线 `ret.cleanup` 之后再做
   `call → invoke` 转换，否则最后一块会被整块漏掉。
8. 析构清理与异常展开期间禁止二次异常：`emitSingleDestructor` 与 defer 一样
   先把析构标志清掉再调用析构（此前析构抛异常后标志仍为 true，SEH 会在返回
   清理里把析构再跑一次得 775，setjmp 第二次因 handler 已恢复变成 abort）。
   新增模块内全局 `c_hat_exception_unwinding`（i1）：`throw` 生成时先检查它，
   已为 true 就直接调用 `abort`（terminate，Windows 退出码 `0xC0000409`）；
   正常抛出在进入清理/RaiseException 前置 true，只有匹配到 catch 并进入
   catch 体时才复位为 false。因此异常展开期间 defer/析构再次抛异常在两后端都
   统一 terminate（此前 setjmp 会让新异常替换原异常并被同层 try 捕获，SEH
   则是未处理异常 `0xE0000CA7`）。该标志只区分“当前是否处于展开状态”，不区分
   清理项内部自捕获的 try：展开期间清理调用链上任何 `throw` 都会 terminate。
   正常路径（块退出、return、try 正常落出）的 defer/析构抛异常仍按普通异常
   传播：try 落出由本 try 捕获，return 清理向外传播。

一条硬性限制：`llvm::Function::getPersonalityFn()` 在函数没有 personality 时
只有 `assert` 保护，release 版 LLVM 会读不存在的 operand 槽直接崩溃，
必须先用 `hasPersonalityFn()` 判断。

验证：`tests/integration` 的 `Integration: native exe unwinds through SEH by
default` 用真实编译器进程（路径由 CMake 通过 `C_HAT_COMPILER_EXE` 注入）把
`seh_unwind` 的双层异常 + defer + 析构源码编译成原生 exe 再运行，要求默认
`--eh`、`--eh=seh`、`--eh=setjmp` 三者退出码都是 103；默认那次还带
`--dump-ir` 断言 IR 含 `__C_specific_handler`/`catchswitch` 且没有 `_setjmp`。
JIT 走不到 SEH 路径，所以只有在原生产物上跑才是真验证。

异步展开的用例：`Integration: SEH async unwinds hardware access violation`
（空指针 AV + defer 退出 41；多层 try / 函数级 defer 的执行顺序累计成退出码
2143；`--dump-ir` 断言含 `eh-asynch` 与 `llvm.seh.try.begin/end`）、
`Integration: SEH async keeps nested try/catch nesting`（嵌套 throw/catch
重抛得 2516）、`Integration: --eh model resolution matrix`（纯函数
`resolveEhModel` 单测非 Windows 构建显式 `--eh=seh` 报错、`auto` 回落
setjmp 等分支）、`Integration: defer throwing during return cleanup`（return
清理里 defer 抛异常只执行一次且由调用者 try 捕获得 75；try 正常落出时 defer
抛异常由本 try 捕获得 175；JIT 与原生 SEH 各跑一遍）、`Integration: destructor
throwing during cleanup`（块退出析构抛异常被本 try 捕获 75、return 清理析构
抛异常由调用者捕获 75，JIT/SEH/setjmp 一致；异常展开期间 defer 或析构再抛
异常两后端都 terminate 0xC0000409）。当前集成测试共 81 个用例 / 240 条断言
（含 `defer` 体克隆保留重载解析名 `resolvedMangledName`、`null` 字面量生成
空指针两个回归用例）。
