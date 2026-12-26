#pragma once

#include <base/types.h>
#include <Common/VectorWithMemoryTracking.h>

#include <optional>
#include <string_view>


namespace DB
{

/** A node of the lossless syntax tree of a query. The text of a node is its `value` followed by the texts of its children,
  * with `relation` between every two of them. The text of the root is the text of the query, byte by byte:
  * whitespace and comments are parts of the values.
  */
struct SyntaxTreeNode
{
    /// Both point to the text of the query.
    std::string_view value;
    std::string_view relation;

    /// The position of the parent in `SyntaxTree`. The root does not have it.
    std::optional<size_t> parent;
};

/// In the order of the query text: every node goes before its children, and the children go from left to right.
using SyntaxTree = VectorWithMemoryTracking<SyntaxTreeNode>;

/** Parse a query and split its text into a tree. Throws an exception if the query is not valid.
  *
  * For example, `SELECT a, 1 UNION ALL SELECT b, 2` is
  *
  *     value: '',         relation: 'UNION ALL'
  *         value: 'SELECT ',  relation: ','
  *             value: 'a'
  *             value: ' 1 '
  *         value: ' SELECT ', relation: ','
  *             value: 'b'
  *             value: ' 2'
  */
SyntaxTree parseSQLToSyntaxTree(
    std::string_view query,
    bool allow_settings_after_format_in_insert,
    bool implicit_select,
    size_t max_query_size,
    size_t max_parser_depth,
    size_t max_parser_backtracks);

}
