#pragma once

#include <Common/FieldVisitorToString.h>
#include <Parsers/SecretArguments.h>
#include <Analyzer/ConstantNode.h>
#include <Analyzer/FunctionNode.h>
#include <Analyzer/TableFunctionNode.h>
#include <Analyzer/IdentifierNode.h>


namespace DB
{

template <typename FunctionNodeType>
inline String getFunctionNameImpl(const FunctionNodeType *);

template <>
inline String getFunctionNameImpl<FunctionNode>(const FunctionNode * function)
{
    return function->getFunctionName();
}

template <>
inline String getFunctionNameImpl<TableFunctionNode>(const TableFunctionNode * function)
{
    return function->getTableFunctionName();
}

template <typename FunctionNodeType>
class FunctionTreeNodeImpl : public AbstractFunction
{
public:
    class ArgumentTreeNode : public Argument
    {
    public:
        explicit ArgumentTreeNode(const IQueryTreeNode * argument_) : argument(argument_) {}
        [[nodiscard]] std::unique_ptr<AbstractFunction> getFunction() const override
        {
            if (const auto * f = argument->as<FunctionNode>())
                return std::make_unique<FunctionTreeNodeImpl<FunctionNode>>(*f);
            return nullptr;
        }
        [[nodiscard]] bool isIdentifier() const override { return argument->as<IdentifierNode>(); }
        bool tryGetString(String * res, bool allow_identifier) const override
        {
            if (const auto * literal = argument->as<ConstantNode>())
            {
                if (literal->getValue().getType() != Field::Types::String)
                    return false;
                if (res)
                    *res = literal->getValue().safeGet<String>();
                return true;
            }

            if (allow_identifier)
            {
                if (const auto * id = argument->as<IdentifierNode>())
                {
                    if (res)
                        *res = id->getIdentifier().getFullName();
                    return true;
                }
            }

            return false;
        }
        bool tryGetLiteralText(String * res) const override
        {
            const auto * literal = argument->as<ConstantNode>();
            if (!literal)
                return false;
            if (res)
                *res = applyVisitor(FieldVisitorToString(), literal->getValue());
            return true;
        }
    private:
        const IQueryTreeNode * argument = nullptr;
    };

    class ArgumentsTreeNode : public Arguments
    {
    public:
        explicit ArgumentsTreeNode(const QueryTreeNodes * arguments_) : arguments(arguments_) {}
        [[nodiscard]] size_t size() const override { return arguments ? arguments->size() : 0; }
        [[nodiscard]] std::unique_ptr<Argument> at(size_t n) const override { return std::make_unique<ArgumentTreeNode>(arguments->at(n).get()); }
    private:
        const QueryTreeNodes * arguments = nullptr;
    };

    explicit FunctionTreeNodeImpl(const FunctionNodeType & function_) : function(&function_)
    {
        if (const auto & nodes = function->getArguments().getNodes(); !nodes.empty())
            arguments = std::make_unique<ArgumentsTreeNode>(&nodes);
    }
    [[nodiscard]] String name() const override { return getFunctionNameImpl(function); }
private:
    const FunctionNodeType * function = nullptr;
};

/// Finds the secret arguments of a function or a table function of the query tree.
SecretArgumentsResult findSecretArguments(const FunctionNode & function);
SecretArgumentsResult findSecretArguments(const TableFunctionNode & function);

/// Visits the secret value slots selected by a finder result in a resolved argument list, for the
/// query-tree surfaces (`EXPLAIN QUERY TREE`, projection names): the span members, the individually
/// masked arguments (whole, unless masked as a named `key = value`) and the arguments
/// with a partial replacement (for a `key = value` argument, its value; a tree dump cannot represent
/// partial masking, so the whole value is masked: fail closed), and the values of the nested secret
/// maps (`headers(..)` / `extra_credentials(..)`; a malformed child is visited whole). The callback
/// receives the top-level argument index and a mutable reference to each secret value node, so it can
/// mask a constant in place or replace a non-constant node entirely (the parsers accept identifiers
/// and expressions as values, which have no display mask of their own).
void forEachSecretArgumentNode(
    QueryTreeNodes & arguments,
    SecretArgumentsResult & secret_arguments,
    const auto & on_secret)
{
        /// The secret value of a `key = value` argument is its second child; anything else carries the
        /// secret in the node itself.
        constexpr auto secretValueSlot = [](QueryTreeNodePtr & node) -> QueryTreeNodePtr &
        {
            if (auto * function_node = node->as<FunctionNode>();
                function_node && function_node->getFunctionName() == "equals" && function_node->getArguments().getNodes().size() == 2)
                return function_node->getArguments().getNodes()[1];
            return node;
        };

        /// Whether a nested secret map child is a `key = value` node whose value stays visible when the
        /// map is masked: its key is one of `visible_keys`.
        constexpr auto isNonSecretMapChild = [](const VectorWithMemoryTracking<std::string> & visible_keys, const QueryTreeNodePtr & node)
        {
            const auto * function_node = node->as<FunctionNode>();
            if (!function_node || function_node->getFunctionName() != "equals" || function_node->getArguments().getNodes().size() != 2)
                return false;
            /// Keep the value visible only when it is a plain literal or identifier; a non-literal value
            /// (e.g. `role_arn = headers('Authorization' = '...')`) can hide a nested secret, so fail closed.
            const auto & value_node = function_node->getArguments().getNodes()[1];
            if (!value_node->as<ConstantNode>() && !value_node->as<IdentifierNode>())
                return false;
            const auto & key_node = function_node->getArguments().getNodes()[0];
            if (const auto * key_constant = key_node->as<ConstantNode>())
                return key_constant->getValue().getType() == Field::Types::String
                    && std::ranges::contains(visible_keys, key_constant->getValue().safeGet<String>());
            if (const auto * key_identifier = key_node->as<IdentifierNode>())
                return std::ranges::contains(visible_keys, key_identifier->getIdentifier().getFullName());
            return false;
        };
        for (size_t n = 0; n < arguments.size(); ++n)
        {
            auto * function_node = arguments[n]->as<FunctionNode>();
            const auto nested_map
                = function_node ? secret_arguments.nested_maps.find(function_node->getFunctionName()) : secret_arguments.nested_maps.end();
            if (nested_map != secret_arguments.nested_maps.end())
            {
                for (auto & inner : function_node->getArguments().getNodes())
                {
                    if (!isNonSecretMapChild(nested_map->second, inner))
                        on_secret(n, secretValueSlot(inner));
                }
                continue;
            }

            if (const auto masked = secret_arguments.masked_arguments.find(n); masked != secret_arguments.masked_arguments.end())
            {
                on_secret(n, masked->second ? secretValueSlot(arguments[n]) : arguments[n]);
                continue;
            }

            const bool in_span = secret_arguments.start <= n && n < secret_arguments.start + secret_arguments.count;
            if (in_span || secret_arguments.replaced_arguments.contains(n))
                on_secret(n, secretValueSlot(arguments[n]));
        }
    }

}
