#pragma once

#include "../ast/AstNodes.h"
#include "../semantic/SemanticModel.h"
#include "../semantic/SymbolTable.h"
#include "LLVMIRGenerator.h"
#include "TypeLowering.h"
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Value.h>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace c_hat {
namespace llvm_codegen {

class LLVMCodeGenerator {
public:
  explicit LLVMCodeGenerator(const std::string &moduleName);
  void setSemanticModel(const c_hat::semantic::SemanticModel *model) { semanticModel_ = model; }
  // 异常实现模型：
  //   false（默认）setjmp/longjmp —— JIT 与原生都可用；
  //   true         Windows x64 SEH（invoke/landingpad + __C_specific_handler），
  //                依赖 PE 加载器注册 .pdata，仅原生 exe 可用。
  void setSehExceptionModel(bool enable) { sehExceptionModel_ = enable; }
  bool usesSehExceptionModel() const { return sehExceptionModel_; }
  ~LLVMCodeGenerator() = default;

  llvm::Module *getModule() { return generator_.getModule(); }
  llvm::IRBuilder<> *getBuilder() { return generator_.getBuilder(); }

  void generate(std::unique_ptr<ast::Program> program);

  bool verifyIR() { return generator_.verifyIR(); }
  void printIR() { generator_.printIR(); }
  bool writeIRToFile(const std::string &filename) {
    return generator_.writeIRToFile(filename);
  }

  // 生成目标文件
  bool emitObjectFile(const std::string &filename) {
    return generator_.emitObjectFile(filename);
  }

  // 生成汇编文件
  bool emitAssemblyFile(const std::string &filename) {
    return generator_.emitAssemblyFile(filename);
  }

  // JIT 执行
  bool hasJIT() const { return generator_.hasJIT(); }
  int runJIT(const std::string &entryPoint = "main") {
    return generator_.runJIT(entryPoint);
  }

  // 添加外部函数符号
  void addExternalSymbol(const std::string &name, void *address) {
    generator_.addExternalSymbol(name, address);
  }

  // 循环优化
  void optimizeLoops();
  bool isLoopInvariant(llvm::Instruction *inst, llvm::BasicBlock *loopHeader);

  // 函数内联优化
  void optimizeFunctionInlining();

private:
  LLVMIRGenerator generator_;
  TypeLowering typeLowering_;

  bool currentFunctionHasTry_ = false;
  llvm::GlobalVariable *currentJmpBuf_ = nullptr;
  llvm::StructType *jmpBufType_ = nullptr;
  std::vector<std::unique_ptr<ast::CatchStmt>> catchStmts_;

  LLVMIRGenerator &generator() { return generator_; }
  llvm::LLVMContext &context() { return *generator_.getContext(); }
  llvm::Module *module() { return generator_.getModule(); }
  llvm::IRBuilder<> *builder() { return generator_.getBuilder(); }

  llvm::Value *generateDeclaration(std::unique_ptr<ast::Declaration> decl);

  llvm::Value *generateVariableDecl(std::unique_ptr<ast::VariableDecl> varDecl);
  bool emitConstructorInto(ast::CallExpr *call, llvm::Value *dest,
                           llvm::Type *destType);
  llvm::Function *findCopyOrMoveCtor(const std::string &className, bool move);
  bool expressionMatchesClass(ast::Expression *expr,
                              const std::string &className);
  void disableDestructorFlagsForStorage(llvm::Value *storage);
  bool tryEmitCopyMoveInit(ast::Expression *initExpr, llvm::Value *dest,
                           const std::string &className);
  bool functionUsesSret(ast::FunctionDecl *funcDecl) const;
  llvm::Value *emitSretCall(llvm::Function *function,
                            const std::string &functionName,
                            std::vector<llvm::Value *> args,
                            llvm::Value *destination = nullptr);
  bool emitSretCallInto(ast::CallExpr *call, llvm::Value *destination,
                        llvm::Type *destinationType);
  llvm::Value *
  generateGlobalVariableDecl(std::unique_ptr<ast::VariableDecl> varDecl);
  llvm::Value *generateTupleDestructuringDecl(
      std::unique_ptr<ast::TupleDestructuringDecl> tupleDecl);
  llvm::Value *generateEnumDecl(std::unique_ptr<ast::EnumDecl> enumDecl);
  llvm::Value *
  generateFunctionDecl(std::unique_ptr<ast::FunctionDecl> funcDecl);
  void createFunctionPrototype(ast::FunctionDecl *funcDecl);
  llvm::Value *
  generateFunctionBody(std::unique_ptr<ast::FunctionDecl> funcDecl);
  llvm::Value *generateClassDecl(std::unique_ptr<ast::ClassDecl> classDecl);
  llvm::Value *generateStructDecl(std::unique_ptr<ast::StructDecl> structDecl);
  void generateDeferredMemberBodies();
  void finalizeVTables();
  void collectInterfaceInfo(ast::Program &program);
  int exceptionClassTag(const std::string &name) const;
  int exceptionPointerTag(const std::string &name) const;
  bool classIsSubclass(const std::string &derived,
                       const std::string &base) const;
  bool interfaceExtends(const std::string &derived,
                        const std::string &base) const;
  bool classHasInterface(const std::string &className,
                         const std::string &interfaceName) const;
  std::vector<int>
  exceptionTagsForCatch(const ast::CatchStmt &catchStmt) const;
  std::vector<std::string>
  exceptionClassNamesForCatch(const ast::CatchStmt &catchStmt) const;
  llvm::Value *
  generateClassMemberFunction(std::unique_ptr<ast::FunctionDecl> funcDecl,
                              const std::string &className, bool isConstructor,
                              bool isDestructor);
  llvm::Value *
  generateExtensionMemberFunction(std::unique_ptr<ast::FunctionDecl> funcDecl,
                                  const std::string &structName);
  llvm::Value *
  generateTypeAliasDecl(std::unique_ptr<ast::TypeAliasDecl> typeAliasDecl);
  llvm::Value *generateGetterDecl(std::unique_ptr<ast::GetterDecl> getterDecl);
  llvm::Value *generateGetterDecl(std::unique_ptr<ast::GetterDecl> getterDecl,
                                  const std::string &className);
  llvm::Value *generateSetterDecl(std::unique_ptr<ast::SetterDecl> setterDecl);
  llvm::Value *generateSetterDecl(std::unique_ptr<ast::SetterDecl> setterDecl,
                                  const std::string &className);
  llvm::Value *
  generateExtensionDecl(std::unique_ptr<ast::ExtensionDecl> extensionDecl);

  llvm::Value *generateExternDecl(std::unique_ptr<ast::ExternDecl> externDecl);

  llvm::Value *
  generateNamespaceDecl(std::unique_ptr<ast::NamespaceDecl> namespaceDecl);

  llvm::Value *generateStatement(std::unique_ptr<ast::Statement> stmt);
  llvm::Value *generateExprStmt(std::unique_ptr<ast::ExprStmt> exprStmt);
  llvm::Value *
  generateCompoundStmt(std::unique_ptr<ast::CompoundStmt> compoundStmt);
  llvm::Value *generateReturnStmt(std::unique_ptr<ast::ReturnStmt> returnStmt);
  // 生成按 LIFO 顺序执行 defer 的代码；consumeExpressions 为 true 时
  // 会移动原始 AST（仅函数正常结束时使用）。
  void emitDeferCleanup(bool consumeExpressions);
  void emitDeferCleanupFrom(size_t startIndex, bool consumeExpressions);
  void emitDestructorCleanup(bool consumeEntries);
  void emitDestructorCleanupFrom(size_t startIndex, bool consumeEntries);
  void emitSingleDefer(size_t index, bool consumeExpressions);
  // defer 体内部的嵌套 defer 是 deferred block 自己的局部清理项，
  // 不进入函数级 defer 列表，在所在块结束时按 LIFO 执行。
  struct LocalDeferEntry {
    std::unique_ptr<ast::Expression> expr;
    std::unique_ptr<ast::Statement> stmt;
    llvm::AllocaInst *flag = nullptr;
  };
  void emitLocalDeferCleanup(std::vector<LocalDeferEntry> &entries);
  void emitSingleDestructor(size_t index);
  void emitCombinedCleanup(size_t deferStart, size_t destructorStart,
                           bool consumeExpressions);

  // ---- 共享清理块 ----
  // 每个函数只生成一条 return 清理链：所有 return 与函数体正常落出都
  // 跳到同一组块，避免 O(出口 × 清理项) 的重复展开。
  void beginCleanupFunction(llvm::Function *function);
  llvm::BasicBlock *getReturnCleanupBlock();
  bool finishCleanupFunction(llvm::Function *function,
                             llvm::BasicBlock *fallthroughBB,
                             llvm::Value *prevHandlerToRestore,
                             const std::function<void()> &beforeRet = nullptr);
  // 把返回值写入返回槽并跳到共享清理链；值为空表示 void / sret 已写槽。
  void emitReturnThroughCleanup(llvm::Value *value, llvm::Type *returnType);
  // 循环出口共享清理块：break/continue 跳到这些块，块内容在循环体
  // 生成完之后一次性补齐。
  struct LoopCleanupFrame {
    llvm::BasicBlock *breakCleanup = nullptr;
    llvm::BasicBlock *continueCleanup = nullptr;
    llvm::BasicBlock *breakTarget = nullptr;
    llvm::BasicBlock *continueTarget = nullptr;
    size_t deferMarker = 0;
    size_t dtorMarker = 0;
  };
  void materializeLoopCleanup(llvm::Function *function,
                              LoopCleanupFrame &frame);
  // 恢复 return 处的全局异常 handler（离开 try/函数时调用）。
  void restoreExceptionHandlers();

  // ---- Windows SEH 后端（invoke/landingpad + __C_specific_handler）----
  llvm::Value *generateTryStmtSeh(std::unique_ptr<ast::TryStmt> tryStmt);
  void ensureSehPersonality(llvm::Function *function);
  llvm::FunctionCallee getRaiseExceptionFn();
  // 以 C^ 异常码抛出一个 SEH 异常；调用方负责终止块。
  // code 为空时用 kCHatExceptionCode，否则沿用传入的异常码（用于原样
  // 继续向外抛非本语言的异常）。
  void emitSehRaise(llvm::Value *code = nullptr);
  // 把区域内的普通 call 改成 invoke，异常边指向 lpad；返回是否改过。
  bool convertCallsToInvokes(llvm::ArrayRef<llvm::BasicBlock *> blocks,
                             llvm::BasicBlock *lpad);
  // 为一个 catch-all 区域生成 landing pad + catchret 分发块。
  llvm::BasicBlock *emitSehLandingPad(llvm::Function *function,
                                      const std::string &prefix,
                                      llvm::BasicBlock *&dispatchBB,
                                      llvm::Value *&padToken);
  // 整函数作为 catch-all 区域：异常穿过时执行清理后继续向外抛。
  bool emitSehFunctionCleanupRegion(llvm::Function *function);

  void maybeRegisterDestructor(ast::VariableDecl *varDecl,
                               llvm::Value *storage);
  void registerDestructorForType(llvm::Value *storage,
                                 const std::shared_ptr<types::Type> &type);
  void registerDestructorForClassName(llvm::Value *storage,
                                      const std::string &className);
  void registerDestructorForArray(llvm::Value *storage,
                                  const std::string &className,
                                  llvm::ArrayType *arrayType,
                                  size_t elementCount);
  void registerOutDestructors(llvm::Function *func,
                              const std::vector<std::string> &argNames);
  llvm::Value *generateIfStmt(std::unique_ptr<ast::IfStmt> ifStmt);
  llvm::Value *generateWhileStmt(std::unique_ptr<ast::WhileStmt> whileStmt);
  llvm::Value *generateDoWhileStmt(std::unique_ptr<ast::DoWhileStmt> doWhileStmt);
  llvm::Value *generateForStmt(std::unique_ptr<ast::ForStmt> forStmt);
  llvm::Value *generateForeachStmt(std::unique_ptr<ast::ForStmt> forStmt);
  llvm::Value *generateBreakStmt(std::unique_ptr<ast::BreakStmt> breakStmt);
  llvm::Value *
  generateContinueStmt(std::unique_ptr<ast::ContinueStmt> continueStmt);
  llvm::Value *
  generateMatchStmt(std::unique_ptr<ast::MatchStmt> matchStmt); // 异常处理
  llvm::Value *generateMatchExpr(std::unique_ptr<ast::MatchExpr> matchExpr);
  llvm::Value *generateMatchCommon(std::unique_ptr<ast::MatchStmt> matchStmt,
                                   llvm::Type *exprResultType);
  llvm::Value *generateTryStmt(std::unique_ptr<ast::TryStmt> tryStmt);
  // 统一生成 setjmp 调用（Windows x64 需显式传入隐藏的 Frame 参数）。
  llvm::CallInst *emitSetjmpCall(llvm::Value *jmpBuf,
                                 const llvm::Twine &name);
  llvm::Value *generateThrowStmt(std::unique_ptr<ast::ThrowStmt> throwStmt);
  void checkExceptionAfterCall();

  // 其他语句
  llvm::Value *generateDeferStmt(std::unique_ptr<ast::DeferStmt> deferStmt);

  // 协程相关
  llvm::Value *generateYieldStmt(std::unique_ptr<ast::YieldStmt> yieldStmt);
  llvm::Value *generateAwaitExpr(std::unique_ptr<ast::UnaryExpr> awaitExpr);

  // Goto 和 Label
  llvm::Value *generateGotoStmt(std::unique_ptr<ast::GotoStmt> gotoStmt);
  llvm::Value *generateLabelStmt(std::unique_ptr<ast::LabelStmt> labelStmt);
  llvm::Value *generateExpression(std::unique_ptr<ast::Expression> expr);
  // 克隆 AST 时保留根节点的 semantic 表达式类型，供 codegen 查询。
  std::unique_ptr<ast::Expression>
  cloneExpression(const ast::Expression *expr);
  void registerClonedExpressionTypes(const ast::Expression *original,
                                     const ast::Expression *clone);
  void registerClonedStatementTypes(const ast::Statement *original,
                                    const ast::Statement *clone);
  std::shared_ptr<types::Type>
  getExpressionSemanticType(const ast::Expression *expr) const;
  llvm::Value *getExpressionLValue(std::unique_ptr<ast::Expression> expr);
  llvm::Value *getReferencePointer(const std::string &name);
  llvm::Value *generateBinaryExpr(std::unique_ptr<ast::BinaryExpr> binaryExpr);
  llvm::Value *generateUnaryExpr(std::unique_ptr<ast::UnaryExpr> unaryExpr,
                                 bool isLValue = false);
  llvm::Value *generateCallExpr(std::unique_ptr<ast::CallExpr> callExpr);
  // 字符串插值内建调用 __c_hat_interp(...) 的代码生成。
  llvm::Value *
  generateInterpolationExpr(ast::CallExpr *callExpr);
  llvm::Value *
  generateHandlerInterpolationExpr(ast::CallExpr *callExpr);
  llvm::Value *coerceCallArgument(llvm::Value *arg, llvm::Type *paramType);
  std::vector<llvm::Value *>
  coerceCallArguments(llvm::Function *func, std::vector<llvm::Value *> args,
                      size_t argOffset = 0);
  llvm::Value *generateMemberExpr(std::unique_ptr<ast::MemberExpr> memberExpr);
  llvm::Value *
  generateSubscriptExpr(std::unique_ptr<ast::SubscriptExpr> subscriptExpr,
                        bool isLValue = false);
  llvm::Value *generateSelfExpr(std::unique_ptr<ast::SelfExpr> selfExpr);
  llvm::Value *generateBaseExpr(std::unique_ptr<ast::BaseExpr> baseExpr);
  llvm::Value *generateNewExpr(std::unique_ptr<ast::NewExpr> newExpr);
  llvm::Value *generateDeleteExpr(std::unique_ptr<ast::DeleteExpr> deleteExpr);
  llvm::Value *generateFoldExpr(std::unique_ptr<ast::FoldExpr> foldExpr);
  llvm::Value *
  generateExpansionExpr(std::unique_ptr<ast::ExpansionExpr> expansionExpr);
  llvm::Value *
  generateArrayInitExpr(std::unique_ptr<ast::ArrayInitExpr> arrayInitExpr);
  void emitRepeatArrayInitialization(llvm::ArrayType *arrayType,
                                     llvm::Value *arrayAlloca,
                                     ast::ArrayInitExpr *arrayInitExpr,
                                     size_t count);
  void emitArrayLiteralInitialization(llvm::ArrayType *arrayType,
                                      llvm::Value *arrayAlloca,
                                      ast::ArrayInitExpr *arrayInitExpr);
  llvm::Value *buildSliceLiteralValue(llvm::StructType *sliceType,
                                      llvm::Type *sliceElementType,
                                      ast::ArrayInitExpr *arrayInitExpr);
  llvm::Value *
  generateStructInitExpr(std::unique_ptr<ast::StructInitExpr> structInitExpr);
  llvm::Value *generateTupleExpr(std::unique_ptr<ast::TupleExpr> tupleExpr);
  llvm::Value *
  generateConditionalExpr(std::unique_ptr<ast::ConditionalExpr> condExpr);
  llvm::Value *
  generateTypeIsExpr(std::unique_ptr<ast::TypeIsExpr> typeIsExpr);
  llvm::Value *
  generateCastExpr(std::unique_ptr<ast::CastExpr> castExpr);
  llvm::Value *
  generateTypeofExpr(std::unique_ptr<ast::TypeofExpr> typeofExpr);
  llvm::Value *
  generateSizeofExpr(std::unique_ptr<ast::SizeofExpr> sizeofExpr);
  llvm::Value *
  generateMetaFieldAccessExpr(std::unique_ptr<ast::MetaFieldAccessExpr> metaFieldExpr);
  llvm::Value *
  generateBuiltinVarExpr(std::unique_ptr<ast::BuiltinVarExpr> builtinVarExpr);
  llvm::Value *generateLambdaExpr(std::unique_ptr<ast::LambdaExpr> lambdaExpr);
  // 为 ^named 生成统一闭包 ABI 的 thunk：忽略隐藏 env 参数并转发到目标函数。
  llvm::Function *getOrCreateFunctionPointerThunk(llvm::Function *target);
  // 运行期 RTTI 元数据查询辅助函数。
  llvm::Function *getOrCreateRttiStringEquals();
  llvm::GlobalVariable *getOrCreateRttiNameGlobal(const std::string &name);
  llvm::Value *emitRttiCountForView(llvm::Value *view, bool fields);
  llvm::Value *emitRttiStringAtForView(llvm::Value *view, int kind,
                                      llvm::Value *index);
  llvm::Value *emitRttiNameAtForView(llvm::Value *view, bool fields,
                                     llvm::Value *index);
  llvm::Value *emitRttiFieldTypeAtForView(llvm::Value *view,
                                          llvm::Value *index);
  llvm::Value *emitRttiFieldMetricAtForView(llvm::Value *view,
                                            bool wantSize,
                                            llvm::Value *index);
  llvm::Value *emitRttiMethodParamCountAtForView(llvm::Value *view,
                                                 llvm::Value *index);
  llvm::Value *emitRttiFindNameForView(llvm::Value *view, bool fields,
                                       llvm::Value *nameView);
  llvm::Value *normalizeRttiView(llvm::Value *view);
  llvm::Value *
  generateReflectionExpr(std::unique_ptr<ast::ReflectionExpr> reflectionExpr);
  llvm::Value *generateLiteral(std::unique_ptr<ast::Literal> literal);
  llvm::Value *generateIdentifier(std::unique_ptr<ast::Identifier> ident);

  llvm::Type *generateType(ast::Type *type);
  llvm::Value *generateTypeExpr(std::unique_ptr<ast::Type> type);

  // 类型辅助函数
  bool isSliceType(ast::Type *type);
  bool isArrayType(ast::Type *type);
  bool isPointerType(ast::Type *type);
  bool isReferenceType(ast::Type *type);
  bool isFunctionType(ast::Type *type);
  bool isClassType(ast::Type *type);
  bool isStructType(ast::Type *type);
  bool isEnumType(ast::Type *type);
  bool isTupleType(ast::Type *type);
  bool isGenericType(ast::Type *type);
  bool isReadonlyType(ast::Type *type);

  // 辅助函数
  // 在函数入口块创建 alloca。defer 的异常清理块可能从入口直接到达，
  // 因此 defer 可能引用的局部变量必须由入口块支配。
  llvm::AllocaInst *createEntryAlloca(llvm::Type *type,
                                      const std::string &name);
  llvm::Type *lowerSemanticType(
      const std::shared_ptr<c_hat::types::Type> &type);
  // 数组/切片辅助：同一种 LLVM 元素类型复用同一个切片结构体，
  // 并记录元素类型，避免从名字猜类型。
  llvm::StructType *getOrCreateSliceType(llvm::Type *elementType);
  llvm::StructType *
  getOrCreateInterfaceFatType(const std::string &interfaceName);
  llvm::Type *getSliceElementType(llvm::StructType *sliceType);
  bool isSliceStructType(llvm::Type *type);
  llvm::Type *getLiteralViewType();
  std::string getTypeName(ast::Type *type);
  std::string getLLVMTypeName(llvm::Type *type);
  std::string mangleFunctionName(const std::string &funcName,
                                 const std::vector<ast::Type *> &paramTypes);

  // 状态管理
  llvm::Function *currentFunction_ = nullptr;
  std::string currentClassName_;
  std::unordered_map<std::string, llvm::Value *> namedValues_;
  std::unordered_set<std::string> referenceValues_;
  // 克隆 AST 节点的 semantic 类型（按克隆节点地址索引，只在 codegen 内使用）。
  std::unordered_map<const ast::Expression *, std::shared_ptr<types::Type>>
      clonedExpressionTypes_;
  const c_hat::semantic::SemanticModel *semanticModel_ = nullptr;
  std::vector<std::unique_ptr<ast::Expression>> deferExpressions_;
  std::vector<std::unique_ptr<ast::Statement>> deferStatements_;
  // 与 deferExpressions_ 平行：每个 defer 的词法作用域区间 [start, end)。
  std::vector<std::pair<int, int>> deferSiteScopes_;
  // defer 作用域定位数据，用于 goto 退出 defer 时的 C26 时机清理。
  std::unordered_map<const ast::GotoStmt *, int> gotoPositions_;
  std::unordered_map<std::string, int> labelPositions_;
  std::unordered_map<const ast::DeferStmt *, std::pair<int, int>> deferScopeRanges_;
  // 与 deferExpressions_ 平行：每个 defer 是否在运行时真正注册过。
  std::vector<llvm::AllocaInst *> deferFlags_;
  // 正在生成 defer 体时，嵌套 defer 注册到当前局部作用域栈，不污染函数级列表。
  int deferBodyGenerationDepth_ = 0;
  std::vector<std::vector<LocalDeferEntry>> localDeferScopes_;
  // 每个词法块在 deferExpressions_ 中的起始位置；块退出时只执行本层 defer。
  std::vector<size_t> deferScopeMarkers_;
  // 与 deferScopeMarkers_ 平行：当前活跃词法作用域的 ID（用于 goto 清理路径）。
  std::vector<int> activeScopeIds_;
  std::unordered_map<const ast::Statement *, int> scopeIdMap_;
  int nextScopeId_ = 0;
  // 函数体是否是块语句：块本身在正常落出时已执行本层清理，函数收尾无需再展开一份。
  bool functionBodyIsCompound_ = false;

  // ---- 共享清理块状态 ----
  // 当前函数的返回值槽：所有 return 先写槽，再由统一出口 load 后 ret。
  llvm::AllocaInst *returnSlot_ = nullptr;
  // 共享的 return 清理链：ret.cleanup（执行全部清理项）→ ret.exit（ret）。
  llvm::BasicBlock *returnCleanupBB_ = nullptr;
  llvm::BasicBlock *returnExitBB_ = nullptr;
  bool returnCleanupNeeded_ = false;
  // 创建共享清理链时所属的函数，用于识别嵌套函数体（lambda）。
  llvm::Function *returnCleanupOwner_ = nullptr;
  // 生成函数体顶层块时抑制其落出清理：该层由函数收尾的共享链统一负责。
  bool suppressTopScopeCleanup_ = false;
  // 与 breakTargets_ 平行：每层循环的共享 break/continue 清理块。
  std::vector<LoopCleanupFrame> loopCleanupFrames_;
  // 与 deferExpressions_ 平行：注册该 defer 时的词法绑定快照。
  // 共享清理链在函数末尾才生成 defer 体，必须按注册点的绑定解析变量，
  // 否则同名变量被后续声明遮蔽时会解析到错误的内存。
  std::vector<std::shared_ptr<std::unordered_map<std::string, llvm::Value *>>>
      deferBindings_;

  // true 时异常走 SEH（invoke/landingpad），不再安装 setjmp 帧。
  bool sehExceptionModel_ = false;
  struct DestructorEntry {
    llvm::Value *storage = nullptr;
    std::string functionName;
    llvm::AllocaInst *flag = nullptr;
    size_t sequence = 0;
    llvm::ArrayType *arrayType = nullptr;
    size_t elementCount = 0;
    int scopeStart = -1;
    int scopeEnd = -1;
  };
  std::vector<DestructorEntry> destructorEntries_;
  std::pair<int, int> currentVarScope_{-1, -1};
  std::unordered_map<const ast::VariableStmt *, std::pair<int, int>>
      variableScopeRanges_;
  std::vector<size_t> destructorScopeMarkers_;
  std::vector<size_t> deferSequence_;
  size_t nextCleanupSequence_ = 0;
  std::vector<size_t> loopDestructorMarkers_;
  struct TryCleanupMarker {
    size_t deferStart = 0;
    size_t destructorStart = 0;
  };
  std::vector<TryCleanupMarker> tryCleanupMarkers_;
  std::unordered_map<std::string, std::vector<bool>> functionOutParams_;
  std::unordered_map<std::string, std::vector<int>> labelScopeDepths_;
  // 与 breakTargets_ 平行：break/continue 跳出循环体时要清理的 defer 起点。
  std::vector<size_t> loopDeferMarkers_;
  // 每层 try 保存的“上一层 handler”地址；return 时用于恢复全局 handler。
  std::vector<llvm::Value *> exceptionHandlerStack_;
  std::vector<std::string> namespaceStack_;
  std::unordered_map<ast::FunctionDecl *, std::vector<std::string>>
      functionNamespaces_;
  std::vector<std::unique_ptr<ast::Declaration>> *funcDecls_ = nullptr;

  // 类型映射
  std::unordered_map<std::string, llvm::StructType *> structTypes_;
  std::unordered_set<std::string> structValueTypes_;
  std::unordered_map<std::string, std::string> classBaseNames_;
  // 带 [Reflectable] 标注的类：构造函数负责写入动态类型名 rtti。
  std::unordered_set<std::string> reflectableClasses_;
  struct RttiFieldMeta {
    std::string name;
    std::string typeName;
    long long offset = 0;
    long long size = 0;
  };
  struct RttiMethodMeta {
    std::string name;
    long long paramCount = 0;
  };
  struct RttiTypeMeta {
    std::string name;
    std::vector<RttiFieldMeta> fields;
    std::vector<RttiMethodMeta> methods;
  };
  std::unordered_map<std::string, RttiTypeMeta> rttiTypeMetas_;
  std::vector<std::string> rttiTypeOrder_;
  llvm::Function *rttiStringEqualsFn_ = nullptr;
  std::unordered_map<std::string, std::unordered_map<std::string, unsigned>>
      structInfo_;
  std::unordered_map<std::string, llvm::Function *> functions_;
  std::unordered_map<llvm::Function *, llvm::Function *> functionPointerThunks_;

  // 枚举类型名集合
  std::unordered_set<std::string> enumTypes_;

  // 类型布局阶段延迟到全局变量和顶层函数原型之后的类/结构体成员函数体。
  bool deferMemberBodies_ = false;
  struct DeferredMemberBody {
    std::unique_ptr<ast::Node> node;
    std::string ownerName;
  };
  std::vector<DeferredMemberBody> deferredMemberBodies_;

  // 单继承虚表：每个类的虚方法槽位和最终函数名。
  std::unordered_map<std::string,
                     std::unordered_map<std::string, unsigned>>
      virtualSlots_;
  std::unordered_map<std::string, std::vector<std::string>>
      vtableFunctions_;
  std::unordered_map<std::string, llvm::GlobalVariable *> vtables_;
  std::unordered_set<std::string> classesWithVTable_;

  // 接口动态派发：接口方法使用固定的全局槽位区域。
  std::unordered_set<std::string> interfaceNames_;
  std::unordered_map<std::string, unsigned> interfaceMethodSlots_;
  std::vector<std::string> interfaceMethods_;
  // 接口方法参数类型（含继承接口的方法），供 codegen 在动态派发调用点
  // 获取按值 class 形参的 LLVM 类型以执行拷贝/移动构造。
  // 注意：接口 AST 在类型布局阶段会被释放，这里保存语义类型副本。
  std::unordered_map<
      std::string,
      std::unordered_map<std::string,
                         std::vector<std::shared_ptr<types::Type>>>>
      interfaceMethodParamTypes_;
  unsigned interfaceBaseSlot_ = 0;
  std::unordered_map<std::string, std::unordered_set<std::string>>
      classDeclaredMethods_;
  std::unordered_map<std::string, std::unordered_set<std::string>>
      classImplementedInterfaces_;
  struct ClassFieldDestructor {
    unsigned fieldIndex = 0;
    std::vector<unsigned> arrayDims;
    std::string destructorName;
  };
  std::unordered_map<std::string, std::vector<ClassFieldDestructor>>
      classFieldDestructors_;
  std::unordered_map<std::string, std::vector<ClassFieldDestructor>>
      classFieldConstructors_;
  struct ClassFieldInitializer {
    unsigned fieldIndex = 0;
    std::unique_ptr<ast::Expression> expression;
  };
  std::unordered_map<std::string, std::vector<ClassFieldInitializer>>
      classFieldInitializers_;
  std::unordered_map<std::string, std::vector<std::string>>
      interfaceBaseNames_;

  // 异常处理
  llvm::FunctionCallee personalityFunc_;

  // 循环 break/continue 目标
  std::vector<llvm::BasicBlock *> breakTargets_;
  std::vector<llvm::BasicBlock *> continueTargets_;

  // 错误处理
  int errorCount_ = 0;
  bool hasErrors_ = false;

  // 错误处理方法
  void error(const std::string &message, ast::Node *node = nullptr);
  void warning(const std::string &message, ast::Node *node = nullptr);
  bool hasErrors() const { return hasErrors_; }
  int getErrorCount() const { return errorCount_; }

  // 延迟变量
  struct LateVariableInfo {
    bool isInitialized;
    ast::VariableDecl *decl;
  };
  std::unordered_map<std::string, LateVariableInfo> lateVariables_;
  std::unordered_set<std::string> sretFunctions_;
  std::unordered_map<std::string, llvm::Type *> sretReturnTypes_;
  llvm::Value *currentSretPtr_ = nullptr;
  llvm::Type *currentSretType_ = nullptr;
  // NRVO：当函数所有 return 都返回同一个局部类对象时，让该对象直接
  // 构造在 sret 返回槽中，返回时跳过它的析构并省去一次拷贝/移动构造。
  const ast::VariableDecl *rvoVariableDecl_ = nullptr;
  std::string rvoVariableName_;
  void prepareRvoCandidate(ast::Statement *body,
                           const std::string &returnClassName);
  std::unordered_map<const ast::CallExpr *, llvm::Value *>
      pendingSretDestinations_;
  std::unordered_set<std::string> lateUninitialized_;

  // 协程状态
  bool currentFunctionIsCoroutine_ = false;
  int coroutineStateIndex_ = 0;
  llvm::AllocaInst *coroutineStateAlloca_ = nullptr;
  llvm::AllocaInst *coroutinePromiseAlloca_ = nullptr;
  std::unordered_map<std::string, llvm::BasicBlock *> labelBlocks_;
  std::unordered_map<std::string, llvm::AllocaInst *> coroutineLocals_;
};

} // namespace llvm_codegen
} // namespace c_hat
