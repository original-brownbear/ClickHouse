#### 1. `QueryAnalysisPass`
- **Source:** `src/Analyzer/Passes/QueryAnalysisPass.h`, `src/Analyzer/Resolve/QueryAnalyzer.cpp`, `src/Analyzer/Resolve/resolveFunction.cpp`, `src/Analyzer/Resolve/evaluateScalarSubqueryIfNeeded.cpp`
- **Enabled by:** always (it is the resolver). Each rewrite below has its own setting.
- **Rewrite:** While it resolves identifiers, functions and subqueries, the resolver also makes these rewrites:
  - *Constant folding* (always): a function that `isSuitableForConstantFolding` and has all-constant arguments is executed and replaced by a `ConstantNode` that keeps the original expression as its source. `getConstantResultForNonConstArguments` also folds some calls whose arguments are not constant. Folding is skipped when the expression contains an aggregate function or `arrayJoin`, when the result is 1 MiB or larger, and in `ASOF JOIN ON`. Example: `SELECT plus(1, 1)` → `SELECT 2`.
  - *Scalar subquery evaluation* (always): an uncorrelated scalar subquery is executed during analysis with `max_result_rows = 1` and `extremes = 0`, and replaced by a constant. Under `enable_scalar_subquery_optimization` (default `1`), a result of type `Array`, `Tuple`, `AggregateFunction`, `Function`, `Set` or `LowCardinality` becomes `__getScalar('<hash>')` instead of a literal, so the value is not inlined into the query. Example: `SELECT (SELECT max(x) FROM t)` → `SELECT 42`.
  - *`EXISTS`* (always): an uncorrelated `EXISTS (subquery)` is executed as a scalar subquery and becomes a constant when `execute_exists_as_scalar_subquery` (default `1`) is set. When it is not set, during analysis only, or under an outer `LIMIT 0`, it becomes `1 IN (SELECT 1 FROM (subquery) LIMIT 1)`. A correlated `EXISTS` stays as it is, and the planner later turns it into a join.
  - *`IN`*: with `transform_null_in` (default `0`), `in`/`notIn`/`globalIn`/... are renamed to `nullIn`/`notNullIn`/... A table or table function on the right side becomes a subquery, or is used as a prepared set when it is a `Set` table. A one-column table with an `Array` column one level deeper than the left side is flattened into its elements. A constant tuple or array on the right side becomes a `FutureSetFromTuple`, so the `IN` itself can be folded to a constant.
  - *Aggregate-function name substitution* (`QueryAnalyzer::rewriteAggregateFunctionNameIfNeeded`): `countDistinct`/`count(DISTINCT x)` → `count_distinct_implementation` (default `uniqExact`). `countIfDistinct` → `<impl>If`, and the same for `countDistinctIf` under `rewrite_count_distinct_if_with_count_distinct_implementation` (default `0`). `fIfDistinct` → `fDistinctIf`. `f(state_of_f)` → `fMerge(state)` under `implicit_merge_of_aggregate_function_states` (default `1`). `-Distinct`/`-DistinctIf` is dropped for functions with the `ignores_identical_values` property (`min`, `max`, `any`, the `uniq` family except `uniqUpTo`, `groupUniqArray`, `groupBitOr`, `groupBitAnd`, `groupBitmap`) under `optimize_redundant_distinct_in_aggregate_functions` (default `1`), except for `LowCardinality` arguments and secondary queries. `-OrNull` is added under `aggregate_functions_null_for_empty` (default `0`), and `fIfOrNull` is reordered to `fOrNullIf`.
  - *Early short-circuit of `and`/`or`*: under `enable_function_early_short_circuit` (default `0`, with `short_circuit_function_evaluation != 'disable'`), an `and`/`or` whose direct prefix has a deciding constant is folded before its other arguments are executed. Those arguments are resolved only for their types, so a scalar subquery in a dead branch does not run.
  - *Clause expansion*: `GROUP BY ALL` becomes the non-aggregate `SELECT` expressions, and `ORDER BY ALL` (`enable_order_by_all`, default `1`) becomes all `SELECT` expressions. Positional arguments in `GROUP BY`/`ORDER BY`/`LIMIT BY` are replaced by the projection expressions (`enable_positional_arguments`, default `1`). A tuple `GROUP BY` key is unwrapped into its elements: `GROUP BY (a, b)` → `GROUP BY a, b`. Nested tuples are unwrapped at every level under `group_by_unwrap_nested_tuples` (default `1`), but not with `ROLLUP`/`CUBE`/`GROUPING SETS`. `*` and `COLUMNS(...)` are expanded into column lists.
  - *View inlining*: under `analyzer_inline_views` (default `0`, **experimental**), an ordinary view is replaced by its defining subquery. This is not done for parameterized views, views with `FINAL`/`SAMPLE`, queries with `PREWHERE`, `SQL SECURITY DEFINER`/`NONE` views, views over table functions with stored credentials, or when the user lacks the needed grants.
- **Example:** `SELECT a, count(DISTINCT x), (SELECT 1 + 1) FROM t GROUP BY ALL` → `SELECT a, uniqExact(x), 2 FROM t GROUP BY a`
- **Conditions:** Constant folding and scalar evaluation produce values only when the query is executed. With `only_analyze` (for example a header-only analysis), subqueries are analyzed but not executed, and placeholder values are used.
- **Notes:** Every later pass runs on the resolved tree and depends on these rewrites. For example, `transform_null_in` is applied here, so later passes that create `in` nodes call `getInFunctionNameForPassCreatedNode` to use the same naming. Passes 1–4 (`resolve_passes_count = 4`) are the only passes that run for secondary (shard) queries, for `CREATE VIEW` and with `ignore_ast_optimizations` (`QueryTreePassManager::runOnlyResolve` in `InterpreterSelectQueryAnalyzer`).

#### 2. `GroupingFunctionsResolvePass`
- **Source:** `src/Analyzer/Passes/GroupingFunctionsResolvePass.cpp`
- **Enabled by:** always.
- **Rewrite:** Replaces `grouping(...)` with an internal function that matches the `GROUP BY` modifier: `__groupingOrdinary`, `__groupingForRollup`, `__groupingForCube` or `__groupingForGroupingSets`. The `ROLLUP`/`CUBE`/`GROUPING SETS` variants take the `__grouping_set` column as their first argument, and the key indexes are passed as constant arguments. A `GROUPING SETS` with a single grouping set is flattened into a plain `GROUP BY`. It is not flattened under `group_by_use_nulls`, or for `GROUPING SETS (())` when there are no aggregate functions.
- **Example:** `SELECT grouping(id), grouping(value) FROM t GROUP BY GROUPING SETS ((id), (value))` → `SELECT __groupingForGroupingSets(__grouping_set, id), __groupingForGroupingSets(__grouping_set, value) FROM t GROUP BY GROUPING SETS ((id), (value))`
- **Conditions:** The arguments of `grouping` must be `GROUP BY` keys, otherwise a `BAD_ARGUMENTS` exception is thrown. `force_grouping_standard_compatibility` (default `1`) selects the SQL-standard bit semantics (bit set = key not grouped).
- **Notes:** This is required for correctness rather than being an optional optimization. It runs as one of the four resolve passes, so it also runs on shards.

#### 3. `AutoFinalOnQueryPass`
- **Source:** `src/Analyzer/Passes/AutoFinalOnQueryPass.cpp`
- **Enabled by:** `final` (default `0`)
- **Rewrite:** Adds the `FINAL` modifier to every table and table-function expression in each query's join tree whose storage supports it.
- **Example:** `SELECT id, value FROM t SETTINGS final = 1` → `SELECT id, value FROM t FINAL`
- **Conditions:** Only for storages where `supportsFinal` is true and that are not remote (`!isRemote`), so `Distributed` is skipped and the shards apply it themselves. Existing table-expression modifiers (`SAMPLE`) are kept.
- **Notes:** It recurses into all subqueries. It is a resolve pass, so it also runs on secondary queries.

#### 4. `RemoveUnusedProjectionColumnsPass`
- **Source:** `src/Analyzer/Passes/RemoveUnusedProjectionColumnsPass.cpp`
- **Enabled by:** always.
- **Rewrite:** Removes projection columns of `FROM` subqueries and unions that the outer query never references, through `QueryNode::removeUnusedProjectionColumns` and `UnionNode::removeUnusedProjectionColumns`. It proceeds top-down, level by level.
- **Example:** `SELECT a FROM (SELECT a, b FROM t)` → `SELECT a FROM (SELECT a FROM t)`
- **Conditions:** Subqueries with `DISTINCT` are left alone, including those reached through a `UNION ALL`. Only `UNION ALL` can lose columns: other union modes and recursive CTEs keep all of them. A column is always kept if it is an aggregate in a query without `GROUP BY` (which would change the row count) or if it contains `arrayJoin`. At least one column is kept. Columns referenced as correlated columns of nested subqueries count as used.
- **Notes:** The comment in `addQueryTreePasses` says it must also run for secondary queries, so that only the needed columns are read from views on the shards. That is why it is the fourth and last resolve pass.

#### 5. `PruneArrayJoinColumnsPass`
- **Source:** `src/Analyzer/Passes/PruneArrayJoinColumnsPass.cpp`
- **Enabled by:** always, unless `enable_unaligned_array_join` (default `0`) is set. In that case the pass does nothing, because removing a padded array can change the row count.
- **Rewrite:** (1) Drops `ARRAY JOIN` expressions that are not referenced anywhere in the tree. (2) Removes unreferenced subcolumn arguments from the `nested(...)` function that the analyzer builds for a `Nested` column. (3) Splits a named `Array(Tuple(...))` table column into `nested(['a', ...], tupleElement(arr, 'a'), ...)` and prunes it the same way. Numeric `tupleElement` indexes are remapped, and the types of references are updated.
- **Example:** `SELECT n.a FROM t ARRAY JOIN n` with `ARRAY JOIN nested(['a','b','c'], n.a, n.b, n.c) AS n` → `ARRAY JOIN nested(['a'], n.a) AS n`. Also `SELECT b FROM t ARRAY JOIN a, b` → `... ARRAY JOIN b`.
- **Conditions:** At least one expression and one subcolumn are always kept, so rows are still multiplied. An expression containing `arrayJoin` counts as fully used. A direct reference to the `ARRAY JOIN` column (not through `tupleElement`/`getSubcolumn`) marks it as fully used. `ALIAS` columns are not split, because of grants. A `nested` over several dimensions (an array of tuples) is not pruned.
- **Notes:** It collects `ARRAY JOIN` nodes and references from the whole tree, including subqueries, CTEs and `UNION` branches. The split in (3) lets `FunctionToSubcolumnsPass` (pass 9) read `arr.a` instead of `arr`.

#### 6. `DictGetTupleElementPass`
- **Source:** `src/Analyzer/Passes/DictGetTupleElementPass.cpp`
- **Enabled by:** `optimize_dictget_tuple_element` (default `1`)
- **Rewrite:** `tupleElement(dictGet(dict, ('a','b',...), key), i)` → `dictGet(dict, '<i-th attribute>', key)`. `dictGetOrDefault` is handled too, by also selecting the i-th element of the default tuple. `.name` access, which is `tupleElement(..., 'name')`, is handled as well.
- **Example:** `SELECT tupleElement(dictGet('dict', ('a', 'b', 'c'), key), 2)` → `SELECT dictGet('dict', 'b', key)`
- **Conditions:** There must be at least two attribute names and a constant index or name that is in range. For `dictGetOrDefault`, the default must be a tuple of constants whose element types exactly match the attribute types, otherwise exceptions from the cast or side effects could be lost. The rewrite is skipped if the result type changes (`LowCardinality` key) and when the node is a `GROUP BY` key read after aggregation (`readsGroupByKey`).
- **Notes:** The `dictGet` node is cloned rather than changed in place, because it may be shared by several parents (for example `ORDER BY ALL`).

#### 7. `ConvertEmptyStringComparisonToFunctionPass`
- **Source:** `src/Analyzer/Passes/ConvertEmptyStringComparisonToFunctionPass.cpp`
- **Enabled by:** `optimize_empty_string_comparisons` (default `1`)
- **Rewrite:** `x = ''` and `'' = x` → `empty(x)`. `x != ''` and `'' != x` → `notEmpty(x)`.
- **Example:** `SELECT * FROM t WHERE s = ''` → `SELECT * FROM t WHERE empty(s)`
- **Conditions:** The literal must be an empty `String`/`FixedString` constant. `x` must be `String`, `FixedString`, `Nullable(String)`, `LowCardinality(String)` or `LowCardinality(Nullable(String))`. `Nullable(FixedString)` is excluded, because `empty` on it is neither read from a subcolumn nor analyzed by the primary key.
- **Notes:** It runs before `FunctionToSubcolumnsPass`, which can then turn `empty(s)` into `s.size = 0`.

#### 8. `AggregateFunctionIfConstantConditionPass`
- **Source:** `src/Analyzer/Passes/IfConstantConditionPass.cpp` (declared in `IfConstantConditionPass.h`)
- **Enabled by:** always.
- **Rewrite:** Removes the outermost `-If` combinator, and its condition argument, from an aggregate function whose condition is a constant `true`. The later passes then see the plain function.
- **Example:** `SELECT uniqExactIf(s, 1) FROM t` → `SELECT uniqExact(s) FROM t`
- **Conditions:** The condition must be a constant that `tryGetConstantCondition` evaluates to `true`. The rewrite is skipped when the plain name would itself be renamed by `rewriteAggregateFunctionNameIfNeeded` (for example `countDistinctIf`), when a user-defined SQL or executable function has the plain name, and when the plain function's result type differs from the `-If` version (which happens for some `Nullable` arguments).
- **Notes:** The comment in `addQueryTreePasses` says it must run "before the passes that match the aggregate functions by name" (for example `UniqToCountPass`, `NormalizeCountVariantsPass`, `AggregateFunctionOfGroupByKeysPass`).

#### 9. `FunctionToSubcolumnsPass`
- **Source:** `src/Analyzer/Passes/FunctionToSubcolumnsPass.cpp`
- **Enabled by:** `optimize_functions_to_subcolumns` (default `1`)
- **Rewrite:** Replaces functions of a column with reads of a subcolumn:
  - `length`/`empty`/`notEmpty` of a `String` → `s.size` (`= 0` / `!= 0`).
  - The same functions of an `Array`/`Map` → `.size0`.
  - `mapKeys`/`mapValues` → `.keys`/`.values`.
  - `mapContainsKey`/`has`/`notHas` on a `Map` → `has(m.keys, k)`, and `mapContainsValue` → `has(m.values, v)`.
  - `mapContainsKeyLike`/`mapContainsValueLike` → `arrayExists(x -> x LIKE p, m.keys)`.
  - `m['k']` → `m.key_k`.
  - `isNull(n)` → `n.null != 0`, `isNotNull(n)` → `not(n.null)`, and `count(n)` → `sum(not(n.null))` (`countIf` in correlated subqueries).
  - `tupleElement`/`variantElement` and `QBit` elements → element subcolumns. `tupleElement(arr, 'a')` over `Array(Tuple)` → `arr.a`.
  - `JSON` `j['a']['b']` → `j.@`a`.b` (also through `Array(JSON)` chains), and `distinctJSONPaths(j)` → `arraySort(groupUniqArrayArray(<special paths subcolumn>))`.
- **Example:** `SELECT length(arr), n IS NULL FROM t` → `SELECT arr.size0, n.null != 0 FROM t`
- **Conditions:** This is a two-stage visitor. An identifier is rewritten everywhere only if every use of it can be rewritten. If the whole column is read elsewhere, only some `Map`/`Tuple`/`Variant`/`QBit` accessors in `WHERE`/`PREWHERE` are rewritten (`transformers_optimize_in_filter_with_full_column`). Columns used in the primary key, partition key or a secondary index are skipped, except `m['k']`. The rewrite is turned off for the whole query if a `JOIN` has `join_use_nulls`, or if `ROLLUP`/`CUBE`/`GROUPING SETS` is combined with `group_by_use_nulls`. Rewrites of `Nullable` columns are skipped for tables on the outer side of a `LEFT`/`RIGHT`/`FULL JOIN`. It is also skipped:
  - when the storage does not support subcolumn optimization;
  - under `FINAL`, unless the engine reports it is safe;
  - for the view source;
  - for virtual columns;
  - when a real column with the subcolumn's name exists;
  - for correlated outer columns;
  - when the resolved subcolumn's substream or type is not the expected one.
- **Notes:** It runs after `PruneArrayJoinColumnsPass` and `ConvertEmptyStringComparisonToFunctionPass`, which produce forms it can rewrite.

#### 10. `ConvertLogicalExpressionToCNFPass`
- **Source:** `src/Analyzer/Passes/ConvertQueryToCNFPass.cpp` (with `CNF.cpp`)
- **Enabled by:** `convert_query_to_cnf` (default `0`). Sub-features: `optimize_using_constraints` (default `0`), `optimize_append_index` (default `0`), `optimize_substitute_columns` (default `0`).
- **Rewrite:** Converts `WHERE`, `PREWHERE` and `HAVING` to conjunctive normal form, pushing `NOT` inward and distributing `OR` over `AND`. With `optimize_using_constraints`, it removes `OR` groups that are always true and atoms that are always false according to the table's `CONSTRAINT ... ASSUME` definitions and their comparison graph, and replaces terms that the constraints prove equal to a constant. With `optimize_append_index`, it adds `indexHint(...)` conditions on primary-key expressions derived from the constraints. With `optimize_substitute_columns`, it replaces columns in the projection and filters with equivalent, cheaper expressions from the constraints, chosen by a cost search over column sizes (primary-key columns are preferred).
- **Example:** `SELECT * FROM t WHERE (a AND b) OR c` → `SELECT * FROM t WHERE (a OR c) AND (b OR c)`
- **Conditions:** Conversion is abandoned if the atom count grows beyond `max(200, atoms * DEFAULT_MAX_GROWTH_MULTIPLIER)`. Filters that contain a correlated subquery are skipped, and so are results that collapse into a standalone correlated subquery. Subqueries are treated as opaque.
- **Notes:** None.

#### 11. `RegexpFunctionRewritePass`
- **Source:** `src/Analyzer/Passes/RegexpFunctionRewritePass.cpp`
- **Enabled by:** `optimize_rewrite_regexp_functions` (default `1`)
- **Rewrite:** (1) `replaceRegexpAll`/`REGEXP_REPLACE` → `replaceRegexpOne` when the pattern can match only once: it starts with an anchoring `^`, or ends with an anchoring `$` and cannot match the empty string at the end. (2) `extract(s, 'pat.*$')` → `extract(s, 'pat')`, stripping every trailing unescaped `.*$` when the pattern has a capture group.
- **Example:** `SELECT replaceRegexpAll(s, '^foo', 'bar')` → `SELECT replaceRegexpOne(s, '^foo', 'bar')`
- **Conditions:** The function must be an ordinary call returning `String` or `Nullable(String)`, and the pattern must be a non-empty constant `String`. (1) is skipped for patterns with alternatives (`|`), an inline `m` flag, a quantified or `\Q`-quoted anchor, or a nullable tail before `$`. (2) is skipped for patterns containing NUL, an inline `(?-s)`, or a trailing `\Q` section without `\E`. A leading `^.*` is deliberately kept, because it changes which match is captured.
- **Notes:** The header comment is out of date. It describes a `replaceRegexpOne` → `extract` rewrite and the removal of a `^.*` prefix, and the code does neither.

#### 12. `RewriteSumFunctionWithSumAndCountPass`
- **Source:** `src/Analyzer/Passes/RewriteSumFunctionWithSumAndCountPass.cpp`
- **Enabled by:** `optimize_arithmetic_operations_in_aggregate_functions` (default `1`)
- **Rewrite:** `sum(col ± c)` → `sum(col) ± c * count(col)`, and `sum(c ± col)` → `c * count(col) ± sum(col)`. A final `CAST` restores the original result type if it differs.
- **Example:** `SELECT sum(x + 1) FROM t` → `SELECT sum(x) + (1 * count(x)) FROM t`
- **Conditions:** The argument must be exactly `plus`/`minus` of a column and a numeric literal. The column type must be a number, possibly `Nullable`. `Decimal` columns and `Decimal` literals are excluded because of per-row overflow checks. Floats must add like `sum` (`BFloat16` arithmetic is rejected). If needed, the column or the literal is cast to the type of `sum`, to keep wrap-around and overflow behaviour.
- **Notes:** It is one of the arithmetic-in-aggregates optimizations controlled by the same setting as `AggregateFunctionsArithmeticOperationsPass` (pass 20).

#### 13. `UniqToCountPass`
- **Source:** `src/Analyzer/Passes/UniqToCountPass.cpp`
- **Enabled by:** `optimize_uniq_to_count` (default `1`)
- **Rewrite:** `SELECT uniq*(x, ...) FROM (SELECT DISTINCT x, ...)` or `FROM (SELECT x, ... GROUP BY x, ...)` → `count()`. For a single argument that can contain NULL, it becomes `count(x)`, so that NULL is still not counted.
- **Example:** `SELECT uniq(x) FROM (SELECT x FROM t GROUP BY x)` → `SELECT count() FROM (SELECT x FROM t GROUP BY x)`
- **Conditions:** Applies to `uniq`, `uniqHLL12`, `uniqExact`, `uniqTheta`, `uniqCombined` and `uniqCombined64`, but not `uniqUpTo`. The outer query must have a single projection item and a single subquery as its `FROM`. The arguments must be distinct columns of that subquery that match its full `DISTINCT` projection, or exactly its `GROUP BY` keys (which must all be in the projection). It is skipped:
  - for subqueries with `ROLLUP`/`CUBE`/`TOTALS`/`GROUPING SETS`;
  - when the subquery has `distributed_group_by_no_merge`;
  - for `uniq` with parameters, or a result type that can be NULL;
  - for multi-argument calls with an argument that can be NULL;
  - for window `uniq` over a `GROUP BY` or `TOTALS` subquery.
- **Notes:** None.

#### 14. `RewriteArrayExistsToHasPass`
- **Source:** `src/Analyzer/Passes/ArrayExistsToHasPass.cpp`
- **Enabled by:** `optimize_rewrite_array_exists_to_has` (default `1`)
- **Rewrite:** `arrayExists(x -> x = c, arr)` and `arrayExists(x -> c = x, arr)` → `has(arr, c)`.
- **Example:** `SELECT arrayExists(x -> x = 1, arr) FROM t` → `SELECT has(arr, 1) FROM t`
- **Conditions:** The lambda must have one argument and a body that is exactly `equals` of the lambda argument and a constant. The constant must not be `NULL` and must not contain a `NULL` tuple element. The element type and the constant type (with `Nullable`/`LowCardinality` removed) must compare the same way under `equals` and `has`: identical types, or native numbers (or an `Enum` element with a native-number needle) at the top level. `Dynamic`/`Variant` types and string-family mismatches (padding) are excluded. A least supertype must exist.
- **Notes:** The result can then be rewritten by `RewriteHasToInPass` (pass 16) if the array is constant.

#### 15. `RewriteArrayFilterLengthToArrayCountPass`
- **Source:** `src/Analyzer/Passes/RewriteArrayFilterLengthToArrayCountPass.cpp`
- **Enabled by:** `optimize_rewrite_array_filter_length_to_array_count` (default `1`)
- **Rewrite:** `length(arrayFilter(f, arr, ...))` → `arrayCount(f, arr, ...)`, which avoids building the filtered array.
- **Example:** `SELECT length(arrayFilter(x -> x > 1, arr)) FROM t` → `SELECT arrayCount(x -> x > 1, arr) FROM t`
- **Conditions:** `arrayFilter` must have at least a lambda and one array. The result type must stay `UInt64`. The rewrite is skipped when the node is a `GROUP BY` key read after aggregation.
- **Notes:** A new node is built, because the `arrayFilter` node may be shared. It gets the original `length(...)` text as its alias, so consumers that match columns by name still find it.

#### 16. `RewriteHasToInPass`
- **Source:** `src/Analyzer/Passes/HasToInPass.cpp`
- **Enabled by:** `optimize_rewrite_has_to_in` (default `1`)
- **Rewrite:** `has(const_array, x)` → `in(x, const_array)` and `notHas(const_array, x)` → `notIn(x, const_array)`. A `Nullable` needle gets `nullIn`/`notNullIn`. With `transform_null_in`, the `null*` names are used, or the rewrite is skipped when the needle can contain NULL. A `LowCardinality` needle is cast to its dictionary type.
- **Example:** `SELECT * FROM t WHERE has([1, 2, 3], x)` → `SELECT * FROM t WHERE x IN [1, 2, 3]`
- **Conditions:** The first argument must be a non-empty constant array with no `NULL` elements, and the element type must not be `Nullable`, `Map`, `Array`, `Tuple`, `Object`, `Dynamic` or `Nothing`. The needle (with wrappers removed) must not be `Map`, `Array`, `Tuple`, `Object`, `Dynamic`, `Variant` or `Nothing`. Floats (including `BFloat16`, because of the ±0 difference) and `Bool` are excluded. The element and needle types must be identical, or both native integers.
- **Notes:** It runs after `RewriteArrayExistsToHasPass`, so `arrayExists(x -> x = a, [consts])` can end up as `IN`. The node keeps the `UInt8` result type of `has`.

#### 17. `NormalizeCountVariantsPass`
- **Source:** `src/Analyzer/Passes/NormalizeCountVariantsPass.cpp`
- **Enabled by:** `optimize_normalize_count_variants` (default `1`)
- **Rewrite:** `count(<non-NULL literal>)` → `count()` and `sum(1)` → `count()`.
- **Example:** `SELECT count(1), sum(1) FROM t` → `SELECT count(), count() FROM t`
- **Conditions:** It must be an aggregate call with one constant argument, and the result type must be exactly `UInt64` (so `sum` returning `Nullable` is excluded). For `sum`, the literal must be the `UInt64` value `1`.
- **Notes:** None.

#### 18. `DistanceTransposedPartialReadsPass`
- **Source:** `src/Analyzer/Passes/DistanceTransposedPartialReadsPass.cpp`
- **Enabled by:** `optimize_qbit_distance_function_reads` (default `1`)
- **Rewrite:** `L2DistanceTransposed`/`cosineDistanceTransposed`/`dotProductTransposed` and their `...Quantized` variants, called as `(qbit_col, ref_vec, precision[, used_dims])`, are rewritten to read only the first `precision` bit-plane subcolumns: `(qbit_col.1, ..., qbit_col.N, <dimension> | <stride, used_dims>, CAST(ref_vec))`. Strided `QBit` columns are read group by group.
- **Example:** `SELECT L2DistanceTransposed(vec, [1., 2.], 3) FROM t` → `SELECT L2DistanceTransposed(vec.1, vec.2, vec.3, <dim>, [1., 2.]) FROM t`
- **Conditions:** The first argument must be a column of a `TableNode` whose storage supports subcolumn optimization, and not a virtual column. `precision` (and `used_dims`) must be `UInt64` constants with `0 < precision <= element bit width`, and `used_dims` must be a multiple of the stride. The rewrite is skipped:
  - for `Nullable`, `Variant` or `Dynamic` reference vectors;
  - when the result type is only NULL;
  - for quantized variants over a non-`Int8` or `Nullable` `QBit`.
  If the result type changes anyway, a `LOGICAL_ERROR` exception is thrown.
- **Notes:** A constant `CAST` of the reference vector is folded at once, to keep the column names the same between the initiator and the replicas (issue #110719).

#### 19. `AggregateFunctionOfGroupByKeysPass`
- **Source:** `src/Analyzer/Passes/AggregateFunctionOfGroupByKeysPass.cpp`
- **Enabled by:** `optimize_aggregators_of_group_by_keys` (default `1`)
- **Rewrite:** Replaces an aggregate of an expression that depends only on `GROUP BY` keys with the expression itself. This applies to `min`, `max`, `any`, `anyLast`, `anyHeavy`, `any_respect_nulls`, `anyLast_respect_nulls`, `quantileExact`, `quantileExactLow`, `quantileExactHigh`, `groupBitAnd` and `groupBitOr`. In output positions a `CAST` back to the original type is added if needed, for example a `LowCardinality` difference. In filters, the bare key is kept and the parent functions are re-resolved.
- **Example:** `SELECT max(a), any(a + 1) FROM t GROUP BY a` → `SELECT a, a + 1 FROM t GROUP BY a`
- **Conditions:** The argument must be built only from `GROUP BY` keys, constants and functions that are deterministic in the scope of the query. Keys whose equal values can differ (for example `0.` and `-0.`) are excluded. The aggregate's result type must equal the argument type, ignoring `LowCardinality`. The pass is turned off for a query with `WITH TOTALS`/`ROLLUP`/`CUBE`, `ORDER BY ... WITH FILL`, `GROUPING SETS` together with `group_by_use_nulls`, or `empty_result_for_aggregation_by_constant_keys_on_empty_set = 0` (default `1`). With `GROUPING SETS`, only keys present in every set are used. `ARRAY JOIN` subtrees are not visited.
- **Notes:** The comment in `addQueryTreePasses` says it should run before `AggregateFunctionsArithmeticOperationsPass`. It visits the tree twice: first it collects the output-position nodes, so that nodes shared with filters through aliases are rewritten correctly, and then it rewrites.
