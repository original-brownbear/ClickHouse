#### 12. `fuseFilterIntoArrayJoin` (`tryFuseFilterIntoArrayJoin`)
- **Source:** `src/Processors/QueryPlan/Optimizations/fuseFilterIntoArrayJoin.cpp`
- **Enabled by:** `query_plan_fuse_filter_into_array_join` (default `1`), requires `query_plan_enable_optimizations` (default `1`)
- **Rewrite:** A `FilterStep` directly above an `ArrayJoinStep` that has conjuncts on the joined elements gets those conjuncts installed as the element filter of the `ArrayJoinStep`. The filter then runs on array elements before expansion, so rejected elements are never expanded and their row columns never replicated. The original `FilterStep` becomes a residual `FilterStep` with the remaining conjuncts, or an `ExpressionStep` if everything was fused.
- **Example:** `SELECT id, x FROM t ARRAY JOIN arr AS x WHERE x > 10`: `Filter(x > 10) → ArrayJoin(arr)` ⇒ `Expression → ArrayJoin(arr, element filter x > 10)`.
- **Conditions:** The `ArrayJoinStep` has no element filter yet. The filter expression has no `arrayJoin` and nothing that could be computed before the `ARRAY JOIN`: `pushDownFilter` (entry 11) runs first and has already pushed the non-element conjuncts down. The fused part must read at least one joined column and is split with non-deterministic functions disallowed. A partial fusion needs a residual that removes its filter column, with no other node reading the whole predicate. It also needs every function to be stateless and free of side effects, and every conjunct to satisfy `canBeMovedToTheFrontOfAndChain`. A full fusion requires the remaining expression to be stateless, because otherwise a function such as `rowNumberInAllBlocks` would see fewer rows. With `short_circuit_function_evaluation = 'disable'`, an `and` predicate is not fused.
- **Notes:** Skipped when `make_distributed_plan` or `serialize_query_plan` is set, because older workers cannot read the fused filter. `topKThroughArrayJoin` (entry 24) refuses to move a sort below an `ArrayJoinStep` that has an element filter.

#### 13. `convertOuterJoinToInnerJoin` (`tryConvertOuterJoinToInnerJoin`)
- **Source:** `src/Processors/QueryPlan/Optimizations/convertOuterJoinToInnerJoin.cpp`
- **Enabled by:** `query_plan_convert_outer_join_to_inner_join` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** If the `FilterStep` above an outer join always rejects the rows that the outer join fills with default values for the non-preserved side, the join kind becomes `INNER`. For `FULL`, if only one side is safe, the kind is narrowed to `LEFT` or `RIGHT`. An `ANY LEFT`/`ANY RIGHT` join becomes `ALL INNER` when the non-preserved side matches at most one row per key.
- **Example:** `SELECT * FROM l LEFT JOIN r ON l.k = r.k WHERE r.v > 0`: `Filter(r.v > 0) → Join(LEFT)` ⇒ `Filter(r.v > 0) → Join(INNER)`. The default `r.v = 0` of non-matched rows makes the filter `false`.
- **Conditions:** The parent is a `FilterStep` and the child is a `JoinStepLogical` with two inputs. `filterResultForNotMatchedRows` must return `FALSE` for each side whose not-matched rows have to be checked. A filter with non-deterministic functions gives `UNKNOWN`, and an unbuilt set counts as an unknown argument. Only `ALL` strictness is handled, except for the `ANY` path above, which needs `matchesAtMostOneRow` for the non-preserved side. The pass is skipped when the right input is a prepared `Join` or key-value storage (`isPreparedJoinStorage`, issue #106949). A legacy path also handles a physical `JoinStep`: there it requires `ALL` strictness, `join_use_nulls = 0` and a clonable join.
- **Notes:** The separate transitive variant, gated by `query_plan_convert_outer_join_to_inner_join_transitively` (default `1`), is in `convertOuterJoinToInnerJoinTransitively.cpp` and is not part of `getOptimizations`.

#### 14. `pushDownVolumeReducingFunction` (`tryPushDownVolumeReducingFunction`)
- **Source:** `src/Processors/QueryPlan/Optimizations/pushDownVolumeReducingFunctions.cpp`
- **Enabled by:** `query_plan_push_down_volume_reducing_functions` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** The functions `length`, `lengthUTF8`, `empty` and `notEmpty`, computed in an `Expression`/`Filter` step, are moved below the `SortingStep` or `FilterStep` under it. The wide `String`/`FixedString` argument is then replaced below that step by its fixed-size result, so the sort or filter carries a `UInt64`/`UInt8` instead of the string. The parent is split with `ActionsDAG::split`: it reads the results as inputs, and a new `ExpressionStep` below the child computes them.
- **Example:** `SELECT lengthUTF8(s) FROM t ORDER BY id`: `Expression(lengthUTF8(s)) → Sorting(id) → X` ⇒ `Expression(INPUT lengthUTF8(s)) → Sorting(id) → Expression(lengthUTF8(s)) → X`.
- **Conditions:** The parent has one child and no `arrayJoin`, and its DAG has no duplicated input names. The argument type is `String` or `FixedString`; for `lengthUTF8`, a `FixedString(N)` qualifies only with `N > 8`. Nothing else in the parent may read the argument, so the wide column really disappears. The child must be one of two step types:
  - A `SortingStep` without `PARTITION BY`, whose sort keys do not include the argument.
  - A `FilterStep` whose predicate itself reads the argument. Only cheap functions qualify there (`length`, and `empty`/`notEmpty` on `String`), and the predicate must not already compute the same function.

  The wide column must stop flowing through the child, with no sibling alias surfacing the same source. The headers must not contain duplicated names, and the result names must not shadow existing columns.
- **Notes:** `liftUpFunctions` (entry 15) and `splitFilter` consult `collectVolumeReducingFunctionsToKeepBelow`, so they do not move these functions back up and cause an endless loop. The header comment of the function also mentions `Array`/`Map` arguments, but `isSupportedArgumentType` accepts only `String`/`FixedString`.

#### 15. `liftUpFunctions` (`tryExecuteFunctionsAfterSorting`)
- **Source:** `src/Processors/QueryPlan/Optimizations/liftUpFunctions.cpp`
- **Enabled by:** `query_plan_execute_functions_after_sorting` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** The `ExpressionStep` below a `SortingStep` is split by `splitActionsBySortingDescription`. The part needed to compute the sort keys stays below the sort, and the rest moves above it as an `ExpressionStep` described as `[lifted up part]`. With a sort `LIMIT`, those functions then run on fewer rows, and the sort carries fewer columns.
- **Example:** `SELECT a, heavy(b) FROM t ORDER BY a LIMIT 10`: `Sorting(a) → Expression(a, heavy(b))` ⇒ `Expression(heavy(b)) [lifted up part] → Sorting(a) → Expression(a, b)`.
- **Conditions:** The parent is a `SortingStep` and its only child is an `ExpressionStep`. The step below the expression must not be a `FillingStep`. All sort columns must be outputs of the expression, which does not hold, for example, for the qualified names that `convertJoinToIn` introduces. The lifted part must be non-trivial. An `arrayJoin` is never lifted above a sort that has a `LIMIT` (#82279). Names in the needed outputs and the lifted inputs must be unique.
- **Notes:** When `push_down_volume_reducing_functions` is set (`ExtraSettings`, from `query_plan_push_down_volume_reducing_functions`), the volume-reducing functions pushed by entry 14 are kept below the sort.

#### 16. `liftUpUnion` (`tryLiftUpUnion`)
- **Source:** `src/Processors/QueryPlan/Optimizations/liftUpUnion.cpp`
- **Enabled by:** `query_plan_lift_up_union` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** An `ExpressionStep`, or a preliminary `DistinctStep`, directly above a `UnionStep` is pushed below the `UnionStep` and cloned into every branch. Optimizations can then apply to each branch separately, for example to reach the read of each branch.
- **Example:** `Expression → Union(A, B, C)` ⇒ `Union(Expression → A, Expression → B, Expression → C)`. The same applies to `Distinct(preliminary) → Union`.
- **Conditions:** Every input header of the `UnionStep` must equal its output header structurally, so the union does not normalize any branch, such as dropping a `Const` that differs across branches. A `DistinctStep` qualifies only if `isPreliminary`.

#### 17. `removeRedundantDistinct` (`tryRemoveRedundantDistinct`)
- **Source:** `src/Processors/QueryPlan/Optimizations/removeRedundantDistinct.cpp`
- **Enabled by:** `query_plan_remove_redundant_distinct` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** A child `DistinctStep` of the current node is removed when its input is already distinct on its columns. This holds in two cases:
  - Below it there is an `AggregatingStep` or `MergingAggregatedStep` whose `GROUP BY` keys are all among the `DISTINCT` columns, after tracing aliases back through the `Expression`/`Filter` DAGs.
  - Below it there is a final `DistinctStep` on the same set of non-constant columns.
- **Example:** `SELECT DISTINCT * FROM (SELECT DISTINCT * FROM numbers(3))`, or `SELECT DISTINCT k FROM (SELECT k, sum(v) FROM t GROUP BY k)`: `Distinct(k) → Expression → Aggregating(keys: k)` ⇒ `Expression → Aggregating(keys: k)`.
- **Conditions:** The walk down may only pass `Expression` and `Filter` steps without `arrayJoin`, plus `Limit`, `LimitBy`, `Sorting`, `Window`, `Cube`, `Rollup`, `TotalsHaving` and `Distinct`. Any other step, such as a `Join` or `Union`, stops it. In the aggregation case, the walk fails if it meets another `DistinctStep` first, if a `CUBE`/`ROLLUP` step is in between, or if the aggregation uses `GROUPING SETS`. In the `DISTINCT` case, the inner `DistinctStep` must not be preliminary and must have the same number of non-constant columns.
- **Notes:** The outer `DISTINCT` is the one that is removed.

#### 18. `useVectorSearch` (`tryUseVectorSearchWithVectorIndexFirstPass`)
- **Source:** `src/Processors/QueryPlan/Optimizations/useVectorSearch.cpp`
- **Enabled by:** `query_plan_try_use_vector_search` (default `1`), requires `query_plan_enable_optimizations`. Also uses `ExtraSettings`: `max_limit_for_vector_search_queries` (default `1000`) and `vector_search_filter_strategy` (default `auto`).
- **Rewrite:** The plan is not modified (the pass always returns `0`). It recognizes an approximate nearest neighbour query and stores `VectorSearchParameters` (search column, distance function, `n`, reference vector, whether additional filters exist) on the `ReadFromMergeTree`. `ReadFromMergeTree` then uses the `vector_similarity` index. The second-pass passes `optimizeVectorSearchWithVectorIndexSecondPass` and `optimizeVectorSearchWithQuantizedCodes`, gated by the same setting, can turn it into an index-only scan or rescoring on the candidate rows.
- **Example:** `SELECT id FROM t ORDER BY L2Distance(vec, [1.0, 2.0]) LIMIT 10`, plan `Limit → Sorting → Expression → [Filter] → ReadFromMergeTree`.
- **Conditions:**
  - The plan has exactly the shape above, with a `Full` sort on a single key.
  - The key is `L2Distance` or `cosineDistance` in ascending order, or `dotProduct` in descending order.
  - One argument is a storage column (a table qualifier such as `__table1.` is stripped only when it provably is one), and the other is a constant `Array` of floats or native integers.
  - A single-column `vector_similarity` index exists on that column.
  - The `LIMIT` is between `1` and `max_limit_for_vector_search_queries`, without `WITH TIES`.
  - The steps below the sort have no `arrayJoin` and no row-dependent functions, and the read has no row-dependent filters.
  - If a `WHERE`, `PREWHERE` or row policy is present, `vector_search_filter_strategy` must not be `prefilter`.
- **Notes:** A query that references the internal `_distance` virtual column throws `ILLEGAL_COLUMN`. `vector_search_with_rescoring` (default `0`) is passed in `ExtraSettings` but is only used by the second pass.

#### 19. `convertJoinToIn` (`tryConvertJoinToIn`)
- **Source:** `src/Processors/QueryPlan/Optimizations/convertJoinToIn.cpp`
- **Enabled by:** `query_plan_convert_join_to_in` (default `0`), requires `query_plan_enable_optimizations`
- **Rewrite:** An `INNER JOIN` that outputs only left-side columns is replaced by a filter `tuple(left keys) IN (set built from the right subplan)`. The right subplan becomes the plan of a `FutureSetFromSubquery`, built by a `DelayedCreatingSetsStep`.
- **Example:** `SELECT l.* FROM l INNER JOIN r ON l.k = r.k`: `Join(L, R)` ⇒ `Expression(Join output actions) → DelayedCreatingSets → Filter(k IN set(R → Expression(JOIN keys))) → Expression(Calculate join left keys) → L`.
- **Conditions:**
  - The step is a `JoinStepLogical` with two children.
  - `make_distributed_plan` is off: the set would be rebuilt on workers with different settings.
  - `join_algorithm` enables `hash`, and there is no set operation.
  - Strictness is `ANY` or `ALL`, and the kind is `INNER`.
  - The `ON` clause is non-empty and consists only of `equals` between one left expression and one right expression, with `isExactJoinKeyEquality` key types.
  - No output column comes from the right side, and no side changes types (`typeChangingSides` is empty).
  - Neither input contains `CommonSubplanStep` or `CommonSubplanReferenceStep`.
  - The unbuilt `MATERIALIZED` CTEs of the right side are satisfiable.
  - Every input of the output actions can still be resolved from the left header.

  The set uses `transform_null_in = 0`, and `max_rows_to_transfer`/`max_bytes_to_transfer` as its size limits.
- **Notes:** According to the setting's documentation and the code comment, it "may cause wrong results" with `ALL` joins: duplicate right keys no longer multiply left rows.

#### 20. `mergeFilterIntoJoinCondition` (`tryMergeFilterIntoJoinCondition`)
- **Source:** `src/Processors/QueryPlan/Optimizations/mergeFilterIntoJoinCondition.cpp`
- **Enabled by:** `query_plan_merge_filter_into_join_condition` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** `equals` conjuncts of the `FilterStep` above a join that compare an expression of the left input with an expression of the right input become join keys. In the filter they are replaced by constant `true`, and a `CROSS`/comma join becomes `INNER`. If no conjunct remains, the `FilterStep` is replaced by an `ExpressionStep`.
- **Example:** `SELECT * FROM a, b WHERE a.x = b.y AND a.z + b.w > 0`: `Filter → Join(COMMA)` ⇒ `Filter(a.z + b.w > 0) → Join(INNER, ON a.x = b.y)`.
- **Conditions:**
  - The parent is a `FilterStep` and the child a `JoinStepLogical` of kind `INNER`, `CROSS` or `COMMA`.
  - Strictness is `Unspecified` or `ALL`. `ANY`, `SEMI` and `ANTI` would change results.
  - The right input is not a `JoinStepLogicalLookup`, that is a `Join` engine storage.
  - The filter predicate is not a constant.
  - Each candidate conjunct is deterministic, also inside lambdas, and contains no `arrayJoin`.
  - It has no `Dynamic` types, unless `allow_dynamic_type_in_join_keys` (default `0`) is set.
  - The two sides have a common supertype, and the columns used have the same type in the join output as in the join input.

  A key type for which `keyMatchesValuesEqualsRejects` holds (a `NaN`, a `NULL` nested in a `Tuple`, a `NULL` `Variant`/`Dynamic`) is added to the join but also kept in the filter. The remaining conjuncts keep their written order.
- **Notes:** This pass runs after `pushDownFilter` (entry 11), which has usually already moved single-side conjuncts below the join. `shortCircuitConstantFalseJoin` (entry 1) has to run before this pass and `pushDownFilter`, otherwise they would hide a constant-false `ON` condition from it.

#### 21. `convertAnyJoinToSemiOrAntiJoin` (`tryConvertAnyJoinToSemiOrAntiJoin`)
- **Source:** `src/Processors/QueryPlan/Optimizations/convertAnyJoinToSemiOrAntiJoin.cpp`
- **Enabled by:** `query_plan_convert_any_join_to_semi_or_anti_join` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** The strictness of an `ANY LEFT` or `ANY RIGHT` join changes depending on how the `FilterStep` above it treats rows:
  - If the filter is always `false` for not-matched rows, the strictness becomes `SEMI`.
  - If the filter is always `false` for matched rows, the strictness becomes `ANTI`. A matched row is evaluated with the constant columns of the `ExpressionStep` that is directly below the join on the other side.

  The filter is dropped, and replaced by an `ExpressionStep`, if it is a bare column (`SEMI`) or `NOT column` (`ANTI`) that is always `true` for the remaining rows.
- **Example:** `SELECT l.* FROM l ANY LEFT JOIN (SELECT k, 1 AS m FROM r) AS r USING (k) WHERE r.m = 0`: matched rows have `m = 1`, so `Join(ANY LEFT)` ⇒ `Join(ANTI LEFT)`. With `WHERE r.m = 1` it becomes `SEMI LEFT`.
- **Conditions:**
  - The child is a `JoinStepLogical` with two inputs, `ANY` strictness, and kind `LEFT` or `RIGHT`.
  - The right input is not a prepared `Join` or key-value storage.
  - An enabled join algorithm can execute the resulting `SEMI`/`ANTI` join (`canBeExecutedByEnabledAlgorithm`).
  - The filter contains no unbuilt sets.

  The filter result is `UNKNOWN`, which blocks the conversion, if the filter has non-deterministic functions, functions that read the column representation, or evaluation errors.

#### 22. `tryOptimizeTopK` (`tryOptimizeTopK`)
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeTopK.cpp`
- **Enabled by:** `use_skip_indexes_for_top_k` (default `1`) OR `use_top_k_dynamic_filtering` (default `1`). Neither is combined with `query_plan_enable_optimizations` in `QueryPlanOptimizationSettings`, but the whole first pass returns early without it. `ExtraSettings` used:
  - `query_plan_max_limit_for_top_k_optimization` (default `1000`, `0` = unlimited)
  - `use_top_k_dynamic_filtering_for_variable_length_types` (default `0`)
  - `use_top_k_dynamic_filtering_for_single_string_sort_column` (default `1`)
  - `use_skip_indexes_on_data_read` (default `1`)
  - `optimize_read_in_order` (default `1`)
  - `make_distributed_plan`
- **Rewrite:** The plan shape is unchanged (the pass returns `0`). For `ORDER BY c LIMIT n`, it puts a `TopKFilterInfo` on the `ReadFromMergeTree`, and a shared `TopKThresholdTracker` on the `SortingStep` and the read. The read then does two things:
  - It selects only the granules that the `minmax` skip index on `c` ranks into the top `n`, and with the tracker it also skips granules while reading.
  - With dynamic filtering, a `__topKFilter(c)` against the running threshold is added to the `PREWHERE`. `installTopKDynamicFilter` adds it in the second pass, after `optimizePrewhere` and the read-in-order decision.

  For other sources (`SourceStepWithFilterBase`, for example `Parquet` files), it installs `FormatTopKFilterInfo`, so the format skips row groups and pages by their statistics and filters rows.
- **Example:** `SELECT * FROM t ORDER BY c LIMIT 10`, plan `Limit → Sorting(Full) → [Expression] → [Filter] → ReadFromMergeTree`, with `minmax` index on `c` ⇒ the same plan, with a TopK-stamped read and `PREWHERE __topKFilter(c)`.
- **Conditions:**
  - The top step is a `LimitStep`, or an `ArrayJoinStep` that `topKThroughArrayJoin` placed above a moved sort.
  - There is no `WITH TIES`, and `alwaysReadTillEnd` is not set (`WITH TOTALS`, `exact_rows_before_limit`).
  - The `SortingStep` is `Full`, and `n` is between `1` and the configured maximum.
  - The `Expression`/`Filter` steps in between have no `arrayJoin` (#82279).
  - A qualified sort column name must resolve via an `ALIAS` to a stored column that the read returns.
  - The read is not `FINAL` and not already stamped.

  The skip index path needs a numeric, non-`Nullable`, non-collated column with a `minmax` index; a float column only qualifies with `ASC NULLS LAST`. The dynamic filter path has its own requirements:
  - The plan is not shipped (`make_distributed_plan`).
  - The column type is not a runtime-typed `Dynamic`/`Variant`/`JSON` and not an empty `Tuple`.
  - A variable-length type needs an opt-in, except a single `String` sort column.
  - No stateful or non-deterministic functions are in `PREWHERE`, the filter or the expression.
  - The read is not expected to be in order, that is, `c` is not the first sorting key column while `optimize_read_in_order` is on.

  Under `make_distributed_plan`, only the skip index is selected, and not at all if a `WHERE`, `PREWHERE` or row policy exists.
- **Notes:** A row policy counts as a `WHERE`. The query condition cache entries that TopK reads write are keyed by `topKPlanHash`, a hash of the column, type, number of keys, `LIMIT`, direction, nulls direction and collation.

#### 23. `topKThroughJoin` (`tryTopKThroughJoin`)
- **Source:** `src/Processors/QueryPlan/Optimizations/topKThroughJoin.cpp`
- **Enabled by:** `query_plan_top_k_through_join` (default `1`), requires `query_plan_enable_optimizations`. `ExtraSettings` used: `query_plan_max_limit_for_top_k_optimization` (default `1000`), `optimize_read_in_order`, `query_plan_read_in_order_through_join` (default `1`), `query_plan_join_swap_table` (default `auto`) and `enable_parallel_replicas`.
- **Rewrite:** For `ORDER BY K LIMIT n` over a `LEFT` (or `RIGHT`) join whose sort keys come only from the preserved side, a `Sorting(K, limit n) → Limit(n)` is inserted on top of the preserved input. The outer `Sorting` and `Limit` are kept, because one preserved row may produce several output rows. The pass then reruns optimizations down to the new `Limit`, so `tryOptimizeTopK` and `pushDownLimit` can pick it up.
- **Example:** `SELECT * FROM l LEFT JOIN r ON l.k = r.k ORDER BY l.ts LIMIT 10`: `Limit → Sorting → Join(L, R)` ⇒ `Limit → Sorting → Join(Limit(10) → Sorting(l.ts, 10) → L, R)`.
- **Conditions:**
  - The `LimitStep` has no `WITH TIES` and no `alwaysReadTillEnd`, and the `SortingStep` is `Full`.
  - The `ExpressionStep`s in between (up to 4) only pass the sort keys through as `INPUT`/`ALIAS`, with no `arrayJoin` and nothing sensitive to the evaluation count (`peelPassThroughExpressions`).
  - The join is a `JoinStep` or `JoinStepLogical` of kind `LEFT`/`RIGHT`, not `INNER` or `FULL`, and strictness is not `SEMI`/`ANTI`.
  - Every sort column exists in the preserved input header and not in the other input header.
  - `n` is between `1` and the configured maximum.
  - The preserved input is not already a `Limit` of at most `n` without offset.
  - The preserved `MergeTree` read does not use parallel replicas.
- **Notes:** The pass defers, doing nothing, when the second-pass `optimizeReadInOrder` through the join would serve the query better. All of the following must hold for that:
  - `optimize_read_in_order` and `query_plan_read_in_order_through_join` are on, and `query_plan_join_swap_table` is explicitly `0` (with the default `auto`, it never defers).
  - The join is a `LEFT` join with `ALL`/`ANY` strictness.
  - No algorithm with delayed blocks is possible: no `grace_hash`/`auto`, and no `max_bytes_before_external_join` or `max_bytes_ratio_before_external_join`.
  - No merge-join algorithm is listed.
  - A probe with `getInputOrderIfReadInOrderIsUseful` succeeds, including the check whether a reverse read is possible.

#### 24. `topKThroughArrayJoin` (`tryTopKThroughArrayJoin`)
- **Source:** `src/Processors/QueryPlan/Optimizations/topKThroughArrayJoin.cpp`
- **Enabled by:** `query_plan_top_k_through_array_join` (default `1`), requires `query_plan_enable_optimizations`. `ExtraSettings` used: `optimize_read_in_order` and `query_plan_read_in_order_through_join`.
- **Rewrite:** A `Sorting(limit n)` above an `ARRAY JOIN` whose sort keys are not joined columns is moved below the `ArrayJoinStep`. Each output row has the keys of its input row, so the top `n` input rows give the top `n` output rows. Fewer rows are expanded as a result. For a non-`LEFT` `ARRAY JOIN`, a `Filter` (`Non-empty arrays for ARRAY JOIN`) with `notEmpty(arr1) OR ...` is inserted below the moved sort. Inputs whose arrays are all empty produce no output rows, so they must not take top-`n` slots.
- **Example:** `SELECT id, x FROM t ARRAY JOIN arr AS x ORDER BY id LIMIT 5`: `Limit → Sorting(id) → ArrayJoin(arr) → X` ⇒ `Limit → ArrayJoin(arr) → Sorting(id, 5) → Filter(notEmpty(arr)) → X`.
- **Conditions:**
  - The top step is a `LimitStep` without `WITH TIES` or `alwaysReadTillEnd`, or an `ArrayJoinStep`, which lets an already moved sort move again.
  - The `SortingStep` is `Full`, has no `PARTITION BY` and no `LIMIT BY` hint.
  - Only pass-through `ExpressionStep`s lie between the sort and the `ArrayJoinStep`.
  - The `ArrayJoinStep` has no element filter (from entry 12). It joins a single array, or its arrays are unaligned, so that `SIZES_OF_ARRAYS_DONT_MATCH` is still thrown for the rows the sort drops.
  - No sort key is a joined column, and every sort key is in the input header of the `ARRAY JOIN`.
  - `n > 0`.
  - The pass is skipped when the `MergeTree` read below uses parallel replicas. It is also skipped when the second-pass read-in-order would apply to that read (`optimize_read_in_order`, a reachable read, and a forward read or a possible reverse read).
- **Notes:** It runs after `liftUpArrayJoin`, so the sort keys are already computed below the `ARRAY JOIN`. It returns a depth that reaches below the moved sort, so the emptiness filter is merged before `tryOptimizeTopK` sees the chain.

#### 25. `minMaxFromFormatStatistics` (`tryMinMaxFromFormatStatistics`)
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeMinMaxFromStatistics.cpp`
- **Enabled by:** `optimize_min_max_from_files` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** The plan is unchanged (the pass returns `0`). For an aggregation without keys whose only aggregates are `min`/`max` of source columns, it calls `setMinMaxFromStatistics` on the source. The source then answers from file statistics (`Parquet` column chunk statistics, `Vortex` file statistics) instead of reading data.
- **Example:** `SELECT min(a), max(a), max(b) FROM file('x.parquet')`: `Aggregating(min, max) → [Expression] → ReadFromFile` ⇒ the same plan, with the read in min/max-from-statistics mode.
- **Conditions:**
  - The `AggregatingStep` has no keys, no `GROUPING SETS`, and only parameterless single-argument `min`/`max`.
  - The `ExpressionStep`s in between preserve the number of rows (no `ARRAY JOIN`) and only pass the arguments through as `INPUT`/`ALIAS`.
  - The source is a `SourceStepWithFilterBase`, and every output column of the source is an argument of `min`/`max`.
  - `supportsMinMaxFromStatistics` holds. Only `ReadFromFile` implements it: format `Parquet` or `Vortex`, not inside an archive, not count-only, no Hive partition columns, no filter, `PREWHERE` or row policy, and every output column read unchanged from the format, without a `DEFAULT`.
- **Notes:** The setting's documentation limits it to integers up to 64 bits, dates, date-times and decimals; that type check lives in the format reader, not in this pass.

#### 26. `removeUnusedSubcolumns` (`removeUnusedSubcolumns`)
- **Source:** `src/Processors/QueryPlan/Optimizations/removeUnusedSubcolumns.cpp`
- **Enabled by:** `query_plan_remove_unused_subcolumns` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** This is a global pass over the whole plan. It runs once after the local optimizations reach a fixpoint, and if it changed anything, the local optimizations run again. Going down, each step reports through `getNeededSubcolumns` which columns of its children are needed only as certain subcolumns. Coming back up, `replaceColumnsWithSubcolumns` lets the read take, for example, `t.a` instead of `t`, and each step above adapts its header and actions.
- **Example:** `SELECT t.a FROM (SELECT * FROM tab ORDER BY id LIMIT 2)` with `t Tuple(a UInt64, b String)`: the read changes from `[id, t]` to `[id, t.a]`, and `Sorting`, `Limit` and `Expression` change from `__table2.t` to `__table2.t.a`.
- **Conditions:** Only steps that implement the interface take part: `ExpressionStep`, `FilterStep`, `LimitStep`, `OffsetStep`, `SortingStep` and `ReadFromMergeTree`, where the source decides whether the replacement is safe. Any other step reports nothing, which stops the propagation. The output header of the root must stay unchanged, and this is asserted. The pass counts as one optimization toward `query_plan_max_optimizations_to_apply`.

#### 27. `removeUnusedColumns` (`removeUnusedColumns`, local mode `tryRemoveUnusedColumns`)
- **Source:** `src/Processors/QueryPlan/Optimizations/removeUnusedColumns.cpp`
- **Enabled by:** `query_plan_remove_unused_columns` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** This pass removes input and output columns that no step above needs. Such columns can appear after other rewrites, for example when a filter is pushed into a join condition and the column it used is no longer read. The global mode (`RemoveUnusedColumnsMode::Global`) walks the whole plan once:
  - Going down, each step that supports pruning (`canRemoveUnusedColumns`) reports via `getUnneededColumns` which of its children's columns it does not need.
  - Coming back up, `removeUnusedColumns` prunes each step after its children.

  If the global walk changed something, the local optimizations run again, now with `tryRemoveUnusedColumns` (`RemoveUnusedColumnsMode::Local`) applied to each node as an extra local optimization. The local mode only walks down while something of a child is unneeded, to find the columns a local rewrite left unread.
- **Example:** `Expression(a) → Filter(b > 0, removes b) → Read([a, b, c])`: the read drops `c`, and the intermediate steps drop the outputs that nothing above uses.
- **Conditions:** The pass runs only after the local fixpoint and the optional `removeUnusedSubcolumns` pass. Pruning is supported by `ExpressionStep`, `FilterStep`, `LimitStep`, `ArrayJoinStep`, `JoinStepLogical`, `BuildRuntimeFilterStep` and `ReadFromMergeTree`. Any other step, and any sink, needs all columns of its children. The root keeps all its outputs. The surviving columns must keep their order, and columns may only be appended after them (asserted). The global run counts as one optimization toward `query_plan_max_optimizations_to_apply`, and each local application counts separately.
- **Notes:** `tryRemoveUnusedColumns` is deliberately not in `getOptimizations`; see the comment in `Optimizations.h`. The setting is documented as an expert-level setting for debugging.
