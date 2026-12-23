#include "Parser.h"
#include <format>
#include <iostream>
#include <stdexcept>

namespace c_hat {
namespace parser {

// Parser构造函数
Parser::Parser(std::string source) : lexer(std::move(source)) { advance(); }

// 解析整个程序
std::unique_ptr<ast::Program> Parser::parseProgram() {
  std::vector<std::unique_ptr<ast::Declaration>> declarations;

  while (!check(lexer::TokenType::EndOfFile)) {
    if (auto decl = parseDeclaration()) {
      declarations.push_back(std::move(decl));
    } else {
      advance();
    }
  }

  return std::make_unique<ast::Program>(std::move(declarations));
}

std::unique_ptr<ast::Expression> Parser::parseExpressionOnly() {
  advance();
  auto expr = parseExpression();
  return expr;
}

std::unique_ptr<ast::Statement> Parser::parseStatementOnly() {
  advance();
  auto stmt = parseStatement();
  return stmt;
}

std::unique_ptr<ast::Declaration> Parser::parseDeclarationOnly() {
  advance();
  auto decl = parseDeclaration();
  return decl;
}

// 错误处理
void Parser::error(const std::string &message) {
  std::string errorMsg = message;

  if (currentToken) {
    errorMsg += std::format(" at line {}, column {}", currentToken->getLine(),
                            currentToken->getColumn());
  } else if (previousToken) {
    errorMsg += std::format(" after '{}'", previousToken->getValue());
  }

  throw std::runtime_error(errorMsg);
}

// 消费下一个词法单元
void Parser::advance() {
  previousToken = currentToken;
  currentToken = lexer.nextToken();
}

// 检查当前词法单元类型
bool Parser::check(lexer::TokenType type) const {
  if (!currentToken)
    return false;
  return currentToken->getType() == type;
}

// 匹配并消费指定类型的词法单元
bool Parser::match(lexer::TokenType type) {
  if (check(type)) {
    advance();
    return true;
  }
  return false;
}

bool Parser::matchExpressionOperator(lexer::TokenType type) {
  if (!check(type)) {
    return false;
  }
  if (stopBeforeFoldEllipsis_) {
    ParserState state = saveState();
    advance();
    bool followedByEllipsis = check(lexer::TokenType::Ellipsis);
    restoreState(state);
    if (followedByEllipsis) {
      return false;
    }
  }
  advance();
  return true;
}

// 期望并消费指定类型的词法单元
void Parser::expect(lexer::TokenType type, const std::string &message) {
  if (!match(type)) {
    error(message);
  }
}

// 解析声明
std::unique_ptr<ast::Declaration> Parser::parseDeclaration() {
  // 解析属性列表
  std::vector<std::unique_ptr<ast::AttributeApplication>> attributes;
  while (check(lexer::TokenType::LBracket)) {
    auto attr = parseAttributeApplication();
    if (attr) {
      attributes.push_back(std::move(attr));
    }
  }

  // 辅助函数：将属性附加到声明
  auto attachAttributes = [&attributes](std::unique_ptr<ast::Declaration> decl)
      -> std::unique_ptr<ast::Declaration> {
    if (decl && !attributes.empty()) {
      decl->attributes = std::move(attributes);
    }
    return decl;
  };

  // 模块声明必须在最前面
  if (match(lexer::TokenType::Module)) {
    return attachAttributes(parseModuleDecl());
  }

  // 外部声明块
  if (match(lexer::TokenType::Extern)) {
    return attachAttributes(parseExternDecl());
  }

  // 检查是否是 public import 或普通 import
  ParserState state = saveState();
  std::string importSpecifiers = "";
  if (match(lexer::TokenType::Public)) {
    importSpecifiers = "public";
  } else if (match(lexer::TokenType::Private)) {
    importSpecifiers = "private";
  } else if (match(lexer::TokenType::Protected)) {
    importSpecifiers = "protected";
  } else if (match(lexer::TokenType::Internal)) {
    importSpecifiers = "internal";
  }
  if (check(lexer::TokenType::Import)) {
    advance();
    return parseImportDecl(importSpecifiers);
  }
  // 不是 import，恢复状态，让后面的 parse 函数自己处理访问修饰符
  restoreState(state);

  // 直接尝试解析各种声明，用 saveState 和 restoreState
  // 注意：各 parseXxx 内部可能调用 error() 抛出异常，必须用 try-catch
  // 确保异常安全

  // 0. 尝试解析扩展声明（直接检查关键字，避免被其他声明干扰）
  if (check(lexer::TokenType::Extension)) {
    return attachAttributes(parseExtensionDecl());
  }

  // 0.5. 尝试解析函数声明（直接检查 func 关键字）
  if (check(lexer::TokenType::Func)) {
    return attachAttributes(parseFunctionDecl());
  }

  ParserState tryState = saveState();
  // -1. 尝试解析 Getter 声明
  try {
    auto getterDecl = parseGetterDecl();
    if (getterDecl) {
      return attachAttributes(std::move(getterDecl));
    }
  } catch (...) {
  }
  restoreState(tryState);

  tryState = saveState();
  // -0.5. 尝试解析 Setter 声明
  try {
    auto setterDecl = parseSetterDecl();
    if (setterDecl) {
      return attachAttributes(std::move(setterDecl));
    }
  } catch (...) {
  }
  restoreState(tryState);

  // 1. 尝试解析函数声明
  tryState = saveState();
  try {
    auto funcDecl = parseFunctionDecl();
    if (funcDecl) {
      return attachAttributes(std::move(funcDecl));
    }
  } catch (...) {
  }
  restoreState(tryState);

  // 1.5. 尝试解析 concept 声明
  if (check(lexer::TokenType::Concept)) {
    return attachAttributes(parseConceptDecl());
  }

  // 1.6. 尝试解析 attribute 声明
  if (check(lexer::TokenType::Attribute)) {
    return attachAttributes(parseAttributeDecl());
  }

  // 2. 尝试解析命名空间声明
  tryState = saveState();
  try {
    auto namespaceDecl = parseNamespaceDecl();
    if (namespaceDecl) {
      return attachAttributes(std::move(namespaceDecl));
    }
  } catch (...) {
  }
  restoreState(tryState);

  // 3. 尝试解析类声明
  tryState = saveState();
  try {
    auto classDecl = parseClassDecl();
    if (classDecl) {
      return attachAttributes(std::move(classDecl));
    }
  } catch (...) {
  }
  restoreState(tryState);

  // 4. 尝试解析接口声明
  tryState = saveState();
  try {
    auto interfaceDecl = parseInterfaceDecl();
    if (interfaceDecl) {
      return attachAttributes(std::move(interfaceDecl));
    }
  } catch (...) {
  }
  restoreState(tryState);

  // 5. 尝试解析结构体声明
  tryState = saveState();
  try {
    auto structDecl = parseStructDecl();
    if (structDecl) {
      return attachAttributes(std::move(structDecl));
    }
  } catch (...) {
  }
  restoreState(tryState);

  // 5. 尝试解析枚举声明
  tryState = saveState();
  try {
    auto enumDecl = parseEnumDecl();
    if (enumDecl) {
      return attachAttributes(std::move(enumDecl));
    }
  } catch (...) {
  }
  restoreState(tryState);

  // 6. 尝试解析类型别名声明
  tryState = saveState();
  try {
    auto usingDecl = parseTypeAliasDecl();
    if (usingDecl) {
      return attachAttributes(std::move(usingDecl));
    }
  } catch (...) {
  }
  restoreState(tryState);

  // 7. 尝试解析 const 声明（编译期常量，类似 constexpr）
  if (check(lexer::TokenType::Const)) {
    advance(); // 消费 Const

    std::string specifiers = "";
    if (check(lexer::TokenType::Public) || check(lexer::TokenType::Private) ||
        check(lexer::TokenType::Protected) ||
        check(lexer::TokenType::Internal)) {
      specifiers = currentToken->getValue();
      advance();
    }

    auto type = parseType();
    if (!type) {
      error("Expected type after const");
      return nullptr;
    }

    if (!check(lexer::TokenType::Identifier)) {
      error("Expected identifier in const declaration");
      return nullptr;
    }
    std::string name = currentToken->getValue();
    advance();

    std::unique_ptr<ast::Expression> initializer;
    if (match(lexer::TokenType::Assign)) {
      initializer = parseExpression();
    }

    expect(lexer::TokenType::Semicolon, "Expected ';' after const declaration");

    // const 声明创建编译期常量，isConst = true
    return attachAttributes(std::make_unique<ast::VariableDecl>(
        specifiers, false, ast::VariableKind::Let, std::move(type), name,
        std::move(initializer), true, false));
  }

  // 8. 尝试解析函数声明（类成员方法，无 func 关键字）
  if (check(lexer::TokenType::Public) || check(lexer::TokenType::Private) ||
      check(lexer::TokenType::Protected) || check(lexer::TokenType::Internal) ||
      check(lexer::TokenType::Static) || isTypeStart()) {
    // 尝试解析类成员方法
    ParserState methodState = saveState();
    try {
      auto funcDecl = parseFunctionDecl();
      if (funcDecl) {
        return attachAttributes(std::move(funcDecl));
      }
    } catch (...) {
    }
    restoreState(methodState);
  }

  // 9. 尝试解析元组解构声明或变量声明
  if (check(lexer::TokenType::Var) || check(lexer::TokenType::Let) ||
      check(lexer::TokenType::Late) || isTypeStart() ||
      check(lexer::TokenType::Public) || check(lexer::TokenType::Private) ||
      check(lexer::TokenType::Protected) || check(lexer::TokenType::Internal) ||
      check(lexer::TokenType::Static)) {

    ParserState tempState = saveState();
    std::string specifiers = "";

    // 支持多个修饰符组合（如 public static、static 等）
    while (true) {
      if (match(lexer::TokenType::Public)) {
        specifiers += (specifiers.empty() ? "" : " ") + std::string("public");
      } else if (match(lexer::TokenType::Private)) {
        specifiers += (specifiers.empty() ? "" : " ") + std::string("private");
      } else if (match(lexer::TokenType::Protected)) {
        specifiers +=
            (specifiers.empty() ? "" : " ") + std::string("protected");
      } else if (match(lexer::TokenType::Internal)) {
        specifiers += (specifiers.empty() ? "" : " ") + std::string("internal");
      } else if (match(lexer::TokenType::Static)) {
        specifiers += (specifiers.empty() ? "" : " ") + std::string("static");
      } else {
        break;
      }
    }

    bool isLate = match(lexer::TokenType::Late);

    ast::VariableKind kind = ast::VariableKind::Explicit;
    if (match(lexer::TokenType::Var)) {
      kind = ast::VariableKind::Var;
    } else if (match(lexer::TokenType::Let)) {
      kind = ast::VariableKind::Let;
    }

    // 检查是否是元组解构（接下来是 ( 且不是元组类型变量声明）
    if (check(lexer::TokenType::LParen) &&
        !isTupleTypeVariableDeclaration()) {
      // 尝试解析元组解构声明
      auto tupleDestructuringDecl =
          parseTupleDestructuringDecl(specifiers, isLate, kind);
      if (tupleDestructuringDecl) {
        return attachAttributes(std::move(tupleDestructuringDecl));
      }
    }

    // 不是元组解构，恢复状态，尝试解析变量声明
    restoreState(tempState);
    auto varDecl = tryParseVariableDecl();
    if (varDecl) {
      return attachAttributes(std::move(varDecl));
    }

    // tryParse 失败，直接调用 parseVariableDecl 来解析，这样能正确解析 {} 语法
    return attachAttributes(parseVariableDecl());
  }

  error("Expected declaration");
  return nullptr;
}

// 解析模块声明
std::unique_ptr<ast::Declaration> Parser::parseModuleDecl() {
  std::vector<std::string> modulePath;

  if (!check(lexer::TokenType::Identifier)) {
    error("Expected module name");
    return nullptr;
  }
  modulePath.push_back(currentToken->getValue());
  advance();

  while (match(lexer::TokenType::Dot)) {
    if (!check(lexer::TokenType::Identifier)) {
      error("Expected identifier after '.'");
      return nullptr;
    }
    modulePath.push_back(currentToken->getValue());
    advance();
  }

  expect(lexer::TokenType::Semicolon, "Expected ';' after module declaration");

  return std::make_unique<ast::ModuleDecl>(std::move(modulePath));
}

// 解析导入声明
std::unique_ptr<ast::Declaration>
Parser::parseImportDecl(const std::string &specifiers) {
  std::vector<std::string> modulePath;
  std::string alias;

  if (!check(lexer::TokenType::Identifier)) {
    error("Expected module name");
    return nullptr;
  }
  modulePath.push_back(currentToken->getValue());
  advance();

  while (match(lexer::TokenType::Dot)) {
    if (!check(lexer::TokenType::Identifier)) {
      error("Expected identifier after '.'");
      return nullptr;
    }
    modulePath.push_back(currentToken->getValue());
    advance();
  }

  if (match(lexer::TokenType::As)) {
    if (!check(lexer::TokenType::Identifier)) {
      error("Expected alias after 'as'");
      return nullptr;
    }
    alias = currentToken->getValue();
    advance();
  }

  expect(lexer::TokenType::Semicolon, "Expected ';' after import declaration");

  return std::make_unique<ast::ImportDecl>(specifiers, std::move(modulePath),
                                           std::move(alias));
}

// 解析元组解构声明
std::unique_ptr<ast::TupleDestructuringDecl>
Parser::parseTupleDestructuringDecl(const std::string &specifiers, bool isLate,
                                    ast::VariableKind kind) {
  if (!match(lexer::TokenType::LParen)) {
    error("Expected '(' for tuple destructuring");
    return nullptr;
  }
  std::vector<std::string> names;
  if (!check(lexer::TokenType::RParen)) {
    do {
      if (!check(lexer::TokenType::Identifier)) {
        error("Expected identifier in tuple destructuring");
        return nullptr;
      }
      names.push_back(currentToken->getValue());
      advance();
    } while (match(lexer::TokenType::Comma));
  }
  if (!match(lexer::TokenType::RParen)) {
    error("Expected ')' after tuple destructuring names");
    return nullptr;
  }

  if (names.size() < 2) {
    error("Tuple destructuring must have at least 2 names");
    return nullptr;
  }

  std::unique_ptr<ast::Expression> initializer;
  if (match(lexer::TokenType::Assign)) {
    initializer = parseExpression();
  } else {
    error("Tuple destructuring declaration must have an initializer");
    return nullptr;
  }

  if (!match(lexer::TokenType::Semicolon)) {
    error("Expected ';' after tuple destructuring declaration");
    return nullptr;
  }

  return std::make_unique<ast::TupleDestructuringDecl>(
      specifiers, isLate, kind, std::move(names), std::move(initializer));
}

// 解析变量声明
std::unique_ptr<ast::VariableDecl> Parser::parseVariableDecl() {
  std::string specifiers = "";

  // 支持多个修饰符组合（如 public static）
  while (true) {
    if (match(lexer::TokenType::Public)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("public");
      // 处理可能的冒号
      if (match(lexer::TokenType::Colon)) {
        // 冒号已经被消费，继续解析
      }
    } else if (match(lexer::TokenType::Private)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("private");
      // 处理可能的冒号
      if (match(lexer::TokenType::Colon)) {
        // 冒号已经被消费，继续解析
      }
    } else if (match(lexer::TokenType::Protected)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("protected");
      // 处理可能的冒号
      if (match(lexer::TokenType::Colon)) {
        // 冒号已经被消费，继续解析
      }
    } else if (match(lexer::TokenType::Internal)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("internal");
      // 处理可能的冒号
      if (match(lexer::TokenType::Colon)) {
        // 冒号已经被消费，继续解析
      }
    } else if (match(lexer::TokenType::Static)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("static");
    } else {
      break;
    }
  }

  bool isLate = match(lexer::TokenType::Late);

  ast::VariableKind kind = ast::VariableKind::Explicit;

  if (match(lexer::TokenType::Var)) {
    kind = ast::VariableKind::Var;
  } else if (match(lexer::TokenType::Let)) {
    kind = ast::VariableKind::Let;
  }

  // 检查是否是元组解构（接下来是 ( ）
  if (check(lexer::TokenType::LParen)) {
    // 元组解构声明的解析会在 parseDeclaration 中处理
    error("Tuple destructuring should be handled in parseDeclaration");
    return nullptr;
  }

  std::unique_ptr<ast::Node> type;
  // 只有 Explicit 类型（没有 let/var）才需要显式类型
  if (kind == ast::VariableKind::Explicit) {
    if (auto parsedType = parseType()) {
      type = std::move(parsedType);
    }
  }

  if (!check(lexer::TokenType::Identifier)) {
    return nullptr;
  }
  std::string name = currentToken->getValue();
  advance();

  std::unique_ptr<ast::Expression> initializer;
  if (match(lexer::TokenType::Assign)) {
    initializer = parseExpression();
  } else if (check(lexer::TokenType::LBrace)) {
    if (type) {
      auto *typePtr = static_cast<ast::Type *>(type.get());
      initializer = parseStructInit(typePtr->clone());
    } else {
      initializer = parseStructInit();
    }
  }

  expect(lexer::TokenType::Semicolon,
         "Expected ';' after variable declaration");

  // 检查是否是静态变量
  bool isStatic = specifiers.find("static") != std::string::npos;

  return std::make_unique<ast::VariableDecl>(
      specifiers, isLate, kind, std::move(type), name, std::move(initializer),
      false, isStatic);
}

std::unique_ptr<ast::VariableDecl> Parser::parseVariableDeclForFor() {
  std::string specifiers = "";

  while (true) {
    if (match(lexer::TokenType::Public)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("public");
      if (match(lexer::TokenType::Colon)) {
      }
    } else if (match(lexer::TokenType::Private)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("private");
      if (match(lexer::TokenType::Colon)) {
      }
    } else if (match(lexer::TokenType::Protected)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("protected");
      if (match(lexer::TokenType::Colon)) {
      }
    } else if (match(lexer::TokenType::Internal)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("internal");
      if (match(lexer::TokenType::Colon)) {
      }
    } else if (match(lexer::TokenType::Static)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("static");
    } else {
      break;
    }
  }

  bool isLate = match(lexer::TokenType::Late);

  ast::VariableKind kind = ast::VariableKind::Explicit;

  if (match(lexer::TokenType::Var)) {
    kind = ast::VariableKind::Var;
  } else if (match(lexer::TokenType::Let)) {
    kind = ast::VariableKind::Let;
  }

  std::unique_ptr<ast::Node> type;
  if (kind == ast::VariableKind::Explicit) {
    if (auto parsedType = parseType()) {
      type = std::move(parsedType);
    }
  }

  if (!check(lexer::TokenType::Identifier)) {
    return nullptr;
  }
  std::string name = currentToken->getValue();
  advance();

  std::unique_ptr<ast::Expression> initializer;
  if (match(lexer::TokenType::Assign)) {
    initializer = parseExpression();
  } else if (check(lexer::TokenType::LBrace)) {
    if (type) {
      auto *typePtr = static_cast<ast::Type *>(type.get());
      initializer = parseStructInit(typePtr->clone());
    } else {
      initializer = parseStructInit();
    }
  }

  bool isStatic = specifiers.find("static") != std::string::npos;

  return std::make_unique<ast::VariableDecl>(
      specifiers, isLate, kind, std::move(type), name, std::move(initializer),
      false, isStatic);
}

// 尝试解析变量声明（失败时返回 nullptr，不抛异常）
std::unique_ptr<ast::VariableDecl> Parser::tryParseVariableDecl() {
  ParserState state = saveState();
  try {
    std::string specifiers = "";

    // 支持多个修饰符组合（如 public static、static 等）
    while (true) {
      if (match(lexer::TokenType::Public)) {
        specifiers += (specifiers.empty() ? "" : " ") + std::string("public");
        // 处理可能的冒号
        if (match(lexer::TokenType::Colon)) {
          // 冒号已经被消费，继续解析
        }
      } else if (match(lexer::TokenType::Private)) {
        specifiers += (specifiers.empty() ? "" : " ") + std::string("private");
        // 处理可能的冒号
        if (match(lexer::TokenType::Colon)) {
          // 冒号已经被消费，继续解析
        }
      } else if (match(lexer::TokenType::Protected)) {
        specifiers +=
            (specifiers.empty() ? "" : " ") + std::string("protected");
        // 处理可能的冒号
        if (match(lexer::TokenType::Colon)) {
          // 冒号已经被消费，继续解析
        }
      } else if (match(lexer::TokenType::Internal)) {
        specifiers += (specifiers.empty() ? "" : " ") + std::string("internal");
        // 处理可能的冒号
        if (match(lexer::TokenType::Colon)) {
          // 冒号已经被消费，继续解析
        }
      } else if (match(lexer::TokenType::Static)) {
        specifiers += (specifiers.empty() ? "" : " ") + std::string("static");
      } else {
        break;
      }
    }

    bool isLate = match(lexer::TokenType::Late);

    ast::VariableKind kind = ast::VariableKind::Explicit;

    if (match(lexer::TokenType::Var)) {
      kind = ast::VariableKind::Var;
    } else if (match(lexer::TokenType::Let)) {
      kind = ast::VariableKind::Let;
    }

    // 元组类型变量声明（如 `(int x, int y) p = ...;`）不再在这里排除，
// 由 tryParseVariableDecl 解析；元组解构由 parseDeclaration/parseStatement 先判断。
    std::unique_ptr<ast::Node> type;
    // Explicit 必须写类型；late let 也必须写类型；late var 仍然非法。
    if (kind == ast::VariableKind::Explicit ||
        (isLate && kind == ast::VariableKind::Let)) {
      if (auto parsedType = parseType()) {
        type = std::move(parsedType);
      }
    }

    if (!check(lexer::TokenType::Identifier)) {
      restoreState(state);
      return nullptr;
    }
    std::string name = currentToken->getValue();
    advance();

    std::unique_ptr<ast::Expression> initializer;
    if (match(lexer::TokenType::Assign)) {
      initializer = parseExpression();
    } else if (check(lexer::TokenType::LBrace)) {
      if (type) {
        auto *typePtr = static_cast<ast::Type *>(type.get());
        initializer = parseStructInit(typePtr->clone());
      } else {
        initializer = parseStructInit();
      }
    }

    if (!check(lexer::TokenType::Semicolon)) {
      restoreState(state);
      return nullptr;
    }
    advance();

    // 检查是否是静态变量
    bool isStatic = specifiers.find("static") != std::string::npos;

    return std::make_unique<ast::VariableDecl>(
        specifiers, isLate, kind, std::move(type), name, std::move(initializer),
        false, isStatic);
  } catch (...) {
    restoreState(state);
    return nullptr;
  }
}

// 解析命名空间声明
std::unique_ptr<ast::NamespaceDecl> Parser::parseNamespaceDecl() {
  if (!match(lexer::TokenType::Namespace)) {
    return nullptr;
  }

  if (!check(lexer::TokenType::Identifier)) {
    error("Expected namespace name");
    return nullptr;
  }
  std::string name = currentToken->getValue();
  advance();

  if (!match(lexer::TokenType::LBrace)) {
    error("Expected '{' after namespace name");
    return nullptr;
  }

  std::vector<std::unique_ptr<ast::Node>> members;

  while (!check(lexer::TokenType::RBrace) &&
         !check(lexer::TokenType::EndOfFile)) {
    if (auto decl = parseDeclaration()) {
      members.push_back(std::move(decl));
    } else {
      advance();
    }
  }

  if (!match(lexer::TokenType::RBrace)) {
    error("Expected '}' to close namespace");
    return nullptr;
  }

  return std::make_unique<ast::NamespaceDecl>(name, std::move(members));
}

// 解析函数声明
std::unique_ptr<ast::FunctionDecl> Parser::parseFunctionDecl() {
  std::string specifiers = "";
  bool isImplicitOperator = false;
  std::unique_ptr<ast::Node> targetType;
  std::unique_ptr<ast::Node> returnType;

  // 首先保存当前状态，检查是否有访问修饰符和implicit operator
  ParserState checkAll = saveState();

  // 先尝试解析可能的访问修饰符（可以有多个：public static 等）
  std::string tempSpecifiers = "";
  while (true) {
    if (match(lexer::TokenType::Public)) {
      tempSpecifiers += "public ";
    } else if (match(lexer::TokenType::Private)) {
      tempSpecifiers += "private ";
    } else if (match(lexer::TokenType::Protected)) {
      tempSpecifiers += "protected ";
    } else if (match(lexer::TokenType::Internal)) {
      tempSpecifiers += "internal ";
    } else if (match(lexer::TokenType::Static)) {
      tempSpecifiers += "static ";
    } else if (match(lexer::TokenType::Virtual)) {
      tempSpecifiers += "virtual ";
    } else if (match(lexer::TokenType::Abstract)) {
      tempSpecifiers += "abstract ";
    } else if (match(lexer::TokenType::Override)) {
      tempSpecifiers += "override ";
    } else {
      break;
    }
  }
  if (!tempSpecifiers.empty() && tempSpecifiers.back() == ' ') {
    tempSpecifiers.pop_back();
  }

  // 情况0: implicit operator
  if (match(lexer::TokenType::Implicit)) {
    if (match(lexer::TokenType::Operator)) {
      ParserState typeState = saveState();
      auto tempTarget = parseType();
      if (tempTarget && check(lexer::TokenType::LParen)) {
        isImplicitOperator = true;
      }
      restoreState(typeState);
    }
  }

  restoreState(checkAll);

  // 现在根据检查结果，消费实际的token（支持多个修饰符组合）
  while (true) {
    if (match(lexer::TokenType::Public)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("public");
    } else if (match(lexer::TokenType::Private)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("private");
    } else if (match(lexer::TokenType::Protected)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("protected");
    } else if (match(lexer::TokenType::Internal)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("internal");
    } else if (match(lexer::TokenType::Static)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("static");
    } else if (match(lexer::TokenType::Virtual)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("virtual");
    } else if (match(lexer::TokenType::Abstract)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("abstract");
    } else if (match(lexer::TokenType::Override)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("override");
    } else {
      break;
    }
  }

  std::string name;
  bool hasFunc = false;

  if (isImplicitOperator) {
    match(lexer::TokenType::Implicit);
    match(lexer::TokenType::Operator);
    targetType = parseType();
    if (!targetType) {
      error("Expected target type after 'operator'");
      return nullptr;
    }
    name = "implicit_operator_" + targetType->toString();
    hasFunc = true;
  }
  // 正常流程
  else {
    // 情况1: 带 func 关键字的函数
    if (match(lexer::TokenType::Func)) {
      hasFunc = true;
      // 检查是否是运算符重载
      if (match(lexer::TokenType::Operator)) {
        // 解析运算符
        if (check(lexer::TokenType::Plus)) {
          name = "operator+";
          advance();
        } else if (check(lexer::TokenType::Minus)) {
          name = "operator-";
          advance();
        } else if (check(lexer::TokenType::Multiply)) {
          name = "operator*";
          advance();
        } else if (check(lexer::TokenType::Divide)) {
          name = "operator/";
          advance();
        } else if (check(lexer::TokenType::Modulus)) {
          name = "operator%";
          advance();
        } else if (check(lexer::TokenType::Power)) {
          name = "operator**";
          advance();
        } else if (check(lexer::TokenType::Eq)) {
          name = "operator==";
          advance();
        } else if (check(lexer::TokenType::Ne)) {
          name = "operator!=";
          advance();
        } else if (check(lexer::TokenType::Lt)) {
          name = "operator<";
          advance();
        } else if (check(lexer::TokenType::Le)) {
          name = "operator<=";
          advance();
        } else if (check(lexer::TokenType::Gt)) {
          name = "operator>";
          advance();
        } else if (check(lexer::TokenType::Ge)) {
          name = "operator>=";
          advance();
        } else if (check(lexer::TokenType::LBracket)) {
          name = "operator[]";
          advance();
          expect(lexer::TokenType::RBracket,
                 "Expected ']' after '[' in operator[]");
        } else if (check(lexer::TokenType::LParen)) {
          name = "operator()";
          advance();
          expect(lexer::TokenType::RParen,
                 "Expected ')' after '(' in operator()");
        } else if (check(lexer::TokenType::AddAssign)) {
          name = "operator+=";
          advance();
        } else if (check(lexer::TokenType::SubAssign)) {
          name = "operator-=";
          advance();
        } else if (check(lexer::TokenType::MulAssign)) {
          name = "operator*=";
          advance();
        } else if (check(lexer::TokenType::DivAssign)) {
          name = "operator/=";
          advance();
        } else if (check(lexer::TokenType::ModAssign)) {
          name = "operator%=";
          advance();
        } else if (check(lexer::TokenType::And)) {
          name = "operator&";
          advance();
        } else if (check(lexer::TokenType::Bar)) {
          name = "operator|";
          advance();
        } else if (check(lexer::TokenType::Tilde)) {
          name = "operator~";
          advance();
        } else if (check(lexer::TokenType::Not)) {
          name = "operator!";
          advance();
        } else if (check(lexer::TokenType::LogicAnd)) {
          name = "operator&&";
          advance();
        } else if (check(lexer::TokenType::LogicOr)) {
          name = "operator||";
          advance();
        } else if (check(lexer::TokenType::Shl)) {
          name = "operator<<";
          advance();
        } else if (check(lexer::TokenType::Shr)) {
          name = "operator>>";
          advance();
        } else if (check(lexer::TokenType::Assign)) {
          name = "operator=";
          advance();
        } else if (check(lexer::TokenType::Dollar) ||
                   (check(lexer::TokenType::StringLiteral) &&
                    currentToken->getValue() == "\"$\"")) {
          name = "operator$";
          advance();
        } else {
          error("Expected operator symbol after 'operator'");
          return nullptr;
        }
      } else {
        // 普通函数
        if (!check(lexer::TokenType::Identifier)) {
          error("Expected function name");
          return nullptr;
        }
        name = currentToken->getValue();
        advance();
      }
    }
    // 情况2: 析构函数 ~Name
    else if (check(lexer::TokenType::Tilde)) {
      advance();
      if (!check(lexer::TokenType::Identifier)) {
        error("Expected identifier after '~' for destructor");
        return nullptr;
      }
      name = "~" + currentToken->getValue();
      advance();
    }
    // 情况2.5: 操作符重载（无 func 关键字，直接 operator）
    else if (check(lexer::TokenType::Operator)) {
      advance();
      if (check(lexer::TokenType::Plus)) {
        name = "operator+";
        advance();
      } else if (check(lexer::TokenType::Minus)) {
        name = "operator-";
        advance();
      } else if (check(lexer::TokenType::Multiply)) {
        name = "operator*";
        advance();
      } else if (check(lexer::TokenType::Divide)) {
        name = "operator/";
        advance();
      } else if (check(lexer::TokenType::Modulus)) {
        name = "operator%";
        advance();
      } else if (check(lexer::TokenType::Power)) {
        name = "operator**";
        advance();
      } else if (check(lexer::TokenType::Eq)) {
        name = "operator==";
        advance();
      } else if (check(lexer::TokenType::Ne)) {
        name = "operator!=";
        advance();
      } else if (check(lexer::TokenType::Lt)) {
        name = "operator<";
        advance();
      } else if (check(lexer::TokenType::Le)) {
        name = "operator<=";
        advance();
      } else if (check(lexer::TokenType::Gt)) {
        name = "operator>";
        advance();
      } else if (check(lexer::TokenType::Ge)) {
        name = "operator>=";
        advance();
      } else if (check(lexer::TokenType::LBracket)) {
        name = "operator[]";
        advance();
        expect(lexer::TokenType::RBracket,
               "Expected ']' after '[' in operator[]");
      } else if (check(lexer::TokenType::LParen)) {
        name = "operator()";
        advance();
        expect(lexer::TokenType::RParen,
               "Expected ')' after '(' in operator()");
      } else if (check(lexer::TokenType::AddAssign)) {
        name = "operator+=";
        advance();
      } else if (check(lexer::TokenType::SubAssign)) {
        name = "operator-=";
        advance();
      } else if (check(lexer::TokenType::MulAssign)) {
        name = "operator*=";
        advance();
      } else if (check(lexer::TokenType::DivAssign)) {
        name = "operator/=";
        advance();
      } else if (check(lexer::TokenType::ModAssign)) {
        name = "operator%=";
        advance();
      } else if (check(lexer::TokenType::And)) {
        name = "operator&";
        advance();
      } else if (check(lexer::TokenType::Bar)) {
        name = "operator|";
        advance();
      } else if (check(lexer::TokenType::Tilde)) {
        name = "operator~";
        advance();
      } else if (check(lexer::TokenType::Not)) {
        name = "operator!";
        advance();
      } else if (check(lexer::TokenType::LogicAnd)) {
        name = "operator&&";
        advance();
      } else if (check(lexer::TokenType::LogicOr)) {
        name = "operator||";
        advance();
      } else if (check(lexer::TokenType::Shl)) {
        name = "operator<<";
        advance();
      } else if (check(lexer::TokenType::Shr)) {
        name = "operator>>";
        advance();
      } else if (check(lexer::TokenType::Assign)) {
        name = "operator=";
        advance();
      } else if (check(lexer::TokenType::Dollar) ||
                 (check(lexer::TokenType::StringLiteral) &&
                  currentToken->getValue() == "\"$\"")) {
        name = "operator$";
        advance();
      } else {
        error("Expected operator symbol after 'operator'");
        return nullptr;
      }
    }
    // 情况3: 构造函数 Name（无 func，无 ~，但跟着 (）
    else if (check(lexer::TokenType::Identifier)) {
      // 我们需要前瞻一个 token 看看是不是 '('，如果是，那就是构造函数
      ParserState state = saveState();
      name = currentToken->getValue();
      advance();
      if (check(lexer::TokenType::LParen)) {
        // 是构造函数
      } else {
        // 不是，恢复状态
        restoreState(state);
        // 尝试解析类成员方法（无 func 关键字，有返回类型）
        ParserState methodState = saveState();
        returnType = parseType();
        // 方法名可以是标识符，也可以是某些关键字（如 get、set）
        if (returnType &&
            (check(lexer::TokenType::Identifier) ||
             check(lexer::TokenType::Get) || check(lexer::TokenType::Set))) {
          // 有返回类型，这是一个类成员方法
          name = currentToken->getValue();
          advance();
        } else {
          // 不是类成员方法，恢复状态
          restoreState(methodState);
          return nullptr;
        }
      }
    }
    // 情况4: 类成员方法（有返回类型，无 func 关键字）
    else if (isTypeStart()) {
      // 尝试解析类成员方法
      ParserState methodState = saveState();
      returnType = parseType();
      // 方法名可以是标识符，也可以是某些关键字（如 get、set）
      if (returnType &&
          (check(lexer::TokenType::Identifier) ||
           check(lexer::TokenType::Get) || check(lexer::TokenType::Set))) {
        // 有返回类型，检查后面是否有左括号
        name = currentToken->getValue();
        advance();
        if (check(lexer::TokenType::LParen)) {
          // 是类成员方法
        } else {
          // 不是类成员方法，恢复状态
          restoreState(methodState);
          return nullptr;
        }
      } else {
        // 不是类成员方法，恢复状态
        restoreState(methodState);
        return nullptr;
      }
    } else {
      // 都不是
      return nullptr;
    }
  }

  std::vector<std::unique_ptr<ast::Node>> templateParams;
  if (match(lexer::TokenType::Lt)) {
    auto rawTemplateParams = parseTemplateParameters();
    for (auto &param : rawTemplateParams) {
      templateParams.push_back(std::unique_ptr<ast::Node>(param.release()));
    }
    expect(lexer::TokenType::Gt, "Expected '>' after template parameters");
  }

  expect(lexer::TokenType::LParen, "Expected '(' after function name");
  auto params = parseParameterList();
  expect(lexer::TokenType::RParen, "Expected ')' after parameters");

  // 检查函数后缀 ! 表示不可变方法（必须在 -> 之前，语法为 func foo()! -> Type）
  bool isImmutable = false;
  if (!isImplicitOperator && match(lexer::TokenType::Not)) {
    isImmutable = true;
  }

  if (isImplicitOperator) {
    returnType = std::move(targetType);
  } else if (!returnType && match(lexer::TokenType::Arrow)) {
    returnType = parseType();
  }

  std::unique_ptr<ast::WhereClause> whereClause;
  if (match(lexer::TokenType::Where)) {
    whereClause = parseWhereClause();
  }

  std::unique_ptr<ast::Node> requiresClause;
  if (match(lexer::TokenType::Requires)) {
    requiresClause = parseRequiresClause();
  }

  std::unique_ptr<ast::Node> body;
  std::unique_ptr<ast::Expression> arrowExpr;

  // 解析 base() 构造函数调用
  std::unique_ptr<ast::Expression> baseCall;
  if (match(lexer::TokenType::Colon)) {
    if (match(lexer::TokenType::Base)) {
      expect(lexer::TokenType::LParen, "Expected '(' after 'base'");
      if (!check(lexer::TokenType::RParen)) {
        baseCall = parseExpression();
      }
      expect(lexer::TokenType::RParen, "Expected ')' after base arguments");
    }
  }

  if (match(lexer::TokenType::FatArrow)) {
    arrowExpr = parseExpression();
    expect(lexer::TokenType::Semicolon, "Expected ';' after arrow expression");
  } else if (check(lexer::TokenType::LBrace)) {
    body = parseCompoundStmt();
  } else {
    expect(lexer::TokenType::Semicolon,
           "Expected ';' after function declaration");
  }

  // 检查参数列表中是否有可变参数
  bool isVariadic = false;
  for (const auto &param : params) {
    if (auto *p = dynamic_cast<ast::Parameter *>(param.get())) {
      if (p->isVariadic) {
        isVariadic = true;
        break;
      }
    }
  }

  // 检查是否是静态函数
  bool isStatic = specifiers.find("static") != std::string::npos;

  return std::make_unique<ast::FunctionDecl>(
      specifiers, name, std::move(templateParams), std::move(params),
      std::move(returnType), std::move(whereClause), std::move(requiresClause),
      std::move(body), std::move(arrowExpr), isImmutable, std::move(baseCall),
      isVariadic, isStatic);
}

// 解析类声明
std::unique_ptr<ast::ClassDecl> Parser::parseClassDecl() {
  std::string specifiers = "";

  // 支持多个修饰符组合（如 public abstract、abstract 等）
  while (true) {
    if (match(lexer::TokenType::Public)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("public");
    } else if (match(lexer::TokenType::Private)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("private");
    } else if (match(lexer::TokenType::Protected)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("protected");
    } else if (match(lexer::TokenType::Internal)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("internal");
    } else if (match(lexer::TokenType::Abstract)) {
      specifiers += (specifiers.empty() ? "" : " ") + std::string("abstract");
    } else {
      break;
    }
  }

  // 检查并消费 Class 关键字
  if (!match(lexer::TokenType::Class)) {
    return nullptr; // 不是类声明，返回 nullptr
  }

  if (!check(lexer::TokenType::Identifier)) {
    error("Expected class name");
    return nullptr;
  }

  std::string name = currentToken->getValue();
  advance();

  // 解析模板参数
  std::vector<std::unique_ptr<ast::Node>> templateParams;
  if (match(lexer::TokenType::Lt)) {
    auto rawTemplateParams = parseTemplateParameters();
    for (auto &param : rawTemplateParams) {
      templateParams.push_back(std::unique_ptr<ast::Node>(param.release()));
    }
    if (!match(lexer::TokenType::Gt)) {
      error("Expected '>' after template parameters");
    }
  }

  std::string baseClass;
  std::vector<std::string> baseClasses;
  std::vector<std::string> interfaces;
  if (match(lexer::TokenType::Colon)) {
    // 解析继承列表（基类和接口）
    do {
      if (!check(lexer::TokenType::Identifier)) {
        error("Expected base class or interface name");
        return nullptr;
      }

      std::string name = currentToken->getValue();
      advance();

      // 检查是否是第一个基类
      if (baseClass.empty()) {
        baseClass = name;
        baseClasses.push_back(name);
      } else {
        // 其余的都作为基类（多继承）
        baseClasses.push_back(name);
      }
    } while (match(lexer::TokenType::Comma));
  }

  // 类级 where 约束：class Box<T> where Comparable<T> { ... }
  std::unique_ptr<ast::WhereClause> whereClause;
  if (match(lexer::TokenType::Where)) {
    whereClause = parseWhereClause();
  }

  expect(lexer::TokenType::LBrace, "Expected '{' after class declaration");

  std::vector<std::unique_ptr<ast::Node>> members;
  std::string currentAccessSpecifier;
  while (!check(lexer::TokenType::RBrace) &&
         !check(lexer::TokenType::EndOfFile)) {
    // 检查并跳过访问修饰符（如 public:, private:, protected:）
    if (check(lexer::TokenType::Public) || check(lexer::TokenType::Private) ||
        check(lexer::TokenType::Protected) ||
        check(lexer::TokenType::Internal)) {
      // 保存状态
      ParserState state = saveState();
      auto accessToken = currentToken;
      // 消费访问修饰符
      advance();
      // 检查是否有冒号
      if (check(lexer::TokenType::Colon)) {
        // 消费冒号
        advance();
        // 这是访问修饰符声明，记录当前访问级别并跳过它
        if (accessToken) {
          currentAccessSpecifier = accessToken->getValue();
        }
        continue;
      }
      // 如果没有冒号，说明这是成员的访问修饰符，恢复状态
      restoreState(state);
    }

    auto decl = parseDeclaration();
    if (decl) {
      if (!currentAccessSpecifier.empty()) {
        if (auto *funcDecl = dynamic_cast<ast::FunctionDecl *>(decl.get())) {
          if (funcDecl->specifiers.empty()) {
            funcDecl->specifiers = currentAccessSpecifier;
          }
        } else if (auto *varDecl =
                       dynamic_cast<ast::VariableDecl *>(decl.get())) {
          if (varDecl->specifiers.empty()) {
            varDecl->specifiers = currentAccessSpecifier;
          }
        } else if (auto *getterDecl =
                       dynamic_cast<ast::GetterDecl *>(decl.get())) {
          if (getterDecl->specifiers.empty()) {
            getterDecl->specifiers = currentAccessSpecifier;
          }
        } else if (auto *setterDecl =
                       dynamic_cast<ast::SetterDecl *>(decl.get())) {
          if (setterDecl->specifiers.empty()) {
            setterDecl->specifiers = currentAccessSpecifier;
          }
        }
      }
      members.push_back(std::move(decl));
    } else {
      // 如果解析失败，跳过当前token以避免无限循环
      advance();
    }
  }

  expect(lexer::TokenType::RBrace, "Expected '}' after class body");
  match(lexer::TokenType::Semicolon);

  return std::make_unique<ast::ClassDecl>(
      specifiers, name, std::move(templateParams), baseClass,
      std::move(baseClasses), std::move(interfaces), std::move(members),
      std::move(whereClause));
}

// 解析接口声明
std::unique_ptr<ast::InterfaceDecl> Parser::parseInterfaceDecl() {
  std::string specifiers = "";

  if (match(lexer::TokenType::Public)) {
    specifiers = "public";
  } else if (match(lexer::TokenType::Private)) {
    specifiers = "private";
  } else if (match(lexer::TokenType::Protected)) {
    specifiers = "protected";
  } else if (match(lexer::TokenType::Internal)) {
    specifiers = "internal";
  }

  // 检查并消费 Interface 关键字
  if (!match(lexer::TokenType::Interface)) {
    return nullptr; // 不是接口声明，返回 nullptr
  }

  if (!check(lexer::TokenType::Identifier)) {
    error("Expected interface name");
    return nullptr;
  }

  std::string name = currentToken->getValue();
  advance();

  // 解析父接口列表
  std::vector<std::string> baseInterfaces;
  if (match(lexer::TokenType::Colon)) {
    // 解析继承列表（父接口）
    do {
      if (!check(lexer::TokenType::Identifier)) {
        error("Expected base interface name");
        return nullptr;
      }

      std::string baseName = currentToken->getValue();
      advance();
      baseInterfaces.push_back(baseName);
    } while (match(lexer::TokenType::Comma));
  }

  expect(lexer::TokenType::LBrace, "Expected '{' after interface declaration");

  std::vector<std::unique_ptr<ast::Node>> members;
  while (!check(lexer::TokenType::RBrace) &&
         !check(lexer::TokenType::EndOfFile)) {
    // 接口成员只能是方法声明（没有函数体）
    auto member = parseDeclaration();
    if (member) {
      members.push_back(std::move(member));
    }
  }

  expect(lexer::TokenType::RBrace, "Expected '}' after interface body");

  return std::make_unique<ast::InterfaceDecl>(
      specifiers, name, std::move(baseInterfaces), std::move(members));
}

// 解析 concept 声明
std::unique_ptr<ast::ConceptDecl> Parser::parseConceptDecl() {
  // 消费 concept 关键字
  if (!match(lexer::TokenType::Concept)) {
    return nullptr;
  }

  if (!check(lexer::TokenType::Identifier)) {
    error("Expected concept name");
    return nullptr;
  }

  std::string name = currentToken->getValue();
  advance();

  // 解析模板参数 <T, U, ...>
  std::vector<std::unique_ptr<ast::Node>> templateParams;
  if (match(lexer::TokenType::Lt)) {
    do {
      if (!check(lexer::TokenType::Identifier)) {
        error("Expected template parameter name");
        return nullptr;
      }
      std::string paramName = currentToken->getValue();
      advance();
      templateParams.push_back(
          std::make_unique<ast::TemplateParameter>(paramName));
    } while (match(lexer::TokenType::Comma));

    if (!check(lexer::TokenType::Gt)) {
      error("Expected '>' after template parameters");
      return nullptr;
    }
    advance(); // 消费 '>'
  }

  // 解析约束（可选）
  std::vector<std::unique_ptr<ast::Node>> constraints;

  // 推荐写法：concept Addable<T> = requires (T a, T b) { ... };
  if (match(lexer::TokenType::Assign)) {
    if (!match(lexer::TokenType::Requires)) {
      error("Expected 'requires' after '=' in concept declaration");
      return nullptr;
    }
    auto requiresExpr = parseRequiresExpression();
    if (!requiresExpr) {
      return nullptr;
    }
    constraints.push_back(std::move(requiresExpr));
    expect(lexer::TokenType::Semicolon,
           "Expected ';' after concept requires clause");
    return std::make_unique<ast::ConceptDecl>(
        name, std::move(templateParams), std::move(constraints));
  }

  if (match(lexer::TokenType::Where)) {
    // 简化处理：跳过 where 子句内容直到 { 或 ;
    while (!check(lexer::TokenType::LBrace) &&
           !check(lexer::TokenType::Semicolon) &&
           !check(lexer::TokenType::EndOfFile)) {
      advance();
    }
  }

  // 解析 body
  if (match(lexer::TokenType::LBrace)) {
    // 有 body 的 concept
    while (!check(lexer::TokenType::RBrace) &&
           !check(lexer::TokenType::EndOfFile)) {
      advance(); // 简化处理，跳过 body 内容
    }
    expect(lexer::TokenType::RBrace, "Expected '}' after concept body");
  } else {
    // 无 body 的 concept（只有 where 子句）
    expect(lexer::TokenType::Semicolon,
           "Expected ';' or '{' after concept declaration");
  }

  return std::make_unique<ast::ConceptDecl>(name, std::move(templateParams),
                                            std::move(constraints));
}

// 解析 attribute 声明
std::unique_ptr<ast::AttributeDecl> Parser::parseAttributeDecl() {
  if (!match(lexer::TokenType::Attribute)) {
    return nullptr;
  }

  if (!check(lexer::TokenType::Identifier)) {
    error("Expected attribute name");
    return nullptr;
  }

  std::string name = currentToken->getValue();
  advance();

  auto attrDecl = std::make_unique<ast::AttributeDecl>(name);

  if (!match(lexer::TokenType::LBrace)) {
    error("Expected '{' after attribute name");
    return nullptr;
  }

  while (!check(lexer::TokenType::RBrace) &&
         !check(lexer::TokenType::EndOfFile)) {
    if (!check(lexer::TokenType::Identifier)) {
      error("Expected field name in attribute");
      return nullptr;
    }

    std::string fieldName = currentToken->getValue();
    advance();

    std::unique_ptr<ast::Type> fieldType;
    if (match(lexer::TokenType::Colon)) {
      fieldType = parseType();
      if (!fieldType) {
        error("Expected type after ':'");
        return nullptr;
      }
    }

    std::unique_ptr<ast::Expression> defaultValue;
    if (match(lexer::TokenType::Assign)) {
      defaultValue = parseExpression();
      if (!defaultValue) {
        error("Expected default value after '='");
        return nullptr;
      }
    }

    auto field = std::make_unique<ast::AttributeField>(
        fieldName, std::move(fieldType), std::move(defaultValue));
    attrDecl->addField(std::move(field));

    if (!match(lexer::TokenType::Comma)) {
      break;
    }
  }

  if (!match(lexer::TokenType::RBrace)) {
    error("Expected '}' after attribute fields");
    return nullptr;
  }

  return attrDecl;
}

// 解析 attribute 应用
std::unique_ptr<ast::AttributeApplication> Parser::parseAttributeApplication() {
  if (!match(lexer::TokenType::LBracket)) {
    return nullptr;
  }

  if (!check(lexer::TokenType::Identifier)) {
    error("Expected attribute name");
    return nullptr;
  }

  std::string name = currentToken->getValue();
  advance();

  auto attrApp = std::make_unique<ast::AttributeApplication>(name);

  // 解析参数列表
  if (match(lexer::TokenType::LParen)) {
    while (!check(lexer::TokenType::RParen) &&
           !check(lexer::TokenType::EndOfFile)) {
      std::string argName = "";
      ParserState state = saveState();

      // 检查是否是命名参数 (name = value)
      if (check(lexer::TokenType::Identifier)) {
        std::string potentialName = currentToken->getValue();
        advance();
        if (match(lexer::TokenType::Assign)) {
          argName = potentialName;
        } else {
          restoreState(state);
        }
      }

      auto value = parseExpression();
      if (!value) {
        error("Expected attribute argument value");
        return nullptr;
      }

      auto arg =
          std::make_unique<ast::AttributeArgument>(argName, std::move(value));
      attrApp->addArgument(std::move(arg));

      if (!match(lexer::TokenType::Comma)) {
        break;
      }
    }

    if (!match(lexer::TokenType::RParen)) {
      error("Expected ')' after attribute arguments");
      return nullptr;
    }
  }

  if (!match(lexer::TokenType::RBracket)) {
    error("Expected ']' after attribute");
    return nullptr;
  }

  return attrApp;
}

// 解析结构体声明
std::unique_ptr<ast::StructDecl> Parser::parseStructDecl() {
  std::string specifiers = "";

  if (match(lexer::TokenType::Public)) {
    specifiers = "public";
  } else if (match(lexer::TokenType::Private)) {
    specifiers = "private";
  } else if (match(lexer::TokenType::Protected)) {
    specifiers = "protected";
  } else if (match(lexer::TokenType::Internal)) {
    specifiers = "internal";
  }

  // 检查并消费 Struct 关键字
  if (!match(lexer::TokenType::Struct)) {
    return nullptr; // 不是结构体声明，返回 nullptr
  }

  if (!check(lexer::TokenType::Identifier)) {
    error("Expected struct name");
    return nullptr;
  }

  std::string name = currentToken->getValue();
  advance();

  // 解析模板参数：struct Point<T> { ... }
  std::vector<std::unique_ptr<ast::Node>> templateParams;
  if (match(lexer::TokenType::Lt)) {
    auto rawTemplateParams = parseTemplateParameters();
    for (auto &param : rawTemplateParams) {
      templateParams.push_back(std::unique_ptr<ast::Node>(param.release()));
    }
    if (!match(lexer::TokenType::Gt)) {
      error("Expected '>' after template parameters");
    }
  }

  expect(lexer::TokenType::LBrace, "Expected '{' after struct declaration");

  std::vector<std::unique_ptr<ast::Node>> members;
  while (!check(lexer::TokenType::RBrace) &&
         !check(lexer::TokenType::EndOfFile)) {
    members.push_back(parseDeclaration());
  }

  expect(lexer::TokenType::RBrace, "Expected '}' after struct body");

  return std::make_unique<ast::StructDecl>(specifiers, name,
                                           std::move(templateParams),
                                           std::move(members));
}

// 解析枚举声明
std::unique_ptr<ast::EnumDecl> Parser::parseEnumDecl() {
  std::string specifiers = "";

  if (match(lexer::TokenType::Public)) {
    specifiers = "public";
  } else if (match(lexer::TokenType::Private)) {
    specifiers = "private";
  } else if (match(lexer::TokenType::Protected)) {
    specifiers = "protected";
  } else if (match(lexer::TokenType::Internal)) {
    specifiers = "internal";
  }

  // 检查并消费 Enum 关键字
  if (!match(lexer::TokenType::Enum)) {
    return nullptr; // 不是枚举声明，返回 nullptr
  }

  if (!check(lexer::TokenType::Identifier)) {
    error("Expected enum name");
    return nullptr;
  }

  std::string name = currentToken->getValue();
  advance();

  expect(lexer::TokenType::LBrace, "Expected '{' after enum declaration");

  std::vector<std::unique_ptr<ast::EnumMember>> members;
  while (!check(lexer::TokenType::RBrace) &&
         !check(lexer::TokenType::EndOfFile)) {
    members.push_back(parseEnumMember());
    if (!match(lexer::TokenType::Comma)) {
      break;
    }
  }

  expect(lexer::TokenType::RBrace, "Expected '}' after enum body");

  return std::make_unique<ast::EnumDecl>(specifiers, name, std::move(members));
}

// 解析枚举成员
std::unique_ptr<ast::EnumMember> Parser::parseEnumMember() {
  if (!check(lexer::TokenType::Identifier)) {
    error("Expected enum member name");
    return nullptr;
  }

  std::string name = currentToken->getValue();
  advance();

  std::unique_ptr<ast::Expression> value;
  if (match(lexer::TokenType::Assign)) {
    value = parseExpression();
  }

  return std::make_unique<ast::EnumMember>(name, std::move(value));
}

// 解析扩展声明
std::unique_ptr<ast::Declaration> Parser::parseExtensionDecl() {
  // 检查并消费 Extension 关键字
  if (!match(lexer::TokenType::Extension)) {
    return nullptr;
  }

  // 解析被扩展的类型
  auto extendedType = parseType();
  if (!extendedType) {
    error("Expected type after 'extension'");
    return nullptr;
  }

  expect(lexer::TokenType::LBrace, "Expected '{' after extended type");

  std::vector<std::unique_ptr<ast::Node>> members;
  while (!check(lexer::TokenType::RBrace) &&
         !check(lexer::TokenType::EndOfFile)) {
    members.push_back(parseDeclaration());
  }

  expect(lexer::TokenType::RBrace, "Expected '}' after extension body");

  return std::make_unique<ast::ExtensionDecl>(std::move(extendedType),
                                              std::move(members));
}

// 解析 Getter 声明
std::unique_ptr<ast::GetterDecl> Parser::parseGetterDecl() {
  // 先解析访问修饰符和 static（可能在 get 关键字之前）
  std::string specifiers = "";
  while (true) {
    if (check(lexer::TokenType::Public)) {
      specifiers += "public ";
      advance();
    } else if (check(lexer::TokenType::Private)) {
      specifiers += "private ";
      advance();
    } else if (check(lexer::TokenType::Protected)) {
      specifiers += "protected ";
      advance();
    } else if (check(lexer::TokenType::Internal)) {
      specifiers += "internal ";
      advance();
    } else if (check(lexer::TokenType::Static)) {
      specifiers += "static ";
      advance();
    } else {
      break;
    }
  }

  // 检查是否是 getter 声明（必须有 get 关键字）
  if (!check(lexer::TokenType::Get)) {
    return nullptr;
  }

  // 消费 Get 关键字
  advance();

  // Getter 名称必须存在；若后续不是标识符，则回退，不视为 GetterDecl
  if (!check(lexer::TokenType::Identifier)) {
    return nullptr;
  }
  std::string name = currentToken->getValue();
  advance();

  // Getter 必须带返回类型：通过 '->' 指定类型
  std::unique_ptr<ast::Node> returnType;
  if (!match(lexer::TokenType::Arrow)) {
    error("Expected '->' return type after getter name");
    return nullptr;
  }
  returnType = parseType();
  if (!returnType) {
    error("Expected return type after '->'");
    return nullptr;
  }

  // 解析函数体或箭头表达式
  std::unique_ptr<ast::Node> body;
  std::unique_ptr<ast::Expression> arrowExpr;

  if (match(lexer::TokenType::FatArrow)) {
    arrowExpr = parseExpression();
    expect(lexer::TokenType::Semicolon, "Expected ';' after arrow expression");
  } else if (check(lexer::TokenType::LBrace)) {
    body = parseCompoundStmt();
  } else {
    // GetterDecl 语法需要一个实现体
    error("Expected '{' after getter return type");
  }

  return std::make_unique<ast::GetterDecl>(
      specifiers, name, std::move(returnType), std::move(body),
      std::move(arrowExpr));
}

// 解析 Setter 声明
std::unique_ptr<ast::SetterDecl> Parser::parseSetterDecl() {
  // 先解析访问修饰符和 static（可能在 set 关键字之前）
  std::string specifiers = "";
  while (true) {
    if (check(lexer::TokenType::Public)) {
      specifiers += "public ";
      advance();
    } else if (check(lexer::TokenType::Private)) {
      specifiers += "private ";
      advance();
    } else if (check(lexer::TokenType::Protected)) {
      specifiers += "protected ";
      advance();
    } else if (check(lexer::TokenType::Internal)) {
      specifiers += "internal ";
      advance();
    } else if (check(lexer::TokenType::Static)) {
      specifiers += "static ";
      advance();
    } else {
      break;
    }
  }

  // 检查是否是 setter 声明（必须有 set 关键字）
  if (!check(lexer::TokenType::Set)) {
    return nullptr;
  }

  // 消费 Set 关键字
  advance();

  if (!check(lexer::TokenType::Identifier)) {
    error("Expected setter name");
    return nullptr;
  }
  std::string name = currentToken->getValue();
  advance();

  // 解析参数
  expect(lexer::TokenType::LParen, "Expected '(' after setter name");

  auto param = parseParameter();
  if (!param) {
    error("Expected parameter for setter");
    return nullptr;
  }

  expect(lexer::TokenType::RParen, "Expected ')' after setter parameter");

  // 解析函数体或箭头表达式
  std::unique_ptr<ast::Node> body;
  std::unique_ptr<ast::Expression> arrowExpr;

  if (match(lexer::TokenType::FatArrow)) {
    arrowExpr = parseExpression();
    expect(lexer::TokenType::Semicolon, "Expected ';' after arrow expression");
  } else if (check(lexer::TokenType::LBrace)) {
    body = parseCompoundStmt();
  } else {
    expect(lexer::TokenType::Semicolon,
           "Expected ';' after setter declaration");
  }

  // 将 unique_ptr<Node> 转换为 unique_ptr<Parameter>
  auto parameter = std::unique_ptr<ast::Parameter>(
      static_cast<ast::Parameter *>(param.release()));

  return std::make_unique<ast::SetterDecl>(
      specifiers, name, std::move(parameter), std::move(body),
      std::move(arrowExpr));
}

// 解析类型别名声明
std::unique_ptr<ast::TypeAliasDecl> Parser::parseTypeAliasDecl() {
  std::string specifiers = "";

  if (match(lexer::TokenType::Public)) {
    specifiers = "public";
  } else if (match(lexer::TokenType::Private)) {
    specifiers = "private";
  } else if (match(lexer::TokenType::Protected)) {
    specifiers = "protected";
  } else if (match(lexer::TokenType::Internal)) {
    specifiers = "internal";
  }

  // 检查并消费 Using 关键字
  if (!match(lexer::TokenType::Using)) {
    return nullptr; // 不是类型别名声明，返回 nullptr
  }

  if (!check(lexer::TokenType::Identifier)) {
    error("Expected type alias name");
    return nullptr;
  }
  std::string name = currentToken->getValue();
  advance();

  expect(lexer::TokenType::Assign, "Expected '=' after type alias name");

  auto type = parseType();
  if (!type) {
    error("Expected type after '='");
    return nullptr;
  }

  // 检查是否有类型集合约束 (int | long | float | ...)
  std::vector<std::unique_ptr<ast::Type>> typeSet;
  typeSet.push_back(std::move(type));
  while (match(lexer::TokenType::Bar)) {
    auto nextType = parseType();
    if (!nextType) {
      error("Expected type after '|'");
      return nullptr;
    }
    typeSet.push_back(std::move(nextType));
  }

  bool isTypeSet = typeSet.size() > 1;

  expect(lexer::TokenType::Semicolon,
         "Expected ';' after type alias declaration");

  if (isTypeSet) {
    return std::make_unique<ast::TypeAliasDecl>(specifiers, name,
                                                std::move(typeSet), true);
  }
  return std::make_unique<ast::TypeAliasDecl>(specifiers, name,
                                              std::move(typeSet[0]), false);
}

// 解析语句
std::unique_ptr<ast::Statement> Parser::parseStatement() {
  // 解析属性列表
  std::vector<std::unique_ptr<ast::AttributeApplication>> attributes;
  while (check(lexer::TokenType::LBracket)) {
    // 检查是否是属性应用（后面跟着标识符，然后是 ] 或 (）
    ParserState state = saveState();
    advance(); // 消费 [
    if (check(lexer::TokenType::Identifier)) {
      std::string name = currentToken->getValue();
      advance();
      // 如果后面是 ] 或 (，则是属性应用
      if (check(lexer::TokenType::RBracket) ||
          check(lexer::TokenType::LParen)) {
        restoreState(state);
        auto attr = parseAttributeApplication();
        if (attr) {
          attributes.push_back(std::move(attr));
        }
        continue;
      }
    }
    // 不是属性应用，恢复状态，让表达式解析处理
    restoreState(state);
    break;
  }

  // 辅助函数：将属性附加到语句
  auto attachAttributes = [&attributes](std::unique_ptr<ast::Statement> stmt)
      -> std::unique_ptr<ast::Statement> {
    if (stmt && !attributes.empty()) {
      stmt->attributes = std::move(attributes);
    }
    return stmt;
  };

  if (check(lexer::TokenType::LBrace)) {
    return attachAttributes(parseCompoundStmt());
  } else if (match(lexer::TokenType::Semicolon)) {
    return nullptr;
  } else if (match(lexer::TokenType::If)) {
    return attachAttributes(parseIfStmt());
  } else if (match(lexer::TokenType::While)) {
    return attachAttributes(parseWhileStmt());
  } else if (match(lexer::TokenType::Do)) {
    return attachAttributes(parseDoWhileStmt());
  } else if (match(lexer::TokenType::Return)) {
    return attachAttributes(parseReturnStmt());
  } else if (match(lexer::TokenType::Yield)) {
    return attachAttributes(parseYieldStmt());
  } else if (match(lexer::TokenType::For)) {
    return attachAttributes(parseForStmt());
  } else if (match(lexer::TokenType::Foreach)) {
    return attachAttributes(parseForeachStmt());
  } else if (match(lexer::TokenType::Comptime)) {
    return attachAttributes(parseComptimeStmt());
  } else if (match(lexer::TokenType::Break)) {
    expect(lexer::TokenType::Semicolon, "Expected ';' after break");
    return attachAttributes(std::make_unique<ast::BreakStmt>());
  } else if (match(lexer::TokenType::Continue)) {
    expect(lexer::TokenType::Semicolon, "Expected ';' after continue");
    return attachAttributes(std::make_unique<ast::ContinueStmt>());
  } else if (match(lexer::TokenType::Goto)) {
    if (!check(lexer::TokenType::Identifier)) {
      error("Expected label name after goto");
      return nullptr;
    }
    std::string label = currentToken->getValue();
    advance();
    expect(lexer::TokenType::Semicolon, "Expected ';' after goto label");
    return attachAttributes(std::make_unique<ast::GotoStmt>(std::move(label)));
  } else if (match(lexer::TokenType::Try)) {
    return attachAttributes(parseTryStmt());
  } else if (match(lexer::TokenType::Throw)) {
    return attachAttributes(parseThrowStmt());
  } else if (match(lexer::TokenType::Defer)) {
    return attachAttributes(parseDeferStmt());
  } else if (match(lexer::TokenType::Match)) {
    auto matchStmt = parseMatchStmt();
    match(lexer::TokenType::Semicolon); // 消费可选的分号
    return attachAttributes(std::move(matchStmt));
  } else if (check(lexer::TokenType::Const)) {
    advance(); // 消费 Const

    std::string specifiers = "";
    if (check(lexer::TokenType::Public) || check(lexer::TokenType::Private) ||
        check(lexer::TokenType::Protected) ||
        check(lexer::TokenType::Internal)) {
      specifiers = currentToken->getValue();
      advance();
    }

    auto type = parseType();
    if (!type) {
      error("Expected type after const");
      return nullptr;
    }

    if (!check(lexer::TokenType::Identifier)) {
      error("Expected identifier in const declaration");
      return nullptr;
    }
    std::string name = currentToken->getValue();
    advance();

    std::unique_ptr<ast::Expression> initializer;
    if (match(lexer::TokenType::Assign)) {
      initializer = parseExpression();
    }

    expect(lexer::TokenType::Semicolon, "Expected ';' after const declaration");

    auto varDecl = std::make_unique<ast::VariableDecl>(
        specifiers, false, ast::VariableKind::Let, std::move(type), name,
        std::move(initializer), true);
    auto stmt = std::make_unique<ast::VariableStmt>(std::move(varDecl));
    if (!attributes.empty()) {
      stmt->attributes = std::move(attributes);
    }
    return stmt;
  } else if (check(lexer::TokenType::Identifier)) {
    // 检查是否是标签（后面跟着冒号）
    auto state = saveState();
    std::string label = currentToken->getValue();
    advance();
    if (match(lexer::TokenType::Colon)) {
      return attachAttributes(
          std::make_unique<ast::LabelStmt>(std::move(label)));
    }
    // 不是标签，回滚并继续解析
    restoreState(state);
  }

  if (check(lexer::TokenType::Var) || check(lexer::TokenType::Let) ||
      check(lexer::TokenType::Late) || isTypeStart() ||
      check(lexer::TokenType::Static)) {
    // 先尝试解析 tuple 解构声明
    ParserState tempState = saveState();
    std::string specifiers = "";
    // 先消费可能的 static 修饰符
    if (match(lexer::TokenType::Static)) {
      specifiers = "static";
    }
    bool isLate = match(lexer::TokenType::Late);

    ast::VariableKind kind = ast::VariableKind::Explicit;
    if (match(lexer::TokenType::Var)) {
      kind = ast::VariableKind::Var;
    } else if (match(lexer::TokenType::Let)) {
      kind = ast::VariableKind::Let;
    }

    // 检查是否是元组解构（接下来是 ( 且不是元组类型变量声明）
    if (check(lexer::TokenType::LParen) &&
        !isTupleTypeVariableDeclaration()) {
      // 尝试解析元组解构声明
      auto tupleDestructuringDecl =
          parseTupleDestructuringDecl(specifiers, isLate, kind);
      if (tupleDestructuringDecl) {
        auto stmt = std::make_unique<ast::TupleDestructuringStmt>(
            std::move(tupleDestructuringDecl));
        if (!attributes.empty()) {
          stmt->attributes = std::move(attributes);
        }
        return stmt;
      }
    }

    // 不是元组解构，恢复状态，尝试解析变量声明
    restoreState(tempState);
    auto varDecl = tryParseVariableDecl();
    if (varDecl) {
      auto stmt = std::make_unique<ast::VariableStmt>(std::move(varDecl));
      if (!attributes.empty()) {
        stmt->attributes = std::move(attributes);
      }
      return stmt;
    }
  }

  // 默认解析表达式语句
  return attachAttributes(parseExprStmt());
}

// 解析表达式语句
std::unique_ptr<ast::ExprStmt> Parser::parseExprStmt() {
  auto expr = parseExpression();
  expect(lexer::TokenType::Semicolon, "Expected ';' after expression");
  return std::make_unique<ast::ExprStmt>(std::move(expr));
}

// 解析返回语句
std::unique_ptr<ast::ReturnStmt> Parser::parseReturnStmt() {
  std::unique_ptr<ast::Expression> value;
  if (!check(lexer::TokenType::Semicolon)) {
    value = parseExpression();
  }
  expect(lexer::TokenType::Semicolon, "Expected ';' after return");
  return std::make_unique<ast::ReturnStmt>(std::move(value));
}

std::unique_ptr<ast::YieldStmt> Parser::parseYieldStmt() {
  std::unique_ptr<ast::Expression> value;
  if (!check(lexer::TokenType::Semicolon)) {
    value = parseExpression();
  }
  expect(lexer::TokenType::Semicolon, "Expected ';' after yield");
  return std::make_unique<ast::YieldStmt>(std::move(value));
}

// 解析复合语句
std::unique_ptr<ast::CompoundStmt> Parser::parseCompoundStmt() {
  expect(lexer::TokenType::LBrace, "Expected '{'");

  std::vector<std::unique_ptr<ast::Node>> statements;
  while (!check(lexer::TokenType::RBrace) &&
         !check(lexer::TokenType::EndOfFile)) {
    auto stmt = parseStatement();
    if (stmt) {
      statements.push_back(std::move(stmt));
    }
  }

  expect(lexer::TokenType::RBrace, "Expected '}'");
  return std::make_unique<ast::CompoundStmt>(std::move(statements));
}

// 解析条件语句
std::unique_ptr<ast::IfStmt> Parser::parseIfStmt() {
  expect(lexer::TokenType::LParen, "Expected '(' after if");
  auto condition = parseExpression();
  expect(lexer::TokenType::RParen, "Expected ')' after condition");

  auto thenBranch = parseStatement();

  std::unique_ptr<ast::Statement> elseBranch;
  if (match(lexer::TokenType::Else)) {
    elseBranch = parseStatement();
  }

  return std::make_unique<ast::IfStmt>(
      std::move(condition), std::move(thenBranch), std::move(elseBranch));
}

// 解析while语句
std::unique_ptr<ast::WhileStmt> Parser::parseWhileStmt() {
  expect(lexer::TokenType::LParen, "Expected '(' after while");
  auto condition = parseExpression();
  expect(lexer::TokenType::RParen, "Expected ')' after condition");

  auto body = parseStatement();

  return std::make_unique<ast::WhileStmt>(std::move(condition),
                                          std::move(body));
}

// 解析for语句
std::unique_ptr<ast::ForStmt> Parser::parseForStmt() {
  expect(lexer::TokenType::LParen, "Expected '(' after for");

  // 检测 foreach 语法: for (var/let x : collection) 或 for (Type x :
  // collection) 通过保存状态来判断：如果 init 后面紧跟 ':' 而非 ';'，则是
  // foreach
  ParserState foreachState = saveState();
  bool isForeach = false;

  // 尝试解析迭代变量
  std::unique_ptr<ast::Node> iterVar;
  if (check(lexer::TokenType::Var) || check(lexer::TokenType::Let)) {
    advance(); // 消费 var/let
    std::string varKind =
        (previousToken->getType() == lexer::TokenType::Var) ? "var" : "let";

    if (check(lexer::TokenType::Identifier)) {
      std::string varName = currentToken->getValue();
      advance(); // 消费变量名
      if (check(lexer::TokenType::Colon)) {
        // 确认是 foreach
        isForeach = true;
        advance(); // 消费 ':'
        auto collection = parseExpression();
        expect(lexer::TokenType::RParen,
               "Expected ')' after foreach collection");
        auto body = parseStatement();

        // 创建迭代变量声明（无类型推导，无初始化）
        auto iterVarDecl = std::make_unique<ast::VariableDecl>(
            varKind, false,
            varKind == "var" ? ast::VariableKind::Var : ast::VariableKind::Let,
            nullptr, varName, nullptr, false, false);
        return std::make_unique<ast::ForStmt>(std::move(iterVarDecl),
                                              std::move(collection),
                                              std::move(body), true);
      }
    }
    // 不是 foreach，回退
    restoreState(foreachState);
  }

  // 普通 for 语句
  auto init = parseForInit();

  std::unique_ptr<ast::Expression> condition;
  if (!check(lexer::TokenType::Semicolon)) {
    condition = parseExpression();
  }
  expect(lexer::TokenType::Semicolon, "Expected ';' after for condition");

  std::unique_ptr<ast::Expression> update;
  if (!check(lexer::TokenType::RParen)) {
    update = parseExpression();
  }
  expect(lexer::TokenType::RParen, "Expected ')' after for update");

  auto body = parseStatement();

  return std::make_unique<ast::ForStmt>(std::move(init), std::move(condition),
                                        std::move(update), std::move(body));
}

// 解析 foreach 迭代变量
std::unique_ptr<ast::VariableDecl> Parser::parseForeachVariableDecl() {
  if (!check(lexer::TokenType::Var) && !check(lexer::TokenType::Let)) {
    error("Expected 'var' or 'let' in foreach");
    return nullptr;
  }

  std::string varKind =
      (currentToken->getType() == lexer::TokenType::Var) ? "var" : "let";
  advance();

  if (!check(lexer::TokenType::Identifier)) {
    error("Expected identifier in foreach");
    return nullptr;
  }

  std::string varName = currentToken->getValue();
  advance();

  return std::make_unique<ast::VariableDecl>(
      varKind, false,
      varKind == "var" ? ast::VariableKind::Var : ast::VariableKind::Let,
      nullptr, varName, nullptr, false, false);
}

// 解析 foreach 语句: foreach (var/let name : collection) body
std::unique_ptr<ast::ForStmt> Parser::parseForeachStmt() {
  expect(lexer::TokenType::LParen, "Expected '(' after foreach");

  auto iterVarDecl = parseForeachVariableDecl();
  if (!iterVarDecl) {
    return nullptr;
  }

  std::unique_ptr<ast::VariableDecl> indexVarDecl;
  if (match(lexer::TokenType::Comma)) {
    indexVarDecl = std::move(iterVarDecl);
    iterVarDecl = parseForeachVariableDecl();
    if (!iterVarDecl) {
      return nullptr;
    }
  }

  expect(lexer::TokenType::Colon, "Expected ':' in foreach");

  auto collection = parseExpression();
  expect(lexer::TokenType::RParen, "Expected ')' after foreach collection");
  auto body = parseStatement();

  if (indexVarDecl) {
    return std::make_unique<ast::ForStmt>(
        std::move(indexVarDecl), std::move(iterVarDecl), std::move(collection),
        std::move(body), true);
  }

  return std::make_unique<ast::ForStmt>(
      std::move(iterVarDecl), std::move(collection), std::move(body), true);
}

// 解析表达式
std::unique_ptr<ast::Expression> Parser::parseExpression() {
  return parseAssignmentExpr();
}

// 解析赋值表达式
std::unique_ptr<ast::Expression> Parser::parseAssignmentExpr() {
  auto left = parseConditionalExpr();

  if (match(lexer::TokenType::Assign) || match(lexer::TokenType::AddAssign) ||
      match(lexer::TokenType::SubAssign) ||
      match(lexer::TokenType::MulAssign) ||
      match(lexer::TokenType::DivAssign) ||
      match(lexer::TokenType::ModAssign)) {
    auto opToken = previousToken->getType();
    auto right = parseAssignmentExpr();

    ast::BinaryExpr::Op op;
    switch (opToken) {
    case lexer::TokenType::Assign:
      op = ast::BinaryExpr::Op::Assign;
      break;
    case lexer::TokenType::AddAssign:
      op = ast::BinaryExpr::Op::AddAssign;
      break;
    case lexer::TokenType::SubAssign:
      op = ast::BinaryExpr::Op::SubAssign;
      break;
    case lexer::TokenType::MulAssign:
      op = ast::BinaryExpr::Op::MulAssign;
      break;
    case lexer::TokenType::DivAssign:
      op = ast::BinaryExpr::Op::DivAssign;
      break;
    case lexer::TokenType::ModAssign:
      op = ast::BinaryExpr::Op::ModAssign;
      break;
    default:
      error("Unknown assignment operator");
    }

    return std::make_unique<ast::BinaryExpr>(std::move(left), op,
                                             std::move(right));
  }

  return left;
}

// 解析条件表达式
std::unique_ptr<ast::Expression> Parser::parseConditionalExpr() {
  auto condition = parseLogicalOrExpr();

  if (match(lexer::TokenType::Question)) {
    auto thenExpr = parseExpression();
    expect(lexer::TokenType::Colon, "Expected ':' in conditional expression");
    auto elseExpr = parseConditionalExpr();

    return std::make_unique<ast::ConditionalExpr>(
        std::move(condition), std::move(thenExpr), std::move(elseExpr));
  }

  return condition;
}

// 解析逻辑或表达式
std::unique_ptr<ast::Expression> Parser::parseLogicalOrExpr() {
  auto left = parseLogicalAndExpr();

  while (matchExpressionOperator(lexer::TokenType::LogicOr)) {
    auto op = ast::BinaryExpr::Op::LogicOr;
    auto right = parseLogicalAndExpr();
    left = std::make_unique<ast::BinaryExpr>(std::move(left), op,
                                             std::move(right));
  }

  return left;
}

// 解析逻辑与表达式
std::unique_ptr<ast::Expression> Parser::parseLogicalAndExpr() {
  auto left = parseInclusiveOrExpr();

  while (matchExpressionOperator(lexer::TokenType::LogicAnd)) {
    auto op = ast::BinaryExpr::Op::LogicAnd;
    auto right = parseInclusiveOrExpr();
    left = std::make_unique<ast::BinaryExpr>(std::move(left), op,
                                             std::move(right));
  }

  return left;
}

// 解析包含或表达式
std::unique_ptr<ast::Expression> Parser::parseInclusiveOrExpr() {
  auto left = parseExclusiveOrExpr();

  while (matchExpressionOperator(lexer::TokenType::Or)) {
    auto op = ast::BinaryExpr::Op::Or;
    auto right = parseExclusiveOrExpr();
    left = std::make_unique<ast::BinaryExpr>(std::move(left), op,
                                             std::move(right));
  }

  return left;
}

// 解析排他或表达式
std::unique_ptr<ast::Expression> Parser::parseExclusiveOrExpr() {
  auto left = parseAndExpr();

  while (matchExpressionOperator(lexer::TokenType::Xor)) {
    auto op = ast::BinaryExpr::Op::Xor;
    auto right = parseAndExpr();
    left = std::make_unique<ast::BinaryExpr>(std::move(left), op,
                                             std::move(right));
  }

  return left;
}

// 解析与表达式
std::unique_ptr<ast::Expression> Parser::parseAndExpr() {
  auto left = parseEqualityExpr();

  while (matchExpressionOperator(lexer::TokenType::And)) {
    auto op = ast::BinaryExpr::Op::And;
    auto right = parseEqualityExpr();
    left = std::make_unique<ast::BinaryExpr>(std::move(left), op,
                                             std::move(right));
  }

  return left;
}

// 解析相等表达式
std::unique_ptr<ast::Expression> Parser::parseEqualityExpr() {
  auto left = parseIsExpr();

  while (true) {
    ast::BinaryExpr::Op op;
    if (matchExpressionOperator(lexer::TokenType::Eq)) {
      op = ast::BinaryExpr::Op::Eq;
    } else if (matchExpressionOperator(lexer::TokenType::Ne)) {
      op = ast::BinaryExpr::Op::Ne;
    } else {
      break;
    }

    auto right = parseIsExpr();
    left = std::make_unique<ast::BinaryExpr>(std::move(left), op,
                                             std::move(right));
  }

  return left;
}

// 解析 is 表达式
std::unique_ptr<ast::Expression> Parser::parseIsExpr() {
  auto left = parseRelationalExpr();

  if (match(lexer::TokenType::Is)) {
    ast::TypeIsExpr::Kind kind;
    if (match(lexer::TokenType::Struct)) {
      kind = ast::TypeIsExpr::Kind::Struct;
    } else if (match(lexer::TokenType::Class)) {
      kind = ast::TypeIsExpr::Kind::Class;
    } else if (match(lexer::TokenType::Enum)) {
      kind = ast::TypeIsExpr::Kind::Enum;
    } else if (match(lexer::TokenType::Interface)) {
      kind = ast::TypeIsExpr::Kind::Interface;
    } else if (check(lexer::TokenType::Int) ||
               check(lexer::TokenType::Long) ||
               check(lexer::TokenType::Float) ||
               check(lexer::TokenType::Double) ||
               check(lexer::TokenType::Bool) ||
               check(lexer::TokenType::Char)) {
      // primitive type keywords
      kind = ast::TypeIsExpr::Kind::Primitive;
      advance();
    } else if (check(lexer::TokenType::Identifier)) {
      std::string kindStr = currentToken->getValue();
      advance();
      if (kindStr == "integer") {
        kind = ast::TypeIsExpr::Kind::Integer;
      } else if (kindStr == "float") {
        kind = ast::TypeIsExpr::Kind::Float;
      } else if (kindStr == "string") {
        kind = ast::TypeIsExpr::Kind::String;
      } else if (kindStr == "pointer") {
        kind = ast::TypeIsExpr::Kind::Pointer;
      } else if (kindStr == "reference") {
        kind = ast::TypeIsExpr::Kind::Reference;
      } else if (kindStr == "slice") {
        kind = ast::TypeIsExpr::Kind::Slice;
      } else if (kindStr == "array") {
        kind = ast::TypeIsExpr::Kind::Array;
      } else if (kindStr == "tuple") {
        kind = ast::TypeIsExpr::Kind::Tuple;
      } else if (kindStr == "function") {
        kind = ast::TypeIsExpr::Kind::Function;
      } else if (kindStr == "nullable") {
        kind = ast::TypeIsExpr::Kind::Nullable;
      } else if (kindStr == "primitive") {
        kind = ast::TypeIsExpr::Kind::Primitive;
      } else {
        error("Unknown type kind: " + kindStr);
        return left;
      }
    } else {
      error("Expected type kind after 'is'");
      return left;
    }

    // Extract type from left expression (should be a type reference)
    std::unique_ptr<ast::Type> type;
    if (auto *ident = dynamic_cast<ast::Identifier *>(left.get())) {
      type = std::make_unique<ast::NamedType>(ident->name);
    } else if (auto *namedType = dynamic_cast<ast::NamedType *>(left.get())) {
      type = std::make_unique<ast::NamedType>(namedType->name);
    } else {
      type = std::make_unique<ast::NamedType>("unknown");
    }

    return std::make_unique<ast::TypeIsExpr>(std::move(type), kind);
  }

  return left;
}

// 解析关系表达式（与 as 同级，均左结合：x as int < 10 => (x as int) < 10）
std::unique_ptr<ast::Expression> Parser::parseRelationalExpr() {
  auto left = parseShiftExpr();

  while (true) {
    if (match(lexer::TokenType::As)) {
      auto target = parseType();
      if (!target) {
        error("Expected type after 'as'");
        return left;
      }
      left = std::make_unique<ast::CastExpr>(std::move(left),
                                             std::move(target));
      continue;
    }

    ast::BinaryExpr::Op op;
    if (matchExpressionOperator(lexer::TokenType::Lt)) {
      op = ast::BinaryExpr::Op::Lt;
    } else if (matchExpressionOperator(lexer::TokenType::Le)) {
      op = ast::BinaryExpr::Op::Le;
    } else if (matchExpressionOperator(lexer::TokenType::Gt)) {
      op = ast::BinaryExpr::Op::Gt;
    } else if (matchExpressionOperator(lexer::TokenType::Ge)) {
      op = ast::BinaryExpr::Op::Ge;
    } else {
      break;
    }

    auto right = parseShiftExpr();
    left = std::make_unique<ast::BinaryExpr>(std::move(left), op,
                                             std::move(right));
  }

  return left;
}

// 解析移位表达式
std::unique_ptr<ast::Expression> Parser::parseShiftExpr() {
  auto left = parseAdditiveExpr();

  while (true) {
    ast::BinaryExpr::Op op;
    if (matchExpressionOperator(lexer::TokenType::Shl)) {
      op = ast::BinaryExpr::Op::Shl;
    } else if (matchExpressionOperator(lexer::TokenType::Shr)) {
      op = ast::BinaryExpr::Op::Shr;
    } else {
      break;
    }

    auto right = parseAdditiveExpr();
    left = std::make_unique<ast::BinaryExpr>(std::move(left), op,
                                             std::move(right));
  }

  return left;
}

// 解析加法表达式
std::unique_ptr<ast::Expression> Parser::parseAdditiveExpr() {
  auto left = parseMultiplicativeExpr();

  while (true) {
    ast::BinaryExpr::Op op;
    if (matchExpressionOperator(lexer::TokenType::Plus)) {
      op = ast::BinaryExpr::Op::Add;
    } else if (matchExpressionOperator(lexer::TokenType::Minus)) {
      op = ast::BinaryExpr::Op::Sub;
    } else {
      break;
    }

    auto right = parseMultiplicativeExpr();
    left = std::make_unique<ast::BinaryExpr>(std::move(left), op,
                                             std::move(right));
  }

  return left;
}

// 解析乘法表达式
std::unique_ptr<ast::Expression> Parser::parseMultiplicativeExpr() {
  auto left = parseUnaryExpr();

  while (true) {
    ast::BinaryExpr::Op op;
    if (matchExpressionOperator(lexer::TokenType::Multiply)) {
      op = ast::BinaryExpr::Op::Mul;
    } else if (matchExpressionOperator(lexer::TokenType::Divide)) {
      op = ast::BinaryExpr::Op::Div;
    } else if (matchExpressionOperator(lexer::TokenType::Modulus)) {
      op = ast::BinaryExpr::Op::Mod;
    } else {
      break;
    }

    auto right = parseUnaryExpr();
    left = std::make_unique<ast::BinaryExpr>(std::move(left), op,
                                             std::move(right));
  }

  return left;
}

// 解析一元表达式
std::unique_ptr<ast::Expression> Parser::parseUnaryExpr() {
  if (match(lexer::TokenType::Plus)) {
    auto expr = parseUnaryExpr();
    return std::make_unique<ast::UnaryExpr>(ast::UnaryExpr::Op::Plus,
                                            std::move(expr));
  } else if (match(lexer::TokenType::Minus)) {
    auto expr = parseUnaryExpr();
    return std::make_unique<ast::UnaryExpr>(ast::UnaryExpr::Op::Minus,
                                            std::move(expr));
  } else if (match(lexer::TokenType::Not)) {
    auto expr = parseUnaryExpr();
    return std::make_unique<ast::UnaryExpr>(ast::UnaryExpr::Op::Not,
                                            std::move(expr));
  } else if (match(lexer::TokenType::BitNot)) {
    auto expr = parseUnaryExpr();
    return std::make_unique<ast::UnaryExpr>(ast::UnaryExpr::Op::BitNot,
                                            std::move(expr));
  } else if (match(lexer::TokenType::AddressOf)) {
    auto expr = parseUnaryExpr();
    return std::make_unique<ast::UnaryExpr>(ast::UnaryExpr::Op::AddressOf,
                                            std::move(expr));
  } else if (match(lexer::TokenType::And)) {
    auto expr = parseUnaryExpr();
    return std::make_unique<ast::UnaryExpr>(ast::UnaryExpr::Op::Ref,
                                            std::move(expr));
  } else if (match(lexer::TokenType::Await)) {
    auto expr = parseUnaryExpr();
    return std::make_unique<ast::UnaryExpr>(ast::UnaryExpr::Op::Await,
                                            std::move(expr));
  } else if (match(lexer::TokenType::Increment)) {
    auto expr = parseUnaryExpr();
    return std::make_unique<ast::UnaryExpr>(ast::UnaryExpr::Op::PreIncrement,
                                            std::move(expr));
  } else if (match(lexer::TokenType::Decrement)) {
    auto expr = parseUnaryExpr();
    return std::make_unique<ast::UnaryExpr>(ast::UnaryExpr::Op::PreDecrement,
                                            std::move(expr));
  } else if (match(lexer::TokenType::At)) {
    // 解析反射表达式: @Type 或 @typeof(expr)
    if (check(lexer::TokenType::Typeof)) {
      // @typeof(expr) 形式
      advance(); // 消费 'typeof'
      expect(lexer::TokenType::LParen, "Expected '(' after 'typeof'");
      auto expr = parseExpression();
      if (!expr) {
        error("Expected expression in typeof expression");
        return nullptr;
      }
      expect(lexer::TokenType::RParen,
             "Expected ')' after expression in typeof expression");
      return parsePostfixExpr(
          std::make_unique<ast::ReflectionExpr>(std::move(expr)));
    } else {
      // @Type 形式
      auto type = parseType();
      if (!type) {
        error("Expected type after '@'");
        return nullptr;
      }
      // parseBasicType 会把 `Point.size` 整体吞成 NamedType，这里拆回
      // ReflectionExpr(Point) + MemberExpr(.size)，与 `@int.size` 形态一致。
      if (auto *named = dynamic_cast<ast::NamedType *>(type.get())) {
        const std::string full = named->name;
        size_t dot = full.find('.');
        if (dot != std::string::npos) {
          std::unique_ptr<ast::Expression> result =
              std::make_unique<ast::ReflectionExpr>(
                  std::make_unique<ast::NamedType>(full.substr(0, dot)));
          size_t pos = dot + 1;
          while (pos <= full.size()) {
            size_t next = full.find('.', pos);
            std::string member = full.substr(
                pos, next == std::string::npos ? std::string::npos : next - pos);
            result = std::make_unique<ast::MemberExpr>(
                std::move(result), member);
            if (next == std::string::npos) {
              break;
            }
            pos = next + 1;
          }
          return parsePostfixExpr(std::move(result));
        }
      }
      return parsePostfixExpr(
          std::make_unique<ast::ReflectionExpr>(std::move(type)));
    }
  } else if (match(lexer::TokenType::Sizeof)) {
    expect(lexer::TokenType::LParen, "Expected '(' after 'sizeof'");
    auto type = parseType();
    if (!type) {
      error("Expected type in sizeof expression");
      return nullptr;
    }
    expect(lexer::TokenType::RParen,
           "Expected ')' after type in sizeof expression");
    return std::make_unique<ast::SizeofExpr>(std::move(type));
  } else if (match(lexer::TokenType::Typeof)) {
    expect(lexer::TokenType::LParen, "Expected '(' after 'typeof'");
    // typeof(int) 这类类型目标与 typeof(expr) 区分：仅在内置类型关键字时尝试类型解析。
    if (isTypeKeyword()) {
      ParserState typeState = saveState();
      auto targetType = parseType();
      if (targetType && match(lexer::TokenType::RParen)) {
        return std::make_unique<ast::TypeofExpr>(std::move(targetType));
      }
      restoreState(typeState);
    }
    auto expr = parseExpression();
    if (!expr) {
      error("Expected expression in typeof expression");
      return nullptr;
    }
    expect(lexer::TokenType::RParen,
           "Expected ')' after expression in typeof expression");
    return std::make_unique<ast::TypeofExpr>(std::move(expr));
  }

  return parsePrimaryExpr();
}

// 解析主表达式
std::unique_ptr<ast::Expression> Parser::parsePrimaryExpr() {
  std::unique_ptr<ast::Expression> expr;

  if (match(lexer::TokenType::Self)) {
    expr = std::make_unique<ast::Identifier>("self");
  } else if (match(lexer::TokenType::Base)) {
    expr = std::make_unique<ast::BaseExpr>();
  } else if (match(lexer::TokenType::BuiltinVar)) {
    std::string name = previousToken->getValue();
    expr = std::make_unique<ast::BuiltinVarExpr>(name);
  } else if (check(lexer::TokenType::LBrace)) {
    expr = parseStructInit();
  } else if (check(lexer::TokenType::Identifier) || isTypeKeyword()) {
    ParserState state = saveState();
    auto type = parseType();
    if (type && check(lexer::TokenType::LBrace)) {
      expr = parseStructInit(std::move(type));
    } else {
      restoreState(state);
      if (match(lexer::TokenType::Identifier)) {
        std::string name = previousToken->getValue();

        // 检查是否是Lambda短语法：identifier => ...
        if (check(lexer::TokenType::FatArrow)) {
          // Lambda短语法：暂时使用空的捕获列表
          std::vector<ast::Capture> captures;

          // 创建参数
          std::vector<std::unique_ptr<ast::Parameter>> params;
          params.push_back(std::make_unique<ast::Parameter>(name, nullptr));

          advance(); // 消费 FatArrow

          // 解析表达式体
          auto bodyExpr = parseExpression();
          auto body = std::make_unique<ast::ExprStmt>(std::move(bodyExpr));

          return std::make_unique<ast::LambdaExpr>(
              std::move(params), std::move(body), std::move(captures));
        }

        // 普通标识符
        expr = std::make_unique<ast::Identifier>(name);
      } else {
        error("Expected expression");
        return nullptr;
      }
    }
  } else if (match(lexer::TokenType::IntegerLiteral)) {
    std::string value = previousToken->getValue();
    expr = std::make_unique<ast::Literal>(ast::Literal::Type::Integer, value);
  } else if (match(lexer::TokenType::FloatingLiteral)) {
    std::string value = previousToken->getValue();
    expr = std::make_unique<ast::Literal>(ast::Literal::Type::Floating, value);
  } else if (match(lexer::TokenType::StringLiteral)) {
    std::string value = previousToken->getValue();
    expr = std::make_unique<ast::Literal>(ast::Literal::Type::String, value);
  } else if (match(lexer::TokenType::InterpolatedString)) {
    expr = parseInterpolatedString(previousToken->getValue());
    if (!expr) {
      return nullptr;
    }
  } else if (match(lexer::TokenType::True)) {
    expr = std::make_unique<ast::Literal>(ast::Literal::Type::Boolean, "true");
  } else if (match(lexer::TokenType::False)) {
    expr = std::make_unique<ast::Literal>(ast::Literal::Type::Boolean, "false");
  } else if (match(lexer::TokenType::CharacterLiteral)) {
    std::string value = previousToken->getValue();
    expr = std::make_unique<ast::Literal>(ast::Literal::Type::Character, value);
  } else if (match(lexer::TokenType::Null)) {
    expr = std::make_unique<ast::Literal>(ast::Literal::Type::Null, "null");
  } else if (match(lexer::TokenType::LParen)) {
    expr = parseTupleOrGrouping();
  } else if (match(lexer::TokenType::LBracket)) {
    // 先判断是数组初始化还是 lambda
    bool isEmptyRBracket = check(lexer::TokenType::RBracket);
    bool shouldParseLambda = false;

    // `[expr; N]` 重复数组初始化：只要方括号顶层出现 `;`，无论 expr 以
    // 标识符、lambda 还是复杂二元表达式开头，都按数组初始化解析，避免
    // 被误判成 lambda 捕获列表（例如 `[c; 3]` / `[x + 1; 3]`）。
    bool looksLikeRepeatArrayInit = false;
    {
      ParserState scanState = saveState();
      int parenDepth = 0;
      int bracketDepth = 0;
      int braceDepth = 0;
      while (!check(lexer::TokenType::EndOfFile)) {
        auto tokenType = currentToken->getType();
        if (parenDepth == 0 && bracketDepth == 0 && braceDepth == 0 &&
            tokenType == lexer::TokenType::Semicolon) {
          looksLikeRepeatArrayInit = true;
          break;
        }
        if (parenDepth == 0 && bracketDepth == 0 && braceDepth == 0 &&
            tokenType == lexer::TokenType::RBracket) {
          break;
        }
        if (tokenType == lexer::TokenType::LParen) {
          ++parenDepth;
        } else if (tokenType == lexer::TokenType::RParen &&
                   parenDepth > 0) {
          --parenDepth;
        } else if (tokenType == lexer::TokenType::LBracket) {
          ++bracketDepth;
        } else if (tokenType == lexer::TokenType::RBracket &&
                   bracketDepth > 0) {
          --bracketDepth;
        } else if (tokenType == lexer::TokenType::LBrace) {
          ++braceDepth;
        } else if (tokenType == lexer::TokenType::RBrace &&
                   braceDepth > 0) {
          --braceDepth;
        }
        advance();
      }
      restoreState(scanState);
    }

    if (isEmptyRBracket) {
      // 如果是空的 []，需要 lookahead 看看 ] 后面是什么
      ParserState state = saveState();
      advance(); // 消费 ]

      // 如果后面是 LParen ( 或者 FatArrow =>，那么是 Lambda
      if (check(lexer::TokenType::LParen) ||
          check(lexer::TokenType::FatArrow)) {
        shouldParseLambda = true;
      }

      restoreState(state); // 回退
    }

    bool identifierCallArray = false;
    if (check(lexer::TokenType::Identifier)) {
      ParserState state = saveState();
      advance();
      identifierCallArray = check(lexer::TokenType::LParen) ||
                            check(lexer::TokenType::Dot) ||
                            check(lexer::TokenType::Arrow);
      restoreState(state);
    }

    if (looksLikeRepeatArrayInit) {
      expr = parseArrayInit();
    } else if (!shouldParseLambda &&
               (identifierCallArray || check(lexer::TokenType::LBracket) ||
         check(lexer::TokenType::IntegerLiteral) ||
         check(lexer::TokenType::FloatingLiteral) ||
         check(lexer::TokenType::StringLiteral) ||
         check(lexer::TokenType::BooleanLiteral) ||
         check(lexer::TokenType::CharacterLiteral) ||
         check(lexer::TokenType::Null))) {
      expr = parseArrayInit();
    } else {
      expr = parseLambdaOrArrayInit();
    }
  } else if (check(lexer::TokenType::LBrace)) {
    expr = parseStructInit();
  } else if (match(lexer::TokenType::Match)) {
    expr = parseMatchExpr();
    if (!expr) {
      return nullptr;
    }
  } else if (match(lexer::TokenType::New)) {
    expr = parseNewExpr();
  } else if (match(lexer::TokenType::Delete)) {
    expr = parseDeleteExpr();
  } else {
    error("Expected expression");
    return nullptr;
  }

  return parsePostfixExpr(std::move(expr));
}

// 解析插值字符串字面量 $"..."
std::unique_ptr<ast::Expression>
Parser::parseInterpolatedString(const std::string &raw) {
  if (raw.size() < 3 || raw[0] != '$' || raw[1] != '"' || raw.back() != '"') {
    error("Invalid interpolated string literal");
    return nullptr;
  }
  std::string interior = raw.substr(2, raw.size() - 3);
  std::vector<std::unique_ptr<ast::Expression>> args;
  std::string chunk;

  auto flushChunk = [&]() {
    if (!chunk.empty()) {
      auto lit = std::make_unique<ast::Literal>(
          ast::Literal::Type::String, "\"" + chunk + "\"");
      lit->interpolationChunk = true;
      args.push_back(std::move(lit));
      chunk.clear();
    }
  };

  size_t i = 0;
  while (i < interior.size()) {
    char c = interior[i];
    if (c == '\\') {
      chunk += c;
      ++i;
      if (i < interior.size()) {
        chunk += interior[i];
        ++i;
      }
      continue;
    }
    if (c == '{' && i + 1 < interior.size() && interior[i + 1] == '{') {
      chunk += '{';
      i += 2;
      continue;
    }
    if (c == '}' && i + 1 < interior.size() && interior[i + 1] == '}') {
      chunk += '}';
      i += 2;
      continue;
    }
    if (c == '{') {
      size_t start = i + 1;
      size_t j = start;
      int depth = 1;
      while (j < interior.size() && depth > 0) {
        char h = interior[j];
        if (h == '"' || h == '\'') {
          char quote = h;
          ++j;
          while (j < interior.size()) {
            if (interior[j] == '\\') {
              j += 2;
              continue;
            }
            if (interior[j] == quote) {
              ++j;
              break;
            }
            ++j;
          }
          continue;
        }
        if (h == '{') {
          ++depth;
        } else if (h == '}') {
          --depth;
          if (depth == 0) {
            break;
          }
        }
        ++j;
      }
      if (depth != 0) {
        error("Unterminated interpolation hole");
        return nullptr;
      }
      std::string exprSrc = interior.substr(start, j - start);
      size_t first = exprSrc.find_first_not_of(" \t\r\n");
      size_t last = exprSrc.find_last_not_of(" \t\r\n");
      if (first == std::string::npos) {
        error("Empty interpolation hole");
        return nullptr;
      }
      exprSrc = exprSrc.substr(first, last - first + 1);
      flushChunk();
      Parser subParser(exprSrc);
      auto expr = subParser.parseExpression();
      if (!expr) {
        error("Invalid expression in interpolation hole: " + exprSrc);
        return nullptr;
      }
      args.push_back(std::move(expr));
      i = j + 1;
      continue;
    }
    chunk += c;
    ++i;
  }
  flushChunk();

  if (args.empty()) {
    return std::make_unique<ast::Literal>(ast::Literal::Type::String, "\"\"");
  }
  if (args.size() == 1) {
    if (auto *lit = dynamic_cast<ast::Literal *>(args[0].get());
        lit && lit->type == ast::Literal::Type::String) {
      return std::move(args[0]);
    }
  }
  return std::make_unique<ast::CallExpr>(
      std::make_unique<ast::Identifier>("__c_hat_interp"), std::move(args));
}

// 解析后缀表达式
std::unique_ptr<ast::Expression>
Parser::parsePostfixExpr(std::unique_ptr<ast::Expression> expr) {
  while (true) {
    if (match(lexer::TokenType::LParen)) {
      expr = parseCallExpr(std::move(expr));
    } else if (check(lexer::TokenType::Lt)) {
      // 可能是泛型参数 <Type1, Type2, ...>，也可能是比较运算符
      // 保存状态以便回溯
      ParserState templateState = saveState();
      advance(); // 消费 '<'

      // 尝试解析泛型参数
      std::vector<std::unique_ptr<ast::Node>> templateArgs;
      bool validTemplate = true;
      if (!check(lexer::TokenType::Gt)) {
        do {
          auto argType = parseType();
          if (argType) {
            templateArgs.push_back(std::move(argType));
          } else {
            validTemplate = false;
            break;
          }
        } while (match(lexer::TokenType::Comma));
      }

      if (validTemplate && consumeClosingAngle()) {
        // 将泛型参数附加到标识符，然后继续解析可能的函数调用
        if (auto *ident = dynamic_cast<ast::Identifier *>(expr.get())) {
          expr = std::make_unique<ast::Identifier>(ident->name,
                                                   std::move(templateArgs));
        }
      } else {
        // 不是有效的泛型参数列表，恢复状态
        // '<' 实际上是比较运算符，跳出循环让上层处理
        restoreState(templateState);
        break;
      }
    } else if (match(lexer::TokenType::LBracket)) {
      expr = parseSubscriptExpr(std::move(expr));
    } else if (match(lexer::TokenType::Dot)) {
      // 检查是否是 .[ 语法（编译期字段访问）
      if (match(lexer::TokenType::LBracket)) {
        auto field = parseExpression();
        expect(lexer::TokenType::RBracket, "Expected ']' after field access");
        expr = std::make_unique<ast::MetaFieldAccessExpr>(std::move(expr),
                                                          std::move(field));
      } else {
        expr = parseMemberExpr(std::move(expr));
      }
    } else if (match(lexer::TokenType::Arrow)) {
      expr = parsePointerMemberExpr(std::move(expr));
    } else if (match(lexer::TokenType::AddressOf)) {
      expr = std::make_unique<ast::UnaryExpr>(ast::UnaryExpr::Op::Dereference,
                                              std::move(expr));
    } else if (match(lexer::TokenType::Tilde)) {
      expr = std::make_unique<ast::UnaryExpr>(ast::UnaryExpr::Op::Move,
                                              std::move(expr));
    } else if (match(lexer::TokenType::Question)) {
      expr = std::make_unique<ast::UnaryExpr>(
          ast::UnaryExpr::Op::NullablePropagation, std::move(expr));
    } else if (match(lexer::TokenType::Increment)) {
      expr = std::make_unique<ast::UnaryExpr>(ast::UnaryExpr::Op::PostIncrement,
                                              std::move(expr));
    } else if (match(lexer::TokenType::Decrement)) {
      expr = std::make_unique<ast::UnaryExpr>(ast::UnaryExpr::Op::PostDecrement,
                                              std::move(expr));
    } else if (match(lexer::TokenType::Not)) {
      expr = std::make_unique<ast::UnaryExpr>(ast::UnaryExpr::Op::ForceUnwrap,
                                              std::move(expr));
    } else if (match(lexer::TokenType::Range)) {
      expr = parseRangeExpr(std::move(expr), ast::BinaryExpr::Op::Range);
    } else if (match(lexer::TokenType::RangeInclusive)) {
      expr = parseRangeExpr(std::move(expr),
                            ast::BinaryExpr::Op::RangeInclusive);
    } else if (match(lexer::TokenType::DoubleColon)) {
      expr = parseNamespaceAccessExpr(std::move(expr));
    } else if (match(lexer::TokenType::Ellipsis)) {
      expr = std::make_unique<ast::ExpansionExpr>(std::move(expr));
    } else {
      break;
    }
  }
  return expr;
}

// 解析函数调用
std::unique_ptr<ast::Expression>
Parser::parseCallExpr(std::unique_ptr<ast::Expression> callee) {
  std::vector<std::unique_ptr<ast::Expression>> args;

  if (!check(lexer::TokenType::RParen)) {
    do {
      args.push_back(parseExpression());
    } while (match(lexer::TokenType::Comma));
  }

  expect(lexer::TokenType::RParen, "Expected ')' after arguments");
  return std::make_unique<ast::CallExpr>(std::move(callee), std::move(args));
}

// 解析数组访问
std::unique_ptr<ast::Expression>
Parser::parseSubscriptExpr(std::unique_ptr<ast::Expression> object) {
  auto index = parseExpression();
  expect(lexer::TokenType::RBracket, "Expected ']' after index");
  return std::make_unique<ast::SubscriptExpr>(std::move(object),
                                              std::move(index));
}

// 解析成员访问
std::unique_ptr<ast::Expression>
Parser::parseMemberExpr(std::unique_ptr<ast::Expression> object) {
  if (!check(lexer::TokenType::Identifier)) {
    error("Expected identifier after '.'");
    return nullptr;
  }
  std::string member = currentToken->getValue();
  advance();
  return std::make_unique<ast::MemberExpr>(std::move(object), member, false);
}

// 解析指针成员访问
std::unique_ptr<ast::Expression>
Parser::parsePointerMemberExpr(std::unique_ptr<ast::Expression> object) {
  if (!check(lexer::TokenType::Identifier)) {
    error("Expected identifier after '->'");
    return nullptr;
  }
  std::string member = currentToken->getValue();
  advance();
  return std::make_unique<ast::MemberExpr>(std::move(object), member, true);
}

// 解析命名空间访问
std::unique_ptr<ast::Expression>
Parser::parseNamespaceAccessExpr(std::unique_ptr<ast::Expression> object) {
  if (!check(lexer::TokenType::Identifier)) {
    error("Expected identifier after '::'");
    return nullptr;
  }
  std::string member = currentToken->getValue();
  advance();
  return std::make_unique<ast::MemberExpr>(std::move(object), member, false);
}

// 解析范围表达式
std::unique_ptr<ast::Expression>
Parser::parseRangeExpr(std::unique_ptr<ast::Expression> start,
                       ast::BinaryExpr::Op op) {
  auto end = parsePrimaryExpr();
  return std::make_unique<ast::BinaryExpr>(std::move(start), op,
                                           std::move(end));
}

// 解析数组初始化
std::unique_ptr<ast::Expression> Parser::parseArrayInit() {
  std::vector<std::unique_ptr<ast::Expression>> elements;

  if (!check(lexer::TokenType::RBracket)) {
    auto first = parseExpression();
    if (match(lexer::TokenType::Semicolon)) {
      auto count = parseExpression();
      expect(lexer::TokenType::RBracket,
             "Expected ']' after repeated array initializer");
      return std::make_unique<ast::ArrayInitExpr>(std::move(first),
                                                  std::move(count));
    }
    elements.push_back(std::move(first));
    while (match(lexer::TokenType::Comma)) {
      elements.push_back(parseExpression());
    }
  }

  expect(lexer::TokenType::RBracket, "Expected ']' after array elements");
  return std::make_unique<ast::ArrayInitExpr>(std::move(elements));
}

std::unique_ptr<ast::Expression> Parser::parseLambdaOrArrayInit() {
  std::vector<ast::Capture> captures;
  auto isShortLambdaParam = [&]() -> bool {
    if (!check(lexer::TokenType::Identifier)) {
      return false;
    }
    ParserState state = saveState();
    advance();
    bool result = check(lexer::TokenType::FatArrow);
    restoreState(state);
    return result;
  };

  if (check(lexer::TokenType::RBracket)) {
    advance();
    if (check(lexer::TokenType::LParen) ||
        check(lexer::TokenType::FatArrow) || isShortLambdaParam()) {
      return parseLambdaExpr();
    } else {
      return std::make_unique<ast::ArrayInitExpr>(
          std::vector<std::unique_ptr<ast::Expression>>());
    }
  }

  captures = parseLambdaCaptures();
  expect(lexer::TokenType::RBracket, "Expected ']' after lambda captures");

  if (check(lexer::TokenType::LParen) ||
      check(lexer::TokenType::FatArrow) || isShortLambdaParam()) {
    return parseLambdaExprWithCaptures(std::move(captures));
  }

  return parseArrayInit();
}

std::unique_ptr<ast::Expression>
Parser::parseLambdaExprWithCaptures(std::vector<ast::Capture> captures) {
  std::vector<std::unique_ptr<ast::Parameter>> params;

  if (match(lexer::TokenType::LParen)) {
    params = parseLambdaParams();
    expect(lexer::TokenType::RParen, "Expected ')' after lambda parameters");
  } else if (check(lexer::TokenType::Identifier)) {
    // 支持 `[captures] x => expr` 单参数短语法。
    ParserState state = saveState();
    std::string paramName = currentToken->getValue();
    advance();
    if (check(lexer::TokenType::FatArrow)) {
      params.push_back(std::make_unique<ast::Parameter>(paramName, nullptr));
    } else {
      restoreState(state);
    }
  }

  std::unique_ptr<ast::Statement> body;

  if (match(lexer::TokenType::FatArrow)) {
    auto expr = parseExpression();
    body = std::make_unique<ast::ExprStmt>(std::move(expr));
  } else if (check(lexer::TokenType::LBrace)) {
    body = parseCompoundStmt();
  } else {
    error("Expected '=>' or '{' after lambda parameters");
    return nullptr;
  }

  return std::make_unique<ast::LambdaExpr>(std::move(params), std::move(body),
                                           std::move(captures));
}

// 解析元组表达式或分组表达式
std::unique_ptr<ast::Expression> Parser::parseTupleOrGrouping() {
  // 折叠运算符：与普通二元表达式保持一致（不含赋值与范围运算符）。
  auto consumeFoldOperator = [&]() -> std::string {
    if (match(lexer::TokenType::Plus)) return "+";
    if (match(lexer::TokenType::Minus)) return "-";
    if (match(lexer::TokenType::Multiply)) return "*";
    if (match(lexer::TokenType::Divide)) return "/";
    if (match(lexer::TokenType::Modulus)) return "%";
    if (match(lexer::TokenType::And)) return "&";
    if (match(lexer::TokenType::Or)) return "|";
    if (match(lexer::TokenType::Xor)) return "^";
    if (match(lexer::TokenType::Shl)) return "<<";
    if (match(lexer::TokenType::Shr)) return ">>";
    if (match(lexer::TokenType::Lt)) return "<";
    if (match(lexer::TokenType::Le)) return "<=";
    if (match(lexer::TokenType::Gt)) return ">";
    if (match(lexer::TokenType::Ge)) return ">=";
    if (match(lexer::TokenType::Eq)) return "==";
    if (match(lexer::TokenType::Ne)) return "!=";
    if (match(lexer::TokenType::LogicAnd)) return "&&";
    if (match(lexer::TokenType::LogicOr)) return "||";
    return "";
  };

  // 检测右折叠表达式: (pack op ...)
  if (check(lexer::TokenType::Identifier)) {
    ParserState rightState = saveState();
    std::string packName = currentToken->getValue();
    advance();
    std::string rightOp = consumeFoldOperator();
    if (!rightOp.empty() && match(lexer::TokenType::Ellipsis) &&
        check(lexer::TokenType::RParen)) {
      advance(); // ')'
      return std::make_unique<ast::FoldExpr>(
          ast::FoldExpr::FoldType::Right,
          std::make_unique<ast::Identifier>(packName), rightOp);
    }
    restoreState(rightState);
  }

  // 检测折叠表达式: (... op pack)
  if (check(lexer::TokenType::Ellipsis)) {
    ParserState foldState = saveState();
    advance();
    std::string opStr = consumeFoldOperator();
    if (opStr.empty()) {
      restoreState(foldState);
    } else if (!check(lexer::TokenType::RParen)) {
      auto packExpr = parseExpression();
      expect(lexer::TokenType::RParen,
             "Expected ')' after fold expression");
      return std::make_unique<ast::FoldExpr>(
          ast::FoldExpr::FoldType::Left, std::move(packExpr), opStr);
    } else {
      restoreState(foldState);
    }
  }

  // 检测二折叠表达式: (init op ... op pack)
  // 先暂停在“运算符后紧跟 ...”处，解析出左侧 init；若不是二折叠则回退按元组/分组解析。
  {
    ParserState initState = saveState();
    bool previousStop = stopBeforeFoldEllipsis_;
    stopBeforeFoldEllipsis_ = true;
    std::unique_ptr<ast::Expression> initExpr;
    bool parsedInit = false;
    try {
      initExpr = parseExpression();
      parsedInit = initExpr != nullptr;
    } catch (...) {
      parsedInit = false;
    }
    stopBeforeFoldEllipsis_ = previousStop;
    if (parsedInit) {
      ParserState afterInit = saveState();
      std::string leftOp = consumeFoldOperator();
      if (!leftOp.empty() && match(lexer::TokenType::Ellipsis)) {
        std::string rightOp = consumeFoldOperator();
        if (rightOp.empty() || rightOp != leftOp) {
          error("Expected matching fold operator after '...'");
          return nullptr;
        }
        auto packExpr = parseExpression();
        expect(lexer::TokenType::RParen,
               "Expected ')' after binary fold expression");
        return std::make_unique<ast::FoldExpr>(
            ast::FoldExpr::FoldType::Binary, std::move(packExpr), leftOp,
            std::move(initExpr));
      }
      restoreState(afterInit);
    }
    restoreState(initState);
  }

  std::vector<std::unique_ptr<ast::Expression>> elements;

  if (!check(lexer::TokenType::RParen)) {
    do {
      elements.push_back(parseExpression());
    } while (match(lexer::TokenType::Comma));
  }

  expect(lexer::TokenType::RParen, "Expected ')' after tuple elements");

  // 支持无捕获的多参数 lambda：(a, b) => expr / (a, b) => { ... }
  // 仅在括号内全部是简单标识符且紧跟 => 时才归约为 lambda，避免影响元组/分组。
  if (check(lexer::TokenType::FatArrow) && elements.size() >= 1) {
    bool allIdentifiers = true;
    for (const auto &element : elements) {
      if (!dynamic_cast<ast::Identifier *>(element.get())) {
        allIdentifiers = false;
        break;
      }
    }
    if (allIdentifiers) {
      advance(); // 消费 =>
      std::vector<std::unique_ptr<ast::Parameter>> params;
      for (auto &element : elements) {
        auto *id = static_cast<ast::Identifier *>(element.get());
        params.push_back(std::make_unique<ast::Parameter>(id->name, nullptr));
      }
      std::unique_ptr<ast::Statement> body;
      if (check(lexer::TokenType::LBrace)) {
        body = parseCompoundStmt();
      } else {
        auto bodyExpr = parseExpression();
        if (!bodyExpr) {
          return nullptr;
        }
        body = std::make_unique<ast::ExprStmt>(std::move(bodyExpr));
      }
      return std::make_unique<ast::LambdaExpr>(std::move(params),
                                               std::move(body));
    }
  }

  if (elements.size() == 0) {
    error("Empty tuple is not allowed");
    return nullptr;
  }

  if (elements.size() == 1) {
    return std::move(elements[0]);
  }

  return std::make_unique<ast::TupleExpr>(std::move(elements));
}

// 解析Lambda表达式
std::unique_ptr<ast::Expression> Parser::parseLambdaExpr() {
  std::vector<std::unique_ptr<ast::Parameter>> params;

  if (check(lexer::TokenType::LParen)) {
    advance();
    params = parseLambdaParams();
    expect(lexer::TokenType::RParen, "Expected ')' after lambda parameters");
  }

  std::unique_ptr<ast::Statement> body;

  if (match(lexer::TokenType::FatArrow)) {
    auto expr = parseExpression();
    body = std::make_unique<ast::ExprStmt>(std::move(expr));
  } else if (check(lexer::TokenType::LBrace)) {
    body = parseCompoundStmt();
  } else {
    error("Expected '=>' or '{' after lambda parameters");
    return nullptr;
  }

  return std::make_unique<ast::LambdaExpr>(std::move(params), std::move(body));
}

std::vector<ast::Capture> Parser::parseLambdaCaptures() {
  std::vector<ast::Capture> captures;

  // 检查是否是空的捕获列表 []
  if (check(lexer::TokenType::RBracket)) {
    return captures;
  }

  do {
    bool byRef = false;
    bool isMove = false;

    if (match(lexer::TokenType::And)) {
      byRef = true;
    }

    if (!check(lexer::TokenType::Identifier) &&
        !check(lexer::TokenType::Assign)) {
      error("Expected identifier or '=' in lambda capture");
      return captures;
    }

    if (match(lexer::TokenType::Assign)) {
      isMove = true;
    }

    if (check(lexer::TokenType::Identifier)) {
      std::string name = currentToken->getValue();
      advance();
      captures.push_back(ast::Capture(name, byRef, isMove));
    }
  } while (match(lexer::TokenType::Comma));

  return captures;
}

// 解析Lambda参数
std::vector<std::unique_ptr<ast::Parameter>> Parser::parseLambdaParams() {
  std::vector<std::unique_ptr<ast::Parameter>> params;

  if (!check(lexer::TokenType::RParen)) {
    do {
      std::unique_ptr<ast::Type> type;
      std::string name;

      // 支持无类型 lambda 参数 `(a, b) => ...`，同时保留 `int a` / `Point p` 等显式类型写法。
      if (check(lexer::TokenType::Identifier)) {
        ParserState paramState = saveState();
        std::string first = currentToken->getValue();
        advance();
        if (check(lexer::TokenType::Comma) ||
            check(lexer::TokenType::RParen) ||
            check(lexer::TokenType::Assign)) {
          name = first;
        } else {
          restoreState(paramState);
        }
      }

      if (name.empty()) {
        type = parseType();

        if (!check(lexer::TokenType::Identifier)) {
          error("Expected parameter name after type");
          return params;
        }

        name = currentToken->getValue();
        advance();
      }

      std::unique_ptr<ast::Expression> defaultValue;
      if (match(lexer::TokenType::Assign)) {
        defaultValue = parseExpression();
      }

      params.push_back(std::make_unique<ast::Parameter>(
          name, std::move(type), std::move(defaultValue)));
    } while (match(lexer::TokenType::Comma));
  }

  return params;
}

// 解析结构体初始化
std::unique_ptr<ast::Expression>
Parser::parseStructInit(std::unique_ptr<ast::Type> type) {
  std::vector<std::pair<std::string, std::unique_ptr<ast::Expression>>> fields;

  // 先消费 {
  if (!match(lexer::TokenType::LBrace)) {
    error("Expected '{' at start of struct initializer");
    return nullptr;
  }

  if (!check(lexer::TokenType::RBrace)) {
    do {
      // 尝试解析具名字段初始化：identifier : value 或 identifier = value
      // 如果不是具名形式，则当作位置初始化（直接是表达式）
      ParserState fieldState = saveState();
      std::string name = "";
      bool isNamedField = false;

      if (check(lexer::TokenType::Identifier)) {
        name = currentToken->getValue();
        advance();
        if (match(lexer::TokenType::Colon) || match(lexer::TokenType::Assign)) {
          isNamedField = true;
        } else {
          // 不是具名字段，回滚
          restoreState(fieldState);
        }
      }

      auto value = parseExpression();
      fields.push_back({name, std::move(value)});
    } while (match(lexer::TokenType::Comma));
  }

  expect(lexer::TokenType::RBrace, "Expected '}' after struct fields");
  if (type) {
    return std::make_unique<ast::StructInitExpr>(std::move(type),
                                                 std::move(fields));
  } else {
    return std::make_unique<ast::StructInitExpr>(std::move(fields));
  }
}

// 解析类型
// 解析基本类型（不包括类型后缀）
std::unique_ptr<ast::Type> Parser::parseBasicType() {
  if (!check(lexer::TokenType::Identifier) && !isTypeKeyword()) {
    return nullptr;
  }

  // 处理函数指针类型: func(param_types) -> ret_type
  if (check(lexer::TokenType::Func)) {
    advance(); // 消费 'func'

    expect(lexer::TokenType::LParen, "Expected '(' after 'func'");

    std::vector<std::unique_ptr<ast::Type>> paramTypes;
    if (!check(lexer::TokenType::RParen)) {
      do {
        auto paramType = parseType();
        if (!paramType) {
          error("Expected parameter type in function pointer type");
          return nullptr;
        }
        paramTypes.push_back(std::move(paramType));
      } while (match(lexer::TokenType::Comma));
    }

    expect(lexer::TokenType::RParen,
           "Expected ')' after function parameter types");

    std::unique_ptr<ast::Type> returnType;
    if (match(lexer::TokenType::Arrow)) {
      returnType = parseType();
      if (!returnType) {
        error("Expected return type after '->' in function pointer type");
        return nullptr;
      }
    } else {
      returnType =
          std::make_unique<ast::PrimitiveType>(ast::PrimitiveType::Kind::Void);
    }

    return std::make_unique<ast::FunctionType>(std::move(paramTypes),
                                               std::move(returnType));
  }

  std::string name = currentToken->getValue();
  advance();

  std::unique_ptr<ast::Type> type;

  if (name == "void") {
    type = std::make_unique<ast::PrimitiveType>(ast::PrimitiveType::Kind::Void);
  } else if (name == "bool") {
    type = std::make_unique<ast::PrimitiveType>(ast::PrimitiveType::Kind::Bool);
  } else if (name == "byte") {
    type = std::make_unique<ast::PrimitiveType>(ast::PrimitiveType::Kind::Byte);
  } else if (name == "sbyte") {
    type =
        std::make_unique<ast::PrimitiveType>(ast::PrimitiveType::Kind::SByte);
  } else if (name == "short") {
    type =
        std::make_unique<ast::PrimitiveType>(ast::PrimitiveType::Kind::Short);
  } else if (name == "ushort") {
    type =
        std::make_unique<ast::PrimitiveType>(ast::PrimitiveType::Kind::UShort);
  } else if (name == "int" || name == "int32") {
    type = std::make_unique<ast::PrimitiveType>(ast::PrimitiveType::Kind::Int);
  } else if (name == "uint" || name == "uint32") {
    type = std::make_unique<ast::PrimitiveType>(ast::PrimitiveType::Kind::UInt);
  } else if (name == "long" || name == "int64") {
    type = std::make_unique<ast::PrimitiveType>(ast::PrimitiveType::Kind::Long);
  } else if (name == "ulong" || name == "uint64") {
    type =
        std::make_unique<ast::PrimitiveType>(ast::PrimitiveType::Kind::ULong);
  } else if (name == "float") {
    type =
        std::make_unique<ast::PrimitiveType>(ast::PrimitiveType::Kind::Float);
  } else if (name == "double") {
    type =
        std::make_unique<ast::PrimitiveType>(ast::PrimitiveType::Kind::Double);
  } else if (name == "fp16") {
    type = std::make_unique<ast::PrimitiveType>(ast::PrimitiveType::Kind::Fp16);
  } else if (name == "bf16") {
    type = std::make_unique<ast::PrimitiveType>(ast::PrimitiveType::Kind::Bf16);
  } else if (name == "char") {
    type = std::make_unique<ast::PrimitiveType>(ast::PrimitiveType::Kind::Char);
  } else if (name == "literalview") {
    type = std::make_unique<ast::NamedType>("literalview");
  } else {
    std::string fullName = name;
    while (check(lexer::TokenType::Dot)) {
      ParserState dotState = saveState();
      advance(); // consume '.'
      if (!check(lexer::TokenType::Identifier)) {
        restoreState(dotState);
        break;
      }
      fullName += "." + currentToken->getValue();
      advance();
    }
    type = std::make_unique<ast::NamedType>(fullName);
  }

  // 检查是否有泛型参数 <Type1, Type2, ...>
  if (check(lexer::TokenType::Lt)) {
    ParserState genericState = saveState();
    advance(); // 消费 '<'

    std::vector<std::unique_ptr<ast::Node>> arguments;
    bool validGeneric = true;
    if (!check(lexer::TokenType::Gt)) {
      do {
        auto argType = parseType();
        if (argType) {
          arguments.push_back(std::move(argType));
        } else {
          validGeneric = false;
          break;
        }
      } while (match(lexer::TokenType::Comma));
    }

    if (validGeneric && consumeClosingAngle()) {
      // 创建泛型类型实例
      type = std::make_unique<ast::GenericType>(name, std::move(arguments));
    } else {
      // 不是有效的泛型参数列表，恢复状态
      restoreState(genericState);
    }
  }

  // 检查是否是只读类型
  if (match(lexer::TokenType::Not)) {
    type = std::make_unique<ast::ReadonlyType>(std::move(type));
  }

  return type;
}

std::unique_ptr<ast::Type> Parser::parseType() {
  // 检查是否是 (Type1, Type2, ...) 元组类型
  if (check(lexer::TokenType::LParen)) {
    advance(); // 消费 LParen

    std::vector<std::unique_ptr<ast::Type>> elementTypes;
    std::vector<std::string> fieldNames;
    if (!check(lexer::TokenType::RParen)) {
      do {
        // 使用 parseBasicType 而不是 parseType，避免消耗逗号
        elementTypes.push_back(parseBasicType());
        std::string fieldName;
        if (check(lexer::TokenType::Identifier)) {
          fieldName = currentToken->getValue();
          advance();
        }
        fieldNames.push_back(std::move(fieldName));
      } while (match(lexer::TokenType::Comma));
    }

    expect(lexer::TokenType::RParen, "Expected ')' after tuple type elements");

    if (elementTypes.size() < 2) {
      error("Tuple type must have at least 2 elements");
      return nullptr;
    }

    bool hasNamed = false;
    bool hasUnnamed = false;
    for (const auto &name : fieldNames) {
      if (name.empty()) {
        hasUnnamed = true;
      } else {
        hasNamed = true;
      }
    }
    if (hasNamed && hasUnnamed) {
      error("Named tuple type requires names for all elements");
      return nullptr;
    }
    if (!hasNamed) {
      fieldNames.clear();
    }

    // 检查是否是只读类型
    std::unique_ptr<ast::Type> tupleType =
        std::make_unique<ast::TupleType>(std::move(elementTypes),
                                         std::move(fieldNames));
    if (match(lexer::TokenType::Not)) {
      tupleType = std::make_unique<ast::ReadonlyType>(std::move(tupleType));
    }

    return parseTypeSuffix(std::move(tupleType));
  }

  // 检查是否是 func(...) -> ... 函数类型
  if (check(lexer::TokenType::Func)) {
    advance();
    expect(lexer::TokenType::LParen, "Expected '(' after func");

    std::vector<std::unique_ptr<ast::Type>> parameterTypes;
    if (!check(lexer::TokenType::RParen)) {
      do {
        parameterTypes.push_back(parseType());
      } while (match(lexer::TokenType::Comma));
    }
    expect(lexer::TokenType::RParen, "Expected ')' after function parameters");

    std::unique_ptr<ast::Type> returnType;
    if (match(lexer::TokenType::Arrow)) {
      returnType = parseType();
    } else {
      returnType =
          std::make_unique<ast::PrimitiveType>(ast::PrimitiveType::Kind::Void);
    }
    return std::make_unique<ast::FunctionType>(std::move(parameterTypes),
                                               std::move(returnType));
  }

  auto type = parseBasicType();
  if (!type) {
    return nullptr;
  }

  type = parseTypeSuffix(std::move(type));

  return type;
}

// 解析类型后缀（指针、引用、数组、切片、泛型、可空、只读）
std::unique_ptr<ast::Type>
Parser::parseTypeSuffix(std::unique_ptr<ast::Type> type) {
  while (true) {
    if (match(lexer::TokenType::AddressOf)) {
      type = std::make_unique<ast::PointerType>(std::move(type), false);
    } else if (match(lexer::TokenType::And)) {
      type = std::make_unique<ast::ReferenceType>(std::move(type));
    } else if (match(lexer::TokenType::Tilde)) {
      // T~：移动引用，用于移动构造函数参数 / 显式移动形参。
      type = std::make_unique<ast::ReferenceType>(std::move(type), true);
    } else if (match(lexer::TokenType::Question)) {
      type = std::make_unique<ast::NullableType>(std::move(type));
    } else if (match(lexer::TokenType::Not)) {
      // ! 是左绑定的不可变修饰符，修饰左边的类型
      type = std::make_unique<ast::ReadonlyType>(std::move(type));
    } else if (match(lexer::TokenType::LBracket)) {
      // 解析 [ ... ] 中的内容，可能是多维的
      if (match(lexer::TokenType::RBracket)) {
        // 单个 [] → 一维切片
        type = std::make_unique<ast::SliceType>(std::move(type));
      } else if (match(lexer::TokenType::Dollar)) {
        // [$] → 自动推导大小的栈数组
        expect(lexer::TokenType::RBracket,
               "Expected ']' after $ in array type");
        // 这里 size 设为 nullptr，语义分析阶段从初始化表达式推导
        type = std::make_unique<ast::ArrayType>(std::move(type), nullptr);
      } else if (match(lexer::TokenType::Comma)) {
        // 以逗号开头 → 多维切片，如 [, ] 或 [,,]
        int rank = 1; // 第一个隐含的维度
        while (match(lexer::TokenType::Comma)) {
          rank++;
        }
        expect(lexer::TokenType::RBracket,
               "Expected ']' after comma-separated dimensions in slice type");
        type = std::make_unique<ast::RectangularSliceType>(std::move(type),
                                                           rank + 1);
      } else {
        // 可能有一个或多个大小，可能带逗号
        std::vector<std::unique_ptr<ast::Expression>> sizes;

        // 解析第一个大小
        sizes.push_back(parseExpression());

        // 检查是否有逗号，表示多维数组
        bool isRectangular = false;
        while (match(lexer::TokenType::Comma)) {
          isRectangular = true;
          sizes.push_back(parseExpression());
        }

        expect(lexer::TokenType::RBracket, "Expected ']' after array sizes");

        if (isRectangular) {
          // 矩形数组
          type = std::make_unique<ast::RectangularArrayType>(std::move(type),
                                                             std::move(sizes));
        } else {
          // 一维数组
          type = std::make_unique<ast::ArrayType>(std::move(type),
                                                  std::move(sizes[0]));
        }
      }
    } else if (check(lexer::TokenType::Lt)) {
      // 尝试解析模板参数列表，但需要先检查是否是有效的模板参数
      ParserState state = saveState();
      advance(); // 消费 '<'

      // 尝试解析模板实参
      auto args = parseTemplateArguments();

      if (consumeClosingAngle()) {
        type = std::make_unique<ast::GenericType>(type->toString(),
                                                  std::move(args));
      } else {
        // 不是有效的模板参数列表，恢复状态
        restoreState(state);
        break;
      }
    } else {
      break;
    }
  }
  return type;
}

// 解析参数列表
std::vector<std::unique_ptr<ast::Node>> Parser::parseParameterList() {
  std::vector<std::unique_ptr<ast::Node>> params;

  if (!check(lexer::TokenType::RParen)) {
    do {
      auto param = parseParameter();
      if (!param) {
        return {};
      }
      params.push_back(std::move(param));
    } while (match(lexer::TokenType::Comma));
  }

  return params;
}

// 解析参数
std::unique_ptr<ast::Node> Parser::parseParameter() {
  bool isVariadic = false;
  bool isSelf = false;
  bool isSelfImmutable = false;
  bool isSelfMovable = false;
  bool isOut = false;

  if (match(lexer::TokenType::Out)) {
    isOut = true;
  }

  // 检查是否是变参（... 在参数开头）
  if (match(lexer::TokenType::Ellipsis)) {
    isVariadic = true;
    if (isOut) {
      error("out cannot be applied to a variadic parameter");
      return nullptr;
    }
    return std::make_unique<ast::Parameter>("", nullptr, nullptr, true);
  }

  // 检查是否是 self 或 self! 参数
  if (check(lexer::TokenType::Self)) {
    if (isOut) {
      error("out cannot be applied to self");
      return nullptr;
    }
    advance();
    isSelf = true;
    if (match(lexer::TokenType::Not)) {
      isSelfImmutable = true;
    } else if (match(lexer::TokenType::Tilde)) {
      isSelfMovable = true;
    }
    if (check(lexer::TokenType::Not) || check(lexer::TokenType::Tilde)) {
      error("self receiver cannot combine '!' and '~'");
      return nullptr;
    }
    // self 参数可以有名字，也可以没有（通常就叫 self）
    std::string name = "self";
    if (check(lexer::TokenType::Identifier)) {
      name = currentToken->getValue();
      advance();
    }
    return std::make_unique<ast::Parameter>(name, std::unique_ptr<ast::Type>(),
                                            nullptr, false, isSelf,
                                            isSelfImmutable, false,
                                            isSelfMovable);
  }

  // 支持 name: Type 形式的参数（属性 setter 文档使用 value: int）。
  if (check(lexer::TokenType::Identifier)) {
    ParserState nameState = saveState();
    std::string potentialName = currentToken->getValue();
    advance();
    if (match(lexer::TokenType::Colon)) {
      auto namedType = parseType();
      if (!namedType) {
        error("Expected type after ':' in parameter");
        return nullptr;
      }
      std::unique_ptr<ast::Expression> defaultValue;
      if (match(lexer::TokenType::Assign)) {
        defaultValue = parseExpression();
      }
      return std::make_unique<ast::Parameter>(
          potentialName, std::move(namedType), std::move(defaultValue),
          false);
    }
    restoreState(nameState);
  }

  if (!check(lexer::TokenType::Identifier) && !isTypeKeyword() &&
      !check(lexer::TokenType::LParen)) {
    error("Expected parameter type");
    return nullptr;
  }

  auto type = parseType();
  if (isOut) {
    auto *refType = dynamic_cast<ast::ReferenceType *>(type.get());
    if (!refType) {
      error("out requires a reference parameter type: out T&");
      return nullptr;
    }
    if (dynamic_cast<ast::ReadonlyType *>(refType->baseType.get())) {
      error("out cannot be applied to a readonly reference: out T!&");
      return nullptr;
    }
  }

  // 检查是否是变参（... 在类型之后）
  if (match(lexer::TokenType::Ellipsis)) {
    isVariadic = true;
  }

  std::string name;
  if (check(lexer::TokenType::Identifier)) {
    name = currentToken->getValue();
    advance();
  }

  std::unique_ptr<ast::Expression> defaultValue;
  if (match(lexer::TokenType::Assign)) {
    defaultValue = parseExpression();
  }

  return std::make_unique<ast::Parameter>(name, std::move(type),
                                          std::move(defaultValue), isVariadic,
                                          false, false, isOut);
}

// 解析参数包
std::unique_ptr<ast::Node> Parser::parseParameterPack() {
  if (!check(lexer::TokenType::Identifier)) {
    error("Expected parameter pack name");
    return nullptr;
  }

  std::string name = currentToken->getValue();
  advance();

  return std::make_unique<ast::TemplateParameter>(name, nullptr, true);
}

// 解析模板参数
std::vector<std::unique_ptr<ast::TemplateParameter>>
Parser::parseTemplateParameters() {
  std::vector<std::unique_ptr<ast::TemplateParameter>> params;

  if (!check(lexer::TokenType::Gt)) {
    do {
      if (!check(lexer::TokenType::Identifier)) {
        error("Expected template parameter name");
        return params;
      }

      std::string name = currentToken->getValue();
      advance();

      std::unique_ptr<ast::Node> constraint;
      if (match(lexer::TokenType::Colon)) {
        constraint = parseType();
      }

      bool isVariadic = match(lexer::TokenType::Ellipsis);

      params.push_back(std::make_unique<ast::TemplateParameter>(
          name, std::move(constraint), isVariadic));
    } while (match(lexer::TokenType::Comma));
  }

  return params;
}

// 解析模板实参
std::vector<std::unique_ptr<ast::Node>> Parser::parseTemplateArguments() {
  std::vector<std::unique_ptr<ast::Node>> args;

  if (!check(lexer::TokenType::Gt)) {
    do {
      if (check(lexer::TokenType::Identifier) || isTypeKeyword()) {
        args.push_back(parseType());
      } else {
        args.push_back(parseExpression());
      }
    } while (match(lexer::TokenType::Comma));
  }

  return args;
}

bool Parser::consumeClosingAngle() {
  if (check(lexer::TokenType::Gt)) {
    advance();
    return true;
  }
  if (check(lexer::TokenType::Shr) && currentToken) {
    // `>>` 拆成两个 `>`：当前合成一个交给调用方，另一个留在 currentToken
    // 由外层模板列表的下一次 consumeClosingAngle 消费。
    currentToken.emplace(lexer::TokenType::Gt, ">", currentToken->getLine(),
                         currentToken->getColumn() + 1);
    return true;
  }
  return false;
}

// 解析where子句
std::unique_ptr<ast::WhereClause> Parser::parseWhereClause() {
  // where 子句可以包含多个约束，用逗号分隔
  // 例如: where Integral<T>, Addable<T>
  // 每个约束如 Comparable<T> 被 parseType() 解析为 GenericType
  std::vector<ast::WhereClause::Constraint> constraints;

  do {
    if (!check(lexer::TokenType::Identifier)) {
      error("Expected constraint in where clause");
      return nullptr;
    }

    // 解析约束类型 Comparable<T> → GenericType
    auto constraint = parseType();
    if (!constraint) {
      error("Expected a valid type constraint in where clause");
      return nullptr;
    }

    // 从 GenericType 中提取约束名和类型参数
    std::string typeParam;
    if (auto *generic = dynamic_cast<ast::GenericType *>(constraint.get())) {
      // 例如 Comparable<T> → conceptName="Comparable", templateArg="T"
      if (!generic->arguments.empty()) {
        if (auto *namedArg =
                dynamic_cast<ast::NamedType *>(generic->arguments[0].get())) {
          typeParam = namedArg->name;
        }
      }
    } else if (auto *named = dynamic_cast<ast::NamedType *>(constraint.get())) {
      // 简单约束如 Comparable（无模板参数）
      typeParam = named->name;
    }

    constraints.push_back(ast::WhereClause::Constraint{
        typeParam, std::move(constraint)});
  } while (match(lexer::TokenType::Comma));

  return std::make_unique<ast::WhereClause>(std::move(constraints));
}

// 解析requires子句
std::unique_ptr<ast::Node> Parser::parseRequiresClause() {
  return parseRequiresExpression();
}

// 解析requires表达式
std::unique_ptr<ast::RequiresExpression> Parser::parseRequiresExpression() {
  expect(lexer::TokenType::LParen, "Expected '(' after requires");

  std::vector<std::unique_ptr<ast::Node>> params;
  std::vector<std::unique_ptr<ast::Requirement>> requirements;

  // 可选参数列表：requires (T a, T b) { ... }
  bool hasParams = false;
  if (!check(lexer::TokenType::RParen)) {
    ParserState paramState = saveState();
    auto firstParam = parseParameter();
    if (firstParam && (check(lexer::TokenType::Comma) ||
                       check(lexer::TokenType::RParen))) {
      hasParams = true;
      params.push_back(std::move(firstParam));
      while (match(lexer::TokenType::Comma)) {
        auto param = parseParameter();
        if (!param) {
          return nullptr;
        }
        params.push_back(std::move(param));
      }
    } else {
      restoreState(paramState);
    }
  }

  if (hasParams) {
    expect(lexer::TokenType::RParen,
           "Expected ')' after requires parameters");
    // concept 语法：requires (T a, T b) { requirements }
    if (match(lexer::TokenType::LBrace)) {
      requirements = parseRequirementList();
      expect(lexer::TokenType::RBrace,
             "Expected '}' after concept requirements");
    }
  } else {
    if (!check(lexer::TokenType::RParen)) {
      requirements = parseRequirementList();
    }
    expect(lexer::TokenType::RParen,
           "Expected ')' after requires expression");
  }

  return std::make_unique<ast::RequiresExpression>(std::move(params),
                                                   std::move(requirements));
}

// 解析需求
std::unique_ptr<ast::Requirement> Parser::parseRequirement() {
  if (match(lexer::TokenType::LBrace)) {
    auto expr = parseExpression();
    if (!expr) {
      error("Expected expression in compound requirement");
      return nullptr;
    }
    expect(lexer::TokenType::RBrace,
           "Expected '}' after compound requirement expression");
    std::unique_ptr<ast::Type> targetType;
    if (match(lexer::TokenType::Arrow)) {
      targetType = parseType();
      if (!targetType) {
        error("Expected type after '->' in compound requirement");
        return nullptr;
      }
    }
    return std::make_unique<ast::Requirement>(
        ast::Requirement::RequirementType::Compound, std::move(expr),
        std::move(targetType));
  }

  if (match(lexer::TokenType::Requires)) {
    auto type = parseType();
    return std::make_unique<ast::Requirement>(
        ast::Requirement::RequirementType::Typename, std::move(type));
  }

  if (check(lexer::TokenType::Identifier)) {
    auto type = parseType();

    if (match(lexer::TokenType::LParen)) {
      std::vector<std::unique_ptr<ast::Expression>> args;

      if (!check(lexer::TokenType::RParen)) {
        do {
          args.push_back(parseExpression());
        } while (match(lexer::TokenType::Comma));
      }

      expect(lexer::TokenType::RParen,
             "Expected ')' after requirement arguments");

      if (args.size() == 1) {
        return std::make_unique<ast::Requirement>(
            ast::Requirement::RequirementType::Compound, std::move(args[0]),
            std::move(type));
      }

      return std::make_unique<ast::Requirement>(
          ast::Requirement::RequirementType::Typename, std::move(type));
    }

    return std::make_unique<ast::Requirement>(
        ast::Requirement::RequirementType::Typename, std::move(type));
  }

  error("Expected requirement");
  return nullptr;
}

// 解析需求列表
std::vector<std::unique_ptr<ast::Requirement>> Parser::parseRequirementList() {
  std::vector<std::unique_ptr<ast::Requirement>> requirements;

  while (true) {
    auto requirement = parseRequirement();
    if (!requirement) {
      break;
    }
    requirements.push_back(std::move(requirement));

    bool separator = match(lexer::TokenType::Semicolon) ||
                     match(lexer::TokenType::Comma);
    if (check(lexer::TokenType::RBrace) ||
        check(lexer::TokenType::RParen) ||
        check(lexer::TokenType::EndOfFile)) {
      break;
    }
    if (!separator) {
      break;
    }
  }

  return requirements;
}

// 检查当前 '(' 是否开始一个元组类型变量声明（如 `(int x, int y) p = ...;`），
// 以区别于元组解构声明 `(a, b) = ...;`。
bool Parser::isTupleTypeVariableDeclaration() {
  if (!check(lexer::TokenType::LParen)) {
    return false;
  }
  ParserState state = saveState();
  bool result = false;
  try {
    auto type = parseType();
    if (type && check(lexer::TokenType::Identifier)) {
      result = true;
    }
  } catch (...) {
    result = false;
  }
  restoreState(state);
  return result;
}

// 检查当前token是否为类型开始
bool Parser::isTypeStart() const {
  if (!currentToken) {
    return false;
  }

  return isTypeKeyword() ||
         currentToken->getType() == lexer::TokenType::Identifier ||
         currentToken->getType() == lexer::TokenType::BuiltinVar ||
         currentToken->getType() == lexer::TokenType::LParen;
}

// 检查当前token是否为类型关键字
bool Parser::isTypeKeyword() const {
  if (!currentToken) {
    return false;
  }

  auto type = currentToken->getType();
  return type == lexer::TokenType::Void || type == lexer::TokenType::Bool ||
         type == lexer::TokenType::Byte || type == lexer::TokenType::SByte ||
         type == lexer::TokenType::Short || type == lexer::TokenType::UShort ||
         type == lexer::TokenType::Int || type == lexer::TokenType::UInt ||
         type == lexer::TokenType::Long || type == lexer::TokenType::ULong ||
         type == lexer::TokenType::Float || type == lexer::TokenType::Double ||
         type == lexer::TokenType::Fp16 || type == lexer::TokenType::Bf16 ||
         type == lexer::TokenType::Char ||
         type == lexer::TokenType::LiteralView ||
         type == lexer::TokenType::Func;
}

// 其他TODO函数
std::unique_ptr<ast::Node> Parser::parseForInit() {
  if (check(lexer::TokenType::Semicolon)) {
    advance();
    return nullptr;
  }

  if (check(lexer::TokenType::Var) || check(lexer::TokenType::Let) ||
      check(lexer::TokenType::Late) || isTypeStart()) {
    auto decl = parseVariableDeclForFor();
    expect(lexer::TokenType::Semicolon, "Expected ';' after for init");
    return decl;
  }

  auto expr = parseExpression();
  expect(lexer::TokenType::Semicolon, "Expected ';' after for init");
  return expr;
}

std::unique_ptr<ast::DoWhileStmt> Parser::parseDoWhileStmt() {
  auto body = parseStatement();
  expect(lexer::TokenType::While, "Expected 'while' after do-while body");
  expect(lexer::TokenType::LParen, "Expected '(' after while");
  auto condition = parseExpression();
  expect(lexer::TokenType::RParen, "Expected ')' after condition");
  expect(lexer::TokenType::Semicolon, "Expected ';' after do-while statement");

  return std::make_unique<ast::DoWhileStmt>(std::move(body),
                                            std::move(condition));
}

std::unique_ptr<ast::MatchStmt> Parser::parseMatchStmt() {
  expect(lexer::TokenType::LParen, "Expected '(' after match");
  auto expr = parseExpression();
  expect(lexer::TokenType::RParen, "Expected ')' after match expression");
  expect(lexer::TokenType::LBrace, "Expected '{' after match expression");

  std::vector<std::unique_ptr<ast::MatchArm>> arms;
  while (!check(lexer::TokenType::RBrace) &&
         !check(lexer::TokenType::EndOfFile)) {
    arms.push_back(parseMatchArm());
  }

  expect(lexer::TokenType::RBrace, "Expected '}' after match arms");

  return std::make_unique<ast::MatchStmt>(std::move(expr), std::move(arms));
}

std::unique_ptr<ast::Expression> Parser::parseMatchExpr() {
  expect(lexer::TokenType::LParen, "Expected '(' after match");
  auto expr = parseExpression();
  expect(lexer::TokenType::RParen, "Expected ')' after match expression");
  expect(lexer::TokenType::LBrace, "Expected '{' after match expression");

  std::vector<std::unique_ptr<ast::MatchArm>> arms;
  while (!check(lexer::TokenType::RBrace) &&
         !check(lexer::TokenType::EndOfFile)) {
    arms.push_back(parseMatchExprArm());
    match(lexer::TokenType::Comma);
  }

  expect(lexer::TokenType::RBrace, "Expected '}' after match arms");
  return std::make_unique<ast::MatchExpr>(
      std::make_unique<ast::MatchStmt>(std::move(expr), std::move(arms)));
}

std::unique_ptr<ast::MatchArm> Parser::parseMatchExprArm() {
  auto pattern = parsePattern();
  if (!pattern) {
    error("Failed to parse pattern in match expression arm");
    return nullptr;
  }
  const bool firstIsStructPattern = !pattern->structName.empty();
  while (match(lexer::TokenType::Bar)) {
    if (pattern->isDefault) {
      error("Default pattern '_' cannot be combined with '|'");
      return nullptr;
    }
    auto next = parsePattern();
    if (!next || next->isDefault) {
      error("Expected pattern after '|' in match expression arm");
      return nullptr;
    }
    if (!next->structName.empty() != firstIsStructPattern) {
      error("Cannot mix struct and value patterns with '|'");
      return nullptr;
    }
    if (firstIsStructPattern) {
      pattern->alternativePatterns.push_back(
          std::shared_ptr<ast::Pattern>(next.release()));
    } else {
      if (!next->value) {
        error("Expected pattern after '|' in match expression arm");
        return nullptr;
      }
      pattern->alternatives.push_back(std::move(next->value));
    }
  }

  std::unique_ptr<ast::Expression> guard;
  if (match(lexer::TokenType::If)) {
    guard = parseExpression();
  }

  expect(lexer::TokenType::FatArrow,
         "Expected '=>' after match expression pattern");

  auto valueExpr = parseExpression();
  if (!valueExpr) {
    error("Expected expression in match expression arm");
    return nullptr;
  }
  auto body = std::make_unique<ast::ExprStmt>(std::move(valueExpr));
  return std::make_unique<ast::MatchArm>(std::move(pattern), std::move(guard),
                                         std::move(body));
}

std::unique_ptr<ast::MatchArm> Parser::parseMatchArm() {
  auto pattern = parsePattern();
  if (!pattern) {
    error("Failed to parse pattern in match arm");
    return nullptr;
  }
  // 支持 `p1 | p2 | ...` 多模式：值模式保存到 alternatives，结构模式保存到
  // alternativePatterns；两类不能混用。
  const bool firstIsStructPattern = !pattern->structName.empty();
  while (match(lexer::TokenType::Bar)) {
    if (pattern->isDefault) {
      error("Default pattern '_' cannot be combined with '|'");
      return nullptr;
    }
    auto next = parsePattern();
    if (!next || next->isDefault) {
      error("Expected pattern after '|' in match arm");
      return nullptr;
    }
    if (!next->structName.empty() != firstIsStructPattern) {
      error("Cannot mix struct and value patterns with '|'");
      return nullptr;
    }
    if (firstIsStructPattern) {
      pattern->alternativePatterns.push_back(
          std::shared_ptr<ast::Pattern>(next.release()));
    } else {
      if (!next->value) {
        error("Expected pattern after '|' in match arm");
        return nullptr;
      }
      pattern->alternatives.push_back(std::move(next->value));
    }
  }

  std::unique_ptr<ast::Expression> guard;
  if (match(lexer::TokenType::If)) {
    guard = parseExpression();
  }

  expect(lexer::TokenType::FatArrow, "Expected '=>' after match pattern");

  std::unique_ptr<ast::Statement> body;
  if (check(lexer::TokenType::LBrace)) {
    body = parseCompoundStmt();
  } else {
    body = parseExprStmt();
  }

  return std::make_unique<ast::MatchArm>(std::move(pattern), std::move(guard),
                                         std::move(body));
}

std::unique_ptr<ast::Pattern> Parser::parsePattern() {
  // 检查 _ 作为 default pattern
  if (check(lexer::TokenType::Identifier)) {
    std::string val = currentToken->getValue();
    if (val == "_") {
      advance();
      auto pattern = std::make_unique<ast::Pattern>();
      pattern->isDefault = true;
      return pattern;
    }
    advance();
    // 结构解构模式：Point(x, y) / Point(x, 0) / Point(_, y)。
    if (check(lexer::TokenType::LParen)) {
      advance(); // consume '('
      auto structPattern = std::make_unique<ast::Pattern>();
      structPattern->structName = val;
      if (!check(lexer::TokenType::RParen)) {
        do {
          auto fieldPattern = parsePattern();
          if (!fieldPattern) {
            return nullptr;
          }
          ast::StructFieldPattern field;
          bool isValuePattern = false;
          if (!fieldPattern->structName.empty()) {
            field.nestedPattern =
                std::shared_ptr<ast::Pattern>(fieldPattern.release());
          } else if (fieldPattern->isDefault) {
            field.isWildcard = true;
          } else if (auto *ident = dynamic_cast<ast::Identifier *>(
                         fieldPattern->value.get())) {
            field.bindingName = ident->name;
          } else {
            field.value = std::move(fieldPattern->value);
            for (auto &alternative : fieldPattern->alternatives) {
              field.alternatives.push_back(std::move(alternative));
            }
            isValuePattern = true;
          }
          // parsePattern 不消费 '|'；字段内多模式在这里解析。
          if (check(lexer::TokenType::Bar)) {
            if (!isValuePattern) {
              error("Binding or struct field pattern cannot be combined with '|'");
              return nullptr;
            }
            while (match(lexer::TokenType::Bar)) {
              auto nextPattern = parsePattern();
              if (!nextPattern || nextPattern->isDefault ||
                  !nextPattern->structName.empty() || !nextPattern->value ||
                  dynamic_cast<ast::Identifier *>(nextPattern->value.get())) {
                error("Struct field alternatives must be literal or enum patterns");
                return nullptr;
              }
              if (!field.value) {
                field.value = std::move(nextPattern->value);
              } else {
                field.alternatives.push_back(std::move(nextPattern->value));
              }
            }
          }
          structPattern->fieldPatterns.push_back(std::move(field));
        } while (match(lexer::TokenType::Comma));
      }
      expect(lexer::TokenType::RParen,
             "Expected ')' after struct destructuring pattern");
      return structPattern;
    }
    std::unique_ptr<ast::Expression> patternExpr =
        std::make_unique<ast::Identifier>(val);
    while (match(lexer::TokenType::Dot)) {
      if (!check(lexer::TokenType::Identifier)) {
        error("Expected enum member after '.' in pattern");
        return nullptr;
      }
      std::string member = currentToken->getValue();
      advance();
      patternExpr = std::make_unique<ast::MemberExpr>(
          std::move(patternExpr), member, false);
    }
    if (dynamic_cast<ast::MemberExpr *>(patternExpr.get())) {
      return std::make_unique<ast::Pattern>(std::move(patternExpr));
    }
    return std::make_unique<ast::Pattern>(
        std::make_unique<ast::Identifier>(val));
  } else if (match(lexer::TokenType::IntegerLiteral)) {
    std::string val = previousToken->getValue();
    return std::make_unique<ast::Pattern>(
        std::make_unique<ast::Literal>(ast::Literal::Type::Integer, val));
  } else if (match(lexer::TokenType::StringLiteral)) {
    std::string val = previousToken->getValue();
    return std::make_unique<ast::Pattern>(
        std::make_unique<ast::Literal>(ast::Literal::Type::String, val));
  } else if (match(lexer::TokenType::True)) {
    return std::make_unique<ast::Pattern>(
        std::make_unique<ast::Literal>(ast::Literal::Type::Boolean, "true"));
  } else if (match(lexer::TokenType::False)) {
    return std::make_unique<ast::Pattern>(
        std::make_unique<ast::Literal>(ast::Literal::Type::Boolean, "false"));
  } else if (match(lexer::TokenType::CharacterLiteral)) {
    std::string val = previousToken->getValue();
    return std::make_unique<ast::Pattern>(
        std::make_unique<ast::Literal>(ast::Literal::Type::Character, val));
  } else if (match(lexer::TokenType::Null)) {
    return std::make_unique<ast::Pattern>(
        std::make_unique<ast::Literal>(ast::Literal::Type::Null, "null"));
  }

  error("Expected pattern");
  return nullptr;
}

std::unique_ptr<ast::Statement> Parser::parseThrowStmt() {
  std::unique_ptr<ast::Expression> expr;
  if (!check(lexer::TokenType::Semicolon)) {
    expr = parseExpression();
  }
  expect(lexer::TokenType::Semicolon, "Expected ';' after throw");
  return std::make_unique<ast::ThrowStmt>(std::move(expr));
}

std::unique_ptr<ast::Statement> Parser::parseTryStmt() {
  auto tryBlock = parseStatement();

  std::vector<std::unique_ptr<ast::CatchStmt>> catchStmts;
  while (match(lexer::TokenType::Catch)) {
    catchStmts.push_back(parseCatchStmt());
  }

  return std::make_unique<ast::TryStmt>(std::move(tryBlock),
                                        std::move(catchStmts));
}

std::unique_ptr<ast::CatchStmt> Parser::parseCatchStmt() {
  expect(lexer::TokenType::LParen, "Expected '(' after catch");

  std::unique_ptr<ast::Parameter> param;

  // 检查是否是 catch(...)
  if (check(lexer::TokenType::Ellipsis)) {
    advance();
    param = std::make_unique<ast::Parameter>("...", nullptr, nullptr);
  } else {
    // 正常的 catch(Type var)
    auto paramNode = parseParameter();
    if (paramNode->getType() == ast::NodeType::Parameter) {
      param = std::unique_ptr<ast::Parameter>(
          static_cast<ast::Parameter *>(paramNode.release()));
    } else {
      error("Expected parameter in catch");
      return nullptr;
    }
  }

  expect(lexer::TokenType::RParen, "Expected ')' after catch parameter");

  auto body = parseStatement();

  return std::make_unique<ast::CatchStmt>(std::move(param), std::move(body));
}

std::unique_ptr<ast::Statement> Parser::parseDeferStmt() {
  if (check(lexer::TokenType::LBrace)) {
    auto body = parseCompoundStmt();
    return std::make_unique<ast::DeferStmt>(std::move(body));
  }
  auto expr = parseExpression();
  expect(lexer::TokenType::Semicolon, "Expected ';' after defer expression");
  return std::make_unique<ast::DeferStmt>(std::move(expr));
}

std::unique_ptr<ast::ComptimeStmt> Parser::parseComptimeStmt() {
  // 检查是否是 comptime for / comptime foreach
  if (check(lexer::TokenType::For) || check(lexer::TokenType::Foreach)) {
    // 直接解析 for 语句，然后包装成 ComptimeForStmt
    auto stmt = parseStatement();
    if (auto *forStmt = dynamic_cast<ast::ForStmt *>(stmt.get())) {
      auto comptimeFor = std::make_unique<ast::ComptimeForStmt>(
          std::unique_ptr<ast::ForStmt>(static_cast<ast::ForStmt *>(stmt.release())));
      return std::make_unique<ast::ComptimeStmt>(std::move(comptimeFor));
    }
    // 如果不是 for 语句，包装成普通 ComptimeStmt
    return std::make_unique<ast::ComptimeStmt>(std::move(stmt));
  }

  // 检查是否是 comptime if
  if (check(lexer::TokenType::If)) {
    advance(); // consume 'if'

    // 解析条件
    expect(lexer::TokenType::LParen, "Expected '(' after 'if'");
    auto condition = parseExpression();
    expect(lexer::TokenType::RParen, "Expected ')' after condition");

    // 解析 then 分支
    auto thenBranch = parseStatement();

    // 解析可选的 else 分支
    std::unique_ptr<ast::Statement> elseBranch;
    if (match(lexer::TokenType::Else)) {
      elseBranch = parseStatement();
    }

    auto comptimeIf = std::make_unique<ast::ComptimeIfStmt>(
        std::move(condition), std::move(thenBranch), std::move(elseBranch));
    return std::make_unique<ast::ComptimeStmt>(std::move(comptimeIf));
  }

  // 解析 comptime 后面的普通语句
  auto stmt = parseStatement();
  return std::make_unique<ast::ComptimeStmt>(std::move(stmt));
}

std::unique_ptr<ast::FoldExpr> Parser::parseFoldExpr() { return nullptr; }

std::unique_ptr<ast::ExpansionExpr> Parser::parseExpansionExpr() {
  return nullptr;
}

// 保存解析器状态
Parser::ParserState Parser::saveState() {
  return ParserState{currentToken, previousToken, lexer.saveState()};
}

// 解析外部声明块
std::unique_ptr<ast::Declaration> Parser::parseExternDecl() {
  expect(lexer::TokenType::StringLiteral,
         "Expected string literal after 'extern'");
  std::string abi = previousToken->getValue();

  // 去掉字符串字面量的引号
  if (abi.size() >= 2 && abi.front() == '"' && abi.back() == '"') {
    abi = abi.substr(1, abi.size() - 2);
  }

  // 检查是 extern 块还是单个函数
  if (match(lexer::TokenType::LBrace)) {
    // extern 块
    std::vector<std::unique_ptr<ast::Declaration>> declarations;
    while (!check(lexer::TokenType::RBrace) &&
           !check(lexer::TokenType::EndOfFile)) {
      if (auto decl = parseDeclaration()) {
        declarations.push_back(std::move(decl));
      } else {
        advance();
      }
    }

    expect(lexer::TokenType::RBrace, "Expected '}' after extern block");

    return std::make_unique<ast::ExternDecl>(std::move(abi),
                                             std::move(declarations));
  } else {
    // 单个 extern 函数
    if (auto funcDecl = parseFunctionDecl()) {
      // 创建一个只包含单个函数的 extern 声明
      std::vector<std::unique_ptr<ast::Declaration>> declarations;
      declarations.push_back(std::move(funcDecl));
      return std::make_unique<ast::ExternDecl>(std::move(abi),
                                               std::move(declarations));
    } else {
      error("Expected function declaration after extern");
      return nullptr;
    }
  }
}

// 解析new表达式
std::unique_ptr<ast::Expression> Parser::parseNewExpr() {
  auto type = parseType();
  std::vector<std::unique_ptr<ast::Expression>> args;

  // 数组 new 只允许以下形式，禁止圆括号构造语法：
  //   new T[n]                          默认构造全部元素
  //   new T[n]{}                        默认构造全部元素（POD 零初始化）
  //   new T[]{ (args0), (args1), ... }  长度由列表推导，逐元素调用构造实参
  //   new T[n]{ (args0), ... }          n 必须为与列表长度一致的编译期常量
  auto *arrayType = dynamic_cast<ast::ArrayType *>(type.get());
  auto *sliceType = dynamic_cast<ast::SliceType *>(type.get());
  if (arrayType || sliceType) {
    bool inferredSize = sliceType != nullptr ||
                        (arrayType && !arrayType->size);
    if (check(lexer::TokenType::LParen)) {
      error("new T[n](...) is not supported; use new T[n]{...} for array "
            "element construction");
      advance();
      if (!check(lexer::TokenType::RParen)) {
        do {
          if (check(lexer::TokenType::RParen) ||
              check(lexer::TokenType::EndOfFile)) {
            break;
          }
          args.push_back(parseExpression());
        } while (match(lexer::TokenType::Comma));
      }
      if (check(lexer::TokenType::RParen)) {
        advance();
      }
      auto node = std::make_unique<ast::NewExpr>(std::move(type),
                                                 std::move(args));
      node->inferredArraySize = inferredSize;
      return node;
    }
    bool braceInit = false;
    std::vector<std::vector<std::unique_ptr<ast::Expression>>> elementArgs;
    if (match(lexer::TokenType::LBrace)) {
      braceInit = true;
      if (!check(lexer::TokenType::RBrace)) {
        while (!check(lexer::TokenType::RBrace) &&
               !check(lexer::TokenType::EndOfFile)) {
          if (!match(lexer::TokenType::LParen)) {
            error("Expected '(' for element constructor arguments in new "
                  "array initializer");
            break;
          }
          std::vector<std::unique_ptr<ast::Expression>> group;
          if (!check(lexer::TokenType::RParen)) {
            do {
              if (check(lexer::TokenType::RParen) ||
                  check(lexer::TokenType::EndOfFile)) {
                break;
              }
              group.push_back(parseExpression());
            } while (match(lexer::TokenType::Comma));
          }
          expect(lexer::TokenType::RParen,
                 "Expected ')' after element constructor arguments");
          elementArgs.push_back(std::move(group));
          if (!match(lexer::TokenType::Comma)) {
            break;
          }
        }
      }
      expect(lexer::TokenType::RBrace,
             "Expected '}' after new array initializer");
    }
    auto node = std::make_unique<ast::NewExpr>(std::move(type),
                                               std::vector<std::unique_ptr<ast::Expression>>{});
    node->braceInit = braceInit;
    node->inferredArraySize = inferredSize;
    node->elementArgs = std::move(elementArgs);
    return node;
  }

  if (match(lexer::TokenType::LParen)) {
    if (!check(lexer::TokenType::RParen)) {
      do {
        args.push_back(parseExpression());
      } while (match(lexer::TokenType::Comma));
    }
    expect(lexer::TokenType::RParen, "Expected ')' after new arguments");
  }

  return std::make_unique<ast::NewExpr>(std::move(type), std::move(args));
}

// 解析delete表达式
std::unique_ptr<ast::Expression> Parser::parseDeleteExpr() {
  bool isArray = match(lexer::TokenType::LBracket);
  if (isArray) {
    expect(lexer::TokenType::RBracket, "Expected ']' after delete[]");
  }
  auto expr = parseExpression();
  return std::make_unique<ast::DeleteExpr>(std::move(expr), isArray);
}

// 恢复解析器状态
void Parser::restoreState(const ParserState &state) {
  currentToken = state.currentToken;
  previousToken = state.previousToken;
  lexer.restoreState(state.lexerState);
}

} // namespace parser
} // namespace c_hat
