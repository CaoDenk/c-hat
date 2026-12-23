#include <catch2/catch_test_macros.hpp>

#include "llvm/TypeLowering.h"
#include "types/EnumType.h"
#include "types/TypeFactory.h"
#include "types/UnionType.h"

#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Type.h>

#include <memory>

using c_hat::llvm_codegen::TypeLowering;
using c_hat::types::PrimitiveType;
using c_hat::types::Type;
using c_hat::types::TypeFactory;

TEST_CASE("TypeLowering: primitives and readonly erasure",
          "[llvm][type-lowering]") {
  llvm::LLVMContext context;
  TypeLowering lowering(context);

  REQUIRE(lowering.lower(TypeFactory::getPrimitiveType(
              PrimitiveType::Kind::Void))->isVoidTy());
  REQUIRE(lowering.lower(TypeFactory::getPrimitiveType(
              PrimitiveType::Kind::Bool))->isIntegerTy(1));
  REQUIRE(lowering.lower(TypeFactory::getPrimitiveType(
              PrimitiveType::Kind::Byte))->isIntegerTy(8));
  REQUIRE(lowering.lower(TypeFactory::getPrimitiveType(
              PrimitiveType::Kind::Short))->isIntegerTy(16));
  REQUIRE(lowering.lower(TypeFactory::getPrimitiveType(
              PrimitiveType::Kind::Int))->isIntegerTy(32));
  REQUIRE(lowering.lower(TypeFactory::getPrimitiveType(
              PrimitiveType::Kind::UInt))->isIntegerTy(32));
  REQUIRE(lowering.lower(TypeFactory::getPrimitiveType(
              PrimitiveType::Kind::Long))->isIntegerTy(64));
  REQUIRE(lowering.lower(TypeFactory::getPrimitiveType(
              PrimitiveType::Kind::Float))->isFloatTy());
  REQUIRE(lowering.lower(TypeFactory::getPrimitiveType(
              PrimitiveType::Kind::Double))->isDoubleTy());

  auto readonlyInt = TypeFactory::getReadonlyType(
      TypeFactory::getPrimitiveType(PrimitiveType::Kind::Int));
  REQUIRE(lowering.lower(readonlyInt)->isIntegerTy(32));
  REQUIRE(lowering.lower(nullptr) == nullptr);
}

TEST_CASE("TypeLowering: aggregates, pointers, nullable and tuples",
          "[llvm][type-lowering]") {
  llvm::LLVMContext context;
  TypeLowering lowering(context);
  auto intType = TypeFactory::getPrimitiveType(PrimitiveType::Kind::Int);
  auto doubleType = TypeFactory::getPrimitiveType(PrimitiveType::Kind::Double);

  auto *arrayTy = llvm::dyn_cast<llvm::ArrayType>(
      lowering.lower(TypeFactory::getArrayType(intType, 3)));
  REQUIRE(arrayTy != nullptr);
  REQUIRE(arrayTy->getNumElements() == 3);
  REQUIRE(arrayTy->getElementType()->isIntegerTy(32));

  // 引用与指针在 LLVM 层统一是不透明指针（固定为 ptr）。
  REQUIRE(lowering.lower(TypeFactory::getPointerType(intType))->isPointerTy());
  REQUIRE(lowering.lower(TypeFactory::getReferenceType(intType))
              ->isPointerTy());

  // 可空类型：{ 基础类型, i1 }。
  auto *nullable =
      llvm::dyn_cast<llvm::StructType>(lowering.lower(
          TypeFactory::getNullableType(intType)));
  REQUIRE(nullable != nullptr);
  REQUIRE(nullable->getNumElements() == 2);
  REQUIRE(nullable->getElementType(0)->isIntegerTy(32));
  REQUIRE(nullable->getElementType(1)->isIntegerTy(1));

  auto *tuple = llvm::dyn_cast<llvm::StructType>(lowering.lower(
      TypeFactory::getTupleType({intType, doubleType})));
  REQUIRE(tuple != nullptr);
  REQUIRE(tuple->getNumElements() == 2);
  REQUIRE(tuple->getElementType(0)->isIntegerTy(32));
  REQUIRE(tuple->getElementType(1)->isDoubleTy());

  // 函数值/闭包统一 ABI：{ fnptr, envptr }。
  auto *closure = llvm::dyn_cast<llvm::StructType>(lowering.lower(
      TypeFactory::getFunctionType(intType, {intType, doubleType})));
  REQUIRE(closure != nullptr);
  REQUIRE(closure->getNumElements() == 2);
  REQUIRE(closure->getElementType(0)->isPointerTy());
  REQUIRE(closure->getElementType(1)->isPointerTy());
  REQUIRE(lowering.lower(std::make_shared<c_hat::types::EnumType>("Color"))
              ->isIntegerTy(32));
  REQUIRE(lowering.lower(std::make_shared<c_hat::types::UnionType>(
              std::vector<std::shared_ptr<Type>>{intType, doubleType}))
              ->isIntegerTy(32));
}

TEST_CASE("TypeLowering: slice/interface/literalview layouts are cached",
          "[llvm][type-lowering]") {
  llvm::LLVMContext context;
  TypeLowering lowering(context);
  auto intType = TypeFactory::getPrimitiveType(PrimitiveType::Kind::Int);

  llvm::Type *intLowered = lowering.lower(intType);
  auto *slice = lowering.getOrCreateSliceType(intLowered);
  REQUIRE(slice != nullptr);
  REQUIRE(slice->getNumElements() == 2);
  REQUIRE(slice->getElementType(0)->isPointerTy());
  REQUIRE(slice->getElementType(1)->isIntegerTy(64));
  // 同一元素类型复用同一结构体，并可按结构体反查元素类型。
  REQUIRE(lowering.getOrCreateSliceType(intLowered) == slice);
  REQUIRE(lowering.getSliceElementType(slice) == intLowered);
  REQUIRE(lowering.isSliceStructType(slice));
  REQUIRE_FALSE(lowering.isSliceStructType(intLowered));
  // 语义切片类型走同一缓存。
  REQUIRE(lowering.lower(TypeFactory::getSliceType(intType)) == slice);
  // 元素类型缺失时不再回落 int32。
  REQUIRE(lowering.getOrCreateSliceType(nullptr) == nullptr);

  auto *fat = lowering.lower(TypeFactory::getInterfaceType("Shape"));
  REQUIRE(fat->isStructTy());
  REQUIRE(lowering.findInterfaceFatType("Shape") == fat);
  REQUIRE(lowering.findInterfaceFatType("Missing") == nullptr);
  REQUIRE(lowering.getOrCreateInterfaceFatType("Shape") == fat);

  auto *lv = llvm::dyn_cast<llvm::StructType>(
      lowering.lower(TypeFactory::getLiteralViewType()));
  REQUIRE(lv != nullptr);
  REQUIRE(lv->getNumElements() == 2);
  REQUIRE(lv->getElementType(1)->isIntegerTy(64));
  REQUIRE(lowering.getLiteralViewType() == lv);
  REQUIRE(lowering.lower(TypeFactory::getClassType("string")) == lv);
}

TEST_CASE("TypeLowering: named class resolver and unknown types",
          "[llvm][type-lowering]") {
  llvm::LLVMContext context;
  TypeLowering lowering(context);

  // 未注册 resolver / 找不到具名类型：返回 nullptr，不回落 int32。
  REQUIRE(lowering.lower(TypeFactory::getClassType("Point")) == nullptr);
  REQUIRE(lowering.lower(TypeFactory::getClassType("Missing")) == nullptr);

  auto *point = llvm::StructType::create(
      context, {llvm::Type::getInt32Ty(context),
                llvm::Type::getInt32Ty(context)},
      "Point");
  lowering.setNamedStructResolver(
      [point](const std::string &name) -> llvm::StructType * {
        return name == "Point" ? point : nullptr;
      });
  REQUIRE(lowering.lower(TypeFactory::getClassType("Point")) == point);
  REQUIRE(lowering.lower(TypeFactory::getClassType("Missing")) == nullptr);

  // 未知/未支持的语义类型返回 nullptr，由调用方报错。
  auto *generic = lowering.lower(TypeFactory::getGenericType(
      "Box", {TypeFactory::getPrimitiveType(PrimitiveType::Kind::Int)}));
  REQUIRE(generic == nullptr);
}