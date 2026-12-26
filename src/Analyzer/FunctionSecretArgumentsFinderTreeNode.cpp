#include <Analyzer/FunctionSecretArgumentsFinderTreeNode.h>
#include <Interpreters/SecretArgumentsRegistry.h>

namespace DB
{

SecretArgumentsResult findSecretArguments(const FunctionNode & function)
{
    return SecretArgumentsRegistry::instance().find(ASTFunction::Kind::ORDINARY_FUNCTION, FunctionTreeNodeImpl<FunctionNode>(function));
}

SecretArgumentsResult findSecretArguments(const TableFunctionNode & function)
{
    return SecretArgumentsRegistry::instance().find(ASTFunction::Kind::ORDINARY_FUNCTION, FunctionTreeNodeImpl<TableFunctionNode>(function));
}

}
