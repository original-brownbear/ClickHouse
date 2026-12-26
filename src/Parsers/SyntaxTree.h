#pragma once

#include <Core/Field.h>
#include <base/types.h>
#include <Common/VectorWithMemoryTracking.h>

#include <optional>
#include <string_view>


namespace DB
{

/** A node of the syntax tree of a query. The text of a node is its `value` followed by the texts of its children,
  * with `relation` between every two of them. The text of the root has all the tokens of the query, including comments.
  *
  * There is no whitespace around the values and the relations, `getSyntaxTreeSeparator` tells what to put between them.
  * The exception is the inline data of `INSERT`, which is kept as is: it is not SQL, and whitespace can be significant in it.
  */
struct SyntaxTreeNode
{
    /// Both point to the text of the query.
    std::string_view value;
    std::string_view relation;

    /// The position of the parent in `SyntaxTree`. The root does not have it.
    std::optional<size_t> parent;

    /// If the node is a literal, what the parser reads from it. Arrays and tuples are not literals here: they are split into
    /// elements, and the elements are.
    std::optional<Field> literal;
};

/// In the order of the query text: every node goes before its children, and the children go from left to right.
using SyntaxTree = VectorWithMemoryTracking<SyntaxTreeNode>;

/** Parse a query and split its text into a tree. Throws an exception if the query is not valid.
  *
  * For example, `SELECT a, 1 UNION ALL SELECT b, 2` is
  *
  *     value: '',         relation: 'UNION ALL'
  *         value: 'SELECT',   relation: ','
  *             value: 'a'
  *             value: '1'
  *         value: 'SELECT',   relation: ','
  *             value: 'b'
  *             value: '2'
  */
SyntaxTree parseSQLToSyntaxTree(
    std::string_view query,
    bool allow_settings_after_format_in_insert,
    bool implicit_select,
    size_t max_query_size,
    size_t max_parser_depth,
    size_t max_parser_backtracks);

/// Where a text comes from, for `getSyntaxTreeSeparator`.
enum class SyntaxTreeTextRole : uint8_t
{
    OpenValue,      /// The value of a node whose children are being rendered.
    FinishedValue,  /// The value of a node that is already rendered completely.
    Relation,
};

/** What to put between two adjacent non-empty texts of a tree: a space, a line break or nothing.
  * The style is the same as in `formatQuerySingleLine`: `f(a, b[1]) = -c.d`.
  * Two tokens are never glued into another one, and a text never becomes a part of a comment before it.
  */
std::string_view getSyntaxTreeSeparator(
    char before_left,  /// The character before `left` in the resulting text, zero if there is none.
    std::string_view left,
    SyntaxTreeTextRole left_role,
    std::string_view right,
    bool right_is_relation);

}
