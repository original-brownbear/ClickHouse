#include <Parsers/SyntaxTree.h>

#include <Parsers/ASTLiteral.h>
#include <Parsers/ExpressionElementParsers.h>
#include <Parsers/Lexer.h>
#include <Parsers/ParserQuery.h>
#include <Parsers/SyntaxSpanRecorder.h>
#include <Parsers/parseQuery.h>
#include <Common/Exception.h>
#include <Common/StringUtils.h>
#include <Common/checkStackSize.h>

#include <algorithm>
#include <limits>
#include <span>


namespace DB
{

namespace ErrorCodes
{
    extern const int LOGICAL_ERROR;
    extern const int SYNTAX_ERROR;
}

namespace
{

/** Builds the tree from the text of a query and the spans recorded while it was parsed.
  *
  * Every function that builds a node receives the range of bytes the node has to represent, along with the tokens inside it,
  * and splits this range without gaps between the value, the relation and the children. That is why the tree always has all
  * the tokens of the query, whatever the recorded spans are: they only affect the shape of the tree.
  * Whitespace is removed at the very end.
  */
class SyntaxTreeBuilder
{
public:
    /// The text after `structured_end` is the inline data of `INSERT`: it is not SQL and becomes a single node.
    SyntaxTreeBuilder(std::string_view query_, const char * structured_end_)
        : query(query_), structured_end(structured_end_)
    {
    }

    SyntaxTree build(const VectorWithMemoryTracking<SyntaxSpan> & recorded_spans)
    {
        tokenize();
        const auto top_level = nestSpans(recorded_spans);

        const char * begin = query.data();
        const char * end = begin + query.size();

        size_t root = buildRegion({begin, structured_end}, {0, tokens.size()}, top_level);

        if (structured_end != end)
        {
            const size_t data = addLeaf({structured_end, end});
            inline_data = data;
            if (nodes[root].relation.empty())
                nodes[root].children.push_back(data);
            else
                root = addNode({begin, begin}, {}, {root, data});
        }

        return linearize(root);
    }

private:
    using Indexes = VectorWithMemoryTracking<size_t>;

    struct Text
    {
        const char * begin;
        const char * end;

        [[nodiscard]] bool empty() const { return begin == end; }
        [[nodiscard]] std::string_view view() const { return {begin, static_cast<size_t>(end - begin)}; }
    };

    /// A half-open range of indexes in `tokens`.
    struct TokenRange
    {
        size_t first;
        size_t last;

        [[nodiscard]] bool empty() const { return first == last; }
        bool operator==(const TokenRange &) const = default;
    };

    struct Span
    {
        TokenRange range;
        SyntaxSpanKind kind;
        int priority;
        Indexes children;
    };

    using SpanIndexes = std::span<const size_t>;

    struct Node
    {
        /// For every node, the value begins exactly where the text of the node begins, even if the value is empty.
        Text value;
        Text relation;
        Indexes children;
        /// Empty, if the node is not a literal. Otherwise it is the literal itself, there can be comments around it in the value.
        TokenRange literal{};
    };

    /// A part of a region.
    struct Item
    {
        enum class Type : uint8_t
        {
            Text,      /// Tokens that do not belong to any span, such as keywords.
            Span,
            Brackets,  /// Matching brackets with everything inside them.
        };

        Type type;
        TokenRange range;
        /// The index of the span.
        size_t span = 0;
        /// The spans inside the brackets.
        SpanIndexes inside{};

        SyntaxSpanKind kind = SyntaxSpanKind::Nested;
        int priority = 0;

        [[nodiscard]] bool isOperator() const
        {
            return kind == SyntaxSpanKind::Prefix || kind == SyntaxSpanKind::Infix || kind == SyntaxSpanKind::Postfix;
        }
    };

    using Items = VectorWithMemoryTracking<Item>;

    /// A region with operators, split according to their priorities.
    struct Expression
    {
        enum class Type : uint8_t
        {
            Operand,
            Prefix,
            Infix,
            Postfix,
        };

        Type type;
        TokenRange range;
        int priority = 0;
        /// For `Operand`, the range of items in it. Otherwise the first one is the item of the operator.
        size_t first_item = 0;
        size_t last_item = 0;
        /// Indexes in the vector of expressions.
        Indexes operands{};
        /// For `Infix`, what stands between the operands: one less than the operands.
        VectorWithMemoryTracking<TokenRange> separators{};
    };

    using Expressions = VectorWithMemoryTracking<Expression>;

    /// `|>` separates whole clauses, and a comma separates the elements in brackets together with their aliases.
    static constexpr int pipe_priority = -2;
    static constexpr int comma_priority = -1;

    const std::string_view query;
    const char * const structured_end;

    /// Without whitespace and comments.
    VectorWithMemoryTracking<Token> tokens;
    /// For an opening bracket, the index of the closing one. Zero, if there is none, and for all other tokens.
    Indexes closing_brackets;
    VectorWithMemoryTracking<Span> spans;
    VectorWithMemoryTracking<Node> nodes;
    std::optional<size_t> inline_data;

    void tokenize()
    {
        Lexer lexer(query.data(), structured_end);
        for (Token token = lexer.nextToken(); !token.isEnd(); token = lexer.nextToken())
            if (token.isSignificant())
                tokens.push_back(token);

        closing_brackets.resize(tokens.size(), 0);
        Indexes opened;
        for (size_t i = 0; i < tokens.size(); ++i)
        {
            switch (tokens[i].type)
            {
                case TokenType::OpeningRoundBracket:
                case TokenType::OpeningSquareBracket:
                case TokenType::OpeningCurlyBrace:
                    opened.push_back(i);
                    break;
                case TokenType::ClosingRoundBracket:
                case TokenType::ClosingSquareBracket:
                case TokenType::ClosingCurlyBrace:
                    if (!opened.empty())
                    {
                        closing_brackets[opened.back()] = i;
                        opened.pop_back();
                    }
                    break;
                default:
                    break;
            }
        }
    }

    /// Find the parent of every span. Returns the spans without a parent.
    Indexes nestSpans(const VectorWithMemoryTracking<SyntaxSpan> & recorded_spans)
    {
        VectorWithMemoryTracking<Span> sorted;
        sorted.reserve(recorded_spans.size());

        /// The spans are recorded when they are finished, so the outer one of two equal spans is recorded later.
        for (auto it = recorded_spans.rbegin(); it != recorded_spans.rend(); ++it)
        {
            const auto first = std::lower_bound(tokens.begin(), tokens.end(), it->begin,
                [](const Token & token, const char * pos) { return token.begin < pos; });
            const auto last = std::lower_bound(tokens.begin(), tokens.end(), it->end,
                [](const Token & token, const char * pos) { return token.begin < pos; });

            if (first < last && first->begin == it->begin && std::prev(last)->end == it->end)
                sorted.push_back({
                    .range = {static_cast<size_t>(first - tokens.begin()), static_cast<size_t>(last - tokens.begin())},
                    .kind = it->kind,
                    .priority = it->priority,
                    .children = {}});
        }

        std::stable_sort(sorted.begin(), sorted.end(), [](const Span & lhs, const Span & rhs)
        {
            return lhs.range.first != rhs.range.first ? lhs.range.first < rhs.range.first : lhs.range.last > rhs.range.last;
        });

        spans = std::move(sorted);

        Indexes top_level;
        Indexes stack;
        for (size_t i = 0; i < spans.size(); ++i)
        {
            const TokenRange range = spans[i].range;
            while (!stack.empty() && spans[stack.back()].range.last <= range.first)
                stack.pop_back();

            if (stack.empty())
            {
                top_level.push_back(i);
            }
            else
            {
                Span & parent = spans[stack.back()];
                /// A leftover of an abandoned alternative of the parser, or a detail we are not interested in.
                if (range.last > parent.range.last || isAtomic(parent.kind))
                    continue;
                parent.children.push_back(i);
            }

            stack.push_back(i);
        }

        return top_level;
    }

    size_t addNode(Text value, Text relation, Indexes children)
    {
        nodes.push_back({.value = value, .relation = relation, .children = std::move(children)});
        return nodes.size() - 1;
    }

    size_t addLeaf(Text value) { return addNode(value, {value.end, value.end}, {}); }

    /// Append the text to the left of the node to its value.
    void extendToTheLeft(size_t node, const char * begin)
    {
        chassert(begin <= nodes[node].value.begin);
        nodes[node].value.begin = begin;
    }

    const char * beginOf(TokenRange range) const { return tokens[range.first].begin; }
    const char * endOf(TokenRange range) const { return tokens[range.last - 1].end; }

    static bool isAtomic(SyntaxSpanKind kind) { return kind == SyntaxSpanKind::Atomic || kind == SyntaxSpanKind::Literal; }

    static bool isLeafSpan(const Span & span) { return span.children.empty() && span.range.last - span.range.first == 1; }

    /// `region_spans` are the spans directly inside `range`.
    size_t buildRegion(Text text, TokenRange range, SpanIndexes region_spans, bool in_brackets = false)
    {
        checkStackSize();

        /// The parsers delegate to each other, so there are usually many spans for the same tokens.
        while (region_spans.size() == 1 && spans[region_spans.front()].range == range)
        {
            const Span & span = spans[region_spans.front()];
            if (span.kind == SyntaxSpanKind::Literal)
            {
                const size_t leaf = addLeaf(text);
                nodes[leaf].literal = range;
                return leaf;
            }
            region_spans = span.children;
        }

        const Items items = splitIntoItems(range, region_spans, in_brackets);

        if (std::none_of(items.begin(), items.end(), [](const Item & item) { return item.isOperator(); }))
            return buildSequence(text, items);

        Expressions expressions;
        const size_t root = resolveOperators(items, expressions);
        return buildExpression(text, root, expressions, items);
    }

    Items splitIntoItems(TokenRange range, SpanIndexes region_spans, bool in_brackets) const
    {
        Items items;
        size_t next_span = 0;

        for (size_t i = range.first; i < range.last;)
        {
            if (next_span < region_spans.size() && spans[region_spans[next_span]].range.first == i)
            {
                const size_t index = region_spans[next_span];
                const Span & span = spans[index];
                items.push_back({.type = Item::Type::Span, .range = span.range, .span = index, .kind = span.kind, .priority = span.priority});
                i = span.range.last;
                ++next_span;
                continue;
            }

            if (const size_t closing = closing_brackets[i]; closing != 0 && closing < range.last)
            {
                size_t last_span = next_span;
                while (last_span < region_spans.size() && spans[region_spans[last_span]].range.first < closing)
                    ++last_span;

                if (last_span == next_span || spans[region_spans[last_span - 1]].range.last <= closing)
                {
                    items.push_back({
                        .type = Item::Type::Brackets,
                        .range = {i, closing + 1},
                        .inside = region_spans.subspan(next_span, last_span - next_span)});
                    i = closing + 1;
                    next_span = last_span;
                    continue;
                }
            }

            Item item{.type = Item::Type::Text, .range = {i, i + 1}};
            if (tokens[i].type == TokenType::PipeOperator)
            {
                item.kind = SyntaxSpanKind::Infix;
                item.priority = pipe_priority;
            }
            else if (in_brackets && tokens[i].type == TokenType::Comma)
            {
                item.kind = SyntaxSpanKind::Infix;
                item.priority = comma_priority;
            }
            items.push_back(item);
            ++i;
        }

        return items;
    }

    /// Operator-precedence parsing, the same way as in `ParserExpressionImpl`. Returns the index of the root expression.
    size_t resolveOperators(const Items & items, Expressions & expressions) const
    {
        Indexes operands;
        /// Items of the operators that wait for their right operand to be completed.
        Indexes operators;

        auto reduce = [&]
        {
            const Item & op = items[operators.back()];
            const size_t right = operands.back();
            operands.pop_back();

            if (op.kind == SyntaxSpanKind::Prefix)
            {
                expressions.push_back({
                    .type = Expression::Type::Prefix,
                    .range = {op.range.first, expressions[right].range.last},
                    .first_item = operators.back(),
                    .last_item = operators.back() + 1,
                    .operands = {right}});
                operands.push_back(expressions.size() - 1);
            }
            else
            {
                const size_t left = operands.back();
                const TokenRange range{expressions[left].range.first, expressions[right].range.last};

                /// `a AND b AND c` is one node with three children. Written differently, `a AND b and c`, it has to be two nodes.
                if (expressions[left].type == Expression::Type::Infix
                    && expressions[left].priority == op.priority
                    && textOf(expressions[left].separators.front()) == textOf(op.range))
                {
                    expressions[left].range = range;
                    expressions[left].operands.push_back(right);
                    expressions[left].separators.push_back(op.range);
                }
                else
                {
                    operands.pop_back();
                    expressions.push_back({
                        .type = Expression::Type::Infix,
                        .range = range,
                        .priority = op.priority,
                        .first_item = operators.back(),
                        .last_item = operators.back() + 1,
                        .operands = {left, right},
                        .separators = {op.range}});
                    operands.push_back(expressions.size() - 1);
                }
            }

            operators.pop_back();
        };

        auto reduce_while_not_looser_than = [&](int priority)
        {
            while (!operators.empty() && items[operators.back()].priority >= priority)
                reduce();
        };

        auto apply_postfix = [&](size_t item, int priority)
        {
            reduce_while_not_looser_than(priority);
            const size_t operand = operands.back();
            operands.pop_back();
            expressions.push_back({
                .type = Expression::Type::Postfix,
                .range = {expressions[operand].range.first, items[item].range.last},
                .first_item = item,
                .last_item = item + 1,
                .operands = {operand}});
            operands.push_back(expressions.size() - 1);
        };

        /// Whether the last thing we have seen is an operand (possibly with postfix operators).
        bool has_operand = false;
        for (size_t i = 0; i < items.size(); ++i)
        {
            const Item & item = items[i];

            if (has_operand && item.kind == SyntaxSpanKind::Infix)
            {
                /// A separator can be the last one, as in `(1, )`. It is a part of the last element then.
                if (i + 1 == items.size())
                {
                    apply_postfix(i, item.priority);
                    break;
                }

                reduce_while_not_looser_than(item.priority);
                operators.push_back(i);
                has_operand = false;
            }
            else if (has_operand && item.kind == SyntaxSpanKind::Postfix)
            {
                apply_postfix(i, item.priority);
            }
            else if (!has_operand && item.kind == SyntaxSpanKind::Prefix && i + 1 != items.size())
            {
                operators.push_back(i);
            }
            else if (has_operand && expressions[operands.back()].type == Expression::Type::Operand)
            {
                expressions[operands.back()].range.last = item.range.last;
                expressions[operands.back()].last_item = i + 1;
            }
            else if (has_operand)
            {
                /// Something that is not known to be an operator, after a postfix one.
                apply_postfix(i, std::numeric_limits<int>::max());
            }
            else
            {
                expressions.push_back({
                    .type = Expression::Type::Operand,
                    .range = item.range,
                    .first_item = i,
                    .last_item = i + 1});
                operands.push_back(expressions.size() - 1);
                has_operand = true;
            }
        }

        while (!operators.empty())
            reduce();

        if (operands.size() != 1)
            throw Exception(ErrorCodes::LOGICAL_ERROR, "Unexpected number of expressions in the syntax tree: {}", operands.size());

        return operands.back();
    }

    std::string_view textOf(TokenRange range) const { return Text{beginOf(range), endOf(range)}.view(); }

    size_t buildExpression(Text text, size_t index, const Expressions & expressions, const Items & items)
    {
        checkStackSize();

        const Expression & expression = expressions[index];

        switch (expression.type)
        {
            case Expression::Type::Operand:
            {
                return buildSequence(text, std::span(items).subspan(expression.first_item, expression.last_item - expression.first_item));
            }
            case Expression::Type::Prefix:
            {
                const char * operand_begin = beginOf(expressions[expression.operands.front()].range);
                const size_t operand = buildExpression({operand_begin, text.end}, expression.operands.front(), expressions, items);
                return addNode({text.begin, operand_begin}, {operand_begin, operand_begin}, {operand});
            }
            case Expression::Type::Infix:
            {
                const char * value_end = beginOf(expression.range);
                const char * operand_begin = value_end;
                Indexes children;

                for (size_t i = 0; i < expression.operands.size(); ++i)
                {
                    const bool is_last = i + 1 == expression.operands.size();
                    const char * operand_end = is_last ? text.end : beginOf(expression.separators[i]);
                    children.push_back(buildExpression({operand_begin, operand_end}, expression.operands[i], expressions, items));
                    if (!is_last)
                        operand_begin = endOf(expression.separators[i]);
                }

                const TokenRange separator = expression.separators.front();
                return addNode({text.begin, value_end}, {beginOf(separator), endOf(separator)}, std::move(children));
            }
            case Expression::Type::Postfix:
            {
                const char * value_end = beginOf(expression.range);
                const char * operand_end = endOf(expressions[expression.operands.front()].range);
                const size_t operand = buildExpression({value_end, operand_end}, expression.operands.front(), expressions, items);
                const size_t suffix = buildSequence({operand_end, text.end}, std::span(items).subspan(expression.first_item, 1));
                return addNode({text.begin, value_end}, {value_end, value_end}, {operand, suffix});
            }
        }
    }

    /** Items without operators between them. They are split into parts, usually the clauses of a statement:
      * each of them is a text (`WHERE `), and then a span or brackets.
      */
    size_t buildSequence(Text text, std::span<const Item> items)
    {
        if (items.empty())
            return addLeaf(text);

        const bool is_single_part = countParts(items) == 1;
        const char * value_end = is_single_part ? text.begin : beginOf(items.front().range);

        Indexes children;
        const char * part_begin = value_end;
        for (size_t i = 0; i < items.size();)
        {
            const size_t next = endOfPart(items, i);
            const char * part_end = next == items.size() ? text.end : endOf(items[next - 1].range);
            children.push_back(buildPart({part_begin, part_end}, items.subspan(i, next - i)));
            part_begin = part_end;
            i = next;
        }

        if (is_single_part)
            return children.front();

        return addNode({text.begin, value_end}, {value_end, value_end}, std::move(children));
    }

    static bool isText(const Item & item) { return item.type == Item::Type::Text; }

    bool isAdjacent(const Item & left, const Item & right) const { return endOf(left.range) == beginOf(right.range); }

    /// `f(`: a name with the brackets right after it.
    bool isCall(std::span<const Item> items, size_t i) const
    {
        return i + 1 < items.size()
            && items[i].type == Item::Type::Span
            && items[i + 1].type == Item::Type::Brackets
            && isAdjacent(items[i], items[i + 1])
            && isName(spans[items[i].span]);
    }

    bool isName(const Span & span) const
    {
        const Span * current = &span;
        while (!isAtomic(current->kind) && current->children.size() == 1
            && spans[current->children.front()].range == current->range)
            current = &spans[current->children.front()];
        return isAtomic(current->kind) || isLeafSpan(*current);
    }

    size_t endOfPart(std::span<const Item> items, size_t i) const
    {
        while (i < items.size() && isText(items[i]))
            ++i;
        if (i == items.size())
            return i;
        if (!isCall(items, i))
            return i + 1;

        /// `quantile(0.9)(x)` has more than one pair of brackets.
        i += 2;
        while (i < items.size() && items[i].type == Item::Type::Brackets && isAdjacent(items[i - 1], items[i]))
            ++i;
        return i;
    }

    size_t countParts(std::span<const Item> items) const
    {
        size_t res = 0;
        for (size_t i = 0; i < items.size(); i = endOfPart(items, i))
            ++res;
        return res;
    }

    size_t buildPart(Text text, std::span<const Item> items)
    {
        size_t text_items = 0;
        while (text_items < items.size() && isText(items[text_items]))
            ++text_items;

        if (text_items == items.size())
            return addLeaf(text);

        const char * element_begin = text_items == 0 ? text.begin : beginOf(items[text_items].range);
        const Item & element = items[text_items];

        size_t node = 0;
        bool is_brackets = false;
        if (text_items + 1 < items.size())
        {
            const auto brackets = items.subspan(text_items + 1);
            for (size_t i = 0; i < brackets.size(); ++i)
            {
                const bool is_last = i + 1 == brackets.size();
                const char * brackets_end = is_last ? text.end : endOf(brackets[i].range);
                const size_t current = buildBrackets({beginOf(brackets[i].range), brackets_end}, brackets[i]);
                if (i == 0)
                    node = current;
                else
                    appendBrackets(node, current);
            }
            extendToTheLeft(node, element_begin);
        }
        else if (element.type == Item::Type::Brackets)
        {
            const char * brackets_begin = beginOf(element.range);
            node = buildBrackets({brackets_begin, text.end}, element);
            extendToTheLeft(node, element_begin);
            is_brackets = true;
        }
        else
        {
            node = buildRegion({element_begin, text.end}, element.range, {&element.span, 1});
        }

        if (text_items == 0)
            return node;

        /// `WHERE a AND b` is one node, there is no need in a separate node without a value for `a AND b`.
        /// And if there is only a keyword before the brackets, it is a part of what opens them: `IN (`.
        /// The same if the brackets are an element of their own, but are written together with the keyword: `CODEC(`.
        const bool is_opened_by_text = text_items > 0 && endOf(items[text_items - 1].range) == element_begin
            && nodes[node].value.view().starts_with('(');

        if (nodes[node].value.empty() || is_brackets || is_opened_by_text)
        {
            extendToTheLeft(node, text.begin);
            return node;
        }

        return addNode({text.begin, element_begin}, {element_begin, element_begin}, {node});
    }

    size_t buildBrackets(Text text, const Item & brackets)
    {
        const TokenRange inside{brackets.range.first + 1, brackets.range.last - 1};

        const bool has_comma = std::any_of(tokens.begin() + inside.first, tokens.begin() + inside.last,
            [](const Token & token) { return token.type == TokenType::Comma; });

        /// There is nothing to look at inside of `()`.
        if (inside.empty() || (brackets.inside.empty() && !has_comma))
            return addLeaf(text);

        const char * inside_begin = beginOf(inside);
        const char * inside_end = endOf(inside);
        const size_t content = buildRegion({inside_begin, inside_end}, inside, brackets.inside, /*in_brackets=*/ true);
        const size_t closing = addLeaf({inside_end, text.end});

        Indexes children;
        if (nodes[content].value.empty() && nodes[content].relation.empty())
            children = std::move(nodes[content].children);
        else
            children.push_back(content);
        children.push_back(closing);

        return addNode({text.begin, inside_begin}, {inside_begin, inside_begin}, std::move(children));
    }

    /// Make one node of `f(x)` and `(y)`: the closing bracket and the next opening one become a single text `)(`.
    void appendBrackets(size_t node, size_t next)
    {
        const size_t closing = nodes[node].children.empty() ? node : nodes[node].children.back();
        chassert(nodes[closing].value.end == nodes[next].value.begin);
        nodes[closing].value.end = nodes[next].value.end;

        const Indexes children = std::move(nodes[next].children);
        nodes[node].children.insert(nodes[node].children.end(), children.begin(), children.end());
    }

    static std::string_view trimWhitespace(std::string_view text)
    {
        while (!text.empty() && isWhitespaceASCII(text.front()))
            text.remove_prefix(1);
        while (!text.empty() && isWhitespaceASCII(text.back()))
            text.remove_suffix(1);
        return text;
    }

    std::optional<Field> readLiteral(TokenRange range) const
    {
        if (range.empty())
            return std::nullopt;

        const std::string_view text = textOf(range);
        Tokens literal_tokens(text.data(), text.data() + text.size());
        IParser::Pos pos(literal_tokens, /*max_depth_=*/ 0, /*max_backtracks_=*/ 0);
        Expected expected;
        ASTPtr ast;
        if (ParserLiteral().parse(pos, ast, expected) && pos->isEnd())
            return std::move(ast->as<ASTLiteral &>().value);

        /// A number can be out of range of all the types that the parser knows about: `1e1000::Decimal512(0)`.
        /// It is only valid before `::`, where it is taken as a string.
        return Field(String(text));
    }

    SyntaxTree linearize(size_t root) const
    {
        SyntaxTree res;
        res.reserve(nodes.size());

        struct Entry
        {
            size_t node;
            std::optional<size_t> parent;
        };

        VectorWithMemoryTracking<Entry> stack;
        stack.push_back({root, std::nullopt});
        while (!stack.empty())
        {
            const Entry entry = stack.back();
            stack.pop_back();

            const Node & node = nodes[entry.node];
            const size_t id = res.size();
            const std::string_view value = entry.node == inline_data ? node.value.view() : trimWhitespace(node.value.view());
            res.push_back({.value = value, .relation = node.relation.view(), .parent = entry.parent, .literal = readLiteral(node.literal)});

            for (auto it = node.children.rbegin(); it != node.children.rend(); ++it)
                stack.push_back({*it, id});
        }

        return res;
    }
};

}

/** Inline data starts after the whitespace that follows the format name, up to the first line break. This whitespace is
  * significant: without the line break, a tab in the beginning of the data would be skipped, and `FORMAT CSV ;` is valid,
  * unlike `FORMAT CSV;`. So it is represented together with the data, unless a single space does the same.
  */
static const char * extendInlineDataToTheLeft(const char * data, std::string_view query)
{
    const char * begin = data;
    while (begin > query.data() && isWhitespaceASCII(begin[-1]))
        --begin;

    /// Whitespace is never significant for `VALUES`.
    static constexpr std::string_view values = "values";
    const std::string_view before{query.data(), static_cast<size_t>(begin - query.data())};
    if (before.size() >= values.size() && equalsCaseInsensitive(before.substr(before.size() - values.size()), values))
        return data;

    const bool is_single_space = data - begin == 1 && *begin == ' ';
    if (is_single_space && !isWhitespaceASCII(*data) && *data != ';')
        return data;

    return begin;
}

SyntaxTree parseSQLToSyntaxTree(
    std::string_view query,
    bool allow_settings_after_format_in_insert,
    bool implicit_select,
    size_t max_query_size,
    size_t max_parser_depth,
    size_t max_parser_backtracks)
{
    const char * begin = query.data();
    const char * end = begin + query.size();

    SyntaxSpanRecorder recorder(begin, end);
    ParserDiagnostics diagnostics;
    diagnostics.expected.span_recorder = &recorder;

    ParserQuery parser(end, allow_settings_after_format_in_insert, implicit_select);
    String error_message;
    const char * pos = begin;
    ASTPtr ast = tryParseQuery(
        parser,
        pos,
        end,
        error_message,
        /*hilite=*/ false,
        /*description=*/ "",
        /*allow_multi_statements=*/ false,
        max_query_size,
        max_parser_depth,
        max_parser_backtracks,
        /*skip_insignificant=*/ true,
        &diagnostics);

    if (!ast)
        throw Exception::createDeprecated(error_message, ErrorCodes::SYNTAX_ERROR);

    const char * data = getInsertData(ast);
    if (data)
        data = extendInlineDataToTheLeft(data, query);
    return SyntaxTreeBuilder(query, data ? data : end).build(recorder.getSpans());
}

namespace
{

/// Whether the text ends with a comment that lasts until the end of the line.
bool endsWithLineComment(std::string_view text)
{
    if (!text.contains("--") && !text.contains("//") && !text.contains('#'))
        return false;

    Lexer lexer(text.data(), text.data() + text.size());
    Token last{};
    for (Token token = lexer.nextToken(); !token.isEnd(); token = lexer.nextToken())
        last = token;

    const std::string_view last_text{last.begin, last.size()};
    return last.type == TokenType::Comment && !last_text.starts_with("/*") && !last_text.ends_with('\n');
}

/// The style only, regardless of whether the texts can be glued.
bool isWrittenTogether(std::string_view left, SyntaxTreeTextRole left_role, std::string_view right, bool right_is_relation)
{
    const char last = left.back();
    const char first = right.front();

    if (last == '(' || last == '[' || last == '{' || left == "@")
        return true;
    if (first == ')' || first == ']' || first == '}' || first == ',' || first == ';')
        return true;

    auto is_tight_relation = [](std::string_view text) { return text == "." || text == "::"; };
    if (left_role == SyntaxTreeTextRole::Relation)
        return is_tight_relation(left);
    if (right_is_relation)
        return is_tight_relation(right);

    /// An unary operator.
    if (left_role == SyntaxTreeTextRole::OpenValue)
        return last == '-' || last == '+' || last == '.' || left.ends_with("−");

    /// `arr[1]`, `t.*`, `user@host`. But not `.5`, `5.` and `@@variable`.
    if (first == '[')
        return true;
    if (first == '.')
        return right.size() == 1 || !isNumericASCII(right[1]);
    return first == '@' && !right.starts_with("@@");
}

}

std::string_view getSyntaxTreeSeparator(
    char before_left, std::string_view left, SyntaxTreeTextRole left_role, std::string_view right, bool right_is_relation)
{
    chassert(!left.empty() && !right.empty());

    if (endsWithLineComment(left))
        return right.starts_with('\n') ? "" : "\n";

    const char last = left.back();
    const char first = right.front();

    if (isWhitespaceASCII(last) || isWhitespaceASCII(first))
        return "";

    const bool would_glue = (isWordCharASCII(last) && isWordCharASCII(first))
        || (last == '-' && (first == '-' || first == '>'))
        /// `1 .*` is not the same as `1.*`, unless it is an element of a tuple: `t.1.*`.
        || (isNumericASCII(left.front()) && first == '.' && before_left != '.');
    return isWrittenTogether(left, left_role, right, right_is_relation) && !would_glue ? "" : " ";
}

}
