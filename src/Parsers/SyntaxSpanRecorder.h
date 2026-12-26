#pragma once

#include <Parsers/IParser.h>
#include <Common/VectorWithMemoryTracking.h>


namespace DB
{

struct SyntaxSpan
{
    const char * begin;
    const char * end;
    SyntaxSpanKind kind;
    int priority;
};

/** Collects the ranges of the query text that the parsers have successfully parsed.
  *
  * The AST keeps neither the positions in the text nor the parts of it that have no meaning, so it cannot be used to
  * represent the query as it was written. The recorder is attached to `Expected`, observes an ordinary parse, and
  * collects enough to split the text of the query into a tree, see `parseSQLToSyntaxTree`.
  *
  * A parser is free to try an alternative and to return back. The spans are ordered by their ends, so everything recorded
  * by an abandoned alternative is at the end of the list, and is removed as soon as the parse goes on from an earlier position.
  */
class SyntaxSpanRecorder
{
public:
    SyntaxSpanRecorder(const char * text_begin_, const char * text_end_) : text_begin(text_begin_), text_end(text_end_) {}

    void record(SyntaxSpan span);
    void rewind(const char * pos);

    const VectorWithMemoryTracking<SyntaxSpan> & getSpans() const { return spans; }

private:
    /// Some parsers tokenize another text, such as the contents of a string literal: these positions are not ours.
    bool isInsideText(const char * pos) const;

    const char * text_begin;
    const char * text_end;
    VectorWithMemoryTracking<SyntaxSpan> spans;
};

}
