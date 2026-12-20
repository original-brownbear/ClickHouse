### Mechanics of the first pass

`QueryPlan::optimize` (`src/Processors/QueryPlan/QueryPlan.cpp`) first runs `tryRemoveRedundantSorting` as a standalone tree visitor (if `remove_redundant_sorting`), then `optimizeTreeFirstPass`, `optimizeTreeSecondPass`, and finally `addStepsToBuildSets` / `resolveMaterializingCTEs` (skipped for `make_distributed_plan`). Redundant-sorting removal runs before the first pass on purpose: it removes `SortingStep`s but leaves the surrounding `ExpressionStep`s, which `mergeExpressions` then fuses.

`optimizeTreeFirstPass` (`src/Processors/QueryPlan/Optimizations/optimizeTree.cpp`) works as follows:

1. It calls `lowerArrayJoinFunctions` unconditionally (it checks only its own gate, `lower_array_join_function`), so the `arrayJoin` function becomes an `ArrayJoinStep` even when plan optimizations are off.
2. If `optimize_plan` (`query_plan_enable_optimizations`, default `1`) is false, it returns here. Almost every other member of `QueryPlanOptimizationSettings` is also computed as `query_plan_enable_optimizations && <own setting>`. `lower_array_join_function` is an exception: it is not ANDed with that setting.
3. **Local optimizations to a fixpoint.** The pass walks the tree depth-first with an explicit stack, children first, so optimizations are tried bottom-up. At each node it first refreshes stale input headers of the step from its children's current output headers. It then applies every enabled entry of `getOptimizations()`, in list order, to that node. Each optimization returns the number of plan layers it changed (`0` means no change). The largest value returned at a node becomes `depth_limit` for that frame, and the pass traverses again that many layers below and including the node. This is repeated until nothing applies at the node, and then the frame is popped. A few optimizations change or annotate the plan but still return `0`, for example `pushDownLimit` on a `UnionStep` and `aggregationBucketTopK`. Their changes do not trigger a re-traversal and do not count toward the limit. Debug and sanitizer builds run `checkHeaders` after every successful optimization.
4. **Limit on applied optimizations.** Every application that returns a non-zero value increments `total_applied_optimizations`. Before each attempt the pass checks `max_optimizations_to_apply` (`query_plan_max_optimizations_to_apply`, default `10000`; `0` means unlimited). When the count exceeds the limit, a normal query throws `TOO_MANY_QUERY_PLAN_OPTIMIZATIONS`. `EXPLAIN` instead stops silently and shows the plan as it is.
5. **Global follow-up rounds.** After the fixpoint, if `remove_unused_subcolumns` (`query_plan_remove_unused_subcolumns`) is on and `removeUnusedSubcolumns` changes the plan, the change counts as one optimization and the local fixpoint runs again. Then, if `remove_unused_columns` (`query_plan_remove_unused_columns`) is on and `removeUnusedColumns(root, RemoveUnusedColumnsMode::Global)` changes the plan, that also counts as one optimization. The local fixpoint then runs a last time with the local mode `tryRemoveUnusedColumns` added after the list. These rounds are documented separately.

The list order matters. For example, `shortCircuitConstantFalseJoin` comes first so that it sees the constant-false `ON` condition before `splitFilter` / `pushDownFilter` / `mergeFilterIntoJoinCondition` lower it off the join. `pushDownLimit` comes before `aggregationBucketTopK`, so the `SortingStep` already has its limit when the latter runs on the same `LimitStep` node.

#### 0a. `removeRedundantSorting` (`tryRemoveRedundantSorting`)
- **Source:** `src/Processors/QueryPlan/Optimizations/removeRedundantSorting.cpp`
- **Enabled by:** `query_plan_remove_redundant_sorting` (default `1`), ANDed with `query_plan_enable_optimizations`
- **Rewrite:** A top-down `QueryPlanVisitor` keeps a stack of the ancestors that affect order. A `SortingStep` is unlinked from the plan when the nearest such ancestor makes its order irrelevant. After the removal, the input headers (sorting traits) of the transforming steps between the removed sort and that ancestor are updated. `ExpressionStep`s under the removed sort are kept, and `mergeExpressions` fuses them later.
- **Example:** `SELECT a, count() FROM (SELECT a FROM t ORDER BY a) GROUP BY a` or `SELECT * FROM (SELECT * FROM t ORDER BY a) ORDER BY b`: in both, `Sorting` is removed from the inner subquery. `Aggregating → Expression → Sorting → Read` ⇒ `Aggregating → Expression → Read`.
- **Conditions:**
  - The nearest order-affecting ancestor must be a `SortingStep` of type `Full`, or an `AggregatingStep` that is not in order and has no order-dependent aggregate. An aggregate is order-dependent if it has the `is_order_dependent` property, or if it is a `sum*` over a float argument (`aggregationDependsOnInputOrder`).
  - The sort is kept if that ancestor is a `LimitStep`, `LimitByStep`, `LimitRangeStep`, `NegativeLimitStep`, `NegativeLimitByStep`, `FractionalLimitStep`, `FractionalOffsetStep`, `OffsetStep`, `NegativeOffsetStep`, or `FillingStep`, or a `SortingStep` other than `Full`. The top-level sort, which has no such ancestor, is never removed.
  - On the path from the sort up to the ancestor, an `ExpressionStep` or `FilterStep` must not contain stateful functions. This check stops at the first transforming step that does not preserve sorting.
  - The path must not contain a `WindowStep`, a `JoinStep` with `FullSortingMergeJoin`, a `PASTE` join (`JoinStep` or `JoinStepLogical`), or an `InequalityJoinStep`.
- **Notes:** Runs once, before `optimizeTreeFirstPass`, not as part of the fixpoint.

#### 0b. `lowerArrayJoinFunctions` (`lowerArrayJoinFunctions`)
- **Source:** `src/Processors/QueryPlan/Optimizations/lowerArrayJoinFunction.cpp`
- **Enabled by:** `query_plan_lower_array_join_function` (default `1`) AND NOT `legacy_array_join_function_nondeterministic_evaluation` (default `0`). Not gated by `query_plan_enable_optimizations`.
- **Rewrite:** A single walk over the whole plan. On each `ExpressionStep` or `FilterStep` whose DAG contains an `arrayJoin` function node, it calls `tryLowerArrayJoinFunction` repeatedly. Each call peels off the first `ARRAY_JOIN` node (`ActionsDAG::extractFirstArrayJoin`) and turns it into a real `ArrayJoinStep`. Several independent `arrayJoin`s therefore become nested `ArrayJoinStep`s, which give their cross product.
- **Example:** `SELECT arrayJoin(arr) + 1 FROM t`: `Expression(arrayJoin(arr) + 1) → Read` ⇒ `Expression(after) → ArrayJoin("ARRAY JOIN") → Expression("Before ARRAY JOIN") → Read`. A `FilterStep` stays a `FilterStep` on top, with the same filter column and the same `removesFilterColumn`.
- **Conditions:** The step has one child, and its DAG `hasArrayJoin`.
- **Notes:**
  - `arrayJoin(emptyArrayToSingle(x))` is recognized and lowered as `LEFT ARRAY JOIN x`.
  - An `arrayJoin` whose result nobody reads is still lowered, because it multiplies rows.
  - The purpose is that non-deterministic and block-dependent functions next to `arrayJoin` (`rand`, `runningDifference`, `neighbor`) behave as they do with the `ARRAY JOIN` clause.

#### 1. `shortCircuitConstantFalseJoin` (`tryShortCircuitConstantFalseJoin`)
- **Source:** `src/Processors/QueryPlan/Optimizations/shortCircuitConstantFalseJoin.cpp`
- **Enabled by:** `query_plan_short_circuit_constant_false_join` (default `1`, new in 26.8)
- **Rewrite:** If any `AND`-ed conjunct of a `JoinStepLogical` `ON` expression folds to constant false, each input side that cannot contribute a row is replaced by a `ReadNothingStep` with the same header. For `INNER`, `CROSS`, and `SEMI` joins that is both sides. For `LEFT`, `RIGHT`, and `FULL` joins it is only the non-preserved side (none for `FULL`). The `JoinStepLogical` itself stays, so join validation still runs when it is converted to a physical join.
- **Example:** `SELECT * FROM a LEFT JOIN b ON a.id = b.id AND 1 = 2`: `JoinLogical(LEFT) ← [Read a, Read b]` ⇒ `JoinLogical(LEFT) ← [Read a, ReadNothing]`.
- **Conditions:**
  - Not with `make_distributed_plan`.
  - The join has exactly two children and no correlated expressions.
  - Not a `PASTE` join, and not `ASOF` strictness.
  - A side is left untouched if it is already `ReadNothingStep`, is a `JoinStepLogicalLookup` (StorageJoin or dictionary build side), or can produce totals (`canProduceTotals`).
- **Notes:** It must come first in the list. Otherwise `splitFilter` / `pushDownFilter` would lower the constant into a `CROSS` join plus a `Filter`, hiding it from this optimization.

#### 2. `removeUnusedJoin` (`tryRemoveUnusedJoin`)
- **Source:** `src/Processors/QueryPlan/Optimizations/removeUnusedJoin.cpp`
- **Enabled by:** `query_plan_remove_unused_joins` (default `1`, new in 26.12)
- **Rewrite:** A `LEFT` or `RIGHT` `JoinStepLogical` is replaced by an `ExpressionStep` named `Output of removed JOIN` over the preserved side. This applies when no output column comes from the other side and the join emits each preserved row exactly once. The expression computes the join outputs from the preserved side alone. Constants that the join would have materialized are materialized.
- **Example:** `SELECT a.* FROM a LEFT JOIN (SELECT id FROM b GROUP BY id) AS s ON a.id = s.id`: `JoinLogical(LEFT) ← [A, Aggregating(B)]` ⇒ `Expression → A`.
- **Conditions:**
  - The join has two children, no correlated expressions, and no `arrayJoin` in the join DAG.
  - No residual (post-join) filter.
  - Strictness must be `ANY`; or `RightAny` (old `ANY`) when the other side is the right side; or `ALL` when `matchesAtMostOneRow` proves the other side unique by the equi-join keys, for example `GROUP BY` or `DISTINCT` on them, or a table without a partition key whose `UNIQUE KEY` they cover. `ASOF`, `SEMI`, and `ANTI` do not qualify.
  - The other side must not produce totals, and the right child must not be a prepared join storage (`isPreparedJoinStorage`).

#### 3. `lowerArrayJoinFunction` (`tryLowerArrayJoinFunction`)
- **Source:** `src/Processors/QueryPlan/Optimizations/lowerArrayJoinFunction.cpp`
- **Enabled by:** `query_plan_lower_array_join_function` (default `1`) AND NOT `legacy_array_join_function_nondeterministic_evaluation`. In the fixpoint it effectively also requires `query_plan_enable_optimizations`, because the loop runs only then.
- **Rewrite:** The same rewrite as 0b, one `arrayJoin` per call (it returns `3`). In the list it lowers `arrayJoin` nodes in steps that other optimizations create after the initial `lowerArrayJoinFunctions` walk, for example merged or split DAGs.
- **Example:** `Filter(arrayJoin(x) > 0)` ⇒ `Filter(after) → ArrayJoin → Expression(before)`.
- **Conditions:** The node is an `ExpressionStep` or `FilterStep` with one child, and its DAG contains an `ARRAY_JOIN` node.

#### 4. `liftUpArrayJoin` (`tryLiftUpArrayJoin`)
- **Source:** `src/Processors/QueryPlan/Optimizations/liftUpArrayJoin.cpp`
- **Enabled by:** `query_plan_lift_up_array_join` (default `1`)
- **Rewrite:** An `ExpressionStep` or `FilterStep` directly above an `ArrayJoinStep` is split by `ActionsDAG::splitActionsBeforeArrayJoin`. The part that does not depend on the joined columns moves into a new `ExpressionStep` below the `ARRAY JOIN`, where it runs on fewer, not yet expanded rows. The rest stays above as `<description> [split]`.
- **Example:** `SELECT lower(s), a FROM t ARRAY JOIN arr AS a`: `Expression(lower(s), a) → ArrayJoin(arr) → Read` ⇒ `Expression[split](a) → ArrayJoin(arr) → Expression(lower(s)) → Read`.
- **Conditions:**
  - The parent has one child, and the child is an `ArrayJoinStep`.
  - These stay above the `ARRAY JOIN`: nodes that depend on joined columns or on columns read by the `ArrayJoinStep` element filter (from `fuseFilterIntoArrayJoin`), other `arrayJoin` nodes, and non-deterministic or stateful functions.
  - No-op if the movable part is trivial.

#### 5. `pushDownLimit` (`tryPushDownLimit`)
- **Source:** `src/Processors/QueryPlan/Optimizations/limitPushDown.cpp`
- **Enabled by:** `query_plan_push_down_limit` (default `1`)
- **Rewrite:** A `LimitStep` is swapped below a child that preserves the row count. Otherwise the limit is passed down as a hint:
  - `SortingStep` chain below: `updateLimit(limit + offset)`, which turns it into a partial (top-N) sort.
  - `DistinctStep` or `LimitByStep` below: `updateLimitHint`.
  - `UnionStep` below: an extra `LimitStep(limit + offset)` is added above every branch. The outer limit stays.
  - `WITH TIES` limit: it never moves, but a `SortingStep` with the identical description below it, reached through pass-through expressions, gets `setLimitWithTies`.
- **Example:** `Limit → Expression → Read` ⇒ `Expression → Limit → Read`. `Limit(10) → Sorting` ⇒ the same plan, with `Sorting` limited to 10. `Limit(10, offset 5) → Union[A, B]` ⇒ `Limit(10, 5) → Union[Limit(15) → A, Limit(15) → B]`.
- **Conditions:**
  - Swapping requires an `ITransformingStep` with `preserves_number_of_rows`.
  - It never swaps below `SortingStep`, `ShuffleStep`, `TotalsHavingStep`, `WindowStep`, or `StreamInQueryResultCacheStep`.
  - It does not swap below an `ExpressionStep` with row-dependent functions (`rowNumberInAllBlocks`, ...) when `OFFSET` ≠ 0.
  - The union, `DISTINCT`, and `LIMIT BY` hints are skipped when `alwaysReadTillEnd` (`exact_rows_before_limit`, `WITH TOTALS`). For `LIMIT BY`, the step's own `alwaysReadTillEnd` also blocks the hint. The union rewrite is skipped if every branch already starts with a `LimitStep`.
- **Notes:** The union rewrite, the sorting, `DISTINCT`, and `LIMIT BY` hints, and the `WITH TIES` case all return `0`. Only the swap is counted (it returns `2`). The related `pushLimitByIntoSort` / `query_plan_push_down_limit_below_limit_by` belong to the second pass.

#### 6. `aggregationBucketTopK` (`tryPushBucketTopKIntoAggregation`)
- **Source:** `src/Processors/QueryPlan/Optimizations/aggregationBucketTopK.cpp`
- **Enabled by:** `query_plan_aggregation_bucket_top_k` (default `1`, new in 26.8)
- **Rewrite:** It does not change the shape of the plan. It annotates the final `AggregatingStep` so that during the two-level final merge or conversion each bucket keeps only its best `n` groups for the `ORDER BY <aggregate> LIMIT n`. The result stays exact. It enables up to three mechanisms:
  - **Threshold merge** (`enableThresholdTopK`, Fagin's Threshold Algorithm). Used when the aggregate's `MergedValueBound` serves the sort direction (`Maximum` descending, `Minimum` ascending, `Subadditive` descending) and the result type qualifies (`UInt64` for `Subadditive`; integer, date, date-time, decimal, or enum for extrema).
  - **Count-based selection** (`enableBucketTopK`). Used for a lone parameterless `count`, or for `uniqExact` / `uniqExactIf` with a `UInt64` result.
  - **Result-based selection** (`enableResultBucketTopK`). Used for any other aggregate with a comparable result type.
- **Example:** `SELECT k, count() AS c FROM t GROUP BY k ORDER BY c DESC LIMIT 10`: `Limit → Sorting(c, limit 10) → Expression* → Aggregating(final)`, and the `Aggregating` step is marked with bucket top-K.
- **Conditions:**
  - The `LimitStep` is not `WITH TIES` and not `alwaysReadTillEnd`.
  - The `SortingStep` has a pushed-down limit `n` with 0 < `n` ≤ 65536 (`Aggregator::Params::max_bucket_top_k`), exactly one sort column, and no `WITH FILL`.
  - Only pass-through (alias) `ExpressionStep`s without `arrayJoin` may sit between the sort and the aggregation. A `HAVING`, `WITH TOTALS`, `LIMIT BY`, or window step breaks the adjacency.
  - The aggregation is final, not in order, not `GROUPING SETS`, has no `overflow_row`, and has at least one key. The sort column must be an aggregate output.
  - The threshold merge additionally needs no collation and no `LowCardinality` key.
  - The count-based and result-based selections are disabled under `make_distributed_plan`. The result-based selection also needs no collation.
- **Notes:** It depends on `pushDownLimit` (entry 5) having set the sort limit first. The setting documentation warns that it can suppress exceptions raised while merging or finalizing pruned groups.

#### 7. `splitFilter` (`trySplitFilter`)
- **Source:** `src/Processors/QueryPlan/Optimizations/splitFilter.cpp`
- **Enabled by:** `query_plan_split_filter` (default `1`; expert-level debugging setting)
- **Rewrite:** It has two parts:
  - **(a) `trySplitJoin`.** For a `JoinStepLogical`, `ON` conjuncts that can be evaluated on one side alone are extracted into a new `FilterStep` named `Join filter` under that input (`JoinStepLogical::getFilterActions`).
  - **(b) Filter split.** A `FilterStep` is split by `ActionsDAG::splitActionsForFilter` into a minimal `FilterStep`, which computes only what the condition needs, and an `ExpressionStep` above it for the rest. The other expressions then run only on rows that pass.
- **Example:** `Filter(x > 0; outputs x, heavy(y))` ⇒ `Expression(heavy(y)) → Filter(x > 0)`. `JoinLogical(INNER, ON a.k = b.k AND a.v > 1)` ⇒ `JoinLogical(ON a.k = b.k) ← [Filter(a.v > 1) → A, B]`.
- **Conditions:**
  - (a): the join has two children, and the right child is not a `JoinStepLogicalLookup`. Allowed sides (`canPushDownFromOn`):
    - `ALL` `INNER`/`CROSS`/comma: both sides.
    - `ALL` `LEFT`: right side only. `ALL` `RIGHT`: left side only.
    - `SEMI`: both sides.
    - `ANTI`: only the opposite side (`LEFT ANTI` → right side).
    - `ANY` and others: none.
  - (b): the filter has no stateful functions, and the second part is non-trivial. With `query_plan_push_down_volume_reducing_functions`, volume-reducing functions (`length`, `empty`, ...) are kept in the filter part, so the split does not fight `pushDownVolumeReducingFunction`.

#### 8. `mergeExpressions` (`tryMergeExpressions`)
- **Source:** `src/Processors/QueryPlan/Optimizations/mergeExpressions.cpp`
- **Enabled by:** `query_plan_merge_expressions` (default `1`)
- **Rewrite:** `Expression → Expression` ⇒ one `Expression` with `ActionsDAG::merge`. `Filter → Expression` ⇒ one `Filter` over the merged DAG, deduplicated with `deduplicateSubtrees`. The merged description is `(<parent> + <child>)`.
- **Example:** `Filter(y > 1) → Expression(y = x * 2) → Read` ⇒ `Filter(x * 2 > 1) → Read`.
- **Conditions:** The parent has exactly one child. Not if the child DAG has `arrayJoin` and the parent has stateful functions or functions that are non-deterministic in the scope of the query. For example, `SELECT rowNumberInBlock() FROM (SELECT arrayJoin([1, 2]))` must not merge.
- **Notes:**
  - This is what lets a `Filter` reach the step below an `Expression`: `pushDownFilter` has no `ExpressionStep` case of its own.
  - The setting's documentation says it "merges consecutive filters", but the code merges expressions (and an expression into a filter). Consecutive filters are `mergeFilters`.

#### 9. `replaceAlwaysTrueFilter` (`tryReplaceAlwaysTrueFilter`)
- **Source:** `src/Processors/QueryPlan/Optimizations/mergeExpressions.cpp`
- **Enabled by:** `query_plan_replace_always_true_filter` (default `1`, new in 26.10)
- **Rewrite:** A `FilterStep` whose filter column is a constant that is always true, and which is removed from the output, becomes an `ExpressionStep` with the same DAG minus the filter column.
- **Example:** `Filter(1, removed) → Join` ⇒ `Expression → Join`.
- **Conditions:** `removesFilterColumn`. The filter node is an `ActionType::COLUMN` with `ConstantFilterDescription::always_true`.
- **Notes:** The motivation is join reordering: an always-true `FilterStep` above a join splits the join graph and stops reordering.

#### 10. `mergeFilters` (`tryMergeFilters`)
- **Source:** `src/Processors/QueryPlan/Optimizations/mergeExpressions.cpp`
- **Enabled by:** `query_plan_merge_filters` (default `1`)
- **Rewrite:** `Filter(p) → Filter(c)` ⇒ `Filter(and(c, p))` over the merged DAG. The new filter column is removed from the output. The original filter columns stay as outputs only where their filters did not remove them.
- **Example:** `Filter(b > 0) → Filter(a > 0) → Read` ⇒ `Filter(and(a > 0, b > 0)) → Read`.
- **Conditions:** Two adjacent `FilterStep`s with one child. Not if the child DAG has `arrayJoin`, or either DAG has stateful functions.
- **Notes:**
  - The comment in `Optimizations.h` ("breaks short-circuit logic, so it is disabled for now") is stale: the setting defaults to `1`.
  - According to the setting's documentation, short-circuiting is kept by `FilterStep` executing an `AND` chain as several consecutive filters (`splitAndChainIntoMultipleFilters`).
  - The setting documentation calls merging "required for the filter push-down to work properly with the analyzer".
  - `pushDownFilter` also calls `tryMergeFilters` directly to fuse two filters above a `ReadFromLocalParallelReplicaStep`.

#### 11. `pushDownFilter` (`tryPushDownFilter`)
- **Source:** `src/Processors/QueryPlan/Optimizations/filterPushDown.cpp`
- **Enabled by:** `query_plan_filter_push_down` (default `1`). Related settings:
  - `query_plan_filter_push_down_below_limit_by` (default `1`, read independently of `query_plan_enable_optimizations`).
  - `use_join_disjunctions_push_down` (default `1`), for partial `OR` push-down through joins.
  - `parallel_replicas_filter_pushdown` (default `1`), for the local parallel-replica plan.
- **Rewrite:** It moves a `FilterStep`, or the conjuncts of it that can be computed below, under its child. The pushed part becomes a new `FilterStep` (built by `ActionsDAG::splitActionsForFilterPushDown`) between the child and the grandchild. If every conjunct was pushed (the filter is now constant), the upper filter becomes an `ExpressionStep`. Below steps that change the number of rows, only deterministic conjuncts may be pushed (`step_changes_the_number_of_rows = true`).
- **Example:** `Filter(k > 5 AND s > 10) → Aggregating(keys k; s = sum(x))` ⇒ `Filter(s > 10) → Aggregating → Filter(k > 5)`.
- **Conditions:** The filter has one child and no stateful functions. How the filter is pushed depends on the step below it:

  | Step below the filter | What is pushed and restrictions |
  |---|---|
  | `AggregatingStep` / `MergingAggregatedStep` | Conjuncts on the `GROUP BY` keys only (`indexHint` conjuncts as `Implied`). Nothing if there are no keys, because of the row produced for an empty set (`empty_result_for_aggregation_by_empty_set`). For `GROUPING SETS`: nothing with `group_by_use_nulls`; nothing if some grouping set has no keys; the predicate's identifiers must be in every grouping set; index hints are dropped if their inputs are not. |
  | `LimitByStep` | Only if `query_plan_filter_push_down_below_limit_by`. Conjuncts on the `LIMIT BY` key columns, only with group `OFFSET` 0 and `LIMIT` ≥ 1, so that no non-empty group can be fully discarded. |
  | `CreatingSetsStep` / `DelayedCreatingSetsStep` | The whole filter moves below (the step is re-created with the new header). |
  | `TotalsHavingStep` | Only without a `HAVING` expression, and not for join runtime filters (`__applyFilter`). Conjuncts on columns that are not `AggregateFunction` columns. This knowingly changes the `TOTALS` row, matching the old AST-level push-down. |
  | `ArrayJoinStep` | Conjuncts that do not read the array-joined columns. Otherwise, once per `ArrayJoinStep` (`hasRelaxedFilterBelow`), a relaxed partial predicate (for example from an `OR` across several arrays' elements) is added below and the full filter stays above. Its inputs must be safe on more rows (`isColumnSafeOnMoreRows`: built only from sources and functions that cannot throw). |
  | `DistinctStep`, `BuildRuntimeFilterStep` | Conjuncts on the output columns, deterministic only. |
  | `JoinStep` / `FilledJoinStep` / `JoinStepLogical` | See the join rules below. |
  | `SortingStep`, `CreateSetAndFilterOnTheFlyStep` | Conjuncts on the output columns. The row count does not change, so non-deterministic conjuncts may also be pushed. |
  | `UnionStep` | The whole filter is cloned into every branch. Skipped if some branch's input header differs structurally from the union output, for example a diverging `Const`. |
  | `IntersectOrExceptStep` | The whole filter is cloned into every branch, with extra restrictions: not if the filter is sensitive to evaluation count, reads column representation (`isConstant`, ...), reads the `Dynamic`/`JSON` storage layout, reads a floating-point input, or reads values under a `NULL` mask; not if any branch can produce totals; the output header must be a permutation of the set key (same width and positional types). |
  | `FilterStep` above `ReadFromLocalParallelReplicaStep` | The two filters are fused with `tryMergeFilters`. |
  | `ReadFromLocalParallelReplicaStep` | Only with `parallel_replicas_filter_pushdown`. The filter is attached to the local plan with `addFilter`. Conjuncts that the remote replicas would miss and that could fix a column (`equals` / `isNotDistinctFrom`, which could enable read-in-order on one side only) stay above. |
  | `ReadFromMerge` | The filter is attached to the `Merge` table read with `addFilter` and swapped below it. |
  | `CommonSubplanStep` | Conjuncts on the output columns. |

  Join rules (`tryPushDownOverJoinStep`):
  - Never through `FULL` or `PASTE` joins.
  - The left side receives conjuncts on its own columns, except for `RIGHT` joins. The right side receives conjuncts on its own columns, except for `LEFT` joins.
  - Push-down to the right side is disabled for `ASOF`, for a `JoinStepLogicalLookup` or `FilledJoinStep` right side (StorageJoin, dictionary), and for a legacy `JoinStep` without `allowPushDownToRight`.
  - Conjuncts are also transferred across the join through **equivalence sets** of the equi-keys:
    - A conjunct on a key of a side that may receive filters is also copied to the other side, rewritten on that side's equivalent key. For example, `t1.id < 10` in `t1 LEFT JOIN t2 ON t1.id = t2.id` also filters `t2` by `t2.id < 10`.
    - Conjuncts on keys of the side that may not receive filters (the right side of a `LEFT` join) are not transferred. The exception is `LEFT SEMI` / `RIGHT SEMI` joins, where they are copied to the other side, provided the join does not change the types of the side they come from.
    - Legacy `JoinStep`: built from the key names of a single clause.
    - `JoinStepLogical`: built with a union-find over the `Equals` / `NullSafeEquals` keys, also through nested `INNER` `ALL`/`ANY` `JoinStepLogical` children, up to depth 32.
    - Keys qualify only with identical type names, and never for float, `Dynamic`, or `JSON` keys.
    - Cross-type keys qualify via a cast to their least supertype when that equals the join output type.
    - Expression keys such as `toDate(ts)` qualify when they are deterministic and computable twice.
  - `join_use_nulls` `toNullable` casts are reapplied or removed in the pushed predicate (`fix_predicate_for_join_logical_step`).
  - Runtime filters are kept out of a side that is only matched against.
  - A filter that is always false is sent to the side whose emptiness empties the join.
  - With `use_join_disjunctions_push_down`, once per join, a partial predicate implied by every `OR` branch is extracted per side, using columns whose type the join does not change.

- **Notes:**
  - There is no push-down through `WindowStep`, `FillingStep`, `CubeStep` / `RollupStep`, `LimitStep` / `OffsetStep`, or remote reads. The code comments that pushing through `WITH FILL` and `CUBE` would not be idempotent.
  - `ExpressionStep`s are crossed by first merging them into the filter (`mergeExpressions`), after which `splitFilter` can split the result again.
  - The second pass re-runs `mergeExpressions` + `mergeFilters` + `pushDownFilter` (+ `splitFilter`) after `convertOuterJoinToInnerJoinTransitively` and after adding join runtime filters. After runtime filters it runs even with `query_plan_filter_push_down = 0`.
