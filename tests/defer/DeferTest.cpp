#include "../src/parser/Parser.h"
#include "../src/semantic/SemanticAnalyzer.h"
#include <catch2/catch_test_macros.hpp>
#include <string>

using namespace c_hat;

bool analyzeSource(const std::string &source) {
  try {
    parser::Parser parser(source);
    auto program = parser.parseProgram();
    if (!program)
      return false;

    semantic::SemanticAnalyzer analyzer("", false);
    analyzer.analyze(*program);
    return !analyzer.hasError();
  } catch (...) {
    return false;
  }
}

TEST_CASE("Defer: Basic defer", "[defer][basic]") {
  SECTION("Simple defer") {
    REQUIRE(analyzeSource(
                "func test() { var x = 0; defer x = x + 1; }") == true);
  }

  SECTION("Defer with expression") {
    REQUIRE(analyzeSource("func test() { var x = 1; defer x = x + 1; }") ==
            true);
  }
}

TEST_CASE("Defer: Multiple defer", "[defer][multiple]") {
  SECTION("Two defer statements") {
    REQUIRE(analyzeSource("func test() { var x = 0; defer x = x + 1; "
                          "defer x = x + 2; }") == true);
  }
}

TEST_CASE("Defer: block body control flow", "[defer][block]") {
  SECTION("Multi-statement block is allowed") {
    REQUIRE(analyzeSource(
                "func test() { var x = 0; defer { x = x + 1; x = x + 2; } }") == true);
  }

  SECTION("return inside defer block is rejected") {
    REQUIRE(analyzeSource("func test() { defer { return; } }") == false);
  }

  SECTION("nested return inside defer block is rejected") {
    REQUIRE(analyzeSource(
                "func test() { defer { if (true) { return; } } }") == false);
  }

  SECTION("break targeting a loop inside defer is allowed") {
    REQUIRE(analyzeSource(
                "func test() { defer { while (true) { break; } } }") == true);
  }

  SECTION("break escaping defer to an outer loop is rejected") {
    REQUIRE(analyzeSource(
                "func test() { while (true) { defer { break; } } }") == false);
  }

  SECTION("continue escaping defer to an outer loop is rejected") {
    REQUIRE(analyzeSource(
                "func test() { while (true) { defer { continue; } } }") ==
            false);
  }

  SECTION("goto escaping defer is rejected") {
    REQUIRE(analyzeSource(
                "func test() { defer { goto done; } done: return; }") == false);
  }

  SECTION("goto inside defer block without escape is allowed") {
    REQUIRE(analyzeSource(
                "func test() { var x = 0; defer { goto inner; inner: x = 1; } }") ==
            true);
  }

  SECTION("throw escaping defer is rejected") {
    REQUIRE(analyzeSource(
                "func test() { defer { throw 1; } }") == false);
  }

  SECTION("throw caught inside defer is allowed") {
    REQUIRE(analyzeSource(
                "func test() { defer { try { throw 1; } catch (int e) {} } }") ==
            true);
  }

  SECTION("nested defer is allowed") {
    REQUIRE(analyzeSource(
                "func test() { var x = 0; defer { defer x = x + 1; x = x + 2; } }") ==
            true);
  }
}

TEST_CASE("Defer: goto crossing defer scope", "[defer][goto]") {
  SECTION("goto jumping forward over defer is rejected") {
    REQUIRE(analyzeSource(
                "func test() -> int { var x = 0; goto target; defer x = 1; "
                "target: return x; }") == false);
  }

  SECTION("goto jumping into defer scope from before is rejected") {
    REQUIRE(analyzeSource(
                "func test() -> int { goto inside; defer { var x = 1; } inside: "
                "return 0; }") == false);
  }

  SECTION("goto jumping out of defer scope is allowed") {
    REQUIRE(analyzeSource(
                "func test() { { defer { var x = 1; } goto done; } done: return; }") ==
            true);
  }

  SECTION("goto backward to before defer is allowed") {
    REQUIRE(analyzeSource(
                "func test() { var i = 0; start: i = i + 1; defer i = i + 2; "
                "if (i < 3) { goto start; } }") == true);
  }
}

TEST_CASE("Defer: Defer in function", "[defer][function]") {
  SECTION("Defer with return") {
    REQUIRE(analyzeSource("func test() -> int { var x = 0; "
                          "defer x = x + 1; return 42; }") == true);
  }
}
