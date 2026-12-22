#include "MatchStmt.h"
#include "../../AstClone.h"
#include "../../expressions/MatchExpr.h"
#include <format>

namespace c_hat {
namespace ast {

std::string MatchStmt::toString() const {
  std::string armsStr = "";
  for (size_t i = 0; i < arms.size(); i++) {
    if (i > 0)
      armsStr += ", ";
    armsStr += arms[i]->toString();
  }
  return std::format("MatchStmt({}, [{}])", expr->toString(), armsStr);
}

MatchExpr::MatchExpr(std::unique_ptr<MatchStmt> stmt)
    : stmt(std::move(stmt)) {}

std::string MatchExpr::toString() const {
  return std::format("MatchExpr({})", stmt ? stmt->toString() : "<null>");
}

std::unique_ptr<Expression> MatchExpr::clone() const {
  if (!stmt) {
    return std::make_unique<MatchExpr>(nullptr);
  }
  auto clonedStmt = cloneStmtWithSubst(stmt.get(), {});
  return std::make_unique<MatchExpr>(
      std::unique_ptr<MatchStmt>(
          static_cast<MatchStmt *>(clonedStmt.release())));
}

} // namespace ast
} // namespace c_hat
