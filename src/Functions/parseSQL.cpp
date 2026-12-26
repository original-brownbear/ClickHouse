#include <Columns/ColumnArray.h>
#include <Columns/ColumnNullable.h>
#include <Columns/ColumnString.h>
#include <Columns/ColumnTuple.h>
#include <Columns/ColumnsNumber.h>
#include <Core/Settings.h>
#include <DataTypes/DataTypeArray.h>
#include <DataTypes/DataTypeNullable.h>
#include <DataTypes/DataTypeString.h>
#include <DataTypes/DataTypeTuple.h>
#include <DataTypes/DataTypesNumber.h>
#include <DataTypes/FieldToDataType.h>
#include <Functions/FunctionFactory.h>
#include <Functions/FunctionHelpers.h>
#include <Functions/IFunction.h>
#include <Interpreters/CancellationBudget.h>
#include <Interpreters/Context.h>
#include <Interpreters/castColumn.h>
#include <Parsers/SyntaxTree.h>
#include <Common/SipHash.h>
#include <Common/VectorWithMemoryTracking.h>
#include <Common/assert_cast.h>
#include <Common/iota.h>

#include <algorithm>
#include <limits>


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
    extern const int BAD_ARGUMENTS;
    extern const int ILLEGAL_TYPE_OF_ARGUMENT;
}

namespace
{

/// The rows of the table function `parse_sql` as an array.
DataTypePtr getSyntaxTreeType()
{
    return make_intrusive<DataTypeArray>(make_intrusive<DataTypeTuple>(
        DataTypes{
            make_intrusive<DataTypeUInt64>(),
            make_intrusive<DataTypeString>(),
            make_intrusive<DataTypeNullable>(make_intrusive<DataTypeUInt64>()),
            make_intrusive<DataTypeString>(),
            make_intrusive<DataTypeNullable>(make_intrusive<DataTypeString>())},
        Strings{"id", "val", "parent", "relation", "literal_type"}));
}

class FunctionParseSQL final : public IFunction
{
public:
    static constexpr auto name = "parse_sql";
    static FunctionPtr create(ContextPtr context) { return std::make_shared<FunctionParseSQL>(context); }

    explicit FunctionParseSQL(ContextPtr context)
    {
        const Settings & settings = context->getSettingsRef();
        max_query_size = settings[Setting::max_query_size];
        max_parser_depth = settings[Setting::max_parser_depth];
        max_parser_backtracks = settings[Setting::max_parser_backtracks];
        allow_settings_after_format_in_insert = settings[Setting::allow_settings_after_format_in_insert];
        implicit_select = settings[Setting::implicit_select];
    }

    [[nodiscard]] String getName() const override { return name; }

    /// The captured parser settings decide whether a query is accepted, see `IFunctionBase::updateHash`.
    void updateHash(SipHash & hash) const override
    {
        hash.update(max_query_size);
        hash.update(max_parser_depth);
        hash.update(max_parser_backtracks);
        hash.update(allow_settings_after_format_in_insert);
        hash.update(implicit_select);
    }

    [[nodiscard]] size_t getNumberOfArguments() const override { return 1; }
    [[nodiscard]] bool isSuitableForShortCircuitArgumentsExecution(const DataTypesWithConstInfo &) const override { return true; }
    [[nodiscard]] bool useDefaultImplementationForConstants() const override { return true; }
    /// An empty string is not a query.
    [[nodiscard]] bool canBeExecutedOnDefaultArguments() const override { return false; }
    /// An array cannot be NULL, so there are no nodes for NULL.
    [[nodiscard]] bool useDefaultImplementationForNulls() const override { return false; }

    [[nodiscard]] String getSignatureString() const override
    {
        return "(MaybeNullable(String)) -> Array(Tuple(id UInt64, val String, parent Nullable(UInt64), relation String, literal_type Nullable(String)))";
    }

    [[nodiscard]] ColumnPtr executeImpl(const ColumnsWithTypeAndName & arguments, const DataTypePtr &, size_t input_rows_count) const override
    {
        const auto * nullable = checkAndGetColumn<ColumnNullable>(arguments[0].column.get());
        const auto & queries = assert_cast<const ColumnString &>(nullable ? nullable->getNestedColumn() : *arguments[0].column);

        auto ids = ColumnUInt64::create();
        auto values = ColumnString::create();
        auto parents = ColumnUInt64::create();
        auto parents_null_map = ColumnUInt8::create();
        auto relations = ColumnString::create();
        auto literal_types = ColumnString::create();
        auto literal_types_null_map = ColumnUInt8::create();
        auto offsets = ColumnArray::ColumnOffsets::create();

        const std::function<void()> check_cancellation = makeCancellationCheck(name);
        CancellationBudget budget(check_cancellation);

        for (size_t row = 0; row < input_rows_count; ++row)
        {
            if (nullable && nullable->isNullAt(row))
            {
                offsets->insertValue(ids->size());
                continue;
            }

            const std::string_view query = queries.getDataAt(row);
            budget.chargeParsedBytes(query.size());

            const SyntaxTree tree = parseSQLToSyntaxTree(
                query, allow_settings_after_format_in_insert, implicit_select, max_query_size, max_parser_depth, max_parser_backtracks);

            for (size_t i = 0; i < tree.size(); ++i)
            {
                ids->insertValue(i + 1);
                values->insertData(tree[i].value.data(), tree[i].value.size());
                parents->insertValue(tree[i].parent ? *tree[i].parent + 1 : 0);
                parents_null_map->insertValue(!tree[i].parent);
                relations->insertData(tree[i].relation.data(), tree[i].relation.size());

                const auto & literal = tree[i].literal;
                const String type_name = literal ? applyVisitor(FieldToDataType(), *literal)->getName() : String();
                literal_types->insertData(type_name.data(), type_name.size());
                literal_types_null_map->insertValue(!literal);
            }

            offsets->insertValue(ids->size());
        }

        MutableColumns columns;
        columns.push_back(std::move(ids));
        columns.push_back(std::move(values));
        columns.push_back(ColumnNullable::create(std::move(parents), std::move(parents_null_map)));
        columns.push_back(std::move(relations));
        columns.push_back(ColumnNullable::create(std::move(literal_types), std::move(literal_types_null_map)));
        return ColumnArray::create(ColumnTuple::create(std::move(columns)), std::move(offsets));
    }

private:
    size_t max_query_size;
    size_t max_parser_depth;
    size_t max_parser_backtracks;
    bool allow_settings_after_format_in_insert;
    bool implicit_select;
};


class FunctionSQLToStr final : public IFunction
{
public:
    static constexpr auto name = "sql_to_str";
    static FunctionPtr create(ContextPtr) { return std::make_shared<FunctionSQLToStr>(); }

    [[nodiscard]] String getName() const override { return name; }
    [[nodiscard]] size_t getNumberOfArguments() const override { return 1; }
    [[nodiscard]] bool isSuitableForShortCircuitArgumentsExecution(const DataTypesWithConstInfo &) const override { return true; }
    [[nodiscard]] bool useDefaultImplementationForConstants() const override { return true; }

    [[nodiscard]] DataTypePtr getReturnTypeImpl(const DataTypes & arguments) const override
    {
        const auto * array = checkAndGetDataType<DataTypeArray>(arguments[0].get());
        const auto * tuple = array ? checkAndGetDataType<DataTypeTuple>(array->getNestedType().get()) : nullptr;
        if (!tuple || !isValidRow(tuple->getElements()))
            throw Exception(ErrorCodes::ILLEGAL_TYPE_OF_ARGUMENT,
                "Argument of function {} must be an array of tuples (id, val, parent, relation[, literal_type]), the same as function `parse_sql` returns: {}, got {}",
                getName(), getSyntaxTreeType()->getName(), arguments[0]->getName());

        return make_intrusive<DataTypeString>();
    }

    [[nodiscard]] ColumnPtr executeImpl(const ColumnsWithTypeAndName & arguments, const DataTypePtr &, size_t input_rows_count) const override
    {
        const DataTypePtr row_type = assert_cast<const DataTypeArray &>(*arguments[0].type).getNestedType();
        const ColumnPtr array_column = arguments[0].column->convertToFullColumnIfConst();
        const auto & array = assert_cast<const ColumnArray &>(*array_column);
        const auto & tuple = assert_cast<const ColumnTuple &>(array.getData());
        const auto & element_types = assert_cast<const DataTypeTuple &>(*row_type).getElements();

        /// The elements are matched by position: the names are lost in expressions such as `(id, upper(val), parent, relation)`.
        /// The conversion is accurate: a negative or a too large id must not turn into an id of another node.
        auto get_element = [&](size_t position, const DataTypePtr & type)
        {
            return castColumnAccurate({tuple.getColumnPtr(position), element_types[position], ""}, type);
        };

        const DataTypePtr id_type = make_intrusive<DataTypeUInt64>();
        const DataTypePtr string_type = make_intrusive<DataTypeString>();
        const ColumnPtr ids = get_element(0, id_type);
        const ColumnPtr values = get_element(1, string_type);
        const ColumnPtr parents = get_element(2, make_intrusive<DataTypeNullable>(id_type));
        const ColumnPtr relations = get_element(3, string_type);

        const Rows rows
        {
            .ids = assert_cast<const ColumnUInt64 &>(*ids).getData(),
            .values = assert_cast<const ColumnString &>(*values),
            .parents = assert_cast<const ColumnNullable &>(*parents),
            .relations = assert_cast<const ColumnString &>(*relations),
        };

        const std::function<void()> check_cancellation = makeCancellationCheck(name);
        CancellationBudget budget(check_cancellation);

        auto res = ColumnString::create();
        const auto & offsets = array.getOffsets();
        String text;
        for (size_t row = 0; row < input_rows_count; ++row)
        {
            text.clear();
            render(rows, offsets[row - 1], offsets[row], text, budget);
            res->insertData(text.data(), text.size());
        }
        return res;
    }

private:
    struct Rows
    {
        ColumnUInt64::ContainerView ids;
        const ColumnString & values;
        const ColumnNullable & parents;
        const ColumnString & relations;
    };

    static bool isValidRow(const DataTypes & types)
    {
        /// `literal_type` is not needed to render a query, so it can be omitted.
        const bool is_literal_type_valid = types.size() == 4
            || (types.size() == 5 && (isString(removeNullable(types[4])) || types[4]->onlyNull()));

        return is_literal_type_valid
            && isInteger(types[0])
            && isString(types[1])
            && (isInteger(removeNullable(types[2])) || types[2]->onlyNull())
            && isString(types[3]);
    }

    /// The nodes are the rows `[begin, end)`, in any order.
    static void render(const Rows & rows, size_t begin, size_t end, String & text, CancellationBudget & budget)
    {
        const size_t size = end - begin;
        if (size == 0)
            return;

        budget.chargeUnits(size);

        /// Siblings are ordered by id.
        VectorWithMemoryTracking<size_t> order(size);
        iota(order.data(), size, begin);
        std::sort(order.begin(), order.end(), [&](size_t lhs, size_t rhs) { return rows.ids[lhs] < rows.ids[rhs]; });

        for (size_t i = 1; i < size; ++i)
            if (rows.ids[order[i - 1]] == rows.ids[order[i]])
                throw Exception(ErrorCodes::BAD_ARGUMENTS, "Function {}: id {} is not unique", name, rows.ids[order[i]]);

        /// From here on, nodes are identified by their positions in `order`.
        constexpr size_t none = std::numeric_limits<size_t>::max();
        VectorWithMemoryTracking<size_t> first_child(size, none);
        VectorWithMemoryTracking<size_t> next_sibling(size, none);
        size_t root = none;

        /// Going backwards, so that every child is put before the ones with greater ids.
        for (size_t i = size; i-- > 0;)
        {
            const size_t row = order[i];
            if (rows.parents.isNullAt(row))
            {
                if (root != none)
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "Function {}: there must be exactly one node without a parent, but both {} and {} do not have it",
                        name, rows.ids[row], rows.ids[order[root]]);
                root = i;
                continue;
            }

            const UInt64 parent_id = rows.parents.getNestedColumn().getUInt(row);
            const auto parent = std::lower_bound(order.begin(), order.end(), parent_id,
                [&](size_t lhs, UInt64 rhs) { return rows.ids[lhs] < rhs; });
            if (parent == order.end() || rows.ids[*parent] != parent_id)
                throw Exception(ErrorCodes::BAD_ARGUMENTS,
                    "Function {}: there is no node with id {}, which is the parent of the node {}", name, parent_id, rows.ids[row]);

            const size_t parent_index = parent - order.begin();
            next_sibling[i] = first_child[parent_index];
            first_child[parent_index] = i;
        }

        if (root == none)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Function {}: there is no node without a parent", name);

        /// The last non-empty text and where it comes from.
        std::string_view last;
        size_t last_node = none;
        auto last_role = SyntaxTreeTextRole::Relation;

        auto append = [&](const ColumnString & column, size_t node, bool is_relation)
        {
            const std::string_view data = column.getDataAt(order[node]);
            budget.charge(data.size());
            if (data.empty())
                return;

            if (!last.empty())
            {
                const char before_last = text.size() > last.size() ? text[text.size() - last.size() - 1] : '\0';
                text.append(getSyntaxTreeSeparator(before_last, last, last_role, data, is_relation));
            }
            text.append(data);

            last = data;
            last_node = node;
            last_role = is_relation ? SyntaxTreeTextRole::Relation : SyntaxTreeTextRole::OpenValue;
        };

        /// Not recursive: the depth of the tree is up to the user.
        size_t rendered = 1;
        VectorWithMemoryTracking<size_t> path{root};
        append(rows.values, root, false);
        size_t next = first_child[root];
        while (!path.empty())
        {
            if (next != none)
            {
                ++rendered;
                path.push_back(next);
                append(rows.values, next, false);
                next = first_child[next];
                continue;
            }

            const size_t finished = path.back();
            path.pop_back();
            if (last_node == finished && last_role == SyntaxTreeTextRole::OpenValue)
                last_role = SyntaxTreeTextRole::FinishedValue;

            next = next_sibling[finished];
            if (next != none)
                append(rows.relations, path.back(), true);
        }

        /// Every node has a parent or is the root, so the unreachable ones are in cycles or below them.
        if (rendered != size)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Function {}: the parents of some nodes form a cycle", name);
    }
};

}

REGISTER_FUNCTION(ParseSQL)
{
    factory.registerFunction<FunctionParseSQL>(FunctionDocumentation{
        .description = R"(
Parses an SQL query and returns its syntax tree as an array of nodes.
The nodes are the same as the rows of the table function [`parse_sql`](/reference/functions/table-functions/parse_sql), see the description of the tree there.

Everything except the whitespace between the nodes is preserved, including comments and the case of keywords, and [`sql_to_str`](#sql_to_str) renders the tree back.
Throws an exception if the query cannot be parsed.
)",
        .syntax = "parse_sql(query)",
        .arguments = {{"query", "The SQL query to parse.", {"String", "Nullable(String)"}}},
        .returned_value = {
            "An array of the nodes of the tree, ordered by `id`. It is empty if the query is `NULL`.",
            {"Array(Tuple(id UInt64, val String, parent Nullable(UInt64), relation String, literal_type Nullable(String)))"}},
        .examples = {{
            "simple",
            "SELECT parse_sql('SELECT 1 UNION ALL SELECT 2')",
            "[(1,'',NULL,'UNION ALL',NULL),(2,'SELECT',1,'',NULL),(3,'1',2,'','UInt8'),(4,'SELECT',1,'',NULL),(5,'2',4,'','UInt8')]"}},
        .introduced_in = {27, 1},
        .category = FunctionDocumentation::Category::Other,
    });
}

REGISTER_FUNCTION(SQLToStr)
{
    factory.registerFunction<FunctionSQLToStr>(FunctionDocumentation{
        .description = R"(
Renders a syntax tree produced by [`parse_sql`](#parse_sql) back to the text of the query.

The text of a node is its `val` followed by the texts of its children in the order of `id`, with `relation` between every two of them.
Whitespace is added where it is needed, in a style close to that of `formatQuerySingleLine`, unless there is already whitespace at the edge of `val` or `relation`.
The result always has the same tokens as the parsed query, and `sql_to_str(parse_sql(query)) = query` if the query is already written in this style, without redundant whitespace.

The result is the text of the only node without a parent. The order of the nodes in the array does not matter, and the result is not checked to be a valid query.

Throws an exception if the nodes do not form a tree. An empty array is rendered as an empty string.

To render the rows of the table function [`parse_sql`](/reference/functions/table-functions/parse_sql), collect them with `groupArray`.
)",
        .syntax = "sql_to_str(nodes)",
        .arguments = {{
            "nodes",
            "Nodes of the tree. The elements of the tuples are matched by position. `literal_type` is not used and can be omitted.",
            {"Array(Tuple(id UInt64, val String, parent Nullable(UInt64), relation String))",
             "Array(Tuple(id UInt64, val String, parent Nullable(UInt64), relation String, literal_type Nullable(String)))"}}},
        .returned_value = {"The text of the query.", {"String"}},
        .examples = {
            {"round trip", "SELECT sql_to_str(parse_sql('SELECT  a,b   FROM t -- comment'))", "SELECT a, b FROM t -- comment"},
            {"changing a query",
             "SELECT sql_to_str(groupArray((id, val, parent, if(relation = 'UNION ALL', 'UNION DISTINCT', relation)))) FROM parse_sql('SELECT 1 UNION ALL SELECT 2')",
             "SELECT 1 UNION DISTINCT SELECT 2"}},
        .introduced_in = {27, 1},
        .category = FunctionDocumentation::Category::Other,
    });
}

}
