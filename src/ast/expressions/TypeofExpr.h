#pragma once

#include "Expression.h"
#include "../types/Type.h"
#include <memory>

namespace c_hat {
namespace ast {

class TypeofExpr : public Expression {
public:
  explicit TypeofExpr(std::unique_ptr<Expression> expr)
      : expr(std::move(expr)) {}
  explicit TypeofExpr(std::unique_ptr<Type> targetType)
      : targetType(std::move(targetType)) {}

  NodeType getType() const override { return NodeType::TypeofExpr; }

  std::unique_ptr<Expression> clone() const override {
    if (targetType) {
      return std::make_unique<TypeofExpr>(
          std::unique_ptr<Type>(targetType->clone()));
    }
    return std::make_unique<TypeofExpr>(expr ? expr->clone() : nullptr);
  }

  std::string toString() const override {
    if (targetType) {
      return "typeof(" + targetType->toString() + ")";
    }
    return "typeof(" + (expr ? expr->toString() : std::string()) + ")";
  }

  std::unique_ptr<Expression> expr;
  std::unique_ptr<Type> targetType;
};

} // namespace ast
} // namespace c_hat
