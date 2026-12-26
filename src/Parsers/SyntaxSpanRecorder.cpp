#include <Parsers/SyntaxSpanRecorder.h>

#include <functional>


namespace DB
{

bool SyntaxSpanRecorder::isInsideText(const char * pos) const
{
    /// The pointers can be from different allocations, `std::less` is defined for them.
    return !std::less<>{}(pos, text_begin) && !std::less<>{}(text_end, pos);
}

void SyntaxSpanRecorder::rewind(const char * pos)
{
    if (!isInsideText(pos))
        return;

    while (!spans.empty() && spans.back().end > pos)
        spans.pop_back();
}

void SyntaxSpanRecorder::record(SyntaxSpan span)
{
    if (span.begin >= span.end || !isInsideText(span.begin) || !isInsideText(span.end))
        return;

    /// An element of a function is known to be finished only after the closing bracket, and what follows the bracket
    /// can be parsed by that time. Such an element goes before the spans that are to the right of it.
    auto it = spans.end();
    while (it != spans.begin() && std::prev(it)->begin >= span.end)
        --it;

    /// What was read ahead, past the end of this element, and was not a part of it.
    auto first_stale = it;
    while (first_stale != spans.begin() && std::prev(first_stale)->end > span.end)
        --first_stale;

    it = spans.erase(first_stale, it);
    spans.insert(it, span);
}

void Expected::recordSpanImpl(TokenIterator begin, TokenIterator end, SyntaxSpanKind kind, int priority)
{
    if (kind == SyntaxSpanKind::None || !(begin < end))
        return;

    const char * begin_pos = begin->begin;
    --end;
    span_recorder->record({.begin = begin_pos, .end = end->end, .kind = kind, .priority = priority});
}

void Expected::rewindSpansImpl(TokenIterator pos)
{
    span_recorder->rewind(pos->begin);
}

}
