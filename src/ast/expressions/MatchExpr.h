#pragma once

#include "Expression.h"
#include "../statements/match/MatchStmt.h"
#include <memory>
#include <string>

namespace c_hat {
namespace ast {

// match 表达式：match (scrutinee) { pattern => expr ... }
// 内部复用 MatchStmt 的选择器与分支结构，分支 body 必须是 ExprStmt。
class MatchExpr : public Expression {
public:
  explicit MatchExpr(std::unique_ptr<MatchStmt> stmt);

  NodeType getType() const override { return NodeType::MatchExpr; }
  std::string toString() const override;
  std::unique_ptr<Expression> clone() const override;

  std::unique_ptr<MatchStmt> stmt;
};

} // namespace ast
} // namespace c_hat