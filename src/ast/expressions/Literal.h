#pragma once

#include "Expression.h"
#include <string>

namespace c_hat {
namespace ast {

// 字面量
class Literal : public Expression {
public:
  enum class Type { Integer, Floating, Boolean, Character, String, Null };

  Literal(Type type, const std::string &value) : type(type), value(value) {}

  NodeType getType() const override { return NodeType::Literal; }
  std::string toString() const override;
  std::unique_ptr<Expression> clone() const override {
    auto cloned = std::make_unique<Literal>(type, value);
    cloned->interpolationChunk = interpolationChunk;
    return cloned;
  }

  Type type;
  std::string value;
  // 字符串插值中的静态字面量片段（对应 Handler 协议 append_literal）。
  bool interpolationChunk = false;
};

} // namespace ast
} // namespace c_hat
