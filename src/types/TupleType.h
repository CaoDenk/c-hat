#pragma once

#include "Type.h"
#include <memory>
#include <string>
#include <vector>

namespace c_hat {
namespace types {

// 元组类型
class TupleType : public Type {
public:
  // 构造函数
  explicit TupleType(std::vector<std::shared_ptr<Type>> elementTypes);
  TupleType(std::vector<std::shared_ptr<Type>> elementTypes,
            std::vector<std::string> fieldNames);

  // 将类型转换为字符串表示
  std::string toString() const override;

  // 检查是否为元组类型
  bool isTuple() const override { return true; }

  // 获取元素类型列表
  const std::vector<std::shared_ptr<Type>> &getElementTypes() const {
    return elementTypes;
  }

  // 命名元组字段名（与 elementTypes 对齐；无名元组为空）。
  const std::vector<std::string> &getFieldNames() const { return fieldNames; }

  bool isNamed() const {
    return !fieldNames.empty() && fieldNames.size() == elementTypes.size();
  }

  // 返回字段下标；不存在或未命名返回 -1。
  int getFieldIndex(const std::string &name) const {
    if (!isNamed()) {
      return -1;
    }
    for (size_t i = 0; i < fieldNames.size(); ++i) {
      if (!fieldNames[i].empty() && fieldNames[i] == name) {
        return static_cast<int>(i);
      }
    }
    return -1;
  }

protected:
  // 具体类型的兼容性检查实现
  bool isCompatibleWithImpl(const Type &other) const override;

  // 具体类型的子类型关系检查实现
  bool isSubtypeOfImpl(const Type &other) const override;

private:
  std::vector<std::shared_ptr<Type>> elementTypes;
  std::vector<std::string> fieldNames;
};

} // namespace types
} // namespace c_hat
