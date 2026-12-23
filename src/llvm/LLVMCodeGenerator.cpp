#include "LLVMCodeGenerator.h"
#include "../Diagnostics.h"
#include "../ast/AstClone.h"
#include "../semantic/TypeMetadata.h"
#include "../types/Types.h"
#include <cctype>
#include <ctime>
#include <functional>
#include <iostream>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Type.h>
#include <stdexcept>

namespace c_hat {
namespace llvm_codegen {

// if/循环/match 分支的不带花括号子语句在 C26 defer 语义下也是一个块：
// 子语句里的 defer 绑定到该子语句结束，而不是漂到函数级。
std::unique_ptr<ast::Statement>
wrapSubstatementScope(std::unique_ptr<ast::Statement> stmt) {
  if (!stmt || dynamic_cast<ast::CompoundStmt *>(stmt.get())) {
    return stmt;
  }
  std::vector<std::unique_ptr<ast::Node>> statements;
  statements.push_back(std::move(stmt));
  return std::make_unique<ast::CompoundStmt>(std::move(statements));
}

namespace {
// 具名变参 pack 方法原型：等待语义层在调用点单态化后插入宿主成员向量，
// codegen 跳过原始声明，只生成具体化后的副本。
bool hasReflectableAttribute(const ast::ClassDecl *classDecl) {
  if (!classDecl) {
    return false;
  }
  for (const auto &attr : classDecl->attributes) {
    if (attr && attr->name == "Reflectable") {
      return true;
    }
  }
  return false;
}

bool isUnspecializedPackFunction(const ast::FunctionDecl *func) {
  if (!func || func->params.empty()) {
    return false;
  }
  auto *lastParam =
      dynamic_cast<ast::Parameter *>(func->params.back().get());
  return lastParam && lastParam->isVariadic && !lastParam->name.empty() &&
         lastParam->type != nullptr;
}

// 标量数值转换：整数/浮点互转、int 宽度调整，以及 float/double 之间的 fpext/fptrunc。
llvm::Value *coerceScalarNumericType(llvm::Value *value, llvm::Type *targetType,
                                     llvm::IRBuilder<> &builder,
                                     const char *name) {
  if (!value || !targetType || value->getType() == targetType) {
    return value;
  }
  llvm::Type *sourceType = value->getType();
  if (targetType->isFloatingPointTy() && sourceType->isIntegerTy()) {
    return builder.CreateSIToFP(value, targetType, name);
  }
  if (targetType->isIntegerTy() && sourceType->isFloatingPointTy()) {
    return builder.CreateFPToSI(value, targetType, name);
  }
  if (targetType->isFloatingPointTy() && sourceType->isFloatingPointTy()) {
    if (targetType->getPrimitiveSizeInBits() >
        sourceType->getPrimitiveSizeInBits()) {
      return builder.CreateFPExt(value, targetType, name);
    }
    if (targetType->getPrimitiveSizeInBits() <
        sourceType->getPrimitiveSizeInBits()) {
      return builder.CreateFPTrunc(value, targetType, name);
    }
    return value;
  }
  if (targetType->isIntegerTy() && sourceType->isIntegerTy()) {
    return builder.CreateIntCast(value, targetType, true, name);
  }
  return value;
}

void collectLabelScopeDepths(
    ast::Statement *stmt, std::vector<int> &scopeStack,
    std::unordered_map<std::string, std::vector<int>> &out,
    std::unordered_map<const ast::Statement *, int> &scopeIds,
    int &nextId) {
  if (!stmt) {
    return;
  }
  if (auto *compound = dynamic_cast<ast::CompoundStmt *>(stmt)) {
    auto it = scopeIds.find(compound);
    int id = 0;
    if (it == scopeIds.end()) {
      id = nextId++;
      scopeIds.emplace(compound, id);
    } else {
      id = it->second;
    }
    scopeStack.push_back(id);
    for (auto &node : compound->statements) {
      if (auto *child = dynamic_cast<ast::Statement *>(node.get())) {
        collectLabelScopeDepths(child, scopeStack, out, scopeIds, nextId);
      }
    }
    scopeStack.pop_back();
    return;
  }
  if (auto *label = dynamic_cast<ast::LabelStmt *>(stmt)) {
    out[label->label] = scopeStack;
    return;
  }
  if (auto *ifStmt = dynamic_cast<ast::IfStmt *>(stmt)) {
    collectLabelScopeDepths(ifStmt->thenBranch.get(), scopeStack, out,
                            scopeIds, nextId);
    collectLabelScopeDepths(ifStmt->elseBranch.get(), scopeStack, out,
                            scopeIds, nextId);
    return;
  }
  if (auto *whileStmt = dynamic_cast<ast::WhileStmt *>(stmt)) {
    collectLabelScopeDepths(whileStmt->body.get(), scopeStack, out, scopeIds,
                            nextId);
    return;
  }
  if (auto *doWhile = dynamic_cast<ast::DoWhileStmt *>(stmt)) {
    collectLabelScopeDepths(doWhile->body.get(), scopeStack, out, scopeIds,
                            nextId);
    return;
  }
  if (auto *forStmt = dynamic_cast<ast::ForStmt *>(stmt)) {
    collectLabelScopeDepths(forStmt->body.get(), scopeStack, out, scopeIds,
                            nextId);
    return;
  }
  if (auto *tryStmt = dynamic_cast<ast::TryStmt *>(stmt)) {
    collectLabelScopeDepths(tryStmt->tryBlock.get(), scopeStack, out,
                            scopeIds, nextId);
    for (const auto &catchStmt : tryStmt->catchStmts) {
      if (catchStmt) {
        collectLabelScopeDepths(catchStmt->body.get(), scopeStack, out,
                                scopeIds, nextId);
      }
    }
    return;
  }
  if (auto *matchStmt = dynamic_cast<ast::MatchStmt *>(stmt)) {
    for (const auto &arm : matchStmt->arms) {
      if (arm) {
        collectLabelScopeDepths(arm->body.get(), scopeStack, out, scopeIds,
                                nextId);
      }
    }
    return;
  }
}

void collectDeferPositionInfo(
    ast::Statement *stmt, int &counter,
    std::unordered_map<const ast::GotoStmt *, int> &gotoPositions,
    std::unordered_map<std::string, int> &labelPositions,
    std::unordered_map<const ast::DeferStmt *, std::pair<int, int>>
        &deferScopeRanges,
    std::unordered_map<const ast::VariableStmt *, std::pair<int, int>>
        &variableScopeRanges) {
  struct Frame {
    int end = -1;
    std::vector<const ast::DeferStmt *> defers;
    std::vector<const ast::VariableStmt *> variables;
  };
  std::vector<Frame> frames;
  auto visit = [&](auto &&self, ast::Statement *s) -> void {
    if (!s) {
      return;
    }
    const int pos = counter++;
    if (auto *label = dynamic_cast<ast::LabelStmt *>(s)) {
      labelPositions[label->label] = pos;
      return;
    }
    if (auto *gotoStmt = dynamic_cast<ast::GotoStmt *>(s)) {
      gotoPositions[gotoStmt] = pos;
      return;
    }
    if (auto *deferStmt = dynamic_cast<ast::DeferStmt *>(s)) {
      if (deferStmt->body) {
        self(self, deferStmt->body.get());
      }
      const int scopeStart = counter;
      deferScopeRanges[deferStmt] = {scopeStart, scopeStart};
      if (!frames.empty()) {
        frames.back().defers.push_back(deferStmt);
      }
      return;
    }
    if (auto *varStmt = dynamic_cast<ast::VariableStmt *>(s)) {
      variableScopeRanges[varStmt] = {pos, pos};
      if (!frames.empty()) {
        frames.back().variables.push_back(varStmt);
      }
      return;
    }
    if (auto *compound = dynamic_cast<ast::CompoundStmt *>(s)) {
      frames.push_back({});
      for (auto &node : compound->statements) {
        if (auto *child = dynamic_cast<ast::Statement *>(node.get())) {
          self(self, child);
        }
      }
      Frame frame = std::move(frames.back());
      frames.pop_back();
      frame.end = counter;
      for (const ast::DeferStmt *deferStmt : frame.defers) {
        auto it = deferScopeRanges.find(deferStmt);
        if (it != deferScopeRanges.end()) {
          it->second.second = frame.end;
        }
      }
      for (const ast::VariableStmt *varStmt : frame.variables) {
        auto it = variableScopeRanges.find(varStmt);
        if (it != variableScopeRanges.end()) {
          it->second.second = frame.end;
        }
      }
      return;
    }
    if (auto *ifStmt = dynamic_cast<ast::IfStmt *>(s)) {
      self(self, ifStmt->thenBranch.get());
      self(self, ifStmt->elseBranch.get());
      return;
    }
    if (auto *whileStmt = dynamic_cast<ast::WhileStmt *>(s)) {
      self(self, whileStmt->body.get());
      return;
    }
    if (auto *doWhile = dynamic_cast<ast::DoWhileStmt *>(s)) {
      self(self, doWhile->body.get());
      return;
    }
    if (auto *forStmt = dynamic_cast<ast::ForStmt *>(s)) {
      self(self, forStmt->body.get());
      return;
    }
    if (auto *tryStmt = dynamic_cast<ast::TryStmt *>(s)) {
      self(self, tryStmt->tryBlock.get());
      for (const auto &catchStmt : tryStmt->catchStmts) {
        if (catchStmt) {
          self(self, catchStmt->body.get());
        }
      }
      return;
    }
    if (auto *catchStmt = dynamic_cast<ast::CatchStmt *>(s)) {
      self(self, catchStmt->body.get());
      return;
    }
    if (auto *matchStmt = dynamic_cast<ast::MatchStmt *>(s)) {
      for (const auto &arm : matchStmt->arms) {
        if (arm) {
          self(self, arm->body.get());
        }
      }
      return;
    }
  };
  visit(visit, stmt);
}
} // namespace

namespace {

llvm::GlobalVariable *getOrCreateGlobal(llvm::Module *module, const char *name,
                                        llvm::Type *type,
                                        llvm::Constant *initializer) {
  if (auto *existing = module->getNamedGlobal(name)) {
    return existing;
  }
  return new llvm::GlobalVariable(*module, type, false,
                                  llvm::GlobalValue::InternalLinkage,
                                  initializer, name);
}

llvm::GlobalVariable *getExceptionStructStorageGlobal(llvm::Module *module) {
  constexpr uint64_t kExceptionStructCapacity = 4096;
  llvm::Type *bufferType = llvm::ArrayType::get(
      llvm::Type::getInt8Ty(module->getContext()), kExceptionStructCapacity);
  llvm::GlobalVariable *global = getOrCreateGlobal(
      module, "c_hat_exception_struct_storage", bufferType,
      llvm::Constant::getNullValue(bufferType));
  global->setAlignment(llvm::Align(16));
  return global;
}

llvm::GlobalVariable *getExceptionValueGlobal(llvm::Module *module) {
  return getOrCreateGlobal(
      module, "c_hat_exception_value",
      llvm::Type::getInt64Ty(module->getContext()),
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(module->getContext()), 0));
}

llvm::GlobalVariable *getExceptionTypeGlobal(llvm::Module *module) {
  return getOrCreateGlobal(
      module, "c_hat_exception_type",
      llvm::Type::getInt64Ty(module->getContext()),
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(module->getContext()), 0));
}

llvm::GlobalVariable *getExceptionVTableGlobal(llvm::Module *module) {
  return getOrCreateGlobal(module, "ch_exception_vtable",
                           llvm::PointerType::getUnqual(module->getContext()),
                           llvm::ConstantPointerNull::get(
                               llvm::PointerType::getUnqual(
                                   module->getContext())));
}

llvm::GlobalVariable *getExceptionHandlerGlobal(llvm::Module *module) {
  return getOrCreateGlobal(
      module, "c_hat_exception_handler",
      llvm::PointerType::getUnqual(module->getContext()),
      llvm::ConstantPointerNull::get(
          llvm::PointerType::getUnqual(module->getContext())));
}

// 异常展开状态：throw 把异常交给 handler / SEH 之前置 true，匹配到 catch
// 进入 catch 体时复位。展开期间 defer/析构再抛异常会看到它为 true，直接
// terminate（不允许二次异常），两个后端用同一套判定。
llvm::GlobalVariable *getExceptionUnwindingGlobal(llvm::Module *module) {
  return getOrCreateGlobal(
      module, "c_hat_exception_unwinding",
      llvm::Type::getInt1Ty(module->getContext()),
      llvm::ConstantInt::getFalse(module->getContext()));
}

// 把任意标量压成 i64，存进全局异常槽。
// 递归检查语句树中是否包含 defer。只有包含 defer 的函数才需要安装
// 函数级 setjmp 清理帧，避免给所有函数增加开销。
bool statementContainsDefer(const ast::Statement *stmt) {
  if (!stmt) {
    return false;
  }
  switch (stmt->getType()) {
  case ast::NodeType::DeferStmt:
    return true;
  case ast::NodeType::CompoundStmt: {
    auto *compound = static_cast<const ast::CompoundStmt *>(stmt);
    for (const auto &node : compound->statements) {
      if (auto *child = dynamic_cast<const ast::Statement *>(node.get())) {
        if (statementContainsDefer(child)) {
          return true;
        }
      }
    }
    return false;
  }
  case ast::NodeType::IfStmt: {
    auto *ifStmt = static_cast<const ast::IfStmt *>(stmt);
    return statementContainsDefer(ifStmt->thenBranch.get()) ||
           statementContainsDefer(ifStmt->elseBranch.get());
  }
  case ast::NodeType::WhileStmt: {
    auto *whileStmt = static_cast<const ast::WhileStmt *>(stmt);
    return statementContainsDefer(whileStmt->body.get());
  }
  case ast::NodeType::DoWhileStmt: {
    auto *doWhile = static_cast<const ast::DoWhileStmt *>(stmt);
    return statementContainsDefer(doWhile->body.get());
  }
  case ast::NodeType::ForStmt: {
    auto *forStmt = static_cast<const ast::ForStmt *>(stmt);
    return statementContainsDefer(forStmt->body.get());
  }
  case ast::NodeType::MatchStmt: {
    auto *matchStmt = static_cast<const ast::MatchStmt *>(stmt);
    for (const auto &arm : matchStmt->arms) {
      if (arm && statementContainsDefer(arm->body.get())) {
        return true;
      }
    }
    return false;
  }
  case ast::NodeType::TryStmt: {
    auto *tryStmt = static_cast<const ast::TryStmt *>(stmt);
    if (statementContainsDefer(tryStmt->tryBlock.get())) {
      return true;
    }
    for (const auto &catchStmt : tryStmt->catchStmts) {
      if (catchStmt && statementContainsDefer(catchStmt->body.get())) {
        return true;
      }
    }
    return false;
  }
  default:
    return false;
  }
}

llvm::Value *toExceptionWord(llvm::IRBuilder<> *builder, llvm::Value *value) {
  llvm::Type *i64Ty = builder->getInt64Ty();
  llvm::Type *ty = value->getType();
  if (ty->isIntegerTy()) {
    unsigned bits = ty->getIntegerBitWidth();
    if (bits < 64) {
      return builder->CreateZExt(value, i64Ty, "exc.zext");
    }
    if (bits > 64) {
      return builder->CreateTrunc(value, i64Ty, "exc.trunc");
    }
    return value;
  }
  if (ty->isPointerTy()) {
    return builder->CreatePtrToInt(value, i64Ty, "exc.ptrtoint");
  }
  if (ty->isFloatTy()) {
    llvm::Value *asInt =
        builder->CreateBitCast(value, builder->getInt32Ty(), "exc.f32bits");
    return builder->CreateZExt(asInt, i64Ty, "exc.zext");
  }
  if (ty->isDoubleTy()) {
    return builder->CreateBitCast(value, i64Ty, "exc.f64bits");
  }
  // 结构体等：保存到临时槽，传地址（catch 侧只能按指针/整数处理）。
  llvm::AllocaInst *slot =
      builder->CreateAlloca(ty, nullptr, "exc.struct.slot");
  builder->CreateStore(value, slot);
  return builder->CreatePtrToInt(slot, i64Ty, "exc.ptrtoint");
}

// 把任意标量条件转换成 i1，避免对 double/pointer 使用 ICmp。
llvm::Value *toBoolean(llvm::IRBuilder<> *builder, llvm::Value *value,
                       const char *name) {
  if (!value) {
    return nullptr;
  }
  llvm::Type *type = value->getType();
  if (type->isIntegerTy(1)) {
    return value;
  }
  if (type->isFloatingPointTy()) {
    return builder->CreateFCmpONE(
        value, llvm::ConstantFP::get(type, 0.0), name);
  }
  if (type->isIntegerTy()) {
    return builder->CreateICmpNE(
        value, llvm::ConstantInt::get(type, 0), name);
  }
  if (type->isPointerTy()) {
    return builder->CreateICmpNE(
        value, llvm::ConstantPointerNull::get(
                   llvm::cast<llvm::PointerType>(type)),
        name);
  }
  return value;
}

llvm::Value *fromExceptionWord(llvm::IRBuilder<> *builder,
                               llvm::Value *word, llvm::Type *targetTy) {
  if (targetTy->isIntegerTy()) {
    unsigned bits = targetTy->getIntegerBitWidth();
    if (bits < 64) {
      return builder->CreateTrunc(word, targetTy, "exc.trunc");
    }
    return word;
  }
  if (targetTy->isPointerTy()) {
    return builder->CreateIntToPtr(word, targetTy, "exc.inttoptr");
  }
  if (targetTy->isFloatTy()) {
    llvm::Value *asInt =
        builder->CreateTrunc(word, builder->getInt32Ty(), "exc.trunc");
    return builder->CreateBitCast(asInt, targetTy, "exc.f32");
  }
  if (targetTy->isDoubleTy()) {
    return builder->CreateBitCast(word, targetTy, "exc.f64");
  }
  if (targetTy->isStructTy() || targetTy->isArrayTy()) {
    llvm::Type *ptrTy = llvm::PointerType::getUnqual(builder->getContext());
    llvm::Value *ptr =
        builder->CreateIntToPtr(word, ptrTy, "exc.aggregate.ptr");
    return builder->CreateLoad(targetTy, ptr, "exc.aggregate.load");
  }
  return llvm::Constant::getNullValue(targetTy);
}

} // namespace

LLVMCodeGenerator::LLVMCodeGenerator(const std::string &moduleName)
    : generator_(moduleName), typeLowering_(*generator_.getContext()) {
  typeLowering_.setNamedStructResolver(
      [this](const std::string &name) -> llvm::StructType * {
        auto it = structTypes_.find(name);
        return it == structTypes_.end() ? nullptr : it->second;
      });
}

void LLVMCodeGenerator::collectInterfaceInfo(ast::Program &program) {
  std::unordered_map<std::string, ast::InterfaceDecl *> interfaceDecls;
  for (auto &decl : program.declarations) {
    if (auto *interfaceDecl =
            dynamic_cast<ast::InterfaceDecl *>(decl.get())) {
      interfaceDecls[interfaceDecl->name] = interfaceDecl;
      interfaceNames_.insert(interfaceDecl->name);
      interfaceBaseNames_[interfaceDecl->name] =
          interfaceDecl->baseInterfaces;
    }
  }

  // 所有类方法数作为类虚方法槽位的保守上界，接口槽位从其后开始，
  // 使不同实现类的同一接口方法拥有相同槽位。
  unsigned classMethodUpperBound = 0;
  for (auto &decl : program.declarations) {
    if (auto *classDecl = dynamic_cast<ast::ClassDecl *>(decl.get())) {
      for (auto &member : classDecl->members) {
        if (auto *funcDecl = dynamic_cast<ast::FunctionDecl *>(member.get())) {
          if (!funcDecl->isStatic) {
            ++classMethodUpperBound;
          }
        }
      }
    }
  }
  interfaceBaseSlot_ = classMethodUpperBound;

  std::function<void(const std::string &, std::unordered_set<std::string> &)>
      addInterfaceMethods = [&](const std::string &interfaceName,
                                std::unordered_set<std::string> &visiting) {
        auto it = interfaceDecls.find(interfaceName);
        if (it == interfaceDecls.end() || !visiting.insert(interfaceName).second) {
          return;
        }
        for (const auto &baseName : it->second->baseInterfaces) {
          addInterfaceMethods(baseName, visiting);
          auto baseMethodsIt = interfaceMethodParamTypes_.find(baseName);
          if (baseMethodsIt != interfaceMethodParamTypes_.end()) {
            auto &currentMethods = interfaceMethodParamTypes_[interfaceName];
            for (const auto &[methodName, methodParams] :
                 baseMethodsIt->second) {
              currentMethods.emplace(methodName, methodParams);
            }
          }
        }
        for (auto &member : it->second->members) {
          if (auto *funcDecl =
                  dynamic_cast<ast::FunctionDecl *>(member.get())) {
            std::vector<std::shared_ptr<types::Type>> paramTypes;
            if (semanticModel_) {
              for (auto &paramNode : funcDecl->params) {
                if (auto *param = dynamic_cast<ast::Parameter *>(
                        paramNode.get())) {
                  paramTypes.push_back(
                      semanticModel_->getTypeNodeType(param->type.get()));
                } else {
                  paramTypes.push_back(nullptr);
                }
              }
            }
            interfaceMethodParamTypes_[interfaceName][funcDecl->name] =
                std::move(paramTypes);
            if (interfaceMethodSlots_.count(funcDecl->name) == 0) {
              interfaceMethodSlots_[funcDecl->name] =
                  static_cast<unsigned>(interfaceMethods_.size());
              interfaceMethods_.push_back(funcDecl->name);
            }
          }
        }
      };

  for (auto &decl : program.declarations) {
    if (auto *interfaceDecl =
            dynamic_cast<ast::InterfaceDecl *>(decl.get())) {
      std::unordered_set<std::string> visiting;
      addInterfaceMethods(interfaceDecl->name, visiting);
    }
  }
}

int LLVMCodeGenerator::exceptionClassTag(const std::string &name) const {
  uint32_t hash = 2166136261u;
  for (unsigned char ch : name) {
    hash ^= ch;
    hash *= 16777619u;
  }
  return static_cast<int>((hash & 0x3fffffffu) | 0x40000000u);
}

int LLVMCodeGenerator::exceptionPointerTag(const std::string &name) const {
  uint32_t hash = 2166136261u;
  hash ^= 20u;
  hash *= 16777619u;
  hash ^= static_cast<uint32_t>(exceptionClassTag(name));
  hash *= 16777619u;
  return static_cast<int>((hash & 0x3fffffffu) | 0x40000000u);
}

bool LLVMCodeGenerator::classIsSubclass(const std::string &derived,
                                        const std::string &base) const {
  if (derived == base) {
    return true;
  }
  auto it = classBaseNames_.find(derived);
  if (it == classBaseNames_.end() || it->second.empty() ||
      interfaceNames_.count(it->second) > 0) {
    return false;
  }
  return classIsSubclass(it->second, base);
}

bool LLVMCodeGenerator::interfaceExtends(const std::string &derived,
                                         const std::string &base) const {
  if (derived == base) {
    return true;
  }
  auto it = interfaceBaseNames_.find(derived);
  if (it == interfaceBaseNames_.end()) {
    return false;
  }
  for (const auto &parent : it->second) {
    if (interfaceExtends(parent, base)) {
      return true;
    }
  }
  return false;
}

bool LLVMCodeGenerator::classHasInterface(
    const std::string &className, const std::string &interfaceName) const {
  auto it = classImplementedInterfaces_.find(className);
  if (it != classImplementedInterfaces_.end()) {
    for (const auto &iface : it->second) {
      if (interfaceExtends(iface, interfaceName)) {
        return true;
      }
    }
  }
  auto baseIt = classBaseNames_.find(className);
  if (baseIt != classBaseNames_.end() && !baseIt->second.empty() &&
      interfaceNames_.count(baseIt->second) == 0) {
    return classHasInterface(baseIt->second, interfaceName);
  }
  return false;
}

std::vector<int> LLVMCodeGenerator::exceptionTagsForCatch(
    const ast::CatchStmt &catchStmt) const {
  std::vector<int> tags;
  if (catchStmt.catchTag == 0) {
    return tags;
  }
  tags.push_back(catchStmt.catchTag);
  if (catchStmt.exceptionTypeName.empty()) {
    return tags;
  }

  auto tagFor = [&](const std::string &name) {
    return catchStmt.exceptionTypeIsPointer ? exceptionPointerTag(name)
                                            : exceptionClassTag(name);
  };
  auto addTag = [&](int tag) {
    if (std::find(tags.begin(), tags.end(), tag) == tags.end()) {
      tags.push_back(tag);
    }
  };

  if (catchStmt.exceptionTypeIsInterface) {
    for (const auto &[className, _] : classBaseNames_) {
      if (classHasInterface(className, catchStmt.exceptionTypeName)) {
        addTag(tagFor(className));
      }
    }
    for (const auto &interfaceName : interfaceNames_) {
      if (interfaceExtends(interfaceName, catchStmt.exceptionTypeName)) {
        addTag(tagFor(interfaceName));
      }
    }
  } else {
    for (const auto &[className, _] : classBaseNames_) {
      if (classIsSubclass(className, catchStmt.exceptionTypeName)) {
        addTag(tagFor(className));
      }
    }
  }
  return tags;
}

std::vector<std::string> LLVMCodeGenerator::exceptionClassNamesForCatch(
    const ast::CatchStmt &catchStmt) const {
  std::vector<std::string> names;
  if (catchStmt.exceptionTypeName.empty()) {
    return names;
  }
  if (catchStmt.exceptionTypeIsInterface) {
    for (const auto &[className, _] : classBaseNames_) {
      if (classHasInterface(className, catchStmt.exceptionTypeName)) {
        names.push_back(className);
      }
    }
  } else {
    for (const auto &[className, _] : classBaseNames_) {
      if (classIsSubclass(className, catchStmt.exceptionTypeName)) {
        names.push_back(className);
      }
    }
  }
  return names;
}

void LLVMCodeGenerator::generate(std::unique_ptr<ast::Program> program) {
  // SEH 后端打开异步展开（等价于 MSVC /EHa）：LLVM 会把每个基本块里可能
  // 出错指令的 IP 区间映射到状态表（llvm.seh.try.begin/end 维护状态），
  // 访问违例、除零这类非 call 触发的硬件异常才能走到 landing pad。
  if (sehExceptionModel_) {
    module()->addModuleFlag(llvm::Module::Warning, "eh-asynch", 1);
  }
  collectInterfaceInfo(*program);

  // 先添加内置类型 literalview 到 structTypes_
  structTypes_["literalview"] =
      static_cast<llvm::StructType *>(getLiteralViewType());
  // 添加 literalview 的成员信息
  std::unordered_map<std::string, unsigned> literalViewInfo;
  literalViewInfo["ptr"] = 0;
  literalViewInfo["len"] = 1;
  structInfo_["literalview"] = literalViewInfo;

  // 先处理类型声明（不处理 VariableDecl）；成员函数体延迟生成。
  deferMemberBodies_ = true;
  for (auto &decl : program->declarations) {
    ast::NodeType type = decl->getType();
    if (type == ast::NodeType::StructDecl) {
      auto *structDecl = static_cast<ast::StructDecl *>(decl.get());
      if (!structDecl->templateParams.empty()) {
        continue; // 泛型声明由语义层单态化后追加的副本生成
      }
      generateDeclaration(std::move(decl));
    } else if (type == ast::NodeType::ClassDecl) {
      auto *classDecl = static_cast<ast::ClassDecl *>(decl.get());
      if (!classDecl->templateParams.empty()) {
        continue;
      }
      generateDeclaration(std::move(decl));
    } else if (type == ast::NodeType::TypeAliasDecl ||
        type == ast::NodeType::InterfaceDecl) {
      generateDeclaration(std::move(decl));
    } else if (type == ast::NodeType::EnumDecl) {
      // 收集枚举类型名，并生成 Color_Green 形式的全局常量。
      auto *enumDecl = static_cast<ast::EnumDecl *>(decl.get());
      enumTypes_.insert(enumDecl->name);
      generateEnumDecl(std::unique_ptr<ast::EnumDecl>(
          static_cast<ast::EnumDecl *>(decl.release())));
    }
  }

  deferMemberBodies_ = false;

  // 生成顶层变量（全局变量）。
  for (auto &decl : program->declarations) {
    if (decl && decl->getType() == ast::NodeType::VariableDecl) {
      auto varDecl = std::unique_ptr<ast::VariableDecl>(
          static_cast<ast::VariableDecl *>(decl.release()));
      generateGlobalVariableDecl(std::move(varDecl));
    }
  }

  // 处理 extern 声明
  for (auto &decl : program->declarations) {
    if (decl && decl->getType() == ast::NodeType::ExternDecl) {
      auto externDecl = std::unique_ptr<ast::ExternDecl>(
          static_cast<ast::ExternDecl *>(decl.release()));
      generateExternDecl(std::move(externDecl));
    }
  }

  // 收集函数声明（创建原型）
  std::vector<std::unique_ptr<ast::FunctionDecl>> funcDecls;
  for (auto &decl : program->declarations) {
    if (decl && decl->getType() == ast::NodeType::FunctionDecl) {
      auto funcDecl = std::unique_ptr<ast::FunctionDecl>(
          static_cast<ast::FunctionDecl *>(decl.release()));
      if (!funcDecl->templateParams.empty()) {
        continue; // 泛型声明由语义层单态化后追加的副本生成
      }
      // 具名变参参数包函数同样由语义层按实参单态化后追加，这里跳过原声明。
      bool isPackFunction = false;
      if (!funcDecl->params.empty()) {
        if (auto *lastParam = dynamic_cast<ast::Parameter *>(
                funcDecl->params.back().get())) {
          isPackFunction = lastParam->isVariadic && !lastParam->name.empty() &&
                           lastParam->type != nullptr;
        }
      }
      if (isPackFunction) {
        continue;
      }
      c_hat::debugStream() << "Debug: Creating prototype for function: " << funcDecl->name
                << std::endl;
      createFunctionPrototype(funcDecl.get());
      funcDecls.push_back(std::move(funcDecl));
    }
  }

  // 类/结构体成员函数体：此时类型布局、全局变量和顶层函数原型都已就绪。
  generateDeferredMemberBodies();
  finalizeVTables();

  // 扩展函数体在类/结构体成员（含构造函数）生成后再生成，确保扩展体里
  // 调用目标类型的构造函数/成员函数时符号已存在。
  for (auto &decl : program->declarations) {
    if (decl && decl->getType() == ast::NodeType::ExtensionDecl) {
      generateDeclaration(std::move(decl));
    }
  }

  // 生成函数体
  for (auto &funcDecl : funcDecls) {
    generateFunctionBody(std::move(funcDecl));
  }

  // 执行循环优化
  // TODO: optimizeLoops() 目前会把循环体误判为循环头，并把 body 中的
  // load 移到 header，破坏 SSA dominance。先禁用，等重写后再启用。
  // optimizeLoops();

  // 执行函数内联优化
  // optimizeFunctionInlining();  // TODO: 函数内联实现有 bug（指令复制的 valueMap 不完整），需要重写
}

llvm::Value *
LLVMCodeGenerator::generateDeclaration(std::unique_ptr<ast::Declaration> decl) {
  switch (decl->getType()) {
  case ast::NodeType::VariableDecl:
    return generateVariableDecl(std::unique_ptr<ast::VariableDecl>(
        static_cast<ast::VariableDecl *>(decl.release())));
  case ast::NodeType::TupleDestructuringDecl:
    return generateTupleDestructuringDecl(
        std::unique_ptr<ast::TupleDestructuringDecl>(
            static_cast<ast::TupleDestructuringDecl *>(decl.release())));
  case ast::NodeType::EnumDecl:
    return generateEnumDecl(std::unique_ptr<ast::EnumDecl>(
        static_cast<ast::EnumDecl *>(decl.release())));
  case ast::NodeType::InterfaceDecl:
    // 接口声明是类型级构造，不生成 LLVM IR
    return nullptr;
  case ast::NodeType::FunctionDecl:
    return generateFunctionDecl(std::unique_ptr<ast::FunctionDecl>(
        static_cast<ast::FunctionDecl *>(decl.release())));
  case ast::NodeType::ClassDecl:
    return generateClassDecl(std::unique_ptr<ast::ClassDecl>(
        static_cast<ast::ClassDecl *>(decl.release())));
  case ast::NodeType::StructDecl:
    return generateStructDecl(std::unique_ptr<ast::StructDecl>(
        static_cast<ast::StructDecl *>(decl.release())));
  case ast::NodeType::TypeAliasDecl:
    return generateTypeAliasDecl(std::unique_ptr<ast::TypeAliasDecl>(
        static_cast<ast::TypeAliasDecl *>(decl.release())));
  case ast::NodeType::GetterDecl:
    return generateGetterDecl(std::unique_ptr<ast::GetterDecl>(
        static_cast<ast::GetterDecl *>(decl.release())));
  case ast::NodeType::SetterDecl:
    return generateSetterDecl(std::unique_ptr<ast::SetterDecl>(
        static_cast<ast::SetterDecl *>(decl.release())));
  case ast::NodeType::ExtensionDecl:
    return generateExtensionDecl(std::unique_ptr<ast::ExtensionDecl>(
        static_cast<ast::ExtensionDecl *>(decl.release())));
  case ast::NodeType::ExternDecl:
    return generateExternDecl(std::unique_ptr<ast::ExternDecl>(
        static_cast<ast::ExternDecl *>(decl.release())));
  case ast::NodeType::NamespaceDecl:
    return generateNamespaceDecl(std::unique_ptr<ast::NamespaceDecl>(
        static_cast<ast::NamespaceDecl *>(decl.release())));
  case ast::NodeType::AttributeDecl:
  case ast::NodeType::ConceptDecl:
  case ast::NodeType::ModuleDecl:
  case ast::NodeType::ImportDecl:
  case ast::NodeType::ExportDecl:
    // 编译期构造，不生成 LLVM IR
    return nullptr;
  default:
    return nullptr;
  }
}

void LLVMCodeGenerator::generateDeferredMemberBodies() {
  auto deferred = std::move(deferredMemberBodies_);
  deferredMemberBodies_.clear();
  for (auto &entry : deferred) {
    auto &node = entry.node;
    if (auto *funcDecl = dynamic_cast<ast::FunctionDecl *>(node.get())) {
      auto owned = std::unique_ptr<ast::FunctionDecl>(
          static_cast<ast::FunctionDecl *>(node.release()));
      bool isConstructor = (owned->name == entry.ownerName);
      bool isDestructor =
          (!owned->name.empty() && owned->name[0] == '~');
      generateClassMemberFunction(std::move(owned), entry.ownerName,
                                  isConstructor, isDestructor);
    } else if (auto *getterDecl = dynamic_cast<ast::GetterDecl *>(node.get())) {
      auto owned = std::unique_ptr<ast::GetterDecl>(
          static_cast<ast::GetterDecl *>(node.release()));
      generateGetterDecl(std::move(owned), entry.ownerName);
    } else if (auto *setterDecl = dynamic_cast<ast::SetterDecl *>(node.get())) {
      auto owned = std::unique_ptr<ast::SetterDecl>(
          static_cast<ast::SetterDecl *>(node.release()));
      generateSetterDecl(std::move(owned), entry.ownerName);
    }
  }
}

void LLVMCodeGenerator::finalizeVTables() {
  llvm::Type *ptrType = llvm::PointerType::get(context(), 0);
  for (auto &[className, vtable] : vtables_) {
    auto *arrayType = llvm::cast<llvm::ArrayType>(vtable->getValueType());
    std::vector<llvm::Constant *> entries;
    const auto &funcs = vtableFunctions_[className];
    entries.reserve(arrayType->getNumElements());
    for (unsigned i = 0; i < arrayType->getNumElements(); ++i) {
      llvm::Constant *entry = llvm::Constant::getNullValue(ptrType);
      if (i < funcs.size() && !funcs[i].empty()) {
        auto it = functions_.find(funcs[i]);
        if (it != functions_.end()) {
          entry = llvm::ConstantExpr::getBitCast(it->second, ptrType);
        }
      }
      entries.push_back(entry);
    }
    vtable->setInitializer(llvm::ConstantArray::get(arrayType, entries));
  }
}

llvm::Value *LLVMCodeGenerator::generateGlobalVariableDecl(
    std::unique_ptr<ast::VariableDecl> varDecl) {
  llvm::Type *varType = nullptr;
  if (semanticModel_) {
    varType = lowerSemanticType(
        semanticModel_->getDeclarationType(varDecl.get()));
  }
  if (!varType && varDecl->type) {
    if (auto *typeNode = dynamic_cast<ast::Type *>(varDecl->type.get())) {
      varType = generateType(typeNode);
    }
  }
  if (!varType) {
    error("Unknown global variable type: " + varDecl->name, varDecl.get());
    return nullptr;
  }

  llvm::Constant *initializer = llvm::Constant::getNullValue(varType);
  if (varDecl->initializer) {
    if (auto *literal =
            dynamic_cast<ast::Literal *>(varDecl->initializer.get())) {
      switch (literal->type) {
      case ast::Literal::Type::Integer:
        initializer = llvm::ConstantInt::get(varType,
                                             std::stoll(literal->value),
                                             true);
        break;
      case ast::Literal::Type::Floating:
        initializer = llvm::ConstantFP::get(varType,
                                            std::stod(literal->value));
        break;
      case ast::Literal::Type::Boolean:
        initializer = llvm::ConstantInt::get(
            varType, literal->value == "true" ? 1 : 0, false);
        break;
      case ast::Literal::Type::Null:
        initializer = llvm::Constant::getNullValue(varType);
        break;
      default:
        error("Unsupported global initializer: " + varDecl->name,
              varDecl.get());
        return nullptr;
      }
    } else {
      error("Global initializer must be a literal: " + varDecl->name,
            varDecl.get());
      return nullptr;
    }
  }

  auto linkage = varDecl->specifiers.find("public") != std::string::npos
                     ? llvm::GlobalValue::ExternalLinkage
                     : llvm::GlobalValue::InternalLinkage;
  auto *global = new llvm::GlobalVariable(*module(), varType,
                                          varDecl->isConst, linkage,
                                          initializer, varDecl->name);
  return global;
}

bool LLVMCodeGenerator::functionUsesSret(
    ast::FunctionDecl *funcDecl) const {
  if (!semanticModel_ || !funcDecl || !funcDecl->body) {
    return false;
  }
  if (funcDecl->specifiers.find("extern") != std::string::npos) {
    return false;
  }
  if (!funcDecl->returnType) {
    return false;
  }
  auto returnType = semanticModel_->getTypeNodeType(
      dynamic_cast<ast::Type *>(funcDecl->returnType.get()));
  return returnType && returnType->isClass();
}

llvm::Value *LLVMCodeGenerator::emitSretCall(
    llvm::Function *function, const std::string &functionName,
    std::vector<llvm::Value *> args, llvm::Value *destination) {
  auto typeIt = sretReturnTypes_.find(functionName);
  if (!function || typeIt == sretReturnTypes_.end()) {
    return nullptr;
  }
  llvm::Type *returnType = typeIt->second;
  llvm::Value *slot = destination;
  if (!slot) {
    slot = createEntryAlloca(returnType, "sret.tmp");
  }
  std::vector<llvm::Value *> callArgs;
  callArgs.push_back(slot);
  callArgs.insert(callArgs.end(), args.begin(), args.end());
  builder()->CreateCall(function, callArgs);
  if (destination) {
    return slot;
  }
  return builder()->CreateLoad(returnType, slot, "sret.value");
}

bool LLVMCodeGenerator::emitSretCallInto(ast::CallExpr *call,
                                          llvm::Value *destination,
                                          llvm::Type *destinationType) {
  if (!call || !destination || !destinationType ||
      !destinationType->isStructTy()) {
    return false;
  }

  llvm::Function *function = nullptr;
  std::string functionName;

  if (auto *member = dynamic_cast<ast::MemberExpr *>(call->callee.get())) {
    if (member->virtualDispatch) {
      return false;
    }
    std::string className = member->structName;
    if (className.empty()) {
      className = currentClassName_;
    }
    if (className.empty()) {
      return false;
    }
    std::string methodName = className + "_" + member->member;
    auto it = functions_.find(methodName);
    std::string ownerClass = className;
    while (it == functions_.end()) {
      auto baseIt = classBaseNames_.find(ownerClass);
      if (baseIt == classBaseNames_.end() || baseIt->second.empty()) {
        break;
      }
      ownerClass = baseIt->second;
      methodName = ownerClass + "_" + member->member;
      it = functions_.find(methodName);
    }
    if (it == functions_.end() || sretFunctions_.count(it->first) == 0) {
      return false;
    }
    function = it->second;
    functionName = it->first;

    llvm::Value *object = generateExpression(std::move(member->object));
    if (!object) {
      return false;
    }
    llvm::Value *thisPtr = object;
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(object)) {
      if (alloca->getAllocatedType()->isStructTy()) {
        thisPtr = alloca;
      } else if (alloca->getAllocatedType()->isPointerTy()) {
        thisPtr = builder()->CreateLoad(alloca->getAllocatedType(), alloca,
                                        "sret.this.load");
      }
    } else if (object->getType()->isStructTy()) {
      llvm::AllocaInst *tmp =
          createEntryAlloca(object->getType(), "sret.this");
      builder()->CreateStore(object, tmp);
      thisPtr = tmp;
    }

    std::vector<llvm::Value *> args;
    args.push_back(thisPtr);
    for (auto &arg : call->args) {
      llvm::Value *value = generateExpression(std::move(arg));
      if (!value) {
        return false;
      }
      args.push_back(value);
    }
    args = coerceCallArguments(function, args, 1);
    return emitSretCall(function, functionName, args, destination) != nullptr;
  }

  functionName = call->resolvedMangledName;
  auto it = functions_.find(functionName);
  if (it == functions_.end() || sretFunctions_.count(functionName) == 0) {
    return false;
  }
  function = it->second;

  std::vector<llvm::Value *> args;
  for (auto &arg : call->args) {
    llvm::Value *value = generateExpression(std::move(arg));
    if (!value) {
      return false;
    }
    args.push_back(value);
  }
  args = coerceCallArguments(function, args, 1);
  return emitSretCall(function, functionName, args, destination) != nullptr;
}

llvm::Function *LLVMCodeGenerator::findCopyOrMoveCtor(
    const std::string &className, bool move) {
  auto it = functions_.find(className +
                            (move ? "__move_ctor" : "__copy_ctor"));
  return it != functions_.end() ? it->second : nullptr;
}

bool LLVMCodeGenerator::expressionMatchesClass(ast::Expression *expr,
                                               const std::string &className) {
  if (!expr) {
    return false;
  }
  auto type = getExpressionSemanticType(expr);
  while (type) {
    if (auto ref = std::dynamic_pointer_cast<types::ReferenceType>(type)) {
      type = ref->getBaseType();
    } else if (auto ro =
                   std::dynamic_pointer_cast<types::ReadonlyType>(type)) {
      type = ro->getBaseType();
    } else {
      break;
    }
  }
  auto cls = std::dynamic_pointer_cast<types::ClassType>(type);
  return cls && cls->getName() == className;
}

void LLVMCodeGenerator::disableDestructorFlagsForStorage(
    llvm::Value *storage) {
  if (!storage) {
    return;
  }
  for (auto &entry : destructorEntries_) {
    if (entry.storage == storage && entry.flag) {
      builder()->CreateStore(llvm::ConstantInt::getFalse(context()),
                             entry.flag);
    }
  }
}

// 尝试用用户定义的拷贝/移动构造函数把 initExpr 构造到 dest。
// - `C b = a;` / `C b = C(a);` → 调用 C(C&)（需要已定义拷贝构造）
// - `C b = a~;` / `C b = C(a~);` → 调用 C(C~)（需要已定义移动构造）
// 未定义相应构造函数时返回 false，由调用方回退到按位复制/普通构造。
bool LLVMCodeGenerator::tryEmitCopyMoveInit(ast::Expression *initExpr,
                                            llvm::Value *dest,
                                            const std::string &className) {
  if (!initExpr || !dest || !expressionMatchesClass(initExpr, className)) {
    return false;
  }
  if (auto *unary = dynamic_cast<ast::UnaryExpr *>(initExpr);
      unary && unary->op == ast::UnaryExpr::Op::Move) {
    llvm::Function *moveFn = findCopyOrMoveCtor(className, true);
    if (!moveFn) {
      return false;
    }
    auto *ident = dynamic_cast<ast::Identifier *>(unary->expr.get());
    if (!ident) {
      return false;
    }
    auto it = namedValues_.find(ident->name);
    if (it == namedValues_.end() || !it->second) {
      return false;
    }
    llvm::Value *srcPtr = it->second;
    disableDestructorFlagsForStorage(srcPtr);
    builder()->CreateCall(moveFn, {dest, srcPtr});
    return true;
  }
  if (!dynamic_cast<ast::Identifier *>(initExpr) &&
      !dynamic_cast<ast::MemberExpr *>(initExpr) &&
      !dynamic_cast<ast::SubscriptExpr *>(initExpr)) {
    // 非可取地址表达式（如工厂调用/构造调用）交给 sret / 普通构造路径。
    return false;
  }
  llvm::Function *copyFn = findCopyOrMoveCtor(className, false);
  if (!copyFn) {
    return false;
  }
  llvm::Value *srcPtr =
      getExpressionLValue(cloneExpression(initExpr));
  if (!srcPtr) {
    return false;
  }
  builder()->CreateCall(copyFn, {dest, srcPtr});
  return true;
}

bool LLVMCodeGenerator::emitConstructorInto(ast::CallExpr *call,
                                             llvm::Value *dest,
                                             llvm::Type *destType) {
  if (!call || !dest || !destType) {
    return false;
  }
  auto *callee = dynamic_cast<ast::Identifier *>(call->callee.get());
  if (!callee) {
    return false;
  }
  auto structIt = structTypes_.find(callee->name);
  if (structIt == structTypes_.end()) {
    return false;
  }
  auto ctorIt = functions_.find(callee->name + "_" + callee->name);
  // 单参数且实参是同类型 class：优先拷贝/移动构造。
  if (call->args.size() == 1 &&
      expressionMatchesClass(call->args[0].get(), callee->name)) {
    if (tryEmitCopyMoveInit(call->args[0].get(), dest, callee->name)) {
      return true;
    }
    // 未定义拷贝/移动构造函数：默认按位拷贝（若存在普通构造则交回普通路径）。
    if (ctorIt == functions_.end()) {
      llvm::Value *value = generateExpression(std::move(call->args[0]));
      if (!value) {
        return false;
      }
      builder()->CreateStore(value, dest);
      return true;
    }
  }
  if (ctorIt == functions_.end()) {
    return false;
  }
  std::vector<llvm::Value *> ctorArgs;
  ctorArgs.push_back(dest);
  for (auto &arg : call->args) {
    llvm::Value *value = generateExpression(std::move(arg));
    if (!value) {
      return false;
    }
    ctorArgs.push_back(value);
  }
  auto callArgs = coerceCallArguments(ctorIt->second, ctorArgs);
  builder()->CreateCall(ctorIt->second, callArgs);
  return true;
}

llvm::Value *LLVMCodeGenerator::generateVariableDecl(
    std::unique_ptr<ast::VariableDecl> varDecl) {
  llvm::Type *varType = nullptr;
  bool isSliceType = false;
  llvm::Type *sliceElementType = nullptr;
  std::shared_ptr<types::Type> semanticType;

  // Phase 1：优先使用 semantic model 给出的权威类型，不再靠 codegen 猜。
  if (semanticModel_) {
    semanticType = semanticModel_->getDeclarationType(varDecl.get());
    if (!semanticType && varDecl->initializer) {
      semanticType = getExpressionSemanticType(varDecl->initializer.get());
    }
    if (semanticType) {
      varType = lowerSemanticType(semanticType);
      if (semanticType->isSlice()) {
        if (auto *slice =
                dynamic_cast<types::SliceType *>(semanticType.get())) {
          isSliceType = true;
          sliceElementType = lowerSemanticType(slice->getElementType());
        }
      }
    }
  }

  // 显式类型是 semantic model 缺失时的最后来源；不再从初始化器猜类型。
  if (!varType && varDecl->type) {
    if (auto *typeNode = dynamic_cast<ast::Type *>(varDecl->type.get())) {
      varType = generateType(typeNode);
      if (auto *sliceTypeNode =
              dynamic_cast<const ast::SliceType *>(varDecl->type.get())) {
        isSliceType = true;
        sliceElementType = generateType(sliceTypeNode->baseType.get());
      }
    }
  }

  if (!varType) {
    // 添加调试信息

    c_hat::debugStream() << "Debug: varDecl->type = "
              << (varDecl->type ? "not null" : "null") << std::endl;
    c_hat::debugStream() << "Debug: varDecl->initializer = "
              << (varDecl->initializer ? "not null" : "null") << std::endl;
    if (varDecl->initializer) {
      c_hat::debugStream() << "Debug: initializer type = "
                << static_cast<int>(varDecl->initializer->getType())
                << std::endl;
    }
    throw std::runtime_error("Unknown variable type: " + varDecl->name);
  }

  if (varDecl->isConst && varDecl->initializer) {
    if (auto *literal =
            dynamic_cast<ast::Literal *>(varDecl->initializer.get())) {
      llvm::Constant *constValue = nullptr;
      switch (literal->type) {
      case ast::Literal::Type::Integer: {
        int64_t val = std::stoll(literal->value);
        constValue = llvm::ConstantInt::get(varType, val, true);
        break;
      }
      case ast::Literal::Type::Floating: {
        double val = std::stod(literal->value);
        constValue = llvm::ConstantFP::get(varType, val);
        break;
      }
      case ast::Literal::Type::Boolean: {
        bool val = (literal->value == "true");
        constValue = llvm::ConstantInt::get(varType, val ? 1 : 0, false);
        break;
      }
      case ast::Literal::Type::String: {
        // 对于字符串字面量，我们不使用 const 优化，因为 createStringLiteral
        // 返回的不是 Constant
        // 所以我们退出这个分支，让它走下面的普通变量分配路径
        goto normal_var_path;
      }
      default:
        throw std::runtime_error("Unsupported const literal type");
      }

      namedValues_[varDecl->name] = constValue;
      return constValue;
    } else {
      throw std::runtime_error(
          "Const declaration must have a literal initializer: " +
          varDecl->name);
    }
  }

normal_var_path:
  // 引用变量：namedValues_ 直接保存指向被引用对象的指针，不做值拷贝。
  if (varDecl->type &&
      dynamic_cast<ast::ReferenceType *>(varDecl->type.get())) {
    llvm::Value *refPtr = nullptr;
    if (varDecl->initializer) {
      if (auto *unary =
              dynamic_cast<ast::UnaryExpr *>(varDecl->initializer.get());
          unary && unary->op == ast::UnaryExpr::Op::Ref) {
        refPtr = generateExpression(std::move(varDecl->initializer));
      } else {
        refPtr = getExpressionLValue(std::move(varDecl->initializer));
      }
    }
    if (!refPtr) {
      error("Reference variable requires an addressable initializer",
            varDecl.get());
      return nullptr;
    }
    namedValues_[varDecl->name] = refPtr;
    referenceValues_.insert(varDecl->name);
    return refPtr;
  }

  // 元组字面量：生成结构体值并存入局部 alloca。
  if (varDecl->initializer) {
    if (dynamic_cast<ast::TupleExpr *>(varDecl->initializer.get())) {
      llvm::Value *initValue =
          generateExpression(std::move(varDecl->initializer));
      if (initValue && initValue->getType()->isStructTy()) {
        llvm::AllocaInst *tupleAlloca =
            createEntryAlloca(initValue->getType(), varDecl->name);
        builder()->CreateStore(initValue, tupleAlloca);
        namedValues_[varDecl->name] = tupleAlloca;
        return tupleAlloca;
      }
    }
  }

  // 固定数组字面量：生成真正的数组值，而不是切片视图。
  if (varDecl->initializer && varType && varType->isArrayTy()) {
    if (auto *arrayInitExpr =
            dynamic_cast<ast::ArrayInitExpr *>(varDecl->initializer.get())) {
      auto *arrayType = llvm::cast<llvm::ArrayType>(varType);
      llvm::AllocaInst *arrayAlloca =
          createEntryAlloca(arrayType, varDecl->name);
      emitArrayLiteralInitialization(arrayType, arrayAlloca, arrayInitExpr);
      namedValues_[varDecl->name] = arrayAlloca;
      maybeRegisterDestructor(varDecl.get(), arrayAlloca);
      return arrayAlloca;
    }
  }

  // 切片/上下文相关的数组字面量：保留原来的切片视图路径。
  // 显式切片类型必须走下面的切片初始化分支（支持嵌套切片字面量）。
  if (!isSliceType && varDecl->initializer) {
    if (dynamic_cast<ast::ArrayInitExpr *>(varDecl->initializer.get())) {
      llvm::Value *initValue =
          generateExpression(std::move(varDecl->initializer));
      if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(initValue)) {
        namedValues_[varDecl->name] = alloca;
        return alloca;
      }
    }
  }

  llvm::AllocaInst *alloca = nullptr;
  llvm::Value *storage = nullptr;
  if (rvoVariableDecl_ == varDecl.get() && currentSretPtr_) {
    // NRVO：对象直接构造在调用方提供的 sret 返回槽中。
    storage = currentSretPtr_;
  } else {
    alloca = createEntryAlloca(varType, varDecl->name);
    storage = alloca;
  }

  if (varDecl->isLate) {
    lateUninitialized_.insert(varDecl->name);
  }

  // 直接构造到目标存储：T x = T(args) 不生成临时对象。
  if (varDecl->initializer && varType->isStructTy()) {
    if (auto *call = dynamic_cast<ast::CallExpr *>(varDecl->initializer.get())) {
      auto *callee = dynamic_cast<ast::Identifier *>(call->callee.get());
      if (callee && structTypes_.count(callee->name) > 0 &&
          (functions_.count(callee->name + "_" + callee->name) > 0 ||
           findCopyOrMoveCtor(callee->name, false) ||
           findCopyOrMoveCtor(callee->name, true))) {
        if (emitConstructorInto(call, storage, varType)) {
          namedValues_[varDecl->name] = storage;
          maybeRegisterDestructor(varDecl.get(), storage);
          return storage;
        }
      }
    }
  }

  // 返回值使用 sret 的工厂调用：直接构造到目标存储。
  if (varDecl->initializer && varType->isStructTy()) {
    if (auto *call = dynamic_cast<ast::CallExpr *>(varDecl->initializer.get())) {
      if (emitSretCallInto(call, storage, varType)) {
        namedValues_[varDecl->name] = storage;
        maybeRegisterDestructor(varDecl.get(), storage);
        return storage;
      }
    }
  }

  // 切片初始化：数组字面量、数组变量、切片变量、new T[n] 或切片区间。
  if (isSliceType && sliceElementType && varDecl->initializer) {
    llvm::StructType *sliceType = getOrCreateSliceType(sliceElementType);
    if (auto *arrayInit =
            dynamic_cast<ast::ArrayInitExpr *>(varDecl->initializer.get())) {
      // 嵌套切片字面量：int[][] s = [[1, 2], [3, 4]]。
      if (isSliceStructType(sliceElementType)) {
        llvm::Value *sliceValue =
            buildSliceLiteralValue(sliceType, sliceElementType, arrayInit);
        if (!sliceValue) {
          return nullptr;
        }
        builder()->CreateStore(sliceValue, storage);
      } else {
      size_t arraySize = arrayInit->elements.size();
      if (arrayInit->isRepeat()) {
        auto *countLiteral =
            dynamic_cast<ast::Literal *>(arrayInit->repeatCount.get());
        if (countLiteral && countLiteral->type == ast::Literal::Type::Integer) {
          arraySize = static_cast<size_t>(std::stoull(countLiteral->value));
        }
      }
      llvm::ArrayType *arrayType =
          llvm::ArrayType::get(sliceElementType, arraySize);
      llvm::AllocaInst *tempArrayAlloca =
          createEntryAlloca(arrayType, "temp_array");

      emitArrayLiteralInitialization(arrayType, tempArrayAlloca, arrayInit);

      llvm::Value *arrayPtr = builder()->CreateGEP(
          arrayType, tempArrayAlloca,
          {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
           llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0)});
      llvm::Value *sliceValue = builder()->CreateInsertValue(
          llvm::UndefValue::get(sliceType), arrayPtr, 0);
      sliceValue = builder()->CreateInsertValue(
          sliceValue,
          llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), arraySize),
          1);
      builder()->CreateStore(sliceValue, storage);
      }
    } else {
      llvm::Value *initValue =
          generateExpression(std::move(varDecl->initializer));
      if (auto *initAlloca = llvm::dyn_cast<llvm::AllocaInst>(initValue)) {
        llvm::Type *allocatedType = initAlloca->getAllocatedType();
        if (allocatedType->isArrayTy()) {
          auto *arrayType = llvm::cast<llvm::ArrayType>(allocatedType);
          llvm::Value *arrayPtr = builder()->CreateGEP(
              arrayType, initAlloca,
              {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
               llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0)});
          llvm::Value *sliceValue = builder()->CreateInsertValue(
              llvm::UndefValue::get(sliceType), arrayPtr, 0);
          sliceValue = builder()->CreateInsertValue(
              sliceValue,
              llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()),
                                     arrayType->getNumElements()),
              1);
          builder()->CreateStore(sliceValue, storage);
        } else if (isSliceStructType(allocatedType)) {
          llvm::Value *sliceValue =
              builder()->CreateLoad(allocatedType, initAlloca, "slice.load");
          builder()->CreateStore(sliceValue, storage);
        } else {
          builder()->CreateStore(initValue, storage);
        }
      } else if (initValue->getType()->isArrayTy()) {
        // int[] s = fixedArray; 数组值先落到临时数组，再取首元素指针。
        auto *arrayType = llvm::cast<llvm::ArrayType>(initValue->getType());
        llvm::AllocaInst *tmp =
            createEntryAlloca(arrayType, "slice.array.tmp");
        builder()->CreateStore(initValue, tmp);
        llvm::Value *arrayPtr = builder()->CreateGEP(
            arrayType, tmp,
            {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
             llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0)});
        llvm::Value *sliceValue = builder()->CreateInsertValue(
            llvm::UndefValue::get(sliceType), arrayPtr, 0);
        sliceValue = builder()->CreateInsertValue(
            sliceValue,
            llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()),
                                   arrayType->getNumElements()),
            1);
        builder()->CreateStore(sliceValue, storage);
      } else if (initValue->getType()->isPointerTy() &&
                 sliceElementType->isIntegerTy(8)) {
        // 字符串字面量 / byte 指针 -> byte![] 切片视图。
        llvm::FunctionCallee strlenFn = module()->getOrInsertFunction(
            "strlen", llvm::FunctionType::get(llvm::Type::getInt64Ty(context()),
                                             {llvm::PointerType::getUnqual(context())},
                                             false));
        llvm::Value *len =
            builder()->CreateCall(strlenFn, {initValue}, "slice.strlen");
        llvm::Value *sliceValue = builder()->CreateInsertValue(
            llvm::UndefValue::get(sliceType), initValue, 0);
        sliceValue = builder()->CreateInsertValue(sliceValue, len, 1);
        builder()->CreateStore(sliceValue, storage);
      } else {
        builder()->CreateStore(initValue, storage);
      }
    }
  } else {
    // 对于非切片类型，正常处理
    if (varDecl->initializer) {
      // 拷贝/移动构造初始化：C b = a; / C b = a~;（用户定义了对应构造函数）。
      if (varType->isStructTy() && semanticType) {
        auto unwrapped = semanticType;
        while (auto ro =
                   std::dynamic_pointer_cast<types::ReadonlyType>(unwrapped)) {
          unwrapped = ro->getBaseType();
        }
        if (auto cls =
                std::dynamic_pointer_cast<types::ClassType>(unwrapped)) {
          if (tryEmitCopyMoveInit(varDecl->initializer.get(), storage,
                                  cls->getName())) {
            namedValues_[varDecl->name] = storage;
            maybeRegisterDestructor(varDecl.get(), storage);
            return storage;
          }
        }
      }
      ast::CallExpr *pendingCall = nullptr;
      if (varType->isStructTy()) {
        if (auto *call =
                dynamic_cast<ast::CallExpr *>(varDecl->initializer.get())) {
          pendingSretDestinations_[call] = storage;
          pendingCall = call;
        }
      }
      llvm::Value *initValue =
          generateExpression(std::move(varDecl->initializer));
      bool constructedInPlace =
          pendingCall &&
          pendingSretDestinations_.count(pendingCall) == 0;
      if (pendingCall) {
        pendingSretDestinations_.erase(pendingCall);
      }
      if (constructedInPlace) {
        namedValues_[varDecl->name] = storage;
        maybeRegisterDestructor(varDecl.get(), storage);
        return storage;
      }

      // 检查是否是数组初始化表达式返回的切片结构体指针
      if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(initValue)) {
        llvm::Type *allocatedType = alloca->getAllocatedType();
        if (allocatedType->isStructTy()) {
          llvm::StructType *structType =
              dyn_cast<llvm::StructType>(allocatedType);
          if (structType) {
            std::string structName = structType->getName().str();
            // 检查是否是切片类型
            if (structName.find("Slice_") == 0) {
              // 对于切片类型，直接使用返回的 AllocaInst，不需要创建新的
              namedValues_[varDecl->name] = alloca;
              return alloca;
            }
          }
        }
      }

      // 实现类指针初始化接口值：构造 {data, vtable}。
      if (semanticType && semanticType->isInterface() &&
          initValue->getType()->isPointerTy() && varType->isStructTy()) {
        llvm::Type *ptrType = llvm::PointerType::get(context(), 0);
        llvm::Value *dataPtr = initValue;
        auto *allocaValue = llvm::dyn_cast<llvm::AllocaInst>(initValue);
        if (allocaValue && allocaValue->getAllocatedType()->isPointerTy()) {
          dataPtr = builder()->CreateLoad(ptrType, allocaValue,
                                          "iface.value.data");
        }
        llvm::Value *vptr =
            builder()->CreateLoad(ptrType, dataPtr, "iface.value.vptr");
        llvm::Value *fatValue =
            llvm::UndefValue::get(varType);
        fatValue = builder()->CreateInsertValue(fatValue, dataPtr, 0,
                                                "iface.value");
        fatValue = builder()->CreateInsertValue(fatValue, vptr, 1,
                                                "iface.value.table");
        initValue = fatValue;
      }

      // 如果初始化值的类型与变量类型不匹配，进行类型转换
      initValue = coerceScalarNumericType(initValue, varType, *builder(),
                                          "casttmp");

      builder()->CreateStore(initValue, storage);
    }
  }

  namedValues_[varDecl->name] = storage;
  maybeRegisterDestructor(varDecl.get(), storage);
  return storage;
}

llvm::Value *LLVMCodeGenerator::generateTupleDestructuringDecl(
    std::unique_ptr<ast::TupleDestructuringDecl> tupleDecl) {
  // 生成初始化表达式
  llvm::Value *initValue =
      generateExpression(std::move(tupleDecl->initializer));

  if (!initValue) {
    return nullptr;
  }

  // 元组表达式返回 alloca；函数调用可能返回结构体值。
  llvm::Value *tupleValue = initValue;
  llvm::StructType *tupleType = nullptr;
  if (auto *tupleAlloca = llvm::dyn_cast<llvm::AllocaInst>(initValue)) {
    tupleType = llvm::dyn_cast<llvm::StructType>(
        tupleAlloca->getAllocatedType());
    if (tupleType) {
      tupleValue =
          builder()->CreateLoad(tupleType, tupleAlloca, "tuple.load");
    }
  } else if (auto *structType =
                 llvm::dyn_cast<llvm::StructType>(initValue->getType())) {
    tupleType = structType;
  }
  if (!tupleType) {
    error("Tuple destructuring requires a tuple value");
    return nullptr;
  }

  for (size_t i = 0; i < tupleDecl->names.size(); ++i) {
    const std::string &name = tupleDecl->names[i];
    if (i >= tupleType->getNumElements()) {
      error("Tuple destructuring has too many names");
      return nullptr;
    }
    llvm::Value *elementValue =
        builder()->CreateExtractValue(tupleValue, static_cast<unsigned>(i),
                                      name + ".tuple.elem");
    llvm::AllocaInst *alloca =
        createEntryAlloca(elementValue->getType(), name);
    builder()->CreateStore(elementValue, alloca);
    namedValues_[name] = alloca;
  }

  return nullptr;
}

// 生成枚举声明
llvm::Value *LLVMCodeGenerator::generateEnumDecl(
    std::unique_ptr<ast::EnumDecl> enumDecl) {
  // 枚举值作为 int32 全局常量
  int currentValue = 0;
  for (auto &member : enumDecl->members) {
    if (auto *enumMember = dynamic_cast<ast::EnumMember *>(member.get())) {
      std::string globalName = enumDecl->name + "_" + enumMember->name;

      // 如果枚举成员有显式值，解析它
      if (enumMember->value) {
        if (auto *literal =
                dynamic_cast<ast::Literal *>(enumMember->value.get())) {
          if (literal->type == ast::Literal::Type::Integer) {
            currentValue = std::stoi(literal->value);
          }
        }
      }

      // 创建全局 int32 常量
      new llvm::GlobalVariable(
          *module(), llvm::Type::getInt32Ty(context()), true,
          llvm::GlobalValue::InternalLinkage,
          llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()),
                                 currentValue),
          globalName);

      currentValue++;
    }
  }
  return nullptr;
}

llvm::CallInst *
LLVMCodeGenerator::emitSetjmpCall(llvm::Value *jmpBuf,
                                  const llvm::Twine &name) {
  llvm::Type *i32Ty = llvm::Type::getInt32Ty(context());
  llvm::PointerType *ptrTy = llvm::PointerType::getUnqual(context());
#ifdef _WIN32
  // MSVC x64 的 UCRT _setjmp 带一个隐藏的第二个参数 Frame，longjmp 时
  // __longjmp_internal 会比较它与 CET shadow stack 指针：一致则直接恢复
  // 寄存器并跳转（快速路径），不一致则走 RtlUnwind 逐帧展开。后者要求
  // Frame 是精确的目标帧地址，在 LLVM 生成的函数里（prologue 可能是
  // `lea rbp,[rsp+N]` 形式）几乎无法可靠取得，嵌套 try 时会报
  // STATUS_BAD_STACK。C^ 的 defer/析构清理全部在生成的代码里显式完成，
  // 不需要借助 unwind 回调，因此这里固定传 null：无 CET 时与 rdsspq 的
  // 结果（0）相等，longjmp 永远走快速路径。
  llvm::Value *frame = llvm::ConstantPointerNull::get(ptrTy);
  llvm::FunctionCallee setjmpFn = module()->getOrInsertFunction(
      "_setjmp", llvm::FunctionType::get(i32Ty, {ptrTy, ptrTy}, false));
  if (auto *setjmpFunc =
          llvm::dyn_cast<llvm::Function>(setjmpFn.getCallee())) {
    setjmpFunc->addFnAttr(llvm::Attribute::ReturnsTwice);
  }
  return builder()->CreateCall(setjmpFn, {jmpBuf, frame}, name);
#else
  llvm::FunctionCallee setjmpFn = module()->getOrInsertFunction(
      "setjmp", llvm::FunctionType::get(i32Ty, {ptrTy}, false));
  if (auto *setjmpFunc =
          llvm::dyn_cast<llvm::Function>(setjmpFn.getCallee())) {
    setjmpFunc->addFnAttr(llvm::Attribute::ReturnsTwice);
  }
  return builder()->CreateCall(setjmpFn, {jmpBuf}, name);
#endif
}

llvm::Value *LLVMCodeGenerator::generateFunctionDecl(
    std::unique_ptr<ast::FunctionDecl> funcDecl) {
  llvm::Type *returnType = nullptr;
  if (funcDecl->returnType) {
    if (auto *typeNode =
            dynamic_cast<ast::Type *>(funcDecl->returnType.get())) {
      returnType = generateType(typeNode);
    }
  }

  if (!returnType) {
    returnType = llvm::Type::getVoidTy(context());
  }

  std::vector<llvm::Type *> paramTypes;
  for (auto &paramNode : funcDecl->params) {
    if (auto *param = dynamic_cast<ast::Parameter *>(paramNode.get())) {
      if (param->isVariadic) {
        continue;
      }
      llvm::Type *paramType = generateType(param->type.get());
      if (!paramType) {
        throw std::runtime_error("Unknown parameter type for function: " +
                                 funcDecl->name);
      }
      paramTypes.push_back(paramType);
    }
  }

  bool isVariadic = funcDecl->isVariadic;
  llvm::FunctionType *funcType =
      llvm::FunctionType::get(returnType, paramTypes, isVariadic);

  std::string funcName = funcDecl->name;

  // 检查函数是否已经存在
  llvm::Function *function = module()->getFunction(funcName);
  if (function) {
    // 函数已经存在，如果当前是函数声明（没有函数体），直接返回
    if (!funcDecl->body) {
      functions_[funcName] = function;
      return function;
    }
    // 如果函数已经存在且有函数体，报错
    if (!function->empty()) {
      throw std::runtime_error("Function already defined: " + funcName);
    }
    // 函数已经存在但没有函数体，我们需要添加函数体
    // 首先清除personality routine（如果有的话）
    if (function->getPersonalityFn()) {
      function->setPersonalityFn(nullptr);
    }
  } else {
    // 创建新函数
    function = llvm::Function::Create(funcType, llvm::Function::ExternalLinkage,
                                      funcName, module());
    functions_[funcName] = function;
  }

  // 外部函数没有函数体，直接返回
  if (!funcDecl->body) {
    return function;
  }
  llvm::BasicBlock *entryBlock =
      llvm::BasicBlock::Create(context(), "entry", function);
  builder()->SetInsertPoint(entryBlock);

  auto prevFunction = currentFunction_;
  currentFunction_ = function;

  namedValues_.clear();
  referenceValues_.clear();
  
  deferExpressions_.clear();
  deferSiteScopes_.clear();
  deferFlags_.clear();
  deferSequence_.clear();
  nextCleanupSequence_ = 0;
  labelScopeDepths_.clear();
  destructorEntries_.clear();
  destructorScopeMarkers_.clear();
  loopDestructorMarkers_.clear();
  tryCleanupMarkers_.clear();
  deferStatements_.clear();
  lateVariables_.clear();
  lateUninitialized_.clear();
  pendingSretDestinations_.clear();
  deferBindings_.clear();
  beginCleanupFunction(function);

  size_t paramIndex = 0;
  auto argIt = function->args().begin();
  for (auto &paramNode : funcDecl->params) {
    if (auto *param = dynamic_cast<ast::Parameter *>(paramNode.get())) {
      llvm::Value *arg = &(*argIt);
      arg->setName(param->name);
      if (dynamic_cast<ast::ReferenceType *>(param->type.get())) {
        namedValues_[param->name] = arg;
        referenceValues_.insert(param->name);
      } else {
        llvm::AllocaInst *alloca =
            builder()->CreateAlloca(arg->getType(), nullptr, param->name);
        builder()->CreateStore(arg, alloca);
        namedValues_[param->name] = alloca;
      }

      ++argIt;
      ++paramIndex;
    }
  }

  bool hasDefer = false;
  functionBodyIsCompound_ =
      dynamic_cast<ast::CompoundStmt *>(funcDecl->body.get()) != nullptr;
  labelScopeDepths_.clear();
  scopeIdMap_.clear();
  gotoPositions_.clear();
  labelPositions_.clear();
  deferScopeRanges_.clear();
  variableScopeRanges_.clear();
  nextScopeId_ = 0;
  activeScopeIds_.clear();
  if (auto *bodyStmt = dynamic_cast<ast::Statement *>(funcDecl->body.get())) {
    std::vector<int> scopeStack;
    collectLabelScopeDepths(bodyStmt, scopeStack, labelScopeDepths_,
                            scopeIdMap_, nextScopeId_);
    int positionCounter = 0;
    collectDeferPositionInfo(bodyStmt, positionCounter, gotoPositions_,
                             labelPositions_, deferScopeRanges_,
                             variableScopeRanges_);
    hasDefer = statementContainsDefer(bodyStmt);
  }
  llvm::Value *functionPrevHandler = nullptr;
  llvm::BasicBlock *functionCleanupBB = nullptr;

  // 含 defer 的函数安装自己的 setjmp 清理帧。这样异常穿过本函数
  // （即使本函数没有 try）时，longjmp 会先回到这里执行 defer，
  // 再继续向外传播。SEH 模式下改由函数级 catch-all 区域负责。
  if (hasDefer && !sehExceptionModel_) {
    llvm::PointerType *ptrTy = llvm::PointerType::getUnqual(context());
    auto *excHandler = getExceptionHandlerGlobal(module());
    auto *jmpBuf = builder()->CreateAlloca(
        llvm::ArrayType::get(llvm::Type::getInt8Ty(context()), 256), nullptr,
        "fn.jmpbuf");
    jmpBuf->setAlignment(llvm::Align(16));
    auto *oldHandler =
        builder()->CreateAlloca(ptrTy, nullptr, "fn.oldhandler");
    functionPrevHandler =
        builder()->CreateLoad(ptrTy, excHandler, "fn.prev.handler");
    builder()->CreateStore(functionPrevHandler, oldHandler);
    builder()->CreateStore(jmpBuf, excHandler);
    exceptionHandlerStack_.push_back(oldHandler);

llvm::Value *setjmpResult =
        emitSetjmpCall(jmpBuf, "fn.setjmp");
    llvm::Value *thrown = builder()->CreateICmpNE(
        setjmpResult,
        llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
        "fn.thrown");
    functionCleanupBB =
        llvm::BasicBlock::Create(context(), "fn.cleanup", function);
    llvm::BasicBlock *bodyBB =
        llvm::BasicBlock::Create(context(), "fn.body", function);
    builder()->CreateCondBr(thrown, functionCleanupBB, bodyBB);
    builder()->SetInsertPoint(bodyBB);
  }

  if (auto *stmt = dynamic_cast<ast::Statement *>(funcDecl->body.get())) {
    // 函数体顶层块的落出清理由收尾的共享链统一负责。
    suppressTopScopeCleanup_ = true;
    generateStatement(std::unique_ptr<ast::Statement>(
        static_cast<ast::Statement *>(funcDecl->body.release())));
    suppressTopScopeCleanup_ = false;

    // 清理路径可能追加新基本块（嵌套 defer/局部清理），当前插入块才是
    // 函数体正常落出时的真实出口。
    llvm::BasicBlock *lastBlock = builder()->GetInsertBlock();

    // 先为异常路径生成清理块，再生成正常返回路径，避免正常路径
    // 消费掉 defer AST 后异常清理块无节点可生成。
    if (hasDefer && !sehExceptionModel_) {
      exceptionHandlerStack_.pop_back();
      llvm::PointerType *ptrTy = llvm::PointerType::getUnqual(context());
      auto *excHandler = getExceptionHandlerGlobal(module());
      builder()->SetInsertPoint(functionCleanupBB);
      emitCombinedCleanup(0, 0, false);
      builder()->CreateStore(functionPrevHandler, excHandler);

      llvm::Value *outerHandler =
          builder()->CreateLoad(ptrTy, excHandler, "fn.outer.handler");
      llvm::BasicBlock *rethrowBB =
          llvm::BasicBlock::Create(context(), "fn.rethrow", function);
      llvm::BasicBlock *abortBB =
          llvm::BasicBlock::Create(context(), "fn.abort", function);
      llvm::Value *noHandler = builder()->CreateICmpEQ(
          outerHandler, llvm::ConstantPointerNull::get(ptrTy),
          "fn.no.handler");
      builder()->CreateCondBr(noHandler, abortBB, rethrowBB);

      builder()->SetInsertPoint(rethrowBB);
      llvm::FunctionCallee longjmpFn = module()->getOrInsertFunction(
          "longjmp",
          llvm::FunctionType::get(llvm::Type::getVoidTy(context()),
                                  {ptrTy, llvm::Type::getInt32Ty(context())},
                                  false));
      builder()->CreateCall(longjmpFn,
                            {outerHandler,
                             llvm::ConstantInt::get(
                                 llvm::Type::getInt32Ty(context()), 1)});
      builder()->CreateUnreachable();

      builder()->SetInsertPoint(abortBB);
      llvm::FunctionCallee abortFn = module()->getOrInsertFunction(
          "abort",
          llvm::FunctionType::get(llvm::Type::getVoidTy(context()), false));
      builder()->CreateCall(abortFn);
      builder()->CreateUnreachable();

      builder()->SetInsertPoint(lastBlock);
    }

    // 所有 return 与函数体正常落出汇入同一条共享清理链：
    // 清理代码只在函数末尾生成一份，不再按出口数量重复展开。
    builder()->SetInsertPoint(lastBlock);
    const bool exitEmitted = finishCleanupFunction(
        function, lastBlock,
        ((hasDefer && !sehExceptionModel_) ? functionPrevHandler : nullptr));

    if (!exitEmitted && !lastBlock->getTerminator()) {
      // 为已初始化的 late 变量调用析构函数
      for (const auto &[varName, info] : lateVariables_) {
        if (info.isInitialized) {
          // 这里需要添加析构函数调用的代码
          // 目前暂时跳过，因为析构函数的实现还未完成
        }
      }

      if (hasDefer && !sehExceptionModel_) {
        auto *excHandler = getExceptionHandlerGlobal(module());
        builder()->CreateStore(functionPrevHandler, excHandler);
      }

      if (returnType->isVoidTy()) {
        builder()->CreateRetVoid();
      } else {
        builder()->CreateRet(llvm::Constant::getNullValue(returnType));
      }
    }
  }

  currentFunction_ = prevFunction;
  referenceValues_.clear();
    deferExpressions_.clear();
  deferSiteScopes_.clear();
  deferFlags_.clear();
  deferSequence_.clear();
  nextCleanupSequence_ = 0;
  labelScopeDepths_.clear();
  destructorEntries_.clear();
  destructorScopeMarkers_.clear();
  loopDestructorMarkers_.clear();
  tryCleanupMarkers_.clear();
  deferStatements_.clear();
  localDeferScopes_.clear();
  deferBodyGenerationDepth_ = 0;
  deferBindings_.clear();
  loopCleanupFrames_.clear();

  return function;
}

void LLVMCodeGenerator::createFunctionPrototype(ast::FunctionDecl *funcDecl) {

  c_hat::debugStream() << "Debug: createFunctionPrototype - function name: "
            << funcDecl->name << std::endl;

  llvm::Type *returnType = nullptr;
  if (funcDecl->returnType) {
    c_hat::debugStream() << "Debug: createFunctionPrototype - has return type"
              << std::endl;
    if (auto *typeNode =
            dynamic_cast<ast::Type *>(funcDecl->returnType.get())) {
      c_hat::debugStream() << "Debug: createFunctionPrototype - generating return type"
                << std::endl;
      returnType = generateType(typeNode);
      c_hat::debugStream() << "Debug: createFunctionPrototype - return type generated"
                << std::endl;
    }
  }

  if (!returnType) {
    returnType = llvm::Type::getVoidTy(context());
    c_hat::debugStream() << "Debug: createFunctionPrototype - using void return type"
              << std::endl;
  }
  c_hat::debugStream() << "Debug: createFunctionPrototype - return type: "
            << returnType->getTypeID() << std::endl;

  std::vector<llvm::Type *> paramTypes;
  std::vector<bool> outParams;
  c_hat::debugStream() << "Debug: createFunctionPrototype - processing parameters"
            << std::endl;
  for (auto &paramNode : funcDecl->params) {
    if (auto *param = dynamic_cast<ast::Parameter *>(paramNode.get())) {
      c_hat::debugStream() << "Debug: createFunctionPrototype - processing parameter: "
                << param->name << std::endl;
      llvm::Type *paramType = generateType(param->type.get());
      if (!paramType) {
        throw std::runtime_error("Unknown parameter type for function: " +
                                 funcDecl->name);
      }
      paramTypes.push_back(paramType);
      outParams.push_back(param->isOut);
      c_hat::debugStream() << "Debug: createFunctionPrototype - parameter type: "
                << paramType->getTypeID() << std::endl;
    }
  }
  c_hat::debugStream() << "Debug: createFunctionPrototype - parameters processed"
            << std::endl;

  // 检查是否是可变参数函数
  bool isVariadic = false;
  if (!funcDecl->params.empty()) {
    auto *lastParam =
        dynamic_cast<ast::Parameter *>(funcDecl->params.back().get());
    if (lastParam && lastParam->isVariadic) {
      isVariadic = true;
      paramTypes
          .pop_back(); // 移除变参参数，因为 LLVM 函数类型中变参是单独标记的
      if (!outParams.empty()) {
        outParams.pop_back();
      }
    }
  }

  bool usesSret = functionUsesSret(funcDecl);
  llvm::Type *llvmReturnType =
      usesSret ? llvm::Type::getVoidTy(context()) : returnType;
  std::vector<llvm::Type *> llvmParamTypes = paramTypes;
  if (usesSret) {
    llvmParamTypes.insert(llvmParamTypes.begin(),
                          llvm::PointerType::getUnqual(context()));
  }
  llvm::FunctionType *funcType =
      llvm::FunctionType::get(llvmReturnType, llvmParamTypes, isVariadic);

  // 为了支持重载，生成带参数类型的函数名
  std::string uniqueFuncName;
  // 添加命名空间路径
  auto it = functionNamespaces_.find(funcDecl);
  if (it != functionNamespaces_.end() && !it->second.empty()) {
    // 从 functionNamespaces_ 中获取函数的命名空间路径
    uniqueFuncName = it->second[0];
    for (size_t i = 1; i < it->second.size(); ++i) {
      uniqueFuncName += "." + it->second[i];
    }
  } else {
    // 从当前 namespaceStack_ 中获取命名空间路径
    if (!namespaceStack_.empty()) {
      uniqueFuncName = namespaceStack_[0];
      for (size_t i = 1; i < namespaceStack_.size(); ++i) {
        uniqueFuncName += "." + namespaceStack_[i];
      }
    }
  }
  if (!uniqueFuncName.empty()) {
    uniqueFuncName += ".";
  }
  uniqueFuncName += funcDecl->name;

  // 检查函数是否是 extern 声明的
  bool isExtern = funcDecl->specifiers.find("extern") != std::string::npos;

  // 对于非 extern 声明的函数，生成带参数类型的唯一函数名
  if (!isExtern && !paramTypes.empty()) {
    uniqueFuncName += "@";
    for (size_t i = 0; i < paramTypes.size(); ++i) {
      if (i > 0) {
        uniqueFuncName += "#";
      }
      std::string typeName;
      // 检查是否为结构体类型
      if (llvm::isa<llvm::StructType>(paramTypes[i])) {
        typeName = "struct";
      } else if (paramTypes[i]->isIntegerTy(1)) {
        typeName = "bool";
      } else if (paramTypes[i]->isIntegerTy(8)) {
        typeName = "byte";
      } else if (paramTypes[i]->isIntegerTy(32)) {
        typeName = "int";
      } else if (paramTypes[i]->isIntegerTy(64)) {
        typeName = "long";
      } else if (paramTypes[i]->isFloatTy()) {
        typeName = "float";
      } else if (paramTypes[i]->isDoubleTy()) {
        typeName = "double";
      } else if (paramTypes[i]->isPointerTy()) {
        typeName = "ptr";
      } else {
        typeName = "unknown";
      }
      uniqueFuncName += typeName;
    }
  }

  functionOutParams_[uniqueFuncName] = outParams;

  if (semanticModel_ && namespaceStack_.empty() &&
      funcDecl->specifiers.find("extern") == std::string::npos) {
    auto semanticName = semanticModel_->getFunctionMangledName(funcDecl);
    if (!semanticName.empty()) {
      uniqueFuncName = semanticName;
    }
  }

  if (usesSret) {
    sretFunctions_.insert(uniqueFuncName);
    sretReturnTypes_[uniqueFuncName] = returnType;
  }

  llvm::Function *function = llvm::Function::Create(
      funcType, llvm::Function::ExternalLinkage, uniqueFuncName, module());

  // 只在函数有函数体时才设置 personality routine
  // 函数声明不应该有 personality routine
  if (funcDecl->body) {
    // 暂时移除个性函数的设置，因为系统中没有安装 LLVM
  }

  c_hat::debugStream() << "Debug: createFunctionPrototype - adding function to map"
            << std::endl;
  functions_[uniqueFuncName] = function;
}

llvm::Value *LLVMCodeGenerator::generateFunctionBody(
    std::unique_ptr<ast::FunctionDecl> funcDecl) {
  // 为了支持重载，生成带参数类型的函数名
  std::string uniqueFuncName;
  // 添加命名空间路径
  auto it = functionNamespaces_.find(funcDecl.get());
  if (it != functionNamespaces_.end() && !it->second.empty()) {
    // 从 functionNamespaces_ 中获取函数的命名空间路径
    uniqueFuncName = it->second[0];
    for (size_t i = 1; i < it->second.size(); ++i) {
      uniqueFuncName += "." + it->second[i];
    }
  } else {
    // 从当前 namespaceStack_ 中获取命名空间路径
    if (!namespaceStack_.empty()) {
      uniqueFuncName = namespaceStack_[0];
      for (size_t i = 1; i < namespaceStack_.size(); ++i) {
        uniqueFuncName += "." + namespaceStack_[i];
      }
    }
  }
  if (!uniqueFuncName.empty()) {
    uniqueFuncName += ".";
  }
  uniqueFuncName += funcDecl->name;
  std::vector<llvm::Type *> paramTypes;
  for (auto &paramNode : funcDecl->params) {
    if (auto *param = dynamic_cast<ast::Parameter *>(paramNode.get())) {
      llvm::Type *paramType = generateType(param->type.get());
      if (!paramType) {
        throw std::runtime_error("Unknown parameter type for function: " +
                                 funcDecl->name);
      }
      paramTypes.push_back(paramType);
    }
  }
  if (!paramTypes.empty()) {
    uniqueFuncName += "@";
    for (size_t i = 0; i < paramTypes.size(); ++i) {
      if (i > 0) {
        uniqueFuncName += "#";
      }
      std::string typeName;
      // 检查是否为结构体类型
      if (llvm::isa<llvm::StructType>(paramTypes[i])) {
        typeName = "struct";
      } else if (paramTypes[i]->isIntegerTy(1)) {
        typeName = "bool";
      } else if (paramTypes[i]->isIntegerTy(8)) {
        typeName = "byte";
      } else if (paramTypes[i]->isIntegerTy(16)) {
        typeName = "short";
      } else if (paramTypes[i]->isIntegerTy(32)) {
        typeName = "int";
      } else if (paramTypes[i]->isIntegerTy(64)) {
        typeName = "long";
      } else if (paramTypes[i]->isFloatTy()) {
        typeName = "float";
      } else if (paramTypes[i]->isDoubleTy()) {
        typeName = "double";
      } else if (paramTypes[i]->isPointerTy()) {
        typeName = "ptr";
      } else {
        typeName = "unknown";
      }
      uniqueFuncName += typeName;
    }
  }

  if (semanticModel_ && namespaceStack_.empty() &&
      funcDecl->specifiers.find("extern") == std::string::npos) {
    auto semanticName = semanticModel_->getFunctionMangledName(funcDecl.get());
    if (!semanticName.empty()) {
      uniqueFuncName = semanticName;
    }
  }

  llvm::Function *function = nullptr;
  auto funcIt = functions_.find(uniqueFuncName);
  if (funcIt == functions_.end()) {
    // 如果没找到带参数类型的函数名，尝试查找不带参数类型的函数名
    auto simpleFuncIt = functions_.find(funcDecl->name);
    if (simpleFuncIt == functions_.end()) {
      throw std::runtime_error("Function prototype not found for: " +
                               uniqueFuncName + " (or " + funcDecl->name + ")");
    }
    function = simpleFuncIt->second;
  } else {
    function = funcIt->second;
  }
  llvm::Type *returnType = function->getReturnType();

  if (funcDecl->body) {
    llvm::BasicBlock *entryBlock =
        llvm::BasicBlock::Create(context(), "entry", function);
    builder()->SetInsertPoint(entryBlock);

    auto prevFunction = currentFunction_;
    currentFunction_ = function;

    namedValues_.clear();
    referenceValues_.clear();
  
      deferExpressions_.clear();
  deferSiteScopes_.clear();
    deferFlags_.clear();
  deferSequence_.clear();
  nextCleanupSequence_ = 0;
  labelScopeDepths_.clear();
  destructorEntries_.clear();
  destructorScopeMarkers_.clear();
  loopDestructorMarkers_.clear();
  tryCleanupMarkers_.clear();
  deferStatements_.clear();
    lateVariables_.clear();
    lateUninitialized_.clear();
  pendingSretDestinations_.clear();
    pendingSretDestinations_.clear();
    deferBindings_.clear();
    beginCleanupFunction(function);

    size_t paramIndex = 0;
    auto argIt = function->args().begin();
    currentSretPtr_ = nullptr;
    currentSretType_ = nullptr;
    bool usesSret = sretFunctions_.count(uniqueFuncName) > 0;
    if (usesSret && argIt != function->args().end()) {
      currentSretPtr_ = &(*argIt++);
      currentSretPtr_->setName("sret");
      auto typeIt = sretReturnTypes_.find(uniqueFuncName);
      if (typeIt != sretReturnTypes_.end()) {
        currentSretType_ = typeIt->second;
      }
    }
    for (auto &paramNode : funcDecl->params) {
      if (auto *param = dynamic_cast<ast::Parameter *>(
              funcDecl->params[paramIndex].get())) {
        llvm::Value *arg = &(*argIt);
        arg->setName(param->name);
        if (dynamic_cast<ast::ReferenceType *>(param->type.get())) {
          namedValues_[param->name] = arg;
          referenceValues_.insert(param->name);
        } else {
          llvm::AllocaInst *alloca =
              builder()->CreateAlloca(arg->getType(), nullptr, param->name);
          builder()->CreateStore(arg, alloca);
          namedValues_[param->name] = alloca;
          if (semanticModel_) {
            if (auto *paramTypeNode =
                    dynamic_cast<ast::Type *>(param->type.get())) {
              registerDestructorForType(
                  alloca, semanticModel_->getTypeNodeType(paramTypeNode));
            }
          }
        }

        ++argIt;
        ++paramIndex;
      }
    }

    bool hasDefer = false;
    functionBodyIsCompound_ =
        dynamic_cast<ast::CompoundStmt *>(funcDecl->body.get()) != nullptr;
    labelScopeDepths_.clear();
    scopeIdMap_.clear();
  gotoPositions_.clear();
  labelPositions_.clear();
  deferScopeRanges_.clear();
  variableScopeRanges_.clear();
    nextScopeId_ = 0;
    activeScopeIds_.clear();
    if (auto *bodyStmt =
            dynamic_cast<ast::Statement *>(funcDecl->body.get())) {
      std::vector<int> scopeStack;
      collectLabelScopeDepths(bodyStmt, scopeStack, labelScopeDepths_,
                              scopeIdMap_, nextScopeId_);
      int positionCounter = 0;
      collectDeferPositionInfo(bodyStmt, positionCounter, gotoPositions_,
                               labelPositions_, deferScopeRanges_,
                               variableScopeRanges_);
      hasDefer = statementContainsDefer(bodyStmt);
    }
    llvm::Value *functionPrevHandler = nullptr;
    llvm::BasicBlock *functionCleanupBB = nullptr;

    if (hasDefer && !sehExceptionModel_) {
      llvm::PointerType *ptrTy = llvm::PointerType::getUnqual(context());
      auto *excHandler = getExceptionHandlerGlobal(module());
      auto *jmpBuf = builder()->CreateAlloca(
          llvm::ArrayType::get(llvm::Type::getInt8Ty(context()), 256),
          nullptr, "fn.jmpbuf");
      jmpBuf->setAlignment(llvm::Align(16));
      auto *oldHandler =
          builder()->CreateAlloca(ptrTy, nullptr, "fn.oldhandler");
      functionPrevHandler =
          builder()->CreateLoad(ptrTy, excHandler, "fn.prev.handler");
      builder()->CreateStore(functionPrevHandler, oldHandler);
      builder()->CreateStore(jmpBuf, excHandler);
      exceptionHandlerStack_.push_back(oldHandler);

llvm::Value *setjmpResult =
          emitSetjmpCall(jmpBuf, "fn.setjmp");
      llvm::Value *thrown = builder()->CreateICmpNE(
          setjmpResult,
          llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
          "fn.thrown");
      functionCleanupBB =
          llvm::BasicBlock::Create(context(), "fn.cleanup", function);
      llvm::BasicBlock *bodyBB =
          llvm::BasicBlock::Create(context(), "fn.body", function);
      builder()->CreateCondBr(thrown, functionCleanupBB, bodyBB);
      builder()->SetInsertPoint(bodyBB);
    }

    if (auto *stmt = dynamic_cast<ast::Statement *>(funcDecl->body.get())) {
      if (currentSretPtr_ && currentSretType_) {
        if (auto *sretStruct =
                llvm::dyn_cast<llvm::StructType>(currentSretType_)) {
          prepareRvoCandidate(stmt, sretStruct->getName().str());
        }
      }
      // 函数体顶层块的落出清理由收尾的共享链统一负责。
      suppressTopScopeCleanup_ = true;
      generateStatement(std::unique_ptr<ast::Statement>(
          static_cast<ast::Statement *>(funcDecl->body.release())));
      suppressTopScopeCleanup_ = false;

      // 检查函数是否还有基本块
      if (!function->empty()) {
        // 清理路径会追加新块，当前插入块才是正常落出出口。
        llvm::BasicBlock *lastBlock = builder()->GetInsertBlock();
        if (!lastBlock) {
          lastBlock = &function->back();
        }

        if (hasDefer && !sehExceptionModel_) {
          exceptionHandlerStack_.pop_back();
          llvm::PointerType *ptrTy = llvm::PointerType::getUnqual(context());
          auto *excHandler = getExceptionHandlerGlobal(module());
          builder()->SetInsertPoint(functionCleanupBB);
          emitCombinedCleanup(0, 0, false);
          builder()->CreateStore(functionPrevHandler, excHandler);

          llvm::Value *outerHandler =
              builder()->CreateLoad(ptrTy, excHandler, "fn.outer.handler");
          llvm::BasicBlock *rethrowBB =
              llvm::BasicBlock::Create(context(), "fn.rethrow", function);
          llvm::BasicBlock *abortBB =
              llvm::BasicBlock::Create(context(), "fn.abort", function);
          llvm::Value *noHandler = builder()->CreateICmpEQ(
              outerHandler, llvm::ConstantPointerNull::get(ptrTy),
              "fn.no.handler");
          builder()->CreateCondBr(noHandler, abortBB, rethrowBB);

          builder()->SetInsertPoint(rethrowBB);
          llvm::FunctionCallee longjmpFn = module()->getOrInsertFunction(
              "longjmp",
              llvm::FunctionType::get(llvm::Type::getVoidTy(context()),
                                      {ptrTy,
                                       llvm::Type::getInt32Ty(context())},
                                      false));
          builder()->CreateCall(longjmpFn,
                                {outerHandler,
                                 llvm::ConstantInt::get(
                                     llvm::Type::getInt32Ty(context()), 1)});
          builder()->CreateUnreachable();

          builder()->SetInsertPoint(abortBB);
          llvm::FunctionCallee abortFn = module()->getOrInsertFunction(
              "abort",
              llvm::FunctionType::get(llvm::Type::getVoidTy(context()), false));
          builder()->CreateCall(abortFn);
          builder()->CreateUnreachable();

          builder()->SetInsertPoint(lastBlock);
        }

        c_hat::debugStream() << "Debug: lastBlock = " << lastBlock->getName().str()
                  << std::endl;
        c_hat::debugStream() << "Debug: lastBlock has terminator = "
                  << (lastBlock->getTerminator() != nullptr) << std::endl;
        llvm::BasicBlock *fallthroughBB = lastBlock;
        if (!lastBlock->getTerminator()) {
          builder()->SetInsertPoint(lastBlock);
          c_hat::debugStream() << "Debug: Adding default return statement" << std::endl;

          // 检查是否有异常
          if (currentFunctionHasTry_) {
            llvm::Type *intType = llvm::Type::getInt32Ty(context());

            // 获取全局异常标志变量
            llvm::GlobalVariable *exceptionFlag =
                module()->getNamedGlobal("exception_flag");
            if (exceptionFlag) {
              llvm::Value *flag =
                  builder()->CreateLoad(intType, exceptionFlag, "load_flag");
              llvm::Value *hasException = builder()->CreateICmpNE(
                  flag, llvm::ConstantInt::get(intType, 0), "has_exception");

              // 创建异常处理块
              llvm::BasicBlock *normalReturnBlock = llvm::BasicBlock::Create(
                  context(), "normal_return", function);
              llvm::BasicBlock *catchBlock = llvm::BasicBlock::Create(
                  context(), "exception_catch", function);

              // 条件分支
              builder()->SetInsertPoint(lastBlock);
              builder()->CreateCondBr(hasException, catchBlock,
                                      normalReturnBlock);

              // 生成 catch 块代码
              builder()->SetInsertPoint(catchBlock);

              // 处理 catch 块
              for (auto &catchStmt : catchStmts_) {
                if (catchStmt->param) {
                  // 从全局变量读取异常值
                  llvm::GlobalVariable *exceptionValueVar =
                      module()->getNamedGlobal("exception_value");
                  if (exceptionValueVar) {
                    llvm::AllocaInst *alloca = builder()->CreateAlloca(
                        intType, nullptr, catchStmt->param->name);
                    llvm::Value *loadedException = builder()->CreateLoad(
                        intType, exceptionValueVar, "load_exception");
                    builder()->CreateStore(loadedException, alloca);
                    namedValues_[catchStmt->param->name] = alloca;
                  }
                }
                generateStatement(std::move(catchStmt->body));
              }

              // 生成正常返回块代码
              builder()->SetInsertPoint(normalReturnBlock);
            }
          }
          if (builder()->GetInsertBlock()) {
            fallthroughBB = builder()->GetInsertBlock();
          }
        }

        // 落出路径与所有 return 汇入同一条共享清理链。
        builder()->SetInsertPoint(fallthroughBB);
        const bool exitEmitted = finishCleanupFunction(
            function, fallthroughBB,
            (hasDefer && !sehExceptionModel_) ? functionPrevHandler : nullptr);

        if (!exitEmitted && !fallthroughBB->getTerminator()) {
          // 为已初始化的 late 变量调用析构函数
          for (const auto &[varName, info] : lateVariables_) {
            if (info.isInitialized) {
              // 这里需要添加析构函数调用的代码
              // 目前暂时跳过，因为析构函数的实现还未完成
            }
          }

          if (hasDefer && !sehExceptionModel_) {
            auto *excHandler = getExceptionHandlerGlobal(module());
            builder()->CreateStore(functionPrevHandler, excHandler);
          }

          if (returnType->isVoidTy()) {
            builder()->CreateRetVoid();
          } else {
            // 对于 int 类型，返回 0
            if (returnType->isIntegerTy()) {
              builder()->CreateRet(llvm::ConstantInt::get(returnType, 0));
            } else {
              builder()->CreateRet(llvm::Constant::getNullValue(returnType));
            }
          }
        }
      }
    }

    // 清理 catch 块
    catchStmts_.clear();
    currentFunctionHasTry_ = false;

    c_hat::debugStream() << "Debug: Before setting currentFunction_ back" << std::endl;
    currentFunction_ = prevFunction;
    rvoVariableDecl_ = nullptr;
    rvoVariableName_.clear();
    c_hat::debugStream() << "Debug: Before clearing deferExpressions_" << std::endl;
    deferExpressions_.clear();
  deferSiteScopes_.clear();
    deferFlags_.clear();
  deferSequence_.clear();
  nextCleanupSequence_ = 0;
  labelScopeDepths_.clear();
  destructorEntries_.clear();
  destructorScopeMarkers_.clear();
  loopDestructorMarkers_.clear();
  tryCleanupMarkers_.clear();
  deferStatements_.clear();
  deferBindings_.clear();
  }

  c_hat::debugStream() << "Debug: Before returning function" << std::endl;

  // 重置标记
  currentFunctionHasTry_ = false;

  return function;
}

llvm::Value *LLVMCodeGenerator::generateClassDecl(
    std::unique_ptr<ast::ClassDecl> classDecl) {
  std::vector<llvm::Type *> memberTypes;
  std::unordered_map<std::string, unsigned> memberIndices;
  std::vector<std::unique_ptr<ast::Node>> functions;

  classBaseNames_[classDecl->name] = classDecl->baseClass;
  if (hasReflectableAttribute(classDecl.get())) {
    reflectableClasses_.insert(classDecl->name);
  }

  // 先收集虚方法并继承基类虚表槽位。
  std::vector<std::string> methodNames;
  std::unordered_map<std::string, long long> methodParamCounts;
  std::unordered_map<std::string, std::string> fieldTypeNames;
  std::unordered_set<std::string> virtualMethodNames;
  bool declaresVirtual = false;
  bool hasDestructorDecl = false;
  bool declaresVirtualDestructor = false;
  for (auto &member : classDecl->members) {
    if (auto *funcDecl = dynamic_cast<ast::FunctionDecl *>(member.get())) {
      if (isUnspecializedPackFunction(funcDecl)) {
        continue;
      }
      if (funcDecl->name == classDecl->name) {
        continue;
      }
      if (funcDecl->name == "~" + classDecl->name) {
        hasDestructorDecl = true;
        if (funcDecl->specifiers.find("virtual") != std::string::npos ||
            funcDecl->specifiers.find("override") != std::string::npos) {
          declaresVirtualDestructor = true;
        }
        continue;
      }
      methodNames.push_back(funcDecl->name);
      methodParamCounts[funcDecl->name] =
          static_cast<long long>(funcDecl->params.size());
      if (funcDecl->specifiers.find("virtual") != std::string::npos ||
          funcDecl->specifiers.find("override") != std::string::npos) {
        declaresVirtual = true;
        virtualMethodNames.insert(funcDecl->name);
      }
    }
  }

  auto &declaredMethods = classDeclaredMethods_[classDecl->name];
  declaredMethods.insert(methodNames.begin(), methodNames.end());

  auto normalizeTypeName = [](std::string name) {
    for (char &c : name) {
      if (c == '.') {
        c = '_';
      }
    }
    return name;
  };
  std::vector<std::string> implementedInterfaces;
  auto addInterfaceName = [&](const std::string &rawName) {
    std::string name = normalizeTypeName(rawName);
    if (!name.empty() && interfaceNames_.count(name) > 0) {
      implementedInterfaces.push_back(name);
    }
  };
  addInterfaceName(classDecl->baseClass);
  for (const auto &name : classDecl->baseClasses) {
    addInterfaceName(name);
  }
  for (const auto &name : classDecl->interfaces) {
    addInterfaceName(name);
  }
  const bool implementsInterface = !implementedInterfaces.empty();
  classImplementedInterfaces_[classDecl->name] =
      std::unordered_set<std::string>(implementedInterfaces.begin(),
                                      implementedInterfaces.end());

  std::string baseName = normalizeTypeName(classDecl->baseClass);
  if (!baseName.empty()) {
    classBaseNames_[classDecl->name] = baseName;
  }
  const bool hasClassBase =
      !baseName.empty() && interfaceNames_.count(baseName) == 0;
  bool baseHasVTable =
      hasClassBase && classesWithVTable_.count(baseName) > 0;
  auto baseSlotsIt = virtualSlots_.find(baseName);

  // 只有根类引入虚表，或基类已有虚表时才使用 vptr。
  // 非虚基类 + 派生新虚方法/接口会改变基类字段偏移，当前不支持。
  bool hasVirtual =
      baseHasVTable ||
      (!hasClassBase &&
       (declaresVirtual || declaresVirtualDestructor || implementsInterface));
  auto &slots = virtualSlots_[classDecl->name];
  auto &vtableFuncs = vtableFunctions_[classDecl->name];
  if (baseHasVTable) {
    slots = baseSlotsIt->second;
    auto baseFuncsIt = vtableFunctions_.find(baseName);
    if (baseFuncsIt != vtableFunctions_.end()) {
      vtableFuncs = baseFuncsIt->second;
    }
  } else {
    slots.clear();
    vtableFuncs.clear();
  }

  if (hasVirtual) {
    for (const auto &methodName : methodNames) {
      bool isVirtualMethod =
          virtualMethodNames.count(methodName) > 0 ||
          (baseSlotsIt != virtualSlots_.end() &&
           baseSlotsIt->second.count(methodName) > 0);
      if (!isVirtualMethod) {
        continue;
      }
      auto slotIt = slots.find(methodName);
      unsigned slot = 0;
      if (slotIt == slots.end()) {
        slot = static_cast<unsigned>(slots.size());
        slots[methodName] = slot;
      } else {
        slot = slotIt->second;
      }
      if (vtableFuncs.size() <= slot) {
        vtableFuncs.resize(slot + 1);
      }
      vtableFuncs[slot] = classDecl->name + "_" + methodName;
    }
  }

  if (hasVirtual && (declaresVirtualDestructor || slots.count("~") > 0)) {
    unsigned slot = 0;
    auto slotIt = slots.find("~");
    if (slotIt == slots.end()) {
      slot = static_cast<unsigned>(slots.size());
      slots["~"] = slot;
    } else {
      slot = slotIt->second;
    }
    if (vtableFuncs.size() <= slot) {
      vtableFuncs.resize(slot + 1);
    }
    if (hasDestructorDecl) {
      vtableFuncs[slot] =
          classDecl->name + "_~" + classDecl->name;
    }
  }

  unsigned vtableSize = static_cast<unsigned>(vtableFuncs.size());
  if (implementsInterface) {
    unsigned interfaceEnd =
        interfaceBaseSlot_ + static_cast<unsigned>(interfaceMethods_.size());
    if (vtableSize < interfaceEnd) {
      vtableSize = interfaceEnd;
      vtableFuncs.resize(vtableSize);
    }

    std::function<std::string(const std::string &, const std::string &)>
        findMethodOwner = [&](const std::string &owner,
                              const std::string &method) -> std::string {
      auto declaredIt = classDeclaredMethods_.find(owner);
      if (declaredIt != classDeclaredMethods_.end() &&
          declaredIt->second.count(method)) {
        return owner;
      }
      auto basesIt = classBaseNames_.find(owner);
      if (basesIt != classBaseNames_.end() && !basesIt->second.empty()) {
        return findMethodOwner(basesIt->second, method);
      }
      return {};
    };

    for (const auto &methodName : interfaceMethods_) {
      auto slotIt = interfaceMethodSlots_.find(methodName);
      if (slotIt == interfaceMethodSlots_.end()) {
        continue;
      }
      std::string owner = findMethodOwner(classDecl->name, methodName);
      if (!owner.empty()) {
        vtableFuncs[interfaceBaseSlot_ + slotIt->second] =
            owner + "_" + methodName;
      }
    }
  }

  // 派生类重写接口方法时，更新继承来的接口槽位。
  if (vtableSize > interfaceBaseSlot_) {
    for (const auto &methodName : methodNames) {
      auto slotIt = interfaceMethodSlots_.find(methodName);
      if (slotIt == interfaceMethodSlots_.end()) {
        continue;
      }
      unsigned slot = interfaceBaseSlot_ + slotIt->second;
      if (slot < vtableFuncs.size()) {
        vtableFuncs[slot] = classDecl->name + "_" + methodName;
      }
    }
  }

  hasVirtual = hasVirtual || vtableSize > 0;
  const bool prependVptr = hasVirtual && !baseHasVTable;
  llvm::Type *ptrType = llvm::PointerType::get(context(), 0);
  if (prependVptr) {
    memberTypes.push_back(ptrType);
  }

  unsigned fieldOffset = prependVptr ? 1 : 0;
  if (!baseName.empty()) {
    auto baseIt = structTypes_.find(baseName);
    if (baseIt != structTypes_.end()) {
      llvm::StructType *baseType = baseIt->second;
      for (unsigned i = 0; i < baseType->getNumElements(); ++i) {
        memberTypes.push_back(baseType->getElementType(i));
      }
      auto baseInfoIt = structInfo_.find(baseName);
      if (baseInfoIt != structInfo_.end()) {
        for (const auto &[name, index] : baseInfoIt->second) {
          memberIndices[name] = index + fieldOffset;
        }
      }
    }
  }

  for (size_t i = 0; i < classDecl->members.size(); ++i) {
    auto &member = classDecl->members[i];
    if (auto *varDecl = dynamic_cast<ast::VariableDecl *>(member.get())) {
      if (auto *typeNode = dynamic_cast<ast::Type *>(varDecl->type.get())) {
        llvm::Type *memberType = generateType(typeNode);
        bool isStatic =
            varDecl->specifiers.find("static") != std::string::npos;
        if (isStatic) {
          llvm::Constant *initializer =
              llvm::Constant::getNullValue(memberType);
          if (auto *literal = dynamic_cast<ast::Literal *>(
                  varDecl->initializer.get())) {
            switch (literal->type) {
            case ast::Literal::Type::Integer:
              initializer = llvm::ConstantInt::get(
                  memberType, std::stoll(literal->value), true);
              break;
            case ast::Literal::Type::Floating:
              initializer =
                  llvm::ConstantFP::get(memberType,
                                        std::stod(literal->value));
              break;
            case ast::Literal::Type::Boolean:
              initializer = llvm::ConstantInt::get(
                  memberType, literal->value == "true" ? 1 : 0);
              break;
            case ast::Literal::Type::Character:
              initializer = llvm::ConstantInt::get(
                  memberType,
                  literal->value.empty() ? 0 : literal->value[0]);
              break;
            default:
              break;
            }
          }
          new llvm::GlobalVariable(
              *module(), memberType, false,
              llvm::GlobalValue::InternalLinkage, initializer,
              classDecl->name + "_" + varDecl->name);
          continue;
        }
        memberTypes.push_back(memberType);
        unsigned fieldIndex =
            static_cast<unsigned>(memberTypes.size() - 1);
        memberIndices[varDecl->name] = fieldIndex;
        std::string rttiFieldTypeName;
        if (semanticModel_) {
          if (auto fieldType = semanticModel_->getDeclarationType(varDecl)) {
            rttiFieldTypeName = fieldType->toString();
          }
        }
        if (rttiFieldTypeName.empty()) {
          if (auto *typeNode = dynamic_cast<ast::Type *>(varDecl->type.get())) {
            rttiFieldTypeName = typeNode->toString();
          }
        }
        fieldTypeNames[varDecl->name] = rttiFieldTypeName;

        std::string fieldClassName;
        std::vector<unsigned> fieldArrayDims;
        if (semanticModel_) {
          auto fieldType = semanticModel_->getDeclarationType(varDecl);
          while (auto fieldArray =
                     std::dynamic_pointer_cast<types::ArrayType>(fieldType)) {
            fieldArrayDims.push_back(
                static_cast<unsigned>(fieldArray->getSize()));
            fieldType = fieldArray->getElementType();
          }
          if (auto fieldClass =
                  std::dynamic_pointer_cast<types::ClassType>(fieldType)) {
            if (fieldClass->hasDestructor()) {
              fieldClassName = fieldClass->getName();
            }
          }
        }
        if (fieldClassName.empty()) {
          ast::Type *currentType =
              dynamic_cast<ast::Type *>(varDecl->type.get());
          while (auto *arrayField =
                     dynamic_cast<ast::ArrayType *>(currentType)) {
            unsigned arraySize = 0;
            if (auto *sizeLiteral =
                    dynamic_cast<ast::Literal *>(arrayField->size.get())) {
              if (sizeLiteral->type == ast::Literal::Type::Integer) {
                arraySize =
                    static_cast<unsigned>(std::stoul(sizeLiteral->value));
              }
            }
            fieldArrayDims.push_back(arraySize);
            currentType = arrayField->baseType.get();
          }
          if (auto *namedField = dynamic_cast<ast::NamedType *>(currentType)) {
            fieldClassName = namedField->name;
          }
        }
        if (!fieldClassName.empty()) {
          classFieldDestructors_[classDecl->name].push_back(
              {fieldIndex, fieldArrayDims,
               fieldClassName + "_~" + fieldClassName});
        }

        // 字段默认构造：AST/语义能确定 class 类型时记录，生成时再确认
        // 构造函数确实存在，避免把无默认构造的类型当作可构造。
        if (!fieldClassName.empty()) {
          bool hasDefaultCtor = false;
          if (semanticModel_) {
            auto fieldType = semanticModel_->getDeclarationType(varDecl);
            while (auto fieldArray =
                       std::dynamic_pointer_cast<types::ArrayType>(fieldType)) {
              fieldType = fieldArray->getElementType();
            }
            if (auto fieldClass =
                    std::dynamic_pointer_cast<types::ClassType>(fieldType)) {
              const auto *constructor =
                  fieldClass->getMethod(fieldClass->getName());
              hasDefaultCtor =
                  constructor && constructor->paramTypes.empty();
            }
          }
          (void)hasDefaultCtor;
          if (!varDecl->initializer) {
            classFieldConstructors_[classDecl->name].push_back(
                {fieldIndex, fieldArrayDims,
                 fieldClassName + "_" + fieldClassName});
          }
        }

        if (varDecl->initializer) {
          if (auto cloned = cloneExpression(varDecl->initializer.get())) {
            classFieldInitializers_[classDecl->name].push_back(
                {fieldIndex, std::move(cloned)});
          }
        }
      }
    } else if (auto *funcDecl =
                   dynamic_cast<ast::FunctionDecl *>(member.get())) {
      if (isUnspecializedPackFunction(funcDecl)) {
        continue;
      }
      functions.push_back(std::move(member));
    } else if (dynamic_cast<ast::GetterDecl *>(member.get()) ||
               dynamic_cast<ast::SetterDecl *>(member.get())) {
      functions.push_back(std::move(member));
    }
  }

  if (memberTypes.empty()) {
    memberTypes.push_back(llvm::Type::getInt8Ty(context()));
  }

  llvm::StructType *classType =
      llvm::StructType::create(context(), memberTypes, classDecl->name);
  structTypes_[classDecl->name] = classType;
  structInfo_[classDecl->name] = memberIndices;

  if (hasReflectableAttribute(classDecl.get())) {
    RttiTypeMeta meta;
    meta.name = classDecl->name;
    if (auto baseMeta = rttiTypeMetas_.find(baseName);
        baseMeta != rttiTypeMetas_.end()) {
      meta.fields = baseMeta->second.fields;
      meta.methods = baseMeta->second.methods;
    }
    std::vector<std::pair<unsigned, std::string>> orderedFields;
    for (const auto &[fieldName, fieldIndex] : memberIndices) {
      if (fieldName == "rtti") {
        continue;
      }
      orderedFields.emplace_back(fieldIndex, fieldName);
    }
    std::sort(orderedFields.begin(), orderedFields.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });
    for (const auto &entry : orderedFields) {
      const std::string &fieldName = entry.second;
      bool alreadyInherited =
          std::any_of(meta.fields.begin(), meta.fields.end(),
                      [&](const RttiFieldMeta &field) {
                        return field.name == fieldName;
                      });
      if (alreadyInherited) {
        continue;
      }
      std::string typeName;
      if (auto typeIt = fieldTypeNames.find(fieldName);
          typeIt != fieldTypeNames.end()) {
        typeName = typeIt->second;
      }
      long long fieldOffset = 0;
      long long fieldSize = 0;
      if (classType->getNumElements() > entry.first) {
        const auto &layout =
            module()->getDataLayout().getStructLayout(classType);
        fieldOffset =
            static_cast<long long>(layout->getElementOffset(entry.first));
        fieldSize = static_cast<long long>(
            module()
                ->getDataLayout()
                .getTypeAllocSize(classType->getElementType(entry.first))
                .getFixedValue());
      }
      meta.fields.push_back(
          {fieldName, std::move(typeName), fieldOffset, fieldSize});
    }
    for (const auto &methodName : methodNames) {
      long long paramCount = 0;
      if (auto countIt = methodParamCounts.find(methodName);
          countIt != methodParamCounts.end()) {
        paramCount = countIt->second;
      }
      auto existing = std::find_if(
          meta.methods.begin(), meta.methods.end(),
          [&](const RttiMethodMeta &method) { return method.name == methodName; });
      if (existing != meta.methods.end()) {
        existing->paramCount = paramCount;
      } else {
        meta.methods.push_back({methodName, paramCount});
      }
    }
    rttiTypeMetas_[classDecl->name] = std::move(meta);
    rttiTypeOrder_.push_back(classDecl->name);
  }

  if (hasVirtual) {
    classesWithVTable_.insert(classDecl->name);
    auto *vtableType = llvm::ArrayType::get(ptrType, vtableSize);
    auto *vtable = new llvm::GlobalVariable(
        *module(), vtableType, true, llvm::GlobalValue::InternalLinkage,
        llvm::Constant::getNullValue(vtableType),
        classDecl->name + "__vtable");
    vtables_[classDecl->name] = vtable;
  }

  if (deferMemberBodies_) {
    for (auto &funcNode : functions) {
      deferredMemberBodies_.push_back(
          {std::move(funcNode), classDecl->name});
    }
  } else {
    for (auto &funcNode : functions) {
      if (dynamic_cast<ast::FunctionDecl *>(funcNode.get())) {
        auto funcDecl = std::unique_ptr<ast::FunctionDecl>(
            static_cast<ast::FunctionDecl *>(funcNode.release()));
        bool isConstructor = (funcDecl->name == classDecl->name);
        bool isDestructor =
            (!funcDecl->name.empty() && funcDecl->name[0] == '~');
        generateClassMemberFunction(std::move(funcDecl), classDecl->name,
                                    isConstructor, isDestructor);
      } else if (dynamic_cast<ast::GetterDecl *>(funcNode.get())) {
        auto getterDecl = std::unique_ptr<ast::GetterDecl>(
            static_cast<ast::GetterDecl *>(funcNode.release()));
        generateGetterDecl(std::move(getterDecl), classDecl->name);
      } else if (dynamic_cast<ast::SetterDecl *>(funcNode.get())) {
        auto setterDecl = std::unique_ptr<ast::SetterDecl>(
            static_cast<ast::SetterDecl *>(funcNode.release()));
        generateSetterDecl(std::move(setterDecl), classDecl->name);
      }
    }
  }

  return nullptr;
}

llvm::Value *LLVMCodeGenerator::generateStructDecl(
    std::unique_ptr<ast::StructDecl> structDecl) {
  std::vector<llvm::Type *> memberTypes;
  std::unordered_map<std::string, unsigned> memberIndices;
  std::vector<std::unique_ptr<ast::Node>> functions;

  for (auto &member : structDecl->members) {
    if (auto *varDecl = dynamic_cast<ast::VariableDecl *>(member.get())) {
      if (auto *typeNode = dynamic_cast<ast::Type *>(varDecl->type.get())) {
        llvm::Type *memberType = generateType(typeNode);
        memberTypes.push_back(memberType);
        memberIndices[varDecl->name] =
            static_cast<unsigned>(memberTypes.size() - 1);
      }
    } else if (auto *funcDecl =
                   dynamic_cast<ast::FunctionDecl *>(member.get())) {
      if (isUnspecializedPackFunction(funcDecl)) {
        continue;
      }
      functions.push_back(std::move(member));
    } else if (dynamic_cast<ast::GetterDecl *>(member.get()) ||
               dynamic_cast<ast::SetterDecl *>(member.get())) {
      functions.push_back(std::move(member));
    }
  }

  if (memberTypes.empty()) {
    memberTypes.push_back(llvm::Type::getInt8Ty(context()));
  }

  llvm::StructType *structType =
      llvm::StructType::create(context(), memberTypes, structDecl->name);
  structTypes_[structDecl->name] = structType;
  structInfo_[structDecl->name] = memberIndices;
  structValueTypes_.insert(structDecl->name);

  if (deferMemberBodies_) {
    for (auto &funcNode : functions) {
      deferredMemberBodies_.push_back(
          {std::move(funcNode), structDecl->name});
    }
  } else {
    for (auto &funcNode : functions) {
      if (auto *funcDecl =
              dynamic_cast<ast::FunctionDecl *>(funcNode.get())) {
        auto owned = std::unique_ptr<ast::FunctionDecl>(
            static_cast<ast::FunctionDecl *>(funcNode.release()));
        bool isConstructor = (owned->name == structDecl->name);
        bool isDestructor =
            (!owned->name.empty() && owned->name[0] == '~');
        generateClassMemberFunction(std::move(owned), structDecl->name,
                                    isConstructor, isDestructor);
      } else if (auto *getterDecl =
                     dynamic_cast<ast::GetterDecl *>(funcNode.get())) {
        auto owned = std::unique_ptr<ast::GetterDecl>(
            static_cast<ast::GetterDecl *>(funcNode.release()));
        generateGetterDecl(std::move(owned), structDecl->name);
      } else if (auto *setterDecl =
                     dynamic_cast<ast::SetterDecl *>(funcNode.get())) {
        auto owned = std::unique_ptr<ast::SetterDecl>(
            static_cast<ast::SetterDecl *>(funcNode.release()));
        generateSetterDecl(std::move(owned), structDecl->name);
      }
    }
  }

  return nullptr;
}

llvm::Value *LLVMCodeGenerator::generateClassMemberFunction(
    std::unique_ptr<ast::FunctionDecl> funcDecl, const std::string &className,
    bool isConstructor, bool isDestructor) {
  llvm::StructType *classType = structTypes_[className];
  llvm::PointerType *thisType = classType->getPointerTo();

  // 拷贝构造 C(C& other) / 移动构造 C(C~ other) 使用独立符号，
  // 避免与普通构造函数 C_C 冲突。
  bool isCopyCtor = false;
  bool isMoveCtor = false;
  bool isCopyAssign = false;
  bool isMoveAssign = false;
  if (isConstructor && funcDecl->params.size() == 1) {
    if (auto *param =
            dynamic_cast<ast::Parameter *>(funcDecl->params[0].get())) {
      if (auto *ref =
              dynamic_cast<ast::ReferenceType *>(param->type.get())) {
        if (auto *named =
                dynamic_cast<ast::NamedType *>(ref->baseType.get());
            named && named->name == className) {
          if (ref->isMove) {
            isMoveCtor = true;
          } else {
            isCopyCtor = true;
          }
        }
      }
    }
  }
  if (funcDecl->name == "operator=" && funcDecl->params.size() == 1) {
    if (auto *param =
            dynamic_cast<ast::Parameter *>(funcDecl->params[0].get())) {
      if (auto *ref =
              dynamic_cast<ast::ReferenceType *>(param->type.get())) {
        if (auto *named =
                dynamic_cast<ast::NamedType *>(ref->baseType.get());
            named && named->name == className) {
          if (ref->isMove) {
            isMoveAssign = true;
          } else {
            isCopyAssign = true;
          }
        }
      }
    }
  }

  std::vector<llvm::Type *> paramTypes;
  if (!funcDecl->isStatic) {
    paramTypes.push_back(thisType);
  }

  for (auto &paramNode : funcDecl->params) {
    if (auto *param = dynamic_cast<ast::Parameter *>(paramNode.get())) {
      if (param->type) {
        if (auto *typeNode = dynamic_cast<ast::Type *>(param->type.get())) {
          llvm::Type *paramType = generateType(typeNode);
          paramTypes.push_back(paramType);
        }
      }
    }
  }

  llvm::Type *returnType = llvm::Type::getVoidTy(context());
  if (!isConstructor && !isDestructor && funcDecl->returnType) {
    if (auto *typeNode =
            dynamic_cast<ast::Type *>(funcDecl->returnType.get())) {
      returnType = generateType(typeNode);
    }
  }

  bool usesSret =
      !isConstructor && !isDestructor && functionUsesSret(funcDecl.get());
  llvm::Type *llvmReturnType =
      usesSret ? llvm::Type::getVoidTy(context()) : returnType;
  std::vector<llvm::Type *> llvmParamTypes = paramTypes;
  if (usesSret) {
    llvmParamTypes.insert(llvmParamTypes.begin(),
                          llvm::PointerType::getUnqual(context()));
  }
  llvm::FunctionType *funcType =
      llvm::FunctionType::get(llvmReturnType, llvmParamTypes, false);

  std::string mangledName =
      isCopyCtor ? className + "__copy_ctor"
                 : isMoveCtor ? className + "__move_ctor"
                              : isCopyAssign ? className + "__copy_assign"
                                             : isMoveAssign
                                                   ? className + "__move_assign"
                                                   : className + "_" +
                                                         funcDecl->name;
  llvm::Function *function = module()->getFunction(mangledName);
  if (function && !function->empty()) {
    functions_[mangledName] = function;
    return function;
  }
  if (!function) {
    function = llvm::Function::Create(
        funcType, llvm::Function::ExternalLinkage, mangledName, module());
  }

  if (usesSret) {
    sretFunctions_.insert(mangledName);
    sretReturnTypes_[mangledName] = returnType;
  }

  if (funcDecl->body) {
    llvm::BasicBlock *entryBlock =
        llvm::BasicBlock::Create(context(), "entry", function);
    builder()->SetInsertPoint(entryBlock);

    auto prevFunction = currentFunction_;
    currentFunction_ = function;

    namedValues_.clear();
    referenceValues_.clear();
  
      deferExpressions_.clear();
  deferSiteScopes_.clear();
    deferFlags_.clear();
  deferSequence_.clear();
  nextCleanupSequence_ = 0;
  labelScopeDepths_.clear();
  destructorEntries_.clear();
  destructorScopeMarkers_.clear();
  loopDestructorMarkers_.clear();
  tryCleanupMarkers_.clear();
  deferStatements_.clear();
    lateVariables_.clear();
  lateUninitialized_.clear();
  pendingSretDestinations_.clear();
    deferBindings_.clear();
    beginCleanupFunction(function);

    auto prevClassName = currentClassName_;
    currentClassName_ = className;

    // 处理 self 指针（静态方法没有 self）。
    auto argIt = function->args().begin();
    currentSretPtr_ = nullptr;
    currentSretType_ = nullptr;
    if (usesSret && argIt != function->args().end()) {
      currentSretPtr_ = &(*argIt++);
      currentSretPtr_->setName("sret");
      currentSretType_ = returnType;
    }
    llvm::Value *thisArg = nullptr;
    bool isMovableSelfMethod = false;
    for (const auto &paramNode : funcDecl->params) {
      if (auto *param = dynamic_cast<ast::Parameter *>(paramNode.get())) {
        if (param->isSelf && param->isSelfMovable) {
          isMovableSelfMethod = true;
          break;
        }
      }
    }
    if (!funcDecl->isStatic) {
      thisArg = &(*argIt++);
      thisArg->setName("self");
      // 成员函数体内通过 self 访问当前对象；单继承下 base 与 self 同址。
      namedValues_["self"] = thisArg;
      namedValues_["base"] = thisArg;
      // self~ 移动接收者：接收者所有权已转移进方法，方法返回/异常清理时
      // 自动析构一次，调用方的析构 flag 已在调用点关闭。
      if (isMovableSelfMethod) {
        registerDestructorForClassName(thisArg, className);
      }
    }

    // 处理其他参数
    size_t paramIndex = 0;
    for (; argIt != function->args().end(); ++argIt, ++paramIndex) {
      if (auto *param = dynamic_cast<ast::Parameter *>(
              funcDecl->params[paramIndex].get())) {
        llvm::Value *arg = &(*argIt);
        arg->setName(param->name);
        if (dynamic_cast<ast::ReferenceType *>(param->type.get())) {
          namedValues_[param->name] = arg;
          referenceValues_.insert(param->name);
        } else {
          llvm::AllocaInst *alloca =
              builder()->CreateAlloca(arg->getType(), nullptr, param->name);
          builder()->CreateStore(arg, alloca);
          namedValues_[param->name] = alloca;
          if (semanticModel_) {
            if (auto *paramTypeNode =
                    dynamic_cast<ast::Type *>(param->type.get())) {
              registerDestructorForType(
                  alloca, semanticModel_->getTypeNodeType(paramTypeNode));
            }
          }
        }
      }
    }

    // 派生类构造函数：调用基类构造函数。
    if (isConstructor) {
      auto baseIt = classBaseNames_.find(className);
      bool baseConstructed = false;
      // 派生类拷贝/移动构造：优先调用基类的拷贝/移动构造。
      if ((isCopyCtor || isMoveCtor) && baseIt != classBaseNames_.end() &&
          !baseIt->second.empty()) {
        std::string baseClassName = baseIt->second;
        auto baseCopyMoveIt = functions_.find(
            baseClassName +
            (isMoveCtor ? "__move_ctor" : "__copy_ctor"));
        if (baseCopyMoveIt != functions_.end()) {
          llvm::Value *otherArg = nullptr;
          if (auto *param = dynamic_cast<ast::Parameter *>(
                  funcDecl->params[0].get())) {
            auto it = namedValues_.find(param->name);
            if (it != namedValues_.end()) {
              otherArg = it->second;
            }
          }
          if (otherArg) {
            builder()->CreateCall(baseCopyMoveIt->second,
                                  {thisArg, otherArg});
            baseConstructed = true;
          }
        }
      }
      if (!baseConstructed && baseIt != classBaseNames_.end() &&
          !baseIt->second.empty()) {
        std::string baseClassName = baseIt->second;
        auto baseCtorIt =
            functions_.find(baseClassName + "_" + baseClassName);
        if (baseCtorIt != functions_.end() &&
            (funcDecl->baseCall ||
             baseCtorIt->second->arg_size() == 1)) {
          std::vector<llvm::Value *> baseArgs = {thisArg};
          if (funcDecl->baseCall) {
            llvm::Value *baseArg =
                generateExpression(std::move(funcDecl->baseCall));
            if (baseArg) {
              baseArgs.push_back(baseArg);
            }
          }
          builder()->CreateCall(baseCtorIt->second, baseArgs);
        }
      }

      // 构造函数在基类构造之后写入当前类虚表指针。
      auto vtableIt = vtables_.find(className);
      auto structIt = structTypes_.find(className);
      if (vtableIt != vtables_.end() && structIt != structTypes_.end()) {
        llvm::Type *ptrType = llvm::PointerType::get(context(), 0);
        llvm::Value *vptrField =
            builder()->CreateStructGEP(structIt->second, thisArg, 0,
                                       "vptr.field");
        llvm::Value *vtablePtr =
            builder()->CreateBitCast(vtableIt->second, ptrType, "vtable.ptr");
        builder()->CreateStore(vtablePtr, vptrField);
      }

      // [Reflectable] 类：把当前动态类型名写入 rtti 字段。
      if (reflectableClasses_.count(className) > 0 &&
          structIt != structTypes_.end()) {
        auto infoIt = structInfo_.find(className);
        if (infoIt != structInfo_.end()) {
          auto rttiFieldIt = infoIt->second.find("rtti");
          if (rttiFieldIt != infoIt->second.end()) {
            llvm::Value *rttiField = builder()->CreateStructGEP(
                structIt->second, thisArg, rttiFieldIt->second,
                "rtti.field");
            llvm::StructType *lvType =
                static_cast<llvm::StructType *>(getLiteralViewType());
            std::string globalName = className + "__rtti_name";
            llvm::GlobalVariable *nameGlobal =
                module()->getNamedGlobal(globalName);
            if (!nameGlobal) {
              llvm::Constant *strConst =
                  llvm::ConstantDataArray::getString(context(), className, true);
              nameGlobal = new llvm::GlobalVariable(
                  *module(), strConst->getType(), true,
                  llvm::GlobalValue::PrivateLinkage, strConst, globalName);
            }
            llvm::Constant *zero =
                llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0);
            llvm::Value *indices[] = {zero, zero};
            llvm::Value *namePtr = builder()->CreateInBoundsGEP(
                nameGlobal->getValueType(), nameGlobal,
                llvm::ArrayRef<llvm::Value *>(indices, 2), "rtti.name.ptr");
            llvm::Value *rttiValue = llvm::UndefValue::get(lvType);
            rttiValue = builder()->CreateInsertValue(
                rttiValue, namePtr, 0, "rtti.name.view");
            rttiValue = builder()->CreateInsertValue(
                rttiValue,
                llvm::ConstantInt::get(
                    llvm::Type::getInt64Ty(context()), className.size()),
                1, "rtti.name.view");
            builder()->CreateStore(rttiValue, rttiField);
          }
        }
      }

      auto initializersIt = classFieldInitializers_.find(className);
      if (initializersIt != classFieldInitializers_.end()) {
        for (const auto &field : initializersIt->second) {
          llvm::Value *fieldPtr = builder()->CreateStructGEP(
              structTypes_[className], thisArg, field.fieldIndex,
              "field.init.ptr");
          llvm::Type *fieldType =
              structTypes_[className]->getElementType(field.fieldIndex);
          if (auto *arrayInit =
                  dynamic_cast<ast::ArrayInitExpr *>(field.expression.get())) {
            if (fieldType->isArrayTy()) {
              emitArrayLiteralInitialization(
                  llvm::cast<llvm::ArrayType>(fieldType), fieldPtr, arrayInit);
              continue;
            }
          }
          if (auto value = generateExpression(cloneExpression(field.expression.get()))) {
            if (value->getType() != fieldType) {
              value = coerceScalarNumericType(value, fieldType, *builder(),
                                              "field.init.cast");
            }
            builder()->CreateStore(value, fieldPtr);
          }
        }
      }

      auto fieldsIt = classFieldConstructors_.find(className);
      if (fieldsIt != classFieldConstructors_.end()) {
        for (const auto &field : fieldsIt->second) {
          auto ctorIt = functions_.find(field.destructorName);
          if (ctorIt == functions_.end() ||
              ctorIt->second->arg_size() != 1) {
            continue;
          }
          llvm::Value *fieldPtr = builder()->CreateStructGEP(
              structTypes_[className], thisArg, field.fieldIndex,
              "field.ctor.ptr");
          if (!field.arrayDims.empty()) {
            llvm::Type *fieldType =
                structTypes_[className]->getElementType(field.fieldIndex);
            std::vector<unsigned> indices(field.arrayDims.size(), 0);
            bool done = false;
            while (!done) {
              std::vector<llvm::Value *> gepIndices;
              gepIndices.push_back(llvm::ConstantInt::get(
                  llvm::Type::getInt32Ty(context()), 0));
              for (unsigned index : indices) {
                gepIndices.push_back(llvm::ConstantInt::get(
                    llvm::Type::getInt32Ty(context()), index));
              }
              llvm::Value *elementPtr = builder()->CreateGEP(
                  fieldType, fieldPtr, gepIndices, "field.ctor.elem");
              builder()->CreateCall(ctorIt->second, {elementPtr});

              done = true;
              for (size_t dim = indices.size(); dim > 0; --dim) {
                if (++indices[dim - 1] < field.arrayDims[dim - 1]) {
                  done = false;
                  break;
                }
                indices[dim - 1] = 0;
              }
            }
          } else {
            builder()->CreateCall(ctorIt->second, {fieldPtr});
          }
        }
      }
    }

    bool hasDefer = false;
    functionBodyIsCompound_ =
        dynamic_cast<ast::CompoundStmt *>(funcDecl->body.get()) != nullptr;
    labelScopeDepths_.clear();
    scopeIdMap_.clear();
  gotoPositions_.clear();
  labelPositions_.clear();
  deferScopeRanges_.clear();
  variableScopeRanges_.clear();
    nextScopeId_ = 0;
    activeScopeIds_.clear();
    if (auto *bodyStmt =
            dynamic_cast<ast::Statement *>(funcDecl->body.get())) {
      std::vector<int> scopeStack;
      collectLabelScopeDepths(bodyStmt, scopeStack, labelScopeDepths_,
                              scopeIdMap_, nextScopeId_);
      int positionCounter = 0;
      collectDeferPositionInfo(bodyStmt, positionCounter, gotoPositions_,
                               labelPositions_, deferScopeRanges_,
                               variableScopeRanges_);
      hasDefer = statementContainsDefer(bodyStmt);
    }
    llvm::Value *functionPrevHandler = nullptr;
    llvm::BasicBlock *functionCleanupBB = nullptr;

    if (hasDefer && !sehExceptionModel_) {
      llvm::PointerType *ptrTy = llvm::PointerType::getUnqual(context());
      auto *excHandler = getExceptionHandlerGlobal(module());
      auto *jmpBuf = builder()->CreateAlloca(
          llvm::ArrayType::get(llvm::Type::getInt8Ty(context()), 256),
          nullptr, "fn.jmpbuf");
      jmpBuf->setAlignment(llvm::Align(16));
      auto *oldHandler =
          builder()->CreateAlloca(ptrTy, nullptr, "fn.oldhandler");
      functionPrevHandler =
          builder()->CreateLoad(ptrTy, excHandler, "fn.prev.handler");
      builder()->CreateStore(functionPrevHandler, oldHandler);
      builder()->CreateStore(jmpBuf, excHandler);
      exceptionHandlerStack_.push_back(oldHandler);

llvm::Value *setjmpResult =
          emitSetjmpCall(jmpBuf, "fn.setjmp");
      llvm::Value *thrown = builder()->CreateICmpNE(
          setjmpResult,
          llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
          "fn.thrown");
      functionCleanupBB =
          llvm::BasicBlock::Create(context(), "fn.cleanup", function);
      llvm::BasicBlock *bodyBB =
          llvm::BasicBlock::Create(context(), "fn.body", function);
      builder()->CreateCondBr(thrown, functionCleanupBB, bodyBB);
      builder()->SetInsertPoint(bodyBB);
    }

    // 处理函数体
    if (auto *stmt = dynamic_cast<ast::Statement *>(funcDecl->body.get())) {
      if (currentSretPtr_ && currentSretType_) {
        if (auto *sretStruct =
                llvm::dyn_cast<llvm::StructType>(currentSretType_)) {
          prepareRvoCandidate(stmt, sretStruct->getName().str());
        }
      }
      // 函数体顶层块的落出清理由收尾的共享链统一负责。
      suppressTopScopeCleanup_ = true;
      generateStatement(std::unique_ptr<ast::Statement>(
          static_cast<ast::Statement *>(funcDecl->body.release())));
      suppressTopScopeCleanup_ = false;

      llvm::BasicBlock *lastBlock = builder()->GetInsertBlock();
      if (!lastBlock) {
        lastBlock = &function->back();
      }

      if (hasDefer && !sehExceptionModel_) {
        exceptionHandlerStack_.pop_back();
        llvm::PointerType *ptrTy = llvm::PointerType::getUnqual(context());
        auto *excHandler = getExceptionHandlerGlobal(module());
        builder()->SetInsertPoint(functionCleanupBB);
        emitCombinedCleanup(0, 0, false);
        builder()->CreateStore(functionPrevHandler, excHandler);

        llvm::Value *outerHandler =
            builder()->CreateLoad(ptrTy, excHandler, "fn.outer.handler");
        llvm::BasicBlock *rethrowBB =
            llvm::BasicBlock::Create(context(), "fn.rethrow", function);
        llvm::BasicBlock *abortBB =
            llvm::BasicBlock::Create(context(), "fn.abort", function);
        llvm::Value *noHandler = builder()->CreateICmpEQ(
            outerHandler, llvm::ConstantPointerNull::get(ptrTy),
            "fn.no.handler");
        builder()->CreateCondBr(noHandler, abortBB, rethrowBB);

        builder()->SetInsertPoint(rethrowBB);
        llvm::FunctionCallee longjmpFn = module()->getOrInsertFunction(
            "longjmp",
            llvm::FunctionType::get(llvm::Type::getVoidTy(context()),
                                    {ptrTy,
                                     llvm::Type::getInt32Ty(context())},
                                    false));
        builder()->CreateCall(longjmpFn,
                              {outerHandler,
                               llvm::ConstantInt::get(
                                   llvm::Type::getInt32Ty(context()), 1)});
        builder()->CreateUnreachable();

        builder()->SetInsertPoint(abortBB);
        llvm::FunctionCallee abortFn = module()->getOrInsertFunction(
            "abort",
            llvm::FunctionType::get(llvm::Type::getVoidTy(context()), false));
        builder()->CreateCall(abortFn);
        builder()->CreateUnreachable();

        builder()->SetInsertPoint(lastBlock);
      }

      // 析构函数在 ret 之前销毁字段与基类子对象。
      auto emitFieldDestructors = [&]() {
        if (!isDestructor) {
          return;
        }
        auto fieldsIt = classFieldDestructors_.find(className);
        if (fieldsIt != classFieldDestructors_.end()) {
          llvm::Type *ptrType = llvm::PointerType::get(context(), 0);
          auto *dtorType = llvm::FunctionType::get(
              llvm::Type::getVoidTy(context()), {ptrType}, false);
          for (auto it = fieldsIt->second.rbegin();
               it != fieldsIt->second.rend(); ++it) {
            auto dtorIt = functions_.find(it->destructorName);
            if (dtorIt == functions_.end()) {
              continue;
            }
            llvm::Value *fieldPtr = builder()->CreateStructGEP(
                structTypes_[className], thisArg, it->fieldIndex,
                "field.dtor.ptr");
            if (!it->arrayDims.empty()) {
              llvm::Type *fieldType =
                  structTypes_[className]->getElementType(it->fieldIndex);
              std::vector<unsigned> indices(it->arrayDims.size(), 0);
              bool done = false;
              while (!done) {
                std::vector<llvm::Value *> gepIndices;
                gepIndices.push_back(llvm::ConstantInt::get(
                    llvm::Type::getInt32Ty(context()), 0));
                for (unsigned index : indices) {
                  gepIndices.push_back(llvm::ConstantInt::get(
                      llvm::Type::getInt32Ty(context()), index));
                }
                llvm::Value *elementPtr = builder()->CreateGEP(
                    fieldType, fieldPtr, gepIndices, "field.dtor.elem");
                builder()->CreateCall(dtorIt->second, {elementPtr});

                done = true;
                for (size_t dim = indices.size(); dim > 0; --dim) {
                  if (++indices[dim - 1] < it->arrayDims[dim - 1]) {
                    done = false;
                    break;
                  }
                  indices[dim - 1] = 0;
                }
              }
            } else {
              builder()->CreateCall(dtorIt->second, {fieldPtr});
            }
          }
        }

        auto baseIt = classBaseNames_.find(className);
        if (baseIt != classBaseNames_.end() && !baseIt->second.empty() &&
            structTypes_.count(baseIt->second) > 0) {
          std::string baseDtor =
              baseIt->second + "_~" + baseIt->second;
          auto dtorIt = functions_.find(baseDtor);
          if (dtorIt != functions_.end()) {
            builder()->CreateCall(dtorIt->second, {thisArg});
          }
        }
      };

      builder()->SetInsertPoint(lastBlock);
      const bool exitEmitted = finishCleanupFunction(
          function, lastBlock,
          (hasDefer && !sehExceptionModel_) ? functionPrevHandler : nullptr,
          isDestructor ? std::function<void()>(emitFieldDestructors)
                       : std::function<void()>());

      if (!exitEmitted && !lastBlock->getTerminator()) {
        // 为已初始化的 late 变量调用析构函数
        for (const auto &[varName, info] : lateVariables_) {
          if (info.isInitialized) {
            // 这里需要添加析构函数调用的代码
            // 目前暂时跳过，因为析构函数的实现还未完成
          }
        }

        if (hasDefer && !sehExceptionModel_) {
          auto *excHandler = getExceptionHandlerGlobal(module());
          builder()->CreateStore(functionPrevHandler, excHandler);
        }

        emitFieldDestructors();

        if (returnType->isVoidTy()) {
          builder()->CreateRetVoid();
        } else {
          builder()->CreateRet(llvm::Constant::getNullValue(returnType));
        }
      }
    }

    currentFunction_ = prevFunction;
    rvoVariableDecl_ = nullptr;
    rvoVariableName_.clear();
    currentClassName_ = prevClassName;
    currentSretPtr_ = nullptr;
    currentSretType_ = nullptr;
    currentSretPtr_ = nullptr;
    currentSretType_ = nullptr;
    deferExpressions_.clear();
  deferSiteScopes_.clear();
    deferFlags_.clear();
  deferSequence_.clear();
  nextCleanupSequence_ = 0;
  labelScopeDepths_.clear();
  destructorEntries_.clear();
  destructorScopeMarkers_.clear();
  loopDestructorMarkers_.clear();
  tryCleanupMarkers_.clear();
  deferStatements_.clear();
  deferBindings_.clear();
  }

  functions_[mangledName] = function;
  return function;
}

llvm::AllocaInst *
LLVMCodeGenerator::createEntryAlloca(llvm::Type *type,
                                     const std::string &name) {
  llvm::Function *func = currentFunction_;
  if (!func) {
    llvm::BasicBlock *block = builder()->GetInsertBlock();
    if (!block) {
      return builder()->CreateAlloca(type, nullptr, name);
    }
    func = block->getParent();
  }
  llvm::IRBuilder<> entryBuilder(&func->getEntryBlock(),
                                 func->getEntryBlock().begin());
  return entryBuilder.CreateAlloca(type, nullptr, name);
}

// ADR 008：以下 wrapper 仅做转发，类型降低规则的唯一实现是 TypeLowering。
llvm::StructType *LLVMCodeGenerator::getOrCreateInterfaceFatType(
    const std::string &interfaceName) {
  return typeLowering_.getOrCreateInterfaceFatType(interfaceName);
}

llvm::StructType *LLVMCodeGenerator::getOrCreateSliceType(
    llvm::Type *elementType) {
  return typeLowering_.getOrCreateSliceType(elementType);
}

llvm::Type *LLVMCodeGenerator::getSliceElementType(
    llvm::StructType *sliceType) {
  return typeLowering_.getSliceElementType(sliceType);
}

bool LLVMCodeGenerator::isSliceStructType(llvm::Type *type) {
  return typeLowering_.isSliceStructType(type);
}

llvm::Type *LLVMCodeGenerator::lowerSemanticType(
    const std::shared_ptr<types::Type> &type) {
  return typeLowering_.lower(type);
}

llvm::Type *LLVMCodeGenerator::getLiteralViewType() {
  return typeLowering_.getLiteralViewType();
}

// 生成命名空间声明
llvm::Value *LLVMCodeGenerator::generateNamespaceDecl(
    std::unique_ptr<ast::NamespaceDecl> namespaceDecl) {
  // 将命名空间名称添加到命名空间栈
  namespaceStack_.push_back(namespaceDecl->name);

  // 生成命名空间中的声明
  for (auto &decl : namespaceDecl->members) {
    if (auto *declaration = dynamic_cast<ast::Declaration *>(decl.get())) {
      generateDeclaration(std::unique_ptr<ast::Declaration>(
          static_cast<ast::Declaration *>(decl.release())));
    }
  }

  // 从命名空间栈中弹出
  namespaceStack_.pop_back();

  return nullptr;
}

// 生成语句
llvm::Value *
LLVMCodeGenerator::generateStatement(std::unique_ptr<ast::Statement> stmt) {
  if (!stmt) {
    return nullptr;
  }
  // 克隆节点可能在语句结束后继续存活（如 defer 表达式在出口处展开），
  // 因此克隆类型映射不清空；cloneExpression 对整棵克隆子树覆盖登记。

  if (auto *variableStmt = dynamic_cast<ast::VariableStmt *>(stmt.get())) {
    const ast::VariableStmt *varNode = variableStmt;
    auto declaration = std::move(variableStmt->declaration);
    auto savedScope = currentVarScope_;
    auto rangeIt = variableScopeRanges_.find(varNode);
    if (rangeIt != variableScopeRanges_.end()) {
      currentVarScope_ = rangeIt->second;
    } else {
      currentVarScope_ = {-1, -1};
    }
    auto result = generateVariableDecl(std::move(declaration));
    currentVarScope_ = savedScope;
    return result;
  }

  if (auto *tupleStmt =
          dynamic_cast<ast::TupleDestructuringStmt *>(stmt.get())) {
    auto declaration = std::move(tupleStmt->declaration);
    return generateTupleDestructuringDecl(std::move(declaration));
  }

  switch (stmt->getType()) {
  case ast::NodeType::ExprStmt:
    return generateExprStmt(std::unique_ptr<ast::ExprStmt>(
        static_cast<ast::ExprStmt *>(stmt.release())));
  case ast::NodeType::CompoundStmt:
    return generateCompoundStmt(std::unique_ptr<ast::CompoundStmt>(
        static_cast<ast::CompoundStmt *>(stmt.release())));
  case ast::NodeType::ReturnStmt:
    return generateReturnStmt(std::unique_ptr<ast::ReturnStmt>(
        static_cast<ast::ReturnStmt *>(stmt.release())));
  case ast::NodeType::IfStmt:
    return generateIfStmt(std::unique_ptr<ast::IfStmt>(
        static_cast<ast::IfStmt *>(stmt.release())));
  case ast::NodeType::WhileStmt:
    return generateWhileStmt(std::unique_ptr<ast::WhileStmt>(
        static_cast<ast::WhileStmt *>(stmt.release())));
  case ast::NodeType::DoWhileStmt:
    return generateDoWhileStmt(std::unique_ptr<ast::DoWhileStmt>(
        static_cast<ast::DoWhileStmt *>(stmt.release())));
  case ast::NodeType::ForStmt:
    return generateForStmt(std::unique_ptr<ast::ForStmt>(
        static_cast<ast::ForStmt *>(stmt.release())));
  case ast::NodeType::BreakStmt:
    return generateBreakStmt(std::unique_ptr<ast::BreakStmt>(
        static_cast<ast::BreakStmt *>(stmt.release())));
  case ast::NodeType::ContinueStmt:
    return generateContinueStmt(std::unique_ptr<ast::ContinueStmt>(
        static_cast<ast::ContinueStmt *>(stmt.release())));
  case ast::NodeType::MatchStmt:
    return generateMatchStmt(std::unique_ptr<ast::MatchStmt>(
        static_cast<ast::MatchStmt *>(stmt.release())));
  case ast::NodeType::TryStmt:
    return generateTryStmt(std::unique_ptr<ast::TryStmt>(
        static_cast<ast::TryStmt *>(stmt.release())));
  case ast::NodeType::ThrowStmt:
    return generateThrowStmt(std::unique_ptr<ast::ThrowStmt>(
        static_cast<ast::ThrowStmt *>(stmt.release())));
  case ast::NodeType::DeferStmt:
    return generateDeferStmt(std::unique_ptr<ast::DeferStmt>(
        static_cast<ast::DeferStmt *>(stmt.release())));
  case ast::NodeType::YieldStmt:
    return generateYieldStmt(std::unique_ptr<ast::YieldStmt>(
        static_cast<ast::YieldStmt *>(stmt.release())));
  case ast::NodeType::GotoStmt:
    return generateGotoStmt(std::unique_ptr<ast::GotoStmt>(
        static_cast<ast::GotoStmt *>(stmt.release())));
  case ast::NodeType::LabelStmt:
    return generateLabelStmt(std::unique_ptr<ast::LabelStmt>(
        static_cast<ast::LabelStmt *>(stmt.release())));
  case ast::NodeType::ComptimeStmt: {
    auto comptime = std::unique_ptr<ast::ComptimeStmt>(
        static_cast<ast::ComptimeStmt *>(stmt.release()));
    if (comptime->stmt) {
      // 检查是否是 ComptimeForStmt
      if (auto *comptimeFor = dynamic_cast<ast::ComptimeForStmt *>(comptime->stmt.get())) {
        if (comptimeFor->forStmt) {
          return generateForStmt(std::unique_ptr<ast::ForStmt>(
              static_cast<ast::ForStmt *>(comptimeFor->forStmt.release())));
        }
      }
      return generateStatement(std::move(comptime->stmt));
    }
    return nullptr;
  }
  case ast::NodeType::ComptimeForStmt: {
    auto comptimeFor = std::unique_ptr<ast::ComptimeForStmt>(
        static_cast<ast::ComptimeForStmt *>(stmt.release()));
    if (comptimeFor->forStmt) {
      return generateForStmt(std::unique_ptr<ast::ForStmt>(
          static_cast<ast::ForStmt *>(comptimeFor->forStmt.release())));
    }
    return nullptr;
  }
  case ast::NodeType::ComptimeIfStmt: {
    auto comptimeIf = std::unique_ptr<ast::ComptimeIfStmt>(
        static_cast<ast::ComptimeIfStmt *>(stmt.release()));
    if (comptimeIf->condition && comptimeIf->thenBranch) {
      return generateIfStmt(std::make_unique<ast::IfStmt>(
          std::move(comptimeIf->condition),
          std::move(comptimeIf->thenBranch),
          std::move(comptimeIf->elseBranch)));
    }
    return nullptr;
  }
  default:
    return nullptr;
  }
}

// 把原 AST 子树上的 semantic 表达式类型复制到对应的克隆子树。
void LLVMCodeGenerator::registerClonedExpressionTypes(
    const ast::Expression *original, const ast::Expression *clone) {
  if (!original || !clone) {
    return;
  }
  if (semanticModel_) {
    if (auto type = getExpressionSemanticType(original)) {
      clonedExpressionTypes_[clone] = std::move(type);
    }
  }

  auto recurse = [&](const ast::Expression *o, const ast::Expression *c) {
    registerClonedExpressionTypes(o, c);
  };

  if (auto *o = dynamic_cast<const ast::BinaryExpr *>(original)) {
    auto *c = dynamic_cast<const ast::BinaryExpr *>(clone);
    if (c) {
      recurse(o->left.get(), c->left.get());
      recurse(o->right.get(), c->right.get());
    }
  } else if (auto *o = dynamic_cast<const ast::UnaryExpr *>(original)) {
    auto *c = dynamic_cast<const ast::UnaryExpr *>(clone);
    if (c) {
      recurse(o->expr.get(), c->expr.get());
    }
  } else if (auto *o = dynamic_cast<const ast::CallExpr *>(original)) {
    auto *c = dynamic_cast<const ast::CallExpr *>(clone);
    if (c) {
      recurse(o->callee.get(), c->callee.get());
      for (size_t i = 0; i < o->args.size() && i < c->args.size(); ++i) {
        recurse(o->args[i].get(), c->args[i].get());
      }
    }
  } else if (auto *o = dynamic_cast<const ast::MemberExpr *>(original)) {
    auto *c = dynamic_cast<const ast::MemberExpr *>(clone);
    if (c) {
      recurse(o->object.get(), c->object.get());
    }
  } else if (auto *o = dynamic_cast<const ast::SubscriptExpr *>(original)) {
    auto *c = dynamic_cast<const ast::SubscriptExpr *>(clone);
    if (c) {
      recurse(o->object.get(), c->object.get());
      recurse(o->index.get(), c->index.get());
    }
  } else if (auto *o = dynamic_cast<const ast::TupleExpr *>(original)) {
    auto *c = dynamic_cast<const ast::TupleExpr *>(clone);
    if (c) {
      for (size_t i = 0; i < o->elements.size() && i < c->elements.size();
           ++i) {
        recurse(o->elements[i].get(), c->elements[i].get());
      }
    }
  } else if (auto *o = dynamic_cast<const ast::ArrayInitExpr *>(original)) {
    auto *c = dynamic_cast<const ast::ArrayInitExpr *>(clone);
    if (c) {
      for (size_t i = 0; i < o->elements.size() && i < c->elements.size();
           ++i) {
        recurse(o->elements[i].get(), c->elements[i].get());
      }
      recurse(o->repeatValue.get(), c->repeatValue.get());
      recurse(o->repeatCount.get(), c->repeatCount.get());
    }
  } else if (auto *o = dynamic_cast<const ast::StructInitExpr *>(original)) {
    auto *c = dynamic_cast<const ast::StructInitExpr *>(clone);
    if (c) {
      for (size_t i = 0; i < o->fields.size() && i < c->fields.size(); ++i) {
        recurse(o->fields[i].second.get(), c->fields[i].second.get());
      }
    }
  } else if (auto *o = dynamic_cast<const ast::ConditionalExpr *>(original)) {
    auto *c = dynamic_cast<const ast::ConditionalExpr *>(clone);
    if (c) {
      recurse(o->condition.get(), c->condition.get());
      recurse(o->thenExpr.get(), c->thenExpr.get());
      recurse(o->elseExpr.get(), c->elseExpr.get());
    }
  } else if (auto *o = dynamic_cast<const ast::DeleteExpr *>(original)) {
    auto *c = dynamic_cast<const ast::DeleteExpr *>(clone);
    if (c) {
      recurse(o->expr.get(), c->expr.get());
    }
  } else if (auto *o = dynamic_cast<const ast::ExpansionExpr *>(original)) {
    auto *c = dynamic_cast<const ast::ExpansionExpr *>(clone);
    if (c) {
      recurse(o->expr.get(), c->expr.get());
    }
  } else if (auto *o = dynamic_cast<const ast::FoldExpr *>(original)) {
    auto *c = dynamic_cast<const ast::FoldExpr *>(clone);
    if (c) {
      recurse(o->expr.get(), c->expr.get());
      recurse(o->right.get(), c->right.get());
    }
  } else if (auto *o = dynamic_cast<const ast::MetaFieldAccessExpr *>(original)) {
    auto *c = dynamic_cast<const ast::MetaFieldAccessExpr *>(clone);
    if (c) {
      recurse(o->object.get(), c->object.get());
      recurse(o->field.get(), c->field.get());
    }
  } else if (auto *o = dynamic_cast<const ast::NewExpr *>(original)) {
    auto *c = dynamic_cast<const ast::NewExpr *>(clone);
    if (c) {
      for (size_t i = 0; i < o->args.size() && i < c->args.size(); ++i) {
        recurse(o->args[i].get(), c->args[i].get());
      }
    }
  } else if (auto *o = dynamic_cast<const ast::ReflectionExpr *>(original)) {
    auto *c = dynamic_cast<const ast::ReflectionExpr *>(clone);
    if (c) {
      recurse(o->expression.get(), c->expression.get());
    }
  } else if (auto *o = dynamic_cast<const ast::TypeofExpr *>(original)) {
    auto *c = dynamic_cast<const ast::TypeofExpr *>(clone);
    if (c) {
      recurse(o->expr.get(), c->expr.get());
    }
  }
}

// 语句克隆（defer 体）内部所有表达式同样需要登记语义类型。
void LLVMCodeGenerator::registerClonedStatementTypes(
    const ast::Statement *original, const ast::Statement *clone) {
  if (!original || !clone) {
    return;
  }
  auto regExpr = [&](const ast::Expression *o, const ast::Expression *c) {
    registerClonedExpressionTypes(o, c);
  };
  auto regStmt = [&](const ast::Statement *o, const ast::Statement *c) {
    registerClonedStatementTypes(o, c);
  };
  if (auto *o = dynamic_cast<const ast::CompoundStmt *>(original)) {
    auto *c = dynamic_cast<const ast::CompoundStmt *>(clone);
    if (!c) return;
    for (size_t i = 0; i < o->statements.size() && i < c->statements.size();
         ++i) {
      if (auto *os = dynamic_cast<const ast::Statement *>(o->statements[i].get())) {
        auto *cs = dynamic_cast<const ast::Statement *>(c->statements[i].get());
        regStmt(os, cs);
      } else if (auto *od = dynamic_cast<const ast::VariableDecl *>(o->statements[i].get())) {
        auto *cd = dynamic_cast<const ast::VariableDecl *>(c->statements[i].get());
        if (od && cd) regExpr(od->initializer.get(), cd->initializer.get());
      }
    }
  } else if (auto *o = dynamic_cast<const ast::ExprStmt *>(original)) {
    auto *c = dynamic_cast<const ast::ExprStmt *>(clone);
    if (c) regExpr(o->expr.get(), c->expr.get());
  } else if (auto *o = dynamic_cast<const ast::ReturnStmt *>(original)) {
    auto *c = dynamic_cast<const ast::ReturnStmt *>(clone);
    if (c) regExpr(o->expr.get(), c->expr.get());
  } else if (auto *o = dynamic_cast<const ast::IfStmt *>(original)) {
    auto *c = dynamic_cast<const ast::IfStmt *>(clone);
    if (c) {
      regExpr(o->condition.get(), c->condition.get());
      regStmt(o->thenBranch.get(), c->thenBranch.get());
      regStmt(o->elseBranch.get(), c->elseBranch.get());
    }
  } else if (auto *o = dynamic_cast<const ast::WhileStmt *>(original)) {
    auto *c = dynamic_cast<const ast::WhileStmt *>(clone);
    if (c) {
      regExpr(o->condition.get(), c->condition.get());
      regStmt(o->body.get(), c->body.get());
    }
  } else if (auto *o = dynamic_cast<const ast::DoWhileStmt *>(original)) {
    auto *c = dynamic_cast<const ast::DoWhileStmt *>(clone);
    if (c) {
      regStmt(o->body.get(), c->body.get());
      regExpr(o->condition.get(), c->condition.get());
    }
  } else if (auto *o = dynamic_cast<const ast::ForStmt *>(original)) {
    auto *c = dynamic_cast<const ast::ForStmt *>(clone);
    if (c) {
      if (auto *od = dynamic_cast<const ast::VariableDecl *>(o->init.get())) {
        auto *cd = dynamic_cast<const ast::VariableDecl *>(c->init.get());
        if (cd) regExpr(od->initializer.get(), cd->initializer.get());
      }
      regExpr(o->condition.get(), c->condition.get());
      regExpr(o->update.get(), c->update.get());
      regStmt(o->body.get(), c->body.get());
    }
  } else if (auto *o = dynamic_cast<const ast::VariableStmt *>(original)) {
    auto *c = dynamic_cast<const ast::VariableStmt *>(clone);
    if (c && o->declaration && c->declaration) {
      regExpr(o->declaration->initializer.get(),
              c->declaration->initializer.get());
    }
  } else if (auto *o = dynamic_cast<const ast::VariableDecl *>(original)) {
    auto *c = dynamic_cast<const ast::VariableDecl *>(clone);
    if (c) regExpr(o->initializer.get(), c->initializer.get());
  } else if (auto *o = dynamic_cast<const ast::ThrowStmt *>(original)) {
    auto *c = dynamic_cast<const ast::ThrowStmt *>(clone);
    if (c) regExpr(o->expr.get(), c->expr.get());
  } else if (auto *o = dynamic_cast<const ast::DeferStmt *>(original)) {
    auto *c = dynamic_cast<const ast::DeferStmt *>(clone);
    if (c) {
      regExpr(o->expr.get(), c->expr.get());
      regStmt(o->body.get(), c->body.get());
    }
  }
}

// 克隆表达式并保留原节点的 semantic 表达式类型。
std::unique_ptr<ast::Expression>
LLVMCodeGenerator::cloneExpression(const ast::Expression *expr) {
  if (!expr) {
    return nullptr;
  }
  auto cloned = expr->clone();
  if (cloned) {
    registerClonedExpressionTypes(expr, cloned.get());
  }
  return cloned;
}

std::shared_ptr<types::Type>
LLVMCodeGenerator::getExpressionSemanticType(
    const ast::Expression *expr) const {
  if (!expr) {
    return nullptr;
  }
  auto it = clonedExpressionTypes_.find(expr);
  if (it != clonedExpressionTypes_.end()) {
    return it->second;
  }
  return semanticModel_ ? semanticModel_->getExpressionType(expr) : nullptr;
}

// 生成表达式
llvm::Value *
LLVMCodeGenerator::generateExpression(std::unique_ptr<ast::Expression> expr) {
  if (!expr) {
    return nullptr;
  }

  switch (expr->getType()) {
  case ast::NodeType::Literal:
    return generateLiteral(std::unique_ptr<ast::Literal>(
        static_cast<ast::Literal *>(expr.release())));
  case ast::NodeType::Identifier:
    return generateIdentifier(std::unique_ptr<ast::Identifier>(
        static_cast<ast::Identifier *>(expr.release())));
  case ast::NodeType::BinaryExpr:
    return generateBinaryExpr(std::unique_ptr<ast::BinaryExpr>(
        static_cast<ast::BinaryExpr *>(expr.release())));
  case ast::NodeType::UnaryExpr:
    return generateUnaryExpr(std::unique_ptr<ast::UnaryExpr>(
        static_cast<ast::UnaryExpr *>(expr.release())));
  case ast::NodeType::CallExpr:
    return generateCallExpr(std::unique_ptr<ast::CallExpr>(
        static_cast<ast::CallExpr *>(expr.release())));
  case ast::NodeType::MemberExpr:
    return generateMemberExpr(std::unique_ptr<ast::MemberExpr>(
        static_cast<ast::MemberExpr *>(expr.release())));
  case ast::NodeType::SubscriptExpr:
    return generateSubscriptExpr(std::unique_ptr<ast::SubscriptExpr>(
        static_cast<ast::SubscriptExpr *>(expr.release())));
  case ast::NodeType::SelfExpr:
    return generateSelfExpr(std::unique_ptr<ast::SelfExpr>(
        static_cast<ast::SelfExpr *>(expr.release())));
  case ast::NodeType::BaseExpr:
    return generateBaseExpr(std::unique_ptr<ast::BaseExpr>(
        static_cast<ast::BaseExpr *>(expr.release())));
  case ast::NodeType::NewExpr:
    return generateNewExpr(std::unique_ptr<ast::NewExpr>(
        static_cast<ast::NewExpr *>(expr.release())));
  case ast::NodeType::DeleteExpr:
    return generateDeleteExpr(std::unique_ptr<ast::DeleteExpr>(
        static_cast<ast::DeleteExpr *>(expr.release())));
  case ast::NodeType::FoldExpr:
    return generateFoldExpr(std::unique_ptr<ast::FoldExpr>(
        static_cast<ast::FoldExpr *>(expr.release())));
  case ast::NodeType::ExpansionExpr:
    return generateExpansionExpr(std::unique_ptr<ast::ExpansionExpr>(
        static_cast<ast::ExpansionExpr *>(expr.release())));
  case ast::NodeType::ArrayInitExpr:
    return generateArrayInitExpr(std::unique_ptr<ast::ArrayInitExpr>(
        static_cast<ast::ArrayInitExpr *>(expr.release())));
  case ast::NodeType::StructInitExpr:
    return generateStructInitExpr(std::unique_ptr<ast::StructInitExpr>(
        static_cast<ast::StructInitExpr *>(expr.release())));
  case ast::NodeType::TupleExpr:
    return generateTupleExpr(std::unique_ptr<ast::TupleExpr>(
        static_cast<ast::TupleExpr *>(expr.release())));
  case ast::NodeType::LambdaExpr:
    return generateLambdaExpr(std::unique_ptr<ast::LambdaExpr>(
        static_cast<ast::LambdaExpr *>(expr.release())));
  case ast::NodeType::ReflectionExpr:
    return generateReflectionExpr(std::unique_ptr<ast::ReflectionExpr>(
        static_cast<ast::ReflectionExpr *>(expr.release())));
  case ast::NodeType::ConditionalExpr:
    return generateConditionalExpr(std::unique_ptr<ast::ConditionalExpr>(
        static_cast<ast::ConditionalExpr *>(expr.release())));
  case ast::NodeType::MatchExpr:
    return generateMatchExpr(std::unique_ptr<ast::MatchExpr>(
        static_cast<ast::MatchExpr *>(expr.release())));
  case ast::NodeType::TypeIsExpr:
    return generateTypeIsExpr(std::unique_ptr<ast::TypeIsExpr>(
        static_cast<ast::TypeIsExpr *>(expr.release())));
  case ast::NodeType::CastExpr:
    return generateCastExpr(std::unique_ptr<ast::CastExpr>(
        static_cast<ast::CastExpr *>(expr.release())));
  case ast::NodeType::TypeofExpr:
    return generateTypeofExpr(std::unique_ptr<ast::TypeofExpr>(
        static_cast<ast::TypeofExpr *>(expr.release())));
  case ast::NodeType::SizeofExpr:
    return generateSizeofExpr(std::unique_ptr<ast::SizeofExpr>(
        static_cast<ast::SizeofExpr *>(expr.release())));
  case ast::NodeType::MetaFieldAccessExpr:
    return generateMetaFieldAccessExpr(std::unique_ptr<ast::MetaFieldAccessExpr>(
        static_cast<ast::MetaFieldAccessExpr *>(expr.release())));
  case ast::NodeType::BuiltinVarExpr:
    return generateBuiltinVarExpr(std::unique_ptr<ast::BuiltinVarExpr>(
        static_cast<ast::BuiltinVarExpr *>(expr.release())));
  default:
    return nullptr;
  }
}

// 辅助函数：获取 AST 类型的名称
std::string LLVMCodeGenerator::getTypeName(ast::Type *type) {
  if (!type) {
    return "int";
  }

  if (auto *primitiveType = dynamic_cast<ast::PrimitiveType *>(type)) {
    switch (primitiveType->kind) {
    case ast::PrimitiveType::Kind::Int:
      return "int";
    case ast::PrimitiveType::Kind::Double:
      return "double";
    case ast::PrimitiveType::Kind::Float:
      return "float";
    case ast::PrimitiveType::Kind::Bool:
      return "bool";
    case ast::PrimitiveType::Kind::Byte:
      return "byte";
    case ast::PrimitiveType::Kind::Char:
      return "char";
    case ast::PrimitiveType::Kind::Void:
      return "void";
    default:
      return "int";
    }
  } else if (auto *namedType = dynamic_cast<ast::NamedType *>(type)) {
    return namedType->name;
  } else if (auto *sliceType = dynamic_cast<ast::SliceType *>(type)) {
    return "Slice_" + getTypeName(sliceType->baseType.get());
  }

  return "int";
}

// 辅助函数：获取 LLVM 类型的名称
std::string LLVMCodeGenerator::getLLVMTypeName(llvm::Type *type) {
  if (!type) {
    return "int";
  }

  if (type->isIntegerTy()) {
    return "int";
  } else if (type->isDoubleTy()) {
    return "double";
  } else if (type->isFloatTy()) {
    return "float";
  } else if (type->isPointerTy()) {
    return "ptr";
  } else if (type->isStructTy()) {
    return "struct";
  } else if (type->isArrayTy()) {
    return "array";
  }

  return "int";
}

// 辅助函数：获取函数签名
std::string LLVMCodeGenerator::mangleFunctionName(
    const std::string &funcName, const std::vector<ast::Type *> &paramTypes) {
  std::string uniqueName = funcName;
  for (auto *paramType : paramTypes) {
    uniqueName += "_" + getTypeName(paramType);
  }
  return uniqueName;
}

// 循环不变式外提辅助函数
bool LLVMCodeGenerator::isLoopInvariant(llvm::Instruction *inst,
                                        llvm::BasicBlock *loopHeader) {
  // 检查指令是否是循环不变式
  for (unsigned i = 0; i < inst->getNumOperands(); ++i) {
    if (llvm::Value *op = inst->getOperand(i)) {
      if (llvm::Instruction *opInst = llvm::dyn_cast<llvm::Instruction>(op)) {
        if (opInst->getParent() != loopHeader &&
            !llvm::isa<llvm::Argument>(op) &&
            !llvm::isa<llvm::GlobalValue>(op)) {
          // 操作数在循环内定义，不是不变式
          return false;
        }
      }
    }
  }
  return true;
}

// 循环优化方法
void LLVMCodeGenerator::optimizeLoops() {
  // 遍历所有函数
  for (llvm::Function &func : *module()) {
    if (func.isDeclaration())
      continue;

    // 简单的循环检测和不变式外提
    for (llvm::BasicBlock &bb : func) {
      // 检查是否是循环头
      auto predBegin = llvm::pred_begin(&bb);
      auto predEnd = llvm::pred_end(&bb);
      size_t numPredecessors = std::distance(predBegin, predEnd);

      // 循环头至少有一个前驱，且其中一个前驱是循环体
      bool hasBackEdge = false;
      for (auto it = predBegin; it != predEnd; ++it) {
        llvm::BasicBlock *pred = *it;
        if (pred->getTerminator() &&
            pred->getTerminator()->getSuccessor(0) == &bb) {
          hasBackEdge = true;
          break;
        }
      }

      if (hasBackEdge) {
        // 这是一个循环头
        llvm::BasicBlock *loopHeader = &bb;
        llvm::BasicBlock *preHeader = nullptr;

        // 寻找前置块
        for (auto it = predBegin; it != predEnd; ++it) {
          llvm::BasicBlock *pred = *it;
          if (pred != loopHeader && pred->getTerminator() &&
              pred->getTerminator()->getSuccessor(0) == loopHeader) {
            preHeader = pred;
            break;
          }
        }

        if (preHeader) {
          // 收集循环不变式指令
          std::vector<llvm::Instruction *> invariants;
          for (llvm::Instruction &inst : *loopHeader) {
            if (!inst.isTerminator() && isLoopInvariant(&inst, loopHeader)) {
              invariants.push_back(&inst);
            }
          }

          // 将不变式指令移动到前置块
          for (llvm::Instruction *inst : invariants) {
            inst->moveBefore(preHeader->getTerminator());
          }
        }
      }
    }
  }
}

// 函数内联优化方法
void LLVMCodeGenerator::optimizeFunctionInlining() {
  // 简单的函数内联实现
  // 遍历所有函数
  for (auto &func : *module()) {
    // 遍历所有基本块
    for (auto &block : func) {
      // 遍历所有指令
      for (auto &inst : block) {
        // 检查是否是函数调用指令
        if (auto *callInst = dyn_cast<llvm::CallInst>(&inst)) {
          // 检查是否是直接函数调用
          if (auto *callee = callInst->getCalledFunction()) {
            // 简单的内联判断：只内联小函数（指令数少于10）
            if (!callee->isDeclaration() && callee->size() < 10) {
              // 开始内联过程
              llvm::BasicBlock *callBlock = callInst->getParent();
              llvm::BasicBlock *insertBlock =
                  callBlock->splitBasicBlock(callInst);

              // 为内联代码创建新的基本块
              llvm::BasicBlock *inlineBlock = llvm::BasicBlock::Create(
                  context(), "inline", &func, insertBlock);

              // 跳转到内联块
              callBlock->getTerminator()->setSuccessor(0, inlineBlock);

              // 创建新的 IRBuilder 用于内联代码
              llvm::IRBuilder<> inlineBuilder(inlineBlock);

              // 映射参数到实际值
              std::map<llvm::Value *, llvm::Value *> valueMap;
              for (unsigned i = 0; i < callee->arg_size(); ++i) {
                valueMap[callee->getArg(i)] = callInst->getOperand(i);
              }

              // 复制函数体指令
              for (const llvm::BasicBlock &calleeBlock : *callee) {
                if (calleeBlock.isEntryBlock())
                  continue;

                // 创建新的基本块
                llvm::BasicBlock *newBlock = llvm::BasicBlock::Create(
                    context(), calleeBlock.getName(), &func);

                // 创建新的 IRBuilder 用于这个块
                llvm::IRBuilder<> blockBuilder(newBlock);

                // 复制指令
                for (const llvm::Instruction &calleeInst : calleeBlock) {
                  llvm::Instruction *newInst = calleeInst.clone();

                  // 替换操作数
                  for (unsigned i = 0; i < newInst->getNumOperands(); ++i) {
                    if (llvm::Value *op = newInst->getOperand(i)) {
                      if (valueMap.count(op)) {
                        newInst->setOperand(i, valueMap[op]);
                      }
                    }
                  }

                  // 插入新指令
                  blockBuilder.Insert(newInst);
                }
              }

              // 连接内联块到插入块
              inlineBuilder.CreateBr(insertBlock);

              // 删除原始的函数调用指令
              callInst->eraseFromParent();
            }
          }
        }
      }
    }
  }
}

// 生成 new 表达式
llvm::Value *
LLVMCodeGenerator::generateNewExpr(std::unique_ptr<ast::NewExpr> newExpr) {
  // 生成类型 - 需要将 Node* 转换为 Type*
  ast::Type *typeNode = dynamic_cast<ast::Type *>(newExpr->type.get());
  if (!typeNode) {
    error("Invalid type in new expression");
    return nullptr;
  }

  // new T[n] / new T[]{...}：分配连续数组并返回 { ptr, len } 切片。
  ast::Type *arrayElementNode = nullptr;
  ast::Expression *arraySizeExpr = nullptr;
  bool inferredArraySize = false;
  if (auto *arrayType = dynamic_cast<ast::ArrayType *>(typeNode)) {
    arrayElementNode =
        dynamic_cast<ast::Type *>(arrayType->baseType.get());
    arraySizeExpr = arrayType->size.get();
    inferredArraySize = (arraySizeExpr == nullptr);
  } else if (auto *sliceType = dynamic_cast<ast::SliceType *>(typeNode)) {
    arrayElementNode =
        dynamic_cast<ast::Type *>(sliceType->baseType.get());
    inferredArraySize = true;
  }
  if (arrayElementNode) {
    llvm::Type *elementType = generateType(arrayElementNode);
    if (!elementType) {
      elementType = llvm::Type::getInt32Ty(context());
    }
    llvm::Type *i64 = llvm::Type::getInt64Ty(context());
    llvm::Value *count64 = nullptr;
    if (inferredArraySize) {
      count64 = llvm::ConstantInt::get(
          i64, static_cast<uint64_t>(newExpr->elementArgs.size()));
    } else {
      if (!arraySizeExpr) {
        error("Array new expression requires a size");
        return nullptr;
      }
      llvm::Value *count =
          generateExpression(cloneExpression(arraySizeExpr));
      if (!count) {
        return nullptr;
      }
      count64 = count;
      if (!count64->getType()->isIntegerTy(64)) {
        count64 = builder()->CreateIntCast(
            count64, i64, false, "new.count64");
      }
    }
    uint64_t elementSize =
        module()->getDataLayout().getTypeAllocSize(elementType).getFixedValue();
    llvm::Value *bytes = builder()->CreateMul(
        count64, llvm::ConstantInt::get(i64, elementSize), "new.bytes");
    llvm::FunctionCallee mallocFn = module()->getOrInsertFunction(
        "malloc", llvm::FunctionType::get(
                      llvm::PointerType::getUnqual(context()),
                      {i64}, false));
    llvm::Value *raw =
        builder()->CreateCall(mallocFn, {bytes}, "malloc.result");
    llvm::Value *ptr = builder()->CreatePointerCast(
        raw, llvm::PointerType::getUnqual(context()), "array.ptr");

    std::string elementClassName;
    if (auto *named =
            dynamic_cast<ast::NamedType *>(arrayElementNode)) {
      elementClassName = named->name;
    } else if (elementType->isStructTy()) {
      elementClassName = elementType->getStructName().str();
    }
    bool hasVTable = !elementClassName.empty() &&
                     vtables_.find(elementClassName) != vtables_.end();
    auto emitZeroMem = [&](llvm::Value *dest, llvm::Value *lenBytes) {
      auto *i32 = llvm::Type::getInt32Ty(context());
      llvm::Type *ptrType = llvm::PointerType::getUnqual(context());
      llvm::FunctionCallee memsetFn = module()->getOrInsertFunction(
          "memset", llvm::FunctionType::get(
                        ptrType, {ptrType, i32, i64}, false));
      builder()->CreateCall(
          memsetFn, {dest, llvm::ConstantInt::get(i32, 0), lenBytes});
    };
    auto setElementVTable = [&](llvm::Value *elemPtr) {
      if (!hasVTable || !elementType->isStructTy()) {
        return;
      }
      llvm::Type *ptrType = llvm::PointerType::get(context(), 0);
      llvm::Value *vptrField = builder()->CreateStructGEP(
          elementType, elemPtr, 0, "new.ctor.vptr.field");
      llvm::Value *vtablePtr = builder()->CreateBitCast(
          vtables_[elementClassName], ptrType, "new.ctor.vtable");
      builder()->CreateStore(vtablePtr, vptrField);
    };

    if (!newExpr->elementArgs.empty()) {
      // new T[]{ (args0), (args1), ... }：逐元素展开构造。
      for (size_t i = 0; i < newExpr->elementArgs.size(); ++i) {
        auto &group = newExpr->elementArgs[i];
        llvm::Value *elemPtr = builder()->CreateGEP(
            elementType, ptr, llvm::ConstantInt::get(i64, i),
            "new.init.elem");
        if (group.empty()) {
          if (!elementClassName.empty()) {
            auto ctorIt = functions_.find(elementClassName + "_" +
                                          elementClassName);
            if (ctorIt != functions_.end() &&
                ctorIt->second->arg_size() == 1) {
              setElementVTable(elemPtr);
              builder()->CreateCall(ctorIt->second, {elemPtr});
              continue;
            }
          }
          // 无默认构造（POD / 无显式构造的 class）：元素零初始化。
          emitZeroMem(elemPtr, llvm::ConstantInt::get(i64, elementSize));
          setElementVTable(elemPtr);
          continue;
        }
        if (elementClassName.empty()) {
          error("new array constructor arguments require a class element type");
          return nullptr;
        }
        bool constructed = false;
        if (group.size() == 1) {
          ast::Expression *argExpr = group[0].get();
          ast::Expression *innerArg = argExpr;
          bool isMoveArg = false;
          if (auto *unary = dynamic_cast<ast::UnaryExpr *>(argExpr);
              unary && unary->op == ast::UnaryExpr::Op::Move) {
            isMoveArg = true;
            innerArg = unary->expr.get();
          }
          if (expressionMatchesClass(innerArg, elementClassName)) {
            std::string copyMoveName =
                elementClassName +
                (isMoveArg ? "__move_ctor" : "__copy_ctor");
            auto copyMoveIt = functions_.find(copyMoveName);
            if (copyMoveIt != functions_.end()) {
              llvm::Value *srcPtr = nullptr;
              if (isMoveArg) {
                if (auto *ident =
                        dynamic_cast<ast::Identifier *>(innerArg)) {
                  auto valueIt = namedValues_.find(ident->name);
                  if (valueIt != namedValues_.end() && valueIt->second) {
                    srcPtr = valueIt->second;
                    disableDestructorFlagsForStorage(srcPtr);
                  }
                }
              } else if (dynamic_cast<ast::Identifier *>(innerArg) ||
                         dynamic_cast<ast::MemberExpr *>(innerArg) ||
                         dynamic_cast<ast::SubscriptExpr *>(innerArg)) {
                srcPtr = getExpressionLValue(cloneExpression(innerArg));
              }
              if (srcPtr) {
                setElementVTable(elemPtr);
                builder()->CreateCall(copyMoveIt->second,
                                      {elemPtr, srcPtr});
                constructed = true;
              }
            }
          }
        }
        if (!constructed) {
          auto ctorIt = functions_.find(elementClassName + "_" +
                                        elementClassName);
          if (ctorIt != functions_.end() &&
              ctorIt->second->arg_size() == 1 + group.size()) {
            setElementVTable(elemPtr);
            std::vector<llvm::Value *> callArgs;
            callArgs.push_back(elemPtr);
            for (auto &arg : group) {
              llvm::Value *argValue = generateExpression(std::move(arg));
              if (!argValue) {
                error("Failed to generate constructor argument");
                return nullptr;
              }
              callArgs.push_back(argValue);
            }
            builder()->CreateCall(ctorIt->second, callArgs);
            constructed = true;
          }
        }
        if (!constructed) {
          error("No matching constructor for new array element class " +
                elementClassName);
          return nullptr;
        }
      }
    } else {
      // new T[n] / new T[n]{}：默认构造全部元素（空花括号对 POD 零初始化）。
      if (newExpr->braceInit) {
        if (elementClassName.empty()) {
          emitZeroMem(ptr, bytes);
        } else {
          auto ctorIt = functions_.find(elementClassName + "_" +
                                        elementClassName);
          bool hasDefaultCtor =
              ctorIt != functions_.end() &&
              ctorIt->second->arg_size() == 1;
          if (!hasDefaultCtor) {
            emitZeroMem(ptr, bytes);
          }
        }
      }
      llvm::Function *ctorFn = nullptr;
      if (!elementClassName.empty()) {
        auto ctorIt = functions_.find(elementClassName + "_" +
                                      elementClassName);
        if (ctorIt != functions_.end() && ctorIt->second->arg_size() == 1) {
          ctorFn = ctorIt->second;
        }
      }
      if (ctorFn || hasVTable) {
        llvm::Function *func = builder()->GetInsertBlock()->getParent();
        llvm::AllocaInst *index =
            createEntryAlloca(i64, "new.ctor.index");
        builder()->CreateStore(llvm::ConstantInt::get(i64, 0), index);
        llvm::BasicBlock *condBB =
            llvm::BasicBlock::Create(context(), "new.ctor.cond", func);
        llvm::BasicBlock *bodyBB =
            llvm::BasicBlock::Create(context(), "new.ctor.body", func);
        llvm::BasicBlock *afterBB =
            llvm::BasicBlock::Create(context(), "new.ctor.after", func);
        builder()->CreateBr(condBB);
        builder()->SetInsertPoint(condBB);
        llvm::Value *idx =
            builder()->CreateLoad(i64, index, "new.ctor.idx");
        llvm::Value *inBounds = builder()->CreateICmpULT(
            idx, count64, "new.ctor.inbounds");
        builder()->CreateCondBr(inBounds, bodyBB, afterBB);
        builder()->SetInsertPoint(bodyBB);
        llvm::Value *elementPtr = builder()->CreateGEP(
            elementType, ptr, idx, "new.ctor.elem");
        setElementVTable(elementPtr);
        if (ctorFn) {
          builder()->CreateCall(ctorFn, {elementPtr});
        }
        llvm::Value *next = builder()->CreateAdd(
            idx, llvm::ConstantInt::get(i64, 1), "new.ctor.next");
        builder()->CreateStore(next, index);
        builder()->CreateBr(condBB);
        builder()->SetInsertPoint(afterBB);
      }
    }

    llvm::StructType *sliceType = getOrCreateSliceType(elementType);
    llvm::Value *sliceValue =
        builder()->CreateInsertValue(llvm::UndefValue::get(sliceType), ptr, 0);
    sliceValue = builder()->CreateInsertValue(sliceValue, count64, 1);
    return sliceValue;
  }

  llvm::Type *type = generateType(typeNode);
  if (!type) {
    error("Unknown type in new expression");
    return nullptr;
  }

  // 计算类型大小
  llvm::Type *int64Type = llvm::Type::getInt64Ty(context());
  llvm::Constant *sizeConstant = llvm::ConstantInt::get(
      int64Type, module()->getDataLayout().getTypeSizeInBits(type) / 8);

  // 获取 malloc 函数
  llvm::FunctionType *mallocType = llvm::FunctionType::get(
      llvm::PointerType::get(llvm::Type::getInt8Ty(context()), 0), {int64Type},
      false);
  llvm::FunctionCallee mallocFunc =
      module()->getOrInsertFunction("malloc", mallocType);

  // 调用 malloc
  llvm::Value *ptr =
      builder()->CreateCall(mallocFunc, {sizeConstant}, "malloc.result");

  // 类型转换
  ptr = builder()->CreatePointerCast(ptr, type->getPointerTo(), "cast.ptr");

  // 新对象写入虚表指针（即使没有显式构造函数）。
  if (type->isStructTy()) {
    std::string structName = type->getStructName().str();
    auto vtableIt = vtables_.find(structName);
    if (vtableIt != vtables_.end()) {
      llvm::Type *ptrType = llvm::PointerType::get(context(), 0);
      llvm::Value *vptrField =
          builder()->CreateStructGEP(type, ptr, 0, "new.vptr.field");
      llvm::Value *vtablePtr =
          builder()->CreateBitCast(vtableIt->second, ptrType, "new.vtable");
      builder()->CreateStore(vtablePtr, vptrField);
    }
  }

  // 如果是类类型，调用构造函数。
  // new C(a) 在存在拷贝构造时调用 C__copy_ctor，new C(a~) 在存在移动构造时
  // 调用 C__move_ctor 并关闭源对象自动析构标志。
  bool emittedCopyMoveCtor = false;
  if (type->isStructTy()) {
    std::string structName = type->getStructName().str();
    if (!structName.empty() && newExpr->args.size() == 1) {
      ast::Expression *argExpr = newExpr->args[0].get();
      bool isMoveArg = false;
      ast::Expression *innerArg = argExpr;
      if (auto *unary = dynamic_cast<ast::UnaryExpr *>(argExpr);
          unary && unary->op == ast::UnaryExpr::Op::Move) {
        isMoveArg = true;
        innerArg = unary->expr.get();
      }
      std::string copyMoveName =
          structName + (isMoveArg ? "__move_ctor" : "__copy_ctor");
      auto copyMoveIt = functions_.find(copyMoveName);
      if (copyMoveIt != functions_.end() &&
          expressionMatchesClass(innerArg, structName)) {
        llvm::Value *srcPtr = nullptr;
        if (isMoveArg) {
          if (auto *ident = dynamic_cast<ast::Identifier *>(innerArg)) {
            auto valueIt = namedValues_.find(ident->name);
            if (valueIt != namedValues_.end() && valueIt->second) {
              srcPtr = valueIt->second;
              disableDestructorFlagsForStorage(srcPtr);
            }
          }
        } else if (dynamic_cast<ast::Identifier *>(innerArg) ||
                   dynamic_cast<ast::MemberExpr *>(innerArg) ||
                   dynamic_cast<ast::SubscriptExpr *>(innerArg)) {
          srcPtr = getExpressionLValue(cloneExpression(innerArg));
        }
        if (srcPtr) {
          builder()->CreateCall(copyMoveIt->second, {ptr, srcPtr});
          emittedCopyMoveCtor = true;
        }
      }
    }
  }
  if (type->isStructTy() && !emittedCopyMoveCtor) {
    std::string structName = type->getStructName().str();
    if (!structName.empty()) {
      // 查找构造函数
      std::string constructorName = structName + "_" + structName;
      auto it = functions_.find(constructorName);
      if (it != functions_.end()) {
        llvm::Function *constructor = it->second;

        // 构造函数签名是 (this, arg0, arg1, ...)。这里必须把 new 表达式的
        // 实参一起传进去，否则 LLVM 会报 "Incorrect number of arguments"。
        std::vector<llvm::Value *> ctorArgs;
        ctorArgs.push_back(ptr);
        for (auto &arg : newExpr->args) {
          llvm::Value *argValue = generateExpression(std::move(arg));
          if (!argValue) {
            error("Failed to generate constructor argument");
            return nullptr;
          }
          ctorArgs.push_back(argValue);
        }
        builder()->CreateCall(constructor, ctorArgs);
      }
    }
  }

  return ptr;
}

// 生成 delete 表达式
llvm::Value *LLVMCodeGenerator::generateDeleteExpr(
    std::unique_ptr<ast::DeleteExpr> deleteExpr) {
  std::shared_ptr<types::Type> deletedType;
  if (semanticModel_ && deleteExpr->expr) {
    deletedType = getExpressionSemanticType(deleteExpr->expr.get());
  }

  llvm::Value *exprValue = generateExpression(std::move(deleteExpr->expr));
  if (!exprValue) {
    return nullptr;
  }

  // 切片值 { ptr, len } 释放底层 ptr；指针值直接释放。
  llvm::Value *ptrValue = exprValue;
  llvm::Value *sliceLen = nullptr;
  llvm::Type *sliceElementType = nullptr;
  llvm::Type *valueType = exprValue->getType();
  if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(exprValue)) {
    llvm::Type *allocatedType = alloca->getAllocatedType();
    if (isSliceStructType(allocatedType)) {
      llvm::Value *sliceValue =
          builder()->CreateLoad(allocatedType, alloca, "delete.slice");
      ptrValue = builder()->CreateExtractValue(sliceValue, 0, "delete.ptr");
      sliceLen = builder()->CreateExtractValue(sliceValue, 1, "delete.len");
      sliceElementType = getSliceElementType(
          llvm::cast<llvm::StructType>(allocatedType));
    } else if (allocatedType->isPointerTy()) {
      ptrValue =
          builder()->CreateLoad(allocatedType, alloca, "delete.ptr.load");
    }
  } else if (valueType->isStructTy() && isSliceStructType(valueType)) {
    llvm::Value *sliceValue = exprValue;
    ptrValue = builder()->CreateExtractValue(sliceValue, 0, "delete.ptr");
    sliceLen = builder()->CreateExtractValue(sliceValue, 1, "delete.len");
    sliceElementType = getSliceElementType(
        llvm::cast<llvm::StructType>(valueType));
  }

  // 切片元素析构：逐元素调用 ClassName_~ClassName。
  if (sliceLen && deletedType && deletedType->isSlice()) {
    auto sliceType =
        std::dynamic_pointer_cast<types::SliceType>(deletedType);
    auto elementType = sliceType ? sliceType->getElementType() : nullptr;
    if (elementType && elementType->isClass()) {
      auto classType =
          std::dynamic_pointer_cast<types::ClassType>(elementType);
      if (classType && classType->hasDestructor()) {
        std::string dtorName =
            classType->getName() + "_~" + classType->getName();
        auto dtorIt = functions_.find(dtorName);
        if (dtorIt != functions_.end()) {
          llvm::Type *elementLLVMType =
              sliceElementType ? sliceElementType
                               : lowerSemanticType(elementType);
          if (!elementLLVMType) {
            elementLLVMType = llvm::Type::getInt8Ty(context());
          }
          llvm::Function *func = builder()->GetInsertBlock()->getParent();
          llvm::AllocaInst *index = createEntryAlloca(
              llvm::Type::getInt64Ty(context()), "delete.index");
          builder()->CreateStore(
              llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), 0),
              index);
          llvm::BasicBlock *condBB =
              llvm::BasicBlock::Create(context(), "delete.cond", func);
          llvm::BasicBlock *bodyBB =
              llvm::BasicBlock::Create(context(), "delete.body", func);
          llvm::BasicBlock *afterBB =
              llvm::BasicBlock::Create(context(), "delete.after", func);
          builder()->CreateBr(condBB);
          builder()->SetInsertPoint(condBB);
          llvm::Value *idx = builder()->CreateLoad(
              llvm::Type::getInt64Ty(context()), index, "delete.idx");
          llvm::Value *inBounds = builder()->CreateICmpULT(
              idx, sliceLen, "delete.inbounds");
          builder()->CreateCondBr(inBounds, bodyBB, afterBB);
          builder()->SetInsertPoint(bodyBB);
          llvm::Value *elementPtr = builder()->CreateGEP(
              elementLLVMType, ptrValue, idx, "delete.elem");
          builder()->CreateCall(dtorIt->second, {elementPtr});
          llvm::Value *next = builder()->CreateAdd(
              idx, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), 1),
              "delete.next");
          builder()->CreateStore(next, index);
          builder()->CreateBr(condBB);
          builder()->SetInsertPoint(afterBB);
        }
      }
    }
  }

  // 类指针：虚析构按 vtable 槽位派发，否则调用静态类型析构函数。
  if (!deleteExpr->typeName.empty() && !sliceLen) {
    bool virtualDtor = false;
    auto slotsIt = virtualSlots_.find(deleteExpr->typeName);
    if (slotsIt != virtualSlots_.end()) {
      auto slotIt = slotsIt->second.find("~");
      if (slotIt != slotsIt->second.end()) {
        virtualDtor = true;
        llvm::Type *ptrType = llvm::PointerType::get(context(), 0);
        llvm::Value *vptr =
            builder()->CreateLoad(ptrType, ptrValue, "delete.vptr");
        llvm::Value *slotPtr = builder()->CreateGEP(
            ptrType, vptr,
            llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()),
                                   slotIt->second),
            "delete.vslot.ptr");
        llvm::Value *fnPtr =
            builder()->CreateLoad(ptrType, slotPtr, "delete.vdtor");
        auto *dtorType = llvm::FunctionType::get(
            llvm::Type::getVoidTy(context()), {ptrType}, false);
        builder()->CreateCall(dtorType, fnPtr, {ptrValue});
      }
    }
    if (!virtualDtor) {
      std::string dtorName =
          deleteExpr->typeName + "_~" + deleteExpr->typeName;
      auto it = functions_.find(dtorName);
      if (it != functions_.end()) {
        builder()->CreateCall(it->second, {ptrValue});
      }
    }
  }

  llvm::FunctionType *freeType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context()),
      {llvm::PointerType::getUnqual(context())}, false);
  llvm::FunctionCallee freeFunc =
      module()->getOrInsertFunction("free", freeType);
  llvm::Value *voidPtr = builder()->CreatePointerCast(
      ptrValue, llvm::PointerType::getUnqual(context()), "void.ptr");
  builder()->CreateCall(freeFunc, {voidPtr});
  return nullptr;
}

// 生成类型
llvm::Type *LLVMCodeGenerator::generateType(ast::Type *type) {
  if (!type) {
    return nullptr;
  }

  // TypeLowering 优先：semantic 已解析的 AST 类型直接降低；有语义类型但
  // TypeLowering 无法降低时直接报错，不再回退到 AST 形状兜底。
  if (semanticModel_) {
    if (auto semanticType = semanticModel_->getTypeNodeType(type)) {
      if (llvm::Type *lowered = lowerSemanticType(semanticType)) {
        return lowered;
      }
      error("Cannot lower semantic type in codegen: " +
                semanticType->toString(),
            type);
      return nullptr;
    }
  }

  // 类型缓存由 TypeLowering 按规范化语义类型维护，不再以 AST 指针为 key（ADR 008）。
  llvm::Type *llvmType = nullptr;

  if (auto *primitiveType = dynamic_cast<ast::PrimitiveType *>(type)) {
    switch (primitiveType->kind) {
    case ast::PrimitiveType::Kind::Int:
      llvmType = llvm::Type::getInt32Ty(context());
      break;
    case ast::PrimitiveType::Kind::Double:
      llvmType = llvm::Type::getDoubleTy(context());
      break;
    case ast::PrimitiveType::Kind::Float:
      llvmType = llvm::Type::getFloatTy(context());
      break;
    case ast::PrimitiveType::Kind::Bool:
      llvmType = llvm::Type::getInt1Ty(context());
      break;
    case ast::PrimitiveType::Kind::Byte:
      llvmType = llvm::Type::getInt8Ty(context());
      break;
    case ast::PrimitiveType::Kind::Char:
      llvmType = llvm::Type::getInt32Ty(context());
      break;
    case ast::PrimitiveType::Kind::Void:
      llvmType = llvm::Type::getVoidTy(context());
      break;
    default:
      error("Unsupported primitive type in codegen", type);
      return nullptr;
    }
  } else if (auto *genericType = dynamic_cast<ast::GenericType *>(type)) {
    // 泛型单态化后的结构体名：Box<int> -> Box__int
    std::string specializedName = genericType->name + "__";
    for (size_t i = 0; i < genericType->arguments.size(); ++i) {
      if (i > 0) {
        specializedName += "_";
      }
      auto *argType =
          dynamic_cast<ast::Type *>(genericType->arguments[i].get());
      std::string argName = argType ? argType->toString() : "unknown";
      for (char c : argName) {
        specializedName +=
            (std::isalnum(static_cast<unsigned char>(c)) ? c : '_');
      }
    }
    auto structIt = structTypes_.find(specializedName);
    if (structIt != structTypes_.end()) {
      llvmType = structIt->second;
    } else {
      error("Unknown generic type in codegen: " + specializedName, type);
      return nullptr;
    }
  } else if (auto *namedType = dynamic_cast<ast::NamedType *>(type)) {
    // 检查是否是结构体类型
    auto structIt = structTypes_.find(namedType->name);
    if (structIt != structTypes_.end()) {
      llvmType = structIt->second;
    } else if (interfaceNames_.count(namedType->name) > 0) {
      llvmType = getOrCreateInterfaceFatType(namedType->name);
    } else if (enumTypes_.count(namedType->name) > 0) {
      llvmType = llvm::Type::getInt32Ty(context());
    } else {
      error("Unknown named type in codegen: " + namedType->name, type);
      return nullptr;
    }
  } else if (auto *sliceType = dynamic_cast<ast::SliceType *>(type)) {
    // 生成切片类型：{ element*, i32 len }
    llvm::Type *elementType = generateType(sliceType->baseType.get());
    llvmType = getOrCreateSliceType(elementType);
  } else if (auto *arrayType = dynamic_cast<ast::ArrayType *>(type)) {
    // 固定长度数组：只支持字面量长度；动态长度只用于 new T[n]。
    llvm::Type *elementType = generateType(arrayType->baseType.get());
    size_t arraySize = 0;
    if (auto *sizeLiteral =
            dynamic_cast<ast::Literal *>(arrayType->size.get())) {
      if (sizeLiteral->type == ast::Literal::Type::Integer) {
        arraySize = static_cast<size_t>(std::stoull(sizeLiteral->value));
      }
    }
    llvmType = llvm::ArrayType::get(elementType, arraySize);
  } else if (auto *tupleType = dynamic_cast<ast::TupleType *>(type)) {
    std::vector<llvm::Type *> elementTypes;
    for (const auto &element : tupleType->elementTypes) {
      llvm::Type *elementType = generateType(element.get());
      if (elementType) {
        elementTypes.push_back(elementType);
      }
    }
    llvmType = llvm::StructType::get(context(), elementTypes);
  } else if (auto *pointerType = dynamic_cast<ast::PointerType *>(type)) {
    // 生成指针类型
    llvm::Type *pointeeType = generateType(pointerType->baseType.get());
    if (!pointeeType) {
      return nullptr;
    }
    llvmType = llvm::PointerType::get(pointeeType, 0);
  } else {
    error("Unsupported type in codegen: " + type->toString(), type);
    return nullptr;
  }

  return llvmType;
}

// 错误处理方法
void LLVMCodeGenerator::error(const std::string &message, ast::Node *node) {
  std::cerr << "Error: " << message;
  if (node) {
    // 这里可以添加行号和列号信息
    // 假设 Node 类有 getLocation() 方法
    // auto loc = node->getLocation();
    // std::cerr << " at line " << loc.line << ", column " << loc.column;
  }
  std::cerr << std::endl;
  errorCount_++;
  hasErrors_ = true;
}

// 警告处理方法
void LLVMCodeGenerator::warning(const std::string &message, ast::Node *node) {
  std::cerr << "Warning: " << message;
  if (node) {
    // 这里可以添加行号和列号信息
    // 假设 Node 类有 getLocation() 方法
    // auto loc = node->getLocation();
    // std::cerr << " at line " << loc.line << ", column " << loc.column;
  }
  std::cerr << std::endl;
}

// 生成字面量
llvm::Value *
LLVMCodeGenerator::generateLiteral(std::unique_ptr<ast::Literal> literal) {
  switch (literal->type) {
  case ast::Literal::Type::Integer:
    return llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()),
                                  std::stoll(literal->value));
  case ast::Literal::Type::Floating:
    return llvm::ConstantFP::get(llvm::Type::getDoubleTy(context()),
                                 std::stod(literal->value));
  case ast::Literal::Type::Boolean:
    return llvm::ConstantInt::get(llvm::Type::getInt1Ty(context()),
                                  literal->value == "true" ? 1 : 0);
  case ast::Literal::Type::Character: {
    std::string chValue = literal->value;
    if (chValue.size() >= 2 && chValue.front() == '\'' &&
        chValue.back() == '\'') {
      chValue = chValue.substr(1, chValue.size() - 2);
    }
    unsigned char code = 0;
    if (!chValue.empty()) {
      if (chValue[0] == '\\' && chValue.size() >= 2) {
        switch (chValue[1]) {
        case 'n':
          code = '\n';
          break;
        case 't':
          code = '\t';
          break;
        case 'r':
          code = '\r';
          break;
        case '\\':
          code = '\\';
          break;
        case '\'':
          code = '\'';
          break;
        case '0':
          code = '\0';
          break;
        default:
          code = static_cast<unsigned char>(chValue[1]);
          break;
        }
      } else {
        code = static_cast<unsigned char>(chValue[0]);
      }
    }
    return llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), code);
  }
  case ast::Literal::Type::Null:
    // null 必须生成空指针常量：默认分支的 i32 0 存进指针 alloca 只写 4 字节，
    // 作为实参还会被 coerceCallArgument 当成“按引用传参”包成 call.ref.tmp，
    // 结果传进去的是栈上临时变量的地址而不是空指针。
    return llvm::ConstantPointerNull::get(
        llvm::PointerType::get(context(), 0));
  case ast::Literal::Type::String: {
    std::string strValue = literal->value;
    if (strValue.size() >= 2 && strValue.front() == '"' &&
        strValue.back() == '"') {
      strValue = strValue.substr(1, strValue.size() - 2);
    }
    std::string processedStr;
    for (size_t i = 0; i < strValue.size(); ++i) {
      if (strValue[i] == '\\' && i + 1 < strValue.size()) {
        switch (strValue[i + 1]) {
        case 'n':
          processedStr += '\n';
          break;
        case 't':
          processedStr += '\t';
          break;
        case 'r':
          processedStr += '\r';
          break;
        case '\\':
          processedStr += '\\';
          break;
        case '"':
          processedStr += '"';
          break;
        case '0':
          processedStr += '\0';
          break;
        default:
          processedStr += strValue[i + 1];
          break;
        }
        ++i;
      } else {
        processedStr += strValue[i];
      }
    }
    llvm::Constant *strConstant =
        llvm::ConstantDataArray::getString(context(), processedStr, true);
    llvm::GlobalVariable *globalStr = new llvm::GlobalVariable(
        *module(), strConstant->getType(), true,
        llvm::GlobalValue::PrivateLinkage, strConstant, ".str");
    llvm::Value *zero =
        llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0);
    llvm::Value *indices[] = {zero, zero};
    return builder()->CreateInBoundsGEP(
        strConstant->getType(), globalStr,
        llvm::ArrayRef<llvm::Value *>(indices, 2));
  }
  default:
    return llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0);
  }
}

// 生成标识符
llvm::Value *
LLVMCodeGenerator::generateIdentifier(std::unique_ptr<ast::Identifier> ident) {
  auto it = namedValues_.find(ident->name);
  if (it != namedValues_.end()) {
    if (referenceValues_.count(ident->name)) {
      llvm::Value *ptr = getReferencePointer(ident->name);
      if (!ptr) {
        error("Invalid reference value: " + ident->name, ident.get());
        return nullptr;
      }
      llvm::Type *pointeeType = nullptr;
      if (semanticModel_) {
        auto semanticType = getExpressionSemanticType(ident.get());
        if (semanticType && semanticType->isReference()) {
          auto reference =
              std::dynamic_pointer_cast<types::ReferenceType>(semanticType);
          semanticType = reference ? reference->getBaseType() : nullptr;
        }
        pointeeType = lowerSemanticType(semanticType);
      }
      if (!pointeeType) {
        error("Missing semantic type for reference value: " + ident->name,
              ident.get());
        return nullptr;
      }
      return builder()->CreateLoad(pointeeType, ptr, ident->name + ".ref.load");
    }
    llvm::Value *value = it->second;
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value)) {
      return builder()->CreateLoad(alloca->getAllocatedType(), alloca,
                                   ident->name + ".load");
    }
    return value;
  }

  // 静态字段：ClassName_field。
  if (!currentClassName_.empty()) {
    if (auto *global = module()->getNamedGlobal(
            currentClassName_ + "_" + ident->name)) {
      return builder()->CreateLoad(global->getValueType(), global,
                                   ident->name + ".static");
    }
  }

  // 全局变量。
  if (auto *global = module()->getNamedGlobal(ident->name)) {
    return builder()->CreateLoad(global->getValueType(), global,
                                 ident->name + ".global");
  }

  // 成员函数体内的裸字段名（如 self.x 写成 x）按当前类的字段解析。
  if (!currentClassName_.empty()) {
    auto classIt = structInfo_.find(currentClassName_);
    auto thisIt = namedValues_.find("self");
    if (classIt != structInfo_.end() && thisIt != namedValues_.end()) {
      auto fieldIt = classIt->second.find(ident->name);
      if (fieldIt != classIt->second.end()) {
        llvm::StructType *structTy = structTypes_[currentClassName_];
        llvm::Value *fieldPtr = builder()->CreateStructGEP(
            structTy, thisIt->second, fieldIt->second, ident->name + ".ptr");
        return builder()->CreateLoad(structTy->getElementType(fieldIt->second),
                                     fieldPtr, ident->name + ".load");
      }
    }
  }

  error("Unknown variable: " + ident->name);
  return nullptr;
}

namespace {
// 逐字段比较聚合值（元组/固定数组/切片等 LLVM struct/array 值），
// 避免直接把 icmp 用在聚合类型上生成非法 IR。
llvm::Value *emitAggregateEquality(llvm::IRBuilder<> &builder, llvm::Value *lhs,
                                   llvm::Value *rhs, llvm::Type *type) {
  if (!lhs || !rhs || !type || lhs->getType() != rhs->getType()) {
    return nullptr;
  }
  if (type->isStructTy()) {
    auto *structType = llvm::cast<llvm::StructType>(type);
    llvm::Value *combined = nullptr;
    for (unsigned i = 0; i < structType->getNumElements(); ++i) {
      llvm::Value *leftElem =
          builder.CreateExtractValue(lhs, i, "agg.eq.lhs");
      llvm::Value *rightElem =
          builder.CreateExtractValue(rhs, i, "agg.eq.rhs");
      llvm::Value *fieldEq = emitAggregateEquality(
          builder, leftElem, rightElem, structType->getElementType(i));
      if (!fieldEq) {
        return nullptr;
      }
      combined = combined
                     ? builder.CreateAnd(combined, fieldEq, "agg.eq.and")
                     : fieldEq;
    }
    return combined ? combined
                    : llvm::ConstantInt::getTrue(builder.getContext());
  }
  if (type->isArrayTy()) {
    auto *arrayType = llvm::cast<llvm::ArrayType>(type);
    llvm::Value *combined = nullptr;
    for (unsigned i = 0; i < arrayType->getNumElements(); ++i) {
      llvm::Value *leftElem =
          builder.CreateExtractValue(lhs, i, "agg.eq.lhs");
      llvm::Value *rightElem =
          builder.CreateExtractValue(rhs, i, "agg.eq.rhs");
      llvm::Value *elemEq = emitAggregateEquality(
          builder, leftElem, rightElem, arrayType->getElementType());
      if (!elemEq) {
        return nullptr;
      }
      combined = combined
                     ? builder.CreateAnd(combined, elemEq, "agg.eq.and")
                     : elemEq;
    }
    return combined ? combined
                    : llvm::ConstantInt::getTrue(builder.getContext());
  }
  if (type->isFloatingPointTy()) {
    return builder.CreateFCmpOEQ(lhs, rhs, "agg.eq.fcmp");
  }
  if (type->isIntegerTy() || type->isPointerTy()) {
    return builder.CreateICmpEQ(lhs, rhs, "agg.eq.icmp");
  }
  return nullptr;
}

// 递归生成聚合值的字典序比较结果：less = lhs < rhs，equal = lhs == rhs。
// 元组/固定数组按元素顺序依次比较，前面的元素相等时才比较后续元素。
bool emitAggregateOrdering(llvm::IRBuilder<> &builder, llvm::Value *lhs,
                           llvm::Value *rhs, llvm::Type *type,
                           llvm::Value *&less, llvm::Value *&equal,
                           const char *namePrefix) {
  if (!lhs || !rhs || !type || lhs->getType() != rhs->getType() ||
      lhs->getType() != type) {
    return false;
  }
  if (type->isStructTy() || type->isArrayTy()) {
    llvm::Value *accLess =
        llvm::ConstantInt::getFalse(builder.getContext());
    llvm::Value *accEqual =
        llvm::ConstantInt::getTrue(builder.getContext());
    unsigned count = 0;
    llvm::Type *elemType = nullptr;
    if (auto *structType = llvm::dyn_cast<llvm::StructType>(type)) {
      count = structType->getNumElements();
    } else if (auto *arrayType = llvm::dyn_cast<llvm::ArrayType>(type)) {
      count = static_cast<unsigned>(arrayType->getNumElements());
      elemType = arrayType->getElementType();
    }
    for (unsigned i = 0; i < count; ++i) {
      llvm::Type *fieldType = elemType;
      if (type->isStructTy()) {
        fieldType = llvm::cast<llvm::StructType>(type)->getElementType(i);
      }
      llvm::Value *leftElem =
          builder.CreateExtractValue(lhs, i, "agg.ord.lhs");
      llvm::Value *rightElem =
          builder.CreateExtractValue(rhs, i, "agg.ord.rhs");
      llvm::Value *elemLess = nullptr;
      llvm::Value *elemEqual = nullptr;
      if (!emitAggregateOrdering(builder, leftElem, rightElem, fieldType,
                                 elemLess, elemEqual, namePrefix)) {
        return false;
      }
      llvm::Value *prefixLess = builder.CreateAnd(
          accEqual, elemLess, std::string(namePrefix) + ".prefix");
      accLess =
          builder.CreateOr(accLess, prefixLess, std::string(namePrefix) + ".less");
      accEqual =
          builder.CreateAnd(accEqual, elemEqual, std::string(namePrefix) + ".eq");
    }
    less = accLess;
    equal = accEqual;
    return true;
  }
  if (type->isFloatingPointTy()) {
    less = builder.CreateFCmpOLT(lhs, rhs, std::string(namePrefix) + ".lt");
    equal = builder.CreateFCmpOEQ(lhs, rhs, std::string(namePrefix) + ".eq");
    return true;
  }
  if (type->isIntegerTy()) {
    less = builder.CreateICmpSLT(lhs, rhs, std::string(namePrefix) + ".lt");
    equal = builder.CreateICmpEQ(lhs, rhs, std::string(namePrefix) + ".eq");
    return true;
  }
  if (type->isPointerTy()) {
    less = builder.CreateICmpULT(lhs, rhs, std::string(namePrefix) + ".lt");
    equal = builder.CreateICmpEQ(lhs, rhs, std::string(namePrefix) + ".eq");
    return true;
  }
  return false;
}
} // namespace

// 生成二元表达式
llvm::Value *LLVMCodeGenerator::generateBinaryExpr(
    std::unique_ptr<ast::BinaryExpr> binaryExpr) {
  switch (binaryExpr->op) {
  case ast::BinaryExpr::Op::AddAssign:
  case ast::BinaryExpr::Op::SubAssign:
  case ast::BinaryExpr::Op::MulAssign:
  case ast::BinaryExpr::Op::DivAssign:
  case ast::BinaryExpr::Op::ModAssign:
  case ast::BinaryExpr::Op::AndAssign:
  case ast::BinaryExpr::Op::OrAssign:
  case ast::BinaryExpr::Op::XorAssign:
  case ast::BinaryExpr::Op::ShlAssign:
  case ast::BinaryExpr::Op::ShrAssign: {
    // 复合赋值：lhs op= rhs  等价于  lhs = lhs op rhs。
    // 这里先取左值地址，再 load / 运算 / store，避免把左值当成普通值。
    auto op = binaryExpr->op;
    llvm::Value *lhsPtr = getExpressionLValue(std::move(binaryExpr->left));
    llvm::Value *rhs = generateExpression(std::move(binaryExpr->right));
    if (!lhsPtr || !rhs) {
      return nullptr;
    }

    llvm::Type *valueType = rhs->getType();
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(lhsPtr)) {
      valueType = alloca->getAllocatedType();
    }

    llvm::Value *lhs =
        builder()->CreateLoad(valueType, lhsPtr, "compound.load");
    if (lhs->getType() != rhs->getType()) {
      if (lhs->getType()->isFloatingPointTy() && rhs->getType()->isIntegerTy()) {
        rhs = builder()->CreateSIToFP(rhs, lhs->getType(), "compound.cast");
      } else if (lhs->getType()->isIntegerTy() &&
                 rhs->getType()->isFloatingPointTy()) {
        rhs = builder()->CreateFPToSI(rhs, lhs->getType(), "compound.cast");
      } else if (lhs->getType()->isIntegerTy() && rhs->getType()->isIntegerTy()) {
        rhs = builder()->CreateIntCast(rhs, lhs->getType(), true,
                                       "compound.cast");
      }
    }

    llvm::Value *result = nullptr;
    switch (op) {
    case ast::BinaryExpr::Op::AddAssign:
      result = lhs->getType()->isFloatingPointTy()
                   ? builder()->CreateFAdd(lhs, rhs, "compound.add")
                   : builder()->CreateAdd(lhs, rhs, "compound.add");
      break;
    case ast::BinaryExpr::Op::SubAssign:
      result = lhs->getType()->isFloatingPointTy()
                   ? builder()->CreateFSub(lhs, rhs, "compound.sub")
                   : builder()->CreateSub(lhs, rhs, "compound.sub");
      break;
    case ast::BinaryExpr::Op::MulAssign:
      result = lhs->getType()->isFloatingPointTy()
                   ? builder()->CreateFMul(lhs, rhs, "compound.mul")
                   : builder()->CreateMul(lhs, rhs, "compound.mul");
      break;
    case ast::BinaryExpr::Op::DivAssign:
      result = lhs->getType()->isFloatingPointTy()
                   ? builder()->CreateFDiv(lhs, rhs, "compound.div")
                   : builder()->CreateSDiv(lhs, rhs, "compound.div");
      break;
    case ast::BinaryExpr::Op::ModAssign:
      result = builder()->CreateSRem(lhs, rhs, "compound.rem");
      break;
    case ast::BinaryExpr::Op::AndAssign:
      result = builder()->CreateAnd(lhs, rhs, "compound.and");
      break;
    case ast::BinaryExpr::Op::OrAssign:
      result = builder()->CreateOr(lhs, rhs, "compound.or");
      break;
    case ast::BinaryExpr::Op::XorAssign:
      result = builder()->CreateXor(lhs, rhs, "compound.xor");
      break;
    case ast::BinaryExpr::Op::ShlAssign:
      result = builder()->CreateShl(lhs, rhs, "compound.shl");
      break;
    case ast::BinaryExpr::Op::ShrAssign:
      result = builder()->CreateAShr(lhs, rhs, "compound.shr");
      break;
    default:
      break;
    }

    if (!result) {
      error("Unknown compound assignment operator");
      return nullptr;
    }
    builder()->CreateStore(result, lhsPtr);
    return result;
  }
  case ast::BinaryExpr::Op::Assign: {
    // 属性 setter：ClassName_set_prop(this, value)。
    if (auto *memberExpr =
            dynamic_cast<ast::MemberExpr *>(binaryExpr->left.get())) {
      std::string propertyOwner = memberExpr->structName;
      if (propertyOwner.empty()) {
        propertyOwner = currentClassName_;
      }
      if (!propertyOwner.empty()) {
        auto setterIt =
            functions_.find(propertyOwner + "_set_" + memberExpr->member);
        std::string setterOwner = propertyOwner;
        while (setterIt == functions_.end()) {
          auto baseIt = classBaseNames_.find(setterOwner);
          if (baseIt == classBaseNames_.end() || baseIt->second.empty()) {
            break;
          }
          setterOwner = baseIt->second;
          setterIt = functions_.find(setterOwner + "_set_" +
                                     memberExpr->member);
        }
        if (setterIt != functions_.end()) {
          llvm::Value *object =
              generateExpression(std::move(memberExpr->object));
          llvm::Value *rhs =
              generateExpression(std::move(binaryExpr->right));
          if (!object || !rhs) {
            return nullptr;
          }
          llvm::Value *thisPtr = object;
          if (auto *objectAlloca = llvm::dyn_cast<llvm::AllocaInst>(object)) {
            if (objectAlloca->getAllocatedType()->isStructTy()) {
              thisPtr = objectAlloca;
            } else if (objectAlloca->getAllocatedType()->isPointerTy()) {
              thisPtr = builder()->CreateLoad(
                  objectAlloca->getAllocatedType(), objectAlloca,
                  "pset.this.load");
            }
          } else if (object->getType()->isStructTy()) {
            llvm::AllocaInst *tmp =
                createEntryAlloca(object->getType(), "pset.this");
            builder()->CreateStore(object, tmp);
            thisPtr = tmp;
          }
          builder()->CreateCall(setterIt->second, {thisPtr, rhs});
          return rhs;
        }
      }
    }

    ast::Expression *leftExpr = binaryExpr->left.get();
    std::string leftName;
    std::shared_ptr<types::Type> leftDtorType;
    std::string leftAssignClassName;
    if (semanticModel_) {
      auto leftType = getExpressionSemanticType(leftExpr);
      while (leftType) {
        if (auto ref = std::dynamic_pointer_cast<types::ReferenceType>(leftType)) {
          leftType = ref->getBaseType();
        } else if (auto ro =
                       std::dynamic_pointer_cast<types::ReadonlyType>(leftType)) {
          leftType = ro->getBaseType();
        } else {
          break;
        }
      }
      if (auto cls = std::dynamic_pointer_cast<types::ClassType>(leftType)) {
        leftAssignClassName = cls->getName();
      }
    }
    if (auto *leftIdent = dynamic_cast<ast::Identifier *>(leftExpr)) {
      leftName = leftIdent->name;
      if (semanticModel_) {
        leftDtorType = getExpressionSemanticType(leftExpr);
      }
    }
    llvm::Type *leftSemanticTarget = nullptr;
    if (semanticModel_) {
      auto leftSemanticType =
          getExpressionSemanticType(leftExpr);
      if (leftSemanticType && leftSemanticType->isReference()) {
        auto reference =
            std::dynamic_pointer_cast<types::ReferenceType>(leftSemanticType);
        leftSemanticType = reference ? reference->getBaseType() : nullptr;
      }
      if (leftSemanticType) {
        leftSemanticTarget = lowerSemanticType(leftSemanticType);
      }
    }

    llvm::Value *lhsPtr = getExpressionLValue(std::move(binaryExpr->left));
    if (!lhsPtr) {
      return nullptr;
    }

    llvm::Type *targetType = nullptr;
    llvm::AllocaInst *targetAlloca =
        llvm::dyn_cast<llvm::AllocaInst>(lhsPtr);
    if (targetAlloca) {
      targetType = targetAlloca->getAllocatedType();
    } else if (leftSemanticTarget) {
      targetType = leftSemanticTarget;
    }

    // 用户定义的拷贝/移动赋值运算符：a = b / a = b~。
    if (!leftAssignClassName.empty() && targetType &&
        targetType->isStructTy()) {
      ast::Expression *rhsExpr = binaryExpr->right.get();
      bool isMoveAssignRhs = false;
      ast::Expression *innerRhs = rhsExpr;
      if (auto *unary = dynamic_cast<ast::UnaryExpr *>(rhsExpr);
          unary && unary->op == ast::UnaryExpr::Op::Move) {
        isMoveAssignRhs = true;
        innerRhs = unary->expr.get();
      }
      std::string opKey = leftAssignClassName +
                          (isMoveAssignRhs ? "__move_assign"
                                           : "__copy_assign");
      auto assignIt = functions_.find(opKey);
      if (assignIt != functions_.end() &&
          expressionMatchesClass(innerRhs, leftAssignClassName)) {
        llvm::Value *srcPtr = nullptr;
        if (isMoveAssignRhs) {
          if (auto *ident = dynamic_cast<ast::Identifier *>(innerRhs)) {
            auto it = namedValues_.find(ident->name);
            if (it != namedValues_.end() && it->second) {
              srcPtr = it->second;
              if (srcPtr == lhsPtr) {
                srcPtr = nullptr;
              } else {
                disableDestructorFlagsForStorage(srcPtr);
              }
            }
          }
        } else if (dynamic_cast<ast::Identifier *>(innerRhs) ||
                   dynamic_cast<ast::MemberExpr *>(innerRhs) ||
                   dynamic_cast<ast::SubscriptExpr *>(innerRhs)) {
          srcPtr = getExpressionLValue(cloneExpression(innerRhs));
        }
        if (srcPtr) {
          builder()->CreateCall(assignIt->second, {lhsPtr, srcPtr});
          if (!leftName.empty() && targetAlloca && leftDtorType) {
            bool reenabled = false;
            for (auto &entry : destructorEntries_) {
              if (entry.storage == targetAlloca && entry.flag) {
                builder()->CreateStore(
                    llvm::ConstantInt::getTrue(context()), entry.flag);
                reenabled = true;
              }
            }
            if (!reenabled) {
              registerDestructorForType(targetAlloca, leftDtorType);
            }
          }
          return lhsPtr;
        }
      }
    }

    // 固定数组整体赋值：数组字面量直接写入目标存储。
    if (targetType && targetType->isArrayTy()) {
      if (auto *arrayInit =
              dynamic_cast<ast::ArrayInitExpr *>(binaryExpr->right.get())) {
        emitArrayLiteralInitialization(llvm::cast<llvm::ArrayType>(targetType),
                                       targetAlloca
                                           ? static_cast<llvm::Value *>(
                                                 targetAlloca)
                                           : lhsPtr,
                                       arrayInit);
        return lhsPtr;
      }
    }

    // 数组变量赋予切片时保留别名：直接使用数组 alloca 的首地址，
    // 而不是先把数组加载成临时副本。
    if (targetType && targetType->isStructTy() &&
        isSliceStructType(targetType)) {
      if (auto *rightIdent =
              dynamic_cast<ast::Identifier *>(binaryExpr->right.get())) {
        auto valueIt = namedValues_.find(rightIdent->name);
        if (valueIt != namedValues_.end()) {
          auto *arrayAlloca =
              llvm::dyn_cast<llvm::AllocaInst>(valueIt->second);
          if (arrayAlloca &&
              arrayAlloca->getAllocatedType()->isArrayTy()) {
            auto *arrayType =
                llvm::cast<llvm::ArrayType>(arrayAlloca->getAllocatedType());
            llvm::Value *arrayPtr = builder()->CreateGEP(
                arrayType, arrayAlloca,
                {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
                 llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0)},
                "slice.assign.alias");
            llvm::Value *sliceValue = builder()->CreateInsertValue(
                llvm::UndefValue::get(targetType), arrayPtr, 0);
            sliceValue = builder()->CreateInsertValue(
                sliceValue,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()),
                                       arrayType->getNumElements()),
                1);
            builder()->CreateStore(sliceValue, lhsPtr);
            return lhsPtr;
          }
        }
      }
    }

    // late 变量首次赋值：若右侧是构造调用，直接在预留存储中构造。
    // leftExpr 在上面的 getExpressionLValue 中已被移动，不能继续解引用。
    if (!leftName.empty()) {
      auto lateIt = lateUninitialized_.find(leftName);
      if (lateIt != lateUninitialized_.end()) {
        if (auto *call =
                dynamic_cast<ast::CallExpr *>(binaryExpr->right.get())) {
          if (targetType && targetType->isStructTy() &&
              emitConstructorInto(call, lhsPtr, targetType)) {
            lateUninitialized_.erase(lateIt);
            return lhsPtr;
          }
          if (targetType && targetType->isStructTy() &&
              emitSretCallInto(call, lhsPtr, targetType)) {
            lateUninitialized_.erase(lateIt);
            return lhsPtr;
          }
        }
      }
    }

    ast::CallExpr *pendingCall = nullptr;
    llvm::AllocaInst *tempAssignDest = nullptr;
    llvm::Function *tempAssignFn = nullptr;
    llvm::Function *tempDtorFn = nullptr;
    bool tempConstructed = false;
    if (targetType && targetType->isStructTy() && !leftAssignClassName.empty()) {
      if (auto *call =
              dynamic_cast<ast::CallExpr *>(binaryExpr->right.get())) {
        if (expressionMatchesClass(call, leftAssignClassName)) {
          auto assignFnIt =
              functions_.find(leftAssignClassName + "__move_assign");
          if (assignFnIt == functions_.end()) {
            assignFnIt = functions_.find(leftAssignClassName + "__copy_assign");
          }
          if (assignFnIt != functions_.end()) {
            tempAssignFn = assignFnIt->second;
            tempAssignDest =
                createEntryAlloca(targetType, "temp.assign.dest");
            auto dtorIt = functions_.find(leftAssignClassName + "_~" +
                                          leftAssignClassName);
            if (dtorIt != functions_.end()) {
              tempDtorFn = dtorIt->second;
            }
            // 构造调用可直接构造到临时对象存储；工厂函数返回走 sret 目标。
            if (emitConstructorInto(call, tempAssignDest, targetType) ||
                emitSretCallInto(call, tempAssignDest, targetType)) {
              tempConstructed = true;
            } else {
              pendingSretDestinations_[call] = tempAssignDest;
              pendingCall = call;
            }
          }
        }
      }
    }
    if (tempConstructed) {
      builder()->CreateCall(tempAssignFn, {lhsPtr, tempAssignDest});
      if (tempDtorFn) {
        builder()->CreateCall(tempDtorFn, {tempAssignDest});
      }
      if (!leftName.empty() && targetAlloca && leftDtorType) {
        bool reenabled = false;
        for (auto &entry : destructorEntries_) {
          if (entry.storage == targetAlloca && entry.flag) {
            builder()->CreateStore(llvm::ConstantInt::getTrue(context()),
                                   entry.flag);
            reenabled = true;
          }
        }
        if (!reenabled) {
          registerDestructorForType(targetAlloca, leftDtorType);
        }
      }
      return lhsPtr;
    }
    if (!pendingCall && targetType && targetType->isStructTy()) {
      if (auto *call =
              dynamic_cast<ast::CallExpr *>(binaryExpr->right.get())) {
        pendingSretDestinations_[call] = lhsPtr;
        pendingCall = call;
      }
    }

    bool rhsIsStringLiteral = false;
    std::string rhsStringLiteralValue;
    if (auto *lit = dynamic_cast<ast::Literal *>(binaryExpr->right.get())) {
      if (lit->type == ast::Literal::Type::String) {
        rhsIsStringLiteral = true;
        rhsStringLiteralValue = lit->value;
      }
    }
    llvm::Value *rhs = generateExpression(std::move(binaryExpr->right));
    if (!rhs) {
      return nullptr;
    }
    bool assignedInPlace =
        pendingCall && pendingSretDestinations_.count(pendingCall) == 0;
    if (pendingCall) {
      pendingSretDestinations_.erase(pendingCall);
    }
    if (tempAssignDest && tempAssignFn) {
      if (!assignedInPlace) {
        if (rhs->getType() == targetType) {
          builder()->CreateStore(rhs, tempAssignDest);
        } else if (rhs->getType()->isStructTy() &&
                   tempAssignDest->getAllocatedType() == rhs->getType()) {
          builder()->CreateStore(rhs, tempAssignDest);
        } else if (auto *rhsAlloca = llvm::dyn_cast<llvm::AllocaInst>(rhs)) {
          if (rhsAlloca->getAllocatedType() == targetType) {
            rhs = builder()->CreateLoad(targetType, rhsAlloca,
                                        "temp.assign.load");
            builder()->CreateStore(rhs, tempAssignDest);
          }
        }
      }
      builder()->CreateCall(tempAssignFn, {lhsPtr, tempAssignDest});
      if (tempDtorFn) {
        builder()->CreateCall(tempDtorFn, {tempAssignDest});
      }
      if (!leftName.empty() && targetAlloca && leftDtorType) {
        bool reenabled = false;
        for (auto &entry : destructorEntries_) {
          if (entry.storage == targetAlloca && entry.flag) {
            builder()->CreateStore(
                llvm::ConstantInt::getTrue(context()), entry.flag);
            reenabled = true;
          }
        }
        if (!reenabled) {
          registerDestructorForType(targetAlloca, leftDtorType);
        }
      }
      return lhsPtr;
    }
    if (assignedInPlace) {
      return lhsPtr;
    }

    if (!targetType && lhsPtr->getType()->isPointerTy()) {
      // LLVM 15+ uses opaque pointers: a GEP result no longer carries the
      // pointee type.  The RHS type is the best available approximation for
      // the store type here; typed conversions are handled by the callers
      // that know the AST type.
      targetType = rhs->getType();
    }

    if (!targetType) {
      error("Assignment target is not addressable");
      return nullptr;
    }

    // 固定数组整体赋值：从另一数组 alloca 加载整个数组值。
    if (targetType->isArrayTy()) {
      if (auto *rhsAlloca = llvm::dyn_cast<llvm::AllocaInst>(rhs)) {
        if (rhsAlloca->getAllocatedType() == targetType) {
          rhs = builder()->CreateLoad(targetType, rhsAlloca,
                                      "array.assign.load");
        }
      }
    }

    // 数组/切片 to 切片赋值：构造 {ptr, len} 视图。
    if (targetType->isStructTy() && isSliceStructType(targetType)) {
      auto *rhsAlloca = llvm::dyn_cast<llvm::AllocaInst>(rhs);
      llvm::Type *rhsType =
          rhsAlloca ? rhsAlloca->getAllocatedType() : rhs->getType();
      if (rhsType == targetType) {
        if (rhsAlloca) {
          rhs = builder()->CreateLoad(targetType, rhsAlloca,
                                      "slice.assign.load");
        }
      } else if (rhsType->isArrayTy()) {
        auto *arrayType = llvm::cast<llvm::ArrayType>(rhsType);
        llvm::Value *arrayPtr = rhs;
        if (rhsAlloca) {
          arrayPtr = builder()->CreateGEP(
              arrayType, rhsAlloca,
              {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
               llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0)},
              "slice.assign.ptr");
        } else {
          llvm::AllocaInst *tmp =
              createEntryAlloca(arrayType, "slice.assign.tmp");
          builder()->CreateStore(rhs, tmp);
          arrayPtr = builder()->CreateGEP(
              arrayType, tmp,
              {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
               llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0)},
              "slice.assign.ptr");
        }
        llvm::Value *sliceValue = builder()->CreateInsertValue(
            llvm::UndefValue::get(targetType), arrayPtr, 0);
        sliceValue = builder()->CreateInsertValue(
            sliceValue,
            llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()),
                                   arrayType->getNumElements()),
            1);
        rhs = sliceValue;
      } else if (rhsIsStringLiteral && rhs->getType()->isPointerTy()) {
        // 字符串字面量表达式生成的是字节指针；赋给切片变量时需同时写入长度。
        std::string strValue = rhsStringLiteralValue;
        if (strValue.size() >= 2 && strValue.front() == '"' &&
            strValue.back() == '"') {
          strValue = strValue.substr(1, strValue.size() - 2);
        }
        long long byteLength = 0;
        for (size_t i = 0; i < strValue.size(); ++i) {
          if (strValue[i] == '\\' && i + 1 < strValue.size()) {
            ++i;
          }
          ++byteLength;
        }
        llvm::Value *sliceValue = builder()->CreateInsertValue(
            llvm::UndefValue::get(targetType), rhs, 0);
        sliceValue = builder()->CreateInsertValue(
            sliceValue,
            llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()),
                                   byteLength),
            1);
        rhs = sliceValue;
      }
    }

    // 实现类指针赋给接口值：构造 {data, vtable}。
    if (semanticModel_ && targetType->isStructTy() &&
        rhs->getType()->isPointerTy()) {
      auto semanticLeft = getExpressionSemanticType(leftExpr);
      if (semanticLeft && semanticLeft->isReference()) {
        auto ref = std::dynamic_pointer_cast<types::ReferenceType>(semanticLeft);
        semanticLeft = ref ? ref->getBaseType() : nullptr;
      }
      if (semanticLeft && semanticLeft->isInterface()) {
        llvm::Type *ptrType = llvm::PointerType::get(context(), 0);
        llvm::Value *dataPtr = rhs;
        if (auto *rhsAlloca = llvm::dyn_cast<llvm::AllocaInst>(rhs)) {
          if (rhsAlloca->getAllocatedType()->isPointerTy()) {
            dataPtr = builder()->CreateLoad(ptrType, rhsAlloca,
                                            "iface.assign.data");
          }
        }
        llvm::Value *vptr =
            builder()->CreateLoad(ptrType, dataPtr, "iface.assign.vptr");
        llvm::Value *fatValue = llvm::UndefValue::get(targetType);
        fatValue = builder()->CreateInsertValue(fatValue, dataPtr, 0,
                                                "iface.assign");
        fatValue = builder()->CreateInsertValue(fatValue, vptr, 1,
                                                "iface.assign.table");
        rhs = fatValue;
      }
    }

    if (rhs->getType() != targetType) {
      rhs = coerceScalarNumericType(rhs, targetType, *builder(),
                                    "assign.cast");
    }

    builder()->CreateStore(rhs, lhsPtr);
    if (!leftName.empty() && targetAlloca && leftDtorType) {
      // 若变量此前被移动，析构 flag 已被关闭；重新赋值后恢复自动析构。
      bool reenabled = false;
      for (auto &entry : destructorEntries_) {
        if (entry.storage == targetAlloca && entry.flag) {
          builder()->CreateStore(llvm::ConstantInt::getTrue(context()),
                                 entry.flag);
          reenabled = true;
        }
      }
      if (!reenabled) {
        registerDestructorForType(targetAlloca, leftDtorType);
      }
    }
    return rhs;
  }
  default:
    break;
  }

  // 逻辑与/或短路求值。
  if (binaryExpr->op == ast::BinaryExpr::Op::LogicAnd ||
      binaryExpr->op == ast::BinaryExpr::Op::LogicOr) {
    const bool isAnd = binaryExpr->op == ast::BinaryExpr::Op::LogicAnd;
    llvm::Value *lhs = generateExpression(std::move(binaryExpr->left));
    if (!lhs) {
      return nullptr;
    }
    lhs = toBoolean(builder(), lhs, "logic.lhs");
    llvm::BasicBlock *lhsBB = builder()->GetInsertBlock();
    llvm::Function *func = lhsBB->getParent();
    llvm::BasicBlock *rhsBB =
        llvm::BasicBlock::Create(context(), "logic.rhs", func);
    llvm::BasicBlock *endBB =
        llvm::BasicBlock::Create(context(), "logic.end", func);
    if (isAnd) {
      builder()->CreateCondBr(lhs, rhsBB, endBB);
    } else {
      builder()->CreateCondBr(lhs, endBB, rhsBB);
    }
    builder()->SetInsertPoint(rhsBB);
    llvm::Value *rhs = generateExpression(std::move(binaryExpr->right));
    if (!rhs) {
      return nullptr;
    }
    rhs = toBoolean(builder(), rhs, "logic.rhs.bool");
    llvm::BasicBlock *rhsEnd = builder()->GetInsertBlock();
    builder()->CreateBr(endBB);
    builder()->SetInsertPoint(endBB);
    llvm::PHINode *phi = builder()->CreatePHI(
        llvm::Type::getInt1Ty(context()), 2, "logic.result");
    phi->addIncoming(lhs, lhsBB);
    phi->addIncoming(rhs, rhsEnd);
    return phi;
  }

  auto leftSemanticType = getExpressionSemanticType(binaryExpr->left.get());
  auto rightSemanticType = getExpressionSemanticType(binaryExpr->right.get());
  llvm::Value *lhs = generateExpression(std::move(binaryExpr->left));
  llvm::Value *rhs = generateExpression(std::move(binaryExpr->right));

  if (!lhs || !rhs) {
    return nullptr;
  }

  // 查找操作符重载
  auto tryOperatorOverload = [&](const std::string &opName) -> llvm::Value * {
    llvm::Type *lhsType = lhs->getType();
    for (auto &[name, func] : functions_) {
      if (name.size() > opName.size() + 1 &&
          name.substr(name.size() - opName.size()) == opName &&
          name[name.size() - opName.size() - 1] == '_') {
        std::string className = name.substr(0, name.size() - opName.size() - 1);
        auto structIt = structTypes_.find(className);
        if (structIt != structTypes_.end()) {
          llvm::StructType *structType = structIt->second;
          if (lhsType == structType->getPointerTo() ||
              lhsType == structType) {
            std::vector<llvm::Value *> args;
            if (lhsType == structType) {
              llvm::AllocaInst *tmp =
                  builder()->CreateAlloca(structType, nullptr, "tmp");
              builder()->CreateStore(lhs, tmp);
              args.push_back(tmp);
            } else {
              args.push_back(lhs);
            }
            args.push_back(rhs);
            return builder()->CreateCall(func, args, "opoverload");
          }
        }
      }
    }
    return nullptr;
  };

  std::string opName;
  switch (binaryExpr->op) {
  case ast::BinaryExpr::Op::Add: opName = "operator+"; break;
  case ast::BinaryExpr::Op::Sub: opName = "operator-"; break;
  case ast::BinaryExpr::Op::Mul: opName = "operator*"; break;
  case ast::BinaryExpr::Op::Div: opName = "operator/"; break;
  case ast::BinaryExpr::Op::Mod: opName = "operator%"; break;
  case ast::BinaryExpr::Op::Eq: opName = "operator=="; break;
  case ast::BinaryExpr::Op::Ne: opName = "operator!="; break;
  case ast::BinaryExpr::Op::Lt: opName = "operator<"; break;
  case ast::BinaryExpr::Op::Le: opName = "operator<="; break;
  case ast::BinaryExpr::Op::Gt: opName = "operator>"; break;
  case ast::BinaryExpr::Op::Ge: opName = "operator>="; break;
  case ast::BinaryExpr::Op::And: opName = "operator&&"; break;
  case ast::BinaryExpr::Op::Or: opName = "operator||"; break;
  default: break;
  }

  if (!opName.empty()) {
    if (llvm::Value *result = tryOperatorOverload(opName)) {
      return result;
    }
  }

  // 数值二元运算：按较宽的操作数类型提升，避免 i32/i64 混用导致
  // LLVM IR 验证失败。指针运算和结构体运算不参与提升。
  if (lhs->getType()->isIntegerTy() || lhs->getType()->isFloatingPointTy()) {
    if (rhs->getType()->isIntegerTy() ||
        rhs->getType()->isFloatingPointTy()) {
      llvm::Type *lhsTy = lhs->getType();
      llvm::Type *rhsTy = rhs->getType();
      if (lhsTy->isIntegerTy() && rhsTy->isIntegerTy()) {
        unsigned lhsBits = lhsTy->getIntegerBitWidth();
        unsigned rhsBits = rhsTy->getIntegerBitWidth();
        if (lhsBits < rhsBits) {
          lhs = builder()->CreateIntCast(lhs, rhsTy, true, "num.cast");
        } else if (rhsBits < lhsBits) {
          rhs = builder()->CreateIntCast(rhs, lhsTy, true, "num.cast");
        }
      } else if (lhsTy->isFloatingPointTy() && rhsTy->isIntegerTy()) {
        rhs = builder()->CreateSIToFP(rhs, lhsTy, "num.cast");
      } else if (lhsTy->isIntegerTy() && rhsTy->isFloatingPointTy()) {
        lhs = builder()->CreateSIToFP(lhs, rhsTy, "num.cast");
      } else if (lhsTy->isFloatingPointTy() &&
                 rhsTy->isFloatingPointTy()) {
        unsigned lhsBits = lhsTy->getPrimitiveSizeInBits();
        unsigned rhsBits = rhsTy->getPrimitiveSizeInBits();
        if (lhsBits < rhsBits) {
          lhs = builder()->CreateFPExt(lhs, rhsTy, "num.cast");
        } else if (rhsBits < lhsBits) {
          rhs = builder()->CreateFPExt(rhs, lhsTy, "num.cast");
        }
      }
    }
  }

  auto emitAggregateOrderOp = [&](ast::BinaryExpr::Op op)
      -> llvm::Value * {
    if (!leftSemanticType || !leftSemanticType->isTuple() ||
        !rightSemanticType || !rightSemanticType->isTuple()) {
      error("Unsupported ordering comparison for aggregate type",
            binaryExpr.get());
      return nullptr;
    }
    if (!lhs->getType()->isStructTy() && !lhs->getType()->isArrayTy()) {
      error("Unsupported tuple ordering representation", binaryExpr.get());
      return nullptr;
    }
    const bool swapped =
        op == ast::BinaryExpr::Op::Gt || op == ast::BinaryExpr::Op::Ge;
    const bool includeEqual =
        op == ast::BinaryExpr::Op::Le || op == ast::BinaryExpr::Op::Ge;
    llvm::Value *less = nullptr;
    llvm::Value *equal = nullptr;
    if (!emitAggregateOrdering(*builder(), swapped ? rhs : lhs,
                               swapped ? lhs : rhs, lhs->getType(), less,
                               equal, "agg.ord")) {
      error("Unsupported tuple element type in ordering comparison",
            binaryExpr.get());
      return nullptr;
    }
    return includeEqual ? builder()->CreateOr(less, equal, "cmpordeq") : less;
  };

  switch (binaryExpr->op) {
  case ast::BinaryExpr::Op::Add:
    if (lhs->getType()->isFloatingPointTy()) {
      return builder()->CreateFAdd(lhs, rhs, "addtmp");
    }
    return builder()->CreateAdd(lhs, rhs, "addtmp");
  case ast::BinaryExpr::Op::Sub:
    if (lhs->getType()->isFloatingPointTy()) {
      return builder()->CreateFSub(lhs, rhs, "subtmp");
    }
    return builder()->CreateSub(lhs, rhs, "subtmp");
  case ast::BinaryExpr::Op::Mul:
    if (lhs->getType()->isFloatingPointTy()) {
      return builder()->CreateFMul(lhs, rhs, "multmp");
    }
    return builder()->CreateMul(lhs, rhs, "multmp");
  case ast::BinaryExpr::Op::Div:
    if (lhs->getType()->isFloatingPointTy()) {
      return builder()->CreateFDiv(lhs, rhs, "divtmp");
    }
    return builder()->CreateSDiv(lhs, rhs, "divtmp");
  case ast::BinaryExpr::Op::Mod:
    return builder()->CreateSRem(lhs, rhs, "modtmp");
  case ast::BinaryExpr::Op::Eq:
    if (lhs->getType()->isStructTy() || lhs->getType()->isArrayTy()) {
      llvm::Value *eq = emitAggregateEquality(*builder(), lhs, rhs,
                                              lhs->getType());
      if (!eq) {
        error("Unsupported equality comparison for aggregate type",
              binaryExpr.get());
        return nullptr;
      }
      return eq;
    }
    if (lhs->getType()->isFloatingPointTy()) {
      return builder()->CreateFCmpOEQ(lhs, rhs, "eqtmp");
    }
    return builder()->CreateICmpEQ(lhs, rhs, "eqtmp");
  case ast::BinaryExpr::Op::Ne:
    if (lhs->getType()->isStructTy() || lhs->getType()->isArrayTy()) {
      llvm::Value *eq = emitAggregateEquality(*builder(), lhs, rhs,
                                              lhs->getType());
      if (!eq) {
        error("Unsupported equality comparison for aggregate type",
              binaryExpr.get());
        return nullptr;
      }
      return builder()->CreateNot(eq, "netmp");
    }
    if (lhs->getType()->isFloatingPointTy()) {
      return builder()->CreateFCmpONE(lhs, rhs, "netmp");
    }
    return builder()->CreateICmpNE(lhs, rhs, "netmp");
  case ast::BinaryExpr::Op::Lt:
    if (lhs->getType()->isStructTy() || lhs->getType()->isArrayTy()) {
      return emitAggregateOrderOp(ast::BinaryExpr::Op::Lt);
    }
    if (lhs->getType()->isFloatingPointTy()) {
      return builder()->CreateFCmpOLT(lhs, rhs, "lttmp");
    }
    return builder()->CreateICmpSLT(lhs, rhs, "lttmp");
  case ast::BinaryExpr::Op::Le:
    if (lhs->getType()->isStructTy() || lhs->getType()->isArrayTy()) {
      return emitAggregateOrderOp(ast::BinaryExpr::Op::Le);
    }
    if (lhs->getType()->isFloatingPointTy()) {
      return builder()->CreateFCmpOLE(lhs, rhs, "letmp");
    }
    return builder()->CreateICmpSLE(lhs, rhs, "letmp");
  case ast::BinaryExpr::Op::Gt:
    if (lhs->getType()->isStructTy() || lhs->getType()->isArrayTy()) {
      return emitAggregateOrderOp(ast::BinaryExpr::Op::Gt);
    }
    if (lhs->getType()->isFloatingPointTy()) {
      return builder()->CreateFCmpOGT(lhs, rhs, "gttmp");
    }
    return builder()->CreateICmpSGT(lhs, rhs, "gttmp");
  case ast::BinaryExpr::Op::Ge:
    if (lhs->getType()->isStructTy() || lhs->getType()->isArrayTy()) {
      return emitAggregateOrderOp(ast::BinaryExpr::Op::Ge);
    }
    if (lhs->getType()->isFloatingPointTy()) {
      return builder()->CreateFCmpOGE(lhs, rhs, "getmp");
    }
    return builder()->CreateICmpSGE(lhs, rhs, "getmp");
  case ast::BinaryExpr::Op::And:
    return builder()->CreateAnd(lhs, rhs, "andtmp");
  case ast::BinaryExpr::Op::Or:
    return builder()->CreateOr(lhs, rhs, "ortmp");
  default:
    error("Unknown binary operator");
    return nullptr;
  }
}

// 生成一元表达式
llvm::Value *
LLVMCodeGenerator::generateUnaryExpr(std::unique_ptr<ast::UnaryExpr> unaryExpr,
                                     bool isLValue) {
  if (unaryExpr->op == ast::UnaryExpr::Op::Ref) {
    llvm::Value *lvalue = getExpressionLValue(std::move(unaryExpr->expr));
    if (!lvalue) {
      error("Operand of & is not addressable", unaryExpr.get());
    }
    return lvalue;
  }

  if (unaryExpr->op == ast::UnaryExpr::Op::Move) {
    auto *ident = dynamic_cast<ast::Identifier *>(unaryExpr->expr.get());
    if (!ident) {
      error("Move operand must be a variable identifier", unaryExpr.get());
      return nullptr;
    }
    auto storageIt = namedValues_.find(ident->name);
    if (storageIt == namedValues_.end()) {
      error("Move operand is not a local variable: " + ident->name,
            unaryExpr.get());
      return nullptr;
    }
    llvm::Value *storage = storageIt->second;
    // 先关闭被移动变量的自动析构标志：所有权已转移，离开作用域时不再析构。
    for (auto &entry : destructorEntries_) {
      if (entry.storage == storage && entry.flag) {
        builder()->CreateStore(llvm::ConstantInt::getFalse(context()),
                               entry.flag);
      }
    }
    return generateExpression(std::move(unaryExpr->expr));
  }

  switch (unaryExpr->op) {
  case ast::UnaryExpr::Op::Await:
    return generateAwaitExpr(std::move(unaryExpr));
  case ast::UnaryExpr::Op::PreIncrement:
  case ast::UnaryExpr::Op::PreDecrement:
  case ast::UnaryExpr::Op::PostIncrement:
  case ast::UnaryExpr::Op::PostDecrement: {
    auto op = unaryExpr->op;
    llvm::Value *ptr = getExpressionLValue(std::move(unaryExpr->expr));
    if (!ptr) {
      error("Increment/decrement target is not an lvalue");
      return nullptr;
    }

    llvm::Type *valueType = llvm::Type::getInt32Ty(context());
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(ptr)) {
      valueType = alloca->getAllocatedType();
    }

    llvm::Value *oldValue =
        builder()->CreateLoad(valueType, ptr, "incdec.load");
    llvm::Value *one = llvm::ConstantInt::get(valueType, 1);
    llvm::Value *newValue =
        (op == ast::UnaryExpr::Op::PreIncrement ||
         op == ast::UnaryExpr::Op::PostIncrement)
            ? builder()->CreateAdd(oldValue, one, "incdec.new")
            : builder()->CreateSub(oldValue, one, "incdec.new");
    builder()->CreateStore(newValue, ptr);

    bool isPrefix = (op == ast::UnaryExpr::Op::PreIncrement ||
                     op == ast::UnaryExpr::Op::PreDecrement);
    return isPrefix ? newValue : oldValue;
  }
  default:
    break;
  }

  // `^func` 取函数地址：函数符号不在本地变量表中，直接返回函数指针。
  if (unaryExpr->op == ast::UnaryExpr::Op::AddressOf) {
    if (auto *ident =
            dynamic_cast<ast::Identifier *>(unaryExpr->expr.get())) {
      llvm::Function *fn = nullptr;
      auto fnIt = functions_.find(ident->name);
      if (fnIt != functions_.end()) {
        fn = fnIt->second;
      } else if (auto *modFn = module()->getFunction(ident->name)) {
        fn = modFn;
      }
      if (fn) {
        llvm::Function *thunk = getOrCreateFunctionPointerThunk(fn);
        if (!thunk) {
          error("Failed to generate function pointer thunk");
          return nullptr;
        }
        auto *closureTy = typeLowering_.getOrCreateClosureType();
        llvm::Value *closure = llvm::UndefValue::get(closureTy);
        closure = builder()->CreateInsertValue(closure, thunk, 0,
                                               ident->name + ".fptr");
        closure = builder()->CreateInsertValue(
            closure, llvm::ConstantPointerNull::get(
                         llvm::PointerType::getUnqual(context())),
            1, ident->name + ".env");
        return closure;
      }
    }
  }

  ast::Expression *operandExpr = unaryExpr->expr.get();
  llvm::Value *operand = generateExpression(std::move(unaryExpr->expr));
  if (!operand) {
    return nullptr;
  }

  // 查找一元操作符重载
  std::string unaryOpName;
  switch (unaryExpr->op) {
  case ast::UnaryExpr::Op::Minus: unaryOpName = "operator-"; break;
  case ast::UnaryExpr::Op::Not: unaryOpName = "operator!"; break;
  case ast::UnaryExpr::Op::BitNot: unaryOpName = "operator~"; break;
  default: break;
  }

  if (!unaryOpName.empty()) {
    llvm::Type *opType = operand->getType();
    for (auto &[name, func] : functions_) {
      if (name.size() > unaryOpName.size() + 1 &&
          name.substr(name.size() - unaryOpName.size()) == unaryOpName &&
          name[name.size() - unaryOpName.size() - 1] == '_') {
        std::string className =
            name.substr(0, name.size() - unaryOpName.size() - 1);
        auto structIt = structTypes_.find(className);
        if (structIt != structTypes_.end()) {
          llvm::StructType *structType = structIt->second;
          if (opType == structType->getPointerTo() || opType == structType) {
            std::vector<llvm::Value *> args;
            if (opType == structType) {
              llvm::AllocaInst *tmp =
                  builder()->CreateAlloca(structType, nullptr, "tmp");
              builder()->CreateStore(operand, tmp);
              args.push_back(tmp);
            } else {
              args.push_back(operand);
            }
            return builder()->CreateCall(func, args, "unaryopoverload");
          }
        }
      }
    }
  }

  switch (unaryExpr->op) {
  case ast::UnaryExpr::Op::Minus:
    if (operand->getType()->isFloatingPointTy()) {
      return builder()->CreateFNeg(operand, "negtmp");
    }
    return builder()->CreateNeg(operand, "negtmp");
  case ast::UnaryExpr::Op::Not:
    return builder()->CreateNot(operand, "nottmp");
  case ast::UnaryExpr::Op::Dereference: {
    llvm::Type *pointeeType = nullptr;
    if (semanticModel_) {
      auto semanticType =
          getExpressionSemanticType(operandExpr);
      if (semanticType && semanticType->isReference()) {
        auto reference =
            std::dynamic_pointer_cast<types::ReferenceType>(semanticType);
        semanticType = reference ? reference->getBaseType() : nullptr;
      }
      if (semanticType && semanticType->isPointer()) {
        auto pointer =
            std::dynamic_pointer_cast<types::PointerType>(semanticType);
        if (pointer) {
          pointeeType = lowerSemanticType(pointer->getPointeeType());
        }
      }
    }
    if (!pointeeType) {
      error("Cannot infer pointee type for dereference", unaryExpr.get());
      return nullptr;
    }
    return builder()->CreateLoad(pointeeType, operand, "deref");
  }
  case ast::UnaryExpr::Op::AddressOf:
    return operand; // 返回地址
  case ast::UnaryExpr::Op::PreIncrement: {
    llvm::Value *one = llvm::ConstantInt::get(operand->getType(), 1);
    llvm::Value *result = builder()->CreateAdd(operand, one, "inctmp");
    if (isLValue) {
      builder()->CreateStore(result, operand);
    }
    return result;
  }
  case ast::UnaryExpr::Op::PreDecrement: {
    llvm::Value *one = llvm::ConstantInt::get(operand->getType(), 1);
    llvm::Value *result = builder()->CreateSub(operand, one, "dectmp");
    if (isLValue) {
      builder()->CreateStore(result, operand);
    }
    return result;
  }
  default:
    error("Unknown unary operator");
    return nullptr;
  }
}

// 调用实参转换：数组值/数组地址转切片，数值实参按形参类型提升。
llvm::Value *LLVMCodeGenerator::coerceCallArgument(llvm::Value *arg,
                                                   llvm::Type *paramType) {
  if (!arg || !paramType || arg->getType() == paramType) {
    return arg;
  }

  llvm::Type *valueType = arg->getType();
  llvm::AllocaInst *alloca = llvm::dyn_cast<llvm::AllocaInst>(arg);
  if (alloca) {
    valueType = alloca->getAllocatedType();
  }

  // 实现类指针 -> 接口值 {data, vtable}。
  if (paramType->isStructTy() && valueType->isPointerTy()) {
    auto *paramStruct = llvm::dyn_cast<llvm::StructType>(paramType);
    if (paramStruct && paramStruct->getName().ends_with("__fat")) {
      llvm::Type *ptrType = llvm::PointerType::get(context(), 0);
      llvm::Value *dataPtr = arg;
      if (alloca && alloca->getAllocatedType()->isPointerTy()) {
        dataPtr = builder()->CreateLoad(ptrType, alloca, "call.iface.data");
      }
      llvm::Value *vptr =
          builder()->CreateLoad(ptrType, dataPtr, "call.iface.vptr");
      llvm::Value *fatValue = llvm::UndefValue::get(paramType);
      fatValue = builder()->CreateInsertValue(fatValue, dataPtr, 0,
                                              "call.iface");
      return builder()->CreateInsertValue(fatValue, vptr, 1,
                                          "call.iface.table");
    }
  }

  // 按值传固定数组：从 alloca 加载完整数组值。
  if (alloca && paramType->isArrayTy() && valueType == paramType) {
    return builder()->CreateLoad(paramType, alloca, "call.array.load");
  }

  auto asArrayAlloca = [&]() -> llvm::AllocaInst * {
    if (alloca && valueType->isArrayTy()) {
      return alloca;
    }
    if (valueType->isArrayTy()) {
      llvm::AllocaInst *tmp =
          createEntryAlloca(valueType, "call.array.tmp");
      builder()->CreateStore(arg, tmp);
      return tmp;
    }
    return nullptr;
  };

  // 数组 -> 切片视图 {ptr, len}。
  if (auto *arrayAlloca = asArrayAlloca()) {
    auto *arrayType = llvm::cast<llvm::ArrayType>(valueType);
    llvm::StructType *sliceType =
        getOrCreateSliceType(arrayType->getElementType());
    if (paramType == sliceType) {
      llvm::Value *ptr = builder()->CreateGEP(
          arrayType, arrayAlloca,
          {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
           llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0)},
          "call.slice.ptr");
      llvm::Value *slice = builder()->CreateInsertValue(
          llvm::UndefValue::get(sliceType), ptr, 0);
      return builder()->CreateInsertValue(
          slice,
          llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()),
                                 arrayType->getNumElements()),
          1);
    }
    // 数组 -> 指向首元素的指针。
    if (paramType->isPointerTy()) {
      return builder()->CreateGEP(
          arrayType, arrayAlloca,
          {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
           llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0)},
          "call.array.ptr");
    }
  }

  // 切片 / literalview 地址 -> 视图值。
  auto isLiteralViewStructType = [&](llvm::Type *type) -> bool {
    auto *structType = llvm::dyn_cast_or_null<llvm::StructType>(type);
    return structType && structType->hasName() &&
           structType->getName() == "literalview";
  };
  if (alloca && paramType == valueType &&
      (isSliceStructType(valueType) ||
       isLiteralViewStructType(valueType))) {
    return builder()->CreateLoad(valueType, alloca, "call.view.load");
  }

  // 字节指针 / 字符串字面量 -> byte[] 切片或 literalview 视图。
  if (paramType->isStructTy() &&
      (isSliceStructType(paramType) ||
       isLiteralViewStructType(paramType)) &&
      arg->getType()->isPointerTy() &&
      !(alloca && isLiteralViewStructType(valueType))) {
    llvm::Type *elementType = nullptr;
    if (isSliceStructType(paramType)) {
      auto *sliceType = llvm::cast<llvm::StructType>(paramType);
      elementType = getSliceElementType(sliceType);
    } else {
      elementType = llvm::Type::getInt8Ty(context());
    }
    if (elementType && elementType->isIntegerTy(8)) {
      llvm::FunctionCallee strlenFn = module()->getOrInsertFunction(
          "strlen", llvm::FunctionType::get(llvm::Type::getInt64Ty(context()),
                                           {llvm::PointerType::getUnqual(context())},
                                           false));
      llvm::Value *len = builder()->CreateCall(strlenFn, {arg}, "slice.strlen");
      llvm::Value *sliceValue = builder()->CreateInsertValue(
          llvm::UndefValue::get(paramType), arg, 0);
      return builder()->CreateInsertValue(sliceValue, len, 1);
    }
  }

  // 引用参数：需要地址。显式 &x 已是指针；隐式只读引用则物化临时值。
  if (paramType->isPointerTy()) {
    if (arg->getType()->isPointerTy()) {
      return alloca ? static_cast<llvm::Value *>(alloca) : arg;
    }
    llvm::AllocaInst *tmp =
        createEntryAlloca(arg->getType(), "call.ref.tmp");
    builder()->CreateStore(arg, tmp);
    return tmp;
  }

  // 数值转换。
  if (paramType->isFloatingPointTy() && valueType->isIntegerTy()) {
    return builder()->CreateSIToFP(arg, paramType, "call.cast");
  }
  if (paramType->isIntegerTy() && valueType->isFloatingPointTy()) {
    return builder()->CreateFPToSI(arg, paramType, "call.cast");
  }
  if (paramType->isIntegerTy() && valueType->isIntegerTy()) {
    return builder()->CreateIntCast(arg, paramType, true, "call.cast");
  }
  if (paramType->isFloatingPointTy() && valueType->isFloatingPointTy()) {
    return coerceScalarNumericType(arg, paramType, *builder(), "call.cast");
  }
  return arg;
}

std::vector<llvm::Value *> LLVMCodeGenerator::coerceCallArguments(
    llvm::Function *func, std::vector<llvm::Value *> args,
    size_t argOffset) {
  if (!func) {
    return args;
  }
  for (size_t i = 0; i < args.size() && i + argOffset < func->arg_size();
       ++i) {
    args[i] = coerceCallArgument(args[i],
                                 func->getArg(i + argOffset)->getType());
  }
  return args;
}

void LLVMCodeGenerator::registerOutDestructors(
    llvm::Function *func, const std::vector<std::string> &argNames) {
  if (!func) {
    return;
  }
  auto flagsIt = functionOutParams_.find(func->getName().str());
  if (flagsIt == functionOutParams_.end()) {
    return;
  }
  const auto &flags = flagsIt->second;
  for (size_t i = 0; i < flags.size() && i < argNames.size(); ++i) {
    if (!flags[i] || argNames[i].empty()) {
      continue;
    }
    auto valueIt = namedValues_.find(argNames[i]);
    if (valueIt == namedValues_.end()) {
      continue;
    }
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(valueIt->second);
    if (!alloca) {
      continue;
    }
    llvm::Type *allocatedType = alloca->getAllocatedType();
    if (auto *arrayType = llvm::dyn_cast<llvm::ArrayType>(allocatedType)) {
      llvm::Type *elementType = arrayType->getElementType();
      if (auto *elementStruct = llvm::dyn_cast<llvm::StructType>(elementType)) {
        if (elementStruct->hasName()) {
          registerDestructorForArray(
              alloca, elementStruct->getName().str(), arrayType,
              arrayType->getNumElements());
        }
      }
      continue;
    }
    if (!allocatedType->isStructTy()) {
      continue;
    }
    auto *structType = llvm::cast<llvm::StructType>(allocatedType);
    if (structType->hasName()) {
      registerDestructorForClassName(alloca, structType->getName().str());
    }
  }
}

namespace {
// 字符串插值运行时辅助：向缓冲追加字节，返回新的写入位置。
// 所有辅助函数都自行限制写入 cap-1 以内，给结尾 NUL 留空间。
llvm::Function *getOrCreateInterpAppendBytesFn(llvm::Module &M,
                                               llvm::LLVMContext &Ctx) {
  if (auto *existing = M.getFunction("__c_hat_interp_append_bytes")) {
    return existing;
  }
  auto *ptrTy = llvm::PointerType::getUnqual(Ctx);
  auto *i8Ty = llvm::Type::getInt8Ty(Ctx);
  auto *i64Ty = llvm::Type::getInt64Ty(Ctx);
  auto *ft = llvm::FunctionType::get(i64Ty, {ptrTy, i64Ty, i64Ty, ptrTy, i64Ty},
                                     false);
  auto *fn = llvm::Function::Create(
      ft, llvm::Function::InternalLinkage, "__c_hat_interp_append_bytes", &M);
  auto args = fn->arg_begin();
  llvm::Value *dst = &*args++;
  llvm::Value *cap = &*args++;
  llvm::Value *pos = &*args++;
  llvm::Value *src = &*args++;
  llvm::Value *srcLen = &*args;

  auto *entryBB = llvm::BasicBlock::Create(Ctx, "entry", fn);
  auto *bodyBB = llvm::BasicBlock::Create(Ctx, "body", fn);
  auto *loopBB = llvm::BasicBlock::Create(Ctx, "copy.loop", fn);
  auto *endBB = llvm::BasicBlock::Create(Ctx, "copy.end", fn);
  auto *doneBB = llvm::BasicBlock::Create(Ctx, "done", fn);

  llvm::IRBuilder<> hb(entryBB);
  auto *zero = llvm::ConstantInt::get(i64Ty, 0);
  auto *one = llvm::ConstantInt::get(i64Ty, 1);
  auto *capPositive = hb.CreateICmpSGT(cap, zero, "cap.pos");
  auto *capMinusOne = hb.CreateSub(cap, one, "cap.minus1");
  llvm::Value *limit =
      hb.CreateSelect(capPositive, capMinusOne, zero, "limit");
  llvm::Value *avail = hb.CreateSub(limit, pos, "avail");
  auto *hasRoom = hb.CreateICmpSGT(avail, zero, "has.room");
  hb.CreateCondBr(hasRoom, bodyBB, doneBB);

  hb.SetInsertPoint(bodyBB);
  auto *tooBig = hb.CreateICmpSGT(srcLen, avail, "too.big");
  llvm::Value *copyLen = hb.CreateSelect(tooBig, avail, srcLen, "copy.len");
  auto *hasCopy = hb.CreateICmpSGT(copyLen, zero, "has.copy");
  hb.CreateCondBr(hasCopy, loopBB, endBB);

  hb.SetInsertPoint(loopBB);
  auto *idx = hb.CreatePHI(i64Ty, 2, "idx");
  idx->addIncoming(zero, bodyBB);
  auto *srcPtr = hb.CreateGEP(i8Ty, src, {idx}, "src.ptr");
  auto *ch = hb.CreateLoad(i8Ty, srcPtr, "ch");
  auto *dstIdx = hb.CreateAdd(pos, idx, "dst.idx");
  auto *dstPtr = hb.CreateGEP(i8Ty, dst, {dstIdx}, "dst.ptr");
  hb.CreateStore(ch, dstPtr);
  auto *idxNext = hb.CreateAdd(idx, one, "idx.next");
  idx->addIncoming(idxNext, loopBB);
  auto *more = hb.CreateICmpSLT(idxNext, copyLen, "more");
  hb.CreateCondBr(more, loopBB, endBB);

  hb.SetInsertPoint(endBB);
  auto *newPos = hb.CreateAdd(pos, copyLen, "new.pos");
  hb.CreateRet(newPos);

  hb.SetInsertPoint(doneBB);
  hb.CreateRet(pos);
  return fn;
}

// 追加 NUL 结尾的 C 字符串。
llvm::Function *getOrCreateInterpAppendCstrFn(llvm::Module &M,
                                              llvm::LLVMContext &Ctx) {
  if (auto *existing = M.getFunction("__c_hat_interp_append_cstr")) {
    return existing;
  }
  auto *ptrTy = llvm::PointerType::getUnqual(Ctx);
  auto *i8Ty = llvm::Type::getInt8Ty(Ctx);
  auto *i64Ty = llvm::Type::getInt64Ty(Ctx);
  auto *ft = llvm::FunctionType::get(i64Ty, {ptrTy, i64Ty, i64Ty, ptrTy}, false);
  auto *fn = llvm::Function::Create(
      ft, llvm::Function::InternalLinkage, "__c_hat_interp_append_cstr", &M);
  auto args = fn->arg_begin();
  llvm::Value *dst = &*args++;
  llvm::Value *cap = &*args++;
  llvm::Value *pos = &*args++;
  llvm::Value *src = &*args;

  auto *entryBB = llvm::BasicBlock::Create(Ctx, "entry", fn);
  auto *loopBB = llvm::BasicBlock::Create(Ctx, "loop", fn);
  auto *bodyBB = llvm::BasicBlock::Create(Ctx, "body", fn);
  auto *doneBB = llvm::BasicBlock::Create(Ctx, "done", fn);

  llvm::IRBuilder<> hb(entryBB);
  auto *zero = llvm::ConstantInt::get(i64Ty, 0);
  auto *one = llvm::ConstantInt::get(i64Ty, 1);
  auto *zeroCh = llvm::ConstantInt::get(i8Ty, 0);
  auto *capPositive = hb.CreateICmpSGT(cap, zero, "cap.pos");
  auto *capMinusOne = hb.CreateSub(cap, one, "cap.minus1");
  llvm::Value *limit =
      hb.CreateSelect(capPositive, capMinusOne, zero, "limit");
  hb.CreateBr(loopBB);

  hb.SetInsertPoint(loopBB);
  auto *curPos = hb.CreatePHI(i64Ty, 2, "pos.phi");
  curPos->addIncoming(pos, entryBB);
  auto *curSrc = hb.CreatePHI(ptrTy, 2, "src.phi");
  curSrc->addIncoming(src, entryBB);
  auto *ch = hb.CreateLoad(i8Ty, curSrc, "ch");
  auto *notNul = hb.CreateICmpNE(ch, zeroCh, "not.nul");
  auto *hasRoom = hb.CreateICmpSLT(curPos, limit, "room");
  auto *canCopy = hb.CreateAnd(notNul, hasRoom, "can.copy");
  hb.CreateCondBr(canCopy, bodyBB, doneBB);

  hb.SetInsertPoint(bodyBB);
  auto *dstPtr = hb.CreateGEP(i8Ty, dst, {curPos}, "dst.ptr");
  hb.CreateStore(ch, dstPtr);
  auto *posNext = hb.CreateAdd(curPos, one, "pos.next");
  auto *srcNext = hb.CreateGEP(i8Ty, curSrc, {one}, "src.next");
  curPos->addIncoming(posNext, bodyBB);
  curSrc->addIncoming(srcNext, bodyBB);
  hb.CreateBr(loopBB);

  hb.SetInsertPoint(doneBB);
  hb.CreateRet(curPos);
  return fn;
}

// 追加有符号/无符号 64 位整数十进制表示。
llvm::Function *getOrCreateInterpAppendIntFn(llvm::Module &M,
                                             llvm::LLVMContext &Ctx,
                                             bool isSigned) {
  const char *name = isSigned ? "__c_hat_interp_append_i64"
                              : "__c_hat_interp_append_u64";
  if (auto *existing = M.getFunction(name)) {
    return existing;
  }
  auto *ptrTy = llvm::PointerType::getUnqual(Ctx);
  auto *i8Ty = llvm::Type::getInt8Ty(Ctx);
  auto *i32Ty = llvm::Type::getInt32Ty(Ctx);
  auto *i64Ty = llvm::Type::getInt64Ty(Ctx);
  auto *ft = llvm::FunctionType::get(i64Ty, {ptrTy, i64Ty, i64Ty, i64Ty}, false);
  auto *fn = llvm::Function::Create(ft, llvm::Function::InternalLinkage, name,
                                    &M);
  auto args = fn->arg_begin();
  llvm::Value *dst = &*args++;
  llvm::Value *cap = &*args++;
  llvm::Value *pos = &*args++;
  llvm::Value *value = &*args;

  auto *entryBB = llvm::BasicBlock::Create(Ctx, "entry", fn);
  auto *zeroBB = llvm::BasicBlock::Create(Ctx, "zero", fn);
  auto *digitsLoopBB = llvm::BasicBlock::Create(Ctx, "digits.loop", fn);
  auto *afterDigitsBB = llvm::BasicBlock::Create(Ctx, "digits.done", fn);
  auto *signBB = llvm::BasicBlock::Create(Ctx, "sign", fn);
  auto *copyPrepBB = llvm::BasicBlock::Create(Ctx, "copy.prep", fn);
  auto *copyLoopBB = llvm::BasicBlock::Create(Ctx, "copy.loop", fn);
  auto *copyBodyBB = llvm::BasicBlock::Create(Ctx, "copy.body", fn);
  auto *copyDoneBB = llvm::BasicBlock::Create(Ctx, "copy.done", fn);

  llvm::IRBuilder<> hb(entryBB);
  auto *zero = llvm::ConstantInt::get(i64Ty, 0);
  auto *one = llvm::ConstantInt::get(i64Ty, 1);
  auto *ten = llvm::ConstantInt::get(i64Ty, 10);
  auto *digitCharBase = llvm::ConstantInt::get(i64Ty, static_cast<uint64_t>('0'));
  // tmp[24] 足够容纳 64 位整数的最长十进制表示（含符号）。
  auto *tmpTy = llvm::ArrayType::get(i8Ty, 24);
  auto *tmpAlloca = hb.CreateAlloca(tmpTy, nullptr, "digits.tmp");
  auto *zero32 = llvm::ConstantInt::get(i32Ty, 0);
  llvm::Value *isNeg = llvm::ConstantInt::getFalse(Ctx);
  llvm::Value *absValue = value;
  if (isSigned) {
    auto *negCmp = hb.CreateICmpSLT(value, zero, "is.neg");
    auto *negValue = hb.CreateSub(zero, value, "neg.value");
    absValue = hb.CreateSelect(negCmp, negValue, value, "abs.value");
    isNeg = negCmp;
  }
  auto *isZero = hb.CreateICmpEQ(absValue, zero, "is.zero");
  hb.CreateCondBr(isZero, zeroBB, digitsLoopBB);

  hb.SetInsertPoint(zeroBB);
  auto *zeroPtr =
      hb.CreateGEP(tmpTy, tmpAlloca, {zero32, zero32}, "zero.slot");
  hb.CreateStore(llvm::ConstantInt::get(i8Ty, static_cast<uint64_t>('0')),
                 zeroPtr);
  hb.CreateBr(afterDigitsBB);

  hb.SetInsertPoint(digitsLoopBB);
  auto *curAbs = hb.CreatePHI(i64Ty, 2, "cur.abs");
  curAbs->addIncoming(absValue, entryBB);
  auto *count = hb.CreatePHI(i64Ty, 2, "count");
  count->addIncoming(zero, entryBB);
  auto *digit = hb.CreateURem(curAbs, ten, "digit");
  auto *nextAbs = hb.CreateUDiv(curAbs, ten, "next.abs");
  auto *ch64 = hb.CreateAdd(digit, digitCharBase, "digit.ch64");
  auto *ch = hb.CreateIntCast(ch64, i8Ty, false, "digit.ch");
  auto *count32 = hb.CreateIntCast(count, i32Ty, false, "count32");
  auto *slot = hb.CreateGEP(tmpTy, tmpAlloca, {zero32, count32}, "slot");
  hb.CreateStore(ch, slot);
  auto *countNext = hb.CreateAdd(count, one, "count.next");
  auto *digitsDone = hb.CreateICmpEQ(nextAbs, zero, "digits.done");
  curAbs->addIncoming(nextAbs, digitsLoopBB);
  count->addIncoming(countNext, digitsLoopBB);
  hb.CreateCondBr(digitsDone, afterDigitsBB, digitsLoopBB);

  hb.SetInsertPoint(afterDigitsBB);
  auto *finalCount = hb.CreatePHI(i64Ty, 2, "final.count");
  finalCount->addIncoming(one, zeroBB);
  finalCount->addIncoming(countNext, digitsLoopBB);
  auto *capPositive = hb.CreateICmpSGT(cap, zero, "cap.pos");
  auto *capMinusOne = hb.CreateSub(cap, one, "cap.minus1");
  llvm::Value *limit =
      hb.CreateSelect(capPositive, capMinusOne, zero, "limit");
  auto *needSign = hb.CreateAnd(isNeg, hb.CreateICmpSLT(pos, limit), "need.sign");
  hb.CreateCondBr(needSign, signBB, copyPrepBB);

  hb.SetInsertPoint(signBB);
  auto *signPtr = hb.CreateGEP(i8Ty, dst, {pos}, "sign.ptr");
  hb.CreateStore(
      llvm::ConstantInt::get(i8Ty, static_cast<uint64_t>('-')), signPtr);
  auto *posAfterSign = hb.CreateAdd(pos, one, "pos.sign");
  hb.CreateBr(copyPrepBB);

  hb.SetInsertPoint(copyPrepBB);
  auto *startPos = hb.CreatePHI(i64Ty, 2, "start.pos");
  startPos->addIncoming(pos, afterDigitsBB);
  startPos->addIncoming(posAfterSign, signBB);
  hb.CreateBr(copyLoopBB);

  hb.SetInsertPoint(copyLoopBB);
  auto *outIdx = hb.CreatePHI(i64Ty, 2, "out.idx");
  outIdx->addIncoming(zero, copyPrepBB);
  auto *writePos = hb.CreatePHI(i64Ty, 2, "write.pos");
  writePos->addIncoming(startPos, copyPrepBB);
  auto *stillDigits = hb.CreateICmpSLT(outIdx, finalCount, "still.digits");
  auto *room = hb.CreateICmpSLT(writePos, limit, "room");
  auto *canCopy = hb.CreateAnd(stillDigits, room, "can.copy");
  hb.CreateCondBr(canCopy, copyBodyBB, copyDoneBB);

  hb.SetInsertPoint(copyBodyBB);
  auto *digitIdx = hb.CreateSub(finalCount, one, "digit.idx.base");
  digitIdx = hb.CreateSub(digitIdx, outIdx, "digit.idx");
  auto *digitIdx32 = hb.CreateIntCast(digitIdx, i32Ty, false, "digit.idx32");
  auto *digitSlot =
      hb.CreateGEP(tmpTy, tmpAlloca, {zero32, digitIdx32}, "digit.slot");
  auto *digitByte = hb.CreateLoad(i8Ty, digitSlot, "digit.byte");
  auto *outPtr = hb.CreateGEP(i8Ty, dst, {writePos}, "out.ptr");
  hb.CreateStore(digitByte, outPtr);
  auto *outIdxNext = hb.CreateAdd(outIdx, one, "out.idx.next");
  auto *writePosNext = hb.CreateAdd(writePos, one, "write.pos.next");
  outIdx->addIncoming(outIdxNext, copyBodyBB);
  writePos->addIncoming(writePosNext, copyBodyBB);
  hb.CreateBr(copyLoopBB);

  hb.SetInsertPoint(copyDoneBB);
  hb.CreateRet(writePos);
  return fn;
}
} // namespace

// 生成调用表达式
llvm::Value *
LLVMCodeGenerator::generateCallExpr(std::unique_ptr<ast::CallExpr> callExpr) {
  if (callExpr->reflectionReplacement) {
    return generateExpression(std::move(callExpr->reflectionReplacement));
  }
  if (auto *ident = dynamic_cast<ast::Identifier *>(callExpr->callee.get());
      ident && ident->name == "__c_hat_interp") {
    return generateInterpolationExpr(callExpr.get());
  }
  std::vector<std::string> outArgNames(callExpr->args.size());
  for (size_t i = 0; i < callExpr->args.size(); ++i) {
    if (auto *unary =
            dynamic_cast<ast::UnaryExpr *>(callExpr->args[i].get());
        unary && unary->op == ast::UnaryExpr::Op::Ref) {
      if (auto *ident =
              dynamic_cast<ast::Identifier *>(unary->expr.get())) {
        outArgNames[i] = ident->name;
      }
    }
  }

  // 获取函数名
  std::string funcName;
  if (auto *ident = dynamic_cast<ast::Identifier *>(callExpr->callee.get())) {
    funcName = ident->name;
  }

  // 按值传递 class 实参：如果形参是 LLVM 结构体，且对应类定义了
// 拷贝/移动构造，则在调用方构造参数副本并返回加载后的结构体值。
  auto tryBuildByValueClassArg =
      [&](std::unique_ptr<ast::Expression> &arg,
          llvm::Type *paramTy) -> llvm::Value * {
    if (!paramTy || !paramTy->isStructTy()) {
      return nullptr;
    }
    std::string paramClassName =
        llvm::cast<llvm::StructType>(paramTy)->getStructName().str();
    if (paramClassName.empty() ||
        !expressionMatchesClass(arg.get(), paramClassName) ||
        (functions_.find(paramClassName + "__copy_ctor") == functions_.end() &&
         functions_.find(paramClassName + "__move_ctor") == functions_.end())) {
      return nullptr;
    }
    bool isMoveArg = false;
    ast::Expression *innerArg = arg.get();
    if (auto *unary = dynamic_cast<ast::UnaryExpr *>(arg.get());
        unary && unary->op == ast::UnaryExpr::Op::Move) {
      isMoveArg = true;
      innerArg = unary->expr.get();
    }
    std::string ctorKey =
        paramClassName + (isMoveArg ? "__move_ctor" : "__copy_ctor");
    auto ctorIt = functions_.find(ctorKey);
    if (ctorIt == functions_.end()) {
      return nullptr;
    }
    llvm::Value *srcPtr = nullptr;
    if (isMoveArg) {
      if (auto *ident = dynamic_cast<ast::Identifier *>(innerArg)) {
        auto valueIt = namedValues_.find(ident->name);
        if (valueIt != namedValues_.end() && valueIt->second) {
          srcPtr = valueIt->second;
          disableDestructorFlagsForStorage(srcPtr);
        }
      }
    } else if (dynamic_cast<ast::Identifier *>(innerArg) ||
               dynamic_cast<ast::MemberExpr *>(innerArg) ||
               dynamic_cast<ast::SubscriptExpr *>(innerArg)) {
      srcPtr = getExpressionLValue(cloneExpression(innerArg));
    }
    if (!srcPtr) {
      return nullptr;
    }
    llvm::AllocaInst *copyTemp = createEntryAlloca(paramTy, "arg.copy.tmp");
    builder()->CreateCall(ctorIt->second, {copyTemp, srcPtr});
    return builder()->CreateLoad(paramTy, copyTemp, "arg.copy.value");
  };

  // 成员方法调用：obj.method(args) / ptr->method(args)
  if (auto *member =
          dynamic_cast<ast::MemberExpr *>(callExpr->callee.get())) {
    // 运行期 RTTI 元数据查询：field_count/method_count/field_name/method_name/
    // field_type_name/method_param_count/has_field/has_method/find_field/find_method。
    const std::string &rttiMember = member->member;
    bool isRttiCountQuery =
        rttiMember == "field_count" || rttiMember == "method_count";
    bool isRttiNameLookup = rttiMember == "has_field" ||
                            rttiMember == "has_method" ||
                            rttiMember == "find_field" ||
                            rttiMember == "find_method";
    bool isRttiIndexStringQuery = rttiMember == "field_name" ||
                                  rttiMember == "method_name" ||
                                  rttiMember == "field_type_name";
    bool isRttiFieldMetricQuery =
        rttiMember == "field_offset" || rttiMember == "field_size";
    bool isRttiParamCountQuery = rttiMember == "method_param_count";
    if (!dynamic_cast<ast::ReflectionExpr *>(member->object.get()) &&
        (isRttiCountQuery || isRttiNameLookup || isRttiIndexStringQuery ||
         isRttiFieldMetricQuery || isRttiParamCountQuery)) {
      auto ownerType = semanticModel_
                           ? getExpressionSemanticType(member->object.get())
                           : nullptr;
      while (ownerType &&
             (ownerType->isPointer() || ownerType->isReference() ||
              ownerType->isReadonly())) {
        if (ownerType->isPointer()) {
          auto ptrType =
              std::dynamic_pointer_cast<types::PointerType>(ownerType);
          ownerType = ptrType ? ptrType->getPointeeType() : nullptr;
        } else if (ownerType->isReference()) {
          auto refType =
              std::dynamic_pointer_cast<types::ReferenceType>(ownerType);
          ownerType = refType ? refType->getBaseType() : nullptr;
        } else {
          ownerType = ownerType->getBaseType();
        }
      }
      if (ownerType && ownerType->isLiteralView()) {
        bool fieldsQuery = rttiMember == "field_count" ||
                           rttiMember == "field_name" ||
                           rttiMember == "field_type_name" ||
                           rttiMember == "field_offset" ||
                           rttiMember == "field_size" ||
                           rttiMember == "has_field" ||
                           rttiMember == "find_field";
        bool wantsArgs = !isRttiCountQuery;
        if (!wantsArgs && !callExpr->args.empty()) {
          error(rttiMember + " expects no arguments", callExpr.get());
          return nullptr;
        }
        if (wantsArgs && callExpr->args.size() != 1) {
          error(rttiMember + " expects exactly one argument", callExpr.get());
          return nullptr;
        }
        llvm::Value *view =
            generateExpression(std::move(member->object));
        if (!view) {
          error("Failed to generate RTTI receiver view", callExpr.get());
          return nullptr;
        }
        if (isRttiCountQuery) {
          return emitRttiCountForView(view, fieldsQuery);
        }
        llvm::Value *arg = generateExpression(std::move(callExpr->args[0]));
        if (!arg) {
          error("Failed to generate RTTI query argument", callExpr.get());
          return nullptr;
        }
        if (isRttiNameLookup) {
          llvm::Value *index =
              emitRttiFindNameForView(view, fieldsQuery, arg);
          if (!index) {
            return nullptr;
          }
          if (rttiMember == "has_field" || rttiMember == "has_method") {
            return builder()->CreateICmpSGE(
                index, llvm::ConstantInt::get(index->getType(), 0),
                "rtti.has");
          }
          return index;
        }
        if (isRttiFieldMetricQuery) {
          return emitRttiFieldMetricAtForView(
              view, rttiMember == "field_size", arg);
        }
        if (isRttiParamCountQuery) {
          return emitRttiMethodParamCountAtForView(view, arg);
        }
        if (rttiMember == "field_type_name") {
          return emitRttiFieldTypeAtForView(view, arg);
        }
        return emitRttiNameAtForView(
            view, rttiMember == "field_name", arg);
      }
    }
    // 编译期反射元信息方法：@T.field_count() / @T.method_count()
    if (dynamic_cast<ast::ReflectionExpr *>(member->object.get()) &&
        (member->member == "field_count" ||
         member->member == "method_count")) {
      std::unique_ptr<ast::MemberExpr> owned(
          static_cast<ast::MemberExpr *>(callExpr->callee.release()));
      return generateMemberExpr(std::move(owned));
    }
    // 静态方法：ClassName.method(...)，没有 this 参数。
    if (auto *objectIdent =
            dynamic_cast<ast::Identifier *>(member->object.get())) {
      auto staticIt =
          functions_.find(objectIdent->name + "_" + member->member);
      if (staticIt != functions_.end() &&
          staticIt->second->arg_size() == callExpr->args.size()) {
        std::vector<llvm::Value *> args;
        for (auto &arg : callExpr->args) {
          args.push_back(generateExpression(std::move(arg)));
        }
        if (staticIt->second->getReturnType()->isVoidTy()) {
          return builder()->CreateCall(staticIt->second, args);
        }
        return builder()->CreateCall(staticIt->second, args, "scall");
      }
    }

    if (member->movableReceiverCall) {
      if (auto *objIdent =
              dynamic_cast<ast::Identifier *>(member->object.get())) {
        auto storageIt = namedValues_.find(objIdent->name);
        if (storageIt != namedValues_.end()) {
          for (auto &entry : destructorEntries_) {
            if (entry.storage == storageIt->second && entry.flag) {
              // 接收者所有权转移给 self~ 方法：关闭调用方自动析构标志。
              builder()->CreateStore(llvm::ConstantInt::getFalse(context()),
                                     entry.flag);
            }
          }
        }
      }
    }

    // 接收者若是可取地址的存储（局部值变量、字段、下标元素），直接把
    // 其地址作为 this，避免把方法调用作用在临时副本上导致字段修改丢失。
    llvm::Value *object = nullptr;
    if (auto *objIdent =
            dynamic_cast<ast::Identifier *>(member->object.get())) {
      auto storageIt = namedValues_.find(objIdent->name);
      if (storageIt != namedValues_.end() && storageIt->second) {
        if (auto *alloca =
                llvm::dyn_cast<llvm::AllocaInst>(storageIt->second)) {
          if (alloca->getAllocatedType()->isStructTy()) {
            object = alloca;
          }
        }
      }
    } else if (dynamic_cast<ast::MemberExpr *>(member->object.get()) ||
               dynamic_cast<ast::SubscriptExpr *>(member->object.get())) {
      object = getExpressionLValue(cloneExpression(member->object.get()));
    }
    if (!object) {
      object = generateExpression(std::move(member->object));
    }
    if (!object) {
      return nullptr;
    }

    std::string className = member->structName;
    if (className.empty()) {
      className = currentClassName_;
    }
    if (className.empty()) {
      if (auto *structTy = llvm::dyn_cast<llvm::StructType>(object->getType())) {
        className = structTy->getName().str();
      }
    }

    // 查找方法签名（含继承链），用于按值 class 形参的拷贝/移动构造。
    llvm::Function *methodSigFn = nullptr;
    size_t methodArgOffset = 1; // this
    {
      std::string ownerClass = className;
      auto sigIt = functions_.find(ownerClass + "_" + member->member);
      while (sigIt == functions_.end()) {
        auto baseIt = classBaseNames_.find(ownerClass);
        if (baseIt == classBaseNames_.end() || baseIt->second.empty()) {
          break;
        }
        ownerClass = baseIt->second;
        sigIt = functions_.find(ownerClass + "_" + member->member);
      }
      if (sigIt != functions_.end()) {
        methodSigFn = sigIt->second;
        if (sretFunctions_.count(sigIt->first) > 0) {
          methodArgOffset = 2; // sret + this
        }
      }
    }

    std::vector<std::shared_ptr<types::Type>> *interfaceParamTypes = nullptr;
    if (!methodSigFn && interfaceNames_.count(className) > 0) {
      auto ifaceIt = interfaceMethodParamTypes_.find(className);
      if (ifaceIt != interfaceMethodParamTypes_.end()) {
        auto methodIt = ifaceIt->second.find(member->member);
        if (methodIt != ifaceIt->second.end()) {
          interfaceParamTypes = &methodIt->second;
        }
      }
    }

    // 方法第一个参数是 this；把对象统一成指向结构体的指针。
    llvm::Value *thisPtr = object;
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(object)) {
      if (alloca->getAllocatedType()->isStructTy()) {
        thisPtr = alloca;
      } else if (alloca->getAllocatedType()->isPointerTy()) {
        thisPtr = builder()->CreateLoad(alloca->getAllocatedType(), alloca,
                                       "mcall.this.load");
      }
    } else if (object->getType()->isStructTy()) {
      llvm::AllocaInst *tmp =
          builder()->CreateAlloca(object->getType(), nullptr, "mcall.this");
      builder()->CreateStore(object, tmp);
      thisPtr = tmp;
    }

    std::vector<llvm::Value *> args;
    args.push_back(thisPtr);
    for (auto &arg : callExpr->args) {
      size_t argIndex = args.size() - 1;
      llvm::Value *argValue = nullptr;
      if (methodSigFn && methodSigFn->getFunctionType() &&
          methodArgOffset + argIndex <
              methodSigFn->getFunctionType()->getNumParams()) {
        llvm::Type *paramTy = methodSigFn->getFunctionType()->getParamType(
            methodArgOffset + argIndex);
        argValue = tryBuildByValueClassArg(arg, paramTy);
      } else if (interfaceParamTypes &&
                 argIndex < interfaceParamTypes->size()) {
        if (auto paramType = (*interfaceParamTypes)[argIndex]) {
          llvm::Type *paramTy = lowerSemanticType(paramType);
          argValue = tryBuildByValueClassArg(arg, paramTy);
        }
      }
      if (!argValue) {
        argValue = generateExpression(std::move(arg));
      }
      if (!argValue) {
        error("Failed to generate method argument");
        return nullptr;
      }
      args.push_back(argValue);
    }

    // 接口方法派发：接口指针直接指向实现类对象，按固定接口槽位调用。
    if (member->virtualDispatch && interfaceNames_.count(className) > 0) {
      auto methodIt = interfaceMethodSlots_.find(member->member);
      if (methodIt != interfaceMethodSlots_.end()) {
        llvm::Type *ptrType = llvm::PointerType::get(context(), 0);
        llvm::Value *vptr = nullptr;
        if (member->interfaceValueDispatch) {
          llvm::StructType *fatType =
              typeLowering_.findInterfaceFatType(className);
          if (!fatType) {
            error("Interface fat type not found: " + className);
            return nullptr;
          }
          llvm::Value *dataField =
              builder()->CreateStructGEP(fatType, thisPtr, 0, "iface.data.ptr");
          llvm::Value *tableField =
              builder()->CreateStructGEP(fatType, thisPtr, 1, "iface.table.ptr");
          llvm::Value *data =
              builder()->CreateLoad(ptrType, dataField, "iface.data");
          vptr = builder()->CreateLoad(ptrType, tableField, "iface.vptr");
          args[0] = data;
        } else {
          vptr = builder()->CreateLoad(ptrType, thisPtr, "iface.vptr");
        }
        llvm::Value *slotPtr = builder()->CreateGEP(
            ptrType, vptr,
            llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()),
                                   interfaceBaseSlot_ + methodIt->second),
            "iface.slot.ptr");
        llvm::Value *fnPtr =
            builder()->CreateLoad(ptrType, slotPtr, "iface.fn");

        llvm::Type *returnType = llvm::Type::getVoidTy(context());
        bool interfaceSret = false;
        if (semanticModel_) {
          auto exprType = getExpressionSemanticType(callExpr.get());
          if (exprType) {
            interfaceSret = exprType->isClass();
            if (llvm::Type *lowered = lowerSemanticType(exprType)) {
              returnType = lowered;
            }
          }
        }
        std::vector<llvm::Type *> paramTypes;
        if (interfaceSret) {
          paramTypes.push_back(llvm::PointerType::getUnqual(context()));
        }
        for (auto *arg : args) {
          paramTypes.push_back(arg->getType());
        }
        auto *fnType = llvm::FunctionType::get(
            interfaceSret ? llvm::Type::getVoidTy(context()) : returnType,
            paramTypes, false);
        if (interfaceSret) {
          llvm::Value *slot = nullptr;
          auto pendingIt = pendingSretDestinations_.find(callExpr.get());
          if (pendingIt != pendingSretDestinations_.end()) {
            slot = pendingIt->second;
            pendingSretDestinations_.erase(pendingIt);
          } else {
            slot = createEntryAlloca(returnType, "iface.sret");
          }
          std::vector<llvm::Value *> sretArgs;
          sretArgs.push_back(slot);
          sretArgs.insert(sretArgs.end(), args.begin(), args.end());
          builder()->CreateCall(fnType, fnPtr, sretArgs);
          return builder()->CreateLoad(returnType, slot, "iface.sret.value");
        }
        if (returnType->isVoidTy()) {
          return builder()->CreateCall(fnType, fnPtr, args);
        }
        return builder()->CreateCall(fnType, fnPtr, args, "iface.call");
      }
    }

    // 虚方法派发：对象首字段是 vptr，按静态类槽位取实际函数。
    if (member->virtualDispatch) {
      auto slotsIt = virtualSlots_.find(className);
      auto structIt = structTypes_.find(className);
      if (slotsIt != virtualSlots_.end() && structIt != structTypes_.end()) {
        auto slotIt = slotsIt->second.find(member->member);
        if (slotIt != slotsIt->second.end()) {
          llvm::Type *ptrType = llvm::PointerType::get(context(), 0);
          llvm::Value *vptrField = builder()->CreateStructGEP(
              structIt->second, thisPtr, 0, "vptr.field");
          llvm::Value *vptr =
              builder()->CreateLoad(ptrType, vptrField, "vptr");
          llvm::Value *slotPtr = builder()->CreateGEP(
              ptrType, vptr,
              llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()),
                                     slotIt->second),
              "vslot.ptr");
          llvm::Value *fnPtr =
              builder()->CreateLoad(ptrType, slotPtr, "vfn");

          llvm::Function *signature = nullptr;
          auto sigIt = functions_.find(className + "_" + member->member);
          if (sigIt != functions_.end()) {
            signature = sigIt->second;
          } else {
            auto funcsIt = vtableFunctions_.find(className);
            if (funcsIt != vtableFunctions_.end() &&
                slotIt->second < funcsIt->second.size()) {
              auto fnIt = functions_.find(funcsIt->second[slotIt->second]);
              if (fnIt != functions_.end()) {
                signature = fnIt->second;
              }
            }
          }
          if (signature) {
            std::string signatureName = signature->getName().str();
            auto sretTypeIt = sretReturnTypes_.find(signatureName);
            if (sretFunctions_.count(signatureName) > 0 &&
                sretTypeIt != sretReturnTypes_.end()) {
              llvm::Value *slot = nullptr;
              auto pendingIt =
                  pendingSretDestinations_.find(callExpr.get());
              if (pendingIt != pendingSretDestinations_.end()) {
                slot = pendingIt->second;
                pendingSretDestinations_.erase(pendingIt);
              } else {
                slot = createEntryAlloca(sretTypeIt->second, "vcall.sret");
              }
              std::vector<llvm::Value *> sretArgs;
              sretArgs.push_back(slot);
              sretArgs.insert(sretArgs.end(), args.begin(), args.end());
              builder()->CreateCall(signature->getFunctionType(), fnPtr,
                                    sretArgs);
              return builder()->CreateLoad(sretTypeIt->second, slot,
                                           "vcall.sret.value");
            }
            if (signature->getReturnType()->isVoidTy()) {
              return builder()->CreateCall(signature->getFunctionType(), fnPtr,
                                           args);
            }
            return builder()->CreateCall(signature->getFunctionType(), fnPtr,
                                         args, "vcall");
          }
        }
      }
    }

    std::string methodName = className + "_" + member->member;
    auto it = functions_.find(methodName);
    // 继承方法：在基类中查找 Class_method。
    std::string ownerClass = className;
    while (it == functions_.end()) {
      auto baseIt = classBaseNames_.find(ownerClass);
      if (baseIt == classBaseNames_.end() || baseIt->second.empty()) {
        break;
      }
      ownerClass = baseIt->second;
      it = functions_.find(ownerClass + "_" + member->member);
    }
    if (it != functions_.end()) {
      if (sretFunctions_.count(it->first) > 0) {
        auto sretArgs = coerceCallArguments(it->second, args, 1);
        return emitSretCall(it->second, it->first, sretArgs);
      }
      auto coercedArgs = coerceCallArguments(it->second, args);
      if (it->second->getReturnType()->isVoidTy()) {
        return builder()->CreateCall(it->second, coercedArgs);
      }
      return builder()->CreateCall(it->second, coercedArgs, "mcall");
    }

    // 扩展方法/普通函数回退：把对象作为第一个参数
    it = functions_.find(member->member);
    if (it != functions_.end()) {
      if (sretFunctions_.count(it->first) > 0) {
        auto sretArgs = coerceCallArguments(it->second, args);
        return emitSretCall(it->second, it->first, sretArgs);
      }
      auto coercedArgs = coerceCallArguments(it->second, args);
      if (it->second->getReturnType()->isVoidTy()) {
        return builder()->CreateCall(it->second, coercedArgs);
      }
      return builder()->CreateCall(it->second, coercedArgs, "mcall");
    }

    // 方法可能尚未生成函数体：按语义类型创建前向声明。
    if (semanticModel_) {
      auto exprType = getExpressionSemanticType(callExpr.get());
      if (exprType) {
        llvm::Type *returnType = lowerSemanticType(exprType);
        if (returnType) {
          std::vector<llvm::Type *> paramTypes;
          for (auto *arg : args) {
            paramTypes.push_back(arg->getType());
          }
          auto *fnType = llvm::FunctionType::get(returnType, paramTypes, false);
          llvm::FunctionCallee callee =
              module()->getOrInsertFunction(methodName, fnType);
          if (returnType->isVoidTy()) {
            return builder()->CreateCall(callee, args);
          }
          return builder()->CreateCall(callee, args, "mcall");
        }
      }
    }

    error("Unknown method: " + methodName);
    return nullptr;
  }

  // 生成参数。数组标识符保留 alloca，以便按形参类型决定是按值加载
  // 还是构造切片视图，避免切片参数悄悄指向临时副本。
  // 按值传递 class 形参时，若类定义拷贝/移动构造，则在调用方构造参数副本，
  // 再按 ABI 传入结构体值；参数析构由被调函数负责。
  llvm::Function *targetFn = nullptr;
  size_t targetArgOffset = 0;
  if (!callExpr->resolvedMangledName.empty()) {
    auto targetIt = functions_.find(callExpr->resolvedMangledName);
    if (targetIt != functions_.end()) {
      targetFn = targetIt->second;
      targetArgOffset =
          sretFunctions_.count(callExpr->resolvedMangledName) > 0 ? 1 : 0;
    }
  }
  std::vector<llvm::Value *> args;
  for (auto &arg : callExpr->args) {
    if (targetFn && targetFn->getFunctionType() &&
        targetArgOffset + args.size() <
            targetFn->getFunctionType()->getNumParams()) {
      llvm::Type *paramTy = targetFn->getFunctionType()->getParamType(
          targetArgOffset + args.size());
      if (llvm::Value *copyVal = tryBuildByValueClassArg(arg, paramTy)) {
        args.push_back(copyVal);
        continue;
      }
    }
    if (auto *ident = dynamic_cast<ast::Identifier *>(arg.get())) {
      auto valueIt = namedValues_.find(ident->name);
      if (valueIt != namedValues_.end()) {
        auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(valueIt->second);
        if (alloca && alloca->getAllocatedType()->isArrayTy()) {
          args.push_back(alloca);
          continue;
        }
      }
    }
    args.push_back(generateExpression(std::move(arg)));
  }

  // 间接函数指针调用：callee 是变量中保存的函数指针。
  if (callExpr->indirectFunctionPointerCall) {
    std::shared_ptr<types::Type> calleeType;
    if (semanticModel_) {
      calleeType = getExpressionSemanticType(callExpr->callee.get());
    }
    for (int depth = 0; calleeType && depth < 4; ++depth) {
      if (std::dynamic_pointer_cast<types::FunctionType>(calleeType)) {
        break;
      }
      if (auto ro = std::dynamic_pointer_cast<types::ReadonlyType>(calleeType)) {
        calleeType = ro->getBaseType();
      } else if (auto ref =
                     std::dynamic_pointer_cast<types::ReferenceType>(calleeType)) {
        calleeType = ref->getBaseType();
      } else if (auto ptr =
                     std::dynamic_pointer_cast<types::PointerType>(calleeType)) {
        calleeType = ptr->getPointeeType();
      } else {
        calleeType = nullptr;
      }
    }
    auto fnType =
        std::dynamic_pointer_cast<types::FunctionType>(calleeType);
    if (!fnType) {
      error("Missing function type for indirect function pointer call",
            callExpr.get());
      return nullptr;
    }
    llvm::Type *returnType = lowerSemanticType(fnType->getReturnType());
    if (!returnType) {
      error("Unsupported indirect call return type: " +
                fnType->getReturnType()->toString(),
            callExpr.get());
      return nullptr;
    }
    std::vector<llvm::Type *> paramTypes;
    for (const auto &paramType : fnType->getParameterTypes()) {
      llvm::Type *lowered = lowerSemanticType(paramType);
      if (!lowered) {
        error("Unsupported indirect call parameter type: " +
                  paramType->toString(),
              callExpr.get());
        return nullptr;
      }
      paramTypes.push_back(lowered);
    }
    if (args.size() != paramTypes.size()) {
      error("Indirect function pointer call argument count mismatch",
            callExpr.get());
      return nullptr;
    }
    auto *closureTy = typeLowering_.getOrCreateClosureType();
    llvm::Value *calleeValue =
        generateExpression(std::move(callExpr->callee));
    if (!calleeValue) {
      error("Failed to generate function pointer callee", callExpr.get());
      return nullptr;
    }
    if (calleeValue->getType() != closureTy) {
      error("Function pointer callee is not a closure value", callExpr.get());
      return nullptr;
    }
    llvm::Value *fnPtr = builder()->CreateExtractValue(
        calleeValue, 0, "closure.fn");
    llvm::Value *envPtr = builder()->CreateExtractValue(
        calleeValue, 1, "closure.env");
    for (size_t i = 0; i < args.size(); ++i) {
      if (args[i]->getType() == paramTypes[i]) {
        continue;
      }
      bool argScalar = args[i]->getType()->isIntegerTy() ||
                       args[i]->getType()->isFloatingPointTy();
      bool paramScalar = paramTypes[i]->isIntegerTy() ||
                         paramTypes[i]->isFloatingPointTy();
      if (argScalar && paramScalar) {
        args[i] = coerceScalarNumericType(args[i], paramTypes[i], *builder(),
                                          "fptr.arg.cast");
      }
    }
    // 所有间接调用目标（lambda 与 ^named 的 thunk）统一带隐藏 env 首参。
    std::vector<llvm::Type *> callParamTypes;
    callParamTypes.push_back(llvm::PointerType::getUnqual(context()));
    callParamTypes.insert(callParamTypes.end(), paramTypes.begin(),
                          paramTypes.end());
    std::vector<llvm::Value *> callArgs;
    callArgs.push_back(envPtr);
    callArgs.insert(callArgs.end(), args.begin(), args.end());
    auto *llvmFnType =
        llvm::FunctionType::get(returnType, callParamTypes, false);
    if (returnType->isVoidTy()) {
      return builder()->CreateCall(llvmFnType, fnPtr, callArgs);
    }
    return builder()->CreateCall(llvmFnType, fnPtr, callArgs, "fptr.call");
  }

  // 结构体值构造：Point(...) / Point<int>(...)
  if (!funcName.empty()) {
    auto structIt = structTypes_.find(funcName);
    if (structIt != structTypes_.end()) {
      auto ctorIt = functions_.find(funcName + "_" + funcName);
      if (ctorIt != functions_.end()) {
        llvm::StructType *structTy = structIt->second;
        llvm::AllocaInst *tmp =
            builder()->CreateAlloca(structTy, nullptr, funcName + ".tmp");
        std::vector<llvm::Value *> ctorArgs;
        ctorArgs.push_back(tmp);
        ctorArgs.insert(ctorArgs.end(), args.begin(), args.end());
        builder()->CreateCall(ctorIt->second, ctorArgs);
        return builder()->CreateLoad(structTy, tmp, funcName + ".value");
      }
      // 无显式构造函数的 POD struct：按字段顺序构造结构体值。
      if (structValueTypes_.count(funcName) &&
          args.size() == structIt->second->getNumElements()) {
        llvm::StructType *structTy = structIt->second;
        llvm::Value *value = llvm::UndefValue::get(structTy);
        for (size_t i = 0; i < args.size(); ++i) {
          llvm::Value *fieldValue = args[i];
          llvm::Type *fieldType = structTy->getElementType(i);
          if (fieldValue->getType() != fieldType) {
            fieldValue = coerceScalarNumericType(fieldValue, fieldType,
                                                 *builder(),
                                                 "struct.field.cast");
          }
          if (fieldValue->getType() != fieldType) {
            if (fieldType->isFloatingPointTy() &&
                fieldValue->getType()->isIntegerTy()) {
              fieldValue = builder()->CreateSIToFP(fieldValue, fieldType,
                                                   "struct.field.cast");
            } else if (fieldType->isIntegerTy() &&
                       fieldValue->getType()->isFloatingPointTy()) {
              fieldValue = builder()->CreateFPToSI(fieldValue, fieldType,
                                                   "struct.field.cast");
            } else if (fieldType->isIntegerTy() &&
                       fieldValue->getType()->isIntegerTy()) {
              fieldValue = builder()->CreateIntCast(fieldValue, fieldType,
                                                    true, "struct.field.cast");
            } else if (fieldValue->getType()->isPointerTy() &&
                       isSliceStructType(fieldType)) {
              llvm::Type *elementTy = getSliceElementType(
                  llvm::cast<llvm::StructType>(fieldType));
              if (elementTy && elementTy->isIntegerTy(8)) {
                llvm::FunctionCallee strlenFn = module()->getOrInsertFunction(
                    "strlen",
                    llvm::FunctionType::get(
                        llvm::Type::getInt64Ty(context()),
                        {llvm::PointerType::getUnqual(context())}, false));
                llvm::Value *len = builder()->CreateCall(
                    strlenFn, {fieldValue}, "struct.field.strlen");
                llvm::Value *sliceValue = builder()->CreateInsertValue(
                    llvm::UndefValue::get(fieldType), fieldValue, 0);
                fieldValue = builder()->CreateInsertValue(sliceValue, len, 1);
              }
            }
          }
          value = builder()->CreateInsertValue(value, fieldValue, i,
                                               "struct.field");
        }
        return value;
      }
    }
  }

  // 优先使用语义分析器预计算的重载解析结果（精确类型 mangled name）
  if (!callExpr->resolvedMangledName.empty()) {
    auto it = functions_.find(callExpr->resolvedMangledName);
    if (it != functions_.end()) {
      bool isSret = sretFunctions_.count(callExpr->resolvedMangledName) > 0;
      auto callArgs = coerceCallArguments(it->second, args, isSret ? 1 : 0);
      if (isSret) {
        auto *value = emitSretCall(it->second,
                                   callExpr->resolvedMangledName, callArgs);
        registerOutDestructors(it->second, outArgNames);
        return value;
      }
      auto *call = builder()->CreateCall(it->second, callArgs);
      registerOutDestructors(it->second, outArgNames);
      return call;
    }
    if (auto *externFunc = module()->getFunction(callExpr->resolvedMangledName)) {
      auto callArgs = coerceCallArguments(externFunc, args);
      auto *call = builder()->CreateCall(externFunc, callArgs);
      registerOutDestructors(externFunc, outArgNames);
      return call;
    }
    if (semanticModel_) {
      error("Resolved function not found: " + callExpr->resolvedMangledName,
            callExpr.get());
      return nullptr;
    }
  }

  if (semanticModel_) {
    error("Unresolved function call (missing resolvedMangledName): " + funcName,
          callExpr.get());
    return nullptr;
  }

  // 迁移兼容：仅在未接入 SemanticModel 的手动旧路径按简单名查找；
  // 不再按 LLVM 实参类型拼 mangled name（ADR 008：调用目标只由 semantic 决定）。
  auto it = functions_.find(funcName);
  if (it != functions_.end()) {
    bool isSret = sretFunctions_.count(funcName) > 0;
    auto callArgs = coerceCallArguments(it->second, args, isSret ? 1 : 0);
    if (isSret) {
      auto *value = emitSretCall(it->second, funcName, callArgs);
      registerOutDestructors(it->second, outArgNames);
      return value;
    }
    auto *call = builder()->CreateCall(it->second, callArgs);
    registerOutDestructors(it->second, outArgNames);
    return call;
  }

  // 最后尝试使用 LLVM module 中的函数（extern 声明）
  llvm::Function *func = module()->getFunction(funcName);
  if (func) {
    auto callArgs = coerceCallArguments(func, args);
    auto *call = builder()->CreateCall(func, callArgs);
    registerOutDestructors(func, outArgNames);
    return call;
  }

  error("Unknown function: " + funcName);
  return nullptr;
}

// 生成字符串插值 Handler 协议调用：
// operator "$"(literal_len, hole_count) -> Handler；
// 逐个调用 append_literal / append_value，最后 result() 返回目标类型。
llvm::Value *LLVMCodeGenerator::generateHandlerInterpolationExpr(
    ast::CallExpr *callExpr) {
  if (!callExpr) {
    return nullptr;
  }
  llvm::LLVMContext &ctx = context();
  auto *i64Ty = llvm::Type::getInt64Ty(ctx);

  const std::string &handlerName = callExpr->interpolationHandlerType;
  const std::string &resultName = callExpr->interpolationResultType;
  const std::string &factoryName = callExpr->interpolationFactorySymbol;
  auto handlerIt = structTypes_.find(handlerName);
  if (handlerIt == structTypes_.end() || !handlerIt->second) {
    error("Cannot generate interpolation: unknown handler type '" +
          handlerName + "'");
    return nullptr;
  }
  llvm::StructType *handlerTy = handlerIt->second;
  llvm::Function *factoryFn = module()->getFunction(factoryName);
  if (!factoryFn) {
    error("Cannot generate interpolation: missing factory '" + factoryName +
          "'");
    return nullptr;
  }

  int64_t literalLen = 0;
  int64_t holeCount = 0;
  for (const auto &arg : callExpr->args) {
    if (auto *lit = dynamic_cast<ast::Literal *>(arg.get());
        lit && lit->interpolationChunk) {
      std::string text = lit->value;
      if (text.size() >= 2 && text.front() == '"' && text.back() == '"') {
        text = text.substr(1, text.size() - 2);
      }
      for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size()) {
          ++i;
        }
        ++literalLen;
      }
    } else {
      ++holeCount;
    }
  }

  llvm::AllocaInst *handlerSlot =
      createEntryAlloca(handlerTy, "interp.handler");
  llvm::FunctionType *factoryFTy = factoryFn->getFunctionType();
  std::vector<llvm::Value *> factoryArgs;
  size_t factoryParamOffset = 0;
  bool factoryHasSret = sretReturnTypes_.count(factoryName) != 0;
  if (factoryHasSret) {
    factoryArgs.push_back(handlerSlot);
    factoryParamOffset = 1;
  }
  auto makeFactoryInt = [&](size_t argIndex,
                            int64_t value) -> llvm::Constant * {
    if (argIndex >= factoryFTy->getNumParams()) {
      return llvm::ConstantInt::get(i64Ty, value);
    }
    llvm::Type *paramTy = factoryFTy->getParamType(argIndex);
    if (paramTy->isIntegerTy()) {
      return llvm::ConstantInt::get(paramTy, value);
    }
    return llvm::ConstantInt::get(i64Ty, value);
  };
  factoryArgs.push_back(makeFactoryInt(factoryParamOffset, literalLen));
  factoryArgs.push_back(makeFactoryInt(factoryParamOffset + 1, holeCount));

  if (factoryHasSret) {
    builder()->CreateCall(factoryFn, factoryArgs);
  } else {
    llvm::Value *handlerValue =
        builder()->CreateCall(factoryFn, factoryArgs, "interp.handler.val");
    builder()->CreateStore(handlerValue, handlerSlot);
  }

  const std::string appendLiteralName = handlerName + "_append_literal";
  llvm::Function *appendLiteralFn = module()->getFunction(appendLiteralName);
  if (!appendLiteralFn) {
    error("Cannot generate interpolation: handler '" + handlerName +
          "' is missing append_literal");
    return nullptr;
  }

  auto makeCstrLen = [&](llvm::Value *ptr) -> llvm::Value * {
    auto strlenCallee = module()->getOrInsertFunction(
        "strlen", llvm::FunctionType::get(i64Ty, {ptr->getType()}, false));
    llvm::Function *strlenFn = nullptr;
    if (auto *fn = llvm::dyn_cast<llvm::Function>(strlenCallee.getCallee())) {
      strlenFn = fn;
    } else {
      return llvm::ConstantInt::get(i64Ty, 0);
    }
    return builder()->CreateCall(strlenFn, {ptr}, "interp.strlen");
  };

  auto coerceHandlerArg = [&](llvm::Value *value,
                              llvm::Type *expected) -> llvm::Value * {
    if (!value || !expected) {
      return value;
    }
    if (value->getType() == expected) {
      return value;
    }
    llvm::Value *unwrapped = value;
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(unwrapped)) {
      if (!expected->isPointerTy()) {
        unwrapped = builder()->CreateLoad(alloca->getAllocatedType(), alloca,
                                          "interp.arg.load");
      }
    }
    if (unwrapped->getType() == expected) {
      return unwrapped;
    }
    if (expected->isStructTy() && expected->getStructNumElements() == 2) {
      llvm::Value *ptr = nullptr;
      llvm::Value *len = nullptr;
      if (unwrapped->getType()->isStructTy() &&
          unwrapped->getType()->getStructNumElements() == 2) {
        ptr = builder()->CreateExtractValue(unwrapped, {0}, "interp.view.ptr");
        len = builder()->CreateExtractValue(unwrapped, {1}, "interp.view.len");
      } else if (unwrapped->getType()->isPointerTy()) {
        ptr = unwrapped;
        len = makeCstrLen(ptr);
      }
      if (ptr && len) {
        if (!len->getType()->isIntegerTy(64)) {
          len = builder()->CreateIntCast(len, i64Ty, false);
        }
        llvm::Type *expectedPtrTy = expected->getStructElementType(0);
        if (ptr->getType() != expectedPtrTy) {
          ptr = builder()->CreateBitCast(ptr, expectedPtrTy);
        }
        llvm::Type *expectedLenTy = expected->getStructElementType(1);
        if (len->getType() != expectedLenTy && expectedLenTy->isIntegerTy()) {
          len = builder()->CreateIntCast(len, expectedLenTy, false);
        }
        llvm::Value *view = llvm::UndefValue::get(expected);
        view = builder()->CreateInsertValue(view, ptr, {0});
        view = builder()->CreateInsertValue(view, len, {1});
        return view;
      }
    }
    if (unwrapped->getType()->isIntegerTy() && expected->isIntegerTy()) {
      return builder()->CreateIntCast(unwrapped, expected, false);
    }
    return unwrapped;
  };

  auto methodArgType = [&](llvm::Function *fn, size_t argSlot) -> llvm::Type * {
    llvm::FunctionType *fty = fn->getFunctionType();
    bool hasSret = sretReturnTypes_.count(fn->getName().str()) != 0;
    size_t index = (hasSret ? 1 : 0) + 1 + argSlot;
    if (index >= fty->getNumParams()) {
      return nullptr;
    }
    return fty->getParamType(index);
  };

  for (size_t argIndex = 0; argIndex < callExpr->args.size();
       ++argIndex) {
    auto &arg = callExpr->args[argIndex];
    auto *lit = dynamic_cast<ast::Literal *>(arg.get());
    bool isChunk = lit && lit->interpolationChunk;
    std::string appendMethod = isChunk ? "append_literal" : "append_value";
    if (!isChunk &&
        argIndex < callExpr->interpolationAppendMethods.size() &&
        !callExpr->interpolationAppendMethods[argIndex].empty()) {
      appendMethod = callExpr->interpolationAppendMethods[argIndex];
    }
    llvm::Function *methodFn = isChunk
                                   ? appendLiteralFn
                                   : module()->getFunction(handlerName + "_" +
                                                           appendMethod);
    if (!methodFn) {
      error("Cannot generate interpolation: handler '" + handlerName +
            "' is missing method '" + appendMethod + "'");
      return nullptr;
    }
    llvm::Value *argVal = generateExpression(std::move(arg));
    if (!argVal) {
      error("Failed to generate interpolation handler argument");
      return nullptr;
    }
    llvm::Value *coerced =
        coerceHandlerArg(argVal, methodArgType(methodFn, 0));
    std::vector<llvm::Value *> callArgs;
    llvm::FunctionType *methodFTy = methodFn->getFunctionType();
    bool methodHasSret =
        sretReturnTypes_.count(methodFn->getName().str()) != 0;
    if (methodHasSret) {
      callArgs.push_back(
          createEntryAlloca(methodFTy->getParamType(0), "interp.ret.ignore"));
    }
    callArgs.push_back(handlerSlot);
    callArgs.push_back(coerced);
    builder()->CreateCall(methodFn, callArgs);
  }

  const std::string resultNameSymbol = handlerName + "_result";
  llvm::Function *resultFn = module()->getFunction(resultNameSymbol);
  if (!resultFn) {
    error("Cannot generate interpolation: handler '" + handlerName +
          "' is missing result()");
    return nullptr;
  }
  llvm::FunctionType *resultFTy = resultFn->getFunctionType();
  auto sretIt = sretReturnTypes_.find(resultNameSymbol);
  if (sretIt != sretReturnTypes_.end()) {
    llvm::Type *returnTy = sretIt->second;
    if (structTypes_.count(resultName)) {
      returnTy = structTypes_[resultName] ? structTypes_[resultName] : returnTy;
    } else if (returnTy->isPointerTy()) {
      returnTy = structTypes_[resultName];
    }
    llvm::AllocaInst *resultSlot =
        createEntryAlloca(returnTy, "interp.result");
    builder()->CreateCall(resultFn, {resultSlot, handlerSlot});
    return builder()->CreateLoad(returnTy, resultSlot, "interp.result.val");
  }
  std::vector<llvm::Value *> resultArgs = {handlerSlot};
  llvm::Value *resultVal =
      builder()->CreateCall(resultFn, resultArgs, "interp.result.val");
  return resultVal;
}

// 生成成员表达式
llvm::Value *LLVMCodeGenerator::generateInterpolationExpr(
    ast::CallExpr *callExpr) {
  if (callExpr && !callExpr->interpolationFactorySymbol.empty()) {
    return generateHandlerInterpolationExpr(callExpr);
  }
  llvm::LLVMContext &ctx = context();
  auto *i8Ty = llvm::Type::getInt8Ty(ctx);
  auto *i64Ty = llvm::Type::getInt64Ty(ctx);
  auto *i32Ty = llvm::Type::getInt32Ty(ctx);
  constexpr int64_t kInterpCapacity = 1024;
  auto *bufArrayTy = llvm::ArrayType::get(i8Ty, kInterpCapacity);
  llvm::AllocaInst *bufAlloca =
      createEntryAlloca(bufArrayTy, "interp.buf");
  auto *zero32 = llvm::ConstantInt::get(i32Ty, 0);
  llvm::Value *buf = builder()->CreateInBoundsGEP(
      bufArrayTy, bufAlloca, {zero32, zero32}, "interp.buf.ptr");
  llvm::Value *capVal = llvm::ConstantInt::get(i64Ty, kInterpCapacity);
  llvm::Value *pos = llvm::ConstantInt::get(i64Ty, 0);

  auto *appendBytesFn =
      getOrCreateInterpAppendBytesFn(*module(), ctx);
  auto *appendCstrFn = getOrCreateInterpAppendCstrFn(*module(), ctx);

  auto makeGlobalCstr = [&](const std::string &text) -> llvm::Value * {
    llvm::Constant *constant =
        llvm::ConstantDataArray::getString(ctx, text, true);
    auto *global = new llvm::GlobalVariable(
        *module(), constant->getType(), true,
        llvm::GlobalValue::PrivateLinkage, constant, ".interp.lit");
    llvm::Value *indices[] = {zero32, zero32};
    return builder()->CreateInBoundsGEP(
        constant->getType(), global,
        llvm::ArrayRef<llvm::Value *>(indices, 2));
  };

  for (auto &arg : callExpr->args) {
    auto semanticType = getExpressionSemanticType(arg.get());
    auto baseType =
        semanticType ? types::unwrapReadonly(semanticType) : nullptr;
    if (!baseType) {
      error("Missing semantic type in string interpolation argument",
            arg.get());
      return nullptr;
    }
    llvm::Value *argVal = generateExpression(std::move(arg));
    if (!argVal) {
      error("Failed to generate string interpolation argument");
      return nullptr;
    }

    if (std::dynamic_pointer_cast<types::LiteralViewType>(baseType)) {
      llvm::Value *viewValue = argVal;
      if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(viewValue);
          alloca && alloca->getAllocatedType()->isStructTy() &&
          alloca->getAllocatedType()->getStructNumElements() == 2) {
        viewValue =
            builder()->CreateLoad(alloca->getAllocatedType(), alloca,
                                  "interp.view.load");
      }
      if (viewValue->getType()->isStructTy() &&
          viewValue->getType()->getStructNumElements() == 2) {
        llvm::Value *ptrVal =
            builder()->CreateExtractValue(viewValue, {0}, "interp.view.ptr");
        llvm::Value *lenVal =
            builder()->CreateExtractValue(viewValue, {1}, "interp.view.len");
        if (!lenVal->getType()->isIntegerTy(64)) {
          lenVal = builder()->CreateIntCast(lenVal, i64Ty, false,
                                            "interp.view.len64");
        }
        pos = builder()->CreateCall(
            appendBytesFn, {buf, capVal, pos, ptrVal, lenVal},
            "interp.view.pos");
        continue;
      }
      if (!viewValue->getType()->isPointerTy()) {
        error("String literal interpolation argument is not a pointer");
        return nullptr;
      }
      pos = builder()->CreateCall(appendCstrFn,
                                  {buf, capVal, pos, viewValue}, "interp.pos");
      continue;
    }

    if (auto *cls = dynamic_cast<types::ClassType *>(baseType.get());
        cls && cls->getName() == "string") {
      llvm::Value *strValue = argVal;
      if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(strValue);
          alloca && alloca->getAllocatedType()->isStructTy() &&
          alloca->getAllocatedType()->getStructNumElements() == 2) {
        strValue = builder()->CreateLoad(alloca->getAllocatedType(), alloca,
                                         "interp.str.load");
      }
      if (strValue->getType()->isStructTy() &&
          strValue->getType()->getStructNumElements() == 2) {
        llvm::Value *ptrVal =
            builder()->CreateExtractValue(strValue, {0}, "interp.str.ptr");
        llvm::Value *lenVal =
            builder()->CreateExtractValue(strValue, {1}, "interp.str.len");
        if (!lenVal->getType()->isIntegerTy(64)) {
          lenVal = builder()->CreateIntCast(lenVal, i64Ty, false,
                                            "interp.str.len64");
        }
        pos = builder()->CreateCall(
            appendBytesFn, {buf, capVal, pos, ptrVal, lenVal},
            "interp.str.pos");
        continue;
      }
      if (strValue->getType()->isPointerTy()) {
        pos = builder()->CreateCall(appendCstrFn,
                                    {buf, capVal, pos, strValue},
                                    "interp.str.cstr.pos");
        continue;
      }
      error("Unsupported string value representation in interpolation");
      return nullptr;
    }

    if (auto *sliceType =
            dynamic_cast<types::SliceType *>(baseType.get())) {
      auto elem = types::unwrapReadonly(sliceType->getElementType());
      auto *prim = dynamic_cast<types::PrimitiveType *>(elem.get());
      if (!prim || prim->getKind() != types::PrimitiveType::Kind::Byte) {
        error("String interpolation only supports byte slices");
        return nullptr;
      }
      if (argVal->getType()->isStructTy() &&
          argVal->getType()->getStructNumElements() == 2) {
        llvm::Value *ptrVal =
            builder()->CreateExtractValue(argVal, {0}, "interp.slice.ptr");
        llvm::Value *lenVal =
            builder()->CreateExtractValue(argVal, {1}, "interp.slice.len");
        if (!lenVal->getType()->isIntegerTy(64)) {
          lenVal = builder()->CreateIntCast(lenVal, i64Ty, false,
                                            "interp.slice.len64");
        }
        pos = builder()->CreateCall(
            appendBytesFn, {buf, capVal, pos, ptrVal, lenVal},
            "interp.pos");
      } else if (argVal->getType()->isPointerTy()) {
        pos = builder()->CreateCall(appendCstrFn,
                                    {buf, capVal, pos, argVal}, "interp.pos");
      } else {
        error("Unsupported byte slice representation in interpolation");
        return nullptr;
      }
      continue;
    }

    if (dynamic_cast<types::PointerType *>(baseType.get())) {
      if (!argVal->getType()->isPointerTy()) {
        error("Byte pointer interpolation argument is not a pointer");
        return nullptr;
      }
      pos = builder()->CreateCall(appendCstrFn,
                                  {buf, capVal, pos, argVal}, "interp.pos");
      continue;
    }

    auto *prim = dynamic_cast<types::PrimitiveType *>(baseType.get());
    if (!prim) {
      error("Unsupported type in string interpolation: " + baseType->toString());
      return nullptr;
    }
    switch (prim->getKind()) {
    case types::PrimitiveType::Kind::Bool: {
      llvm::Value *boolVal = argVal;
      if (!boolVal->getType()->isIntegerTy(1)) {
        boolVal = builder()->CreateICmpNE(
            boolVal, llvm::ConstantInt::get(boolVal->getType(), 0),
            "interp.bool");
      }
      llvm::Value *truePtr = makeGlobalCstr("true");
      llvm::Value *falsePtr = makeGlobalCstr("false");
      llvm::Value *selPtr =
          builder()->CreateSelect(boolVal, truePtr, falsePtr, "interp.bool.ptr");
      llvm::Value *selLen = builder()->CreateSelect(
          boolVal, llvm::ConstantInt::get(i64Ty, 4),
          llvm::ConstantInt::get(i64Ty, 5), "interp.bool.len");
      pos = builder()->CreateCall(
          appendBytesFn, {buf, capVal, pos, selPtr, selLen}, "interp.pos");
      break;
    }
    case types::PrimitiveType::Kind::Char: {
      llvm::Value *charVal = argVal;
      if (!charVal->getType()->isIntegerTy(8)) {
        charVal = builder()->CreateIntCast(charVal, i8Ty, false,
                                           "interp.char");
      }
      llvm::AllocaInst *charSlot =
          createEntryAlloca(i8Ty, "interp.char.slot");
      builder()->CreateStore(charVal, charSlot);
      pos = builder()->CreateCall(
          appendBytesFn,
          {buf, capVal, pos, static_cast<llvm::Value *>(charSlot),
           llvm::ConstantInt::get(i64Ty, 1)},
          "interp.pos");
      break;
    }
    case types::PrimitiveType::Kind::Byte:
    case types::PrimitiveType::Kind::SByte:
    case types::PrimitiveType::Kind::Short:
    case types::PrimitiveType::Kind::UShort:
    case types::PrimitiveType::Kind::Int:
    case types::PrimitiveType::Kind::UInt:
    case types::PrimitiveType::Kind::Long:
    case types::PrimitiveType::Kind::ULong: {
      bool isUnsigned =
          prim->getKind() == types::PrimitiveType::Kind::Byte ||
          prim->getKind() == types::PrimitiveType::Kind::UShort ||
          prim->getKind() == types::PrimitiveType::Kind::UInt ||
          prim->getKind() == types::PrimitiveType::Kind::ULong;
      llvm::Value *intVal = argVal;
      if (!intVal->getType()->isIntegerTy()) {
        error("Integer interpolation argument is not an integer value");
        return nullptr;
      }
      auto *intTy = llvm::cast<llvm::IntegerType>(intVal->getType());
      if (intTy->getBitWidth() < 64) {
        intVal = builder()->CreateIntCast(intVal, i64Ty, !isUnsigned,
                                          "interp.int64");
      } else if (intTy->getBitWidth() > 64) {
        intVal = builder()->CreateTrunc(intVal, i64Ty, "interp.int64");
      }
      auto *appendIntFn =
          getOrCreateInterpAppendIntFn(*module(), ctx, !isUnsigned);
      pos = builder()->CreateCall(
          appendIntFn, {buf, capVal, pos, intVal}, "interp.pos");
      break;
    }
    case types::PrimitiveType::Kind::Float:
    case types::PrimitiveType::Kind::Double:
    case types::PrimitiveType::Kind::Fp16:
    case types::PrimitiveType::Kind::Bf16: {
      llvm::Value *doubleVal = argVal;
      if (!doubleVal->getType()->isFloatingPointTy()) {
        error("Floating-point interpolation argument is not a floating value");
        return nullptr;
      }
      auto *doubleTy = llvm::Type::getDoubleTy(ctx);
      if (doubleVal->getType()->getPrimitiveSizeInBits() < 64) {
        doubleVal = builder()->CreateFPExt(doubleVal, doubleTy, "interp.f64");
      } else if (doubleVal->getType()->getPrimitiveSizeInBits() > 64) {
        doubleVal = builder()->CreateFPTrunc(doubleVal, doubleTy, "interp.f64");
      }
      const bool isDouble =
          prim->getKind() == types::PrimitiveType::Kind::Double;
      llvm::Value *fmtPtr = makeGlobalCstr(isDouble ? "%.15g" : "%.9g");
      auto *tmpTy = llvm::ArrayType::get(i8Ty, 128);
      llvm::AllocaInst *tmpAlloca =
          createEntryAlloca(tmpTy, "interp.f.tmp");
      llvm::Value *tmpPtr = builder()->CreateInBoundsGEP(
          tmpTy, tmpAlloca, {zero32, zero32}, "interp.f.ptr");
      llvm::Type *ptrTy = llvm::PointerType::getUnqual(ctx);
      llvm::FunctionCallee snprintfFn = module()->getOrInsertFunction(
          "snprintf",
          llvm::FunctionType::get(i32Ty, {ptrTy, i64Ty, ptrTy}, true));
      llvm::Value *fmtLen = builder()->CreateCall(
          snprintfFn,
          {tmpPtr, llvm::ConstantInt::get(i64Ty, 128), fmtPtr, doubleVal},
          "interp.f.len");
      llvm::Value *fmtLen64 =
          builder()->CreateIntCast(fmtLen, i64Ty, true, "interp.f.len64");
      llvm::Value *zero64 = llvm::ConstantInt::get(i64Ty, 0);
      llvm::Value *negLen =
          builder()->CreateICmpSLT(fmtLen64, zero64, "interp.f.neg");
      fmtLen64 =
          builder()->CreateSelect(negLen, zero64, fmtLen64, "interp.f.clamp0");
      llvm::Value *tooBig = builder()->CreateICmpSGT(
          fmtLen64, llvm::ConstantInt::get(i64Ty, 127), "interp.f.big");
      fmtLen64 = builder()->CreateSelect(
          tooBig, llvm::ConstantInt::get(i64Ty, 127), fmtLen64,
          "interp.f.clamp");
      pos = builder()->CreateCall(
          appendBytesFn, {buf, capVal, pos, tmpPtr, fmtLen64}, "interp.pos");
      break;
    }
    default:
      error("Unsupported primitive type in string interpolation: " +
            prim->toString());
      return nullptr;
    }
  }

  llvm::Value *nulPtr =
      builder()->CreateGEP(i8Ty, buf, {pos}, "interp.nul.ptr");
  builder()->CreateStore(llvm::ConstantInt::get(i8Ty, 0), nulPtr);

  llvm::StructType *sliceTy = getOrCreateSliceType(i8Ty);
  llvm::Value *slice = llvm::UndefValue::get(sliceTy);
  slice = builder()->CreateInsertValue(slice, buf, {0}, "interp.slice");
  slice = builder()->CreateInsertValue(slice, pos, {1}, "interp.slice");
  return slice;
}

llvm::Value *LLVMCodeGenerator::generateMemberExpr(
    std::unique_ptr<ast::MemberExpr> memberExpr) {
  // 编译期反射元数据访问：@T.size / @T.align / @T.field_count / @T.name / @T.is_*，
  // 以及 @typeof(expr).xxx。直接折叠为常量，不生成 typeinfo 运行时对象。
  if (auto *refl =
          dynamic_cast<ast::ReflectionExpr *>(memberExpr->object.get())) {
    const semantic::TypeMetadata *metadata = nullptr;
    bool isPrimitive = false;
    bool isInteger = false;
    bool isFloat = false;
    bool isPointer = false;
    bool isReference = false;
    bool isNullable = false;
    bool isSlice = false;
    bool isStruct = false;
    bool isClass = false;
    bool isEnum = false;
    std::string typeName;
    llvm::Type *reflectedType = nullptr;
    if (refl->kind == ast::ReflectionExpr::TargetKind::Type) {
      if (auto *named = dynamic_cast<ast::NamedType *>(refl->type.get())) {
        typeName = named->name;
        metadata = semantic::MetadataRegistry::instance().getType(typeName);
        if (metadata) {
          isStruct = metadata->isStruct;
          isClass = metadata->isClass;
          isEnum = metadata->isEnum;
          isPrimitive = metadata->isPrimitive;
        }
      }
      if (auto *prim =
              dynamic_cast<ast::PrimitiveType *>(refl->type.get())) {
        isPrimitive = true;
        typeName = prim->toString();
        switch (prim->kind) {
        case ast::PrimitiveType::Kind::Byte:
        case ast::PrimitiveType::Kind::SByte:
        case ast::PrimitiveType::Kind::Short:
        case ast::PrimitiveType::Kind::UShort:
        case ast::PrimitiveType::Kind::Int:
        case ast::PrimitiveType::Kind::UInt:
        case ast::PrimitiveType::Kind::Long:
        case ast::PrimitiveType::Kind::ULong:
        case ast::PrimitiveType::Kind::Char:
          isInteger = true;
          break;
        case ast::PrimitiveType::Kind::Float:
        case ast::PrimitiveType::Kind::Double:
        case ast::PrimitiveType::Kind::Fp16:
        case ast::PrimitiveType::Kind::Bf16:
          isFloat = true;
          break;
        default:
          break;
        }
      }
      if (refl->type) {
        reflectedType = generateType(refl->type.get());
        if (dynamic_cast<ast::SliceType *>(refl->type.get())) {
          isSlice = true;
        }
      }
    } else if (refl->kind == ast::ReflectionExpr::TargetKind::Typeof &&
               refl->expression && semanticModel_) {
      auto semType = getExpressionSemanticType(refl->expression.get());
      while (semType) {
        if (auto ro = std::dynamic_pointer_cast<types::ReadonlyType>(semType)) {
          semType = ro->getBaseType();
        } else if (auto ref =
                       std::dynamic_pointer_cast<types::ReferenceType>(semType)) {
          semType = ref->getBaseType();
        } else {
          break;
        }
      }
      if (auto cls = std::dynamic_pointer_cast<types::ClassType>(semType)) {
        typeName = cls->getName();
        metadata = semantic::MetadataRegistry::instance().getType(typeName);
        if (metadata) {
          isStruct = metadata->isStruct;
          isClass = metadata->isClass;
          isEnum = metadata->isEnum;
          isPrimitive = metadata->isPrimitive;
        } else {
          isClass = true;
        }
      } else if (auto prim =
                     std::dynamic_pointer_cast<types::PrimitiveType>(semType)) {
        isPrimitive = true;
        typeName = prim->toString();
        switch (prim->getKind()) {
        case types::PrimitiveType::Kind::Byte:
        case types::PrimitiveType::Kind::SByte:
        case types::PrimitiveType::Kind::Short:
        case types::PrimitiveType::Kind::UShort:
        case types::PrimitiveType::Kind::Int:
        case types::PrimitiveType::Kind::UInt:
        case types::PrimitiveType::Kind::Long:
        case types::PrimitiveType::Kind::ULong:
        case types::PrimitiveType::Kind::Char:
          isInteger = true;
          break;
        case types::PrimitiveType::Kind::Float:
        case types::PrimitiveType::Kind::Double:
        case types::PrimitiveType::Kind::Fp16:
        case types::PrimitiveType::Kind::Bf16:
          isFloat = true;
          break;
        default:
          break;
        }
      } else if (semType && semType->isPointer()) {
        isPointer = true;
      } else if (semType && semType->isReference()) {
        isReference = true;
      } else if (semType && semType->isSlice()) {
        isSlice = true;
      }
      if (semType) {
        reflectedType = lowerSemanticType(semType);
      }
    }

    const std::string &member = memberExpr->member;
    if ((metadata || !typeName.empty()) && member == "name") {
      const std::string reflectedName =
          metadata ? metadata->name : typeName;
      return generateLiteral(std::make_unique<ast::Literal>(
          ast::Literal::Type::String, "\"" + reflectedName + "\""));
    }
    if (member == "size" || member == "align" || member == "field_count" ||
        member == "method_count" || member == "is_struct" ||
        member == "is_class" || member == "is_enum" ||
        member == "is_primitive" || member == "is_integer" ||
        member == "is_float" || member == "is_pointer" ||
        member == "is_reference" || member == "is_nullable" ||
        member == "is_slice") {
      size_t byteSize = 0;
      size_t byteAlign = 1;
      if (reflectedType) {
        const auto &dl = module()->getDataLayout();
        byteSize = dl.getTypeAllocSize(reflectedType).getFixedValue();
        byteAlign = dl.getABITypeAlign(reflectedType).value();
      }
      if (member == "size") {
        return llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()),
                                      byteSize);
      }
      if (member == "align") {
        return llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()),
                                      byteAlign);
      }
      if (member == "field_count") {
        return llvm::ConstantInt::get(
            llvm::Type::getInt32Ty(context()),
            metadata ? metadata->fields.size() : 0);
      }
      if (member == "method_count") {
        return llvm::ConstantInt::get(
            llvm::Type::getInt32Ty(context()),
            metadata ? metadata->methods.size() : 0);
      }
      bool flag = false;
      if (member == "is_struct") flag = isStruct;
      else if (member == "is_class") flag = isClass;
      else if (member == "is_enum") flag = isEnum;
      else if (member == "is_primitive") flag = isPrimitive;
      else if (member == "is_integer") flag = isInteger;
      else if (member == "is_float") flag = isFloat;
      else if (member == "is_pointer") flag = isPointer;
      else if (member == "is_reference") flag = isReference;
      else if (member == "is_nullable") flag = isNullable;
      else if (member == "is_slice") flag = isSlice;
      return llvm::ConstantInt::get(llvm::Type::getInt1Ty(context()), flag);
    }
  }

  if (!memberExpr->resolvedGlobalName.empty()) {
    if (auto *global =
            module()->getNamedGlobal(memberExpr->resolvedGlobalName)) {
      return builder()->CreateLoad(global->getValueType(), global,
                                   memberExpr->resolvedGlobalName + ".load");
    }
  }

  // 枚举成员：Color.Green 对应全局常量 Color_Green。
  if (auto *objectIdent =
          dynamic_cast<ast::Identifier *>(memberExpr->object.get())) {
    std::string enumGlobalName =
        objectIdent->name + "_" + memberExpr->member;
    if (auto *global = module()->getNamedGlobal(enumGlobalName)) {
      return builder()->CreateLoad(global->getValueType(), global,
                                   "enum.value");
    }
  }

  llvm::Value *object = nullptr;
  // 裸字段名如果本身是指针（如 out->value 中的 out），先加载字段值，
  // 否则会把字段地址误当成对象指针。
  if (auto *ident = dynamic_cast<ast::Identifier *>(
          memberExpr->object.get())) {
    if (!currentClassName_.empty()) {
      auto classIt = structInfo_.find(currentClassName_);
      auto thisIt = namedValues_.find("self");
      if (classIt != structInfo_.end() && thisIt != namedValues_.end()) {
        auto fieldIt = classIt->second.find(ident->name);
        if (fieldIt != classIt->second.end()) {
          auto *structType = structTypes_[currentClassName_];
          llvm::Type *fieldType =
              structType->getElementType(fieldIt->second);
          if (fieldType->isPointerTy()) {
            llvm::Value *fieldPtr = builder()->CreateStructGEP(
                structType, thisIt->second, fieldIt->second,
                ident->name + ".ptr");
            object = builder()->CreateLoad(fieldType, fieldPtr,
                                           ident->name + ".load");
          }
        }
      }
    }
  }
  if (!object) {
    // 固定数组变量的 `.ptr` 必须基于原始 alloca 取地址；若先走
    // generateExpression 会把整个数组加载到临时副本，导致通过 `.ptr`
    // 写回（例如 snprintf(tmp.ptr, ...)）全部写到副本上。
    // 切片/类字段的 `.ptr` 原本就是普通值或字段指针，不在此处接管。
    const std::string &memberNameForLValue = memberExpr->member;
    if (memberNameForLValue == "ptr") {
      std::function<bool(ast::Expression *)> isSimpleLValue =
          [&](ast::Expression *e) -> bool {
        if (dynamic_cast<ast::Identifier *>(e) ||
            dynamic_cast<ast::SelfExpr *>(e)) {
          return true;
        }
        if (auto *m = dynamic_cast<ast::MemberExpr *>(e)) {
          if (m->tupleFieldAccess) {
            return false;
          }
          return isSimpleLValue(m->object.get());
        }
        return false;
      };
      bool wantArrayLikeLValue = true;
      if (semanticModel_) {
        auto ownerType =
            getExpressionSemanticType(memberExpr->object.get());
        while (ownerType &&
               (ownerType->isReference() || ownerType->isReadonly())) {
          if (ownerType->isReference()) {
            auto ref = std::dynamic_pointer_cast<types::ReferenceType>(
                ownerType);
            ownerType = ref ? ref->getBaseType() : nullptr;
          } else {
            ownerType = ownerType->getBaseType();
          }
        }
        wantArrayLikeLValue = ownerType && ownerType->isArray();
      }
      if (wantArrayLikeLValue && isSimpleLValue(memberExpr->object.get())) {
        object = getExpressionLValue(
            cloneExpression(memberExpr->object.get()));
      }
    }
  }
  if (!object) {
    object = generateExpression(std::move(memberExpr->object));
  }
  if (!object) {
    return nullptr;
  }

  unsigned idx = memberExpr->memberIndex;
  const std::string &memberName = memberExpr->member;
  std::shared_ptr<types::Type> memberSemanticType;
  if (semanticModel_) {
    memberSemanticType = getExpressionSemanticType(memberExpr.get());
  }

  // 从对象表达式的 semantic 类型解析类名，避免依赖 LLVM 值形态猜结构体。
  std::string semanticOwnerName;
  if (semanticModel_) {
    auto ownerType = getExpressionSemanticType(memberExpr->object.get());
    while (ownerType) {
      if (auto ref = std::dynamic_pointer_cast<types::ReferenceType>(ownerType)) {
        ownerType = ref->getBaseType();
      } else if (auto ro =
                     std::dynamic_pointer_cast<types::ReadonlyType>(ownerType)) {
        ownerType = ro->getBaseType();
      } else if (auto ptr =
                     std::dynamic_pointer_cast<types::PointerType>(ownerType)) {
        ownerType = ptr->getPointeeType();
      } else {
        break;
      }
    }
    if (auto classType = std::dynamic_pointer_cast<types::ClassType>(ownerType)) {
      semanticOwnerName = classType->getName();
    }
  }

  // literalview 的 name 属性：RTTI 名称视图（与对象自身值相同）。
  if (memberName == "name" && memberSemanticType &&
      memberSemanticType->isLiteralView()) {
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(object)) {
      if (alloca->getAllocatedType()->isStructTy()) {
        return builder()->CreateLoad(alloca->getAllocatedType(), alloca,
                                     "rtti.name");
      }
    }
    return object;
  }
  bool objectIsKnownStructField = false;
  {
    std::string checkOwner =
        semanticOwnerName.empty() ? currentClassName_ : semanticOwnerName;
    if (!checkOwner.empty() && !memberExpr->tupleFieldAccess) {
      auto fieldIt = structInfo_.find(checkOwner);
      if (fieldIt != structInfo_.end() &&
          fieldIt->second.find(memberName) != fieldIt->second.end()) {
        objectIsKnownStructField = true;
      }
    }
  }

  // string / literalview 在 LLVM 中表示为 {ptr, i64} 视图；ptr/len 直接
  // 提取对应字段，避免落到普通结构体字段路径按错误下标加载。
  if ((memberName == "ptr" || memberName == "len") &&
      !objectIsKnownStructField) {
    llvm::Value *view = object;
    llvm::Type *viewTy = view ? view->getType() : nullptr;
    if (auto *alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(view)) {
      viewTy = alloca->getAllocatedType();
    }
    bool isViewStruct = false;
    if (viewTy && viewTy->isStructTy() && viewTy->getStructNumElements() == 2) {
      llvm::Type *elem0 = viewTy->getStructElementType(0);
      llvm::Type *elem1 = viewTy->getStructElementType(1);
      isViewStruct = elem0->isPointerTy() && elem1->isIntegerTy(64);
    }
    if (isViewStruct) {
      if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(view)) {
        view = builder()->CreateLoad(alloca->getAllocatedType(), alloca,
                                     "view.load");
      }
      if (view && view->getType()->isStructTy() &&
          view->getType()->getStructNumElements() == 2) {
        unsigned index = memberName == "ptr" ? 0 : 1;
        return builder()->CreateExtractValue(
            view, {index}, "view." + memberName);
      }
    }
  }

  bool objectIsLiteralView = false;
  if (semanticModel_) {
    auto ownerTypeForView =
        getExpressionSemanticType(memberExpr->object.get());
    while (ownerTypeForView &&
           (ownerTypeForView->isReference() ||
            ownerTypeForView->isReadonly())) {
      if (ownerTypeForView->isReference()) {
        auto ref = std::dynamic_pointer_cast<types::ReferenceType>(
            ownerTypeForView);
        ownerTypeForView = ref ? ref->getBaseType() : nullptr;
      } else {
        ownerTypeForView = ownerTypeForView->getBaseType();
      }
    }
    objectIsLiteralView =
        ownerTypeForView && ownerTypeForView->isLiteralView();
    if (!objectIsLiteralView && ownerTypeForView &&
        ownerTypeForView->isClass()) {
      if (auto ownerClass =
              std::dynamic_pointer_cast<types::ClassType>(ownerTypeForView)) {
        objectIsLiteralView = ownerClass->getName() == "string";
      }
    }
  }
  if ((memberName == "ptr" || memberName == "len") && objectIsLiteralView) {
    llvm::Value *view = object;
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(view)) {
      if (alloca->getAllocatedType()->isStructTy()) {
        view = builder()->CreateLoad(alloca->getAllocatedType(), alloca,
                                     "literalview.load");
      }
    }
    if (view && view->getType()->isStructTy() &&
        view->getType()->getStructNumElements() == 2) {
      unsigned index = memberName == "ptr" ? 0 : 1;
      return builder()->CreateExtractValue(view, {index}, "literalview." +
                                                              memberName);
    }
    error("Literalview value is not a {ptr, len} struct");
    return nullptr;
  }

  bool objectIsViewValue = objectIsLiteralView;
  if (!objectIsViewValue && object) {
    llvm::Type *llvmViewTy = getLiteralViewType();
    if (object->getType() == llvmViewTy) {
      objectIsViewValue = true;
    } else if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(object)) {
      objectIsViewValue = alloca->getAllocatedType() == llvmViewTy;
    }
  }
  if (objectIsViewValue &&
      (memberName == "field_count" || memberName == "method_count")) {
    return emitRttiCountForView(object, memberName == "field_count");
  }

  // 属性 getter：ClassName_get_prop(this)。
  std::string propertyOwner = memberExpr->structName;
  if (propertyOwner.empty()) {
    propertyOwner = semanticOwnerName;
  }
  if (propertyOwner.empty()) {
    propertyOwner = currentClassName_;
  }
  if (propertyOwner.empty()) {
    llvm::Type *objectType = object->getType();
    if (auto *objectAlloca = llvm::dyn_cast<llvm::AllocaInst>(object)) {
      objectType = objectAlloca->getAllocatedType();
    }
    if (auto *structType = llvm::dyn_cast<llvm::StructType>(objectType)) {
      if (structType->hasName()) {
        propertyOwner = structType->getName().str();
      }
    }
  }
  if (!memberExpr->tupleFieldAccess && !propertyOwner.empty()) {
    auto getterIt = functions_.find(propertyOwner + "_get_" + memberName);
    std::string getterOwner = propertyOwner;
    while (getterIt == functions_.end()) {
      auto baseIt = classBaseNames_.find(getterOwner);
      if (baseIt == classBaseNames_.end() || baseIt->second.empty()) {
        break;
      }
      getterOwner = baseIt->second;
      getterIt = functions_.find(getterOwner + "_get_" + memberName);
    }
    if (getterIt != functions_.end()) {
      llvm::Value *thisPtr = object;
      if (auto *objectAlloca = llvm::dyn_cast<llvm::AllocaInst>(object)) {
        if (objectAlloca->getAllocatedType()->isStructTy()) {
          thisPtr = objectAlloca;
        } else if (objectAlloca->getAllocatedType()->isPointerTy()) {
          thisPtr = builder()->CreateLoad(
              objectAlloca->getAllocatedType(), objectAlloca,
              "pget.this.load");
        }
      } else if (object->getType()->isStructTy()) {
        llvm::AllocaInst *tmp =
            createEntryAlloca(object->getType(), "pget.this");
        builder()->CreateStore(object, tmp);
        thisPtr = tmp;
      }
      return builder()->CreateCall(getterIt->second, {thisPtr}, "pget");
    }
  }

  // 数组/切片的内建属性 len / ptr。注意 `self.len` 在结构体方法里可能是
  // 普通字段，不能只凭 LLVM 值是指针就当成指针内建属性。
  bool allowArrayBuiltinAttrs = true;
  if (semanticModel_) {
    auto builtinOwner = getExpressionSemanticType(memberExpr->object.get());
    while (builtinOwner && (builtinOwner->isReference() ||
                            builtinOwner->isReadonly())) {
      if (builtinOwner->isReference()) {
        auto ref =
            std::dynamic_pointer_cast<types::ReferenceType>(builtinOwner);
        builtinOwner = ref ? ref->getBaseType() : nullptr;
      } else {
        builtinOwner = builtinOwner->getBaseType();
      }
    }
    if (builtinOwner) {
      allowArrayBuiltinAttrs = builtinOwner->isArray() ||
                               builtinOwner->isSlice() ||
                               builtinOwner->isPointer();
    }
  }
  bool isStructFieldMember = false;
  std::string fieldCheckOwner =
      semanticOwnerName.empty() ? currentClassName_ : semanticOwnerName;
  if (!fieldCheckOwner.empty() && !memberExpr->tupleFieldAccess) {
    auto fieldInfoIt = structInfo_.find(fieldCheckOwner);
    if (fieldInfoIt != structInfo_.end() &&
        fieldInfoIt->second.find(memberName) != fieldInfoIt->second.end()) {
      isStructFieldMember = true;
    }
  }
  if (allowArrayBuiltinAttrs && !isStructFieldMember &&
      (memberName == "len" || memberName == "ptr")) {
    llvm::Type *objectType = object->getType();
    auto *objectAlloca = llvm::dyn_cast<llvm::AllocaInst>(object);
    if (objectAlloca) {
      objectType = objectAlloca->getAllocatedType();
    }

    if (objectType->isArrayTy()) {
      auto *arrayType = llvm::cast<llvm::ArrayType>(objectType);
      llvm::Value *arrayPtr = object;
      if (!objectAlloca) {
        llvm::AllocaInst *tmp =
            createEntryAlloca(objectType, memberName + ".array.tmp");
        builder()->CreateStore(object, tmp);
        arrayPtr = tmp;
      }
      if (memberName == "len") {
        return llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()),
                                      arrayType->getNumElements());
      }
      return builder()->CreateGEP(
          arrayType, arrayPtr,
          {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
           llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0)},
          "array.ptr");
    }

    if (isSliceStructType(objectType)) {
      llvm::Value *sliceValue = object;
      if (objectAlloca) {
        sliceValue =
            builder()->CreateLoad(objectType, objectAlloca, "slice.value");
      }
      if (memberName == "len") {
        llvm::Value *len = builder()->CreateExtractValue(sliceValue, 1,
                                                         "slice.len");
        if (len->getType() != llvm::Type::getInt64Ty(context())) {
          len = builder()->CreateIntCast(len,
                                         llvm::Type::getInt64Ty(context()),
                                         false, "slice.len64");
        }
        return len;
      }
      return builder()->CreateExtractValue(sliceValue, 0, "slice.ptr");
    }

    if (objectType->isPointerTy()) {
      llvm::Value *ptr = object;
      if (objectAlloca) {
        ptr = builder()->CreateLoad(objectType, objectAlloca, "ptr.value");
      }
      if (memberName == "len") {
        return llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), 0);
      }
      return ptr;
    }
  }

  // 语义层不填 memberIndex；用当前类/结构体的字段表补上。
  std::string structName;
  if (!memberExpr->tupleFieldAccess) {
    structName = memberExpr->structName;
    if (structName.empty()) {
      structName = semanticOwnerName;
    }
    if (structName.empty()) {
      structName = currentClassName_;
    }
    if (!structName.empty()) {
      auto infoIt = structInfo_.find(structName);
      if (infoIt != structInfo_.end()) {
        auto fieldIt = infoIt->second.find(memberName);
        if (fieldIt != infoIt->second.end()) {
          idx = fieldIt->second;
        }
      }
    }
  }

  auto getFieldType = [&](llvm::Type *containerType, unsigned fieldIndex)
      -> llvm::Type * {
    if (semanticModel_) {
      if (!memberSemanticType) {
        error("Missing semantic type for member access: " + memberName,
              memberExpr.get());
        return nullptr;
      }
      llvm::Type *lowered = lowerSemanticType(memberSemanticType);
      if (!lowered) {
        error("Cannot lower semantic member type in codegen: " +
                  memberSemanticType->toString(),
              memberExpr.get());
        return nullptr;
      }
      return lowered;
    }
    return containerType->getStructElementType(fieldIndex);
  };

  // case 1: AllocaInst — know the allocated type
  if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(object)) {
    llvm::Type *allocatedTy = alloca->getAllocatedType();
    llvm::Value *ptr = builder()->CreateStructGEP(allocatedTy, alloca, idx,
                                                   memberName + ".ptr");
    llvm::Type *fieldTy = getFieldType(allocatedTy, idx);
    if (!fieldTy) {
      return nullptr;
    }
    return builder()->CreateLoad(fieldTy, ptr, memberName + ".load");
  }

  // case 2: the value itself is a struct — alloca, store, GEP, load
  llvm::Type *valTy = object->getType();
  if (valTy->isStructTy()) {
    llvm::AllocaInst *tmpAlloca = builder()->CreateAlloca(valTy, nullptr,
                                                           memberName + ".alloca");
    builder()->CreateStore(object, tmpAlloca);
    llvm::Value *ptr = builder()->CreateStructGEP(valTy, tmpAlloca, idx,
                                                   memberName + ".ptr");
    llvm::Type *fieldTy = getFieldType(valTy, idx);
    if (!fieldTy) {
      return nullptr;
    }
    return builder()->CreateLoad(fieldTy, ptr, memberName + ".load");
  }

  // case 3: opaque pointer (e.g. this) — look up struct type by name
  if (!structName.empty()) {
    llvm::StructType *structTy = nullptr;
    auto typeIt = structTypes_.find(structName);
    if (typeIt != structTypes_.end()) {
      structTy = typeIt->second;
    } else {
      structTy = llvm::StructType::getTypeByName(context(), structName);
    }
    if (structTy) {
      llvm::Value *ptr = builder()->CreateStructGEP(structTy, object, idx,
                                                     memberName + ".ptr");
      llvm::Type *fieldTy = getFieldType(structTy, idx);
      if (!fieldTy) {
        return nullptr;
      }
      return builder()->CreateLoad(fieldTy, ptr, memberName + ".load");
    }
  }

  warning("Member expression: cannot determine struct type for '" +
          memberName + "'");
  return nullptr;
}

// 生成下标表达式
llvm::Value *LLVMCodeGenerator::generateSubscriptExpr(
    std::unique_ptr<ast::SubscriptExpr> subscriptExpr, bool isLValue) {
  struct ArrayBase {
    llvm::Value *ptr = nullptr;
    llvm::Type *elementType = nullptr;
    llvm::ArrayType *arrayType = nullptr;
    llvm::StructType *tupleType = nullptr;
    llvm::Value *length = nullptr;
  };

  auto semanticElementType = [&](ast::Expression *expr)
      -> std::shared_ptr<types::Type> {
    if (!semanticModel_ || !expr) {
      return nullptr;
    }
    auto type = getExpressionSemanticType(expr);
    while (type && type->isReference()) {
      auto reference = std::dynamic_pointer_cast<types::ReferenceType>(type);
      type = reference ? reference->getBaseType() : nullptr;
    }
    while (type && type->isReadonly()) {
      auto readonly = std::dynamic_pointer_cast<types::ReadonlyType>(type);
      type = readonly ? readonly->getBaseType() : nullptr;
    }
    if (!type) {
      return nullptr;
    }
    if (auto array = std::dynamic_pointer_cast<types::ArrayType>(type)) {
      return array->getElementType();
    }
    if (auto slice = std::dynamic_pointer_cast<types::SliceType>(type)) {
      return slice->getElementType();
    }
    if (auto pointer = std::dynamic_pointer_cast<types::PointerType>(type)) {
      return pointer->getPointeeType();
    }
    return nullptr;
  };
  auto applySemanticElementType = [&](ArrayBase &base, ast::Expression *expr) {
    auto elementType = semanticElementType(expr);
    if (!elementType) {
      return;
    }
    if (llvm::Type *lowered = lowerSemanticType(elementType)) {
      base.elementType = lowered;
    }
  };

  std::function<ArrayBase(ast::Expression *)> getBase;
  std::function<llvm::Value *(ArrayBase &, llvm::Value *)> getElementPtr;

  getElementPtr = [&](ArrayBase &base, llvm::Value *index) -> llvm::Value * {
    if (!index) {
      return nullptr;
    }
    if (index->getType() != llvm::Type::getInt32Ty(context())) {
      if (index->getType()->isIntegerTy()) {
        index = builder()->CreateIntCast(index,
                                         llvm::Type::getInt32Ty(context()),
                                         true, "index32");
      }
    }
    if (base.tupleType) {
      auto *constantIndex = llvm::dyn_cast<llvm::ConstantInt>(index);
      if (!constantIndex) {
        error("Tuple subscript must be a compile-time constant");
        return nullptr;
      }
      return builder()->CreateStructGEP(
          base.tupleType, base.ptr,
          static_cast<unsigned>(constantIndex->getZExtValue()),
          "tuple.elem.ptr");
    }
    if (base.arrayType) {
      return builder()->CreateGEP(
          base.arrayType, base.ptr,
          {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
           index},
          "element_ptr");
    }
    return builder()->CreateGEP(base.elementType, base.ptr, index,
                                "element_ptr");
  };

  auto buildBase = [&](ast::Expression *expr) -> ArrayBase {
    ArrayBase result;

    // 结构体/类字段作为数组基址时直接取字段地址，避免先加载整个结构体
    // 到临时 alloca，导致下标赋值丢失。
    if (auto *member = dynamic_cast<ast::MemberExpr *>(expr)) {
      std::string ownerName = member->structName;
      if (ownerName.empty() && semanticModel_) {
        auto ownerType = getExpressionSemanticType(member->object.get());
        while (ownerType && (ownerType->isReference() ||
                             ownerType->isReadonly() ||
                             ownerType->isPointer())) {
          if (ownerType->isReference()) {
            auto ref =
                std::dynamic_pointer_cast<types::ReferenceType>(ownerType);
            ownerType = ref ? ref->getBaseType() : nullptr;
          } else if (ownerType->isReadonly()) {
            ownerType = ownerType->getBaseType();
          } else {
            auto ptr =
                std::dynamic_pointer_cast<types::PointerType>(ownerType);
            ownerType = ptr ? ptr->getPointeeType() : nullptr;
          }
        }
        if (ownerType && ownerType->isClass()) {
          if (auto cls =
                  std::dynamic_pointer_cast<types::ClassType>(ownerType)) {
            ownerName = cls->getName();
          }
        }
      }
      if (ownerName.empty()) {
        ownerName = currentClassName_;
      }
      if (!ownerName.empty()) {
        auto structIt = structTypes_.find(ownerName);
        auto infoIt = structInfo_.find(ownerName);
        if (structIt != structTypes_.end() && structIt->second &&
            infoIt != structInfo_.end()) {
          auto fieldIt = infoIt->second.find(member->member);
          if (fieldIt != infoIt->second.end()) {
            llvm::StructType *structTy = structIt->second;
            llvm::Value *container = nullptr;
            if (auto *ident =
                    dynamic_cast<ast::Identifier *>(member->object.get())) {
              if (ident->name == "self") {
                auto selfIt = namedValues_.find("self");
                if (selfIt != namedValues_.end()) {
                  container = selfIt->second;
                }
              } else {
                container = generateExpression(cloneExpression(
                    member->object.get()));
              }
            } else {
              container =
                  generateExpression(cloneExpression(member->object.get()));
            }
            if (container) {
              if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(container)) {
                llvm::Type *allocTy = alloca->getAllocatedType();
                if (allocTy->isPointerTy()) {
                  container = builder()->CreateLoad(allocTy, alloca,
                                                    member->member + ".ptrval");
                }
              }
              if (container->getType()->isStructTy()) {
                auto *tmp = createEntryAlloca(container->getType(),
                                              "member.base.tmp");
                builder()->CreateStore(container, tmp);
                container = tmp;
              }
              if (container->getType()->isPointerTy()) {
                llvm::Value *fieldPtr = builder()->CreateStructGEP(
                    structTy, container, fieldIt->second,
                    member->member + ".lvalue");
                llvm::Type *fieldTy =
                    structTy->getElementType(fieldIt->second);
                if (fieldTy->isArrayTy()) {
                  auto *arrayTy = llvm::cast<llvm::ArrayType>(fieldTy);
                  result.ptr = fieldPtr;
                  result.arrayType = arrayTy;
                  result.elementType = arrayTy->getElementType();
                  result.length = llvm::ConstantInt::get(
                      llvm::Type::getInt64Ty(context()),
                      arrayTy->getNumElements());
                  return result;
                }
                if (isSliceStructType(fieldTy)) {
                  auto *sliceTy = llvm::cast<llvm::StructType>(fieldTy);
                  llvm::Value *sliceValue = builder()->CreateLoad(
                      sliceTy, fieldPtr, member->member + ".slice.value");
                  result.ptr = builder()->CreateExtractValue(
                      sliceValue, 0, member->member + ".slice.ptr");
                  result.length = builder()->CreateExtractValue(
                      sliceValue, 1, member->member + ".slice.len");
                  if (result.length->getType() !=
                      llvm::Type::getInt64Ty(context())) {
                    result.length = builder()->CreateIntCast(
                        result.length, llvm::Type::getInt64Ty(context()), false,
                        "slice.len64");
                  }
                  result.elementType = getSliceElementType(sliceTy);
                  return result;
                }
                if (fieldTy->isPointerTy()) {
                  result.ptr = builder()->CreateLoad(
                      fieldTy, fieldPtr, member->member + ".ptrval");
                  result.elementType = llvm::Type::getInt32Ty(context());
                  return result;
                }
                if (fieldTy->isStructTy()) {
                  result.ptr = fieldPtr;
                  result.tupleType = llvm::cast<llvm::StructType>(fieldTy);
                  return result;
                }
              }
            }
          }
        }
      }
    }

    // 标识符必须取 alloca 本身，否则 a[0] = x 会写到临时数组。
    if (auto *ident = dynamic_cast<ast::Identifier *>(expr)) {
      auto it = namedValues_.find(ident->name);
      if (it == namedValues_.end()) {
        // 方法内省略 self 访问数组/切片字段：buf[i] 等价于 self.buf[i]。
        if (!currentClassName_.empty()) {
          auto infoIt = structInfo_.find(currentClassName_);
          auto structIt = structTypes_.find(currentClassName_);
          auto selfIt = namedValues_.find("self");
          if (infoIt != structInfo_.end() && structIt != structTypes_.end() &&
              selfIt != namedValues_.end()) {
            auto fieldIt = infoIt->second.find(ident->name);
            if (fieldIt != infoIt->second.end() && structIt->second) {
              llvm::StructType *structTy = structIt->second;
              llvm::Value *fieldPtr = builder()->CreateStructGEP(
                  structTy, selfIt->second, fieldIt->second,
                  ident->name + ".lvalue");
              llvm::Type *fieldTy = structTy->getElementType(fieldIt->second);
              if (fieldTy->isArrayTy()) {
                auto *arrayTy = llvm::cast<llvm::ArrayType>(fieldTy);
                result.ptr = fieldPtr;
                result.arrayType = arrayTy;
                result.elementType = arrayTy->getElementType();
                result.length = llvm::ConstantInt::get(
                    llvm::Type::getInt64Ty(context()),
                    arrayTy->getNumElements());
                return result;
              }
              if (isSliceStructType(fieldTy)) {
                auto *sliceTy = llvm::cast<llvm::StructType>(fieldTy);
                llvm::Value *sliceValue = builder()->CreateLoad(
                    sliceTy, fieldPtr, ident->name + ".slice.value");
                result.ptr = builder()->CreateExtractValue(
                    sliceValue, 0, ident->name + ".slice.ptr");
                result.length = builder()->CreateExtractValue(
                    sliceValue, 1, ident->name + ".slice.len");
                if (result.length->getType() !=
                    llvm::Type::getInt64Ty(context())) {
                  result.length = builder()->CreateIntCast(
                      result.length, llvm::Type::getInt64Ty(context()), false,
                      "slice.len64");
                }
                result.elementType = getSliceElementType(sliceTy);
                return result;
              }
              if (fieldTy->isPointerTy()) {
                result.ptr = builder()->CreateLoad(
                    fieldTy, fieldPtr, ident->name + ".ptrval");
                result.elementType = llvm::Type::getInt32Ty(context());
                return result;
              }
              if (fieldTy->isStructTy()) {
                result.ptr = fieldPtr;
                result.tupleType = llvm::cast<llvm::StructType>(fieldTy);
                return result;
              }
            }
          }
        }
        error("Unknown variable: " + ident->name);
        return result;
      }
      llvm::Value *value = it->second;
      if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value)) {
        llvm::Type *allocatedType = alloca->getAllocatedType();
        if (allocatedType->isArrayTy()) {
          result.ptr = alloca;
          result.arrayType = llvm::cast<llvm::ArrayType>(allocatedType);
          result.elementType = result.arrayType->getElementType();
          result.length = llvm::ConstantInt::get(
              llvm::Type::getInt64Ty(context()),
              result.arrayType->getNumElements());
          return result;
        }
        if (isSliceStructType(allocatedType)) {
          auto *structType = llvm::cast<llvm::StructType>(allocatedType);
          llvm::Value *sliceValue =
              builder()->CreateLoad(structType, alloca, "slice.value");
          result.ptr = builder()->CreateExtractValue(sliceValue, 0, "slice.ptr");
          result.length =
              builder()->CreateExtractValue(sliceValue, 1, "slice.len");
          if (result.length->getType() !=
              llvm::Type::getInt64Ty(context())) {
            result.length = builder()->CreateIntCast(
                result.length, llvm::Type::getInt64Ty(context()), false,
                "slice.len64");
          }
          result.elementType = getSliceElementType(structType);
          return result;
        }
        if (allocatedType->isPointerTy()) {
          result.ptr =
              builder()->CreateLoad(allocatedType, alloca, "ptr.value");
          result.elementType = llvm::Type::getInt32Ty(context());
          return result;
        }
        if (allocatedType->isStructTy()) {
          result.ptr = alloca;
          result.tupleType = llvm::cast<llvm::StructType>(allocatedType);
          return result;
        }
      } else {
        if (value->getType()->isStructTy() &&
            isSliceStructType(value->getType())) {
          auto *structType = llvm::cast<llvm::StructType>(value->getType());
          result.ptr = builder()->CreateExtractValue(value, 0, "slice.ptr");
          result.length =
              builder()->CreateExtractValue(value, 1, "slice.len");
          if (result.length->getType() !=
              llvm::Type::getInt64Ty(context())) {
            result.length = builder()->CreateIntCast(
                result.length, llvm::Type::getInt64Ty(context()), false,
                "slice.len64");
          }
          result.elementType = getSliceElementType(structType);
          return result;
        }
        if (value->getType()->isStructTy() &&
            !isSliceStructType(value->getType())) {
          auto *structType = llvm::cast<llvm::StructType>(value->getType());
          llvm::AllocaInst *tmp =
              createEntryAlloca(structType, "tuple.base.tmp");
          builder()->CreateStore(value, tmp);
          result.ptr = tmp;
          result.tupleType = structType;
          return result;
        }
        if (value->getType()->isArrayTy()) {
          auto *arrayType = llvm::cast<llvm::ArrayType>(value->getType());
          llvm::AllocaInst *tmp =
              createEntryAlloca(arrayType, "array.base.tmp");
          builder()->CreateStore(value, tmp);
          result.ptr = tmp;
          result.arrayType = arrayType;
          result.elementType = arrayType->getElementType();
          result.length = llvm::ConstantInt::get(
              llvm::Type::getInt64Ty(context()), arrayType->getNumElements());
          return result;
        }
        if (value->getType()->isPointerTy()) {
          result.ptr = value;
          result.elementType = llvm::Type::getInt32Ty(context());
          return result;
        }
      }
      return result;
    }

    // 嵌套下标：a[i][j] 必须让内层返回元素地址，而不是加载成临时值。
    if (auto *sub = dynamic_cast<ast::SubscriptExpr *>(expr)) {
      ArrayBase inner = getBase(sub->object.get());
      llvm::Value *innerIndex =
          generateExpression(cloneExpression(sub->index.get()));
      llvm::Value *innerPtr = getElementPtr(inner, innerIndex);
      if (!innerPtr) {
        return result;
      }
      // 外层切片的元素本身也是切片（如 int[][]）：取出内层切片的值，
      // 用它的数据指针、长度和元素类型继续处理后续下标。
      if (inner.elementType && isSliceStructType(inner.elementType)) {
        auto *innerSliceType = llvm::cast<llvm::StructType>(inner.elementType);
        llvm::Value *innerSliceValue = builder()->CreateLoad(
            innerSliceType, innerPtr, "nested.slice.value");
        result.ptr = builder()->CreateExtractValue(
            innerSliceValue, 0, "nested.slice.ptr");
        result.length = builder()->CreateExtractValue(
            innerSliceValue, 1, "nested.slice.len");
        if (result.length &&
            result.length->getType() != llvm::Type::getInt64Ty(context())) {
          result.length = builder()->CreateIntCast(
              result.length, llvm::Type::getInt64Ty(context()), false,
              "nested.slice.len64");
        }
        result.elementType = getSliceElementType(innerSliceType);
        return result;
      }
      result.ptr = innerPtr;
      if (inner.tupleType) {
        auto *constantIndex = llvm::dyn_cast<llvm::ConstantInt>(innerIndex);
        if (!constantIndex) {
          error("Tuple subscript must be a compile-time constant");
          return result;
        }
        unsigned tupleIndex =
            static_cast<unsigned>(constantIndex->getZExtValue());
        if (tupleIndex >= inner.tupleType->getNumElements()) {
          error("Tuple subscript out of range");
          return result;
        }
        llvm::Type *tupleElementType =
            inner.tupleType->getElementType(tupleIndex);
        if (tupleElementType->isStructTy()) {
          result.tupleType = llvm::cast<llvm::StructType>(tupleElementType);
        } else {
          result.elementType = tupleElementType;
        }
      } else if (inner.elementType && inner.elementType->isArrayTy()) {
        result.arrayType = llvm::cast<llvm::ArrayType>(inner.elementType);
        result.elementType = result.arrayType->getElementType();
        result.length = llvm::ConstantInt::get(
            llvm::Type::getInt64Ty(context()),
            result.arrayType->getNumElements());
      } else {
        result.elementType = inner.elementType;
        result.length = inner.length;
      }
      return result;
    }

    llvm::Value *object = generateExpression(cloneExpression(expr));
    if (!object) {
      return result;
    }
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(object)) {
      llvm::Type *allocatedType = alloca->getAllocatedType();
      if (allocatedType->isArrayTy()) {
        result.ptr = alloca;
        result.arrayType = llvm::cast<llvm::ArrayType>(allocatedType);
        result.elementType = result.arrayType->getElementType();
        result.length = llvm::ConstantInt::get(
            llvm::Type::getInt64Ty(context()),
            result.arrayType->getNumElements());
        return result;
      }
      if (isSliceStructType(allocatedType)) {
        auto *structType = llvm::cast<llvm::StructType>(allocatedType);
        llvm::Value *sliceValue =
            builder()->CreateLoad(structType, alloca, "slice.value");
        result.ptr = builder()->CreateExtractValue(sliceValue, 0, "slice.ptr");
        result.length = builder()->CreateExtractValue(sliceValue, 1, "slice.len");
        if (result.length->getType() != llvm::Type::getInt64Ty(context())) {
          result.length = builder()->CreateIntCast(
              result.length, llvm::Type::getInt64Ty(context()), false,
              "slice.len64");
        }
        result.elementType = getSliceElementType(structType);
        return result;
      }
      if (allocatedType->isPointerTy()) {
        result.ptr = builder()->CreateLoad(allocatedType, alloca, "ptr.value");
        result.elementType = llvm::Type::getInt32Ty(context());
        return result;
      }
    }

    if (object->getType()->isStructTy() &&
        isSliceStructType(object->getType())) {
      auto *structType = llvm::cast<llvm::StructType>(object->getType());
      result.ptr = builder()->CreateExtractValue(object, 0, "slice.ptr");
      result.length = builder()->CreateExtractValue(object, 1, "slice.len");
      if (result.length->getType() != llvm::Type::getInt64Ty(context())) {
        result.length = builder()->CreateIntCast(
            result.length, llvm::Type::getInt64Ty(context()), false,
            "slice.len64");
      }
      result.elementType = getSliceElementType(structType);
      return result;
    }
    if (object->getType()->isStructTy() &&
        !isSliceStructType(object->getType())) {
      auto *structType = llvm::cast<llvm::StructType>(object->getType());
      llvm::AllocaInst *tmp =
          createEntryAlloca(structType, "tuple.base.tmp");
      builder()->CreateStore(object, tmp);
      result.ptr = tmp;
      result.tupleType = structType;
      return result;
    }
    if (object->getType()->isArrayTy()) {
      auto *arrayType = llvm::cast<llvm::ArrayType>(object->getType());
      llvm::AllocaInst *tmp = createEntryAlloca(arrayType, "array.base.tmp");
      builder()->CreateStore(object, tmp);
      result.ptr = tmp;
      result.arrayType = arrayType;
      result.elementType = arrayType->getElementType();
      result.length = llvm::ConstantInt::get(
          llvm::Type::getInt64Ty(context()), arrayType->getNumElements());
      return result;
    }
    if (object->getType()->isPointerTy()) {
      result.ptr = object;
      result.elementType = llvm::Type::getInt32Ty(context());
      return result;
    }
    return result;
  };

  // 每个下标基址都先按 semantic 的表达式类型校正元素类型，
  // 避免指针（尤其嵌套下标/指针指向结构体）依赖 i32 猜测。
  getBase = [&](ast::Expression *expr) -> ArrayBase {
    ArrayBase result = buildBase(expr);
    applySemanticElementType(result, expr);
    return result;
  };

  // 切片区间：a[start..end] 半开，a[start..=end] 闭区间。
  bool rangeInclusive = false;
  if (auto *range = dynamic_cast<ast::BinaryExpr *>(subscriptExpr->index.get());
      range && (range->op == ast::BinaryExpr::Op::Range ||
                range->op == ast::BinaryExpr::Op::RangeInclusive)) {
    rangeInclusive = range->op == ast::BinaryExpr::Op::RangeInclusive;
    ArrayBase base = getBase(subscriptExpr->object.get());
    if (!base.ptr || !base.elementType) {
      error("Invalid array base in slice expression");
      return nullptr;
    }
    llvm::Value *start =
        generateExpression(cloneExpression(range->left.get()));
    llvm::Value *end =
        generateExpression(cloneExpression(range->right.get()));
    if (!start || !end) {
      return nullptr;
    }
    if (start->getType() != llvm::Type::getInt64Ty(context())) {
      start = builder()->CreateIntCast(start,
                                       llvm::Type::getInt64Ty(context()), true,
                                       "slice.start64");
    }
    if (end->getType() != llvm::Type::getInt64Ty(context())) {
      end = builder()->CreateIntCast(end, llvm::Type::getInt64Ty(context()),
                                     true, "slice.end64");
    }
    if (base.length) {
      llvm::Value *zero =
          llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), 0);
      llvm::Value *startNegative =
          builder()->CreateICmpSLT(start, zero, "slice.start.negative");
      llvm::Value *endBeforeStart =
          builder()->CreateICmpSLT(end, start, "slice.end.before.start");
      llvm::Value *endOutOfBounds =
          rangeInclusive
              ? builder()->CreateICmpSGE(end, base.length,
                                         "slice.end.out.of.bounds")
              : builder()->CreateICmpSGT(end, base.length,
                                         "slice.end.out.of.bounds");
      llvm::Value *badStart = builder()->CreateOr(
          startNegative, endBeforeStart, "slice.bad.start");
      llvm::Value *bad = builder()->CreateOr(
          badStart, endOutOfBounds, "slice.bounds.fail.cond");
      llvm::Function *func = currentFunction_;
      llvm::BasicBlock *failBB =
          llvm::BasicBlock::Create(context(), "slice.bounds.fail", func);
      llvm::BasicBlock *continueBB =
          llvm::BasicBlock::Create(context(), "slice.bounds.ok", func);
      builder()->CreateCondBr(bad, failBB, continueBB);
      builder()->SetInsertPoint(failBB);
      llvm::FunctionCallee abortFn = module()->getOrInsertFunction(
          "abort", llvm::FunctionType::get(llvm::Type::getVoidTy(context()),
                                           false));
      builder()->CreateCall(abortFn);
      builder()->CreateUnreachable();
      builder()->SetInsertPoint(continueBB);
    }

    llvm::Value *ptr = getElementPtr(base, start);
    llvm::Value *len =
        builder()->CreateSub(end, start, "slice.len");
    if (rangeInclusive) {
      len = builder()->CreateAdd(
          len, llvm::ConstantInt::get(len->getType(), 1),
          "slice.len.inclusive");
    }
    llvm::StructType *sliceType = getOrCreateSliceType(base.elementType);
    llvm::Value *sliceValue =
        builder()->CreateInsertValue(llvm::UndefValue::get(sliceType), ptr, 0);
    sliceValue = builder()->CreateInsertValue(sliceValue, len, 1);
    return sliceValue;
  }

  ArrayBase base = getBase(subscriptExpr->object.get());
  if (!base.ptr || (!base.elementType && !base.tupleType)) {
    error("Invalid array base in subscript");
    return nullptr;
  }
  llvm::Value *index = generateExpression(std::move(subscriptExpr->index));
  if (base.tupleType) {
    auto *constantIndex = llvm::dyn_cast<llvm::ConstantInt>(index);
    if (!constantIndex) {
      error("Tuple subscript must be a compile-time constant");
      return nullptr;
    }
    unsigned tupleIndex =
        static_cast<unsigned>(constantIndex->getZExtValue());
    if (tupleIndex >= base.tupleType->getNumElements()) {
      error("Tuple subscript out of range");
      return nullptr;
    }
    llvm::Value *elementPtr = builder()->CreateStructGEP(
        base.tupleType, base.ptr, tupleIndex, "tuple.elem.ptr");
    if (isLValue) {
      return elementPtr;
    }
    return builder()->CreateLoad(base.tupleType->getElementType(tupleIndex),
                                 elementPtr, "tuple.elem");
  }
  // 运行时越界检查：数组/切片有已知长度时检查 0 <= index < len。
  if (base.length) {
    llvm::Function *func = currentFunction_;
    llvm::Value *index64 = index;
    if (!index64->getType()->isIntegerTy(64)) {
      index64 = builder()->CreateIntCast(
          index64, llvm::Type::getInt64Ty(context()), true, "bounds.index64");
    }
    llvm::Value *negative = builder()->CreateICmpSLT(
        index64, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), 0),
        "bounds.negative");
    llvm::Value *tooLarge = builder()->CreateICmpSGE(
        index64, base.length, "bounds.too.large");
    llvm::Value *outOfBounds =
        builder()->CreateOr(negative, tooLarge, "bounds.fail.cond");
    llvm::BasicBlock *failBB =
        llvm::BasicBlock::Create(context(), "bounds.fail", func);
    llvm::BasicBlock *continueBB =
        llvm::BasicBlock::Create(context(), "bounds.ok", func);
    builder()->CreateCondBr(outOfBounds, failBB, continueBB);
    builder()->SetInsertPoint(failBB);
    llvm::FunctionCallee abortFn = module()->getOrInsertFunction(
        "abort", llvm::FunctionType::get(llvm::Type::getVoidTy(context()),
                                         false));
    builder()->CreateCall(abortFn);
    builder()->CreateUnreachable();
    builder()->SetInsertPoint(continueBB);
  }

  llvm::Value *elementPtr = getElementPtr(base, index);
  if (!elementPtr) {
    return nullptr;
  }
  if (isLValue) {
    return elementPtr;
  }
  return builder()->CreateLoad(base.elementType, elementPtr, "element");
}

// 生成 self 表达式
llvm::Value *
LLVMCodeGenerator::generateSelfExpr(std::unique_ptr<ast::SelfExpr> selfExpr) {
  auto it = namedValues_.find("self");
  if (it != namedValues_.end()) {
    return it->second;
  }
  error("'self' not found in current context");
  return nullptr;
}

// 生成 base 表达式
llvm::Value *LLVMCodeGenerator::generateBaseExpr(
    std::unique_ptr<ast::BaseExpr> baseExpr) {
  auto it = namedValues_.find("base");
  if (it != namedValues_.end()) {
    return it->second;
  }
  error("'base' not found in current context");
  return nullptr;
}

// 生成 fold 表达式
llvm::Value *
LLVMCodeGenerator::generateFoldExpr(std::unique_ptr<ast::FoldExpr> foldExpr) {
  warning("Fold expression not implemented");
  return nullptr;
}

// 生成展开表达式
llvm::Value *LLVMCodeGenerator::generateExpansionExpr(
    std::unique_ptr<ast::ExpansionExpr> expansionExpr) {
  warning("Expansion expression not implemented");
  return nullptr;
}

// 生成重复数组初始化 [value; N]。
void LLVMCodeGenerator::emitRepeatArrayInitialization(
    llvm::ArrayType *arrayType, llvm::Value *arrayAlloca,
    ast::ArrayInitExpr *arrayInitExpr, size_t count) {
  if (!arrayType || !arrayAlloca || !arrayInitExpr || count == 0) {
    return;
  }

  llvm::Type *elementType = arrayType->getElementType();
  ast::Expression *repeatValue = arrayInitExpr->repeatValue.get();

  // 复杂元素重复初始化：嵌套数组逐元素递归初始化；class/struct 构造调用
  // 逐元素调用构造函数（每个元素独立拥有对象），带拷贝构造的可寻址值逐元素
  // 拷贝构造。不能只求值一次后按位复制，否则带析构/所有权字段的 class 会被
  // 多个元素重复析构。
  bool nestedArrayRepeat =
      elementType->isArrayTy() &&
      dynamic_cast<ast::ArrayInitExpr *>(repeatValue) != nullptr;

  llvm::StructType *structElement =
      llvm::dyn_cast<llvm::StructType>(elementType);
  std::string className =
      structElement ? structElement->getName().str() : std::string();
  bool isDeclaredClassOrStruct =
      !className.empty() && structTypes_.count(className) > 0;

  bool constructPerElement = false;
  if (isDeclaredClassOrStruct) {
    if (auto *call = dynamic_cast<ast::CallExpr *>(repeatValue)) {
      if (auto *callee = dynamic_cast<ast::Identifier *>(call->callee.get());
          callee && callee->name == className &&
          (functions_.count(className + "_" + className) > 0 ||
           findCopyOrMoveCtor(className, false) ||
           findCopyOrMoveCtor(className, true))) {
        constructPerElement = true;
      }
    }
  }

  bool copyConstructPerElement = false;
  if (isDeclaredClassOrStruct && !constructPerElement &&
      (dynamic_cast<ast::Identifier *>(repeatValue) ||
       dynamic_cast<ast::MemberExpr *>(repeatValue) ||
       dynamic_cast<ast::SubscriptExpr *>(repeatValue)) &&
      findCopyOrMoveCtor(className, false)) {
    copyConstructPerElement = true;
  }

  if (nestedArrayRepeat || constructPerElement || copyConstructPerElement) {
    llvm::Function *func = builder()->GetInsertBlock()->getParent();
    llvm::AllocaInst *indexAlloca =
        createEntryAlloca(llvm::Type::getInt64Ty(context()), "repeat.index");
    builder()->CreateStore(
        llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), 0),
        indexAlloca);

    llvm::BasicBlock *condBB =
        llvm::BasicBlock::Create(context(), "repeatcond", func);
    llvm::BasicBlock *bodyBB =
        llvm::BasicBlock::Create(context(), "repeatbody", func);
    llvm::BasicBlock *afterBB =
        llvm::BasicBlock::Create(context(), "repeatafter", func);
    builder()->CreateBr(condBB);

    builder()->SetInsertPoint(condBB);
    llvm::Value *index = builder()->CreateLoad(
        llvm::Type::getInt64Ty(context()), indexAlloca, "repeat.idx");
    llvm::Value *inBounds = builder()->CreateICmpULT(
        index, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), count),
        "repeat.inbounds");
    builder()->CreateCondBr(inBounds, bodyBB, afterBB);

    builder()->SetInsertPoint(bodyBB);
    llvm::Value *elementPtr = builder()->CreateGEP(
        arrayType, arrayAlloca,
        {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0), index},
        "repeat.ptr");
    if (nestedArrayRepeat) {
      auto cloned = cloneExpression(repeatValue);
      auto *nestedInit = dynamic_cast<ast::ArrayInitExpr *>(cloned.get());
      if (!nestedInit) {
        error("Invalid nested repeat array element", arrayInitExpr);
      } else {
        emitArrayLiteralInitialization(llvm::cast<llvm::ArrayType>(elementType),
                                       elementPtr, nestedInit);
      }
    } else if (constructPerElement) {
      auto cloned = cloneExpression(repeatValue);
      auto *call = dynamic_cast<ast::CallExpr *>(cloned.get());
      if (!call ||
          !emitConstructorInto(call, elementPtr, elementType)) {
        error("Failed to construct repeated array element", arrayInitExpr);
      }
    } else {
      auto cloned = cloneExpression(repeatValue);
      if (!tryEmitCopyMoveInit(cloned.get(), elementPtr, className)) {
        llvm::Value *value = generateExpression(std::move(cloned));
        if (!value) {
          error("Failed to generate repeated array element", arrayInitExpr);
        } else {
          builder()->CreateStore(value, elementPtr);
        }
      }
    }
    llvm::Value *next = builder()->CreateAdd(
        index, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), 1),
        "repeat.next");
    builder()->CreateStore(next, indexAlloca);
    builder()->CreateBr(condBB);

    builder()->SetInsertPoint(afterBB);
    return;
  }

  llvm::Value *elementValue =
      generateExpression(cloneExpression(repeatValue));
  if (!elementValue) {
    error("Failed to generate repeated array element", arrayInitExpr);
    return;
  }

  if (elementValue->getType() != elementType) {
    if (elementType->isFloatingPointTy() &&
        elementValue->getType()->isIntegerTy()) {
      elementValue = builder()->CreateSIToFP(elementValue, elementType,
                                             "repeat.cast");
    } else if (elementType->isIntegerTy() &&
               elementValue->getType()->isFloatingPointTy()) {
      elementValue = builder()->CreateFPToSI(elementValue, elementType,
                                             "repeat.cast");
    } else if (elementType->isIntegerTy() &&
               elementValue->getType()->isIntegerTy()) {
      elementValue = builder()->CreateIntCast(elementValue, elementType, true,
                                              "repeat.cast");
    } else if (elementType->isFloatingPointTy() &&
               elementValue->getType()->isFloatingPointTy()) {
      elementValue = coerceScalarNumericType(elementValue, elementType,
                                             *builder(), "repeat.cast");
    }
  }

  // 全零数组可以直接用一个 aggregate zero store 完成。
  auto *constantValue = llvm::dyn_cast<llvm::Constant>(elementValue);
  if (constantValue && constantValue->isNullValue()) {
    builder()->CreateStore(llvm::ConstantAggregateZero::get(arrayType),
                           arrayAlloca);
    return;
  }

  // 小数组展开，避免为几个元素生成循环。
  if (count <= 8) {
    for (size_t i = 0; i < count; ++i) {
      llvm::Value *ptr = builder()->CreateGEP(
          arrayType, arrayAlloca,
          {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
           llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), i)},
          "repeat.ptr");
      builder()->CreateStore(elementValue, ptr);
    }
    return;
  }

  // 大数组用运行时循环，避免 code size 随 N 增长。
  llvm::Function *func = builder()->GetInsertBlock()->getParent();
  llvm::AllocaInst *indexAlloca =
      createEntryAlloca(llvm::Type::getInt64Ty(context()), "repeat.index");
  builder()->CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), 0),
      indexAlloca);

  llvm::BasicBlock *condBB =
      llvm::BasicBlock::Create(context(), "repeatcond", func);
  llvm::BasicBlock *bodyBB =
      llvm::BasicBlock::Create(context(), "repeatbody", func);
  llvm::BasicBlock *afterBB =
      llvm::BasicBlock::Create(context(), "repeatafter", func);
  builder()->CreateBr(condBB);

  builder()->SetInsertPoint(condBB);
  llvm::Value *index = builder()->CreateLoad(
      llvm::Type::getInt64Ty(context()), indexAlloca, "repeat.idx");
  llvm::Value *inBounds = builder()->CreateICmpULT(
      index, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), count),
      "repeat.inbounds");
  builder()->CreateCondBr(inBounds, bodyBB, afterBB);

  builder()->SetInsertPoint(bodyBB);
  llvm::Value *ptr = builder()->CreateGEP(arrayType, arrayAlloca,
                                          {llvm::ConstantInt::get(
                                               llvm::Type::getInt32Ty(context()), 0),
                                           index},
                                          "repeat.ptr");
  builder()->CreateStore(elementValue, ptr);
  llvm::Value *next = builder()->CreateAdd(
      index, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), 1),
      "repeat.next");
  builder()->CreateStore(next, indexAlloca);
  builder()->CreateBr(condBB);

  builder()->SetInsertPoint(afterBB);
}

// 把数组字面量写入已分配的固定数组存储。
void LLVMCodeGenerator::emitArrayLiteralInitialization(
    llvm::ArrayType *arrayType, llvm::Value *arrayAlloca,
    ast::ArrayInitExpr *arrayInitExpr) {
  if (!arrayType || !arrayAlloca || !arrayInitExpr) {
    return;
  }
  if (arrayInitExpr->isRepeat()) {
    emitRepeatArrayInitialization(arrayType, arrayAlloca, arrayInitExpr,
                                  arrayType->getNumElements());
    return;
  }
  if (arrayInitExpr->elements.size() != arrayType->getNumElements()) {
    error("Array literal size does not match fixed array type", arrayInitExpr);
    return;
  }

  llvm::Type *elementType = arrayType->getElementType();
  for (size_t i = 0; i < arrayInitExpr->elements.size(); ++i) {
    llvm::Value *elementPtr = builder()->CreateGEP(
        arrayType, arrayAlloca,
        {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
         llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), i)},
        "array.elem.ptr");
    // 嵌套数组字面量：按元素数组类型递归写入，不能把内层字面量当成切片值。
    if (auto *nestedInit =
            dynamic_cast<ast::ArrayInitExpr *>(arrayInitExpr->elements[i].get());
        nestedInit && elementType->isArrayTy()) {
      emitArrayLiteralInitialization(llvm::cast<llvm::ArrayType>(elementType),
                                     elementPtr, nestedInit);
      continue;
    }
    llvm::Value *elementValue =
        generateExpression(std::move(arrayInitExpr->elements[i]));
    if (!elementValue) {
      return;
    }
    if (elementValue->getType() != elementType) {
      elementValue = coerceScalarNumericType(elementValue, elementType,
                                             *builder(),
                                             "array.elem.cast");
    }
    builder()->CreateStore(elementValue, elementPtr);
  }
}

// 构造嵌套切片字面量的值（sliceType 为外层切片结构体，sliceElementType 为
// 其元素 LLVM 类型）。支持任意层数的 [[...], [...], ...] 嵌套字面量。
llvm::Value *LLVMCodeGenerator::buildSliceLiteralValue(
    llvm::StructType *sliceType, llvm::Type *sliceElementType,
    ast::ArrayInitExpr *arrayInitExpr) {
  if (!sliceType || !sliceElementType || !arrayInitExpr) {
    return nullptr;
  }

  bool isRepeat = arrayInitExpr->isRepeat();
  size_t count = 0;
  if (isRepeat) {
    auto *countLiteral =
        dynamic_cast<ast::Literal *>(arrayInitExpr->repeatCount.get());
    if (!countLiteral || countLiteral->type != ast::Literal::Type::Integer) {
      error("Repeat array count must be an integer literal", arrayInitExpr);
      return nullptr;
    }
    count = static_cast<size_t>(std::stoull(countLiteral->value));
  } else {
    count = arrayInitExpr->elements.size();
  }

  llvm::ArrayType *arrayType = llvm::ArrayType::get(sliceElementType, count);
  llvm::AllocaInst *dataAlloca =
      createEntryAlloca(arrayType, "slice.literal.data");

  auto buildElement = [&](ast::Expression *elementExpr)
      -> llvm::Value * {
    if (!elementExpr) {
      return nullptr;
    }
    if (auto *nestedInit =
            dynamic_cast<ast::ArrayInitExpr *>(elementExpr);
        nestedInit && isSliceStructType(sliceElementType)) {
      auto *innerSliceType = llvm::cast<llvm::StructType>(sliceElementType);
      llvm::Type *innerElementType = getSliceElementType(innerSliceType);
      return buildSliceLiteralValue(innerSliceType, innerElementType,
                                    nestedInit);
    }
    llvm::Value *elementValue = generateExpression(
        std::unique_ptr<ast::Expression>(elementExpr->clone()));
    if (!elementValue) {
      return nullptr;
    }
    if (elementValue->getType() != sliceElementType) {
      // 数组字面量表达式可能返回指向切片结构体的 alloca，按值加载。
      if (elementValue->getType()->isPointerTy() &&
          isSliceStructType(sliceElementType)) {
        if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(elementValue);
            alloca && alloca->getAllocatedType() == sliceElementType) {
          elementValue =
              builder()->CreateLoad(sliceElementType, elementValue,
                                    "slice.elem.load");
        }
      }
    }
    if (elementValue->getType() != sliceElementType) {
      elementValue = coerceScalarNumericType(elementValue, sliceElementType,
                                             *builder(), "slice.elem.cast");
    }
    return elementValue;
  };

  llvm::Value *repeatedValue = nullptr;
  if (isRepeat) {
    repeatedValue = buildElement(arrayInitExpr->repeatValue.get());
    if (!repeatedValue) {
      return nullptr;
    }
  }

  for (size_t i = 0; i < count; ++i) {
    llvm::Value *elementValue = nullptr;
    if (isRepeat) {
      elementValue = repeatedValue;
    } else {
      elementValue = buildElement(arrayInitExpr->elements[i].get());
    }
    if (!elementValue) {
      return nullptr;
    }
    if (elementValue->getType() != sliceElementType) {
      error("Nested slice literal element type mismatch", arrayInitExpr);
      return nullptr;
    }
    llvm::Value *elementPtr = builder()->CreateGEP(
        arrayType, dataAlloca,
        {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
         llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()),
                                static_cast<uint64_t>(i))},
        "slice.elem.ptr");
    builder()->CreateStore(elementValue, elementPtr);
  }

  llvm::Value *dataPtr = builder()->CreateGEP(
      arrayType, dataAlloca,
      {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
       llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0)});
  llvm::Value *sliceValue = llvm::Constant::getNullValue(sliceType);
  sliceValue = builder()->CreateInsertValue(sliceValue, dataPtr, 0);
  sliceValue = builder()->CreateInsertValue(
      sliceValue,
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()),
                             static_cast<uint64_t>(count)),
      1);
  return sliceValue;
}

// 生成数组初始化表达式
llvm::Value *LLVMCodeGenerator::generateArrayInitExpr(
    std::unique_ptr<ast::ArrayInitExpr> arrayInitExpr) {
  // 带期望切片类型的数组字面量（变量初始化之外：赋值、调用实参等）：
  // 构造切片视图 alloca，嵌套维度由 buildSliceLiteralValue 递归完成。
  if (semanticModel_) {
    auto semanticType = getExpressionSemanticType(arrayInitExpr.get());
    if (semanticType) {
      while (semanticType &&
             (semanticType->isReference() || semanticType->isReadonly())) {
        if (semanticType->isReference()) {
          auto ref =
              std::dynamic_pointer_cast<types::ReferenceType>(semanticType);
          semanticType = ref ? ref->getBaseType() : nullptr;
        } else {
          semanticType = semanticType->getBaseType();
        }
      }
      if (semanticType && semanticType->isSlice()) {
        auto sliceSemantic =
            std::dynamic_pointer_cast<types::SliceType>(semanticType);
        if (sliceSemantic) {
          llvm::Type *elementType =
              lowerSemanticType(sliceSemantic->getElementType());
          if (!elementType) {
            error("Invalid slice element type in array literal",
                  arrayInitExpr.get());
            return nullptr;
          }
          llvm::StructType *sliceStruct =
              llvm::cast<llvm::StructType>(getOrCreateSliceType(elementType));
          llvm::Value *sliceValue = buildSliceLiteralValue(
              sliceStruct, elementType, arrayInitExpr.get());
          if (!sliceValue) {
            return nullptr;
          }
          llvm::AllocaInst *sliceAlloca =
              createEntryAlloca(sliceStruct, "slice.literal");
          builder()->CreateStore(sliceValue, sliceAlloca);
          return sliceAlloca;
        }
      }
    }
  }

  // 重复数组初始化 [value; N]
  if (arrayInitExpr->isRepeat()) {
    auto *countLiteral =
        dynamic_cast<ast::Literal *>(arrayInitExpr->repeatCount.get());
    if (!countLiteral || countLiteral->type != ast::Literal::Type::Integer) {
      error("Repeat array count must be an integer literal",
            arrayInitExpr.get());
      return nullptr;
    }
    size_t size = static_cast<size_t>(std::stoull(countLiteral->value));
    llvm::Type *elementType = nullptr;
    if (semanticModel_) {
      auto semType = getExpressionSemanticType(arrayInitExpr.get());
      while (semType && (semType->isReference() || semType->isReadonly())) {
        if (semType->isReference()) {
          auto ref = std::dynamic_pointer_cast<types::ReferenceType>(semType);
          semType = ref ? ref->getBaseType() : nullptr;
        } else {
          semType = semType->getBaseType();
        }
      }
      if (auto arraySem =
              std::dynamic_pointer_cast<types::ArrayType>(semType)) {
        elementType = lowerSemanticType(arraySem->getElementType());
      }
      if (!elementType) {
        auto valueType =
            getExpressionSemanticType(arrayInitExpr->repeatValue.get());
        while (valueType &&
               (valueType->isReference() || valueType->isReadonly())) {
          if (valueType->isReference()) {
            auto ref =
                std::dynamic_pointer_cast<types::ReferenceType>(valueType);
            valueType = ref ? ref->getBaseType() : nullptr;
          } else {
            valueType = valueType->getBaseType();
          }
        }
        elementType = lowerSemanticType(valueType);
      }
    }
    if (!elementType) {
      // 没有语义类型时的兜底：按值求值一次推断 LLVM 类型。
      llvm::Value *firstValue =
          generateExpression(cloneExpression(arrayInitExpr->repeatValue.get()));
      if (!firstValue) {
        return nullptr;
      }
      elementType = firstValue->getType();
    }
    llvm::ArrayType *arrayType = llvm::ArrayType::get(elementType, size);
    llvm::AllocaInst *tempArrayAlloca =
        createEntryAlloca(arrayType, "temp_array");
    emitRepeatArrayInitialization(arrayType, tempArrayAlloca,
                                  arrayInitExpr.get(), size);

    llvm::StructType *sliceStructType =
        getOrCreateSliceType(elementType);
    llvm::AllocaInst *sliceAlloca =
        createEntryAlloca(sliceStructType, "slice");
    llvm::Value *arrayPtr = builder()->CreateGEP(
        arrayType, tempArrayAlloca,
        {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
         llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0)});
    llvm::Value *sliceValue = builder()->CreateInsertValue(
        llvm::UndefValue::get(sliceStructType), arrayPtr, 0);
    sliceValue = builder()->CreateInsertValue(
        sliceValue,
        llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), size), 1);
    builder()->CreateStore(sliceValue, sliceAlloca);
    return sliceAlloca;
  }

  // 计算数组大小
  size_t size = arrayInitExpr->elements.size();

  // 分析第一个元素的类型
  llvm::Type *elementType = nullptr;
  if (size > 0) {
    // 复制第一个元素用于类型分析
    auto firstElement =
        cloneExpression(arrayInitExpr->elements[0].get());
    llvm::Value *firstValue = generateExpression(std::move(firstElement));
    if (firstValue) {
      elementType = firstValue->getType();
    }
  }

  // 如果无法确定元素类型，默认使用 int32
  if (!elementType) {
    elementType = llvm::Type::getInt32Ty(context());
  }

  // 创建临时数组
  llvm::ArrayType *arrayType = llvm::ArrayType::get(elementType, size);
  llvm::AllocaInst *tempArrayAlloca =
      createEntryAlloca(arrayType, "temp_array");

  // 初始化元素
  for (size_t i = 0; i < size; ++i) {
    auto element = cloneExpression(arrayInitExpr->elements[i].get());
    llvm::Value *elementValue = generateExpression(std::move(element));
    if (elementValue) {
      llvm::Value *indices[] = {
          llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
          llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()),
                                 static_cast<int>(i))};
      llvm::Value *ptr = builder()->CreateGEP(arrayType, tempArrayAlloca,
                                              indices, "element_ptr");
      builder()->CreateStore(elementValue, ptr);
    }
  }

  // 创建切片类型
  llvm::StructType *sliceStructType = getOrCreateSliceType(elementType);

  // 分配切片变量
  llvm::AllocaInst *sliceAlloca =
      createEntryAlloca(sliceStructType, "slice");

  // 计算临时数组的指针
  llvm::Value *arrayPtr = builder()->CreateGEP(
      arrayType, tempArrayAlloca,
      {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
       llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0)});

  // 构建切片值
  llvm::Value *sliceValue = builder()->CreateInsertValue(
      llvm::UndefValue::get(sliceStructType), arrayPtr, 0);
  sliceValue = builder()->CreateInsertValue(
      sliceValue,
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), size), 1);

  // 存储切片值
  builder()->CreateStore(sliceValue, sliceAlloca);

  return sliceAlloca;
}

// 生成结构体初始化表达式
llvm::Value *LLVMCodeGenerator::generateStructInitExpr(
    std::unique_ptr<ast::StructInitExpr> structInitExpr) {
  // 从类型节点中提取结构体名称
  std::string structName;
  if (structInitExpr->type) {
    if (auto *namedTy = dynamic_cast<ast::NamedType *>(structInitExpr->type.get())) {
      structName = namedTy->name;
    }
  }

  llvm::StructType *structTy = nullptr;
  if (!structName.empty()) {
    auto it = structTypes_.find(structName);
    if (it != structTypes_.end()) {
      structTy = it->second;
    }
    if (!structTy) {
      structTy = llvm::StructType::getTypeByName(context(), structName);
    }
  }

  if (!structTy) {
    // 尝试从 field 类型推断：创建匿名结构体
    std::vector<llvm::Type *> fieldTypes;
    for (auto &field : structInitExpr->fields) {
      llvm::Value *val = generateExpression(std::move(field.second));
      if (!val) {
        warning("Struct init field could not be generated");
        return nullptr;
      }
      fieldTypes.push_back(val->getType());
    }
    structTy = llvm::StructType::create(context(), fieldTypes, "anon.struct");
  }

  // 分配结构体
  llvm::AllocaInst *alloca = createEntryAlloca(
      structTy, structName.empty() ? "anon" : structName);

  // 填充字段
  for (size_t i = 0; i < structInitExpr->fields.size(); ++i) {
    auto &field = structInitExpr->fields[i];
    llvm::Value *val = generateExpression(std::move(field.second));
    if (!val) {
      return nullptr;
    }
    llvm::Type *fieldTy = structTy->getElementType(i);
    if (fieldTy && val->getType() != fieldTy &&
        val->getType()->isPointerTy() &&
        isSliceStructType(fieldTy)) {
      llvm::Type *elementTy = getSliceElementType(llvm::cast<llvm::StructType>(fieldTy));
      if (elementTy && elementTy->isIntegerTy(8)) {
        llvm::FunctionCallee strlenFn = module()->getOrInsertFunction(
            "strlen", llvm::FunctionType::get(llvm::Type::getInt64Ty(context()),
                                             {llvm::PointerType::getUnqual(context())},
                                             false));
        llvm::Value *len =
            builder()->CreateCall(strlenFn, {val}, "struct.field.strlen");
        llvm::Value *sliceValue = builder()->CreateInsertValue(
            llvm::UndefValue::get(fieldTy), val, 0);
        val = builder()->CreateInsertValue(sliceValue, len, 1);
      }
    }
    llvm::Value *ptr = builder()->CreateStructGEP(structTy, alloca, i,
                                                   structName + ".field" + std::to_string(i));
    builder()->CreateStore(val, ptr);
  }

  return alloca;
}

// 生成元组表达式
llvm::Value *LLVMCodeGenerator::generateTupleExpr(
    std::unique_ptr<ast::TupleExpr> tupleExpr) {
  std::vector<llvm::Value *> values;
  std::vector<llvm::Type *> elementTypes;
  for (auto &element : tupleExpr->elements) {
    llvm::Value *value = generateExpression(std::move(element));
    if (!value) {
      return nullptr;
    }
    values.push_back(value);
    elementTypes.push_back(value->getType());
  }

  llvm::StructType *tupleType =
      llvm::StructType::get(context(), elementTypes);
  llvm::Value *tupleValue = llvm::UndefValue::get(tupleType);
  for (size_t i = 0; i < values.size(); ++i) {
    tupleValue = builder()->CreateInsertValue(
        tupleValue, values[i], static_cast<unsigned>(i), "tuple.insert");
  }
  return tupleValue;
}

// 统一闭包 ABI 的具名函数 thunk：首参是隐藏 env 指针，其余参数原样转发。
llvm::Function *
LLVMCodeGenerator::getOrCreateFunctionPointerThunk(llvm::Function *target) {
  if (!target) {
    return nullptr;
  }
  auto cached = functionPointerThunks_.find(target);
  if (cached != functionPointerThunks_.end()) {
    return cached->second;
  }
  llvm::Type *ptrTy = llvm::PointerType::getUnqual(context());
  std::vector<llvm::Type *> thunkParams;
  thunkParams.push_back(ptrTy);
  llvm::Type *retTy = target->getReturnType();
  llvm::Type *sretValueTy = nullptr;
  unsigned firstTargetParam = 0;
  std::string targetName = target->getName().str();
  if (sretFunctions_.count(targetName) > 0) {
    auto sretIt = sretReturnTypes_.find(targetName);
    if (sretIt != sretReturnTypes_.end()) {
      // 具名 sret 函数 ABI 为 void(sret*, args...)；闭包 thunk 改为按值返回
      // 聚合值，与 lambda 的闭包 ABI 保持一致。
      sretValueTy = sretIt->second;
      retTy = sretValueTy;
      firstTargetParam = 1;
    }
  }
  for (unsigned i = firstTargetParam;
       i < target->getFunctionType()->getNumParams(); ++i) {
    thunkParams.push_back(target->getFunctionType()->getParamType(i));
  }
  llvm::FunctionType *thunkTy =
      llvm::FunctionType::get(retTy, thunkParams, false);
  static int thunkCounter = 0;
  std::string thunkName =
      "__fptr_thunk_" + std::to_string(thunkCounter++) + "_" + target->getName().str();
  llvm::Function *thunk = llvm::Function::Create(
      thunkTy, llvm::Function::InternalLinkage, thunkName, module());

  auto *savedBlock = builder()->GetInsertBlock();
  auto *savedFunction = currentFunction_;
  currentFunction_ = thunk;
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context(), "entry", thunk);
  builder()->SetInsertPoint(entry);
  std::vector<llvm::Value *> callArgs;
  llvm::AllocaInst *thunkSretSlot = nullptr;
  if (sretValueTy) {
    thunkSretSlot =
        builder()->CreateAlloca(sretValueTy, nullptr, "thunk.sret");
    callArgs.push_back(thunkSretSlot);
  }
  auto argIt = thunk->arg_begin();
  if (argIt != thunk->arg_end()) {
    ++argIt; // skip hidden env
  }
  for (; argIt != thunk->arg_end(); ++argIt) {
    callArgs.push_back(&*argIt);
  }
  llvm::CallInst *call = builder()->CreateCall(target, callArgs);
  if (thunkSretSlot) {
    llvm::Value *loaded = builder()->CreateLoad(
        sretValueTy, thunkSretSlot, "thunk.sret.load");
    builder()->CreateRet(loaded);
  } else if (retTy->isVoidTy()) {
    builder()->CreateRetVoid();
  } else {
    builder()->CreateRet(call);
  }
  currentFunction_ = savedFunction;
  if (savedBlock) {
    builder()->SetInsertPoint(savedBlock);
  }
  functionPointerThunks_[target] = thunk;
  return thunk;
}

llvm::Function *LLVMCodeGenerator::getOrCreateRttiStringEquals() {
  if (rttiStringEqualsFn_) {
    return rttiStringEqualsFn_;
  }
  llvm::Type *ptrTy = llvm::PointerType::getUnqual(context());
  llvm::Type *i64Ty = llvm::Type::getInt64Ty(context());
  llvm::Type *i1Ty = llvm::Type::getInt1Ty(context());
  auto *fnType = llvm::FunctionType::get(
      i1Ty, {ptrTy, i64Ty, ptrTy, i64Ty}, false);
  llvm::Function *fn = llvm::Function::Create(
      fnType, llvm::Function::InternalLinkage, "__c_hat_rtti_streq",
      module());
  rttiStringEqualsFn_ = fn;

  auto *savedBlock = builder()->GetInsertBlock();
  auto *savedFunction = currentFunction_;
  currentFunction_ = fn;
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context(), "entry", fn);
  llvm::BasicBlock *checkLen = llvm::BasicBlock::Create(context(), "check.len", fn);
  llvm::BasicBlock *compare = llvm::BasicBlock::Create(context(), "compare", fn);
  llvm::BasicBlock *same = llvm::BasicBlock::Create(context(), "same", fn);
  llvm::BasicBlock *different = llvm::BasicBlock::Create(context(), "different", fn);

  llvm::Value *a = fn->getArg(0);
  llvm::Value *aLen = fn->getArg(1);
  llvm::Value *b = fn->getArg(2);
  llvm::Value *bLen = fn->getArg(3);

  builder()->SetInsertPoint(entry);
  llvm::Value *sameLength = builder()->CreateICmpEQ(aLen, bLen, "same.len");
  builder()->CreateCondBr(sameLength, checkLen, different);

  builder()->SetInsertPoint(checkLen);
  llvm::Value *isZeroLen = builder()->CreateICmpEQ(
      bLen, llvm::ConstantInt::get(i64Ty, 0), "zero.len");
  builder()->CreateCondBr(isZeroLen, same, compare);

  builder()->SetInsertPoint(compare);
  llvm::FunctionCallee memcmpFn = module()->getOrInsertFunction(
      "memcmp", llvm::FunctionType::get(
                    llvm::Type::getInt32Ty(context()), {ptrTy, ptrTy, i64Ty},
                    false));
  llvm::Value *cmp = builder()->CreateCall(memcmpFn, {a, b, bLen});
  llvm::Value *bytesEqual =
      builder()->CreateICmpEQ(cmp, llvm::ConstantInt::get(cmp->getType(), 0));
  builder()->CreateCondBr(bytesEqual, same, different);

  builder()->SetInsertPoint(same);
  builder()->CreateRet(llvm::ConstantInt::getTrue(context()));
  builder()->SetInsertPoint(different);
  builder()->CreateRet(llvm::ConstantInt::getFalse(context()));

  currentFunction_ = savedFunction;
  if (savedBlock) {
    builder()->SetInsertPoint(savedBlock);
  }
  return fn;
}

llvm::GlobalVariable *
LLVMCodeGenerator::getOrCreateRttiNameGlobal(const std::string &name) {
  std::string globalName = name + "__rtti_name";
  if (auto *existing = module()->getNamedGlobal(globalName)) {
    return existing;
  }
  llvm::Constant *strConst =
      llvm::ConstantDataArray::getString(context(), name, true);
  return new llvm::GlobalVariable(
      *module(), strConst->getType(), true,
      llvm::GlobalValue::PrivateLinkage, strConst, globalName);
}

llvm::Value *LLVMCodeGenerator::normalizeRttiView(llvm::Value *view) {
  if (!view) {
    return nullptr;
  }
  if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(view)) {
    if (!alloca->getAllocatedType()->isStructTy()) {
      error("RTTI view is not a literalview struct");
      return nullptr;
    }
    view = builder()->CreateLoad(alloca->getAllocatedType(), alloca,
                                 "rtti.view.load");
  } else if (view->getType()->isPointerTy()) {
    view = builder()->CreateLoad(getLiteralViewType(), view, "rtti.view.load");
  }
  if (!view || !view->getType()->isStructTy() ||
      view->getType()->getStructNumElements() != 2) {
    error("RTTI view is not a {ptr, len} value");
    return nullptr;
  }
  return view;
}

llvm::Value *LLVMCodeGenerator::emitRttiCountForView(llvm::Value *view,
                                                     bool fields) {
  view = normalizeRttiView(view);
  if (!view) {
    return nullptr;
  }
  llvm::Value *namePtr = builder()->CreateExtractValue(view, {0});
  llvm::Value *nameLen = builder()->CreateExtractValue(view, {1});
  auto *streq = getOrCreateRttiStringEquals();
  llvm::Type *i64Ty = llvm::Type::getInt64Ty(context());
  llvm::Value *result = llvm::ConstantInt::get(i64Ty, 0);
  for (const auto &typeName : rttiTypeOrder_) {
    auto metaIt = rttiTypeMetas_.find(typeName);
    if (metaIt == rttiTypeMetas_.end()) {
      continue;
    }
    llvm::GlobalVariable *nameGlobal = getOrCreateRttiNameGlobal(typeName);
    llvm::Value *zero =
        llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0);
    llvm::Value *nameConstPtr = builder()->CreateInBoundsGEP(
        nameGlobal->getValueType(), nameGlobal,
        llvm::ArrayRef<llvm::Value *>({zero, zero}), "rtti.type.ptr");
    llvm::Value *match = builder()->CreateCall(
        streq, {namePtr, nameLen, nameConstPtr,
                llvm::ConstantInt::get(i64Ty, typeName.size())});
    size_t count = fields ? metaIt->second.fields.size()
                          : metaIt->second.methods.size();
    result = builder()->CreateSelect(
        match, llvm::ConstantInt::get(i64Ty, count), result, "rtti.count");
  }
  return result;
}

llvm::Value *LLVMCodeGenerator::emitRttiStringAtForView(llvm::Value *view,
                                                        int kind,
                                                        llvm::Value *index) {
  if (!index) {
    return nullptr;
  }
  view = normalizeRttiView(view);
  if (!view) {
    return nullptr;
  }
  llvm::Type *i64Ty = llvm::Type::getInt64Ty(context());
  if (!index->getType()->isIntegerTy()) {
    error("RTTI metadata query index must be an integer");
    return nullptr;
  }
  unsigned indexBits = index->getType()->getIntegerBitWidth();
  if (indexBits < 64) {
    index = builder()->CreateSExt(index, i64Ty, "rtti.index");
  } else if (indexBits > 64) {
    index = builder()->CreateTrunc(index, i64Ty, "rtti.index");
  }
  auto *lvType = llvm::cast<llvm::StructType>(getLiteralViewType());
  llvm::Type *ptrTy = llvm::PointerType::getUnqual(context());
  llvm::Value *emptyView = llvm::UndefValue::get(lvType);
  emptyView = builder()->CreateInsertValue(
      emptyView,
      llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(ptrTy)), 0);
  emptyView = builder()->CreateInsertValue(
      emptyView, llvm::ConstantInt::get(i64Ty, 0), 1);

  llvm::Value *namePtr = builder()->CreateExtractValue(view, {0});
  llvm::Value *nameLen = builder()->CreateExtractValue(view, {1});
  auto *streq = getOrCreateRttiStringEquals();
  llvm::Value *result = emptyView;
  llvm::Value *zero =
      llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0);

  for (const auto &typeName : rttiTypeOrder_) {
    auto metaIt = rttiTypeMetas_.find(typeName);
    if (metaIt == rttiTypeMetas_.end()) {
      continue;
    }
    llvm::GlobalVariable *typeGlobal = getOrCreateRttiNameGlobal(typeName);
    llvm::Value *typePtr = builder()->CreateInBoundsGEP(
        typeGlobal->getValueType(), typeGlobal,
        llvm::ArrayRef<llvm::Value *>({zero, zero}), "rtti.type.ptr");
    llvm::Value *typeMatch = builder()->CreateCall(
        streq, {namePtr, nameLen, typePtr,
                llvm::ConstantInt::get(i64Ty, typeName.size())});

    size_t count = (kind == 1) ? metaIt->second.methods.size()
                               : metaIt->second.fields.size();
    llvm::Value *typeResult = emptyView;
    for (int i = static_cast<int>(count) - 1; i >= 0; --i) {
      const std::string &entryStr =
          kind == 0   ? metaIt->second.fields[i].name
          : kind == 1 ? metaIt->second.methods[i].name
                      : metaIt->second.fields[i].typeName;
      llvm::GlobalVariable *entryGlobal =
          getOrCreateRttiNameGlobal(entryStr);
      llvm::Value *entryPtr = builder()->CreateInBoundsGEP(
          entryGlobal->getValueType(), entryGlobal,
          llvm::ArrayRef<llvm::Value *>({zero, zero}), "rtti.entry.ptr");
      llvm::Value *entryView = llvm::UndefValue::get(lvType);
      entryView = builder()->CreateInsertValue(entryView, entryPtr, 0);
      entryView = builder()->CreateInsertValue(
          entryView, llvm::ConstantInt::get(i64Ty, entryStr.size()), 1);
      llvm::Value *indexMatch = builder()->CreateICmpEQ(
          index, llvm::ConstantInt::get(i64Ty, i));
      typeResult = builder()->CreateSelect(indexMatch, entryView, typeResult);
    }
    result = builder()->CreateSelect(typeMatch, typeResult, result,
                                     "rtti.string.at");
  }
  return result;
}

llvm::Value *LLVMCodeGenerator::emitRttiNameAtForView(llvm::Value *view,
                                                      bool fields,
                                                      llvm::Value *index) {
  return emitRttiStringAtForView(view, fields ? 0 : 1, index);
}

llvm::Value *LLVMCodeGenerator::emitRttiFieldTypeAtForView(llvm::Value *view,
                                                           llvm::Value *index) {
  return emitRttiStringAtForView(view, 2, index);
}

llvm::Value *LLVMCodeGenerator::emitRttiFieldMetricAtForView(
    llvm::Value *view, bool wantSize, llvm::Value *index) {
  if (!index || !index->getType()->isIntegerTy()) {
    error("RTTI field metric query index must be an integer");
    return nullptr;
  }
  view = normalizeRttiView(view);
  if (!view) {
    return nullptr;
  }
  llvm::Type *i64Ty = llvm::Type::getInt64Ty(context());
  if (index->getType()->getIntegerBitWidth() < 64) {
    index = builder()->CreateSExt(index, i64Ty, "rtti.index");
  } else if (index->getType()->getIntegerBitWidth() > 64) {
    index = builder()->CreateTrunc(index, i64Ty, "rtti.index");
  }
  llvm::Value *namePtr = builder()->CreateExtractValue(view, {0});
  llvm::Value *nameLen = builder()->CreateExtractValue(view, {1});
  auto *streq = getOrCreateRttiStringEquals();
  llvm::Value *result = llvm::ConstantInt::get(i64Ty, 0);
  llvm::Value *zero =
      llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0);
  for (const auto &typeName : rttiTypeOrder_) {
    auto metaIt = rttiTypeMetas_.find(typeName);
    if (metaIt == rttiTypeMetas_.end()) {
      continue;
    }
    llvm::GlobalVariable *typeGlobal = getOrCreateRttiNameGlobal(typeName);
    llvm::Value *typePtr = builder()->CreateInBoundsGEP(
        typeGlobal->getValueType(), typeGlobal,
        llvm::ArrayRef<llvm::Value *>({zero, zero}), "rtti.type.ptr");
    llvm::Value *typeMatch = builder()->CreateCall(
        streq, {namePtr, nameLen, typePtr,
                llvm::ConstantInt::get(i64Ty, typeName.size())});
    llvm::Value *typeResult = llvm::ConstantInt::get(i64Ty, 0);
    const auto &fields = metaIt->second.fields;
    for (int i = static_cast<int>(fields.size()) - 1; i >= 0; --i) {
      llvm::Value *indexMatch = builder()->CreateICmpEQ(
          index, llvm::ConstantInt::get(i64Ty, i));
      long long metric = wantSize ? fields[i].size : fields[i].offset;
      typeResult = builder()->CreateSelect(
          indexMatch, llvm::ConstantInt::get(i64Ty, metric), typeResult);
    }
    result = builder()->CreateSelect(typeMatch, typeResult, result,
                                     "rtti.field.metric");
  }
  return result;
}

llvm::Value *
LLVMCodeGenerator::emitRttiMethodParamCountAtForView(llvm::Value *view,
                                                     llvm::Value *index) {
  if (!index || !index->getType()->isIntegerTy()) {
    error("RTTI method_param_count query index must be an integer");
    return nullptr;
  }
  view = normalizeRttiView(view);
  if (!view) {
    return nullptr;
  }
  llvm::Type *i64Ty = llvm::Type::getInt64Ty(context());
  if (index->getType()->getIntegerBitWidth() < 64) {
    index = builder()->CreateSExt(index, i64Ty, "rtti.index");
  } else if (index->getType()->getIntegerBitWidth() > 64) {
    index = builder()->CreateTrunc(index, i64Ty, "rtti.index");
  }
  llvm::Value *namePtr = builder()->CreateExtractValue(view, {0});
  llvm::Value *nameLen = builder()->CreateExtractValue(view, {1});
  auto *streq = getOrCreateRttiStringEquals();
  llvm::Value *result = llvm::ConstantInt::get(i64Ty, 0);
  llvm::Value *zero =
      llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0);
  for (const auto &typeName : rttiTypeOrder_) {
    auto metaIt = rttiTypeMetas_.find(typeName);
    if (metaIt == rttiTypeMetas_.end()) {
      continue;
    }
    llvm::GlobalVariable *typeGlobal = getOrCreateRttiNameGlobal(typeName);
    llvm::Value *typePtr = builder()->CreateInBoundsGEP(
        typeGlobal->getValueType(), typeGlobal,
        llvm::ArrayRef<llvm::Value *>({zero, zero}), "rtti.type.ptr");
    llvm::Value *typeMatch = builder()->CreateCall(
        streq, {namePtr, nameLen, typePtr,
                llvm::ConstantInt::get(i64Ty, typeName.size())});
    llvm::Value *typeResult = llvm::ConstantInt::get(i64Ty, 0);
    const auto &methods = metaIt->second.methods;
    for (int i = static_cast<int>(methods.size()) - 1; i >= 0; --i) {
      llvm::Value *indexMatch = builder()->CreateICmpEQ(
          index, llvm::ConstantInt::get(i64Ty, i));
      typeResult = builder()->CreateSelect(
          indexMatch,
          llvm::ConstantInt::get(i64Ty, methods[i].paramCount), typeResult);
    }
    result = builder()->CreateSelect(typeMatch, typeResult, result,
                                     "rtti.method.param.count");
  }
  return result;
}

llvm::Value *LLVMCodeGenerator::emitRttiFindNameForView(llvm::Value *view,
                                                        bool fields,
                                                        llvm::Value *nameView) {
  if (!nameView) {
    return nullptr;
  }
  view = normalizeRttiView(view);
  if (!view) {
    return nullptr;
  }
  llvm::Type *i64Ty = llvm::Type::getInt64Ty(context());
  auto *lvType = llvm::cast<llvm::StructType>(getLiteralViewType());
  if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(nameView)) {
    if (!alloca->getAllocatedType()->isStructTy()) {
      error("RTTI name query argument is not a literalview struct");
      return nullptr;
    }
    nameView =
        builder()->CreateLoad(alloca->getAllocatedType(), alloca,
                              "rtti.arg.view.load");
  }
  if (!nameView->getType()->isStructTy()) {
    if (!nameView->getType()->isPointerTy()) {
      error("RTTI name query argument must be literalview or string");
      return nullptr;
    }
    llvm::FunctionCallee strlenFn = module()->getOrInsertFunction(
        "strlen", llvm::FunctionType::get(i64Ty, {nameView->getType()}, false));
    llvm::Value *len =
        builder()->CreateCall(strlenFn, {nameView}, "rtti.arg.strlen");
    llvm::Value *materialized = llvm::UndefValue::get(lvType);
    materialized = builder()->CreateInsertValue(materialized, nameView, 0);
    materialized = builder()->CreateInsertValue(materialized, len, 1);
    nameView = materialized;
  }
  if (!nameView->getType()->isStructTy() ||
      nameView->getType()->getStructNumElements() != 2) {
    error("RTTI name query argument is not a {ptr, len} value");
    return nullptr;
  }
  llvm::Value *queryPtr = builder()->CreateExtractValue(nameView, {0});
  llvm::Value *queryLen = builder()->CreateExtractValue(nameView, {1});
  llvm::Value *namePtr = builder()->CreateExtractValue(view, {0});
  llvm::Value *nameLen = builder()->CreateExtractValue(view, {1});
  auto *streq = getOrCreateRttiStringEquals();
  llvm::Value *result = llvm::ConstantInt::get(i64Ty, -1);
  llvm::Value *zero =
      llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0);
  for (const auto &typeName : rttiTypeOrder_) {
    auto metaIt = rttiTypeMetas_.find(typeName);
    if (metaIt == rttiTypeMetas_.end()) {
      continue;
    }
    llvm::GlobalVariable *typeGlobal = getOrCreateRttiNameGlobal(typeName);
    llvm::Value *typePtr = builder()->CreateInBoundsGEP(
        typeGlobal->getValueType(), typeGlobal,
        llvm::ArrayRef<llvm::Value *>({zero, zero}), "rtti.type.ptr");
    llvm::Value *typeMatch = builder()->CreateCall(
        streq, {namePtr, nameLen, typePtr,
                llvm::ConstantInt::get(i64Ty, typeName.size())});
    llvm::Value *typeResult = llvm::ConstantInt::get(i64Ty, -1);
    size_t count = fields ? metaIt->second.fields.size()
                          : metaIt->second.methods.size();
    for (int i = static_cast<int>(count) - 1; i >= 0; --i) {
      const std::string &entryStr =
          fields ? metaIt->second.fields[i].name
                 : metaIt->second.methods[i].name;
      llvm::GlobalVariable *entryGlobal =
          getOrCreateRttiNameGlobal(entryStr);
      llvm::Value *entryPtr = builder()->CreateInBoundsGEP(
          entryGlobal->getValueType(), entryGlobal,
          llvm::ArrayRef<llvm::Value *>({zero, zero}), "rtti.entry.ptr");
      llvm::Value *entryMatch = builder()->CreateCall(
          streq, {entryPtr, llvm::ConstantInt::get(i64Ty, entryStr.size()),
                  queryPtr, queryLen});
      typeResult = builder()->CreateSelect(
          entryMatch, llvm::ConstantInt::get(i64Ty, i), typeResult);
    }
    result = builder()->CreateSelect(typeMatch, typeResult, result,
                                     "rtti.find.name");
  }
  return result;
}

// 生成 lambda 表达式
llvm::Value *LLVMCodeGenerator::generateLambdaExpr(
    std::unique_ptr<ast::LambdaExpr> lambdaExpr) {
  static int lambdaCounter = 0;
  std::string funcName = "__lambda_" + std::to_string(lambdaCounter++);

  std::shared_ptr<types::FunctionType> fnSemanticType;
  if (semanticModel_) {
    if (auto exprType = getExpressionSemanticType(lambdaExpr.get())) {
      for (int depth = 0; exprType && depth < 4; ++depth) {
        if (auto fn = std::dynamic_pointer_cast<types::FunctionType>(exprType)) {
          fnSemanticType = fn;
          break;
        }
        if (auto ro = std::dynamic_pointer_cast<types::ReadonlyType>(exprType)) {
          exprType = ro->getBaseType();
        } else if (auto ref =
                       std::dynamic_pointer_cast<types::ReferenceType>(exprType)) {
          exprType = ref->getBaseType();
        } else if (auto ptr =
                       std::dynamic_pointer_cast<types::PointerType>(exprType)) {
          exprType = ptr->getPointeeType();
        } else {
          break;
        }
      }
    }
  }

  std::vector<llvm::Type *> paramTypes;
  if (fnSemanticType) {
    for (const auto &paramType : fnSemanticType->getParameterTypes()) {
      llvm::Type *lowered = lowerSemanticType(paramType);
      if (!lowered) {
        error("Unsupported lambda parameter type: " + paramType->toString(),
              lambdaExpr.get());
        return nullptr;
      }
      paramTypes.push_back(lowered);
    }
  } else {
    for (auto &paramNode : lambdaExpr->params) {
      if (auto *param = dynamic_cast<ast::Parameter *>(paramNode.get())) {
        if (param->type) {
          llvm::Type *pt = generateType(param->type.get());
          if (pt) {
            paramTypes.push_back(pt);
          }
        }
      }
    }
  }

  llvm::Type *returnType = nullptr;
  if (fnSemanticType) {
    returnType = lowerSemanticType(fnSemanticType->getReturnType());
  }
  if (!returnType) {
    returnType = llvm::Type::getInt32Ty(context());
  }

  llvm::Type *ptrTy = llvm::PointerType::getUnqual(context());
  std::vector<llvm::Type *> envFieldTypes;
  for (auto &capture : lambdaExpr->captures) {
    if (!capture.resolvedType) {
      error("Missing semantic type for lambda capture: " + capture.name,
            lambdaExpr.get());
      return nullptr;
    }
    llvm::Type *capTy = lowerSemanticType(capture.resolvedType);
    if (!capTy) {
      error("Unsupported lambda capture type: " +
                capture.resolvedType->toString(),
            lambdaExpr.get());
      return nullptr;
    }
    envFieldTypes.push_back(capture.byRef ? ptrTy : capTy);
  }
  llvm::StructType *envStructTy =
      envFieldTypes.empty()
          ? nullptr
          : llvm::StructType::get(context(), envFieldTypes);

  // 捕获环境在闭包创建点求值：按值捕获复制当前值，按引用捕获保存外层存储地址。
  // 环境放在堆上以支持 lambda 逃逸出当前栈帧（当前无闭包析构/free 机制）。
  llvm::Value *envPtr =
      llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(ptrTy));
  if (envStructTy) {
    llvm::FunctionCallee mallocFn = module()->getOrInsertFunction(
        "malloc", llvm::FunctionType::get(
                      ptrTy, {llvm::Type::getInt64Ty(context())}, false));
    llvm::Value *envSize = llvm::ConstantExpr::getSizeOf(envStructTy);
    if (!envSize) {
      error("Cannot compute lambda capture environment size", lambdaExpr.get());
      return nullptr;
    }
    envPtr = builder()->CreateCall(mallocFn, {envSize}, "lambda.env");
    for (size_t i = 0; i < lambdaExpr->captures.size(); ++i) {
      const auto &capture = lambdaExpr->captures[i];
      llvm::Value *fieldPtr = builder()->CreateStructGEP(
          envStructTy, envPtr, static_cast<unsigned>(i),
          capture.name + ".env.slot");
      if (capture.byRef) {
        llvm::Value *outerPtr = nullptr;
        if (referenceValues_.count(capture.name)) {
          outerPtr = getReferencePointer(capture.name);
        } else if (auto valueIt = namedValues_.find(capture.name);
                   valueIt != namedValues_.end()) {
          outerPtr = valueIt->second;
        } else if (auto *global =
                       module()->getNamedGlobal(capture.name)) {
          outerPtr = global;
        }
        if (!outerPtr) {
          error("Cannot capture non-local variable by reference: " +
                    capture.name,
                lambdaExpr.get());
          return nullptr;
        }
        builder()->CreateStore(outerPtr, fieldPtr);
        continue;
      }
      llvm::Type *capTy = envFieldTypes[i];
      llvm::Value *capturedValue = nullptr;
      if (capture.isMove) {
        auto valueIt = namedValues_.find(capture.name);
        if (valueIt == namedValues_.end() ||
            !llvm::isa<llvm::AllocaInst>(valueIt->second)) {
          error("Move capture operand is not a local variable: " +
                    capture.name,
                lambdaExpr.get());
          return nullptr;
        }
        llvm::Value *storage = valueIt->second;
        // 所有权转移到闭包环境：关闭源变量的自动析构标志。
        for (auto &entry : destructorEntries_) {
          if (entry.storage == storage && entry.flag) {
            builder()->CreateStore(llvm::ConstantInt::getFalse(context()),
                                   entry.flag);
          }
        }
      }
      if (referenceValues_.count(capture.name)) {
        llvm::Value *ptr = getReferencePointer(capture.name);
        capturedValue = builder()->CreateLoad(capTy, ptr,
                                              capture.name + ".cap.load");
      } else if (auto valueIt = namedValues_.find(capture.name);
                 valueIt != namedValues_.end()) {
        if (auto *alloca =
                llvm::dyn_cast<llvm::AllocaInst>(valueIt->second)) {
          if (alloca->getAllocatedType() == capTy) {
            capturedValue = builder()->CreateLoad(
                capTy, alloca, capture.name + ".cap.load");
          }
        }
      } else if (auto *global = module()->getNamedGlobal(capture.name)) {
        capturedValue = builder()->CreateLoad(
            capTy, global, capture.name + ".cap.load");
      }
      if (!capturedValue) {
        error("Cannot capture variable by value: " + capture.name,
              lambdaExpr.get());
        return nullptr;
      }
      builder()->CreateStore(capturedValue, fieldPtr);
    }
  }

  // 统一闭包 ABI：所有 lambda/thunk 首参都是隐藏 env 指针。
  std::vector<llvm::Type *> abiParamTypes;
  abiParamTypes.push_back(ptrTy);
  abiParamTypes.insert(abiParamTypes.end(), paramTypes.begin(),
                       paramTypes.end());
  llvm::FunctionType *funcType =
      llvm::FunctionType::get(returnType, abiParamTypes, false);
  llvm::Function *func = llvm::Function::Create(
      funcType, llvm::Function::InternalLinkage, funcName, module());

  // 生成 lambda 函数体前保存外层函数生成状态；lambda 是独立函数，不能被
  // 外层局部变量表/析构表污染，也不能把指令继续插到 lambda 的 BasicBlock 中。
  auto *savedBlock = builder()->GetInsertBlock();
  auto savedNamedValues = namedValues_;
  auto savedReferenceValues = referenceValues_;
  auto savedDestructorEntries = destructorEntries_;
  auto savedExceptionHandlers = exceptionHandlerStack_;
  auto *savedReturnSlot = returnSlot_;
  auto *savedReturnCleanupBB = returnCleanupBB_;
  auto *savedReturnExitBB = returnExitBB_;
  bool savedReturnCleanupNeeded = returnCleanupNeeded_;
  auto *savedReturnCleanupOwner = returnCleanupOwner_;
  auto *savedSretPtr = currentSretPtr_;
  auto *savedSretType = currentSretType_;
  auto prevFunction = currentFunction_;
  currentFunction_ = func;

  llvm::BasicBlock *entryBB =
      llvm::BasicBlock::Create(context(), "entry", func);
  builder()->SetInsertPoint(entryBB);

  namedValues_.clear();
  referenceValues_.clear();
  destructorEntries_.clear();
  exceptionHandlerStack_.clear();
  returnSlot_ = nullptr;
  returnCleanupBB_ = nullptr;
  returnExitBB_ = nullptr;
  returnCleanupNeeded_ = false;
  returnCleanupOwner_ = nullptr;
  currentSretPtr_ = nullptr;
  currentSretType_ = nullptr;

  llvm::Value *envArg = nullptr;
  auto hiddenArgIt = func->args().begin();
  if (hiddenArgIt != func->args().end()) {
    envArg = &*hiddenArgIt;
  }
  if (envStructTy && envArg) {
    for (size_t i = 0; i < lambdaExpr->captures.size(); ++i) {
      const auto &capture = lambdaExpr->captures[i];
      llvm::Value *fieldPtr = builder()->CreateStructGEP(
          envStructTy, envArg, static_cast<unsigned>(i),
          capture.name + ".env.arg");
      if (capture.byRef) {
        llvm::Value *ptrValue = builder()->CreateLoad(
            ptrTy, fieldPtr, capture.name + ".ref.load");
        auto *slot = builder()->CreateAlloca(ptrTy, nullptr,
                                             capture.name + ".refslot");
        builder()->CreateStore(ptrValue, slot);
        namedValues_[capture.name] = slot;
        referenceValues_.insert(capture.name);
      } else {
        llvm::Type *capTy = envFieldTypes[i];
        llvm::Value *value = builder()->CreateLoad(
            capTy, fieldPtr, capture.name + ".val.load");
        auto *local = builder()->CreateAlloca(capTy, nullptr,
                                              capture.name + ".local");
        builder()->CreateStore(value, local);
        namedValues_[capture.name] = local;
      }
    }
  }

  auto paramArgIt = func->args().begin();
  if (paramArgIt != func->args().end()) {
    ++paramArgIt; // skip hidden env arg
  }
  size_t paramIndex = 0;
  for (; paramArgIt != func->args().end() &&
         paramIndex < lambdaExpr->params.size();
       ++paramArgIt, ++paramIndex) {
    if (auto *param =
            dynamic_cast<ast::Parameter *>(
                lambdaExpr->params[paramIndex].get())) {
      paramArgIt->setName(param->name);
      llvm::AllocaInst *alloca = builder()->CreateAlloca(
          paramArgIt->getType(), nullptr, param->name);
      builder()->CreateStore(&*paramArgIt, alloca);
      namedValues_[param->name] = alloca;
    }
  }

  auto restoreOuterState = [&]() {
    currentFunction_ = prevFunction;
    namedValues_ = std::move(savedNamedValues);
    referenceValues_ = std::move(savedReferenceValues);
    destructorEntries_ = std::move(savedDestructorEntries);
    exceptionHandlerStack_ = std::move(savedExceptionHandlers);
    returnSlot_ = savedReturnSlot;
    returnCleanupBB_ = savedReturnCleanupBB;
    returnExitBB_ = savedReturnExitBB;
    returnCleanupNeeded_ = savedReturnCleanupNeeded;
    returnCleanupOwner_ = savedReturnCleanupOwner;
    currentSretPtr_ = savedSretPtr;
    currentSretType_ = savedSretType;
    if (savedBlock) {
      builder()->SetInsertPoint(savedBlock);
    }
  };

  auto emitDefaultReturn = [&]() {
    if (returnType->isVoidTy()) {
      builder()->CreateRetVoid();
    } else if (returnType->isIntegerTy() || returnType->isFloatingPointTy() ||
               returnType->isPointerTy()) {
      builder()->CreateRet(llvm::Constant::getNullValue(returnType));
    } else {
      builder()->CreateRet(llvm::UndefValue::get(returnType));
    }
  };

  if (auto *stmt = lambdaExpr->body.get()) {
    if (auto *exprStmt = dynamic_cast<ast::ExprStmt *>(stmt)) {
      llvm::Value *retVal = nullptr;
      if (exprStmt->expr) {
        retVal = generateExpression(cloneExpression(exprStmt->expr.get()));
      }
      if (!retVal) {
        error("Failed to generate lambda expression body", lambdaExpr.get());
        restoreOuterState();
        return nullptr;
      }
      if (returnType->isVoidTy()) {
        builder()->CreateRetVoid();
      } else {
        if (retVal->getType() != returnType) {
          bool retScalar = retVal->getType()->isIntegerTy() ||
                           retVal->getType()->isFloatingPointTy();
          bool expectScalar = returnType->isIntegerTy() ||
                              returnType->isFloatingPointTy();
          if (retScalar && expectScalar) {
            retVal = coerceScalarNumericType(retVal, returnType, *builder(),
                                             "lambda.ret.cast");
          }
        }
        if (retVal->getType() != returnType) {
          error("Lambda return value type mismatch", lambdaExpr.get());
          restoreOuterState();
          return nullptr;
        }
        builder()->CreateRet(retVal);
      }
    } else {
      generateStatement(std::unique_ptr<ast::Statement>(
          static_cast<ast::Statement *>(lambdaExpr->body.release())));
      for (auto &block : *func) {
        if (!block.getTerminator()) {
          builder()->SetInsertPoint(&block);
          emitDefaultReturn();
        }
      }
    }
  } else {
    emitDefaultReturn();
  }

  restoreOuterState();

  llvm::Value *fnValue = func;
  if (fnValue->getType() != ptrTy) {
    fnValue = builder()->CreatePointerCast(fnValue, ptrTy,
                                           funcName + "_fnptr");
  }
  auto *closureTy = typeLowering_.getOrCreateClosureType();
  llvm::Value *closure = llvm::UndefValue::get(closureTy);
  closure = builder()->CreateInsertValue(closure, fnValue, 0,
                                         funcName + "_fn");
  closure = builder()->CreateInsertValue(closure, envPtr, 1,
                                         funcName + "_env");
  return closure;
}

// 生成反射表达式
llvm::Value *LLVMCodeGenerator::generateReflectionExpr(
    std::unique_ptr<ast::ReflectionExpr> reflectionExpr) {
  warning("Reflection expression not implemented");
  return nullptr;
}

// 生成条件表达式 (?:)
llvm::Value *LLVMCodeGenerator::generateConditionalExpr(
    std::unique_ptr<ast::ConditionalExpr> condExpr) {
  llvm::Function *func = builder()->GetInsertBlock()->getParent();
  llvm::Value *cond = generateExpression(std::move(condExpr->condition));
  if (!cond) return nullptr;
  cond = toBoolean(builder(), cond, "ifcond");

  llvm::BasicBlock *thenBB =
      llvm::BasicBlock::Create(context(), "condthen", func);
  llvm::BasicBlock *elseBB = llvm::BasicBlock::Create(context(), "condelse");
  llvm::BasicBlock *mergeBB = llvm::BasicBlock::Create(context(), "condmerge");

  builder()->CreateCondBr(cond, thenBB, elseBB);

  builder()->SetInsertPoint(thenBB);
  llvm::Value *thenVal = generateExpression(std::move(condExpr->thenExpr));
  if (!thenVal) return nullptr;
  builder()->CreateBr(mergeBB);
  thenBB = builder()->GetInsertBlock();

  func->insert(func->end(), elseBB);
  builder()->SetInsertPoint(elseBB);
  llvm::Value *elseVal = generateExpression(std::move(condExpr->elseExpr));
  if (!elseVal) return nullptr;
  builder()->CreateBr(mergeBB);
  elseBB = builder()->GetInsertBlock();

  func->insert(func->end(), mergeBB);
  builder()->SetInsertPoint(mergeBB);

  llvm::PHINode *phi = builder()->CreatePHI(thenVal->getType(), 2, "condphi");
  phi->addIncoming(thenVal, thenBB);
  phi->addIncoming(elseVal, elseBB);
  return phi;
}

// 生成 is 类型检查表达式
llvm::Value *LLVMCodeGenerator::generateTypeIsExpr(
    std::unique_ptr<ast::TypeIsExpr> typeIsExpr) {
  // 编译期求值：检查类型是否匹配
  // 简化实现：总是返回 true（后续可扩展为实际类型检查）
  return llvm::ConstantInt::getTrue(context());
}

// 生成 as 安全转换表达式。
static bool isUnsignedCastPrimitive(types::PrimitiveType::Kind kind) {
  using Kind = types::PrimitiveType::Kind;
  return kind == Kind::Byte || kind == Kind::UShort || kind == Kind::UInt ||
         kind == Kind::ULong || kind == Kind::Bool;
}

// 生成 as 安全转换表达式。
static bool isCastScalarPrimitive(const std::shared_ptr<types::PrimitiveType> &p) {
  if (!p) {
    return false;
  }
  using Kind = types::PrimitiveType::Kind;
  auto kind = p->getKind();
  if (kind == Kind::Void) {
    return false;
  }
  return p->isInteger() || p->isFloatingPoint() || kind == Kind::Bool;
}

llvm::Value *LLVMCodeGenerator::generateCastExpr(
    std::unique_ptr<ast::CastExpr> castExpr) {
  auto resultType = getExpressionSemanticType(castExpr.get());
  std::shared_ptr<types::Type> operandType;
  if (castExpr && castExpr->expr) {
    operandType = getExpressionSemanticType(castExpr->expr.get());
  }
  if (!resultType || !operandType) {
    error("Missing semantic type for 'as' cast", castExpr.get());
    return nullptr;
  }

  // byte 切片 as string：直接作为视图返回 {ptr, len}，不复制到当前函数
  // 的临时栈缓冲，这样 result() 等函数返回的 string 视图仍然指向原存储。
  auto dstCls = std::dynamic_pointer_cast<types::ClassType>(resultType);
  if (auto srcSlice = std::dynamic_pointer_cast<types::SliceType>(
          types::unwrapReadonly(operandType));
      dstCls && dstCls->getName() == "string" && srcSlice && castExpr->expr) {
    auto elem = types::unwrapReadonly(srcSlice->getElementType());
    auto *prim = dynamic_cast<types::PrimitiveType *>(elem.get());
    if (prim && prim->getKind() == types::PrimitiveType::Kind::Byte) {
      llvm::Value *sliceValue = generateExpression(std::move(castExpr->expr));
      if (!sliceValue) {
        return nullptr;
      }
      if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(sliceValue)) {
        if (alloca->getAllocatedType()->isStructTy()) {
          sliceValue = builder()->CreateLoad(alloca->getAllocatedType(),
                                             alloca, "as.str.slice.load");
        }
      }
      if (!sliceValue->getType()->isStructTy() ||
          sliceValue->getType()->getStructNumElements() != 2) {
        error("Unexpected byte slice representation in string conversion",
              castExpr.get());
        return nullptr;
      }
      llvm::Value *ptr =
          builder()->CreateExtractValue(sliceValue, {0}, "as.str.view.ptr");
      llvm::Value *len =
          builder()->CreateExtractValue(sliceValue, {1}, "as.str.view.len");
      if (!len->getType()->isIntegerTy(64)) {
        len = builder()->CreateIntCast(len,
                                       llvm::Type::getInt64Ty(context()), false,
                                       "as.str.view.len64");
      }
      llvm::Type *literalViewType = getLiteralViewType();
      llvm::Value *literalView = llvm::UndefValue::get(literalViewType);
      literalView = builder()->CreateInsertValue(literalView, ptr, 0,
                                                  "as.str.view.ptr.insert");
      literalView = builder()->CreateInsertValue(literalView, len, 1,
                                                  "as.str.view.len.insert");
      return literalView;
    }
  }

  // 标量/literalview/byte 视图 as string：复用字符串插值的格式化与字节
  // 拼接路径，把结果从 byte![] 切片表示转换成 literalview {ptr, len}。
  if (dstCls && dstCls->getName() == "string" && castExpr->expr &&
      operandType->toString() != resultType->toString()) {
    std::vector<std::unique_ptr<ast::Expression>> syntheticArgs;
    syntheticArgs.push_back(std::move(castExpr->expr));
    auto syntheticCall = std::make_unique<ast::CallExpr>(
        std::make_unique<ast::Identifier>("__c_hat_interp"),
        std::move(syntheticArgs));
    llvm::Value *sliceValue =
        generateInterpolationExpr(syntheticCall.get());
    if (!sliceValue) {
      return nullptr;
    }
    if (!sliceValue->getType()->isStructTy() ||
        sliceValue->getType()->getStructNumElements() != 2) {
      error("Unexpected string conversion result representation",
            castExpr.get());
      return nullptr;
    }
    llvm::Value *ptr =
        builder()->CreateExtractValue(sliceValue, {0}, "as.str.ptr");
    llvm::Value *len =
        builder()->CreateExtractValue(sliceValue, {1}, "as.str.len");
    llvm::Type *literalViewType = getLiteralViewType();
    if (!literalViewType || !literalViewType->isStructTy()) {
      error("Missing literalview LLVM type for string conversion",
            castExpr.get());
      return nullptr;
    }
    llvm::Value *literalView = llvm::UndefValue::get(literalViewType);
    literalView = builder()->CreateInsertValue(literalView, ptr, 0,
                                                "as.str.ptr.insert");
    literalView = builder()->CreateInsertValue(literalView, len, 1,
                                                "as.str.len.insert");
    return literalView;
  }

  llvm::Value *value = generateExpression(std::move(castExpr->expr));
  if (!value) {
    return nullptr;
  }

  llvm::Type *ptrType = llvm::PointerType::getUnqual(context());
  llvm::Value *nullPtr =
      llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(ptrType));

  // 同类型转换（含 bare class 目标归一化成 Class^ 后与源同型）：no-op。
  if (operandType->toString() == resultType->toString()) {
    return value;
  }

  // 标量数值转换：整数/浮点/char/bool 之间使用 LLVM 转换指令。
  auto srcPrim = std::dynamic_pointer_cast<types::PrimitiveType>(operandType);
  auto dstPrim = std::dynamic_pointer_cast<types::PrimitiveType>(resultType);
  if (isCastScalarPrimitive(srcPrim) && isCastScalarPrimitive(dstPrim)) {
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value)) {
      if (alloca->getAllocatedType()->isIntegerTy() ||
          alloca->getAllocatedType()->isFloatingPointTy()) {
        value = builder()->CreateLoad(alloca->getAllocatedType(), value,
                                      "as.scalar.load");
      }
    }
    llvm::Type *dstLLVM = lowerSemanticType(resultType);
    llvm::Type *srcLLVM = value->getType();
    if (!dstLLVM || dstLLVM == srcLLVM) {
      return value;
    }
    bool srcFloat = srcLLVM->isFloatingPointTy();
    bool dstFloat = dstLLVM->isFloatingPointTy();
    bool srcUnsigned = isUnsignedCastPrimitive(srcPrim->getKind());
    bool dstUnsigned = isUnsignedCastPrimitive(dstPrim->getKind());
    if (dstFloat) {
      if (srcFloat) {
        unsigned srcBits = srcLLVM->getPrimitiveSizeInBits();
        unsigned dstBits = dstLLVM->getPrimitiveSizeInBits();
        if (dstBits > srcBits) {
          return builder()->CreateFPExt(value, dstLLVM, "as.fpext");
        }
        if (dstBits < srcBits) {
          return builder()->CreateFPTrunc(value, dstLLVM, "as.fptrunc");
        }
        return value;
      }
      if (srcLLVM->isIntegerTy(1)) {
        value = builder()->CreateZExt(
            value, llvm::Type::getInt32Ty(context()), "as.bool.zext");
        return builder()->CreateUIToFP(value, dstLLVM, "as.uitofp");
      }
      return srcUnsigned ? builder()->CreateUIToFP(value, dstLLVM, "as.uitofp")
                         : builder()->CreateSIToFP(value, dstLLVM, "as.sitofp");
    }
    if (srcFloat) {
      if (dstLLVM->isIntegerTy(1)) {
        llvm::Type *i32 = llvm::Type::getInt32Ty(context());
        llvm::Value *tmp = dstUnsigned
                               ? builder()->CreateFPToUI(value, i32, "as.fptoui")
                               : builder()->CreateFPToSI(value, i32, "as.fptosi");
        return builder()->CreateICmpNE(
            tmp, llvm::ConstantInt::get(i32, 0), "as.fp2bool");
      }
      return dstUnsigned
                 ? builder()->CreateFPToUI(value, dstLLVM, "as.fptoui")
                 : builder()->CreateFPToSI(value, dstLLVM, "as.fptosi");
    }
    if (dstLLVM->isIntegerTy(1)) {
      if (srcLLVM->isIntegerTy(1)) {
        return value;
      }
      return builder()->CreateICmpNE(
          value, llvm::ConstantInt::get(srcLLVM, 0), "as.int2bool");
    }
    if (srcLLVM->isIntegerTy(1)) {
      return builder()->CreateZExt(value, dstLLVM, "as.bool.zext");
    }
    return builder()->CreateIntCast(value, dstLLVM, !srcUnsigned, "as.int");
  }

  // 1) literalview as byte![] / byte!^
  if (operandType->isLiteralView()) {
    if (resultType->isSlice()) {
      llvm::Type *sliceType = lowerSemanticType(resultType);
      if (!sliceType || !sliceType->isStructTy()) {
        error("Failed to lower slice type in 'as' cast", castExpr.get());
        return nullptr;
      }
      if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value)) {
        if (alloca->getAllocatedType()->isPointerTy()) {
          value = builder()->CreateLoad(ptrType, alloca, "as.litview.load");
        }
      }
      if (!value->getType()->isPointerTy()) {
        error("Expected literalview pointer in 'as' cast", castExpr.get());
        return nullptr;
      }
      llvm::FunctionCallee strlenFn = module()->getOrInsertFunction(
          "strlen",
          llvm::FunctionType::get(llvm::Type::getInt64Ty(context()),
                                  {ptrType}, false));
      llvm::Value *len =
          builder()->CreateCall(strlenFn, {value}, "as.strlen");
      llvm::Value *sliceValue = llvm::UndefValue::get(sliceType);
      sliceValue = builder()->CreateInsertValue(sliceValue, value, 0,
                                                "as.slice.ptr");
      return builder()->CreateInsertValue(sliceValue, len, 1,
                                          "as.slice.len");
    }
    // literalview as byte!^：直接返回裸指针。
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value)) {
      if (alloca->getAllocatedType()->isPointerTy()) {
        value = builder()->CreateLoad(ptrType, alloca, "as.litptr.load");
      }
    }
    return value;
  }

  auto srcClassPtr = std::dynamic_pointer_cast<types::ClassType>(
      [&]() -> std::shared_ptr<types::Type> {
        auto ptr =
            std::dynamic_pointer_cast<types::PointerType>(operandType);
        if (!ptr) {
          return nullptr;
        }
        auto pointee = types::unwrapReadonly(ptr->getPointeeType());
        auto cls = std::dynamic_pointer_cast<types::ClassType>(pointee);
        if (cls && cls->getName() == "string") {
          return nullptr;
        }
        return cls;
      }());
  auto srcIfacePtr = [&]() -> std::shared_ptr<types::InterfaceType> {
    auto ptr = std::dynamic_pointer_cast<types::PointerType>(operandType);
    if (!ptr) {
      return nullptr;
    }
    auto pointee = types::unwrapReadonly(ptr->getPointeeType());
    return std::dynamic_pointer_cast<types::InterfaceType>(pointee);
  }();
  auto srcIfaceVal =
      std::dynamic_pointer_cast<types::InterfaceType>(operandType);

  // 规范化运行期值：raw 对象指针去掉 alloca 包装；fat 接口值从 alloca load。
  auto normalizeRawPointer = [&]() {
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value)) {
      if (alloca->getAllocatedType()->isPointerTy()) {
        value = builder()->CreateLoad(ptrType, alloca, "as.ptr.load");
      }
    }
  };

  auto isTargetOrDerived = [&](const std::string &targetName,
                               const std::string &candidate) {
    std::string current = candidate;
    std::unordered_set<std::string> seen;
    while (!current.empty() && seen.insert(current).second) {
      if (current == targetName) {
        return true;
      }
      if (interfaceNames_.count(current) > 0) {
        return false;
      }
      auto baseIt = classBaseNames_.find(current);
      if (baseIt == classBaseNames_.end()) {
        return false;
      }
      current = baseIt->second;
    }
    return false;
  };

  // 运行期 vtable 检查：dataPtr 来自对象指针或接口 fat 值；tablePtr 为
  // 已知接口 vtable 时直接使用，否则从对象首字段加载。
  auto emitCheckedClassCast = [&](llvm::Value *dataPtr, llvm::Value *tablePtr,
                                  const std::string &targetName) {
    if (!dataPtr || !dataPtr->getType()->isPointerTy()) {
      error("Invalid operand in 'as' cast to " + targetName,
            castExpr.get());
      return static_cast<llvm::Value *>(nullPtr);
    }
    std::vector<llvm::GlobalVariable *> candidates;
    for (const auto &[clsName, vtable] : vtables_) {
      if (isTargetOrDerived(targetName, clsName)) {
        candidates.push_back(vtable);
      }
    }
    if (candidates.empty()) {
      error("No runtime type information available for target class: " +
                targetName,
            castExpr.get());
      return static_cast<llvm::Value *>(nullPtr);
    }
    llvm::Function *func = builder()->GetInsertBlock()->getParent();
    llvm::BasicBlock *entryBB = builder()->GetInsertBlock();
    llvm::BasicBlock *checkBB =
        llvm::BasicBlock::Create(context(), "as.check", func);
    llvm::BasicBlock *doneBB =
        llvm::BasicBlock::Create(context(), "as.done");
    llvm::Value *isNull =
        builder()->CreateICmpEQ(dataPtr, nullPtr, "as.isnull");
    builder()->CreateCondBr(isNull, doneBB, checkBB);

    builder()->SetInsertPoint(checkBB);
    llvm::Value *vptr = tablePtr;
    if (!vptr) {
      vptr = builder()->CreateLoad(ptrType, dataPtr, "as.vptr");
    }
    llvm::Value *matched = nullptr;
    for (auto *vtable : candidates) {
      llvm::Value *candidate =
          builder()->CreateBitCast(vtable, ptrType, "as.candidate");
      llvm::Value *eq =
          builder()->CreateICmpEQ(vptr, candidate, "as.vtable.eq");
      matched = matched ? builder()->CreateOr(matched, eq, "as.vtable.match")
                        : eq;
    }
    llvm::Value *castResult = builder()->CreateSelect(
        matched, dataPtr, nullPtr, "as.result.value");
    builder()->CreateBr(doneBB);

    func->insert(func->end(), doneBB);
    builder()->SetInsertPoint(doneBB);
    llvm::PHINode *phi =
        builder()->CreatePHI(ptrType, 2, "as.result");
    phi->addIncoming(nullPtr, entryBB);
    phi->addIncoming(castResult, checkBB);
    return static_cast<llvm::Value *>(phi);
  };

  // 2) 目标为类指针（bare class 目标语义类型为 Class^）。
  std::shared_ptr<types::ClassType> dstClass;
  if (auto *cls = dynamic_cast<types::ClassType *>(resultType.get())) {
    if (cls->getName() != "string") {
      dstClass = std::dynamic_pointer_cast<types::ClassType>(resultType);
    }
  } else if (auto *ptr =
                 dynamic_cast<types::PointerType *>(resultType.get())) {
    auto pointee = types::unwrapReadonly(ptr->getPointeeType());
    dstClass = std::dynamic_pointer_cast<types::ClassType>(pointee);
  }
  if (dstClass) {
    if (srcClassPtr) {
      if (srcClassPtr->getName() == dstClass->getName() ||
          srcClassPtr->isSubtypeOf(*dstClass)) {
        normalizeRawPointer();
        return value;
      }
      normalizeRawPointer();
      return emitCheckedClassCast(value, nullptr, dstClass->getName());
    }
    if (srcIfaceVal) {
      llvm::Type *fatType = lowerSemanticType(operandType);
      if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value)) {
        llvm::Type *allocated = alloca->getAllocatedType();
        if (allocated->isStructTy()) {
          value = builder()->CreateLoad(allocated, alloca, "as.fat.load");
        }
      }
      if (fatType && value->getType()->isStructTy()) {
        llvm::Value *dataPtr =
            builder()->CreateExtractValue(value, 0, "as.iface.data");
        llvm::Value *vptr =
            builder()->CreateExtractValue(value, 1, "as.iface.vptr");
        return emitCheckedClassCast(dataPtr, vptr, dstClass->getName());
      }
      error("Expected interface value in 'as' cast", castExpr.get());
      return nullptr;
    }
    if (srcIfacePtr) {
      normalizeRawPointer();
      return emitCheckedClassCast(value, nullptr, dstClass->getName());
    }
    error("Unsupported 'as' cast to class " + dstClass->getName(),
          castExpr.get());
    return nullptr;
  }

  // 3) 目标为接口：fat 接口值或接口指针（底层就是对象指针）。
  std::shared_ptr<types::InterfaceType> dstIface;
  bool dstIsFat = false;
  if (auto *iface = dynamic_cast<types::InterfaceType *>(resultType.get())) {
    (void)iface;
    dstIface = std::dynamic_pointer_cast<types::InterfaceType>(resultType);
    dstIsFat = true;
  } else if (auto *ptr =
                 dynamic_cast<types::PointerType *>(resultType.get())) {
    auto pointee = types::unwrapReadonly(ptr->getPointeeType());
    dstIface = std::dynamic_pointer_cast<types::InterfaceType>(pointee);
  }
  if (dstIface) {
    if (srcIfaceVal) {
      llvm::Type *srcFatType = lowerSemanticType(operandType);
      if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value)) {
        llvm::Type *allocated = alloca->getAllocatedType();
        if (allocated->isStructTy()) {
          value = builder()->CreateLoad(allocated, alloca, "as.fat.load");
        }
      }
      if (!srcFatType || !value->getType()->isStructTy()) {
        error("Expected interface value in 'as' cast", castExpr.get());
        return nullptr;
      }
      llvm::Value *dataPtr =
          builder()->CreateExtractValue(value, 0, "as.iface.data");
      llvm::Value *vptr =
          builder()->CreateExtractValue(value, 1, "as.iface.vptr");
      if (!dstIsFat) {
        // 接口指针在运行期就是对象指针。
        return dataPtr;
      }
      llvm::Type *dstFatType = lowerSemanticType(resultType);
      if (!dstFatType || !dstFatType->isStructTy()) {
        error("Failed to lower interface fat type in 'as' cast",
              castExpr.get());
        return nullptr;
      }
      llvm::Value *fatValue = llvm::UndefValue::get(dstFatType);
      fatValue = builder()->CreateInsertValue(fatValue, dataPtr, 0,
                                              "as.iface.conv");
      return builder()->CreateInsertValue(fatValue, vptr, 1,
                                          "as.iface.conv.vptr");
    }

    if (srcClassPtr || srcIfacePtr) {
      normalizeRawPointer();
      if (!dstIsFat) {
        // class^ -> I^ 或 I^ -> BaseI^：接口指针直接指向对象。
        return value;
      }
      llvm::Type *dstFatType = lowerSemanticType(resultType);
      if (!dstFatType || !dstFatType->isStructTy()) {
        error("Failed to lower interface fat type in 'as' cast",
              castExpr.get());
        return nullptr;
      }
      if (!value->getType()->isPointerTy()) {
        error("Expected object pointer in 'as' cast", castExpr.get());
        return nullptr;
      }
      // 构造 {data, vptr}；空对象指针返回 {null, null}，避免解引用空指针。
      llvm::Function *func = builder()->GetInsertBlock()->getParent();
      llvm::BasicBlock *entryBB = builder()->GetInsertBlock();
      llvm::BasicBlock *checkBB =
          llvm::BasicBlock::Create(context(), "as.fat.check", func);
      llvm::BasicBlock *doneBB =
          llvm::BasicBlock::Create(context(), "as.fat.done");
      llvm::Value *isNull =
          builder()->CreateICmpEQ(value, nullPtr, "as.obj.isnull");
      builder()->CreateCondBr(isNull, doneBB, checkBB);
      builder()->SetInsertPoint(checkBB);
      llvm::Value *vptr = builder()->CreateLoad(ptrType, value, "as.obj.vptr");
      builder()->CreateBr(doneBB);
      func->insert(func->end(), doneBB);
      builder()->SetInsertPoint(doneBB);
      llvm::PHINode *dataPhi =
          builder()->CreatePHI(ptrType, 2, "as.fat.data");
      dataPhi->addIncoming(nullPtr, entryBB);
      dataPhi->addIncoming(value, checkBB);
      llvm::PHINode *vptrPhi =
          builder()->CreatePHI(ptrType, 2, "as.fat.vptr");
      vptrPhi->addIncoming(nullPtr, entryBB);
      vptrPhi->addIncoming(vptr, checkBB);
      llvm::Value *fatValue = llvm::UndefValue::get(dstFatType);
      fatValue = builder()->CreateInsertValue(fatValue, dataPhi, 0,
                                              "as.obj.data");
      return builder()->CreateInsertValue(fatValue, vptrPhi, 1,
                                          "as.obj.table");
    }

    error("Unsupported 'as' cast to interface " + dstIface->getName(),
          castExpr.get());
    return nullptr;
  }

  error("Unsupported 'as' cast from " + operandType->toString() + " to " +
            resultType->toString(),
        castExpr.get());
  return nullptr;
}

// 生成 typeof 表达式
llvm::Value *LLVMCodeGenerator::generateSizeofExpr(
    std::unique_ptr<ast::SizeofExpr> sizeofExpr) {
  if (!sizeofExpr || !sizeofExpr->type) {
    error("sizeof requires a type", sizeofExpr.get());
    return llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), 0);
  }
  llvm::Type *type = generateType(sizeofExpr->type.get());
  if (!type) {
    error("Invalid type in sizeof expression", sizeofExpr.get());
    return llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), 0);
  }
  uint64_t size =
      module()->getDataLayout().getTypeAllocSize(type).getFixedValue();
  return llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), size);
}

llvm::Value *LLVMCodeGenerator::generateTypeofExpr(
    std::unique_ptr<ast::TypeofExpr> typeofExpr) {
  // typeof 在编译期求值，返回类型信息
  // 简化实现：返回一个占位值
  if (typeofExpr->expr) {
    generateExpression(std::move(typeofExpr->expr));
  }
  return llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0);
}

// 生成编译期字段访问表达式
llvm::Value *LLVMCodeGenerator::generateMetaFieldAccessExpr(
    std::unique_ptr<ast::MetaFieldAccessExpr> metaFieldExpr) {
  // 生成对象
  llvm::Value *object = nullptr;
  if (metaFieldExpr->object) {
    object = generateExpression(std::move(metaFieldExpr->object));
  }

  // 生成字段
  llvm::Value *field = nullptr;
  if (metaFieldExpr->field) {
    field = generateExpression(std::move(metaFieldExpr->field));
  }

  // 简化实现：返回一个占位值
  // 实际实现需要根据字段元对象进行编译期字段访问
  return llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0);
}

// 生成内置变量表达式
llvm::Value *LLVMCodeGenerator::generateBuiltinVarExpr(
    std::unique_ptr<ast::BuiltinVarExpr> builtinVarExpr) {
  const std::string &name = builtinVarExpr->name;

  if (name == "__line__" || name == "__column__") {
    // 返回行号/列号（编译期常量）
    return llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0);
  } else if (name == "__timestamp__") {
    // 返回时间戳（编译期常量，当前时间作为 long）
    return llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()),
        static_cast<long>(std::time(nullptr)));
  } else if (name == "__build_mode__") {
    // 返回构建模式（0=debug）
    return llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0);
  } else if (name == "__file__" || name == "__function__" ||
             name == "__module__" || name == "__compiler_version__") {
    // 返回字符串常量（char*）
    std::string strValue;
    if (name == "__function__" && currentFunction_)
      strValue = currentFunction_->getName().str();
    else if (name == "__compiler_version__")
      strValue = "C^ Compiler 0.1";
    else
      strValue = "unknown";

    return builder()->CreateGlobalStringPtr(strValue, name);
  }

  return llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0);
}

// 生成表达式语句
llvm::Value *
LLVMCodeGenerator::generateExprStmt(std::unique_ptr<ast::ExprStmt> exprStmt) {
  return generateExpression(std::move(exprStmt->expr));
}

// 生成复合语句
llvm::Value *LLVMCodeGenerator::generateCompoundStmt(
    std::unique_ptr<ast::CompoundStmt> compoundStmt) {
  const bool inDeferBody = deferBodyGenerationDepth_ > 0;
  if (inDeferBody) {
    localDeferScopes_.emplace_back();
  }
  int scopeId = 0;
  auto scopeIt = scopeIdMap_.find(compoundStmt.get());
  if (scopeIt == scopeIdMap_.end()) {
    scopeId = nextScopeId_++;
    scopeIdMap_.emplace(compoundStmt.get(), scopeId);
  } else {
    scopeId = scopeIt->second;
  }
  activeScopeIds_.push_back(scopeId);
  const size_t deferMarker = deferExpressions_.size();
  deferScopeMarkers_.push_back(deferMarker);
  const size_t destructorMarker = destructorEntries_.size();
  destructorScopeMarkers_.push_back(destructorMarker);
  // 块作用域：块内声明的新变量不应泄漏到外层，块内同名变量也不能把
  // 外层的绑定永久改掉。否则 `{ int y = 99; } y = y + 1;` 会把外层的
  // 名字指向块内那个已失效的 alloca，外层变量被静默冻结。
  std::unordered_map<std::string, llvm::Value *> outerBindings = namedValues_;

  for (size_t i = 0; i < compoundStmt->statements.size(); ++i) {
    auto &stmt = compoundStmt->statements[i];
    if (!stmt) {
      continue;
    }

    if (auto *statement = dynamic_cast<ast::Statement *>(stmt.get())) {
      generateStatement(std::unique_ptr<ast::Statement>(
          static_cast<ast::Statement *>(stmt.release())));
    }

    // return/throw/goto 之后可能还有 label 语句；不能直接停止生成，
    // 否则 label 目标块会缺少内容或 terminator。把后续语句放进
    // 一个不可达块，label 语句会自行切换到目标块。
    if (builder()->GetInsertBlock() &&
        builder()->GetInsertBlock()->getTerminator() &&
        i + 1 < compoundStmt->statements.size()) {
      llvm::BasicBlock *deadBlock = llvm::BasicBlock::Create(
          context(), "unreachable", currentFunction_);
      builder()->SetInsertPoint(deadBlock);
    }
  }

  // 块级 defer：正常离开块时执行本层注册的 defer。这里使用克隆而不是
  // 移动 AST，因为函数级异常清理块在函数体生成之后还要再次引用这些
  // defer；执行后 flag 会被清除，外层/函数级清理不会重复执行。
  // 函数体顶层块是例外：它的清理由函数收尾的共享 ret.cleanup 链统一
  // 负责，这里跳过可以避免同一批清理项生成两份代码。
  const bool topLevelOfFunction =
      suppressTopScopeCleanup_ && activeScopeIds_.size() == 1;
  if (!topLevelOfFunction && builder()->GetInsertBlock() &&
      !builder()->GetInsertBlock()->getTerminator()) {
    emitCombinedCleanup(deferMarker, destructorMarker, false);
  }
  if (inDeferBody && !localDeferScopes_.empty()) {
    auto localEntries = std::move(localDeferScopes_.back());
    localDeferScopes_.pop_back();
    if (builder()->GetInsertBlock() &&
        !builder()->GetInsertBlock()->getTerminator()) {
      emitLocalDeferCleanup(localEntries);
    }
  }
  if (!deferScopeMarkers_.empty()) {
    deferScopeMarkers_.pop_back();
  }
  if (!activeScopeIds_.empty()) {
    activeScopeIds_.pop_back();
  }
  if (!destructorScopeMarkers_.empty()) {
    destructorScopeMarkers_.pop_back();
  }
  // 清理代码生成完之后再撤掉块内绑定：defer 体要能看到本块的名字。
  namedValues_ = std::move(outerBindings);
  return nullptr;
}

// 生成返回语句
void LLVMCodeGenerator::prepareRvoCandidate(
    ast::Statement *body, const std::string &returnClassName) {
  rvoVariableDecl_ = nullptr;
  rvoVariableName_.clear();
  if (!body || returnClassName.empty() || !currentSretPtr_ || !semanticModel_) {
    return;
  }

  bool sawReturn = false;
  bool valid = true;
  std::string candidate;
  std::vector<ast::VariableDecl *> declarations;

  auto visit = [&](auto &&self, ast::Statement *stmt) -> void {
    if (!stmt || !valid) {
      return;
    }
    if (auto *ret = dynamic_cast<ast::ReturnStmt *>(stmt)) {
      sawReturn = true;
      auto *ident = ret->expr
                        ? dynamic_cast<ast::Identifier *>(ret->expr.get())
                        : nullptr;
      if (!ident) {
        valid = false;
        return;
      }
      if (candidate.empty()) {
        candidate = ident->name;
      } else if (candidate != ident->name) {
        valid = false;
      }
      return;
    }
    if (auto *varStmt = dynamic_cast<ast::VariableStmt *>(stmt)) {
      if (varStmt->declaration) {
        declarations.push_back(varStmt->declaration.get());
      }
      return;
    }
    if (auto *compound = dynamic_cast<ast::CompoundStmt *>(stmt)) {
      for (auto &node : compound->statements) {
        if (auto *child = dynamic_cast<ast::Statement *>(node.get())) {
          self(self, child);
        }
      }
      return;
    }
    if (auto *ifStmt = dynamic_cast<ast::IfStmt *>(stmt)) {
      self(self, ifStmt->thenBranch.get());
      self(self, ifStmt->elseBranch.get());
      return;
    }
    if (auto *whileStmt = dynamic_cast<ast::WhileStmt *>(stmt)) {
      self(self, whileStmt->body.get());
      return;
    }
    if (auto *doWhile = dynamic_cast<ast::DoWhileStmt *>(stmt)) {
      self(self, doWhile->body.get());
      return;
    }
    if (auto *forStmt = dynamic_cast<ast::ForStmt *>(stmt)) {
      self(self, forStmt->body.get());
      return;
    }
    if (auto *tryStmt = dynamic_cast<ast::TryStmt *>(stmt)) {
      self(self, tryStmt->tryBlock.get());
      for (const auto &catchStmt : tryStmt->catchStmts) {
        if (catchStmt) {
          self(self, catchStmt->body.get());
        }
      }
      return;
    }
    if (auto *matchStmt = dynamic_cast<ast::MatchStmt *>(stmt)) {
      for (const auto &arm : matchStmt->arms) {
        if (arm) {
          self(self, arm->body.get());
        }
      }
      return;
    }
  };
  visit(visit, body);

  if (!valid || !sawReturn || candidate.empty()) {
    return;
  }

  ast::VariableDecl *found = nullptr;
  for (auto *decl : declarations) {
    if (decl->name == candidate) {
      if (found) {
        return; // 同名局部变量存在遮蔽，保守放弃 NRVO。
      }
      found = decl;
    }
  }
  if (!found || found->isLate || found->isStatic || found->isConst ||
      !found->initializer) {
    return;
  }

  auto declaredType = semanticModel_->getDeclarationType(found);
  while (auto ro = std::dynamic_pointer_cast<types::ReadonlyType>(declaredType)) {
    declaredType = ro->getBaseType();
  }
  auto classType = std::dynamic_pointer_cast<types::ClassType>(declaredType);
  if (!classType || classType->getName() != returnClassName) {
    return;
  }

  rvoVariableDecl_ = found;
  rvoVariableName_ = candidate;
}

llvm::Value *LLVMCodeGenerator::generateReturnStmt(
    std::unique_ptr<ast::ReturnStmt> returnStmt) {
  llvm::Type *returnType = currentFunction_ ? currentFunction_->getReturnType()
                                            : llvm::Type::getVoidTy(context());

  // NRVO：返回的局部对象已直接构造在 sret 返回槽中，无需再拷贝/移动；
  // 关闭它的自动析构标志，让返回值所有权交给调用方。
  if (returnStmt->expr && currentSretPtr_ && rvoVariableDecl_) {
    if (auto *ident =
            dynamic_cast<ast::Identifier *>(returnStmt->expr.get())) {
      auto valueIt = namedValues_.find(ident->name);
      if (ident->name == rvoVariableName_ && valueIt != namedValues_.end() &&
          valueIt->second == currentSretPtr_) {
        disableDestructorFlagsForStorage(currentSretPtr_);
        restoreExceptionHandlers();
        emitReturnThroughCleanup(nullptr, returnType);
        return nullptr;
      }
    }
  }

  // 返回值拷贝/移动构造：return a; / return a~; 在定义对应构造函数时
// 直接构造到 sret 返回槽。
  if (returnStmt->expr && currentSretPtr_ && currentSretType_) {
    if (auto *sretStruct =
            llvm::dyn_cast<llvm::StructType>(currentSretType_)) {
      std::string retClassName = sretStruct->getName().str();
      if (!retClassName.empty() &&
          tryEmitCopyMoveInit(returnStmt->expr.get(), currentSretPtr_,
                              retClassName)) {
        restoreExceptionHandlers();
        emitReturnThroughCleanup(nullptr, returnType);
        return nullptr;
      }
    }
  }

  // sret 返回：若返回表达式本身是构造或 sret 工厂调用，直接构造到返回槽。
  if (returnStmt->expr && currentSretPtr_ && currentSretType_) {
    if (auto *call =
            dynamic_cast<ast::CallExpr *>(returnStmt->expr.get())) {
      bool emitted = false;
      if (emitConstructorInto(call, currentSretPtr_, currentSretType_)) {
        emitted = true;
      } else if (emitSretCallInto(call, currentSretPtr_,
                                   currentSretType_)) {
        emitted = true;
      }
      if (emitted) {
        restoreExceptionHandlers();
        emitReturnThroughCleanup(nullptr, returnType);
        return nullptr;
      }
    }
  }

  if (returnStmt->expr) {
    if (currentSretPtr_) {
      if (auto *call =
              dynamic_cast<ast::CallExpr *>(returnStmt->expr.get())) {
        pendingSretDestinations_[call] = currentSretPtr_;
      }
    }
    llvm::Value *retVal = generateExpression(std::move(returnStmt->expr));
    if (!retVal) {
      return nullptr;
    }

    // 元组/结构体字面量目前以 alloca 形式返回；函数 ABI 返回结构体值。
    if (returnType->isStructTy() && retVal->getType()->isPointerTy()) {
      if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(retVal)) {
        if (alloca->getAllocatedType() == returnType) {
          retVal = builder()->CreateLoad(returnType, alloca, "ret.struct");
        }
      }
    }

    // 实现类指针返回接口值：构造 {data, vtable}。
    if (returnType->isStructTy() && retVal->getType()->isPointerTy()) {
      auto *structType = llvm::dyn_cast<llvm::StructType>(returnType);
      if (structType &&
          structType->getName().ends_with("__fat")) {
        llvm::Type *ptrType = llvm::PointerType::get(context(), 0);
        llvm::Value *dataPtr = retVal;
        if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(retVal)) {
          if (alloca->getAllocatedType()->isPointerTy()) {
            dataPtr = builder()->CreateLoad(ptrType, alloca,
                                            "ret.iface.data");
          }
        }
        llvm::Value *vptr =
            builder()->CreateLoad(ptrType, dataPtr, "ret.iface.vptr");
        llvm::Value *fatValue = llvm::UndefValue::get(returnType);
        fatValue = builder()->CreateInsertValue(fatValue, dataPtr, 0,
                                                "ret.iface");
        fatValue = builder()->CreateInsertValue(fatValue, vptr, 1,
                                                "ret.iface.table");
        retVal = fatValue;
      }
    }

    // sret 返回：把返回值写入隐藏返回槽，函数本身返回 void。
    if (currentSretPtr_ && currentSretType_) {
      llvm::Value *storeValue = retVal;
      if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(retVal)) {
        if (alloca->getAllocatedType() == currentSretType_) {
          storeValue = builder()->CreateLoad(currentSretType_, alloca,
                                             "ret.sret.value");
        }
      }
      if (storeValue->getType() == currentSretType_) {
        builder()->CreateStore(storeValue, currentSretPtr_);
      } else {
        error("Return value type does not match sret type");
      }
      restoreExceptionHandlers();
      emitReturnThroughCleanup(nullptr, returnType);
      return nullptr;
    }

    if (returnType->isVoidTy()) {
      restoreExceptionHandlers();
      emitReturnThroughCleanup(nullptr, returnType);
      return nullptr;
    }

    if (retVal->getType() != returnType) {
      retVal = coerceScalarNumericType(retVal, returnType, *builder(),
                                       "ret.cast");
    }

    restoreExceptionHandlers();
    emitReturnThroughCleanup(retVal, returnType);
  } else {
    restoreExceptionHandlers();
    if (returnType->isVoidTy()) {
      emitReturnThroughCleanup(nullptr, returnType);
    } else if (returnType->isIntegerTy()) {
      emitReturnThroughCleanup(llvm::ConstantInt::get(returnType, 0),
                               returnType);
    } else {
      emitReturnThroughCleanup(llvm::Constant::getNullValue(returnType),
                               returnType);
    }
  }
  return nullptr;
}

// 生成 if 语句
llvm::Value *
LLVMCodeGenerator::generateIfStmt(std::unique_ptr<ast::IfStmt> ifStmt) {
  llvm::Value *cond = generateExpression(std::move(ifStmt->condition));
  if (!cond) {
    return nullptr;
  }

  cond = toBoolean(builder(), cond, "ifcond");

  llvm::Function *func = builder()->GetInsertBlock()->getParent();
  llvm::BasicBlock *thenBB = llvm::BasicBlock::Create(context(), "then", func);
  llvm::BasicBlock *elseBB = llvm::BasicBlock::Create(context(), "else");
  llvm::BasicBlock *mergeBB = llvm::BasicBlock::Create(context(), "ifcont");

  builder()->CreateCondBr(cond, thenBB, elseBB);

  builder()->SetInsertPoint(thenBB);
  generateStatement(wrapSubstatementScope(std::move(ifStmt->thenBranch)));
  if (!builder()->GetInsertBlock()->getTerminator()) {
    builder()->CreateBr(mergeBB);
  }

  func->insert(func->end(), elseBB);
  builder()->SetInsertPoint(elseBB);
  if (ifStmt->elseBranch) {
    generateStatement(wrapSubstatementScope(std::move(ifStmt->elseBranch)));
  }
  if (!builder()->GetInsertBlock()->getTerminator()) {
    builder()->CreateBr(mergeBB);
  }

  func->insert(func->end(), mergeBB);
  builder()->SetInsertPoint(mergeBB);

  return nullptr;
}

// 生成 while 语句
llvm::Value *LLVMCodeGenerator::generateWhileStmt(
    std::unique_ptr<ast::WhileStmt> whileStmt) {
  llvm::Function *func = builder()->GetInsertBlock()->getParent();
  llvm::BasicBlock *condBB =
      llvm::BasicBlock::Create(context(), "whilecond", func);
  llvm::BasicBlock *bodyBB = llvm::BasicBlock::Create(context(), "whilebody");
  llvm::BasicBlock *afterBB = llvm::BasicBlock::Create(context(), "whileafter");

  builder()->CreateBr(condBB);

  // 生成条件块
  builder()->SetInsertPoint(condBB);
  llvm::Value *cond = generateExpression(std::move(whileStmt->condition));
  if (!cond) {
    return nullptr;
  }
  cond = toBoolean(builder(), cond, "whilecond");
  builder()->CreateCondBr(cond, bodyBB, afterBB);

  // 生成循环体
  func->insert(func->end(), bodyBB);
  builder()->SetInsertPoint(bodyBB);
  breakTargets_.push_back(afterBB);
  continueTargets_.push_back(condBB);
  loopDeferMarkers_.push_back(deferExpressions_.size());
  loopDestructorMarkers_.push_back(destructorEntries_.size());
  loopCleanupFrames_.push_back({nullptr, nullptr, afterBB, condBB,
                                loopDeferMarkers_.back(),
                                loopDestructorMarkers_.back()});
  generateStatement(wrapSubstatementScope(std::move(whileStmt->body)));
  llvm::BasicBlock *bodyEndBB = builder()->GetInsertBlock();
  materializeLoopCleanup(func, loopCleanupFrames_.back());
  loopCleanupFrames_.pop_back();
  loopDeferMarkers_.pop_back();
  loopDestructorMarkers_.pop_back();
  breakTargets_.pop_back();
  continueTargets_.pop_back();
  if (bodyEndBB) {
    builder()->SetInsertPoint(bodyEndBB);
  }
  if (builder()->GetInsertBlock() &&
      !builder()->GetInsertBlock()->getTerminator()) {
    builder()->CreateBr(condBB);
  }


  // 生成 after 块
  func->insert(func->end(), afterBB);
  builder()->SetInsertPoint(afterBB);

  return nullptr;
}

// 生成 do-while 语句
llvm::Value *LLVMCodeGenerator::generateDoWhileStmt(
    std::unique_ptr<ast::DoWhileStmt> doWhileStmt) {
  llvm::Function *func = builder()->GetInsertBlock()->getParent();
  llvm::BasicBlock *bodyBB =
      llvm::BasicBlock::Create(context(), "dowhilebody", func);
  llvm::BasicBlock *condBB =
      llvm::BasicBlock::Create(context(), "dowhilecond");
  llvm::BasicBlock *afterBB =
      llvm::BasicBlock::Create(context(), "dowhileafter");

  // 先跳转到循环体
  builder()->CreateBr(bodyBB);

  // 生成循环体
  builder()->SetInsertPoint(bodyBB);
  breakTargets_.push_back(afterBB);
  continueTargets_.push_back(condBB);
  loopDeferMarkers_.push_back(deferExpressions_.size());
  loopDestructorMarkers_.push_back(destructorEntries_.size());
  loopCleanupFrames_.push_back({nullptr, nullptr, afterBB, condBB,
                                loopDeferMarkers_.back(),
                                loopDestructorMarkers_.back()});
  generateStatement(wrapSubstatementScope(std::move(doWhileStmt->body)));
  llvm::BasicBlock *bodyEndBB = builder()->GetInsertBlock();
  materializeLoopCleanup(func, loopCleanupFrames_.back());
  loopCleanupFrames_.pop_back();
  loopDeferMarkers_.pop_back();
  loopDestructorMarkers_.pop_back();
  breakTargets_.pop_back();
  continueTargets_.pop_back();
  if (bodyEndBB) {
    builder()->SetInsertPoint(bodyEndBB);
  }
  if (builder()->GetInsertBlock() &&
      !builder()->GetInsertBlock()->getTerminator()) {
    builder()->CreateBr(condBB);
  }

  // 生成条件块
  func->insert(func->end(), condBB);
  builder()->SetInsertPoint(condBB);
  llvm::Value *cond = generateExpression(std::move(doWhileStmt->condition));
  if (cond) {
    cond = toBoolean(builder(), cond, "dowhilecond");
    builder()->CreateCondBr(cond, bodyBB, afterBB);
  } else {
    builder()->CreateBr(afterBB);
  }

  // 生成 after 块
  func->insert(func->end(), afterBB);
  builder()->SetInsertPoint(afterBB);

  return nullptr;
}

// 生成 foreach 语句（数组、切片、范围）
llvm::Value *LLVMCodeGenerator::generateForeachStmt(
    std::unique_ptr<ast::ForStmt> forStmt) {
  llvm::Function *func = builder()->GetInsertBlock()->getParent();

  auto *iterVar = dynamic_cast<ast::VariableDecl *>(forStmt->init.get());
  auto *indexVar =
      dynamic_cast<ast::VariableDecl *>(forStmt->indexVar.get());
  if (!iterVar) {
    error("foreach requires an iteration variable");
    return nullptr;
  }

  llvm::Type *elemTy = llvm::Type::getInt32Ty(context());
  llvm::Value *dataPtr = nullptr;
  llvm::Value *count = nullptr;
  llvm::Value *rangeStart = nullptr;
  llvm::Value *rangeEnd = nullptr;
  bool isRange = false;
  bool rangeInclusive = false;

  // 情况 1：范围 start..end（半开）或 start..=end（闭区间）
  if (auto *range = dynamic_cast<ast::BinaryExpr *>(forStmt->condition.get());
      range != nullptr &&
      (range->op == ast::BinaryExpr::Op::Range ||
       range->op == ast::BinaryExpr::Op::RangeInclusive)) {
    rangeInclusive = range->op == ast::BinaryExpr::Op::RangeInclusive;
    rangeStart = generateExpression(std::move(range->left));
    rangeEnd = generateExpression(std::move(range->right));
    if (!rangeStart || !rangeEnd) {
      return nullptr;
    }
    elemTy = rangeStart->getType();
    isRange = true;
  } else {
    // 情况 2：数组 / 切片
    llvm::Value *collection = nullptr;
    if (auto *ident =
            dynamic_cast<ast::Identifier *>(forStmt->condition.get())) {
      auto it = namedValues_.find(ident->name);
      if (it != namedValues_.end()) {
        collection = it->second;
      }
    }
    if (!collection) {
      collection = generateExpression(std::move(forStmt->condition));
    }
    if (!collection) {
      error("Invalid foreach collection");
      return nullptr;
    }

    llvm::Type *collTy = collection->getType();
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(collection)) {
      collTy = alloca->getAllocatedType();
    }

    if (collTy->isArrayTy()) {
      auto *arrayTy = llvm::cast<llvm::ArrayType>(collTy);
      elemTy = arrayTy->getElementType();
      count = llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()),
                                     arrayTy->getNumElements());
      llvm::Value *base = collection;
      if (llvm::isa<llvm::AllocaInst>(collection)) {
        base = builder()->CreateGEP(
            arrayTy, collection,
            {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
             llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0)},
            "foreach.base");
      }
      dataPtr = base;
    } else if (collTy->isStructTy()) {
      // 切片：{ ptr, len }
      llvm::Value *sliceValue = collection;
      if (llvm::isa<llvm::AllocaInst>(collection)) {
        sliceValue = builder()->CreateLoad(collTy, collection, "foreach.slice");
      }
      dataPtr = builder()->CreateExtractValue(sliceValue, 0, "foreach.ptr");
      count = builder()->CreateExtractValue(sliceValue, 1, "foreach.len");
      if (count->getType() != llvm::Type::getInt32Ty(context())) {
        count = builder()->CreateIntCast(
            count, llvm::Type::getInt32Ty(context()), false, "foreach.len32");
      }

      // 从切片结构体名推断元素类型（Slice_int / Slice_byte / ...）
      std::string name = collTy->getStructName().str();
      if (name.find("byte") != std::string::npos) {
        elemTy = llvm::Type::getInt8Ty(context());
      } else if (name.find("double") != std::string::npos) {
        elemTy = llvm::Type::getDoubleTy(context());
      } else if (name.find("float") != std::string::npos) {
        elemTy = llvm::Type::getFloatTy(context());
      } else if (name.find("long") != std::string::npos) {
        elemTy = llvm::Type::getInt64Ty(context());
      } else {
        elemTy = llvm::Type::getInt32Ty(context());
      }
    } else {
      error("foreach can only iterate over arrays, slices or ranges");
      return nullptr;
    }
  }

  llvm::BasicBlock *condBB =
      llvm::BasicBlock::Create(context(), "foreachcond", func);
  llvm::BasicBlock *bodyBB =
      llvm::BasicBlock::Create(context(), "foreachbody");
  llvm::BasicBlock *stepBB =
      llvm::BasicBlock::Create(context(), "foreachstep");
  llvm::BasicBlock *afterBB =
      llvm::BasicBlock::Create(context(), "foreachafter");

  llvm::AllocaInst *indexAlloca =
      createEntryAlloca(llvm::Type::getInt32Ty(context()), "foreach.index");
  llvm::AllocaInst *iterAlloca =
      createEntryAlloca(elemTy, iterVar->name + ".iter");

  if (isRange) {
    builder()->CreateStore(rangeStart, indexAlloca);
  } else {
    builder()->CreateStore(
        llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
        indexAlloca);
  }

  builder()->CreateBr(condBB);

  // 条件块
  builder()->SetInsertPoint(condBB);
  llvm::Value *idx = builder()->CreateLoad(
      llvm::Type::getInt32Ty(context()), indexAlloca, "foreach.idx");
  llvm::Value *cond = nullptr;
  if (isRange) {
    cond = rangeInclusive
               ? builder()->CreateICmpSLE(idx, rangeEnd, "foreach.rangecond")
               : builder()->CreateICmpSLT(idx, rangeEnd, "foreach.rangecond");
  } else {
    cond = builder()->CreateICmpSLT(idx, count, "foreach.cond");
  }
  builder()->CreateCondBr(cond, bodyBB, afterBB);

  // 循环体
  func->insert(func->end(), bodyBB);
  builder()->SetInsertPoint(bodyBB);
  if (indexVar) {
    namedValues_[indexVar->name] = indexAlloca;
  }
  if (isRange) {
    builder()->CreateStore(idx, iterAlloca);
  } else {
    llvm::Value *elemPtr =
        builder()->CreateGEP(elemTy, dataPtr, idx, "foreach.elemptr");
    llvm::Value *elem = builder()->CreateLoad(elemTy, elemPtr, "foreach.elem");
    builder()->CreateStore(elem, iterAlloca);
  }
  namedValues_[iterVar->name] = iterAlloca;

  breakTargets_.push_back(afterBB);
  continueTargets_.push_back(stepBB);
  loopDeferMarkers_.push_back(deferExpressions_.size());
  loopDestructorMarkers_.push_back(destructorEntries_.size());
  loopCleanupFrames_.push_back({nullptr, nullptr, afterBB, stepBB,
                                loopDeferMarkers_.back(),
                                loopDestructorMarkers_.back()});
  generateStatement(wrapSubstatementScope(std::move(forStmt->body)));
  llvm::BasicBlock *bodyEndBB = builder()->GetInsertBlock();
  materializeLoopCleanup(func, loopCleanupFrames_.back());
  loopCleanupFrames_.pop_back();
  loopDeferMarkers_.pop_back();
  loopDestructorMarkers_.pop_back();
  breakTargets_.pop_back();
  continueTargets_.pop_back();
  if (bodyEndBB) {
    builder()->SetInsertPoint(bodyEndBB);
  }
  if (builder()->GetInsertBlock() &&
      !builder()->GetInsertBlock()->getTerminator()) {
    builder()->CreateBr(stepBB);
  }

  // 步进块
  func->insert(func->end(), stepBB);
  builder()->SetInsertPoint(stepBB);
  llvm::Value *stepIdx = builder()->CreateLoad(
      llvm::Type::getInt32Ty(context()), indexAlloca, "foreach.stepidx");
  llvm::Value *nextIdx = builder()->CreateAdd(
      stepIdx, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 1),
      "foreach.next");
  builder()->CreateStore(nextIdx, indexAlloca);
  builder()->CreateBr(condBB);

  // 结束块
  func->insert(func->end(), afterBB);
  builder()->SetInsertPoint(afterBB);
  namedValues_.erase(iterVar->name);
  if (indexVar) {
    namedValues_.erase(indexVar->name);
  }
  return nullptr;
}

// 生成 for 语句
llvm::Value *
LLVMCodeGenerator::generateForStmt(std::unique_ptr<ast::ForStmt> forStmt) {
  if (forStmt->isForeach) {
    return generateForeachStmt(std::move(forStmt));
  }
  llvm::Function *func = builder()->GetInsertBlock()->getParent();
  llvm::BasicBlock *condBB =
      llvm::BasicBlock::Create(context(), "forcond", func);
  llvm::BasicBlock *bodyBB = llvm::BasicBlock::Create(context(), "forbody");
  // 步进块：正常落出与 continue 都在这里执行 update，再回到条件块。
  // continue 直接跳 condBB 会跳过 update，for 循环就变成死循环。
  llvm::BasicBlock *stepBB = llvm::BasicBlock::Create(context(), "forstep");
  llvm::BasicBlock *afterBB = llvm::BasicBlock::Create(context(), "forafter");

  // 生成初始化
  if (forStmt->init) {
    if (auto *decl = dynamic_cast<ast::Declaration *>(forStmt->init.get())) {
      generateDeclaration(std::unique_ptr<ast::Declaration>(
          static_cast<ast::Declaration *>(forStmt->init.release())));
    } else if (auto *stmt =
                   dynamic_cast<ast::Statement *>(forStmt->init.get())) {
      generateStatement(std::unique_ptr<ast::Statement>(
          static_cast<ast::Statement *>(forStmt->init.release())));
    }
  }
  builder()->CreateBr(condBB);

  // 生成条件块
  builder()->SetInsertPoint(condBB);
  llvm::Value *cond = nullptr;
  if (forStmt->condition) {
    cond = generateExpression(std::move(forStmt->condition));
    if (cond) {
      cond = toBoolean(builder(), cond, "forcond");
    }
  }
  if (cond) {
    builder()->CreateCondBr(cond, bodyBB, afterBB);
  } else {
    builder()->CreateBr(bodyBB);
  }

  // 生成循环体
  func->insert(func->end(), bodyBB);
  builder()->SetInsertPoint(bodyBB);
  breakTargets_.push_back(afterBB);
  continueTargets_.push_back(stepBB);
  loopDeferMarkers_.push_back(deferExpressions_.size());
  loopDestructorMarkers_.push_back(destructorEntries_.size());
  loopCleanupFrames_.push_back({nullptr, nullptr, afterBB, stepBB,
                                loopDeferMarkers_.back(),
                                loopDestructorMarkers_.back()});
  generateStatement(wrapSubstatementScope(std::move(forStmt->body)));
  llvm::BasicBlock *bodyEndBB = builder()->GetInsertBlock();
  materializeLoopCleanup(func, loopCleanupFrames_.back());
  loopCleanupFrames_.pop_back();
  loopDeferMarkers_.pop_back();
  loopDestructorMarkers_.pop_back();
  breakTargets_.pop_back();
  continueTargets_.pop_back();
  if (bodyEndBB) {
    builder()->SetInsertPoint(bodyEndBB);
  }
  if (builder()->GetInsertBlock() &&
      !builder()->GetInsertBlock()->getTerminator()) {
    builder()->CreateBr(stepBB);
  }

  // 步进块：执行 update 后回到条件块。
  func->insert(func->end(), stepBB);
  builder()->SetInsertPoint(stepBB);
  if (forStmt->update) {
    generateExpression(std::move(forStmt->update));
  }
  if (builder()->GetInsertBlock() &&
      !builder()->GetInsertBlock()->getTerminator()) {
    builder()->CreateBr(condBB);
  }


  // 生成 after 块
  func->insert(func->end(), afterBB);
  builder()->SetInsertPoint(afterBB);

  return nullptr;
}

// 生成 break 语句
llvm::Value *LLVMCodeGenerator::generateBreakStmt(
    std::unique_ptr<ast::BreakStmt> breakStmt) {
  if (breakTargets_.empty()) {
    error("break outside loop");
    return nullptr;
  }
  if (!loopCleanupFrames_.empty()) {
    // 同一循环内所有 break 共用一个清理块；块内容在循环体生成完后补齐。
    auto &frame = loopCleanupFrames_.back();
    if (!frame.breakCleanup) {
      frame.breakCleanup =
          llvm::BasicBlock::Create(context(), "loop.break.cleanup");
    }
    builder()->CreateBr(frame.breakCleanup);
  } else {
    if (!loopDeferMarkers_.empty()) {
      emitCombinedCleanup(loopDeferMarkers_.back(),
                          loopDestructorMarkers_.back(), false);
    }
    builder()->CreateBr(breakTargets_.back());
  }
  llvm::BasicBlock *deadBB = llvm::BasicBlock::Create(
      context(), "afterbreak", builder()->GetInsertBlock()->getParent());
  builder()->SetInsertPoint(deadBB);
  return nullptr;
}

// 生成 continue 语句
llvm::Value *LLVMCodeGenerator::generateContinueStmt(
    std::unique_ptr<ast::ContinueStmt> continueStmt) {
  if (continueTargets_.empty()) {
    error("continue outside loop");
    return nullptr;
  }
  if (!loopCleanupFrames_.empty()) {
    auto &frame = loopCleanupFrames_.back();
    if (!frame.continueCleanup) {
      frame.continueCleanup =
          llvm::BasicBlock::Create(context(), "loop.continue.cleanup");
    }
    builder()->CreateBr(frame.continueCleanup);
  } else {
    if (!loopDeferMarkers_.empty()) {
      emitCombinedCleanup(loopDeferMarkers_.back(),
                          loopDestructorMarkers_.back(), false);
    }
    builder()->CreateBr(continueTargets_.back());
  }
  llvm::BasicBlock *deadBB = llvm::BasicBlock::Create(
      context(), "aftercontinue", builder()->GetInsertBlock()->getParent());
  builder()->SetInsertPoint(deadBB);
  return nullptr;
}

// 生成 match 表达式
llvm::Value *
LLVMCodeGenerator::generateMatchExpr(std::unique_ptr<ast::MatchExpr> matchExpr) {
  if (!matchExpr || !matchExpr->stmt) {
    error("Invalid match expression");
    return nullptr;
  }
  auto semanticType = getExpressionSemanticType(matchExpr.get());
  if (!semanticType) {
    error("Missing semantic type for match expression");
    return nullptr;
  }
  llvm::Type *resultType = lowerSemanticType(semanticType);
  if (!resultType || resultType->isVoidTy()) {
    error("Unsupported match expression result type");
    return nullptr;
  }
  return generateMatchCommon(std::move(matchExpr->stmt), resultType);
}

// 生成 match 语句
llvm::Value *LLVMCodeGenerator::generateMatchStmt(
    std::unique_ptr<ast::MatchStmt> matchStmt) {
  return generateMatchCommon(std::move(matchStmt), nullptr);
}

// match 语句/表达式共用核心；exprResultType 非空时作为表达式求值并返回结果。
llvm::Value *LLVMCodeGenerator::generateMatchCommon(
    std::unique_ptr<ast::MatchStmt> matchStmt, llvm::Type *exprResultType) {
  llvm::Function *func = builder()->GetInsertBlock()->getParent();
  llvm::AllocaInst *exprResultSlot = nullptr;
  if (exprResultType) {
    exprResultSlot = createEntryAlloca(exprResultType, "match.expr.result");
    builder()->CreateStore(llvm::Constant::getNullValue(exprResultType),
                           exprResultSlot);
  }
  llvm::Value *matchVal = generateExpression(std::move(matchStmt->expr));
  if (!matchVal) {
    return nullptr;
  }

  const size_t armCount = matchStmt->arms.size();
  std::vector<llvm::BasicBlock *> checkBBs;
  std::vector<llvm::BasicBlock *> bodyBBs;
  checkBBs.reserve(armCount);
  bodyBBs.reserve(armCount);
  for (size_t i = 0; i < armCount; ++i) {
    checkBBs.push_back(llvm::BasicBlock::Create(
        context(), "matchcheck" + std::to_string(i)));
    bodyBBs.push_back(llvm::BasicBlock::Create(
        context(), "matchbody" + std::to_string(i)));
  }
  llvm::BasicBlock *endBB =
      llvm::BasicBlock::Create(context(), "matchend");
  llvm::BasicBlock *mergeBB =
      llvm::BasicBlock::Create(context(), "matchmerge");

  // 从当前块跳到第一个检查块；所有检查/分支块按顺序插入函数末尾。
  builder()->CreateBr(armCount > 0 ? checkBBs[0] : endBB);

  std::function<bool(ast::Pattern *, bool)> isAlwaysMatch =
      [&](ast::Pattern *pattern, bool includeAlternatives) -> bool {
    if (!pattern) {
      return false;
    }
    if (pattern->isDefault) {
      return true;
    }
    if (!pattern->structName.empty()) {
      bool baseAlways = true;
      for (const auto &field : pattern->fieldPatterns) {
        if (field.nestedPattern) {
          if (!isAlwaysMatch(field.nestedPattern.get(), true)) {
            baseAlways = false;
            break;
          }
        } else if (!field.isWildcard && field.bindingName.empty()) {
          baseAlways = false;
          break;
        }
      }
      if (baseAlways) {
        return true;
      }
      if (includeAlternatives) {
        for (const auto &alternativePattern : pattern->alternativePatterns) {
          if (isAlwaysMatch(alternativePattern.get(), true)) {
            return true;
          }
        }
      }
      return false;
    }
    return pattern->alternatives.empty() && pattern->value &&
           dynamic_cast<ast::Identifier *>(pattern->value.get()) != nullptr;
  };

  for (size_t i = 0; i < armCount; ++i) {
    auto &arm = matchStmt->arms[i];
    ast::Pattern *pattern = arm->pattern.get();

    func->insert(func->end(), checkBBs[i]);
    builder()->SetInsertPoint(checkBBs[i]);

    llvm::BasicBlock *nextBB =
        (i + 1 < armCount) ? checkBBs[i + 1] : endBB;
    bool always = isAlwaysMatch(pattern, true) && !arm->guard;

    // 标识符模式是绑定：把匹配值存到同名临时变量，供守卫和分支体使用。
    std::vector<std::string> boundNames;
    if (pattern && pattern->alternatives.empty() && pattern->value) {
      if (auto *ident =
              dynamic_cast<ast::Identifier *>(pattern->value.get())) {
        boundNames.push_back(ident->name);
        llvm::AllocaInst *binding =
            createEntryAlloca(matchVal->getType(), ident->name + ".bind");
        builder()->CreateStore(matchVal, binding);
        namedValues_[ident->name] = binding;
      }
    }

    auto emitPatternCond = [&](const ast::Expression *patternExpr,
                               llvm::Value *target) {
      if (!patternExpr) {
        return static_cast<llvm::Value *>(nullptr);
      }
      auto patternClone = cloneExpression(patternExpr);
      llvm::Value *patternVal = generateExpression(std::move(patternClone));
      if (!patternVal) {
        return static_cast<llvm::Value *>(nullptr);
      }

      bool isStringPattern = false;
      if (auto *literal =
              dynamic_cast<const ast::Literal *>(patternExpr)) {
        isStringPattern = literal->type == ast::Literal::Type::String;
      }

      if (isStringPattern) {
        // 字符串字面量在 codegen 里是 byte^；如果 match 值是 literalview
        // 结构体，取它的 ptr 字段再比较。
        llvm::Value *matchPtr = target;
        if (target->getType()->isStructTy() &&
            target->getType()->getStructNumElements() >= 1) {
          matchPtr = builder()->CreateExtractValue(target, 0,
                                                   "match.str.ptr");
        }
        llvm::Value *patternPtr = patternVal;
        if (patternVal->getType()->isStructTy() &&
            patternVal->getType()->getStructNumElements() >= 1) {
          patternPtr = builder()->CreateExtractValue(patternVal, 0,
                                                     "pattern.str.ptr");
        }
        if (matchPtr->getType()->isPointerTy() &&
            patternPtr->getType()->isPointerTy()) {
          llvm::FunctionType *strcmpType = llvm::FunctionType::get(
              llvm::Type::getInt32Ty(context()),
              {llvm::PointerType::get(context(), 0),
               llvm::PointerType::get(context(), 0)},
              false);
          llvm::FunctionCallee strcmpFunc =
              module()->getOrInsertFunction("strcmp", strcmpType);
          llvm::Value *cmpResult = builder()->CreateCall(
              strcmpFunc, {matchPtr, patternPtr}, "match.strcmp");
          return builder()->CreateICmpEQ(
              cmpResult,
              llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
              "matchcmp");
        }
        return static_cast<llvm::Value *>(nullptr);
      }
      if (patternVal->getType() == target->getType()) {
        if (target->getType()->isIntegerTy()) {
          return builder()->CreateICmpEQ(target, patternVal, "matchcmp");
        }
        if (target->getType()->isFloatingPointTy()) {
          return builder()->CreateFCmpOEQ(target, patternVal, "matchcmp");
        }
      }
      return static_cast<llvm::Value *>(nullptr);
    };

    llvm::Value *cond = nullptr;
    std::function<llvm::Value *(ast::Pattern *, llvm::Value *,
                                 bool)> emitStructPattern =
        [&](ast::Pattern *structPattern, llvm::Value *rawValue,
            bool includeAlternatives) -> llvm::Value * {
      llvm::Value *structVal = rawValue;
      if (structVal->getType()->isPointerTy()) {
        auto structTypeIt = structTypes_.find(structPattern->structName);
        if (structTypeIt != structTypes_.end()) {
          structVal = builder()->CreateLoad(structTypeIt->second, structVal,
                                            "match.struct");
        }
      }
      if (!structVal->getType()->isStructTy()) {
        error("Struct pattern requires struct value at runtime");
        return nullptr;
      }
      auto *structTy = llvm::cast<llvm::StructType>(structVal->getType());
      llvm::Value *structCond = nullptr;
      for (size_t i = 0; i < structPattern->fieldPatterns.size(); ++i) {
        const auto &fieldPattern = structPattern->fieldPatterns[i];
        if (i >= structTy->getNumElements()) {
          error("Struct pattern field index out of range");
          break;
        }
        llvm::Value *fieldVal = builder()->CreateExtractValue(
            structVal, static_cast<unsigned>(i), "match.field");
        if (fieldPattern.nestedPattern) {
          llvm::Value *nestedCond =
              emitStructPattern(fieldPattern.nestedPattern.get(), fieldVal,
                                true);
          if (nestedCond) {
            structCond = structCond ? builder()->CreateAnd(
                                          structCond, nestedCond,
                                          "match.struct.and")
                                    : nestedCond;
          }
        } else if (!fieldPattern.bindingName.empty()) {
          boundNames.push_back(fieldPattern.bindingName);
          llvm::AllocaInst *binding = createEntryAlloca(
              fieldVal->getType(), fieldPattern.bindingName + ".bind");
          builder()->CreateStore(fieldVal, binding);
          namedValues_[fieldPattern.bindingName] = binding;
        } else if (fieldPattern.value) {
          auto evalFieldCond = [&](ast::Expression *fieldValue) -> llvm::Value * {
            llvm::Value *fieldCond = emitPatternCond(fieldValue, fieldVal);
            if (!fieldCond) {
              error("Unsupported struct field pattern comparison");
            }
            return fieldCond;
          };
          llvm::Value *fieldCond = evalFieldCond(fieldPattern.value.get());
          for (const auto &alternative : fieldPattern.alternatives) {
            if (!alternative) {
              continue;
            }
            llvm::Value *altCond = evalFieldCond(alternative.get());
            if (fieldCond && altCond) {
              fieldCond = builder()->CreateOr(fieldCond, altCond,
                                              "match.struct.or");
            } else if (!fieldCond) {
              fieldCond = altCond;
            }
          }
          if (fieldCond) {
            structCond = structCond ? builder()->CreateAnd(
                                          structCond, fieldCond,
                                          "match.struct.and")
                                    : fieldCond;
          }
        }
      }
      if (includeAlternatives) {
        for (const auto &alternativePattern :
             structPattern->alternativePatterns) {
          llvm::Value *altCond = emitStructPattern(
              alternativePattern.get(), rawValue, false);
          if (altCond) {
            structCond = structCond ? builder()->CreateOr(
                                          structCond, altCond,
                                          "match.struct.or")
                                    : altCond;
          }
        }
      }
      return structCond;
    };
    if (pattern && !pattern->structName.empty()) {
      cond = emitStructPattern(pattern, matchVal, true);
    } else if (!always && pattern && pattern->value) {
      cond = emitPatternCond(pattern->value.get(), matchVal);
      for (const auto &alternative : pattern->alternatives) {
        llvm::Value *altCond = emitPatternCond(alternative.get(), matchVal);
        if (altCond) {
          cond = cond ? builder()->CreateOr(cond, altCond, "matchor")
                      : altCond;
        }
      }
    }

    if (arm->guard) {
      llvm::Value *guardVal =
          generateExpression(cloneExpression(arm->guard.get()));
      if (guardVal) {
        guardVal = toBoolean(builder(), guardVal, "guard");
        cond = cond ? builder()->CreateAnd(cond, guardVal, "matchguard")
                    : guardVal;
      }
    }

    if (always) {
      builder()->CreateBr(bodyBBs[i]);
    } else if (cond) {
      builder()->CreateCondBr(cond, bodyBBs[i], nextBB);
    } else {
      builder()->CreateBr(nextBB);
    }

    func->insert(func->end(), bodyBBs[i]);
    builder()->SetInsertPoint(bodyBBs[i]);
    if (exprResultType) {
      auto *exprStmt = dynamic_cast<ast::ExprStmt *>(arm->body.get());
      if (!exprStmt || !exprStmt->expr) {
        error("Match expression arm must have an expression body");
      } else {
        llvm::Value *armVal = generateExpression(std::move(exprStmt->expr));
        if (armVal) {
          if (armVal->getType() != exprResultType) {
            auto *coerced = coerceScalarNumericType(armVal, exprResultType,
                                                    *builder(), "match.cast");
            if (!coerced) {
              error("Cannot convert match expression arm to result type");
            } else {
              armVal = coerced;
            }
          }
          if (armVal->getType() == exprResultType) {
            builder()->CreateStore(armVal, exprResultSlot);
          }
        }
      }
      if (!builder()->GetInsertBlock()->getTerminator()) {
        builder()->CreateBr(mergeBB);
      }
    } else {
      generateStatement(wrapSubstatementScope(std::move(arm->body)));
      if (!builder()->GetInsertBlock()->getTerminator()) {
        builder()->CreateBr(mergeBB);
      }
    }

    for (const auto &name : boundNames) {
      namedValues_.erase(name);
    }
  }

  func->insert(func->end(), endBB);
  builder()->SetInsertPoint(endBB);
  builder()->CreateBr(mergeBB);

  func->insert(func->end(), mergeBB);
  builder()->SetInsertPoint(mergeBB);
  if (exprResultType) {
    return builder()->CreateLoad(exprResultType, exprResultSlot,
                                 "match.expr.value");
  }
  return nullptr;
}

// 生成 try 语句
//
// 异常传播仍使用 setjmp/longjmp：throw 把值/类型标签写入全局槽，
// longjmp 到最近的 handler。catch 根据类型标签顺序匹配；未匹配的
// 异常会继续向外交给上一层 handler。
llvm::Value *
LLVMCodeGenerator::generateTryStmt(std::unique_ptr<ast::TryStmt> tryStmt) {
  if (sehExceptionModel_) {
    return generateTryStmtSeh(std::move(tryStmt));
  }
  llvm::Function *func = builder()->GetInsertBlock()->getParent();
  auto *excValue = getExceptionValueGlobal(module());
  auto *excType = getExceptionTypeGlobal(module());
  auto *excVTable = getExceptionVTableGlobal(module());
  auto *excHandler = getExceptionHandlerGlobal(module());
  llvm::PointerType *ptrTy = llvm::PointerType::getUnqual(context());
  llvm::Type *i64Ty = llvm::Type::getInt64Ty(context());

  llvm::BasicBlock *tryBB =
      llvm::BasicBlock::Create(context(), "trybody", func);
  llvm::BasicBlock *catchBB =
      llvm::BasicBlock::Create(context(), "catchdispatch");
  llvm::BasicBlock *finallyBB =
      llvm::BasicBlock::Create(context(), "tryfinally");
  llvm::BasicBlock *endBB =
      llvm::BasicBlock::Create(context(), "tryend");

  // 栈上的 jmp_buf；256 字节足够覆盖 glibc/MSVC 的 jmp_buf。
  llvm::AllocaInst *jmpBuf = builder()->CreateAlloca(
      llvm::ArrayType::get(llvm::Type::getInt8Ty(context()), 256), nullptr,
      "jmpbuf");
  jmpBuf->setAlignment(llvm::Align(16));

  llvm::AllocaInst *oldHandler =
      builder()->CreateAlloca(ptrTy, nullptr, "oldhandler");
  llvm::Value *prevHandler =
      builder()->CreateLoad(ptrTy, excHandler, "prev.handler");
  builder()->CreateStore(prevHandler, oldHandler);
  builder()->CreateStore(jmpBuf, excHandler);

llvm::Value *setjmpResult =
      emitSetjmpCall(jmpBuf, "setjmp.result");
  llvm::Value *thrown = builder()->CreateICmpNE(
      setjmpResult,
      llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
      "thrown");
  builder()->CreateCondBr(thrown, catchBB, tryBB);

  // try 体
  exceptionHandlerStack_.push_back(oldHandler);
  builder()->SetInsertPoint(tryBB);
  tryCleanupMarkers_.push_back(
      {deferExpressions_.size(), destructorEntries_.size()});
  generateStatement(std::move(tryStmt->tryBlock));
  tryCleanupMarkers_.pop_back();
  exceptionHandlerStack_.pop_back();
  if (!builder()->GetInsertBlock()->getTerminator()) {
    builder()->CreateBr(finallyBB);
  }

  // 正常路径：恢复外层 handler
  func->insert(func->end(), finallyBB);
  builder()->SetInsertPoint(finallyBB);
  llvm::Value *finallyPrev =
      builder()->CreateLoad(ptrTy, oldHandler, "prev.handler.finally");
  builder()->CreateStore(finallyPrev, excHandler);
  builder()->CreateBr(endBB);

  // 异常路径：先把全局 handler 恢复为外层 handler。这样 catch 体内部
  // 再次 throw 时会正确传播，而不是跳回已经失效的当前 jmp_buf。
  func->insert(func->end(), catchBB);
  builder()->SetInsertPoint(catchBB);
  // longjmp 返回后不能依赖跨 setjmp 的 SSA 值/寄存器，从栈槽重新加载。
  llvm::Value *catchPrev =
      builder()->CreateLoad(ptrTy, oldHandler, "prev.handler.catch");
  builder()->CreateStore(catchPrev, excHandler);

  // 生成“没有 catch 匹配”时的向外传播代码。
  auto emitRethrow = [&]() {
    llvm::Value *outerHandler =
        builder()->CreateLoad(ptrTy, excHandler, "outer.handler");
    llvm::BasicBlock *rethrowBB =
        llvm::BasicBlock::Create(context(), "rethrow", func);
    llvm::BasicBlock *abortBB =
        llvm::BasicBlock::Create(context(), "exc.abort", func);
    llvm::Value *noHandler = builder()->CreateICmpEQ(
        outerHandler, llvm::ConstantPointerNull::get(ptrTy), "no.handler");
    builder()->CreateCondBr(noHandler, abortBB, rethrowBB);

    builder()->SetInsertPoint(rethrowBB);
    llvm::FunctionCallee longjmpFn = module()->getOrInsertFunction(
        "longjmp", llvm::FunctionType::get(llvm::Type::getVoidTy(context()),
                                           {ptrTy,
                                            llvm::Type::getInt32Ty(context())},
                                           false));
    builder()->CreateCall(longjmpFn, {outerHandler,
                                      llvm::ConstantInt::get(
                                          llvm::Type::getInt32Ty(context()), 1)});
    builder()->CreateUnreachable();

    builder()->SetInsertPoint(abortBB);
    llvm::FunctionCallee abortFn = module()->getOrInsertFunction(
        "abort", llvm::FunctionType::get(llvm::Type::getVoidTy(context()),
                                         false));
    builder()->CreateCall(abortFn);
    builder()->CreateUnreachable();
  };

  if (tryStmt->catchStmts.empty()) {
    emitRethrow();
  } else {
    // 一次性读取异常值；类型标签在每个 catch 的 dispatch 块读取。
    llvm::Value *excWord =
        builder()->CreateLoad(i64Ty, excValue, "exc.word");

    llvm::BasicBlock *dispatchBB = catchBB;
    for (size_t i = 0; i < tryStmt->catchStmts.size(); ++i) {
      auto &catchStmt = *tryStmt->catchStmts[i];
      builder()->SetInsertPoint(dispatchBB);

      llvm::BasicBlock *bodyBB =
          llvm::BasicBlock::Create(context(), "catch.body", func);
      llvm::BasicBlock *nextBB =
          llvm::BasicBlock::Create(context(), "catch.next", func);

      if (catchStmt.catchTag == 0) {
        // catch(...) 或无法确定类型的 catch：接受所有异常。
        builder()->CreateBr(bodyBB);
      } else {
        llvm::Value *throwTag =
            builder()->CreateLoad(i64Ty, excType, "exc.tag");
        auto catchTags = exceptionTagsForCatch(catchStmt);
        if (catchTags.empty()) {
          catchTags.push_back(catchStmt.catchTag);
        }
        llvm::Value *matches = nullptr;
        for (int tag : catchTags) {
          llvm::Value *cmp = builder()->CreateICmpEQ(
              throwTag, llvm::ConstantInt::get(i64Ty, tag), "catch.tag.match");
          matches = matches ? builder()->CreateOr(matches, cmp, "catch.match")
                            : cmp;
        }

        // 类/接口指针异常带有对象 vtable，用动态类型匹配基类/派生类。
        auto catchClasses = exceptionClassNamesForCatch(catchStmt);
        bool hasVTableCandidates = false;
        for (const auto &className : catchClasses) {
          if (vtables_.count(className) > 0) {
            hasVTableCandidates = true;
            break;
          }
        }
        if (hasVTableCandidates) {
          llvm::Value *throwVTable =
              builder()->CreateLoad(ptrTy, excVTable, "catch.vtable");
          for (const auto &className : catchClasses) {
            auto vtableIt = vtables_.find(className);
            if (vtableIt == vtables_.end()) {
              continue;
            }
            llvm::Value *vtablePtr = llvm::ConstantExpr::getBitCast(
                vtableIt->second, ptrTy);
            llvm::Value *cmp = builder()->CreateICmpEQ(
                throwVTable, vtablePtr, "catch.vtable.match");
            matches = matches
                          ? builder()->CreateOr(matches, cmp,
                                                "catch.vtable.or")
                          : cmp;
          }
        }
        builder()->CreateCondBr(matches, bodyBB, nextBB);
      }

      builder()->SetInsertPoint(bodyBB);
      // 真正匹配到 catch 并进入 catch 体：本次展开结束，允许 catch 体内
      // 正常抛出新的异常。
      builder()->CreateStore(llvm::ConstantInt::getFalse(context()),
                             getExceptionUnwindingGlobal(module()));
      std::string paramName;
      llvm::Value *previousBinding = nullptr;
      bool hadPreviousBinding = false;
      if (catchStmt.param && !catchStmt.param->name.empty() &&
          catchStmt.param->name != "...") {
        paramName = catchStmt.param->name;
        auto binding = namedValues_.find(paramName);
        if (binding != namedValues_.end()) {
          previousBinding = binding->second;
          hadPreviousBinding = true;
        }

        llvm::Type *paramType = llvm::Type::getInt32Ty(context());
        if (catchStmt.param->type) {
          llvm::Type *generated = generateType(catchStmt.param->type.get());
          if (generated) {
            paramType = generated;
          }
        }
        llvm::AllocaInst *catchAlloca =
            createEntryAlloca(paramType, catchStmt.param->name);
        builder()->CreateStore(
            fromExceptionWord(builder(), excWord, paramType), catchAlloca);
        namedValues_[catchStmt.param->name] = catchAlloca;
      }

      generateStatement(std::move(catchStmt.body));

      // catch 参数只在 catch 体内部可见，避免泄漏到后续语句。
      if (!paramName.empty()) {
        if (hadPreviousBinding) {
          namedValues_[paramName] = previousBinding;
        } else {
          namedValues_.erase(paramName);
        }
      }

      if (!builder()->GetInsertBlock()->getTerminator()) {
        builder()->CreateBr(endBB);
      }
      dispatchBB = nextBB;
    }

    // 所有 catch 都不匹配：继续向外抛。
    builder()->SetInsertPoint(dispatchBB);
    emitRethrow();
  }

  func->insert(func->end(), endBB);
  builder()->SetInsertPoint(endBB);
  return nullptr;
}

// ---- Windows SEH 后端 ----
// 与 setjmp/longjmp 的差别：
//   * try 区域内的 call 改成 invoke，异常边指向本区域 landing pad；
//   * landing pad 是 __C_specific_handler 的 catch-all（catchswitch +
//     catchpad），pad 里只有 catchret，真正的分发在 pad 外的普通块里，
//     因此 defer/析构里的调用不需要 funclet bundle；
//   * throw 变成 RaiseException(C^ 异常码)，栈展开由系统完成；
//   * 异常穿过含 defer 的函数时，整函数作为 catch-all 区域执行清理后
//     再次 RaiseException 继续向外传播。
// 依赖 PE 加载器注册 .pdata，因此只在原生产物上可用（JIT 走 setjmp）。

namespace {
// C^ 自定义 SEH 异常码（0xE0000000 起为微软保留的用户自定义区间）。
constexpr uint32_t kCHatExceptionCode = 0xE0000CA7u;

// 给 catchswitch 接上 unwind 目标（异步状态表据此建立父子状态）。
// unwind to caller 的 catchswitch 根本没预留 unwind 目标操作数，
// setUnwindDest 会断言失败或覆盖 handler 槽，只能重建一条同形状的指令。
llvm::CatchSwitchInst *sehAttachUnwindDest(llvm::CatchSwitchInst *cs,
                                           llvm::BasicBlock *unwindDest) {
  if (cs->hasUnwindDest()) {
    cs->setUnwindDest(unwindDest);
    return cs;
  }
  llvm::CatchSwitchInst *replacement = llvm::CatchSwitchInst::Create(
      cs->getParentPad(), unwindDest, cs->getNumHandlers(), cs->getName(),
      cs);
  for (auto it = cs->handler_begin(); it != cs->handler_end(); ++it) {
    llvm::BasicBlock *handlerBB = *it;
    replacement->addHandler(handlerBB);
    auto *pad = llvm::cast<llvm::CatchPadInst>(handlerBB->getFirstNonPHI());
    pad->setCatchSwitch(replacement);
  }
  cs->eraseFromParent();
  return replacement;
}
} // namespace

void LLVMCodeGenerator::ensureSehPersonality(llvm::Function *function) {
  // 注意：没有 personality 时不能调 getPersonalityFn()——它内部只有
  // assert 保护，release 版 LLVM 会直接读不存在的 operand 槽并崩溃。
  if (!function || function->hasPersonalityFn()) {
    return;
  }
  llvm::PointerType *ptrTy = llvm::PointerType::getUnqual(context());
  llvm::FunctionCallee personality = module()->getOrInsertFunction(
      "__C_specific_handler",
      llvm::FunctionType::get(llvm::Type::getInt32Ty(context()),
                              {ptrTy, ptrTy, ptrTy, ptrTy}, false));
  function->setPersonalityFn(
      llvm::cast<llvm::Constant>(personality.getCallee()));
}

llvm::FunctionCallee LLVMCodeGenerator::getRaiseExceptionFn() {
  llvm::PointerType *ptrTy = llvm::PointerType::getUnqual(context());
  llvm::Type *i32Ty = llvm::Type::getInt32Ty(context());
  return module()->getOrInsertFunction(
      "RaiseException",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context()),
                              {i32Ty, i32Ty, i32Ty, ptrTy}, false));
}

void LLVMCodeGenerator::emitSehRaise(llvm::Value *code) {
  llvm::PointerType *ptrTy = llvm::PointerType::getUnqual(context());
  llvm::Type *i32Ty = llvm::Type::getInt32Ty(context());
  llvm::Value *exceptionCode =
      code ? code
           : llvm::ConstantInt::get(i32Ty, kCHatExceptionCode);
  if (exceptionCode->getType() != i32Ty) {
    exceptionCode = builder()->CreateIntCast(exceptionCode, i32Ty, false);
  }
  builder()->CreateCall(
      getRaiseExceptionFn(),
      {exceptionCode,
       llvm::ConstantInt::get(i32Ty, 1), // EXCEPTION_NONCONTINUABLE
       llvm::ConstantInt::get(i32Ty, 0),
       llvm::ConstantPointerNull::get(ptrTy)});
  builder()->CreateUnreachable();
}

bool LLVMCodeGenerator::convertCallsToInvokes(
    llvm::ArrayRef<llvm::BasicBlock *> blocks, llvm::BasicBlock *lpad) {
  bool changed = false;
  std::vector<llvm::BasicBlock *> work(blocks.begin(), blocks.end());
  std::unordered_set<llvm::BasicBlock *> seen(blocks.begin(), blocks.end());
  for (size_t index = 0; index < work.size(); ++index) {
    llvm::BasicBlock *cur = work[index];
    while (cur && cur->getTerminator()) {
      llvm::CallInst *target = nullptr;
      for (auto &inst : *cur) {
        auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
        if (!call) {
          continue;
        }
        // catchpad/catchswitch 等 token 型指令不是普通调用。
        if (call->getType()->isTokenTy()) {
          continue;
        }
        // intrinsic（llvm.eh.*、llvm.dbg.* 等）不会抛异常。
        if (llvm::isa<llvm::IntrinsicInst>(call)) {
          continue;
        }
        if (call->hasFnAttr(llvm::Attribute::NoUnwind)) {
          continue;
        }
        target = call;
        break;
      }
      if (!target) {
        break;
      }
      // 在 call 之后切块，把后半段搬进 continuation 块。
      llvm::BasicBlock *cont = cur->splitBasicBlock(
          target->getIterator()->getNextNode(), "invoke.cont");
      llvm::Instruction *branch = cur->getTerminator();
      branch->eraseFromParent();

      std::vector<llvm::Value *> args(target->arg_begin(), target->arg_end());
      // void 调用不能带名字，否则 LLVM 的 IR 校验器会报错。
      std::string invokeName;
      if (!target->getType()->isVoidTy() && target->hasName()) {
        invokeName = (target->getName() + ".inv").str();
      }
      auto *invoke = llvm::InvokeInst::Create(
          target->getFunctionType(), target->getCalledOperand(), cont, lpad,
          args, invokeName, cur);
      invoke->setCallingConv(target->getCallingConv());
      invoke->setAttributes(target->getAttributes());
      if (!target->getType()->isVoidTy()) {
        target->replaceAllUsesWith(invoke);
      }
      target->eraseFromParent();
      changed = true;
      if (seen.insert(cont).second) {
        work.push_back(cont);
      }
      cur = cont;
    }
  }
  return changed;
}

llvm::BasicBlock *LLVMCodeGenerator::emitSehLandingPad(
    llvm::Function *function, const std::string &prefix,
    llvm::BasicBlock *&dispatchBB, llvm::Value *&padToken) {
  llvm::PointerType *ptrTy = llvm::PointerType::getUnqual(context());
  ensureSehPersonality(function);

  llvm::BasicBlock *lpadBB =
      llvm::BasicBlock::Create(context(), prefix + ".lpad");
  llvm::BasicBlock *padBB =
      llvm::BasicBlock::Create(context(), prefix + ".pad");
  dispatchBB = llvm::BasicBlock::Create(context(), prefix + ".dispatch");

  function->insert(function->end(), lpadBB);
  builder()->SetInsertPoint(lpadBB);
  auto *catchSwitch = builder()->CreateCatchSwitch(
      llvm::ConstantTokenNone::get(context()), nullptr, 1, prefix + ".cs");
  catchSwitch->addHandler(padBB);

  function->insert(function->end(), padBB);
  builder()->SetInsertPoint(padBB);
  auto *catchPad = builder()->CreateCatchPad(
      catchSwitch, {llvm::ConstantPointerNull::get(ptrTy)}, prefix + ".pad.tok");
  padToken = catchPad;
  function->insert(function->end(), dispatchBB);
  builder()->CreateCatchRet(catchPad, dispatchBB);
  builder()->SetInsertPoint(dispatchBB);
  return lpadBB;
}

bool LLVMCodeGenerator::emitSehFunctionCleanupRegion(
    llvm::Function *function) {
  if (!function || function->empty()) {
    return false;
  }
  llvm::Type *i32Ty = llvm::Type::getInt32Ty(context());
  llvm::PointerType *ptrTy = llvm::PointerType::getUnqual(context());

  // 异步展开（模块标志 eh-asynch）按基本块状态表派发异常：入口块末尾放一个
  // invoke llvm.seh.try.begin()，整函数才进入“函数清理区域”状态，访存/除法
  // 这类非 call 指令上的硬件异常（访问违例、除零）才会落到 fn.lpad。
  // 静态 alloca 必须留在入口块，所以把 alloca 之后的指令切到 fn.body。
  llvm::BasicBlock *entryBB = &function->getEntryBlock();
  llvm::Instruction *splitBefore = nullptr;
  for (auto &inst : *entryBB) {
    if (llvm::isa<llvm::AllocaInst>(inst)) {
      splitBefore = inst.getNextNode();
    }
  }
  if (!splitBefore) {
    splitBefore = &entryBB->front();
  }
  llvm::BasicBlock *bodyStartBB =
      entryBB->splitBasicBlock(splitBefore, "fn.body");

  // 此刻共享清理链尚未生成，函数里的块就是函数体。
  std::vector<llvm::BasicBlock *> body;
  for (auto &bb : *function) {
    body.push_back(&bb);
  }

  llvm::BasicBlock *dispatchBB = nullptr;
  llvm::Value *padToken = nullptr;
  llvm::BasicBlock *lpadBB =
      emitSehLandingPad(function, "fn", dispatchBB, padToken);

  entryBB->getTerminator()->eraseFromParent();
  builder()->SetInsertPoint(entryBB);
  builder()->CreateInvoke(
      llvm::Intrinsic::getDeclaration(module(), llvm::Intrinsic::seh_try_begin),
      bodyStartBB, lpadBB);

  // 函数内其余顶层 catchswitch（try 区域的 landing pad）挂到本区域下：
  // 同步语义不变（catchpad 体只有 catchret，不可能抛异常），但异步状态表
  // 能沿 catchswitch 的 unwind 目标建立父子状态，内层区域的
  // SEHUnwindMap[state].ToState 会指回函数级状态。
  for (auto *bb : body) {
    auto *term = bb->getTerminator();
    if (!term) {
      continue;
    }
    if (auto *cs = llvm::dyn_cast<llvm::CatchSwitchInst>(term)) {
      if (!cs->getUnwindDest()) {
        sehAttachUnwindDest(cs, lpadBB);
      }
    }
  }

  // funclet 内部的块不能改调用：invoke 的 unwind 目标必须落在同一个
  // funclet 的 pad 上，跨 funclet 会直接让 IR 非法。
  std::vector<llvm::BasicBlock *> convertible;
  for (auto *bb : body) {
    bool inFunclet = false;
    for (auto &inst : *bb) {
      if (llvm::isa<llvm::CatchPadInst>(inst) ||
          llvm::isa<llvm::CatchSwitchInst>(inst) ||
          llvm::isa<llvm::CleanupPadInst>(inst) ||
          llvm::isa<llvm::CleanupReturnInst>(inst)) {
        inFunclet = true;
        break;
      }
    }
    if (!inFunclet) {
      convertible.push_back(bb);
    }
  }
  convertCallsToInvokes(convertible, lpadBB);

  // 异常穿过本函数：先把本函数的 defer/析构全部走一遍（flag 已消费的
  // 不会再跑），再带着原始异常码继续向外抛。已实测：从 handler
  // funclet 里重新 RaiseException 不会被本帧再次捕获。
  builder()->SetInsertPoint(dispatchBB);
  llvm::Function *exceptionCodeFn = llvm::Intrinsic::getDeclaration(
      module(), llvm::Intrinsic::eh_exceptioncode);
  llvm::Value *code =
      builder()->CreateCall(exceptionCodeFn, {padToken}, "seh.code");
  emitCombinedCleanup(0, 0, false);
  if (!builder()->GetInsertBlock()->getTerminator()) {
    builder()->CreateCall(
        getRaiseExceptionFn(),
        {code, llvm::ConstantInt::get(i32Ty, 1),
         llvm::ConstantInt::get(i32Ty, 0),
         llvm::ConstantPointerNull::get(ptrTy)});
    builder()->CreateUnreachable();
  }
  return true;
}

llvm::Value *LLVMCodeGenerator::generateTryStmtSeh(
    std::unique_ptr<ast::TryStmt> tryStmt) {
  llvm::Function *func = builder()->GetInsertBlock()->getParent();
  auto *excValue = getExceptionValueGlobal(module());
  auto *excType = getExceptionTypeGlobal(module());
  auto *excVTable = getExceptionVTableGlobal(module());
  llvm::PointerType *ptrTy = llvm::PointerType::getUnqual(context());
  llvm::Type *i64Ty = llvm::Type::getInt64Ty(context());
  llvm::Type *i32Ty = llvm::Type::getInt32Ty(context());

  ensureSehPersonality(func);

  std::unordered_set<llvm::BasicBlock *> before;
  for (auto &bb : *func) {
    before.insert(&bb);
  }

  llvm::BasicBlock *beginBB =
      llvm::BasicBlock::Create(context(), "try.begin", func);
  llvm::BasicBlock *tryBB =
      llvm::BasicBlock::Create(context(), "trybody", func);
  llvm::BasicBlock *endBB = llvm::BasicBlock::Create(context(), "tryend");
  builder()->CreateBr(beginBB);
  builder()->SetInsertPoint(tryBB);

  // try 块内的 defer/析构在异常路径上由本区域的 landing pad 执行。
  const size_t deferStart = deferExpressions_.size();
  const size_t dtorStart = destructorEntries_.size();
  tryCleanupMarkers_.push_back({deferStart, dtorStart});
  generateStatement(std::move(tryStmt->tryBlock));
  tryCleanupMarkers_.pop_back();
  llvm::BasicBlock *fallthroughBB = builder()->GetInsertBlock();

  std::vector<llvm::BasicBlock *> region;
  for (auto &bb : *func) {
    if (!before.count(&bb) && &bb != endBB) {
      region.push_back(&bb);
    }
  }

  llvm::BasicBlock *dispatchBB = nullptr;
  llvm::Value *padToken = nullptr;
  llvm::BasicBlock *lpadBB =
      emitSehLandingPad(func, "catch", dispatchBB, padToken);

  // 异步展开：try.begin 把 try 区域标成“本 try 状态”，正常出口的
  // try.end 把状态还回父状态（没有父区域时即 -1）。这样 try 块里
  // 访存/除法指令上的硬件异常也会进入 catch.lpad。
  llvm::Function *tryBeginFn = llvm::Intrinsic::getDeclaration(
      module(), llvm::Intrinsic::seh_try_begin);
  llvm::Function *tryEndFn = llvm::Intrinsic::getDeclaration(
      module(), llvm::Intrinsic::seh_try_end);
  builder()->SetInsertPoint(beginBB);
  builder()->CreateInvoke(tryBeginFn, tryBB, lpadBB);
  if (!fallthroughBB->getTerminator()) {
    builder()->SetInsertPoint(fallthroughBB);
    builder()->CreateInvoke(tryEndFn, endBB, lpadBB);
  }

  // 嵌套在本 try 块内的 try 区域：其 landing pad 的 unwind 目标挂到本层
  // lpad，异步状态表据此把内层状态的父状态指到本层。
  for (auto *bb : region) {
    auto *term = bb->getTerminator();
    if (!term) {
      continue;
    }
    if (auto *cs = llvm::dyn_cast<llvm::CatchSwitchInst>(term)) {
      if (!cs->getUnwindDest()) {
        sehAttachUnwindDest(cs, lpadBB);
      }
    }
  }

  convertCallsToInvokes(region, lpadBB);

  // 分发：先确认是本语言抛出的异常（RaiseException 带自定义码），
  // 再执行 try 块作用域的清理，最后按类型匹配 catch。
  builder()->SetInsertPoint(dispatchBB);
  llvm::Function *exceptionCodeFn = llvm::Intrinsic::getDeclaration(
      module(), llvm::Intrinsic::eh_exceptioncode);
  llvm::Value *code =
      builder()->CreateCall(exceptionCodeFn, {padToken}, "seh.code");
  llvm::Value *isOurs = builder()->CreateICmpEQ(
      code, llvm::ConstantInt::get(i32Ty, kCHatExceptionCode), "seh.ours");

  llvm::BasicBlock *cleanupBB =
      llvm::BasicBlock::Create(context(), "catch.cleanup", func);
  llvm::BasicBlock *foreignBB =
      llvm::BasicBlock::Create(context(), "catch.foreign", func);
  builder()->CreateCondBr(isOurs, cleanupBB, foreignBB);

  builder()->SetInsertPoint(foreignBB);
  // 不是本语言抛出的异常（SEH/硬件异常等）：原样继续向外抛。
  emitSehRaise(code);

  builder()->SetInsertPoint(cleanupBB);
  emitCombinedCleanup(deferStart, dtorStart, false);

  llvm::BasicBlock *catchBB =
      llvm::BasicBlock::Create(context(), "catchdispatch", func);
  if (!builder()->GetInsertBlock()->getTerminator()) {
    builder()->CreateBr(catchBB);
  }

  auto emitRethrow = [&]() { emitSehRaise(); };

  builder()->SetInsertPoint(catchBB);
  if (tryStmt->catchStmts.empty()) {
    emitRethrow();
  } else {
    llvm::Value *excWord =
        builder()->CreateLoad(i64Ty, excValue, "exc.word");

    llvm::BasicBlock *dispatchBB2 = catchBB;
    for (size_t i = 0; i < tryStmt->catchStmts.size(); ++i) {
      auto &catchStmt = *tryStmt->catchStmts[i];
      builder()->SetInsertPoint(dispatchBB2);

      llvm::BasicBlock *bodyBB =
          llvm::BasicBlock::Create(context(), "catch.body", func);
      llvm::BasicBlock *nextBB =
          llvm::BasicBlock::Create(context(), "catch.next", func);

      // 类型匹配逻辑与 setjmp 后端一致：数值类型精确匹配，catch (...)
      // 接受全部，类/接口指针按类型标签与 vtable 匹配。
      if (catchStmt.catchTag == 0) {
        builder()->CreateBr(bodyBB);
      } else {
        llvm::Value *throwTag =
            builder()->CreateLoad(i64Ty, excType, "exc.tag");
        auto catchTags = exceptionTagsForCatch(catchStmt);
        if (catchTags.empty()) {
          catchTags.push_back(catchStmt.catchTag);
        }
        llvm::Value *matches = nullptr;
        for (int tag : catchTags) {
          llvm::Value *cmp = builder()->CreateICmpEQ(
              throwTag, llvm::ConstantInt::get(i64Ty, tag), "catch.tag.match");
          matches = matches ? builder()->CreateOr(matches, cmp, "catch.match")
                            : cmp;
        }

        auto catchClasses = exceptionClassNamesForCatch(catchStmt);
        bool hasVTableCandidates = false;
        for (const auto &className : catchClasses) {
          if (vtables_.count(className) > 0) {
            hasVTableCandidates = true;
            break;
          }
        }
        if (hasVTableCandidates) {
          llvm::Value *throwVTable =
              builder()->CreateLoad(ptrTy, excVTable, "catch.vtable");
          for (const auto &className : catchClasses) {
            auto vtableIt = vtables_.find(className);
            if (vtableIt == vtables_.end()) {
              continue;
            }
            llvm::Value *vtablePtr = llvm::ConstantExpr::getBitCast(
                vtableIt->second, ptrTy);
            llvm::Value *cmp = builder()->CreateICmpEQ(
                throwVTable, vtablePtr, "catch.vtable.match");
            matches = matches ? builder()->CreateOr(matches, cmp,
                                                    "catch.vtable.or")
                              : cmp;
          }
        }
        builder()->CreateCondBr(matches, bodyBB, nextBB);
      }

      builder()->SetInsertPoint(bodyBB);
      // 真正匹配到 catch 并进入 catch 体：本次展开结束，允许 catch 体内
      // 正常抛出新的异常。
      builder()->CreateStore(llvm::ConstantInt::getFalse(context()),
                             getExceptionUnwindingGlobal(module()));
      std::string paramName;
      llvm::Value *previousBinding = nullptr;
      bool hadPreviousBinding = false;
      if (catchStmt.param && !catchStmt.param->name.empty() &&
          catchStmt.param->name != "...") {
        paramName = catchStmt.param->name;
        auto binding = namedValues_.find(paramName);
        if (binding != namedValues_.end()) {
          previousBinding = binding->second;
          hadPreviousBinding = true;
        }
        llvm::Type *paramType = llvm::Type::getInt32Ty(context());
        if (catchStmt.param->type) {
          llvm::Type *generated = generateType(catchStmt.param->type.get());
          if (generated) {
            paramType = generated;
          }
        }
        llvm::AllocaInst *catchAlloca =
            createEntryAlloca(paramType, catchStmt.param->name);
        builder()->CreateStore(
            fromExceptionWord(builder(), excWord, paramType), catchAlloca);
        namedValues_[catchStmt.param->name] = catchAlloca;
      }

      generateStatement(std::move(catchStmt.body));

      if (!paramName.empty()) {
        if (hadPreviousBinding) {
          namedValues_[paramName] = previousBinding;
        } else {
          namedValues_.erase(paramName);
        }
      }

      if (!builder()->GetInsertBlock()->getTerminator()) {
        builder()->CreateBr(endBB);
      }
      dispatchBB2 = nextBB;
    }

    builder()->SetInsertPoint(dispatchBB2);
    emitRethrow();
  }

  func->insert(func->end(), endBB);
  builder()->SetInsertPoint(endBB);
  return nullptr;
}

// 生成 throw 语句
llvm::Value *LLVMCodeGenerator::generateThrowStmt(
    std::unique_ptr<ast::ThrowStmt> throwStmt) {
  llvm::Function *func = builder()->GetInsertBlock()->getParent();
  auto *excValue = getExceptionValueGlobal(module());
  auto *excType = getExceptionTypeGlobal(module());
  auto *excHandler = getExceptionHandlerGlobal(module());
  auto *excUnwinding = getExceptionUnwindingGlobal(module());
  llvm::PointerType *ptrTy = llvm::PointerType::getUnqual(context());

  // 异常展开期间（defer / 析构里）再次抛出：不允许二次异常，直接 terminate。
  llvm::BasicBlock *throwProceedBB =
      llvm::BasicBlock::Create(context(), "throw.proceed", func);
  llvm::BasicBlock *doubleThrowBB =
      llvm::BasicBlock::Create(context(), "throw.double", func);
  llvm::Value *unwindingNow =
      builder()->CreateLoad(llvm::Type::getInt1Ty(context()), excUnwinding,
                            "throw.unwinding");
  builder()->CreateCondBr(unwindingNow, doubleThrowBB, throwProceedBB);

  builder()->SetInsertPoint(doubleThrowBB);
  builder()->CreateCall(
      module()->getOrInsertFunction("abort",
                                    llvm::FunctionType::get(
                                        llvm::Type::getVoidTy(context()), false)),
      {});
  builder()->CreateUnreachable();

  builder()->SetInsertPoint(throwProceedBB);

  // 无表达式的 `throw;` 是重新抛出：保留当前异常值和类型标签，
  // 这样外层具体类型的 catch 仍能匹配原始异常。
  if (throwStmt->expr) {
    std::shared_ptr<types::Type> thrownSemanticType;
    if (semanticModel_) {
      thrownSemanticType = getExpressionSemanticType(throwStmt->expr.get());
    }
    llvm::Value *value = generateExpression(std::move(throwStmt->expr));
    if (!value) {
      value = llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0);
    }
    llvm::Type *aggregateThrowType = nullptr;
    if (thrownSemanticType) {
      auto stripped = thrownSemanticType;
      while (stripped &&
             (stripped->isReference() || stripped->isReadonly())) {
        if (stripped->isReference()) {
          auto ref = std::dynamic_pointer_cast<types::ReferenceType>(stripped);
          stripped = ref ? ref->getBaseType() : nullptr;
        } else {
          stripped = stripped->getBaseType();
        }
      }
      if (stripped) {
        llvm::Type *lowered = lowerSemanticType(stripped);
        if (lowered &&
            (lowered->isStructTy() || lowered->isArrayTy())) {
          aggregateThrowType = lowered;
        }
      }
    }
    llvm::Value *word = nullptr;
    if (aggregateThrowType) {
      llvm::Value *sourcePtr = nullptr;
      if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value);
          alloca && alloca->getAllocatedType() == aggregateThrowType) {
        sourcePtr = alloca;
      } else if (value->getType() == aggregateThrowType) {
        llvm::AllocaInst *tmp =
            createEntryAlloca(aggregateThrowType, "throw.agg.tmp");
        builder()->CreateStore(value, tmp);
        sourcePtr = tmp;
      } else {
        error("Unsupported aggregate value representation in throw",
              throwStmt.get());
        return nullptr;
      }
      uint64_t byteSize = module()
                              ->getDataLayout()
                              .getTypeAllocSize(aggregateThrowType)
                              .getFixedValue();
      if (byteSize > 4096) {
        error("Thrown struct/array value exceeds exception storage limit "
              "(4096 bytes)",
              throwStmt.get());
        return nullptr;
      }
      auto *buffer = getExceptionStructStorageGlobal(module());
      llvm::Type *i32Ty = llvm::Type::getInt32Ty(context());
      llvm::Value *zero32 = llvm::ConstantInt::get(i32Ty, 0);
      llvm::Value *dst = builder()->CreateInBoundsGEP(
          buffer->getValueType(), buffer, {zero32, zero32},
          "throw.agg.dst");
      llvm::Value *aggValue = builder()->CreateLoad(
          aggregateThrowType, sourcePtr, "throw.agg.value");
      builder()->CreateStore(aggValue, dst);
      word = builder()->CreatePtrToInt(dst, llvm::Type::getInt64Ty(context()),
                                       "throw.agg.ptr");
    } else {
      word = toExceptionWord(builder(), value);
    }
    builder()->CreateStore(word, excValue);
    builder()->CreateStore(
        llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()),
                               throwStmt->exceptionTag),
        excType);

    // 类/接口指针异常记录对象 vtable，用于 catch 的动态类型匹配。
    llvm::Value *dynamicVTable =
        llvm::ConstantPointerNull::get(ptrTy);
    if (throwStmt->exceptionTypeIsPointer &&
        !throwStmt->exceptionTypeName.empty() &&
        (interfaceNames_.count(throwStmt->exceptionTypeName) > 0 ||
         classesWithVTable_.count(throwStmt->exceptionTypeName) > 0)) {
      llvm::Value *dataPtr = value;
      if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value)) {
        if (alloca->getAllocatedType()->isPointerTy()) {
          dataPtr = builder()->CreateLoad(ptrTy, alloca, "throw.iface.data");
        }
      }
      if (dataPtr->getType()->isPointerTy()) {
        dynamicVTable =
            builder()->CreateLoad(ptrTy, dataPtr, "throw.vtable");
      }
    }
    auto *excVTable = getExceptionVTableGlobal(module());
    builder()->CreateStore(dynamicVTable, excVTable);
  }

  // 从抛出点开始进入异常展开状态，直到某个 catch 体真正开始执行才复位。
  builder()->CreateStore(llvm::ConstantInt::getTrue(context()), excUnwinding);

  // SEH：抛出点不做任何清理，交给最近区域的 landing pad 在展开时执行；
  // 没有 handler 时由系统继续向外抛，未捕获则进程终止。
  if (sehExceptionModel_) {
    emitSehRaise();
    llvm::BasicBlock *deadBB =
        llvm::BasicBlock::Create(context(), "throw.dead", func);
    builder()->SetInsertPoint(deadBB);
    return nullptr;
  }

  // throw 只清理到最近 try 的清理起点；catch 之外的 defer/析构
  // 应继续留在活动状态，等真正离开对应作用域时再执行。
  if (!tryCleanupMarkers_.empty()) {
    auto marker = tryCleanupMarkers_.back();
    emitCombinedCleanup(marker.deferStart, marker.destructorStart, false);
  } else {
    emitCombinedCleanup(0, 0, false);
  }

  llvm::Value *handler =
      builder()->CreateLoad(ptrTy, excHandler, "handler");
  llvm::BasicBlock *throwBB =
      llvm::BasicBlock::Create(context(), "throw", func);
  llvm::BasicBlock *abortBB =
      llvm::BasicBlock::Create(context(), "throw.abort", func);
  llvm::Value *noHandler = builder()->CreateICmpEQ(
      handler, llvm::ConstantPointerNull::get(ptrTy), "no.handler");
  builder()->CreateCondBr(noHandler, abortBB, throwBB);

  builder()->SetInsertPoint(throwBB);
  llvm::FunctionCallee longjmpFn = module()->getOrInsertFunction(
      "longjmp", llvm::FunctionType::get(llvm::Type::getVoidTy(context()),
                                         {ptrTy,
                                          llvm::Type::getInt32Ty(context())},
                                         false));
  builder()->CreateCall(longjmpFn, {handler,
                                    llvm::ConstantInt::get(
                                        llvm::Type::getInt32Ty(context()), 1)});
  builder()->CreateUnreachable();

  builder()->SetInsertPoint(abortBB);
  llvm::FunctionCallee abortFn = module()->getOrInsertFunction(
      "abort", llvm::FunctionType::get(llvm::Type::getVoidTy(context()),
                                       false));
  builder()->CreateCall(abortFn);
  builder()->CreateUnreachable();
  return nullptr;
}

// 生成 defer 语句。defer 表达式在函数级收集；额外记录一个 i1 标志，
// 表示该 defer 语句在运行时是否真的执行到了。这样在 return/throw
// 的清理路径上不会误执行未进入分支中的 defer。
llvm::Value *LLVMCodeGenerator::generateDeferStmt(
    std::unique_ptr<ast::DeferStmt> deferStmt) {
  const ast::DeferStmt *deferNode = deferStmt.get();
  llvm::Function *func = builder()->GetInsertBlock()->getParent();
  llvm::IRBuilder<> entryBuilder(&func->getEntryBlock(),
                                 func->getEntryBlock().begin());
  if (deferBodyGenerationDepth_ > 0 && !localDeferScopes_.empty()) {
    llvm::AllocaInst *localFlag = entryBuilder.CreateAlloca(
        llvm::Type::getInt1Ty(context()), nullptr, "defer.local");
    entryBuilder.CreateStore(
        llvm::ConstantInt::getFalse(context()), localFlag);
    builder()->CreateStore(llvm::ConstantInt::getTrue(context()), localFlag);
    LocalDeferEntry entry;
    entry.flag = localFlag;
    if (deferStmt->body) {
      entry.stmt = std::move(deferStmt->body);
    } else {
      entry.expr = std::move(deferStmt->expr);
    }
    localDeferScopes_.back().push_back(std::move(entry));
    return nullptr;
  }
  llvm::AllocaInst *flag = entryBuilder.CreateAlloca(
      llvm::Type::getInt64Ty(context()), nullptr, "defer.count");
  entryBuilder.CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), 0), flag);
  llvm::Value *oldCount = builder()->CreateLoad(
      llvm::Type::getInt64Ty(context()), flag, "defer.count.old");
  llvm::Value *newCount = builder()->CreateAdd(
      oldCount, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), 1),
      "defer.count.new");
  builder()->CreateStore(newCount, flag);

  if (deferStmt->body) {
    deferExpressions_.push_back(nullptr);
    deferStatements_.push_back(std::move(deferStmt->body));
  } else {
    deferExpressions_.push_back(std::move(deferStmt->expr));
    deferStatements_.push_back(nullptr);
  }
  deferFlags_.push_back(flag);
  // 共享清理链在函数末尾才生成 defer 体，这里快照注册点的词法绑定，
  // 保证同名变量被后续声明遮蔽时仍解析到正确的内存。
  deferBindings_.push_back(
      std::make_shared<std::unordered_map<std::string, llvm::Value *>>(
          namedValues_));
  auto scopeRangeIt = deferScopeRanges_.find(deferNode);
  if (scopeRangeIt != deferScopeRanges_.end()) {
    deferSiteScopes_.push_back(scopeRangeIt->second);
  } else {
    deferSiteScopes_.push_back({-1, -1});
  }
  deferSequence_.push_back(nextCleanupSequence_++);
  return nullptr;
}

// 生成按 LIFO 顺序执行 defer 的代码。每个 defer 都受其运行时 flag
// 保护；consumeExpressions 为 true 时移动原始 AST（函数正常结束），
// 否则克隆 AST（return/throw 路径，后续路径仍需使用原始节点）。
void LLVMCodeGenerator::emitDeferCleanup(bool consumeExpressions) {
  emitDeferCleanupFrom(0, consumeExpressions);
}

void LLVMCodeGenerator::emitDeferCleanupFrom(size_t startIndex,
                                             bool consumeExpressions) {
  if (deferExpressions_.empty() || startIndex >= deferExpressions_.size()) {
    return;
  }
  for (size_t i = deferExpressions_.size(); i-- > startIndex;) {
    emitSingleDefer(i, consumeExpressions);
  }
}

void LLVMCodeGenerator::emitSingleDefer(size_t i, bool consumeExpressions) {
  (void)consumeExpressions;
  if (i >= deferExpressions_.size()) {
    return;
  }
  auto &deferExpr = deferExpressions_[i];
  auto *deferBody =
      i < deferStatements_.size() ? deferStatements_[i].get() : nullptr;
  if (!deferExpr && !deferBody) {
    return;
  }
  llvm::Function *func = currentFunction_;
  if (!func) {
    return;
  }
  llvm::AllocaInst *flag =
      i < deferFlags_.size() ? deferFlags_[i] : nullptr;
  if (!flag) {
    return;
  }

  llvm::BasicBlock *checkBB =
      llvm::BasicBlock::Create(context(), "defer.check", func);
  llvm::BasicBlock *bodyBB =
      llvm::BasicBlock::Create(context(), "defer.then", func);
  llvm::BasicBlock *mergeBB =
      llvm::BasicBlock::Create(context(), "defer.cont", func);
  builder()->CreateBr(checkBB);

  builder()->SetInsertPoint(checkBB);
  llvm::Value *count = builder()->CreateLoad(
      llvm::Type::getInt64Ty(context()), flag, "defer.count");
  llvm::Value *active = builder()->CreateICmpSGT(
      count, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), 0),
      "defer.active");
  builder()->CreateCondBr(active, bodyBB, mergeBB);

  builder()->SetInsertPoint(bodyBB);
  // 先消费一次注册计数再执行 defer 体：defer 体里抛出的异常若被外层 catch /
  // 清理区域接住并再次进入清理链，已执行的这条 defer 不会重复运行。
  llvm::Value *currentCount = builder()->CreateLoad(
      llvm::Type::getInt64Ty(context()), flag, "defer.count.current");
  llvm::Value *nextCount = builder()->CreateSub(
      currentCount,
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context()), 1),
      "defer.count.next");
  builder()->CreateStore(nextCount, flag);
  localDeferScopes_.emplace_back();
  ++deferBodyGenerationDepth_;
  // 共享清理链可能远在注册点之后生成：临时恢复注册点的词法绑定，
  // 让 defer 体里的变量解析到注册时可见的那一份（当前绑定作为兜底，
  // 以支持 defer 体引用稍后声明的变量）。
  std::unordered_map<std::string, llvm::Value *> savedBindings;
  bool bindingsSwapped = false;
  if (i < deferBindings_.size() && deferBindings_[i]) {
    savedBindings = namedValues_;
    for (const auto &kv : *deferBindings_[i]) {
      namedValues_[kv.first] = kv.second;
    }
    bindingsSwapped = true;
  }
  if (deferExpr) {
    auto cloned = ast::cloneExprWithSubst(deferExpr.get(), {});
    if (cloned) {
      registerClonedExpressionTypes(deferExpr.get(), cloned.get());
      generateExpression(std::move(cloned));
    }
  } else if (deferBody) {
    auto cloned = ast::cloneStmtWithSubst(deferBody, {});
    if (cloned) {
      registerClonedStatementTypes(deferBody, cloned.get());
      generateStatement(std::move(cloned));
    }
  }
  if (bindingsSwapped) {
    namedValues_ = std::move(savedBindings);
  }
  std::vector<LocalDeferEntry> localEntries;
  if (!localDeferScopes_.empty()) {
    localEntries = std::move(localDeferScopes_.back());
    localDeferScopes_.pop_back();
  }
  if (builder()->GetInsertBlock() &&
      !builder()->GetInsertBlock()->getTerminator()) {
    emitLocalDeferCleanup(localEntries);
  }
  --deferBodyGenerationDepth_;
  if (builder()->GetInsertBlock() &&
      !builder()->GetInsertBlock()->getTerminator()) {
    builder()->CreateBr(checkBB);
  }
  builder()->SetInsertPoint(mergeBB);
}

void LLVMCodeGenerator::emitLocalDeferCleanup(
    std::vector<LocalDeferEntry> &entries) {
  for (size_t i = entries.size(); i-- > 0;) {
    LocalDeferEntry &entry = entries[i];
    if (!entry.flag) {
      continue;
    }
    llvm::Function *func = currentFunction_;
    if (!func) {
      continue;
    }
    llvm::BasicBlock *checkBB =
        llvm::BasicBlock::Create(context(), "defer.local.check", func);
    llvm::BasicBlock *bodyBB =
        llvm::BasicBlock::Create(context(), "defer.local.then", func);
    llvm::BasicBlock *mergeBB =
        llvm::BasicBlock::Create(context(), "defer.local.cont", func);
    builder()->CreateBr(checkBB);
    builder()->SetInsertPoint(checkBB);
    llvm::Value *active =
        builder()->CreateLoad(llvm::Type::getInt1Ty(context()), entry.flag,
                              "defer.local.active");
    builder()->CreateCondBr(active, bodyBB, mergeBB);
    builder()->SetInsertPoint(bodyBB);
    builder()->CreateStore(
        llvm::ConstantInt::getFalse(context()), entry.flag);
    localDeferScopes_.emplace_back();
    if (entry.expr) {
      auto cloned = ast::cloneExprWithSubst(entry.expr.get(), {});
      if (cloned) {
        registerClonedExpressionTypes(entry.expr.get(), cloned.get());
        generateExpression(std::move(cloned));
      }
    } else if (entry.stmt) {
      auto cloned = ast::cloneStmtWithSubst(entry.stmt.get(), {});
      if (cloned) {
        registerClonedStatementTypes(entry.stmt.get(), cloned.get());
        generateStatement(std::move(cloned));
      }
    }
    std::vector<LocalDeferEntry> nestedEntries;
    if (!localDeferScopes_.empty()) {
      nestedEntries = std::move(localDeferScopes_.back());
      localDeferScopes_.pop_back();
    }
    if (builder()->GetInsertBlock() &&
        !builder()->GetInsertBlock()->getTerminator()) {
      emitLocalDeferCleanup(nestedEntries);
    }
    if (builder()->GetInsertBlock() &&
        !builder()->GetInsertBlock()->getTerminator()) {
      builder()->CreateBr(mergeBB);
    }
    builder()->SetInsertPoint(mergeBB);
  }
}

void LLVMCodeGenerator::registerDestructorForClassName(
    llvm::Value *storage, const std::string &className) {
  if (!storage || className.empty()) {
    return;
  }
  for (const auto &entry : destructorEntries_) {
    if (entry.storage == storage) {
      return;
    }
  }
  std::string dtorName = className + "_~" + className;
  if (functions_.find(dtorName) == functions_.end()) {
    return;
  }
  llvm::Function *func = builder()->GetInsertBlock()->getParent();
  llvm::IRBuilder<> entryBuilder(&func->getEntryBlock(),
                                 func->getEntryBlock().begin());
  llvm::AllocaInst *flag = entryBuilder.CreateAlloca(
      llvm::Type::getInt1Ty(context()), nullptr, "dtor.flag");
  entryBuilder.CreateStore(llvm::ConstantInt::getFalse(context()), flag);
  builder()->CreateStore(llvm::ConstantInt::getTrue(context()), flag);
  destructorEntries_.push_back({storage,
                                dtorName,
                                flag,
                                nextCleanupSequence_++,
                                nullptr,
                                0,
                                currentVarScope_.first,
                                currentVarScope_.second});
}

void LLVMCodeGenerator::registerDestructorForArray(
    llvm::Value *storage, const std::string &className,
    llvm::ArrayType *arrayType, size_t elementCount) {
  if (!storage || className.empty() || !arrayType || elementCount == 0) {
    return;
  }
  for (const auto &entry : destructorEntries_) {
    if (entry.storage == storage) {
      return;
    }
  }
  std::string dtorName = className + "_~" + className;
  if (functions_.find(dtorName) == functions_.end()) {
    return;
  }
  llvm::Function *func = builder()->GetInsertBlock()->getParent();
  llvm::IRBuilder<> entryBuilder(&func->getEntryBlock(),
                                 func->getEntryBlock().begin());
  llvm::AllocaInst *flag = entryBuilder.CreateAlloca(
      llvm::Type::getInt1Ty(context()), nullptr, "dtor.flag");
  entryBuilder.CreateStore(llvm::ConstantInt::getFalse(context()), flag);
  builder()->CreateStore(llvm::ConstantInt::getTrue(context()), flag);
  destructorEntries_.push_back({storage,
                                dtorName,
                                flag,
                                nextCleanupSequence_++,
                                arrayType,
                                elementCount,
                                currentVarScope_.first,
                                currentVarScope_.second});
}

void LLVMCodeGenerator::registerDestructorForType(
    llvm::Value *storage, const std::shared_ptr<types::Type> &type) {
  if (!storage || !type) {
    return;
  }
  if (type->isArray()) {
    auto arrayTypeSem = std::dynamic_pointer_cast<types::ArrayType>(type);
    if (!arrayTypeSem || !arrayTypeSem->getElementType() ||
        !arrayTypeSem->getElementType()->isClass()) {
      return;
    }
    auto elementClass = std::dynamic_pointer_cast<types::ClassType>(
        arrayTypeSem->getElementType());
    if (!elementClass || !elementClass->hasDestructor()) {
      return;
    }
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(storage);
    if (!alloca || !alloca->getAllocatedType()->isArrayTy()) {
      return;
    }
    registerDestructorForArray(
        storage, elementClass->getName(),
        llvm::cast<llvm::ArrayType>(alloca->getAllocatedType()),
        arrayTypeSem->getSize());
    return;
  }
  if (!type->isClass()) {
    return;
  }
  auto classType = std::dynamic_pointer_cast<types::ClassType>(type);
  if (!classType || !classType->hasDestructor()) {
    return;
  }
  registerDestructorForClassName(storage, classType->getName());
}

void LLVMCodeGenerator::maybeRegisterDestructor(
    ast::VariableDecl *varDecl, llvm::Value *storage) {
  if (!semanticModel_ || !varDecl) {
    return;
  }
  registerDestructorForType(
      storage, semanticModel_->getDeclarationType(varDecl));
}

void LLVMCodeGenerator::emitDestructorCleanup(bool consumeEntries) {
  emitDestructorCleanupFrom(0, consumeEntries);
}

void LLVMCodeGenerator::emitDestructorCleanupFrom(size_t startIndex,
                                                  bool consumeEntries) {
  (void)consumeEntries;
  if (destructorEntries_.empty() || startIndex >= destructorEntries_.size()) {
    return;
  }
  for (size_t i = destructorEntries_.size(); i-- > startIndex;) {
    emitSingleDestructor(i);
  }
}

void LLVMCodeGenerator::emitSingleDestructor(size_t i) {
  if (i >= destructorEntries_.size()) {
    return;
  }
  auto &entry = destructorEntries_[i];
  if (!entry.storage || entry.functionName.empty()) {
    return;
  }
  auto dtorIt = functions_.find(entry.functionName);
  if (dtorIt == functions_.end()) {
    return;
  }
  llvm::Function *func = currentFunction_;
  if (!func) {
    return;
  }
  llvm::BasicBlock *thenBB =
      llvm::BasicBlock::Create(context(), "dtor.then", func);
  llvm::BasicBlock *mergeBB =
      llvm::BasicBlock::Create(context(), "dtor.cont", func);
  if (entry.flag) {
    llvm::Value *enabled = builder()->CreateLoad(
        llvm::Type::getInt1Ty(context()), entry.flag, "dtor.enabled");
    builder()->CreateCondBr(enabled, thenBB, mergeBB);
  } else {
    builder()->CreateBr(thenBB);
  }
  builder()->SetInsertPoint(thenBB);
  // 与 defer 相同：先消费析构标志再调用析构函数。析构函数抛异常时若清理链
  // 被外层 catch / 清理区域接住后再次进入，已执行过的析构不会重跑。
  if (entry.flag) {
    builder()->CreateStore(llvm::ConstantInt::getFalse(context()),
                           entry.flag);
  }
  if (entry.arrayType && entry.elementCount > 0) {
    for (size_t e = 0; e < entry.elementCount; ++e) {
      llvm::Value *elementPtr = builder()->CreateGEP(
          entry.arrayType, entry.storage,
          {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0),
           llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), e)},
          "dtor.elem");
      builder()->CreateCall(dtorIt->second, {elementPtr});
    }
  } else {
    builder()->CreateCall(dtorIt->second, {entry.storage});
  }
  if (builder()->GetInsertBlock() &&
      !builder()->GetInsertBlock()->getTerminator()) {
    builder()->CreateBr(mergeBB);
  }
  builder()->SetInsertPoint(mergeBB);
}

void LLVMCodeGenerator::emitCombinedCleanup(size_t deferStart,
                                            size_t destructorStart,
                                            bool consumeExpressions) {
  size_t i = deferExpressions_.size();
  size_t j = destructorEntries_.size();
  while (i > deferStart || j > destructorStart) {
    bool takeDefer = false;
    if (i <= deferStart) {
      takeDefer = false;
    } else if (j <= destructorStart) {
      takeDefer = true;
    } else {
      size_t deferSeq =
          (i - 1) < deferSequence_.size() ? deferSequence_[i - 1] : 0;
      takeDefer = deferSeq > destructorEntries_[j - 1].sequence;
    }
    if (takeDefer) {
      emitSingleDefer(--i, consumeExpressions);
    } else {
      emitSingleDestructor(--j);
    }
  }
}

// ---- 共享清理块 ----
// 旧实现把清理代码内联复制到每个出口（return/break/continue/…），
// 代码量随“出口数 × 清理项数”膨胀。这里改为作用域树上的共享块：
//   * 函数级：所有 return 与函数体正常落出共用一条 ret.cleanup 链；
//   * 循环级：同一循环的所有 break / continue 各共用一个清理块。
// 清理项本身仍由运行时 flag 保护，因此共享块与“在出口处按 LIFO 展开”
// 语义等价，只是清理代码只生成一份。

void LLVMCodeGenerator::beginCleanupFunction(llvm::Function *function) {
  returnSlot_ = nullptr;
  returnCleanupBB_ = nullptr;
  returnExitBB_ = nullptr;
  returnCleanupNeeded_ = false;
  returnCleanupOwner_ = function;
  suppressTopScopeCleanup_ = false;
  loopCleanupFrames_.clear();
  // 返回槽的类型必须取函数真实 ABI 返回类型：sret 函数声明为 void。
  if (function && !function->getReturnType()->isVoidTy()) {
    returnSlot_ = createEntryAlloca(function->getReturnType(), "ret.slot");
  }
}

llvm::BasicBlock *LLVMCodeGenerator::getReturnCleanupBlock() {
  if (!returnCleanupBB_) {
    returnCleanupBB_ = llvm::BasicBlock::Create(context(), "ret.cleanup");
    returnExitBB_ = llvm::BasicBlock::Create(context(), "ret.exit");
  }
  returnCleanupNeeded_ = true;
  return returnCleanupBB_;
}

void LLVMCodeGenerator::restoreExceptionHandlers() {
  if (exceptionHandlerStack_.empty()) {
    return;
  }
  llvm::PointerType *ptrTy = llvm::PointerType::getUnqual(context());
  auto *excHandler = getExceptionHandlerGlobal(module());
  for (auto it = exceptionHandlerStack_.rbegin();
       it != exceptionHandlerStack_.rend(); ++it) {
    llvm::Value *prev =
        builder()->CreateLoad(ptrTy, *it, "ret.prev.handler");
    builder()->CreateStore(prev, excHandler);
  }
}

void LLVMCodeGenerator::emitReturnThroughCleanup(llvm::Value *value,
                                                 llvm::Type *returnType) {
  llvm::Function *func = currentFunction_;
  if (!func) {
    return;
  }
  if (value && returnType && !returnType->isVoidTy()) {
    if (!returnSlot_) {
      returnSlot_ = createEntryAlloca(returnType, "ret.slot");
    }
    builder()->CreateStore(value, returnSlot_);
  }

  // 只有显式调用过 beginCleanupFunction 的函数才拥有共享清理链；
  // 嵌套函数体（lambda）或独立生成的 getter/setter 退回内联清理。
  if (returnCleanupOwner_ != func) {
    emitCombinedCleanup(0, 0, false);
    if (!returnType || returnType->isVoidTy()) {
      builder()->CreateRetVoid();
    } else {
      builder()->CreateRet(value ? value
                                 : llvm::Constant::getNullValue(returnType));
    }
    return;
  }

  builder()->CreateBr(getReturnCleanupBlock());
  llvm::BasicBlock *deadBB =
      llvm::BasicBlock::Create(context(), "afterret", func);
  builder()->SetInsertPoint(deadBB);
}

bool LLVMCodeGenerator::finishCleanupFunction(llvm::Function *function,
                                              llvm::BasicBlock *fallthroughBB,
                                              llvm::Value *prevHandlerToRestore,
                                              const std::function<void()> &beforeRet) {
  if (!function) {
    return false;
  }
  const bool hasCleanup =
      !deferExpressions_.empty() || !destructorEntries_.empty();
  if (!hasCleanup && !returnCleanupNeeded_) {
    return false;
  }

  // 先准备好共享清理链的入口块（只创建不插入函数），并让正常落出块接上
  // 终止指令：SEH 区域转换按“已终止的块”扫描并改写调用，落出块没终止符
  // 就会被整块漏掉（void 函数最后一句是调用、没有 return 时就是这种情况）。
  getReturnCleanupBlock();

  // 正常落出路径同样汇入共享清理链。
  if (fallthroughBB && !fallthroughBB->getTerminator()) {
    builder()->SetInsertPoint(fallthroughBB);
    builder()->CreateBr(returnCleanupBB_);
  }

  // SEH：把整函数当成 catch-all 区域，异常穿过时先跑本函数的清理。
  if (sehExceptionModel_ && hasCleanup) {
    emitSehFunctionCleanupRegion(function);
  }

  function->insert(function->end(), returnCleanupBB_);
  builder()->SetInsertPoint(returnCleanupBB_);
  emitCombinedCleanup(0, 0, true);
  builder()->CreateBr(returnExitBB_);

  function->insert(function->end(), returnExitBB_);
  builder()->SetInsertPoint(returnExitBB_);
  if (prevHandlerToRestore) {
    builder()->CreateStore(prevHandlerToRestore,
                           getExceptionHandlerGlobal(module()));
  }
  // 例如析构函数需要在 ret 之前销毁字段。
  if (beforeRet) {
    beforeRet();
  }
  // 以函数真实 ABI 返回类型为准（sret 函数声明为 void）。
  llvm::Type *retTy = function->getReturnType();
  if (retTy->isVoidTy()) {
    builder()->CreateRetVoid();
  } else {
    if (!returnSlot_) {
      returnSlot_ = createEntryAlloca(retTy, "ret.slot");
    }
    builder()->CreateRet(builder()->CreateLoad(retTy, returnSlot_, "ret.value"));
  }
  return true;
}

void LLVMCodeGenerator::materializeLoopCleanup(llvm::Function *function,
                                               LoopCleanupFrame &frame) {
  if (!function) {
    return;
  }
  if (frame.breakCleanup) {
    function->insert(function->end(), frame.breakCleanup);
    builder()->SetInsertPoint(frame.breakCleanup);
    emitCombinedCleanup(frame.deferMarker, frame.dtorMarker, false);
    builder()->CreateBr(frame.breakTarget);
  }
  if (frame.continueCleanup) {
    function->insert(function->end(), frame.continueCleanup);
    builder()->SetInsertPoint(frame.continueCleanup);
    emitCombinedCleanup(frame.deferMarker, frame.dtorMarker, false);
    builder()->CreateBr(frame.continueTarget);
  }
}

// 生成 getter 声明（独立，无 class 上下文）
llvm::Value *LLVMCodeGenerator::generateGetterDecl(
    std::unique_ptr<ast::GetterDecl> getterDecl) {
  llvm::Type *returnType = llvm::Type::getInt32Ty(context());
  if (getterDecl->returnType) {
    if (auto *typeNode =
            dynamic_cast<ast::Type *>(getterDecl->returnType.get())) {
      llvm::Type *rt = generateType(typeNode);
      if (rt) returnType = rt;
    }
  }
  llvm::FunctionType *funcType =
      llvm::FunctionType::get(returnType, {}, false);
  llvm::Function *function = llvm::Function::Create(
      funcType, llvm::Function::ExternalLinkage,
      "get_" + getterDecl->name, module());
  llvm::BasicBlock *entryBB =
      llvm::BasicBlock::Create(context(), "entry", function);
  builder()->SetInsertPoint(entryBB);
  builder()->CreateRet(llvm::Constant::getNullValue(returnType));
  return function;
}

// 生成 getter 声明（class 上下文）
llvm::Value *LLVMCodeGenerator::generateGetterDecl(
    std::unique_ptr<ast::GetterDecl> getterDecl,
    const std::string &className) {
  llvm::StructType *classType = structTypes_[className];
  if (!classType) {
    warning("Class type not found: " + className);
    return nullptr;
  }

  std::vector<llvm::Type *> paramTypes = {classType->getPointerTo()};

  llvm::Type *returnType = llvm::Type::getInt32Ty(context());
  if (getterDecl->returnType) {
    if (auto *typeNode =
            dynamic_cast<ast::Type *>(getterDecl->returnType.get())) {
      llvm::Type *rt = generateType(typeNode);
      if (rt) returnType = rt;
    }
  }

  llvm::FunctionType *funcType =
      llvm::FunctionType::get(returnType, paramTypes, false);
  std::string mangledName = className + "_get_" + getterDecl->name;
  llvm::Function *function = llvm::Function::Create(
      funcType, llvm::Function::ExternalLinkage, mangledName, module());

  llvm::BasicBlock *entryBB =
      llvm::BasicBlock::Create(context(), "entry", function);
  builder()->SetInsertPoint(entryBB);

  auto prevFunction = currentFunction_;
  currentFunction_ = function;
  namedValues_.clear();
  referenceValues_.clear();
  
  auto argIt = function->args().begin();
  llvm::Value *thisArg = &(*argIt++);
  thisArg->setName("self");
  namedValues_["self"] = thisArg;
  namedValues_["base"] = thisArg;
  auto prevClassName = currentClassName_;
  currentClassName_ = className;

  if (getterDecl->arrowExpr) {
    llvm::Value *val =
        generateExpression(cloneExpression(getterDecl->arrowExpr.get()));
    if (val) {
      builder()->CreateRet(val);
    } else {
      builder()->CreateRet(llvm::Constant::getNullValue(returnType));
    }
  } else if (getterDecl->body) {
    if (auto *stmt =
            dynamic_cast<ast::Statement *>(getterDecl->body.get())) {
      generateStatement(std::unique_ptr<ast::Statement>(
          static_cast<ast::Statement *>(getterDecl->body.release())));
      if (!function->empty()) {
        llvm::BasicBlock *lastBlock = &function->back();
        if (!lastBlock->getTerminator()) {
          if (returnType->isVoidTy()) {
            builder()->CreateRetVoid();
          } else {
            builder()->CreateRet(llvm::Constant::getNullValue(returnType));
          }
        }
      }
    }
  }

  currentClassName_ = prevClassName;
  currentFunction_ = prevFunction;
  return function;
}

// 生成 setter 声明（独立，无 class 上下文）
llvm::Value *LLVMCodeGenerator::generateSetterDecl(
    std::unique_ptr<ast::SetterDecl> setterDecl) {
  llvm::FunctionType *funcType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context()), {}, false);
  llvm::Function *function = llvm::Function::Create(
      funcType, llvm::Function::ExternalLinkage,
      "set_" + setterDecl->name, module());
  llvm::BasicBlock *entryBB =
      llvm::BasicBlock::Create(context(), "entry", function);
  builder()->SetInsertPoint(entryBB);
  builder()->CreateRetVoid();
  return function;
}

// 生成 setter 声明（class 上下文）
llvm::Value *LLVMCodeGenerator::generateSetterDecl(
    std::unique_ptr<ast::SetterDecl> setterDecl,
    const std::string &className) {
  llvm::StructType *classType = structTypes_[className];
  if (!classType) {
    warning("Class type not found: " + className);
    return nullptr;
  }

  llvm::Type *valueType = llvm::Type::getInt32Ty(context());
  if (setterDecl->param && setterDecl->param->type) {
    if (auto *typeNode =
            dynamic_cast<ast::Type *>(setterDecl->param->type.get())) {
      llvm::Type *vt = generateType(typeNode);
      if (vt) valueType = vt;
    }
  }

  std::vector<llvm::Type *> paramTypes = {classType->getPointerTo(),
                                          valueType};
  llvm::FunctionType *funcType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context()), paramTypes, false);
  std::string mangledName = className + "_set_" + setterDecl->name;
  llvm::Function *function = llvm::Function::Create(
      funcType, llvm::Function::ExternalLinkage, mangledName, module());

  llvm::BasicBlock *entryBB =
      llvm::BasicBlock::Create(context(), "entry", function);
  builder()->SetInsertPoint(entryBB);

  auto prevFunction = currentFunction_;
  currentFunction_ = function;
  namedValues_.clear();
  referenceValues_.clear();
  
  auto argIt = function->args().begin();
  llvm::Value *thisArg = &(*argIt++);
  thisArg->setName("self");
  namedValues_["self"] = thisArg;
  namedValues_["base"] = thisArg;
  auto prevClassName = currentClassName_;
  currentClassName_ = className;

  if (setterDecl->param) {
    llvm::Value *valArg = &(*argIt++);
    valArg->setName(setterDecl->param->name);
    llvm::AllocaInst *alloca = builder()->CreateAlloca(
        valArg->getType(), nullptr, setterDecl->param->name);
    builder()->CreateStore(valArg, alloca);
    namedValues_[setterDecl->param->name] = alloca;
  }

  if (setterDecl->arrowExpr) {
    generateExpression(cloneExpression(setterDecl->arrowExpr.get()));
    builder()->CreateRetVoid();
  } else if (setterDecl->body) {
    if (auto *stmt =
            dynamic_cast<ast::Statement *>(setterDecl->body.get())) {
      generateStatement(std::unique_ptr<ast::Statement>(
          static_cast<ast::Statement *>(setterDecl->body.release())));
      if (!function->empty()) {
        llvm::BasicBlock *lastBlock = &function->back();
        if (!lastBlock->getTerminator()) {
          builder()->CreateRetVoid();
        }
      }
    }
  }

  currentClassName_ = prevClassName;
  currentFunction_ = prevFunction;
  return function;
}

// 生成扩展声明
llvm::Value *LLVMCodeGenerator::generateExtensionDecl(
    std::unique_ptr<ast::ExtensionDecl> extensionDecl) {
  if (!extensionDecl->extendedType) {
    warning("Extension without extended type");
    return nullptr;
  }

  std::string structName = getTypeName(extensionDecl->extendedType.get());

  for (auto &member : extensionDecl->members) {
    if (auto *funcDecl = dynamic_cast<ast::FunctionDecl *>(member.get())) {
      auto ownedFunc = std::unique_ptr<ast::FunctionDecl>(
          static_cast<ast::FunctionDecl *>(member.release()));
      generateExtensionMemberFunction(std::move(ownedFunc), structName);
    }
  }
  return nullptr;
}

// 生成 extern 声明
llvm::Value *LLVMCodeGenerator::generateExternDecl(
    std::unique_ptr<ast::ExternDecl> externDecl) {
  // 处理 extern 块中的所有声明
  for (auto &decl : externDecl->declarations) {
    generateDeclaration(std::move(decl));
  }
  return nullptr;
}

// 生成类型别名声明
llvm::Value *LLVMCodeGenerator::generateTypeAliasDecl(
    std::unique_ptr<ast::TypeAliasDecl> typeAliasDecl) {
  // 类型别名在 LLVM 中不需要生成代码
  return nullptr;
}

// 生成扩展成员函数
llvm::Value *LLVMCodeGenerator::generateExtensionMemberFunction(
    std::unique_ptr<ast::FunctionDecl> funcDecl,
    const std::string &structName) {
  llvm::Type *selfType = nullptr;
  if (auto *structTy = structTypes_[structName]) {
    selfType = structTy->getPointerTo();
  } else {
    selfType = llvm::Type::getInt32Ty(context());
  }

  std::vector<llvm::Type *> paramTypes;
  if (!funcDecl->isStatic) {
    paramTypes.push_back(selfType);
  }

  for (auto &paramNode : funcDecl->params) {
    if (auto *param = dynamic_cast<ast::Parameter *>(paramNode.get())) {
      if (param->type) {
        if (auto *typeNode = dynamic_cast<ast::Type *>(param->type.get())) {
          llvm::Type *pt = generateType(typeNode);
          if (pt) paramTypes.push_back(pt);
        }
      }
    }
  }

  llvm::Type *returnType = llvm::Type::getVoidTy(context());
  if (funcDecl->returnType) {
    if (auto *typeNode =
            dynamic_cast<ast::Type *>(funcDecl->returnType.get())) {
      llvm::Type *rt = generateType(typeNode);
      if (rt) returnType = rt;
    }
  }

  llvm::FunctionType *funcType =
      llvm::FunctionType::get(returnType, paramTypes, false);
  std::string mangledName = "ext_" + structName + "_" + funcDecl->name;
  llvm::Function *function = llvm::Function::Create(
      funcType, llvm::Function::ExternalLinkage, mangledName, module());

  if (!funcDecl->body) return function;

  llvm::BasicBlock *entryBB =
      llvm::BasicBlock::Create(context(), "entry", function);
  builder()->SetInsertPoint(entryBB);

  auto prevFunction = currentFunction_;
  currentFunction_ = function;
  namedValues_.clear();
  referenceValues_.clear();
    deferExpressions_.clear();
  deferSiteScopes_.clear();
  deferFlags_.clear();
  deferSequence_.clear();
  nextCleanupSequence_ = 0;
  labelScopeDepths_.clear();
  destructorEntries_.clear();
  destructorScopeMarkers_.clear();
  loopDestructorMarkers_.clear();
  tryCleanupMarkers_.clear();
  deferStatements_.clear();
  deferScopeMarkers_.clear();
  loopDeferMarkers_.clear();
  deferBindings_.clear();
  beginCleanupFunction(function);

  auto argIt = function->args().begin();
  if (!funcDecl->isStatic) {
    llvm::Value *selfArg = &(*argIt++);
    selfArg->setName("self");
    llvm::AllocaInst *selfAlloca =
        builder()->CreateAlloca(selfArg->getType(), nullptr, "self");
    builder()->CreateStore(selfArg, selfAlloca);
    namedValues_["self"] = selfAlloca;
  }

  size_t paramIndex = 0;
  for (; argIt != function->args().end(); ++argIt, ++paramIndex) {
    if (auto *param = dynamic_cast<ast::Parameter *>(
            funcDecl->params[paramIndex].get())) {
      llvm::Value *arg = &(*argIt);
      arg->setName(param->name);
      if (dynamic_cast<ast::ReferenceType *>(param->type.get())) {
        namedValues_[param->name] = arg;
        referenceValues_.insert(param->name);
      } else {
        llvm::AllocaInst *alloca =
            builder()->CreateAlloca(arg->getType(), nullptr, param->name);
        builder()->CreateStore(arg, alloca);
        namedValues_[param->name] = alloca;
      }
    }
  }

  if (auto *stmt = dynamic_cast<ast::Statement *>(funcDecl->body.get())) {
    // 函数体顶层块的落出清理由收尾的共享链统一负责。
    suppressTopScopeCleanup_ = true;
    generateStatement(std::unique_ptr<ast::Statement>(
        static_cast<ast::Statement *>(funcDecl->body.release())));
    suppressTopScopeCleanup_ = false;
    if (!function->empty()) {
      llvm::BasicBlock *lastBlock = builder()->GetInsertBlock();
      if (!lastBlock) {
        lastBlock = &function->back();
      }
      builder()->SetInsertPoint(lastBlock);
      const bool exitEmitted =
          finishCleanupFunction(function, lastBlock, nullptr);
      if (!exitEmitted && !lastBlock->getTerminator()) {
        if (returnType->isVoidTy()) {
          builder()->CreateRetVoid();
        } else {
          builder()->CreateRet(llvm::Constant::getNullValue(returnType));
        }
      }
    }
  }

  currentFunction_ = prevFunction;
  deferExpressions_.clear();
  deferSiteScopes_.clear();
  deferFlags_.clear();
  deferSequence_.clear();
  nextCleanupSequence_ = 0;
  labelScopeDepths_.clear();
  destructorEntries_.clear();
  destructorScopeMarkers_.clear();
  loopDestructorMarkers_.clear();
  tryCleanupMarkers_.clear();
  deferStatements_.clear();
  deferScopeMarkers_.clear();
  loopDeferMarkers_.clear();
  deferBindings_.clear();
  loopCleanupFrames_.clear();
  return function;
}

// 获取表达式左值
llvm::Value *LLVMCodeGenerator::getReferencePointer(const std::string &name) {
  auto it = namedValues_.find(name);
  if (it == namedValues_.end()) {
    return nullptr;
  }
  llvm::Value *value = it->second;
  if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value)) {
    if (alloca->getAllocatedType()->isPointerTy()) {
      return builder()->CreateLoad(alloca->getAllocatedType(), alloca,
                                   name + ".ref");
    }
  }
  return value;
}

llvm::Value *
LLVMCodeGenerator::getExpressionLValue(std::unique_ptr<ast::Expression> expr) {
  if (auto *ident = dynamic_cast<ast::Identifier *>(expr.get())) {
    auto it = namedValues_.find(ident->name);
    if (it != namedValues_.end()) {
      if (referenceValues_.count(ident->name)) {
        return getReferencePointer(ident->name);
      }
      return it->second;
    }

    if (auto *global = module()->getNamedGlobal(ident->name)) {
      return global;
    }

    // 裸字段名作为赋值目标：x = v（等价于 self.x = v）
    if (!currentClassName_.empty()) {
      auto classIt = structInfo_.find(currentClassName_);
      auto thisIt = namedValues_.find("self");
      if (classIt != structInfo_.end() && thisIt != namedValues_.end()) {
        auto fieldIt = classIt->second.find(ident->name);
        if (fieldIt != classIt->second.end()) {
          llvm::StructType *structTy = structTypes_[currentClassName_];
          return builder()->CreateStructGEP(
              structTy, thisIt->second, fieldIt->second, ident->name + ".ptr");
        }
      }
    }
  }

  if (auto *subscriptExpr = dynamic_cast<ast::SubscriptExpr *>(expr.get())) {
    return generateSubscriptExpr(
        std::unique_ptr<ast::SubscriptExpr>(
            static_cast<ast::SubscriptExpr *>(expr.release())),
        true);
  }

  if (auto *selfExpr = dynamic_cast<ast::SelfExpr *>(expr.get())) {
    auto it = namedValues_.find("self");
    if (it != namedValues_.end()) {
      return it->second;
    }
    return nullptr;
  }

  if (auto *memberExpr = dynamic_cast<ast::MemberExpr *>(expr.get())) {
    if (!memberExpr->resolvedGlobalName.empty()) {
      if (auto *global =
              module()->getNamedGlobal(memberExpr->resolvedGlobalName)) {
        return global;
      }
    }
    if (auto *objectIdent =
            dynamic_cast<ast::Identifier *>(memberExpr->object.get())) {
      if (auto *global = module()->getNamedGlobal(
              objectIdent->name + "_" + memberExpr->member)) {
        return global;
      }
    }
    if (memberExpr->tupleFieldAccess) {
      std::shared_ptr<types::Type> ownerType;
      if (semanticModel_) {
        ownerType = getExpressionSemanticType(memberExpr->object.get());
      }
      while (ownerType) {
        if (auto ref =
                std::dynamic_pointer_cast<types::ReferenceType>(ownerType)) {
          ownerType = ref->getBaseType();
        } else if (auto ro =
                       std::dynamic_pointer_cast<types::ReadonlyType>(ownerType)) {
          ownerType = ro->getBaseType();
        } else if (auto ptr =
                       std::dynamic_pointer_cast<types::PointerType>(ownerType)) {
          ownerType = ptr->getPointeeType();
        } else {
          break;
        }
      }
      if (!ownerType || !ownerType->isTuple()) {
        return nullptr;
      }
      auto *tupleStructType =
          llvm::dyn_cast_or_null<llvm::StructType>(lowerSemanticType(ownerType));
      if (!tupleStructType) {
        return nullptr;
      }
      llvm::Value *objectPtr =
          getExpressionLValue(std::move(memberExpr->object));
      if (!objectPtr) {
        return nullptr;
      }
      if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(objectPtr)) {
        if (alloca->getAllocatedType()->isPointerTy()) {
          objectPtr = builder()->CreateLoad(alloca->getAllocatedType(), alloca,
                                            "tuple.obj.load");
        }
      }
      return builder()->CreateStructGEP(tupleStructType, objectPtr,
                                        memberExpr->memberIndex,
                                        memberExpr->member + ".ptr");
    }

    std::string structName = memberExpr->structName;
    if (structName.empty()) {
      structName = currentClassName_;
    }
    if (structName.empty()) {
      return nullptr;
    }

    unsigned idx = memberExpr->memberIndex;
    auto infoIt = structInfo_.find(structName);
    if (infoIt != structInfo_.end()) {
      auto fieldIt = infoIt->second.find(memberExpr->member);
      if (fieldIt != infoIt->second.end()) {
        idx = fieldIt->second;
      }
    }

    llvm::StructType *structTy = nullptr;
    auto typeIt = structTypes_.find(structName);
    if (typeIt != structTypes_.end()) {
      structTy = typeIt->second;
    } else {
      structTy = llvm::StructType::getTypeByName(context(), structName);
    }
    if (!structTy) {
      return nullptr;
    }

    std::string objectIdentName;
    if (auto *objectIdent =
            dynamic_cast<ast::Identifier *>(memberExpr->object.get())) {
      objectIdentName = objectIdent->name;
    }
    llvm::Value *objectPtr =
        getExpressionLValue(std::move(memberExpr->object));
    if (!objectPtr) {
      return nullptr;
    }
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(objectPtr)) {
      if (alloca->getAllocatedType()->isPointerTy()) {
        objectPtr = builder()->CreateLoad(alloca->getAllocatedType(), alloca,
                                          "member.obj.load");
      }
    } else if (!objectIdentName.empty()) {
      // out.value 中 out 是指针字段：objectPtr 是字段地址，需要先 load
      // 出真正的对象指针。
      if (!currentClassName_.empty()) {
        auto classIt = structInfo_.find(currentClassName_);
        auto thisIt = namedValues_.find("self");
        if (classIt != structInfo_.end() && thisIt != namedValues_.end()) {
          auto fieldIt = classIt->second.find(objectIdentName);
          if (fieldIt != classIt->second.end()) {
            llvm::StructType *ownerType = structTypes_[currentClassName_];
            llvm::Type *fieldType =
                ownerType->getElementType(fieldIt->second);
            if (fieldType->isPointerTy()) {
              objectPtr = builder()->CreateLoad(fieldType, objectPtr,
                                                "member.obj.load");
            }
          }
        }
      }
    }

    return builder()->CreateStructGEP(structTy, objectPtr, idx,
                                      memberExpr->member + ".ptr");
  }

  return nullptr;
}

// 生成类型表达式
llvm::Value *
LLVMCodeGenerator::generateTypeExpr(std::unique_ptr<ast::Type> type) {
  return nullptr;
}

// 类型辅助函数
bool LLVMCodeGenerator::isSliceType(ast::Type *type) {
  return dynamic_cast<ast::SliceType *>(type) != nullptr;
}

bool LLVMCodeGenerator::isArrayType(ast::Type *type) {
  return dynamic_cast<ast::ArrayType *>(type) != nullptr;
}

bool LLVMCodeGenerator::isPointerType(ast::Type *type) {
  return dynamic_cast<ast::PointerType *>(type) != nullptr;
}

bool LLVMCodeGenerator::isReferenceType(ast::Type *type) {
  return dynamic_cast<ast::ReferenceType *>(type) != nullptr;
}

bool LLVMCodeGenerator::isFunctionType(ast::Type *type) {
  return dynamic_cast<ast::FunctionType *>(type) != nullptr;
}

bool LLVMCodeGenerator::isClassType(ast::Type *type) {
  if (auto *namedType = dynamic_cast<ast::NamedType *>(type)) {
    return structTypes_.find(namedType->name) != structTypes_.end();
  }
  return false;
}

bool LLVMCodeGenerator::isStructType(ast::Type *type) {
  return isClassType(type);
}

bool LLVMCodeGenerator::isEnumType(ast::Type *type) {
  if (auto *namedType = dynamic_cast<ast::NamedType *>(type)) {
    return enumTypes_.find(namedType->name) != enumTypes_.end();
  }
  return false;
}

bool LLVMCodeGenerator::isTupleType(ast::Type *type) {
  return dynamic_cast<ast::TupleType *>(type) != nullptr;
}

bool LLVMCodeGenerator::isGenericType(ast::Type *type) {
  return dynamic_cast<ast::GenericType *>(type) != nullptr;
}

bool LLVMCodeGenerator::isReadonlyType(ast::Type *type) { return false; }

void LLVMCodeGenerator::checkExceptionAfterCall() {
  // 异常检查：验证最近一次 call 指令是否可能抛出异常
  // 在 LLVM IR 层面，异常传播通过 invoke 指令 + landingpad 实现
  // 当前实现中，try 块内的函数调用通过基本块结构完成异常路由
  // 扩展思路：如果需要细粒度的 invoke 替代 call，可在 generateCallExpr 中
  // 检查是否在 try 块上下文内，然后使用 CreateInvoke 替代 CreateCall
  // 传递 tryEndBB 作为正常目标，catchBBs 作为异常目标
}

llvm::Value *LLVMCodeGenerator::generateYieldStmt(
    std::unique_ptr<ast::YieldStmt> yieldStmt) {
  if (!currentFunctionIsCoroutine_) {
    error("'yield' statement can only be used in coroutine functions",
          yieldStmt.get());
    return nullptr;
  }

  if (yieldStmt->expr) {
    llvm::Value *value = generateExpression(std::move(yieldStmt->expr));
    if (!value) {
      return nullptr;
    }

    if (coroutinePromiseAlloca_) {
      llvm::StructType *promiseType = llvm::dyn_cast<llvm::StructType>(
          coroutinePromiseAlloca_->getAllocatedType());
      if (promiseType) {
        llvm::Value *zero =
            llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0);
        llvm::Value *idx =
            llvm::ConstantInt::get(llvm::Type::getInt32Ty(context()), 0);
        llvm::IRBuilder<>::InsertPointGuard guard(*builder());
        builder()->SetInsertPoint(
            coroutinePromiseAlloca_->getParent()->getFirstNonPHI());
        llvm::Value *valuePtr =
            builder()->CreateGEP(promiseType, coroutinePromiseAlloca_,
                                 {zero, idx}, "yield_value_ptr");
        builder()->CreateStore(value, valuePtr);
      }
    }
  }

  coroutineStateIndex_++;

  llvm::BasicBlock *suspendBlock =
      llvm::BasicBlock::Create(context(), "yield_suspend", currentFunction_);
  llvm::BasicBlock *resumeBlock =
      llvm::BasicBlock::Create(context(), "yield_resume", currentFunction_);

  builder()->CreateBr(suspendBlock);
  builder()->SetInsertPoint(suspendBlock);

  if (coroutineStateAlloca_) {
    llvm::Value *stateValue = llvm::ConstantInt::get(
        llvm::Type::getInt32Ty(context()), coroutineStateIndex_);
    builder()->CreateStore(stateValue, coroutineStateAlloca_);
  }

  builder()->CreateRetVoid();

  builder()->SetInsertPoint(resumeBlock);

  return nullptr;
}

llvm::Value *LLVMCodeGenerator::generateAwaitExpr(
    std::unique_ptr<ast::UnaryExpr> awaitExpr) {
  if (!currentFunctionIsCoroutine_) {
    error("'await' expression can only be used in coroutine functions",
          awaitExpr.get());
    return nullptr;
  }

  llvm::Value *operand = generateExpression(std::move(awaitExpr->expr));
  if (!operand) {
    return nullptr;
  }

  coroutineStateIndex_++;

  llvm::BasicBlock *suspendBlock =
      llvm::BasicBlock::Create(context(), "await_suspend", currentFunction_);
  llvm::BasicBlock *resumeBlock =
      llvm::BasicBlock::Create(context(), "await_resume", currentFunction_);

  builder()->CreateBr(suspendBlock);
  builder()->SetInsertPoint(suspendBlock);

  if (coroutineStateAlloca_) {
    llvm::Value *stateValue = llvm::ConstantInt::get(
        llvm::Type::getInt32Ty(context()), coroutineStateIndex_);
    builder()->CreateStore(stateValue, coroutineStateAlloca_);
  }

  builder()->CreateRetVoid();

  builder()->SetInsertPoint(resumeBlock);

  return operand;
}

llvm::Value *
LLVMCodeGenerator::generateGotoStmt(std::unique_ptr<ast::GotoStmt> gotoStmt) {
  if (!gotoStmt->label.empty()) {
    size_t deferStart = deferExpressions_.size();
    size_t dtorStart = destructorEntries_.size();
    bool needCleanup = false;
    auto pathIt = labelScopeDepths_.find(gotoStmt->label);
    if (pathIt != labelScopeDepths_.end()) {
      const auto &targetPath = pathIt->second;
      size_t common = 0;
      while (common < targetPath.size() &&
             common < activeScopeIds_.size() &&
             targetPath[common] == activeScopeIds_[common]) {
        ++common;
      }
      // 从当前作用域栈弹到与目标 label 的最近公共祖先，清理所有被离开的作用域。
      if (common < activeScopeIds_.size() &&
          common < deferScopeMarkers_.size()) {
        deferStart = deferScopeMarkers_[common];
        dtorStart = common < destructorScopeMarkers_.size()
                        ? destructorScopeMarkers_[common]
                        : destructorEntries_.size();
        needCleanup = true;
      }
    }
    // 同一块内回跳到 defer 之前时，作用域路径相同但已离开该 defer 的作用域：
    // 按词法位置找出被离开的 defer 后缀，在 goto 点立即清理（C26 时机）。
    auto gotoPosIt = gotoPositions_.find(gotoStmt.get());
    auto targetPosIt = labelPositions_.find(gotoStmt->label);
    if (gotoPosIt != gotoPositions_.end() &&
        targetPosIt != labelPositions_.end()) {
      const int sourcePos = gotoPosIt->second;
      const int targetPos = targetPosIt->second;
      const size_t siteCount =
          std::min(deferExpressions_.size(), deferSiteScopes_.size());
      for (size_t i = 0; i < siteCount; ++i) {
        const auto &range = deferSiteScopes_[i];
        if (range.first < 0) {
          continue;
        }
        const bool sourceInScope =
            sourcePos >= range.first && sourcePos < range.second;
        const bool targetInScope =
            targetPos >= range.first && targetPos < range.second;
        if (sourceInScope && !targetInScope && i < deferStart) {
          deferStart = i;
          needCleanup = true;
        }
      }
      // 析构项同样按词法作用域区间判断：回跳离开其作用域时在 goto 点清理。
      for (size_t i = 0; i < destructorEntries_.size(); ++i) {
        const auto &entry = destructorEntries_[i];
        if (entry.scopeStart < 0) {
          continue;
        }
        const bool sourceInScope = sourcePos >= entry.scopeStart &&
                                   sourcePos < entry.scopeEnd;
        const bool targetInScope = targetPos >= entry.scopeStart &&
                                   targetPos < entry.scopeEnd;
        if (sourceInScope && !targetInScope && i < dtorStart) {
          dtorStart = i;
          needCleanup = true;
        }
      }
    }
    if (needCleanup &&
        (deferStart < deferExpressions_.size() ||
         dtorStart < destructorEntries_.size())) {
      emitCombinedCleanup(deferStart, dtorStart, false);
    }
    auto it = labelBlocks_.find(gotoStmt->label);
    if (it != labelBlocks_.end()) {
      builder()->CreateBr(it->second);
    } else {
      llvm::BasicBlock *targetBlock = llvm::BasicBlock::Create(
          context(), "label_" + gotoStmt->label, currentFunction_);
      labelBlocks_[gotoStmt->label] = targetBlock;
      builder()->CreateBr(targetBlock);
    }
  }
  return nullptr;
}

llvm::Value *LLVMCodeGenerator::generateLabelStmt(
    std::unique_ptr<ast::LabelStmt> labelStmt) {
  if (!labelStmt->label.empty()) {
    llvm::BasicBlock *labelBlock = nullptr;
    auto it = labelBlocks_.find(labelStmt->label);
    if (it != labelBlocks_.end()) {
      labelBlock = it->second;
      if (labelBlock->size() == 0) {
        llvm::BasicBlock *prevBlock = builder()->GetInsertBlock();
        if (prevBlock && !prevBlock->getTerminator()) {
          builder()->CreateBr(labelBlock);
        }
        builder()->SetInsertPoint(labelBlock);
      } else {
        llvm::BasicBlock *newBlock =
            llvm::BasicBlock::Create(context(), "", currentFunction_);
        builder()->SetInsertPoint(newBlock);
        labelBlocks_[labelStmt->label] = newBlock;
      }
    } else {
      labelBlock = llvm::BasicBlock::Create(
          context(), "label_" + labelStmt->label, currentFunction_);
      labelBlocks_[labelStmt->label] = labelBlock;

      llvm::BasicBlock *prevBlock = builder()->GetInsertBlock();
      if (prevBlock && !prevBlock->getTerminator()) {
        builder()->CreateBr(labelBlock);
      }
      builder()->SetInsertPoint(labelBlock);
    }
  }
  return nullptr;
}

} // namespace llvm_codegen
} // namespace c_hat
