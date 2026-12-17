#pragma once

#include "../../expressions/Expression.h"
#include "../Statement.h"
#include <memory>


namespace c_hat {
namespace ast {

// throw语句
class ThrowStmt : public Statement {
public:
  ThrowStmt(std::unique_ptr<Expression> expr) : expr(std::move(expr)) {}

  NodeType getType() const override { return NodeType::ThrowStmt; }
  std::string toString() const override;

  std::unique_ptr<Expression> expr;
  // 语义分析阶段填入抛出表达式的类型名（供 catch 类型匹配使用）
  std::string thrownTypeName;
};

} // namespace ast
} // namespace c_hat
