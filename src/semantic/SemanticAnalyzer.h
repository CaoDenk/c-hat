#pragma once

#include "../ast/AstNodes.h"
#include "../ast/AstClone.h"
#include "../types/Type.h"
#include "ExtensionRegistry.h"
#include "ModuleLoader.h"
#include "SemanticModel.h"
#include "ModuleLoader.h"
#include "SymbolTable.h"
#include "TypeMetadata.h"
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace c_hat {
namespace semantic {

class SemanticAnalyzer {
public:
  SemanticAnalyzer(const std::string &stdlibPath = "",
                   bool requireMainFunction = true);

  SemanticAnalyzer(const std::vector<std::string> &modulePaths,
                   bool requireMainFunction = true);

  // 分析整个程序
  void analyze(ast::Program &program);

  // 分析单个表达式（用于单元测试）
  std::shared_ptr<types::Type>
  analyzeExpressionOnly(ast::Expression *expression);

  // 分析单个语句（用于单元测试）
  std::shared_ptr<types::Type> analyzeStatementOnly(ast::Statement *statement);

  // 分析单个声明（用于单元测试）
  void analyzeDeclarationOnly(ast::Declaration *declaration);

  void setModuleFunctionAliases(
      const std::vector<ModuleFunctionAlias> &aliases) {
    moduleFunctionAliases_ = aliases;
  }

  void setModuleTypeAliases(const std::vector<ModuleTypeAlias> &aliases) {
    moduleTypeAliases_ = aliases;
  }

  void setModuleVariableAliases(
      const std::vector<ModuleVariableAlias> &aliases) {
    moduleVariableAliases_ = aliases;
  }

  // 获取符号表
  SymbolTable &getSymbolTable() { return symbolTable; }

  // 检查是否有错误
  bool hasError() const { return hasError_; }

  // 语义模型
  const SemanticModel &getSemanticModel() const { return model_; }

private:
  // 符号表
  SymbolTable symbolTable;

  // 语义模型：表达式/声明的权威类型
  SemanticModel model_;

  // 模块加载器
  std::unique_ptr<ModuleLoader> moduleLoader_;

  // 扩展注册表
  ExtensionRegistry extensionRegistry_;

  // 当前分析的程序
  ast::Program *currentProgram_ = nullptr;

  // 泛型单态化
  std::unordered_map<std::string, ast::FunctionDecl *> genericFunctions_;
  // 具名变参参数包函数：名称 -> 声明。
  std::unordered_map<std::string, ast::FunctionDecl *> packFunctions_;
  // 类/结构体中的具名变参 pack 方法：owner::method -> 声明与宿主。
  struct PackMethodInfo {
    ast::FunctionDecl *decl = nullptr;
    ast::ClassDecl *classDecl = nullptr;
    ast::StructDecl *structDecl = nullptr;
  };
  std::unordered_map<std::string, PackMethodInfo> packMethods_;
  std::unordered_map<std::string, ast::FunctionDecl *> packSpecializations_;

  // 接口默认实现：接口名 -> 方法名 -> 默认方法声明。
  std::unordered_map<std::string,
                     std::unordered_map<std::string, ast::FunctionDecl *>>
      interfaceDefaultMethods_;
  std::unordered_map<std::string, ast::ClassDecl *> genericClasses_;
  std::unordered_map<std::string, ast::StructDecl *> genericStructs_;
  std::unordered_set<std::string> structTypeNames_;
  std::unordered_map<std::string, ast::ConceptDecl *> concepts_;
  std::vector<std::unique_ptr<ast::FunctionDecl>> functionSpecializations_;
  std::vector<std::unique_ptr<ast::ClassDecl>> classSpecializations_;
  std::vector<std::unique_ptr<ast::StructDecl>> structSpecializations_;
  std::unordered_set<std::string> instantiatedFunctions_;
  bool registeringGenericSpecialization_ = false;
  std::unordered_map<std::string, ast::FunctionDecl *> specializedFunctionDecls_;
  std::unordered_map<std::string, ast::ClassDecl *> specializedClassDecls_;
  std::unordered_map<std::string, ast::StructDecl *> specializedStructDecls_;
  std::unordered_set<std::string> instantiatedClasses_;

  // 构造一个单态化函数；找不到时返回 nullptr。
  ast::FunctionDecl *instantiateGenericFunction(
      const std::string &name,
      const std::vector<ast::Type *> &typeArgs);
  ast::FunctionDecl *specializePackFunction(
      const std::string &lookupName, ast::FunctionDecl *generic,
      const std::vector<std::shared_ptr<types::Type>> &argTypes,
      const std::vector<std::shared_ptr<types::Type>> &explicitTypeArgs,
      ast::ClassDecl *ownerClass = nullptr,
      ast::StructDecl *ownerStruct = nullptr,
      std::shared_ptr<types::ClassType> ownerType = nullptr);
  std::shared_ptr<types::Type>
  instantiateGenericClass(const std::string &name,
                          const std::vector<ast::Type *> &typeArgs);
  std::shared_ptr<types::Type>
  instantiateGenericStruct(const std::string &name,
                           const std::vector<ast::Type *> &typeArgs);
  bool checkConceptConstraint(const std::string &conceptName,
                              const std::shared_ptr<types::Type> &actualType);
  std::string specializeTypeName(const std::vector<ast::Type *> &typeArgs);

  // 隐式转换运算符：源类型名称 -> 目标类型名称 -> 函数符号
  std::unordered_map<
      std::string,
      std::unordered_map<std::string, std::shared_ptr<FunctionSymbol>>>
      implicitOperators_;

  // 作用域类型栈，用于跟踪当前是否在循环或switch语句中
  std::vector<std::string> scopeStack;

  // 当前循环嵌套深度
  int loopDepth_ = 0;

  // comptime for 展开时生成的控制流标志/标签唯一编号
  size_t comptimeUnrollCounter_ = 0;

  // 分析声明
  void analyzeDeclaration(ast::Declaration *declaration);

  // 分析变量声明
  void analyzeVariableDecl(ast::VariableDecl *varDecl);

  // 分析元组解构声明
  void analyzeTupleDestructuringDecl(ast::TupleDestructuringDecl *decl);

  // 分析函数声明
  void analyzeFunctionDecl(
      ast::FunctionDecl *funcDecl,
      std::shared_ptr<types::ClassType> currentClassType = nullptr,
      bool analyzeBody = true);

  // 分析类声明
  void analyzeClassDecl(ast::ClassDecl *classDecl);

  // 分析接口声明
  void analyzeInterfaceDecl(ast::InterfaceDecl *interfaceDecl);

  // 分析 concept 声明
  void analyzeConceptDecl(ast::ConceptDecl *conceptDecl);

  // 分析 attribute 声明
  void analyzeAttributeDecl(ast::AttributeDecl *attributeDecl);

  // 分析结构体声明
  void analyzeStructDecl(ast::StructDecl *structDecl);

  // 分析枚举声明
  void analyzeEnumDecl(ast::EnumDecl *enumDecl);

  // 分析类型别名声明
  void analyzeTypeAliasDecl(ast::TypeAliasDecl *typeAliasDecl);

  // 分析模块声明
  void analyzeModuleDecl(ast::ModuleDecl *moduleDecl);

  // 分析导入声明
  void analyzeImportDecl(ast::ImportDecl *importDecl);

  // 分析扩展声明
  void analyzeExtensionDecl(ast::ExtensionDecl *extensionDecl);

  // 分析getter声明
  void analyzeGetterDecl(ast::GetterDecl *getterDecl);

  // 分析setter声明
  void analyzeSetterDecl(ast::SetterDecl *setterDecl);

  // 分析外部声明块
  void analyzeExternDecl(ast::ExternDecl *externDecl);

  // 分析命名空间声明
  void analyzeNamespaceDecl(ast::NamespaceDecl *namespaceDecl);

  // 分析语句
  std::shared_ptr<types::Type> analyzeStatement(
      ast::Statement *stmt,
      std::shared_ptr<types::ClassType> currentClassType = nullptr);

  // 分析表达式语句
  std::shared_ptr<types::Type> analyzeExprStmt(ast::ExprStmt *exprStmt);

  // 分析复合语句
  std::shared_ptr<types::Type> analyzeCompoundStmt(
      ast::CompoundStmt *compoundStmt,
      std::shared_ptr<types::ClassType> currentClassType = nullptr);

  // 分析返回语句
  std::shared_ptr<types::Type> analyzeReturnStmt(ast::ReturnStmt *returnStmt);

  // 分析if语句
  std::shared_ptr<types::Type> analyzeIfStmt(ast::IfStmt *ifStmt);

  // 分析while语句
  std::shared_ptr<types::Type> analyzeWhileStmt(ast::WhileStmt *whileStmt);

  // 分析for语句
  std::shared_ptr<types::Type> analyzeForStmt(ast::ForStmt *forStmt);

  // 分析break语句
  std::shared_ptr<types::Type> analyzeBreakStmt(ast::BreakStmt *breakStmt);

  // 分析continue语句
  std::shared_ptr<types::Type>
  analyzeContinueStmt(ast::ContinueStmt *continueStmt);

  // 分析match语句
  std::shared_ptr<types::Type> analyzeMatchStmt(ast::MatchStmt *matchStmt);
  std::shared_ptr<types::Type> analyzeMatchExpr(ast::MatchExpr *matchExpr);

  // 分析try语句
  std::shared_ptr<types::Type> analyzeTryStmt(ast::TryStmt *tryStmt);

  // 分析throw语句
  std::shared_ptr<types::Type> analyzeThrowStmt(ast::ThrowStmt *throwStmt);

  // 分析defer语句
  std::shared_ptr<types::Type> analyzeDeferStmt(ast::DeferStmt *deferStmt);

  // 分析goto语句
  std::shared_ptr<types::Type> analyzeGotoStmt(ast::GotoStmt *gotoStmt);

  // 分析label语句
  std::shared_ptr<types::Type> analyzeLabelStmt(ast::LabelStmt *labelStmt);

  // 分析yield语句
  std::shared_ptr<types::Type> analyzeYieldStmt(ast::YieldStmt *yieldStmt);

  // 分析comptime语句
  std::shared_ptr<types::Type> analyzeComptimeStmt(ast::ComptimeStmt *comptimeStmt);
  std::shared_ptr<types::Type> analyzeComptimeForStmt(ast::ComptimeForStmt *comptimeForStmt);
  std::unique_ptr<ast::Statement>
  buildUnrolledComptimeFor(ast::ForStmt *forStmt,
                           ast::ComptimeForStmt *site);
  std::shared_ptr<types::Type> analyzeComptimeIfStmt(ast::ComptimeIfStmt *comptimeIfStmt);

  // 分析表达式
  std::shared_ptr<types::Type> analyzeExpression(ast::Expression *expression);
  std::shared_ptr<types::Type>
  analyzeExpressionImpl(ast::Expression *expression);

  // 分析二元表达式
  std::shared_ptr<types::Type> analyzeBinaryExpr(ast::BinaryExpr *binaryExpr);

  // 分析一元表达式
  std::shared_ptr<types::Type> analyzeUnaryExpr(ast::UnaryExpr *unaryExpr);

  // 分析标识符表达式
  std::shared_ptr<types::Type>
  analyzeIdentifierExpr(ast::Identifier *identifier);

  // 分析字面量表达式
  std::shared_ptr<types::Type> analyzeLiteralExpr(ast::Literal *literal);

  // 分析函数调用表达式
  std::shared_ptr<types::Type> analyzeCallExpr(ast::CallExpr *callExpr);

  // 字符串插值 Handler 协议：判断是否为 __c_hat_interp 调用，并在给定目标类型
  // 存在 operator "$" 时解析/校验 Handler 并将其记录到 CallExpr 上。
  bool isInterpolationCall(const ast::CallExpr *callExpr) const;
  std::shared_ptr<types::Type>
  analyzeInterpolationWithTarget(ast::CallExpr *callExpr,
                                 std::shared_ptr<types::Type> targetType);

  // 分析成员访问表达式
  std::shared_ptr<types::Type> analyzeMemberExpr(ast::MemberExpr *memberExpr);

  // 分析下标访问表达式
  std::shared_ptr<types::Type>
  analyzeSubscriptExpr(ast::SubscriptExpr *subscriptExpr);

  // 分析new表达式
  std::shared_ptr<types::Type> analyzeNewExpr(ast::NewExpr *newExpr);

  // 分析delete表达式
  std::shared_ptr<types::Type> analyzeDeleteExpr(ast::DeleteExpr *deleteExpr);

  // 分析 base 表达式（仅允许作为成员访问的对象）
  std::shared_ptr<types::Type> analyzeBaseExpr(ast::BaseExpr *baseExpr);
  std::shared_ptr<types::Type> analyzeBaseType(ast::BaseExpr *baseExpr);

  // 分析self表达式
  std::shared_ptr<types::Type> analyzeSelfExpr(ast::SelfExpr *selfExpr);

  // 分析展开表达式
  std::shared_ptr<types::Type>
  analyzeExpansionExpr(ast::ExpansionExpr *expansionExpr);
  // 分析折叠表达式
  std::shared_ptr<types::Type>
  analyzeFoldExpr(ast::FoldExpr *foldExpr);

  // 分析lambda表达式
  std::shared_ptr<types::Type> analyzeLambdaExpr(ast::LambdaExpr *lambdaExpr);

  // 分析数组初始化表达式
  std::shared_ptr<types::Type>
  analyzeArrayInitExpr(
      ast::ArrayInitExpr *arrayInitExpr,
      std::shared_ptr<types::Type> expectedType = nullptr);

  // 分析结构体初始化表达式
  std::shared_ptr<types::Type>
  analyzeStructInitExpr(ast::StructInitExpr *structInitExpr);

  // 分析元组表达式
  std::shared_ptr<types::Type> analyzeTupleExpr(ast::TupleExpr *tupleExpr);

  // 分析反射表达式
  std::shared_ptr<types::Type>
  analyzeReflectionExpr(ast::ReflectionExpr *reflectionExpr);

  // 分析条件表达式
  std::shared_ptr<types::Type>
  analyzeConditionalExpr(ast::ConditionalExpr *condExpr);

  // 分析 is 类型检查表达式
  std::shared_ptr<types::Type>
  analyzeTypeIsExpr(ast::TypeIsExpr *typeIsExpr);

  // 分析 as 安全转换表达式
  std::shared_ptr<types::Type>
  analyzeCastExpr(ast::CastExpr *castExpr);

  // 分析 typeof 表达式
  std::shared_ptr<types::Type>
  analyzeTypeofExpr(ast::TypeofExpr *typeofExpr);
  std::shared_ptr<types::Type>
  analyzeSizeofExpr(ast::SizeofExpr *sizeofExpr);

  // 分析编译期字段访问表达式
  std::shared_ptr<types::Type>
  analyzeMetaFieldAccessExpr(ast::MetaFieldAccessExpr *metaFieldExpr);

  // 分析内置变量表达式
  std::shared_ptr<types::Type>
  analyzeBuiltinVarExpr(ast::BuiltinVarExpr *builtinVarExpr);

  // 分析类型
  std::shared_ptr<types::Type> analyzeType(const ast::Type *type);
  std::shared_ptr<types::Type> analyzeTypeImpl(const ast::Type *type);

  // 根据类型名称分析类型
  std::shared_ptr<types::Type> analyzeTypeByName(const std::string &typeName);
  const TypeMetadata *resolveEnumMetadata(std::string &typeName) const;

  // 分析基本类型
  std::shared_ptr<types::Type>
  analyzePrimitiveType(const ast::PrimitiveType *primitiveType);

  // 分析指针类型
  std::shared_ptr<types::Type>
  analyzePointerType(const ast::PointerType *pointerType);

  // 分析数组类型
  std::shared_ptr<types::Type>
  analyzeArrayType(const ast::ArrayType *arrayType);

  // 分析切片类型
  std::shared_ptr<types::Type>
  analyzeSliceType(const ast::SliceType *sliceType);

  // 分析引用类型
  std::shared_ptr<types::Type>
  analyzeReferenceType(const ast::ReferenceType *referenceType);

  // 分析函数类型
  std::shared_ptr<types::Type>
  analyzeFunctionType(const ast::FunctionType *functionType);

  // 分析命名类型
  std::shared_ptr<types::Type>
  analyzeNamedType(const ast::NamedType *namedType);

  // 分析元组类型
  std::shared_ptr<types::Type>
  analyzeTupleType(const ast::TupleType *tupleType);

  // 分析泛型类型实例化
  std::shared_ptr<types::Type>
  analyzeGenericType(const ast::GenericType *genericType);

  // 检查表达式是否为左值
  bool isLValue(const ast::Expression &expr) const;

  // 检查表达式是否引用当前函数栈上的局部存储（数组视图/取地址等）。
  bool referencesLocalStackStorage(const ast::Expression *expr);
  // 常量折叠整数表达式；失败返回 nullopt。
  std::optional<long long>
  evaluateConstIntExpr(const ast::Expression *expr);

  // 检查类型是否兼容
  bool isTypeCompatible(const std::shared_ptr<types::Type> &expected,
                        const std::shared_ptr<types::Type> &actual);

  // 尝试进行隐式类型转换
  std::shared_ptr<types::Type>
  tryImplicitConversion(const std::shared_ptr<types::Type> &expected,
                        const std::shared_ptr<types::Type> &actual);

  // 解析可见性修饰符
  Visibility parseVisibility(const std::vector<std::string> &specifiers);

  // 将 Visibility 转换为 AccessModifier
  types::AccessModifier visibilityToAccessModifier(Visibility visibility);

  // 报告错误
  void error(const std::string &message, const ast::Node &node);
  void error(const std::string &message);

  // 检查循环继承
  bool checkCircularInheritance(const types::ClassType *derived,
                                const types::ClassType *base);

  // 检查类是否实现了所有接口方法
  void checkInterfaceImplementation(ast::ClassDecl *classDecl,
                                    types::ClassType *classType);

  // 检查访问控制
  bool checkAccessControl(types::AccessModifier access,
                          const types::ClassType *ownerClass);

  // 检查一个类是否是另一个类的子类
  bool isSubclassOf(const types::ClassType *derived,
                    const types::ClassType *base);

  // 分析模板参数
  std::vector<std::shared_ptr<types::Type>> analyzeTemplateParameters(
      const std::vector<std::unique_ptr<ast::Node>> &params);

  // 分析模板实参
  std::vector<std::shared_ptr<types::Type>>
  analyzeTemplateArguments(const std::vector<std::unique_ptr<ast::Node>> &args);

  // 实例化模板类型
  std::shared_ptr<types::Type> instantiateTemplateType(
      const std::shared_ptr<types::Type> &templateType,
      const std::vector<std::shared_ptr<types::Type>> &typeArguments);

  // —— 函数重载 mangling 辅助 ——

  // 将 C^ 类型转换为 mangled name 中的组件名
  static std::string
  getMangledTypeName(const std::shared_ptr<types::Type> &type);

  // 构造函数的完整 mangled name：funcName@paramType1#paramType2...
  static std::string getMangledFuncName(
      const std::string &funcName,
      const std::vector<std::shared_ptr<types::Type>> &paramTypes);

  // 是否有错误
  bool hasError_ = false;

  // 是否需要 main 函数
  bool requireMainFunction_ = true;

  // 当前模块路径
  std::vector<std::string> currentModulePath_;

  // 当前声明的模块前缀（导入模块为 A__），用于模块内非限定名解析。
  std::string currentModulePrefix_;

  // 已加载的模块符号表（模块路径 -> 符号表）
  std::unordered_map<std::string, std::unique_ptr<SymbolTable>>
      loadedModuleSymbols_;

  // 当前函数的返回类型
  std::shared_ptr<types::Type> currentFunctionReturnType_;
  // 语义分析普通 lambda 函数体时收集 return 语句类型，用于推导返回类型。
  std::vector<std::shared_ptr<types::Type>> *activeLambdaReturnTypes_ =
      nullptr;

  // 当前类名
  std::string currentClassName_;
  // 当前类类型（避免构造函数同名符号遮蔽类符号）
  std::shared_ptr<types::ClassType> currentClassType_;

  // 当前方法是否为 static（用于检查静态方法体内非法访问非静态成员）
  bool currentFuncIsStatic_ = false;
  // 当前方法是否声明了 self! 只读接收者。
  bool currentSelfIsImmutable_ = false;
  // 当前方法是否声明了 self~ 移动接收者。
  bool currentSelfIsMovable_ = false;

  // 判断赋值/修改目标的根对象是否为 self! 只读接收者。
  bool isImmutableReceiverRoot(const ast::Expression *expr);

  // 当前函数中引用的标签
  std::set<std::string> currentFunctionLabels_;

  // 当前函数中定义的标签
  std::set<std::string> definedLabels_;

  // 当前函数是否是协程
  bool currentFunctionIsCoroutine_ = false;

  // 检测语句中是否包含 await 或 yield
  bool containsAwaitOrYield(ast::Statement *stmt);
  // defer 体只禁止逃出 deferred block 的控制转移：
  // return / 逃出 defer 的 break、continue / 跳到 defer 外的 goto / 逃出 defer 的 throw。
  bool containsDeferControlFlow(
      ast::Statement *stmt, int loopDepth, int tryDepth,
      const std::unordered_set<std::string> &labelsInDefer);
  void collectDeferLocalLabels(ast::Statement *stmt,
                               std::unordered_set<std::string> &labels);
  // 检查 goto 是否跳入 defer 语句体或其作用域（C26 TS 25755 约束）。
  void checkDeferJumps(ast::Statement *body);
  bool containsAwaitOrYield(ast::Expression *expr);

  // 检查类型是否符合 CoroutineHandle 接口
  bool isCoroutineHandleType(const std::shared_ptr<types::Type> &type);

  // 检查类型是否是 Awaitable 类型
  bool isAwaitableType(const std::shared_ptr<types::Type> &type);

  // late 变量的初始化状态跟踪
  struct LateVariableStatus {
    bool isInitialized;
    const ast::VariableDecl *decl;
  };
  std::unordered_map<std::string, LateVariableStatus> lateVariables_;
  std::vector<std::string> currentOutParams_;
  std::vector<ModuleFunctionAlias> moduleFunctionAliases_;
  std::vector<ModuleTypeAlias> moduleTypeAliases_;
  std::vector<ModuleVariableAlias> moduleVariableAliases_;
  void applyOutArguments(const std::shared_ptr<FunctionSymbol> &func,
                         ast::CallExpr *callExpr,
                         const std::vector<bool> &uninitializedRefArgs);
  using LateVariablesSnapshot =
      std::unordered_map<std::string, LateVariableStatus>;

  LateVariablesSnapshot snapshotLateVariables() const;
  void restoreLateVariables(const LateVariablesSnapshot &snapshot);
  void mergeLateVariablesFromBranch(const LateVariablesSnapshot &before,
                                    const LateVariablesSnapshot &branch,
                                    bool useBranchState);
  bool statementDefinitelyReturns(const ast::Statement *stmt) const;

  // 初始化内置符号
  void initializeBuiltinSymbols();
};

} // namespace semantic
} // namespace c_hat
