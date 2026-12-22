#pragma once

#include "Expression.h"
#include <memory>
#include <string>

namespace c_hat {
namespace ast {

// 成员访问
class MemberExpr : public Expression {
public:
  MemberExpr(std::unique_ptr<Expression> object, const std::string &member,
             bool isPointerMember = false)
      : object(std::move(object)), member(member),
        isPointerMember(isPointerMember) {}

  NodeType getType() const override { return NodeType::MemberExpr; }
  std::string toString() const override;
  std::unique_ptr<Expression> clone() const override {
    auto cloned = std::make_unique<MemberExpr>(object->clone(), member, isPointerMember);
    cloned->structName = structName;
    cloned->memberIndex = memberIndex;
    cloned->resolvedGlobalName = resolvedGlobalName;
    cloned->virtualDispatch = virtualDispatch;
    cloned->interfaceValueDispatch = interfaceValueDispatch;
    cloned->movableReceiverCall = movableReceiverCall;
    cloned->tupleFieldAccess = tupleFieldAccess;
    return cloned;
  }

  std::unique_ptr<Expression> object;
  std::string member;
  bool isPointerMember;
  std::string structName;
  unsigned memberIndex = 0;
  std::string resolvedGlobalName;
  bool virtualDispatch = false;
  bool interfaceValueDispatch = false;
  // 调用 self~ 移动接收者方法：调用点会消费接收者变量。
  bool movableReceiverCall = false;
  // 命名元组字段访问（memberIndex 为字段下标）。
  bool tupleFieldAccess = false;
};

} // namespace ast
} // namespace c_hat
