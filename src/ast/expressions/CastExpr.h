#pragma once

#include "Expression.h"
#include "../types/Type.h"
#include <memory>
#include <string>

namespace c_hat {
namespace ast {

// x as T：checked conversion expression.
class CastExpr : public Expression {
public:
  CastExpr(std::unique_ptr<Expression> expr, std::unique_ptr<Type> targetType)
      : expr(std::move(expr)), targetType(std::move(targetType)) {}

  NodeType getType() const override { return NodeType::CastExpr; }

  std::unique_ptr<Expression> clone() const override {
    return std::make_unique<CastExpr>(
        expr ? expr->clone() : nullptr,
        targetType ? std::unique_ptr<Type>(targetType->clone()) : nullptr);
  }

  std::string toString() const override {
    return "(" + (expr ? expr->toString() : std::string("<null>")) + " as " +
           (targetType ? targetType->toString() : std::string("<null>")) +
           ")";
  }

  std::unique_ptr<Expression> expr;
  std::unique_ptr<Type> targetType;
};

} // namespace ast
} // namespace c_hat