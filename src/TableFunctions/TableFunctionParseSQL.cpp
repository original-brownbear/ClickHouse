#include <Columns/ColumnNullable.h>
#include <Columns/ColumnString.h>
#include <Columns/ColumnsNumber.h>
#include <Core/Block.h>
#include <Core/Settings.h>
#include <DataTypes/DataTypeNullable.h>
#include <DataTypes/DataTypeString.h>
#include <DataTypes/DataTypesNumber.h>
#include <DataTypes/FieldToDataType.h>
#include <Interpreters/Context.h>
#include <Interpreters/evaluateConstantExpression.h>
#include <Parsers/ASTFunction.h>
#include <Parsers/SyntaxTree.h>
#include <Storages/StorageValues.h>
#include <Storages/checkAndGetLiteralArgument.h>
#include <TableFunctions/ITableFunction.h>
#include <TableFunctions/TableFunctionFactory.h>
#include <TableFunctions/registerTableFunctions.h>


namespace DB
{

namespace Setting
{
    extern const SettingsUInt64 max_query_size;
    extern const SettingsUInt64 max_parser_depth;
    extern const SettingsUInt64 max_parser_backtracks;
    extern const SettingsBool allow_settings_after_format_in_insert;
    extern const SettingsBool implicit_select;
}

namespace ErrorCodes
{
    extern const int NUMBER_OF_ARGUMENTS_DOESNT_MATCH;
}

namespace
{

/// parse_sql(query) - the syntax tree of the query, one row per node.
class TableFunctionParseSQL : public ITableFunction
{
public:
    static constexpr auto name = "parse_sql";
    std::string getName() const override { return name; }
    bool hasStaticStructure() const override { return true; }

private:
    StoragePtr executeImpl(
        const ASTPtr & ast_function,
        ContextPtr context,
        const std::string & table_name,
        ColumnsDescription cached_columns,
        bool is_insert_query) const override;

    const char * getStorageEngineName() const override
    {
        /// No underlying storage engine
        return "";
    }

    ColumnsDescription getActualTableStructure(ContextPtr context, bool is_insert_query) const override;
    void parseArguments(const ASTPtr & ast_function, ContextPtr context) override;

    String query;
};

void TableFunctionParseSQL::parseArguments(const ASTPtr & ast_function, ContextPtr context)
{
    const auto * function = ast_function->as<ASTFunction>();
    if (!function || !function->arguments || function->arguments->children.size() != 1)
        throw Exception(ErrorCodes::NUMBER_OF_ARGUMENTS_DOESNT_MATCH, "Table function '{}' requires exactly one argument: query", getName());

    const ASTPtr argument = evaluateConstantExpressionAsLiteral(function->arguments->children[0], context);
    query = checkAndGetLiteralArgument<String>(argument, "query");
}

ColumnsDescription TableFunctionParseSQL::getActualTableStructure(ContextPtr /*context*/, bool /*is_insert_query*/) const
{
    return ColumnsDescription{
        {"id", make_intrusive<DataTypeUInt64>()},
        {"val", make_intrusive<DataTypeString>()},
        {"parent", make_intrusive<DataTypeNullable>(make_intrusive<DataTypeUInt64>())},
        {"relation", make_intrusive<DataTypeString>()},
        {"literal_type", make_intrusive<DataTypeNullable>(make_intrusive<DataTypeString>())},
    };
}

StoragePtr TableFunctionParseSQL::executeImpl(
    const ASTPtr & /*ast_function*/,
    ContextPtr context,
    const std::string & table_name,
    ColumnsDescription /*cached_columns*/,
    bool is_insert_query) const
{
    const Settings & settings = context->getSettingsRef();
    const SyntaxTree tree = parseSQLToSyntaxTree(
        query,
        settings[Setting::allow_settings_after_format_in_insert],
        settings[Setting::implicit_select],
        settings[Setting::max_query_size],
        settings[Setting::max_parser_depth],
        settings[Setting::max_parser_backtracks]);

    const ColumnsDescription columns = getActualTableStructure(context, is_insert_query);
    Block block;
    for (const auto & column : columns.getAllPhysical())
        block.insert({column.type->createColumn(), column.type, column.name});

    MutableColumns data = block.mutateColumns();
    for (size_t i = 0; i < tree.size(); ++i)
    {
        data[0]->insert(i + 1);
        data[1]->insertData(tree[i].value.data(), tree[i].value.size());
        data[2]->insert(tree[i].parent ? Field(*tree[i].parent + 1) : Field());
        data[3]->insertData(tree[i].relation.data(), tree[i].relation.size());
        data[4]->insert(tree[i].literal ? Field(applyVisitor(FieldToDataType(), *tree[i].literal)->getName()) : Field());
    }
    block.setColumns(std::move(data));

    auto res = std::make_shared<StorageValues>(StorageID(getDatabaseName(), table_name), columns, std::move(block));
    res->startup();
    return res;
}

}

void registerTableFunctionParseSQL(TableFunctionFactory & factory)
{
    factory.registerFunction<TableFunctionParseSQL>(
        {.description = R"DOCS_MD(
Parses an SQL query and returns its syntax tree as a table, one row per node.

Everything except the whitespace between the nodes is preserved, including comments and the case of keywords. The function [`sql_to_str`](/reference/functions/regular-functions/other-functions#sql_to_str) renders the tree back to a query with the same tokens. The whitespace between the nodes is normalized to a style close to that of `formatQuerySingleLine`, so the text is exactly the same if the query is already written in this style, without redundant whitespace.

There is also a regular function [`parse_sql`](/reference/functions/regular-functions/other-functions#parse_sql), which returns the same rows as an array. Use it to parse queries stored in a table.

## Syntax {#syntax}

```sql
parse_sql(query)
```

## Arguments {#arguments}

- `query` — The query to parse. A constant expression of type [String](/reference/data-types/string).

## Returned value {#returned-value}

A table with the columns:

- `id` ([UInt64](/reference/data-types/int-uint)) — The unique identifier of the node. The order of the identifiers is the order of the nodes in the text of the query.
- `val` ([String](/reference/data-types/string)) — The text of the node that goes before its children, or the whole text if there are no children. Without leading and trailing whitespace.
- `parent` ([Nullable(UInt64)](/reference/data-types/nullable)) — The `id` of the parent node, `NULL` for the root.
- `relation` ([String](/reference/data-types/string)) — What stands in the query between the children of the node, for example `UNION ALL`, `INNER JOIN`, `AND` or a comma. It is empty if there is nothing between the children, or if there are less than two of them.
- `literal_type` ([Nullable(String)](/reference/data-types/nullable)) — If the node is a literal, i.e. a number, a string, a `Bool` or a `NULL`, the name of the type that ClickHouse gives to it, the same as `toTypeName` returns. `NULL` for all other nodes.

The text of a node is its `val` followed by the texts of its children, with `relation` between every two of them, separated by whitespace where it is needed.

`relation` is written the same way as in the query, use `upper` for a case-insensitive comparison. Comments around it are in `val` of the neighbouring nodes. Operators that are not the same, such as `UNION ALL` and `UNION DISTINCT` in one query, become nested nodes.

The type of a literal is one of the possible ones: `1` is `UInt8`, but it can be inserted into a column of any numeric type. The literal `NULL` has the type `Nullable(Nothing)`. An array or a tuple is not a single node, so `literal_type` is set for its elements only. It is not set for query parameters such as `{x:UInt8}`.

The data of an `INSERT` query with inline data is not parsed and is a single node. Whitespace can be significant in it, so its `val` is not trimmed.

## Examples {#examples}

```sql title="Query"
SELECT * FROM parse_sql('SELECT a, b FROM t1 INNER JOIN t2 ON t1.id = t2.id WHERE a > 1 AND b < 2');
```

```response title="Response"
┌─id─┬─val────┬─parent─┬─relation───┬─literal_type─┐
│  1 │        │   ᴺᵁᴸᴸ │            │ ᴺᵁᴸᴸ         │
│  2 │ SELECT │      1 │ ,          │ ᴺᵁᴸᴸ         │
│  3 │ a      │      2 │            │ ᴺᵁᴸᴸ         │
│  4 │ b      │      2 │            │ ᴺᵁᴸᴸ         │
│  5 │ FROM   │      1 │ INNER JOIN │ ᴺᵁᴸᴸ         │
│  6 │ t1     │      5 │            │ ᴺᵁᴸᴸ         │
│  7 │        │      5 │            │ ᴺᵁᴸᴸ         │
│  8 │ t2     │      7 │            │ ᴺᵁᴸᴸ         │
│  9 │ ON     │      7 │ =          │ ᴺᵁᴸᴸ         │
│ 10 │ t1.id  │      9 │            │ ᴺᵁᴸᴸ         │
│ 11 │ t2.id  │      9 │            │ ᴺᵁᴸᴸ         │
│ 12 │ WHERE  │      1 │ AND        │ ᴺᵁᴸᴸ         │
│ 13 │        │     12 │ >          │ ᴺᵁᴸᴸ         │
│ 14 │ a      │     13 │            │ ᴺᵁᴸᴸ         │
│ 15 │ 1      │     13 │            │ UInt8        │
│ 16 │        │     12 │ <          │ ᴺᵁᴸᴸ         │
│ 17 │ b      │     16 │            │ ᴺᵁᴸᴸ         │
│ 18 │ 2      │     16 │            │ UInt8        │
└────┴────────┴────────┴────────────┴──────────────┘
```

Find the literals of a query:

```sql title="Query"
SELECT val, literal_type FROM parse_sql('SELECT a + 1.5 FROM t WHERE b = ''x'' LIMIT 10') WHERE literal_type IS NOT NULL;
```

```response title="Response"
┌─val─┬─literal_type─┐
│ 1.5 │ Float64      │
│ 'x' │ String       │
│ 10  │ UInt8        │
└─────┴──────────────┘
```

Change the query and render it back:

```sql title="Query"
SELECT sql_to_str(groupArray((id, val, parent, if(relation = 'INNER JOIN', 'LEFT JOIN', relation)))) AS query
FROM parse_sql('SELECT * FROM t1 INNER JOIN t2 USING (id)');
```

```response title="Response"
┌─query────────────────────────────────────┐
│ SELECT * FROM t1 LEFT JOIN t2 USING (id) │
└──────────────────────────────────────────┘
```
)DOCS_MD",
         .syntax = "parse_sql(query)",
         .examples = {{"simple", "SELECT * FROM parse_sql('SELECT 1 UNION ALL SELECT 2')", R"(
┌─id─┬─val────┬─parent─┬─relation──┬─literal_type─┐
│  1 │        │   ᴺᵁᴸᴸ │ UNION ALL │ ᴺᵁᴸᴸ         │
│  2 │ SELECT │      1 │           │ ᴺᵁᴸᴸ         │
│  3 │ 1      │      2 │           │ UInt8        │
│  4 │ SELECT │      1 │           │ ᴺᵁᴸᴸ         │
│  5 │ 2      │      4 │           │ UInt8        │
└────┴────────┴────────┴───────────┴──────────────┘
)"}},
         .introduced_in = {27, 1},
         .category = FunctionDocumentation::Category::TableFunction},
        SecretArgumentsSpec{},
        {.allow_readonly = true});
}

}
