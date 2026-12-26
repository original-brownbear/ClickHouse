#pragma once

#include <Parsers/ASTFunction.h>

#include <string_view>

namespace DB
{

class ASTFunction;
class FunctionNode;
class IdentifierNode;

/** The internal name of the function node that the `f | g` operator parses into. The parser
  * (`ParserExpressionImpl::operators_table`) produces this name for the operator, and nothing
  * else does. It is deliberately not a name a user can write by accident, so the operator does
  * not steal the public name `compose`.
  *
  * The name alone does not reserve anything: `__compose` is a legal identifier too, so what
  * makes a node a composition is the operator syntax the parser recorded in `is_operator`, not
  * the name — see `isFunctionComposition`. A user defined function of either name keeps
  * working when it is called as an ordinary function.
  */
inline constexpr std::string_view function_composition_name = "__compose";

/// The same for an AST node, by the operator syntax that the parser recorded.
constexpr bool isFunctionComposition(const ASTFunction &function) { return function.isOperator() && function.name == function_composition_name; }

}
