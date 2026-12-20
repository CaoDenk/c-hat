#pragma once

#include "Symbol.h"
#include "../ast/declarations/VariableDecl.h"
#include "../types/Types.h"
#include <memory>
#include <optional>

namespace c_hat {
namespace semantic {

// 变量符号
class VariableSymbol : public Symbol {
public:
  VariableSymbol(const std::string &name, std::shared_ptr<types::Type> type,
                 ast::VariableKind kind = ast::VariableKind::Explicit,
                 bool isConst = false, Visibility visibility = Visibility::Default)
      : Symbol(name, SymbolType::Variable, visibility), type(type), kind_(kind), const_(isConst) {}

  // 获取变量类型
  std::shared_ptr<types::Type> getType() const { return type; }

  // 获取变量声明的 kind
  ast::VariableKind getKind() const { return kind_; }

  // 检查变量是否是 let 声明的（不可重新赋值）
  bool isImmutableBinding() const { return kind_ == ast::VariableKind::Let; }

  // 检查变量是否是编译期常量（constexpr）
  bool isConst() const { return const_; }

  // 显式移动（x~）后源变量进入 moved 状态；重新赋值可恢复。
  bool isMoved() const { return moved_; }
  void setMoved(bool moved) { moved_ = moved; }

  // 是否为当前函数栈上的局部变量（用于逃逸/生命周期检查）。
  bool isLocalStack() const { return localStack_; }
  void setLocalStack(bool localStack) { localStack_ = localStack; }

  // 是否持有指向当前函数局部栈存储的视图（slice/pointer/reference）。
  bool holdsLocalStackView() const { return holdsLocalStackView_; }
  void setHoldsLocalStackView(bool holds) { holdsLocalStackView_ = holds; }

  // 编译期整数常量值（仅 const 声明且可常量折叠时有值）。
  bool hasConstIntValue() const { return constIntValue_.has_value(); }
  long long getConstIntValue() const { return *constIntValue_; }
  void setConstIntValue(long long value) { constIntValue_ = value; }

  // self! 只读接收者：禁止通过它修改字段或传递可变引用。
  bool isImmutableReceiver() const { return immutableReceiver_; }
  void setImmutableReceiver(bool immutable) { immutableReceiver_ = immutable; }

private:
  std::shared_ptr<types::Type> type;
  ast::VariableKind kind_;
  bool const_;
  bool moved_ = false;
  bool localStack_ = false;
  bool holdsLocalStackView_ = false;
  std::optional<long long> constIntValue_;
  bool immutableReceiver_ = false;
};

} // namespace semantic
} // namespace c_hat
