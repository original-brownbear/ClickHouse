#pragma once

#include <Parsers/IParserBase.h>
#include <Parsers/ExpressionElementParsers.h>
#include <Common/MapWithMemoryTracking.h>


namespace DB
{

/// Parses a statement like
///     statement1 PARALLEL WITH statement2 PARALLEL WITH statement3 ... PARALLEL WITH statementN
class ParserParallelWithQuery : public IParserBase
{
public:
    ParserParallelWithQuery(IParser & subquery_parser_, ASTPtr first_subquery_);
    [[nodiscard]] MapWithMemoryTracking<String, Documentation> getDocumentation() const override;

protected:
    [[nodiscard]] const char * getName() const override { return "ParallelWithClause"; }
    /// The first statement is parsed by the caller, so the whole chain is represented by the element of the caller.
    [[nodiscard]] SyntaxSpanKind syntaxSpanKind() const override { return SyntaxSpanKind::None; }
    bool parseImpl(Pos & pos, ASTPtr & node, Expected & expected) override;

private:
    IParser & subquery_parser;
    ASTPtr first_subquery;
};

}
