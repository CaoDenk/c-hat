#pragma once

#include "../../Node.h"
#include "../../expressions/Expression.h"
#include <memory>
#include <vector>

namespace c_hat {
namespace ast {

class Pattern;

// 结构体字段模式：绑定名 / 通配符 / 字面量或枚举值 / 嵌套结构模式。
struct StructFieldPattern {
    std::string bindingName;
    bool isWildcard = false;
    std::unique_ptr<Expression> value;
    // 字段内多模式 `0 | 1` 追加的备选值（value 仍是第一个）。
    std::vector<std::unique_ptr<Expression>> alternatives;
    std::shared_ptr<Pattern> nestedPattern;
};

// 模式
class Pattern : public Node {
public:
    bool isDefault = false;
    std::unique_ptr<Expression> value;
    // `p1 | p2 | ...` 追加的备选模式（value 仍是第一个）。
    std::vector<std::unique_ptr<Expression>> alternatives;
    // 整个结构模式之间的备选（struct pattern | struct pattern）。
    std::vector<std::shared_ptr<Pattern>> alternativePatterns;
    // 结构解构 `Point(x, 0)`：structName 非空，字段按声明顺序排列。
    std::string structName;
    std::vector<StructFieldPattern> fieldPatterns;

    Pattern() = default;
    explicit Pattern(std::unique_ptr<Expression> value)
        : value(std::move(value)) {}

    NodeType getType() const override { return NodeType::Pattern; }
    std::string toString() const override { return "Pattern()"; };
};

} // namespace ast
} // namespace c_hat
