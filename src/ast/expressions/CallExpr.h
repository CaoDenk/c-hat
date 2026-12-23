#pragma once

#include "Expression.h"
#include <memory>
#include <vector>

namespace c_hat {
namespace ast {

// 函数调用
class CallExpr : public Expression {
public:
  CallExpr(std::unique_ptr<Expression> callee,
           std::vector<std::unique_ptr<Expression>> args)
      : callee(std::move(callee)), args(std::move(args)) {}

  NodeType getType() const override { return NodeType::CallExpr; }
  std::string toString() const override;
  std::unique_ptr<Expression> clone() const override {
    std::vector<std::unique_ptr<Expression>> clonedArgs;
    for (const auto &arg : args) {
      clonedArgs.push_back(arg->clone());
    }
    auto cloned =
        std::make_unique<CallExpr>(callee->clone(), std::move(clonedArgs));
    cloned->resolvedMangledName = resolvedMangledName;
    cloned->interpolationFactorySymbol = interpolationFactorySymbol;
    cloned->interpolationHandlerType = interpolationHandlerType;
    cloned->interpolationResultType = interpolationResultType;
    cloned->interpolationAppendMethods = interpolationAppendMethods;
    cloned->indirectFunctionPointerCall = indirectFunctionPointerCall;
    if (reflectionReplacement) {
      cloned->reflectionReplacement = reflectionReplacement->clone();
    }
    return cloned;
  }

  std::unique_ptr<Expression> callee;
  std::vector<std::unique_ptr<Expression>> args;
  // 语义分析阶段填充的重载解析结果（mangled 函数名）
  // 由 SemanticAnalyzer 在分析 CallExpr 时计算并设置
  std::string resolvedMangledName;
  // 字符串插值 Handler 协议：语义解析出的静态工厂符号、Handler 类型名和结果类型名。
  // 为空表示使用编译器内建插值 lowering。
  std::string interpolationFactorySymbol;
  std::string interpolationHandlerType;
  std::string interpolationResultType;
  // 与 args 对齐：每个 hole 参数选用的 Handler append 方法名（空表示 chunk）。
  std::vector<std::string> interpolationAppendMethods;
  // 语义期展开的反射元组 pipeline（@T.fields.map / reduce）结果表达式。
  std::unique_ptr<Expression> reflectionReplacement;
  // callee 是局部/字段中的函数指针变量（而非静态函数符号），codegen 生成间接调用。
  bool indirectFunctionPointerCall = false;
};

} // namespace ast
} // namespace c_hat
