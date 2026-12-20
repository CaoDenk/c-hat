#pragma once

#include "../../Node.h"
#include "../../expressions/Expression.h"
#include <memory>
#include <vector>

namespace c_hat {
namespace ast {

// 模式
class Pattern : public Node {
public:
    bool isDefault = false;
    std::unique_ptr<Expression> value;
    // `p1 | p2 | ...` 追加的备选模式（value 仍是第一个）。
    std::vector<std::unique_ptr<Expression>> alternatives;

    Pattern() = default;
    explicit Pattern(std::unique_ptr<Expression> value)
        : value(std::move(value)) {}

    NodeType getType() const override { return NodeType::Pattern; }
    std::string toString() const override { return "Pattern()"; };
};

} // namespace ast
} // namespace c_hat
