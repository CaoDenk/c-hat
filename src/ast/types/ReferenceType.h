#pragma once

#include "Type.h"
#include <memory>

namespace c_hat {
namespace ast {

class ReferenceType : public Type {
public:
  ReferenceType(std::unique_ptr<Type> baseType, bool isMove = false)
      : baseType(std::move(baseType)), isMove(isMove) {}

  NodeType getType() const override { return NodeType::ReferenceType; }
  std::string toString() const override;
  std::unique_ptr<Type> clone() const override {
    return std::make_unique<ReferenceType>(baseType->clone(), isMove);
  }

  std::unique_ptr<Type> baseType;
  bool isMove = false;
};

} // namespace ast
} // namespace c_hat
