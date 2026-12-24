#include <Analyzer/Passes/FunctionOptimizationPass.h>

#include <AggregateFunctions/AggregateFunctionFactory.h>
#include <Analyzer/InDepthQueryTreeVisitor.h>
#include <Analyzer/ConstantNode.h>
#include <Analyzer/FunctionNode.h>
#include <Analyzer/Utils.h>
#include <Core/Settings.h>
#include <Core/ShortCircuitFunctionEvaluation.h>
#include <DataTypes/DataTypesNumber.h>
#include <DataTypes/IDataType.h>
#include <Functions/FunctionFactory.h>
#include <DataTypes/DataTypeLowCardinality.h>
#include <DataTypes/DataTypeNullable.h>
#include <DataTypes/DataTypeAggregateFunction.h>
#include <DataTypes/DataTypeCustomSimpleAggregateFunction.h>
#include <Common/OptimizedRegularExpression.h>
#include <Common/StringUtils.h>
#include <Interpreters/Context.h>


namespace DB
{
namespace Setting
{
    extern const SettingsBool aggregate_functions_null_for_empty;
    extern const SettingsBool optimize_rewrite_sum_if_to_count_if;
    extern const SettingsBool optimize_rewrite_regexp_functions;
    extern const SettingsBool optimize_empty_string_comparisons;
    extern const SettingsBool optimize_rewrite_aggregate_function_with_if;
    extern const SettingsShortCircuitFunctionEvaluation short_circuit_function_evaluation;
}

namespace
{
/// An aggregate preserves NULL payload rows when its null handling keeps them instead of skipping
/// them: rewriting f(if(cond, x, NULL)) -> fIf(x, cond) drops those rows and is only valid for
/// NULL-skipping aggregates. The *_respect_nulls family keeps them and signals this by returning
/// itself from getOwnNullAdapter (the Null combinator's "do not wrap me, I keep NULL rows"
/// contract). NULL-skipping aggregates return a wrapping adapter or nullptr.
bool aggregateFunctionPreservesNullPayload(const AggregateFunctionPtr & function)
{
    if (!function)
        return false;

    /// Look through combinators (-OrNull / -OrDefault / -Distinct / -State / ...): they inherit
    /// NULL-row handling from the function they wrap, so only the wrapped leaf can belong to the
    /// *_respect_nulls family. Without this, first_value_respect_nullsOrNull(...) would be rewritten.
    if (auto nested = function->getNestedFunction())
        return aggregateFunctionPreservesNullPayload(nested);

    /// The *_respect_nulls family is unary; a nullary aggregate (count()) cannot belong to it.
    const auto & argument_types = function->getArgumentTypes();
    if (argument_types.size() != 1)
        return false;

    /// canContainNull() (not isNullable()): Variant/Dynamic carry NULL via a discriminator without
    /// being wrapped in Nullable, so makeNullableSafe() leaves them unchanged. The rewrite is safe
    /// only when the argument cannot hold a NULL payload.
    if (!canContainNull(*argument_types[0]))
        return false;

    /// Probe with a Nullable argument, exactly as the Null combinator consults getOwnNullAdapter.
    /// count's adapter (AggregateFunctionCountNotNullUnary) rejects a non-Nullable argument, and
    /// Variant/Dynamic cannot be wrapped in Nullable, so fall back to a plain Nullable stand-in. The
    /// respect_nulls adapters ignore the argument and count only checks isNullable(), so the
    /// substitution does not change which adapter is returned.
    auto nullable_argument_type = makeNullableSafe(argument_types[0]);
    if (!nullable_argument_type->isNullable())
        nullable_argument_type = makeNullable(make_intrusive<DataTypeUInt8>());

    AggregateFunctionProperties properties;
    return function->getOwnNullAdapter(function, {nullable_argument_type}, function->getParameters(), properties) == function;
}

/// A branch of `if` runs only on the rows its condition selects when lazy execution picks it up.
/// A nested short-circuit mask is not assumed to protect the rows the outer condition excluded, so
/// the walk continues through it.
bool branchCanBeSkippedByShortCircuit(const QueryTreeNodePtr & branch, bool every_function_is_lazy)
{
    std::vector<const IQueryTreeNode *> nodes_to_process;
    nodes_to_process.push_back(branch.get());

    while (!nodes_to_process.empty())
    {
        const auto * node = nodes_to_process.back();
        nodes_to_process.pop_back();

        /// A constant is already evaluated when the query tree is built, so it cannot throw per row.
        if (node->as<ConstantNode>())
            continue;

        /// A table expression or a subquery in an argument slot is evaluated in its own scope, as a
        /// set or a scalar, so lazy execution of this expression never reaches inside it.
        switch (node->getNodeType())
        {
            case QueryTreeNodeType::TABLE:
            case QueryTreeNodeType::TABLE_FUNCTION:
            case QueryTreeNodeType::QUERY:
            case QueryTreeNodeType::UNION:
                continue;
            default:
                break;
        }

        if (const auto * function_node = node->as<FunctionNode>())
        {
            if (auto function_base = function_node->getFunction())
            {
                if (every_function_is_lazy)
                    return true;

                /// getArgumentColumns describes each slot the way the resolver did, so the `in`
                /// right-hand side is reported as a set instead of being asked for a result type.
                const auto argument_columns = function_node->getArgumentColumns();
                DataTypesWithConstInfo argument_types;
                argument_types.reserve(argument_columns.size());
                for (const auto & argument_column : argument_columns)
                    argument_types.push_back({argument_column.type, argument_column.column != nullptr});

                if (function_base->isSuitableForShortCircuitArgumentsExecution(argument_types))
                    return true;
            }
        }

        for (const auto & child : node->getChildren())
            if (child)
                nodes_to_process.push_back(child.get());
    }

    return false;
}

class FunctionOptimizationPassVisitor : public InDepthQueryTreeVisitorWithContext<FunctionOptimizationPassVisitor>
{
public:
    using Base = InDepthQueryTreeVisitorWithContext<FunctionOptimizationPassVisitor>;
    using Base::Base;

    void enterImpl(QueryTreeNodePtr & node)
    {
        if (!node->as<FunctionNode>())
            return;
        if (getSettings()[Setting::optimize_rewrite_sum_if_to_count_if])
            try_optimize_sum_to_count_if(node);
        if (auto * fn = node->as<FunctionNode>(); fn && getSettings()[Setting::optimize_rewrite_regexp_functions])
            try_optimize_regex(*fn);
        if (getSettings()[Setting::optimize_empty_string_comparisons])
            try_optimize_empty_string_comparisons(node);
        if (getSettings()[Setting::optimize_rewrite_aggregate_function_with_if])
            try_optimize_aggregate_function_with_if(node);
    }

private:

    void try_optimize_regex(FunctionNode & function_node) const
    {
        if (!function_node.isOrdinaryCall() || !isString(removeNullable(function_node.getResultType())))
            return;

        /// If a regular expression without alternatives starts with a ^ that has to match or ends with an unescaped $, rewrite
        /// replaceRegexpAll with replaceRegexpOne.
        if (function_node.getFunctionName() == "replaceRegexpAll" || Poco::toLower(function_node.getFunctionName()) == "regexp_replace")
            handleReplaceRegexpAll(function_node);

        /// If an extract function has a regexp with some subpatterns and the regexp ends with an
        /// unescaped .*$, remove this suffix.
        if (function_node.getFunctionName() == "extract")
            handleExtract(function_node);
    }

    void try_optimize_empty_string_comparisons(QueryTreeNodePtr & node) const
    {
        auto * function_node = node->as<FunctionNode>();
        if (!function_node)
            return;
        const String & func_name = function_node->getFunctionName();
        if (func_name != "equals" && func_name != "notEquals")
            return;

        const auto & args = function_node->getArguments().getNodes();
        if (args.size() != 2)
            return;

        // Identify which argument is the empty string literal
        int const_idx = -1;

        for (size_t i = 0; i < 2; ++i)
        {
            if (const auto * constant_node = args[i]->as<ConstantNode>())
            {
                if (isStringOrFixedString(constant_node->getResultType()))
                {
                    const Field & val = constant_node->getValue();
                    if (val.getType() == Field::Types::String && val.safeGet<String>().empty())
                    {
                        const_idx = static_cast<int>(i);
                        break;
                    }
                }
            }
        }

        if (const_idx == -1)
            return;

        size_t expr_idx = 1 - const_idx;
        const auto & expr_node = args[expr_idx];

        /// For Nullable, both the comparison and the function return NULL for NULL.
        /// Only Nullable(String) is supported, because `empty` and `notEmpty` of Nullable(FixedString)
        /// are neither read from a subcolumn nor analyzed by the primary key.
        /// For the same reason, LowCardinality is supported only over String and Nullable(String).
        const auto expr_type = expr_node->getResultType();
        if (!expr_type)
            return;

        if (expr_type->lowCardinality())
        {
            if (!isString(removeNullable(removeLowCardinality(expr_type))))
                return;
        }
        else if (expr_type->isNullable() ? !isString(removeNullable(expr_type)) : !isStringOrFixedString(expr_type))
            return;

        const String replacement_func = func_name == "equals" ? "empty" : "notEmpty";

        auto replacement_node = std::make_shared<FunctionNode>(replacement_func);
        replacement_node->getArguments().getNodes().push_back(expr_node);

        resolveOrdinaryFunctionNodeByName(*replacement_node, replacement_func, getContext());

        node = std::move(replacement_node);
    }

    void try_optimize_aggregate_function_with_if(QueryTreeNodePtr & node) const
    {
        auto * function_node = node->as<FunctionNode>();
        if (!function_node || !function_node->isAggregationCall())
            return;

        auto lower_name = Poco::toLower(function_node->getFunctionName());
        if (lower_name.ends_with("if"))
            return;

        const auto & function_arguments_nodes = function_node->getArguments().getNodes();
        if (function_arguments_nodes.size() != 1)
            return;

        auto * if_node = function_arguments_nodes[0]->as<FunctionNode>();
        if (!if_node || if_node->getFunctionName() != "if")
            return;

        /// The rewrite f(if(cond, x, NULL)) -> fIf(x, cond) turns the NULL branch into rows the -If
        /// condition skips, which is only valid when that NULL is a Nullable NULL the aggregate's null
        /// handling discards. Variant and Dynamic absorb the NULL as a discriminator value (a real
        /// payload row), so even NULL-skipping aggregates like count and any still process it; dropping
        /// it via the condition changes the result (count(if(number = 0, NULL, number::Variant(...)))
        /// goes from 4 to 3). Skip the rewrite whenever the if result can contain NULL but is not
        /// Nullable, regardless of the aggregate.
        auto if_result_type = if_node->getResultType();
        if (canContainNull(*if_result_type) && !isNullableOrLowCardinalityNullable(if_result_type))
            return;

        /// Do not rewrite aggregates that preserve NULL payload rows (the *_respect_nulls family,
        /// directly or wrapped in a combinator): the -If form drops those rows and changes the result.
        if (aggregateFunctionPreservesNullPayload(function_node->getAggregateFunction()))
            return;

        FunctionNodePtr replaced_node;

        auto if_arguments_nodes = if_node->getArguments().getNodes();
        auto * first_const_node = if_arguments_nodes[1]->as<ConstantNode>();
        auto * second_const_node = if_arguments_nodes[2]->as<ConstantNode>();

        const auto short_circuit = getSettings()[Setting::short_circuit_function_evaluation];
        if (short_circuit != ShortCircuitFunctionEvaluation::DISABLE && (second_const_node || first_const_node))
        {
            /// The -If combinator evaluates its argument for every row, so lifting a branch that lazy
            /// execution would have skipped makes a throwing expression run on the rows the condition
            /// excluded.
            const auto & lifted_branch = second_const_node ? if_arguments_nodes[1] : if_arguments_nodes[2];
            if (branchCanBeSkippedByShortCircuit(lifted_branch, short_circuit == ShortCircuitFunctionEvaluation::FORCE_ENABLE))
                return;
        }

        if (second_const_node)
        {
            const auto & second_const_value = second_const_node->getValue();
            if (second_const_value.isNull()
                || (lower_name == "sum" && isInt64OrUInt64FieldType(second_const_value.getType()) && second_const_value.safeGet<UInt64>() == 0
                    && !if_node->getResultType()->isNullable()))
            {
                /// avg(if(cond, a, null)) -> avgIf(a::ResultTypeIf, cond)
                /// avg(if(cond, nullable_a, null)) -> avgIf(nullable_a, cond)
                /// sum(if(cond, a, 0)) -> sumIf(a, cond)
                /// sum(if(cond, nullable_a, 0)) **is not** equivalent to sumIfOrNull(cond, nullable_a) as
                ///     it changes the output when no rows pass the condition (from 0 to NULL)

                QueryTreeNodes new_arguments{2};

                /// We need to preserve the output type from if(). Notice that the return type of count() is the same either way
                if (!isSameType(*if_arguments_nodes[1]->getResultType(), *if_node->getResultType()) && lower_name != "count")
                {
                    /// For constant arguments, directly convert to Nullable instead of
                    /// wrapping in _CAST. This avoids column name mismatches in distributed
                    /// queries where the _CAST FunctionNode (on initiator) vs folded
                    /// ConstantNode (on remote) produce different type annotations.
                    if (const auto * constant = if_arguments_nodes[1]->as<ConstantNode>())
                    {
                        auto converted = if_arguments_nodes[1]->clone();
                        /// `if` gives a `SimpleAggregateFunction` its storage type, which has the same column.
                        if (auto storage_type = removeSimpleAggregateFunction(constant->getResultType()); storage_type != constant->getResultType())
                            converted = std::make_shared<ConstantNode>(
                                ConstantValue(constant->getColumn(), storage_type), constant->getSourceExpression(), constant->isDeterministic());
                        converted->as<ConstantNode &>().convertToNullable();
                        new_arguments[0] = std::move(converted);
                    }
                    else
                    {
                        new_arguments[0] = createCastFunction(std::move(if_arguments_nodes[1]), if_node->getResultType(), getContext());
                    }
                }
                else
                    new_arguments[0] = std::move(if_arguments_nodes[1]);

                new_arguments[1] = std::move(if_arguments_nodes[0]);

                replaced_node = std::make_shared<FunctionNode>(function_node->getFunctionName() + "If");
                replaced_node->getArguments().getNodes() = std::move(new_arguments);
                replaced_node->getParameters().getNodes() = function_node->getParameters().getNodes();
                resolveAggregateFunctionNodeByName(*replaced_node, replaced_node->getFunctionName());
            }
        }
        else if (first_const_node)
        {
            /// This direction has to negate the condition, and `not(NULL)` is `NULL`: the `-If`
            /// combinator then skips a row that `if(NULL, const, x)` sends down the else branch, so
            /// the row silently leaves the aggregate. `SumIfToCountIfPass` refuses a `Nullable`
            /// condition in its own negated direction for the same reason.
            if (isNullableOrLowCardinalityNullable(if_arguments_nodes[0]->getResultType()))
                return;

            const auto & first_const_value = first_const_node->getValue();
            if (first_const_value.isNull()
                || (lower_name == "sum" && isInt64OrUInt64FieldType(first_const_value.getType()) && first_const_value.safeGet<UInt64>() == 0
                    && !if_node->getResultType()->isNullable()))
            {
                /// avg(if(cond, null, a) -> avgIf(a::ResultTypeIf, !cond))
                /// sum(if(cond, 0, a) -> sumIf(a, !cond))
                /// sum(if(cond, 0, nullable_a) **is not** sumIf(a, !cond)) -> Same as above

                QueryTreeNodes new_arguments{2};

                /// We need to preserve the output type from if(). Notice that the return type of count() is the same either way
                if (!isSameType(*if_arguments_nodes[2]->getResultType(), *if_node->getResultType()) && lower_name != "count")
                {
                    if (if_arguments_nodes[2]->as<ConstantNode>())
                    {
                        auto converted = if_arguments_nodes[2]->clone();
                        converted->as<ConstantNode &>().convertToNullable();
                        new_arguments[0] = std::move(converted);
                    }
                    else
                    {
                        new_arguments[0] = createCastFunction(std::move(if_arguments_nodes[2]), if_node->getResultType(), getContext());
                    }
                }
                else
                    new_arguments[0] = std::move(if_arguments_nodes[2]);

                auto not_function = std::make_shared<FunctionNode>("not");
                not_function->markAsOperator();
                auto & not_function_arguments = not_function->getArguments().getNodes();
                not_function_arguments.push_back(std::move(if_arguments_nodes[0]));
                not_function->resolveAsFunction(
                    FunctionFactory::instance().get("not", getContext())->build(not_function->getArgumentColumns()));
                new_arguments[1] = std::move(not_function);

                replaced_node = std::make_shared<FunctionNode>(function_node->getFunctionName() + "If");
                replaced_node->getArguments().getNodes() = std::move(new_arguments);
                replaced_node->getParameters().getNodes() = function_node->getParameters().getNodes();
                resolveAggregateFunctionNodeByName(*replaced_node, replaced_node->getFunctionName());
            }
        }

        if (!replaced_node)
            return;

        auto prev_type = function_node->getResultType();
        auto curr_type = replaced_node->getResultType();
        if (!prev_type->equals(*curr_type))
            return;

        /// Just in case, CAST compatible aggregate function states.
        if (WhichDataType(prev_type).isAggregateFunction() && !DataTypeAggregateFunction::strictEquals(prev_type, curr_type))
            node = createCastFunction(std::move(replaced_node), prev_type, getContext());
        else
            node = std::move(replaced_node);
    }

    void try_optimize_sum_to_count_if(QueryTreeNodePtr &node) const
    {
        auto * function_node = node->as<FunctionNode>();
        if (!function_node || !function_node->isAggregationCall()
            || !function_node->getResultType()->equals(DataTypeUInt64()))
            return;

        const auto & function_name = function_node->getFunctionName();
        auto lower_function_name = Poco::toLower(function_name);

        /// sumIf, SumIf or sUMIf are valid function names, but sumIF or sumiF are not
        if (lower_function_name != "sum" && (lower_function_name != "sumif" || !function_name.ends_with("If")))
            return;

        const auto & function_node_arguments_nodes = function_node->getArguments().getNodes();

        /// Rewrite `sumIf(1, cond)` into `countIf(cond)`
        if (lower_function_name == "sumif")
        {
            if (function_node_arguments_nodes.size() != 2)
                return;

            const auto * constant_node = function_node_arguments_nodes[0]->as<ConstantNode>();
            if (!constant_node)
                return;

            if (auto constant_type = constant_node->getResultType(); !isNativeInteger(constant_type))
                return;

            const auto & constant_value_literal = constant_node->getValue();
            if (getSettings()[Setting::aggregate_functions_null_for_empty])
                return;

            /// Rewrite `sumIf(1, cond)` into `countIf(cond)` and `sumIf(123, cond)` into `123 * countIf(cond)`
            node = createCountIf(function_node_arguments_nodes[1], function_node_arguments_nodes[0], constant_value_literal.safeGet<UInt64>());
            return;
        }

        /** Rewrite `sum(if(cond, 1, 0))` into `countIf(cond)`.
          * Rewrite `sum(if(cond, 0, 1))` into `countIf(not(cond))`.
          */
        if (function_node_arguments_nodes.size() != 1)
            return;

        const auto & nested_argument = function_node_arguments_nodes[0];
        auto * nested_function = nested_argument->as<FunctionNode>();
        if (!nested_function || nested_function->getFunctionName() != "if")
            return;

        const auto nested_if_function_arguments_nodes = nested_function->getArguments().getNodes();
        if (nested_if_function_arguments_nodes.size() != 3)
            return;

        const auto & cond_argument = nested_if_function_arguments_nodes[0];
        const auto * if_true_condition_constant_node = nested_if_function_arguments_nodes[1]->as<ConstantNode>();
        const auto * if_false_condition_constant_node = nested_if_function_arguments_nodes[2]->as<ConstantNode>();

        if (!if_true_condition_constant_node || !if_false_condition_constant_node)
            return;

        if (auto constant_type = if_true_condition_constant_node->getResultType(); !isNativeInteger(constant_type))
            return;

        if (auto constant_type = if_false_condition_constant_node->getResultType(); !isNativeInteger(constant_type))
            return;

        const auto & if_true_condition_constant_value_literal = if_true_condition_constant_node->getValue();
        const auto & if_false_condition_constant_value_literal = if_false_condition_constant_node->getValue();

        auto if_true_condition_value = if_true_condition_constant_value_literal.safeGet<UInt64>();
        auto if_false_condition_value = if_false_condition_constant_value_literal.safeGet<UInt64>();

        if (if_false_condition_value == 0)
        {
            /// Rewrite `sum(if(cond, 1, 0))` into `countIf(cond)` and `sum(if(cond, 123, 0))` into `123 * countIf(cond)`.
            node = createCountIf(nested_if_function_arguments_nodes[0], nested_if_function_arguments_nodes[1], if_true_condition_value);
            return;
        }

        if (if_true_condition_value == 0 && !isNullableOrLowCardinalityNullable(cond_argument->getResultType()))
        {
            /// Rewrite `sum(if(cond, 0, 1))` into `countIf(not(cond))` only if the condition cannot be NULL
            auto not_function = std::make_shared<FunctionNode>("not");
            not_function->markAsOperator();

            auto & not_function_arguments = not_function->getArguments().getNodes();
            not_function_arguments.push_back(nested_if_function_arguments_nodes[0]);

            not_function->resolveAsFunction(FunctionFactory::instance().get("not", getContext())->build(not_function->getArgumentColumns()));

            node = createCountIf(std::move(not_function), nested_if_function_arguments_nodes[2], if_false_condition_value);
        }
    }

    [[nodiscard]] QueryTreeNodePtr getMultiplyFunction(QueryTreeNodePtr left, QueryTreeNodePtr right) const
    {
        auto multiply_function_node = std::make_shared<FunctionNode>("multiply");
        multiply_function_node->markAsOperator();
        auto & multiply_arguments_nodes = multiply_function_node->getArguments().getNodes();
        multiply_arguments_nodes.push_back(std::move(left));
        multiply_arguments_nodes.push_back(std::move(right));

        auto multiply_function_base = FunctionFactory::instance().get("multiply", getContext())->build(multiply_function_node->getArgumentColumns());
        multiply_function_node->resolveAsFunction(std::move(multiply_function_base));
        return std::move(multiply_function_node);
    }

    /// The visited node can be referenced from several places of the query tree, so it is replaced, not modified.
    [[nodiscard]] QueryTreeNodePtr createCountIf(QueryTreeNodePtr condition, QueryTreeNodePtr multiplier, UInt64 multiplier_value) const
    {
        auto count_if_node = std::make_shared<FunctionNode>("countIf");
        count_if_node->getArguments().getNodes().push_back(std::move(condition));
        resolveAggregateFunctionNodeByName(*count_if_node, "countIf");

        if (multiplier_value == 1)
            return count_if_node;

        return getMultiplyFunction(std::move(multiplier), std::move(count_if_node));
    }

    /// Returns true if the character at pos is unescaped
    static bool isUnescaped(const std::string & str, size_t pos)
    {
        if (pos == 0 || pos >= str.size())
            return true;

        size_t backslash_count = 0;
        for (ssize_t i = static_cast<ssize_t>(pos) - 1; i >= 0 && str[i] == '\\'; --i)
            ++backslash_count;

        return backslash_count % 2 == 0;
    }

    /// Whether the pattern turns the `m` (multiline) flag on with an inline group, `(?m)` or
    /// `(?im:...)`. The scope of such a group is not tracked - any occurrence is enough to decline.
    static bool enablesMultiline(const std::string & regexp)
    {
        for (size_t i = 0; i + 2 < regexp.size(); ++i)
        {
            if (regexp[i] != '(' || regexp[i + 1] != '?' || !isUnescaped(regexp, i))
                continue;

            /// re2 flags are `i`, `m`, `s` and `U`, and everything after a `-` is turned off.
            bool negated = false;
            for (size_t j = i + 2; j < regexp.size(); ++j)
            {
                const char flag = regexp[j];
                if (flag == '-')
                    negated = true;
                else if (flag == 'm' && !negated)
                    return true;
                else if (flag != 'i' && flag != 's' && flag != 'U' && flag != 'm')
                    break; /// Not a flag group, or its flag list has ended.
            }
        }
        return false;
    }

    /// One element of a regular expression, in as much detail as is needed to tell whether the
    /// pattern's tail can match the empty string.
    struct RegexpAtom
    {
        bool zero_width = false; /// An assertion such as `\b`: always matches the empty string and never consumes.
        bool nullable = false; /// Can match the empty string, e.g. `o*`, or is not understood well enough to tell.
        bool is_dollar = false; /// The element is a bare `$` anchor, not quantified and not quoted by `\Q...\E`.
        bool is_caret = false; /// The element is a `^` anchor, possibly quantified - see `nullable`.
    };

    /// The result of tokenizing a pattern that is not understood: a single element that can match
    /// the empty string, which only ever makes the caller decline the rewrite.
    static std::vector<RegexpAtom> giveUp()
    {
        return {RegexpAtom{.zero_width = false, .nullable = true}};
    }

    /// Whether the group that spans `[begin, end)` is an inline flag group, `(?i)`, rather than a
    /// capturing or a non-capturing one.
    static bool isInlineFlagGroup(const std::string & regexp, size_t begin, size_t end)
    {
        if (end - begin < 3 || regexp[begin + 1] != '?')
            return false;

        for (size_t i = begin + 2; i + 1 < end; ++i)
        {
            const char flag = regexp[i];
            if (flag != 'i' && flag != 'm' && flag != 's' && flag != 'U' && flag != '-')
                return false;
        }
        return true;
    }

    /// Whether a quantifier starts at `pos`.
    static bool isQuantifierAt(const std::string & regexp, size_t pos)
    {
        return pos < regexp.size() && (regexp[pos] == '*' || regexp[pos] == '?' || regexp[pos] == '+' || regexp[pos] == '{');
    }

    /// Split a pattern into its top-level elements. Deliberately conservative: an element that is
    /// not recognized, as well as anything that makes the shape of the pattern unclear, yields a
    /// single nullable atom, which only makes the caller decline the rewrite.
    static std::vector<RegexpAtom> tokenizeRegexp(const std::string & regexp)
    {
        std::vector<RegexpAtom> atoms;
        size_t i = 0;
        while (i < regexp.size())
        {
            RegexpAtom atom;
            const char c = regexp[i];

            if (c == '\\' && i + 1 < regexp.size() && regexp[i + 1] == 'Q')
            {
                /// `\Q...\E` quotes its body: every byte in it is a literal, including `$`, and an
                /// unterminated `\Q` quotes up to the end of the pattern. The body is a run of
                /// literals, so it consumes - unless it is empty, in which case the whole construct
                /// matches the empty string without consuming, exactly like an assertion.
                size_t j = i + 2;
                size_t body_size = 0;
                while (j < regexp.size())
                {
                    if (j + 1 < regexp.size() && regexp[j] == '\\' && regexp[j + 1] == 'E')
                    {
                        j += 2;
                        break;
                    }
                    ++body_size;
                    ++j;
                }
                atom.zero_width = body_size == 0;
                i = j;

                /// re2 pushes no element at all for an empty `\Q\E`, so a quantifier right after it
                /// binds to the previous element: `a\Q\E?$` is `a?$`. Such a pattern is not analyzed.
                if (atom.zero_width && isQuantifierAt(regexp, i))
                    return giveUp();
            }
            else if (c == '\\' && i + 1 < regexp.size() && regexp[i + 1] == 'E')
            {
                /// A `\E` without a matching `\Q`. re2 rejects such a pattern outright, so the query
                /// throws either way; zero-width is the conservative reading of it here.
                atom.zero_width = true;
                i += 2;
            }
            else if (c == '\\')
            {
                if (i + 1 >= regexp.size())
                    return giveUp(); /// A trailing backslash - the pattern is not even valid.

                /// re2's zero-width escapes. Everything else, such as `\d` or `\.`, consumes a character,
                /// but not every escape is two bytes long: `\x{41}`, `\x41`, `\p{Greek}`, `\pL` and the
                /// octal `\101` are single literals or classes that span more bytes. Reading only two
                /// would leave `{41}` to be mistaken for a repetition and `?` for its non-greedy modifier.
                const char escaped = regexp[i + 1];
                atom.zero_width = escaped == 'b' || escaped == 'B' || escaped == 'A' || escaped == 'z' || escaped == 'Z';
                i += 2;

                if (escaped == 'x')
                {
                    if (i < regexp.size() && regexp[i] == '{')
                    {
                        /// `\x{HHHH}`.
                        const size_t closing = regexp.find('}', i + 1);
                        if (closing == std::string::npos)
                            return giveUp(); /// Unterminated.
                        i = closing + 1;
                    }
                    else
                    {
                        /// `\xHH`.
                        if (i + 2 > regexp.size() || !isHexDigit(regexp[i]) || !isHexDigit(regexp[i + 1]))
                            return giveUp(); /// Not a valid escape, re2 rejects it anyway.
                        i += 2;
                    }
                }
                else if (escaped == 'p' || escaped == 'P')
                {
                    /// A Unicode class: `\pL` or `\p{Greek}`, with `\P` for the negation.
                    if (i >= regexp.size())
                        return giveUp();
                    if (regexp[i] == '{')
                    {
                        const size_t closing = regexp.find('}', i + 1);
                        if (closing == std::string::npos)
                            return giveUp(); /// Unterminated.
                        i = closing + 1;
                    }
                    else
                    {
                        ++i;
                    }
                }
                else if (escaped >= '0' && escaped <= '7')
                {
                    /// An octal character code of up to three digits.
                    size_t digits = 1;
                    while (digits < 3 && i < regexp.size() && regexp[i] >= '0' && regexp[i] <= '7')
                    {
                        ++digits;
                        ++i;
                    }
                }
            }
            else if (c == '^' || c == '$')
            {
                atom.zero_width = true;
                atom.is_dollar = c == '$';
                atom.is_caret = c == '^';
                ++i;
            }
            else if (c == '[')
            {
                /// A character class. `]` right after `[` or `[^` is a literal, not the terminator.
                size_t j = i + 1;
                if (j < regexp.size() && regexp[j] == '^')
                    ++j;
                if (j < regexp.size() && regexp[j] == ']')
                    ++j;
                while (j < regexp.size() && regexp[j] != ']')
                    j += regexp[j] == '\\' ? 2 : 1;
                if (j >= regexp.size())
                    return giveUp(); /// Unterminated.
                i = j + 1;
            }
            else if (c == '(')
            {
                /// A group. Its contents are not analyzed: an inline flag group is zero-width, and
                /// anything else is treated as nullable, because its body could be nullable in turn.
                size_t j = i + 1;
                size_t depth = 1;
                while (j < regexp.size() && depth > 0)
                {
                    if (regexp[j] == '\\')
                        ++j;
                    else if (regexp[j] == '(')
                        ++depth;
                    else if (regexp[j] == ')')
                        --depth;
                    ++j;
                }
                if (depth > 0)
                    return giveUp(); /// Unbalanced.
                atom.zero_width = isInlineFlagGroup(regexp, i, j);
                atom.nullable = !atom.zero_width;
                i = j;

                /// An inline flag group only changes the parser flags, and re2 pushes no element for
                /// it, so a quantifier right after it binds to the previous element: `a(?i)?$` is
                /// `a?$`. Such a pattern is not analyzed.
                if (atom.zero_width && isQuantifierAt(regexp, i))
                    return giveUp();
            }
            else if (c == '|' || c == ')' || c == '*' || c == '+' || c == '?' || c == '{')
            {
                /// An alternation, or a quantifier where an element was expected.
                return giveUp();
            }
            else
            {
                ++i; /// An ordinary character.
            }

            /// A quantifier binds to the element that has just been read. A quantified `$` is no
            /// longer an anchor that the pattern must end at, so it does not count as one.
            const size_t element_end = i;
            if (i < regexp.size() && (regexp[i] == '*' || regexp[i] == '?'))
            {
                atom.nullable = true;
                ++i;
            }
            else if (i < regexp.size() && regexp[i] == '+')
            {
                ++i; /// At least one repetition, so the atom keeps having to consume.
            }
            else if (i < regexp.size() && regexp[i] == '{')
            {
                /// `{n}`, `{n,}` or `{n,m}`: only a lower bound of zero makes the element nullable.
                size_t j = i + 1;
                size_t lower_bound = 0;
                bool has_digits = false;
                while (j < regexp.size() && isNumericASCII(regexp[j]))
                {
                    lower_bound = lower_bound * 10 + static_cast<size_t>(regexp[j] - '0');
                    has_digits = true;
                    ++j;
                }
                if (j < regexp.size() && regexp[j] == ',')
                {
                    ++j;
                    while (j < regexp.size() && isNumericASCII(regexp[j]))
                        ++j;
                }
                if (!has_digits || j >= regexp.size() || regexp[j] != '}')
                    return giveUp(); /// Not a repetition after all - re2 takes `{` literally here.
                if (lower_bound == 0)
                    atom.nullable = true;
                i = j + 1;
            }

            /// A quantifier can be made non-greedy, which does not change what it can match.
            if (i < regexp.size() && regexp[i] == '?')
                ++i;

            if (i != element_end)
                atom.is_dollar = false;

            atoms.push_back(atom);
        }
        return atoms;
    }

    /// Whether the pattern ends with a `$` anchor and has to consume a character before it, so that
    /// it can match at most once, at the end of the subject.
    /// A global replace resumes right after a match, so a pattern that can also match the empty
    /// string at the end of the subject matches there once more, which a single replace never does:
    /// `replaceRegexpAll('foo', 'o*$', 'Z')` is `fZZ`, while `replaceRegexpOne` gives `fZ`. Trailing
    /// zero-width assertions consume nothing and are looked through, so `a?\b$` is nullable just
    /// like `a?$`. A `$` that is quoted by `\Q...\E` or quantified is a literal, not an anchor.
    static bool endsWithRequiredDollarAnchor(const std::string & regexp)
    {
        auto atoms = tokenizeRegexp(regexp);

        if (atoms.empty() || !atoms.back().is_dollar)
            return false;

        /// Drop the trailing `$` together with every assertion in front of it.
        while (!atoms.empty() && atoms.back().zero_width)
            atoms.pop_back();

        if (atoms.empty())
            return false; /// Nothing but assertions, so the pattern matches the empty string.

        return !atoms.back().nullable;
    }

    /// Whether the pattern starts with a `^` that has to match, so that it can only match at offset 0.
    static bool startsWithCaretAnchor(const std::string & regexp)
    {
        const auto atoms = tokenizeRegexp(regexp);
        return !atoms.empty() && atoms.front().is_caret && !atoms.front().nullable;
    }

    /// Whether a `\Q` quoted section reaches the end of the pattern. re2 treats everything after
    /// `\Q` as literal text, up to a closing `\E` or the end of the pattern, so trailing `.*$` or
    /// `$` bytes inside such a section are ordinary characters and not regexp syntax: they neither
    /// anchor the match nor can be removed. The `extract` rewrite below decides from raw bytes
    /// whether the pattern ends with syntax, so it has to decline for such a pattern. (The
    /// `replaceRegexpAll` rewrite tokenizes the pattern instead and sees the quoted `$` for itself.)
    static bool endsInsideQuotedLiteral(const std::string & regexp)
    {
        size_t i = 0;
        while (i + 1 < regexp.size())
        {
            if (regexp[i] != '\\')
            {
                ++i;
                continue;
            }

            if (regexp[i + 1] != 'Q')
            {
                /// An ordinary escape sequence - both of its bytes are consumed, so that the
                /// second backslash of `\\Q` does not open a quoted section.
                i += 2;
                continue;
            }

            /// Inside a quoted section a backslash is a literal byte of its own, and only the
            /// exact two-byte sequence `\E` closes the section.
            i += 2;
            while (i + 1 < regexp.size() && !(regexp[i] == '\\' && regexp[i + 1] == 'E'))
                ++i;

            if (i + 1 >= regexp.size())
                return true;

            i += 2;
        }
        return false;
    }

    /// Whether the pattern turns the `s` (dot matches a newline) flag off with an inline group,
    /// `(?-s)` or `(?i-s:...)`. ClickHouse compiles regexp functions with `dot_nl` on, so `.`
    /// normally matches a newline and a trailing `.*$` never constrains the match; with the flag
    /// off it does. The scope of such a group is not tracked - any occurrence is enough to decline.
    static bool disablesDotAll(const std::string & regexp)
    {
        for (size_t i = 0; i + 2 < regexp.size(); ++i)
        {
            if (regexp[i] != '(' || regexp[i + 1] != '?')
                continue;

            /// re2 flags are `i`, `m`, `s` and `U`, and everything after a `-` is turned off.
            bool negated = false;
            for (size_t j = i + 2; j < regexp.size(); ++j)
            {
                const char flag = regexp[j];
                if (flag == '-')
                    negated = true;
                else if (flag == 's' && negated)
                    return true;
                else if (flag != 'i' && flag != 's' && flag != 'U' && flag != 'm')
                    break; /// Not a flag group, or its flag list has ended.
            }
        }
        return false;
    }

    bool handleReplaceRegexpAll(FunctionNode & function_node) const
    {
        const auto & function_node_arguments_nodes = function_node.getArguments().getNodes();
        if (function_node_arguments_nodes.size() != 3)
            return false;

        const auto * constant_node = function_node_arguments_nodes[1]->as<ConstantNode>();
        if (!constant_node)
            return false;

        if (!isString(constant_node->getResultType()))
            return false;

        String regexp = constant_node->getValue().safeGet<String>();
        if (regexp.empty())
            return false;

        /// A `^` at the very start cannot be quoted - a `\Q` would have to precede it - so unless a quantifier
        /// lets it repeat zero times, it is an anchor and the pattern can only match at offset 0. A pattern anchored only by
        /// a trailing `$` matches once at the end - if the `$` is an anchor rather than quoted or
        /// quantified text, and unless the pattern can also match the empty string there, in which
        /// case a global replace replaces twice: `replaceRegexpAll('foo', 'o*$', 'Z')` is `fZZ`,
        /// while `replaceRegexpOne` gives `fZ`.
        if (!startsWithCaretAnchor(regexp) && !endsWithRequiredDollarAnchor(regexp))
            return false;

        /// An inline `m` flag makes `^` and `$` match at every line boundary rather than only at the
        /// ends of the subject, so the pattern can match once per line and neither anchor proves a
        /// single match: `replaceRegexpAll` over `(?m)a$` replaces every line's `a`, while
        /// `replaceRegexpOne` replaces only the first line's.
        if (enablesMultiline(regexp))
            return false;

        /// Analyze the regular expression to detect presence of alternatives (e.g., 'a|b'). If any alternatives are
        /// found, return false to indicate the regexp is not suitable for optimization.
        RegexpAnalysisResult result = OptimizedRegularExpression::analyze(regexp);
        if (!result.alternatives.empty())
            return false;

        resolveOrdinaryFunctionNodeByName(function_node, "replaceRegexpOne", getContext());
        return true;
    }

    static void handleExtract(FunctionNode & function_node)
    {
        auto & function_node_arguments_nodes = function_node.getArguments().getNodes();
        if (function_node_arguments_nodes.size() != 2)
            return;

        const auto * constant_node = function_node_arguments_nodes[1]->as<ConstantNode>();
        if (!constant_node)
            return;

        if (auto constant_type = constant_node->getResultType(); !isString(constant_type))
            return;

        String regexp = constant_node->getValue().safeGet<String>();

        /// A NUL (`\0`) byte is an ordinary literal byte in the pattern (re2 is binary-safe), and the
        /// analyzer no longer stops at it, so captures placed after a NUL are now visible here. Be
        /// conservative and skip the rewrite for patterns containing a NUL, so that fix does not
        /// change `extract` results for such patterns.
        if (regexp.contains('\0'))
            return;

        RegexpAnalysisResult result = OptimizedRegularExpression::analyze(regexp);
        if (!result.has_capture)
            return;

        /// Every trailing `.*$` is removed, so a second visit of a node shared by several references
        /// changes nothing. Leftmost-first matching fixes where the match starts before the tail is
        /// considered, so dropping the tail cannot change what is captured.
        ///
        /// A leading greedy `^.*` must be left alone: it consumes as much as it can and then
        /// backtracks, so the capture binds at the *last* offset where the rest of the pattern
        /// matches, while the stripped pattern binds at the first one.
        /// `extract('a1b2c3', '^.*(\d)')` is `3` - the idiomatic "last digit" pattern - while
        /// `extract('a1b2c3', '(\d)')` is `1`.
        ///
        /// The tail is only free of consequences while `.` matches a newline. ClickHouse compiles
        /// regexp functions with `dot_nl` on, but an inline `(?-s)` turns it back off, and then
        /// `.*$` cannot cross a newline: it pins the match to the last line, and dropping it moves
        /// the capture to an earlier one.
        ///
        /// The tail also has to be regexp syntax rather than literal text: an unterminated `\Q`
        /// quotes it, and then `.*$` are three ordinary characters to match.
        ///
        /// For simplicity, this optimization ignores alternations.
        std::string_view stripped = regexp;
        while (stripped.ends_with(".*$") && isUnescaped(regexp, stripped.size() - 3))
            stripped.remove_suffix(3);

        if (stripped.size() != regexp.size() && !disablesDotAll(regexp) && !endsInsideQuotedLiteral(regexp))
            function_node_arguments_nodes[1] = std::make_shared<ConstantNode>(String(stripped));
    }
};

}

void FunctionOptimizationPass::run(QueryTreeNodePtr & query_tree_node, ContextPtr context)
{
    FunctionOptimizationPassVisitor visitor(context);
    visitor.visit(query_tree_node);
}

}
