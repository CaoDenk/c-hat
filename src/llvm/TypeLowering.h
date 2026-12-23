#pragma once

#include "../types/Types.h"
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>

#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Type.h>

namespace c_hat {
namespace llvm_codegen {

// ADR 008：所有 types::Type -> llvm::Type 的降低统一经过这里。
// 唯一的外部依赖是具名 class/struct 的 LLVM 结构体查找（由 codegen 注册的
// resolver 提供）；切片/接口 fat 指针/literalview 的布局和缓存都由本类持有。
// 未知类型返回 nullptr（由调用方报错），不再用 int32 兜底。
class TypeLowering {
public:
  using NamedStructResolver =
      std::function<llvm::StructType *(const std::string &)>;

  explicit TypeLowering(llvm::LLVMContext &context);

  void setNamedStructResolver(NamedStructResolver resolver) {
    namedStructResolver_ = std::move(resolver);
  }

  // 语义类型降低。输入为空或类型未知时返回 nullptr。
  llvm::Type *lower(const std::shared_ptr<types::Type> &type);

  // 切片/接口/literalview 布局（同一缓存内相同输入返回同一 LLVM 类型）。
  llvm::StructType *getOrCreateSliceType(llvm::Type *elementType);
  llvm::Type *getSliceElementType(llvm::StructType *sliceType);
  bool isSliceStructType(llvm::Type *type) const;
  llvm::StructType *getOrCreateInterfaceFatType(const std::string &name);
  llvm::StructType *findInterfaceFatType(const std::string &name) const;
  llvm::Type *getLiteralViewType();
  // 运行期函数值/闭包统一 ABI：{ i8* fnptr, i8* envptr }。
  llvm::StructType *getOrCreateClosureType();

private:
  llvm::LLVMContext &context_;
  NamedStructResolver namedStructResolver_;
  std::unordered_map<std::string, llvm::StructType *> sliceTypes_;
  std::unordered_map<llvm::Type *, llvm::StructType *> sliceTypesByElement_;
  std::unordered_map<llvm::StructType *, llvm::Type *> sliceElementTypes_;
  std::unordered_map<std::string, llvm::StructType *> interfaceFatTypes_;
  llvm::StructType *literalViewType_ = nullptr;
  llvm::StructType *closureType_ = nullptr;
};

} // namespace llvm_codegen
} // namespace c_hat