#pragma once

#include <Analyzer/IQueryTreePass.h>

namespace DB
{


/** Does a few function optimizations:
  *
  * a. Rewrite `sum(if(cond, value_1, value_2))` and `sumIf` functions to `countIf`.
  *
  * Example: SELECT sumIf(1, cond);
  * Result: SELECT countIf(cond);
  *
  * Example: SELECT sum(if(cond, 1, 0));
  * Result: SELECT countIf(cond);
  *
  * Example: SELECT sum(if(cond, 0, 1));
  * Result: SELECT countIf(not(cond));
  *
  * b. Regex optimizations
  * 1. If a regular expression without alternatives starts with a ^ that has to match or ends with an unescaped $, rewrite
  * replaceRegexpAll with replaceRegexpOne.
  *
  * 2. If a replaceRegexpOne function has a regexp that matches entire haystack, and a replacement of nothing other than
  * \1 and some subpatterns in the regexp, or \0 and no subpatterns in the regexp, rewrite it with extract.
  *
  * 3. If an extract function has a regexp with some subpatterns and the regexp starts with ^.* or ending with an
  * unescaped .*$, remove this prefix and/or suffix.
  *
  * c. Convert expressions like `column = ''` or `'' = column` to `empty(column)`,
  * and `column != ''` or `'' != column` to `notEmpty(column)`
  *
  * d. Rewrite '<aggregate-function>(if())' to '<aggregate-function>If[OrNull]()'
  * sum(if(cond, a, 0)) -> sumIf[OrNull](a, cond)
  * sum(if(cond, a, null)) -> sumIf[OrNull](a, cond)
  * avg(if(cond, a, null)) -> avgIf[OrNull](a, cond)
  * ...
  */
class FunctionOptimizationPass final : public IQueryTreePass
{
public:
    String getName() override { return "FunctionOptimization"; }

    String getDescription() override { return "Rewrite various function calls"; }

    void run(QueryTreeNodePtr & query_tree_node, ContextPtr context) override;

};

}
