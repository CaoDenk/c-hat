#include "TypeLowering.h"

#include <cctype>
#include <vector>

#include <llvm/IR/Constants.h>

namespace c_hat {
namespace llvm_codegen {

TypeLowering::TypeLowering(llvm::LLVMContext &context) : context_(context) {}

llvm::Type *TypeLowering::lower(const std::shared_ptr<types::Type> &type) {
  if (!type) {
    return nullptr;
  }

  if (auto *readonlyType = dynamic_cast<types::ReadonlyType *>(type.get())) {
    return lower(readonlyType->getBaseType());
  }
  if (auto *nullableType = dynamic_cast<types::NullableType *>(type.get())) {
    llvm::Type *baseType = lower(nullableType->getBaseType());
    if (!baseType) {
      return nullptr;
    }
    return llvm::StructType::get(
        context_, {baseType, llvm::Type::getInt1Ty(context_)});
  }
  if (dynamic_cast<types::EnumType *>(type.get())) {
    return llvm::Type::getInt32Ty(context_);
  }
  if (auto *primitiveType = dynamic_cast<types::PrimitiveType *>(type.get())) {
    switch (primitiveType->getKind()) {
    case types::PrimitiveType::Kind::Void:
      return llvm::Type::getVoidTy(context_);
    case types::PrimitiveType::Kind::Bool:
      return llvm::Type::getInt1Ty(context_);
    case types::PrimitiveType::Kind::Byte:
    case types::PrimitiveType::Kind::SByte:
      return llvm::Type::getInt8Ty(context_);
    case types::PrimitiveType::Kind::Short:
    case types::PrimitiveType::Kind::UShort:
      return llvm::Type::getInt16Ty(context_);
    case types::PrimitiveType::Kind::Int:
    case types::PrimitiveType::Kind::UInt:
    case types::PrimitiveType::Kind::Char:
      return llvm::Type::getInt32Ty(context_);
    case types::PrimitiveType::Kind::Long:
    case types::PrimitiveType::Kind::ULong:
      return llvm::Type::getInt64Ty(context_);
    case types::PrimitiveType::Kind::Float:
      return llvm::Type::getFloatTy(context_);
    case types::PrimitiveType::Kind::Double:
      return llvm::Type::getDoubleTy(context_);
    case types::PrimitiveType::Kind::Fp16:
      return llvm::Type::getHalfTy(context_);
    case types::PrimitiveType::Kind::Bf16:
      return llvm::Type::getBFloatTy(context_);
    }
    return nullptr;
  }
  if (auto *pointerType = dynamic_cast<types::PointerType *>(type.get())) {
    if (auto pointee = pointerType->getPointeeType()) {
      if (std::dynamic_pointer_cast<types::FunctionType>(pointee)) {
        return lower(pointee);
      }
    }
    if (!lower(pointerType->getPointeeType())) {
      return nullptr;
    }
    return llvm::PointerType::getUnqual(context_);
  }
  if (auto *referenceType = dynamic_cast<types::ReferenceType *>(type.get())) {
    if (!lower(referenceType->getBaseType())) {
      return nullptr;
    }
    return llvm::PointerType::getUnqual(context_);
  }
  if (auto *arrayType = dynamic_cast<types::ArrayType *>(type.get())) {
    llvm::Type *elementType = lower(arrayType->getElementType());
    if (!elementType) {
      return nullptr;
    }
    return llvm::ArrayType::get(elementType, arrayType->getSize());
  }
  if (auto *sliceType = dynamic_cast<types::SliceType *>(type.get())) {
    llvm::Type *elementType = lower(sliceType->getElementType());
    if (!elementType) {
      return nullptr;
    }
    return getOrCreateSliceType(elementType);
  }
  if (auto *tupleType = dynamic_cast<types::TupleType *>(type.get())) {
    std::vector<llvm::Type *> elementTypes;
    for (const auto &elementType : tupleType->getElementTypes()) {
      llvm::Type *llvmElementType = lower(elementType);
      if (!llvmElementType) {
        return nullptr;
      }
      elementTypes.push_back(llvmElementType);
    }
    return llvm::StructType::get(context_, elementTypes);
  }
  if (dynamic_cast<types::LiteralViewType *>(type.get())) {
    return getLiteralViewType();
  }
  if (auto *classType = dynamic_cast<types::ClassType *>(type.get())) {
    if (namedStructResolver_) {
      if (llvm::StructType *resolved = namedStructResolver_(classType->getName())) {
        return resolved;
      }
    }
    if (classType->getName() == "string") {
      return getLiteralViewType();
    }
    return nullptr;
  }
  if (auto *interfaceType =
          dynamic_cast<types::InterfaceType *>(type.get())) {
    return getOrCreateInterfaceFatType(interfaceType->getName());
  }
  if (auto *functionType = dynamic_cast<types::FunctionType *>(type.get())) {
    if (!lower(functionType->getReturnType())) {
      return nullptr;
    }
    for (const auto &paramType : functionType->getParameterTypes()) {
      if (!lower(paramType)) {
        return nullptr;
      }
    }
    return getOrCreateClosureType();
  }
  if (auto *unionType = dynamic_cast<types::UnionType *>(type.get())) {
    const auto &members = unionType->getMemberTypes();
    if (members.empty()) {
      return nullptr;
    }
    return lower(members.front());
  }
  return nullptr;
}

llvm::StructType *TypeLowering::getOrCreateInterfaceFatType(
    const std::string &interfaceName) {
  auto it = interfaceFatTypes_.find(interfaceName);
  if (it != interfaceFatTypes_.end()) {
    return it->second;
  }
  llvm::Type *ptrType = llvm::PointerType::getUnqual(context_);
  auto *fatType = llvm::StructType::create(
      context_, {ptrType, ptrType}, interfaceName + "__fat");
  interfaceFatTypes_[interfaceName] = fatType;
  return fatType;
}

llvm::StructType *TypeLowering::findInterfaceFatType(
    const std::string &interfaceName) const {
  auto it = interfaceFatTypes_.find(interfaceName);
  return it == interfaceFatTypes_.end() ? nullptr : it->second;
}

llvm::StructType *TypeLowering::getOrCreateSliceType(llvm::Type *elementType) {
  if (!elementType) {
    return nullptr;
  }
  auto existing = sliceTypesByElement_.find(elementType);
  if (existing != sliceTypesByElement_.end()) {
    return existing->second;
  }

  std::string suffix = "int";
  if (elementType->isIntegerTy(1)) {
    suffix = "bool";
  } else if (elementType->isIntegerTy(8)) {
    suffix = "byte";
  } else if (elementType->isIntegerTy(16)) {
    suffix = "short";
  } else if (elementType->isIntegerTy(32)) {
    suffix = "int";
  } else if (elementType->isIntegerTy(64)) {
    suffix = "long";
  } else if (elementType->isFloatTy()) {
    suffix = "float";
  } else if (elementType->isDoubleTy()) {
    suffix = "double";
  } else if (elementType->isPointerTy()) {
    suffix = "ptr";
  } else if (auto *structType = llvm::dyn_cast<llvm::StructType>(elementType)) {
    suffix = structType->hasName() ? structType->getName().str() : "struct";
    for (char &c : suffix) {
      if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
        c = '_';
      }
    }
  }

  std::string name = "Slice_" + suffix;
  if (sliceTypes_.find(name) != sliceTypes_.end()) {
    name += "_" + std::to_string(sliceTypes_.size());
  }
  llvm::StructType *sliceType = llvm::StructType::create(
      context_,
      {llvm::PointerType::getUnqual(context_),
       llvm::Type::getInt64Ty(context_)},
      name);
  sliceTypes_[name] = sliceType;
  sliceTypesByElement_[elementType] = sliceType;
  sliceElementTypes_[sliceType] = elementType;
  return sliceType;
}

llvm::Type *TypeLowering::getSliceElementType(llvm::StructType *sliceType) {
  if (!sliceType) {
    return nullptr;
  }
  auto it = sliceElementTypes_.find(sliceType);
  if (it != sliceElementTypes_.end()) {
    return it->second;
  }
  return nullptr;
}

bool TypeLowering::isSliceStructType(llvm::Type *type) const {
  auto *structType = llvm::dyn_cast_or_null<llvm::StructType>(type);
  if (!structType) {
    return false;
  }
  if (sliceElementTypes_.find(structType) != sliceElementTypes_.end()) {
    return true;
  }
  if (!structType->hasName()) {
    return false;
  }
  return structType->getName().str().rfind("Slice_", 0) == 0;
}

llvm::Type *TypeLowering::getLiteralViewType() {
  if (literalViewType_) {
    return literalViewType_;
  }
  std::vector<llvm::Type *> fields;
  fields.push_back(
      llvm::PointerType::get(llvm::Type::getInt8Ty(context_), 0));
  fields.push_back(llvm::Type::getInt64Ty(context_));
  literalViewType_ = llvm::StructType::create(context_, fields, "literalview");
  return literalViewType_;
}

llvm::StructType *TypeLowering::getOrCreateClosureType() {
  if (closureType_) {
    return closureType_;
  }
  llvm::Type *ptrType = llvm::PointerType::getUnqual(context_);
  closureType_ = llvm::StructType::create(context_, {ptrType, ptrType}, "c_hat_closure");
  return closureType_;
}

} // namespace llvm_codegen
} // namespace c_hat