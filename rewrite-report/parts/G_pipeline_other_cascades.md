### Part 1: Pipeline

This part traces a `SELECT` from the query text to the executable pipeline on master (commit `87c4efdb4a00`). The old analyzer is gone: `InterpreterFactory` sends every `ASTSelectQuery`, `ASTSelectWithUnionQuery` and `ASTSelectIntersectExceptQuery` to `InterpreterSelectQueryAnalyzer` (`src/Interpreters/InterpreterFactory.cpp`). `enable_analyzer = 0` is accepted, but `normalizeAnalyzerSettings` (`executeQuery.cpp`) and `Context` (`src/Interpreters/Context.cpp`) both change it back to `1`.

#### Ordered pipeline

| # | Stage | What happens (rewrites only) | Where |
|---|---|---|---|
| 1 | Parse and substitute parameters | Parses the text into an AST. `ReplaceQueryParameterVisitor` replaces `{name:Type}` placeholders. | `executeQueryImpl`, `src/Interpreters/executeQuery.cpp` |
| 2 | Query-construction settings | `applyQueryConstructionSettings` and `wrapNestedConstructionSettings` wrap the query (or a subquery that has these settings in its own `SETTINGS` clause) as a derived table and add the outer `SELECT`/`WHERE`/`ORDER BY`/`LIMIT`/`OFFSET` taken from the settings `select`, `filter`, `order`, `sort`, `limit`, `offset` and `page`. `ReplaceQueryParameterVisitor` then runs a second time over the injected snippets. | `executeQuery.cpp` |
| 3 | `normalizeAnalyzerSettings` | Changes every `SETTINGS enable_analyzer = 0` / `allow_experimental_analyzer = 0` in the AST to `1`. | `executeQuery.cpp` |
| 4 | `normalizeDivision` | When `sql_compatible_division_for_integers` (default `false`) is on, rewrites `divide` to `divideExact`, so the meaning is fixed before the AST is stored or sent to other servers. Skipped for internal, DDL-on-cluster, backup/restore and secondary queries. | `src/Interpreters/normalizeDivision.cpp` |
| 5 | `ApplyWithGlobalVisitor` | With `enable_global_with_statement` (default `true`), copies the `WITH` clause of the first arm of a `UNION` into every other arm. The size of the copies is limited by `max_expanded_ast_elements` (default `500000`). | `src/Interpreters/ApplyWithGlobalVisitor.cpp` |
| 6 | `SelectIntersectExceptQueryVisitor` | Turns `INTERSECT` / `EXCEPT` chains into binary `ASTSelectIntersectExceptQuery` nodes. A bare `INTERSECT` or `EXCEPT` becomes `ALL` or `DISTINCT` according to `intersect_default_mode` / `except_default_mode` (default `ALL` for both). | `src/Interpreters/SelectIntersectExceptQueryVisitor.cpp` |
| 7 | `NormalizeSelectWithUnionQueryVisitor` | Flattens nested `UNION ALL` / `UNION DISTINCT` lists and sets the mode of a bare `UNION` from `union_default_mode`. The default is empty (`Unspecified`), so a bare `UNION` throws `EXPECTED_ALL_OR_DISTINCT`. | `src/Interpreters/NormalizeSelectWithUnionQueryVisitor.cpp` |
| 8 | `checkASTSizeLimits` | Checks the size limits of the AST. No rewrite. | `executeQuery.cpp` |
| 9 | `InterpreterSelectQueryAnalyzer` constructor: `normalizeAndValidateQuery` | Unwraps an `ASTSubquery`. When the caller passes `column_names` (for example `StorageView` or a materialized view reading only some columns), it wraps the query into `SELECT <columns> FROM (<query>)`. | `src/Interpreters/InterpreterSelectQueryAnalyzer.cpp` |
| 10 | `buildContext` | Adds the special scalars `_shard_num` / `_shard_count` for a shard. Turns `automatic_parallel_replicas_mode` off where it cannot apply. Turns `inject_random_order_for_select_without_order_by` off unless the stage is `Complete`. | same file |
| 11 | `buildQueryTree` | `QueryTreeBuilder` converts the AST into a query tree. Each query/union node gets its own context with its `SETTINGS` clause applied, and the `allow_experimental_shuffle_query` gate for `SHUFFLE` is checked. The tree is not optimized here. | `src/Analyzer/QueryTreeBuilder.cpp` |
| 12 | `QueryTreePassManager` (`buildQueryTreeAndRunPasses`) | `addQueryTreePasses` registers the passes (covered in another section). The first `QueryTreePassManager::resolve_passes_count` = 4 passes do the resolution: `QueryAnalysisPass`, `GroupingFunctionsResolvePass`, `AutoFinalOnQueryPass` and `RemoveUnusedProjectionColumnsPass`. If `ignore_ast_optimizations`, `is_create_view` or a `SECONDARY_QUERY` applies, only `runOnlyResolve` and then `DisableParallelReplicasPass` run, so a shard does not change its output header. Otherwise `runOnlyResolve` runs, `getResultColumnOrigins` is collected, and then `runFrom(resolve_passes_count)` runs all optimization passes. Last, `replaceStorageInQueryTree` puts the view source of an MV insert in place of the table. | `InterpreterSelectQueryAnalyzer.cpp`, `src/Analyzer/QueryTreePassManager.cpp` |
| 13 | `Planner` constructor | `buildPlannerContext` builds the `GlobalPlannerContext` from `findQueryForParallelReplicas`, `findTableForParallelReplicas`, `findTableUnionForParallelReplicas` and `collectFiltersForAnalysis`. The last one builds a plan over dummy tables and runs `QueryPlan::optimize` on it to compute the filter pushed down to every table (see Part 2). | `src/Planner/Planner.cpp`, `src/Planner/PlannerSteps.cpp` |
| 14 | Automatic parallel replicas builder (optional) | If `automatic_parallel_replicas_mode` is non-zero (default `0`), stores a closure that later builds a second plan with parallel replicas from a clone of the AST. The plan pass `considerEnablingParallelReplicas` compares the two plans. | `buildQueryPlanForAutomaticParallelReplicas`, `InterpreterSelectQueryAnalyzer.cpp` |
| 15 | `Planner::buildQueryPlanIfNeeded` | `buildPlanForUnionNode` / `buildPlanForQueryNode` turn the query tree into a logical `QueryPlan`. Planner-level rewrites happen here (trivial count/min/max, `HAVING`→`WHERE`, decorrelation, `IN`→join, `PREWHERE` / row-policy placement, distributed reads, and so on; see Part 2). Storages get `read` calls, where `StorageDistributed` and the others do their own rewrites. | `src/Planner/Planner.cpp`, `src/Planner/PlannerJoinTree.cpp`, `src/Planner/PlannerSteps.cpp` |
| 16 | `applyDistributedPlanFallbackIfNeeded` | Only with `make_distributed_plan` (default `false`, beta): decides on the unoptimized plan whether it can be distributed. If it cannot, it falls back to local execution (`distributed_plan_fallback_to_local_execution`, default `true`). | `InterpreterSelectQueryAnalyzer.cpp`, `QueryPlan::applyDistributedPlanFallbackToLocal` |
| 17 | `QueryPlan::optimize` | Runs `tryRemoveRedundantSorting`, then `optimizeTreeFirstPass`, then `optimizeTreeSecondPass` (which contains the Cascades optimizer, see Part 3), then `addStepsToBuildSets`, then `resolveMaterializingCTEs`. The last two are skipped when `make_distributed_plan` is on. Called up front from `InterpreterSelectQueryAnalyzer::buildQueryPipeline` so the time is attributed to `QueryPlanOptimizeMicroseconds`. | `src/Processors/QueryPlan/QueryPlan.cpp`, `.../Optimizations/optimizeTree.cpp` |
| 18 | `QueryPlan::buildQueryPipeline(do_optimize = false)` | With `make_distributed_plan`, `convertToDistributed` → `cutIntoDistributedPlan` → `makeDistributedPlan` splits the plan into stages at the exchange steps. Then the processors are built. | `QueryPlan.cpp`, `.../Optimizations/makeDistributed.cpp` |

A shard that receives a serialized plan (`serialize_query_plan`, default `false`) skips stages 9–15. `executeQuery.cpp` calls `QueryPlan::makeSets`, `resolveStorages`, `applyDistributedPlanFallbackToLocal` and `QueryPlan::optimize` on the deserialized plan.

#### Other callers of `QueryTreePassManager`

| Caller | Passes registered / run | Purpose |
|---|---|---|
| `InterpreterSelectQueryAnalyzer.cpp` `buildQueryTreeAndRunPasses` | All passes. Only `runOnlyResolve` for secondary queries, `CREATE VIEW` and `ignore_ast_optimizations`. | Main path (stage 12). |
| `MutationsInterpreter.cpp` `prepareQueryAffectedQueryTree` | All passes via `run`, with `allow_compound_table_identifier_qualification = false` | The `SELECT count()` (or deleted rows per command) over the rows affected by mutation commands. Not restricted. |
| `StorageView.cpp` `getUnderlyingMergeTreeStorageForParallelReplicas` | `runOnlyResolve` | Resolves the view body only to find the `MergeTree` table under it that parallel replicas can read, and to reject correlated subqueries. Not used for planning. |
| `PlannerProjectionAnalysis.cpp` `resolveProjectionQuery` | `runOnlyResolve` | Resolves the query of a `PROJECTION`. The comment explains that an optimization pass could change a stored expression (for example `GROUP BY -c0` into `GROUP BY c0`). |
| `Analyzer/Resolve/evaluateScalarSubqueryIfNeeded.cpp` | All passes via `run` | A scalar subquery is executed while the outer query is being analyzed, so its tree gets the full pass list, with parallel replicas off in every nested context, before an `InterpreterSelectQueryAnalyzer` is built from it. |
| `InterpreterExplainQuery.cpp` `explainQueryTree` | `run(tree, passes)`: by default all passes for `EXPLAIN QUERY TREE` (`run_passes = 1`, `passes = -1`; `dump_passes` lists them). For `EXPLAIN SYNTAX`, only if `run_query_tree_passes = 1` (default `0`), up to `query_tree_passes`. | Explain output. |
| `InterpreterExplainQuery.cpp` `ExplainAnalyzedSyntaxMatcher` | All passes; the tree is converted back to AST | `EXPLAIN AST optimize = 1`, and the `run_query_tree_passes` branch of `EXPLAIN SYNTAX`. |

Single passes also run outside the manager:
- `QueryAnalysisPass` resolves standalone trees in `buildFilterQueryTree` (`src/Planner/Utils.cpp`), `StorageDistributed` (the `remote` table function), `StorageMerge` and `ConstraintsDescription`.
- `LogicalExpressionOptimizerPass` optimizes row-policy and `additional_table_filters` filters in `buildFilterInfo` (`src/Planner/Utils.cpp`).
- `DisableParallelReplicasPass` runs on shard queries (stage 12) and in `StorageMergeTreeAnalyzeIndexes.cpp`. There the comment says `addQueryTreePasses` does not run on the predicate tree of `mergeTreeAnalyzeIndexes`, so the pass is called explicitly to stop a correlated subquery from being read with parallel replicas.

#### Other callers of `QueryPlan::optimize`

Sub-plans are optimized on their own, not as part of the outer plan:
- the dummy-table plan of `collectFiltersForAnalysis` (`PlannerSteps.cpp`, with `build_sets = false`, `materialize_ctes = false`, `make_distributed_plan = false`, `keep_logical_steps = true`);
- the plan of a sealed view, in `ReadFromSealedViewStep` (`StorageView.cpp`);
- the child plans of `StorageMerge`;
- a child plan in `JoinStepLogical.cpp`;
- `DistributedPlanSets.cpp`;
- the set plan of `optimizeLazyFinal.cpp`;
- `StorageDistributed::getFilterFromQuery` (`INSERT INTO dist SELECT ... FROM <cluster storage>`);
- `WhatIfEstimator.cpp`;
- `EXPLAIN PLAN` / `PIPELINE`;
- the automatic parallel replicas candidate plan (`build_sets = false`, `query_plan_optimize_primary_key = false`, `optimize_projection = false`).

### Part 2: Rewrites outside the pass managers

The entries are grouped by area. Each setting default was checked against its `DECLARE` in `src/Core/Settings.cpp`. "No setting" means the rewrite always applies when its preconditions hold.

#### A. Planner-level rewrites (`src/Planner/`)

#### `Constant WHERE removal`
- **Source:** `src/Planner/Planner.cpp` (`Planner::buildPlanForQueryNode`)
- **Enabled by:** no setting
- **Rewrite:** If `tryExtractConstantFromConditionNode` shows that `WHERE` is constantly true, the `WHERE` is removed.

#### `QUALIFY → HAVING, HAVING → WHERE`
- **Source:** `src/Planner/Planner.cpp` (`Planner::buildPlanForQueryNode`)
- **Enabled by:** no setting
- **Rewrite:** If there are no window functions, `QUALIFY` is merged into `HAVING` (`mergeConditionNodes`). If there is no aggregation (no `GROUP BY` and no aggregates), `HAVING` is merged into `WHERE`. The merged condition can then be pushed down and used for index analysis.

#### `optimize_trivial_count_query`
- **Source:** `src/Planner/PlannerJoinTree.cpp` (`getTrivialCountAggregate`, `applyTrivialCountIfPossible`)
- **Enabled by:** `optimize_trivial_count_query` (default `true`)
- **Rewrite:** A single-table `SELECT count() FROM t` (exactly one aggregate, which is `count`; no `WHERE`, `PREWHERE` or `GROUP BY`; no `FINAL`/`SAMPLE`/`STREAM`; no `arrayJoin` in the argument) is replaced by a `ReadFromPreparedSource` step "Optimized trivial count". It emits one aggregate state built from `IStorage::totalRowsInSnapshot`, at `WithMergeableState`. Before it checks the row count, it sets `SelectQueryInfo::optimize_trivial_count`, so storages that count in `read` (files, object storage) can use it even when the rewrite itself does not apply.
- **Notes:** Turned off by `empty_result_for_aggregation_by_empty_set`, on parallel-replica followers, under custom-key parallel replicas, and when `make_distributed_plan` and `enable_cascades_optimizer` are both on (Cascades cannot clone the step). Otherwise it turns parallel replicas off for the query.

#### `optimize_trivial_count_with_sparsity_filter`
- **Source:** `src/Planner/PlannerJoinTree.cpp` (`applyTrivialCountWithSparsityFilterIfPossible`)
- **Enabled by:** `optimize_trivial_count_with_sparsity_filter` (default `true`, beta)
- **Rewrite:** `SELECT count() FROM t WHERE <pred>`, where `<pred>` splits the rows exactly into default and non-default values of one column (`classifySparsityPredicate`), is answered from the per-column `num_defaults` / `num_rows` counters (`IStorage::getColumnDefaultnessStats`) without a scan. It requires a `WHERE`, so it is the counterpart of the plain trivial count.

#### `optimize_trivial_min_max_query`
- **Source:** `src/Planner/PlannerJoinTree.cpp` (`applyTrivialMinMaxIfPossible`)
- **Enabled by:** `optimize_trivial_min_max_query` (default `true`)
- **Rewrite:** `SELECT min(c), max(c), count(), count(c) FROM t` with no `WHERE`/`PREWHERE`/`GROUP BY` is answered from `IStorage::getMinMaxCountStatistics` with a single "Optimized trivial min/max" source step. Today only Iceberg manifests provide these statistics.
- **Notes:** Turned off under `make_distributed_plan` together with `enable_cascades_optimizer`.

#### `optimize_trivial_group_by_limit_query`
- **Source:** `src/Planner/Planner.cpp`, `src/Analyzer/TrivialGroupByLimit.cpp` (`getTrivialGroupByLimit`)
- **Enabled by:** `optimize_trivial_group_by_limit_query` (default `true`)
- **Rewrite:** For `SELECT ... GROUP BY k LIMIT n [OFFSET o]` with nothing between the aggregation and the `LIMIT` (no `HAVING`/`ORDER BY`/`QUALIFY`/`LIMIT BY`/`DISTINCT`/window/`arrayJoin`), the aggregation is capped at `n + o` keys. The cap goes only into the parameters of this `AggregatingStep`. With aggregate functions the cap is used only when this node does both aggregation stages. It is not used when `exact_rows_before_limit` is on, when the plan may be split by `make_distributed_plan`, or when a tighter `max_rows_to_group_by` applies. If the `GROUP BY` top-K heap applies, the heap is used instead.

#### `enable_group_by_top_k_optimization` (Planner part)
- **Source:** `src/Planner/PlannerSteps.cpp` (`applyTopKPushdownToPartialAggregation`)
- **Enabled by:** `enable_group_by_top_k_optimization` (default `true`). Limited by `query_plan_max_limit_for_top_k_optimization` (default `1000`) and a hard cap of `100000`.
- **Rewrite:** For `GROUP BY keys ORDER BY <prefix of keys> LIMIT K`, gives the `AggregatingStep` a bounded top-K heap, so rows that cannot make the top `K` are not inserted into the hash table.
- **Notes:** Off under `make_distributed_plan` and `exact_rows_before_limit`, and with `HAVING`/window/`QUALIFY`/`TOTALS`/`ROLLUP`/`CUBE`/`GROUPING SETS`/`INTERPOLATE`. There is a plan-level counterpart, `tryOptimizeGroupByTopK`.

#### `rewrite_in_to_join`
- **Source:** `src/Planner/PlannerSteps.cpp` (`addInToJoinStepsIfPossible`), `src/Planner/PlannerUncorrelatedSubqueries.cpp` (`mayEvaluateInWithJoin`, `canRewriteInToJoin`)
- **Enabled by:** `rewrite_in_to_join` (default `false`, experimental)
- **Rewrite:** An uncorrelated `x IN (subquery)` / `x NOT IN (subquery)` in `WHERE`, the projection, `GROUP BY`, `HAVING`, `WINDOW`, `QUALIFY`, `ORDER BY` or `LIMIT BY` is planned as a semi/anti `JoinStepLogical` instead of a prepared set. The subquery then takes part in join reordering.
- **Notes:** Not applied to `nullIn`/`globalIn`, to steps that can produce totals, or to plans with correlated expressions. Not applied under parallel replicas unless `parallel_replicas_for_queries_with_multiple_tables` is set.

#### `rewrite_intersect_except_distinct_to_join`
- **Source:** `src/Planner/Planner.cpp` (`buildIntersectOrExceptDistinctAsJoin`)
- **Enabled by:** `rewrite_intersect_except_distinct_to_join` (default `true`)
- **Rewrite:** `INTERSECT DISTINCT` becomes an `INNER ANY` join and `EXCEPT DISTINCT` a `LEFT ANTI` join. Both join on all columns with `<=>` and use a `DistinctStep`. They replace `IntersectOrExceptStep`. Not used when an arm can produce totals.

#### `Preliminary DISTINCT for UNION DISTINCT`
- **Source:** `src/Planner/Planner.cpp` (`Planner::buildPlanForUnionNode`)
- **Enabled by:** no setting (`preliminaryDistinctIsUseful` depends on `max_threads`)
- **Rewrite:** Adds a parallel "Preliminary DISTINCT" below the final `DISTINCT` of a `UNION DISTINCT`.

#### `Decorrelation of correlated subqueries`
- **Source:** `src/Planner/PlannerCorrelatedSubqueries.cpp` (`buildQueryPlanForCorrelatedSubquery`)
- **Enabled by:** always on for correlated subqueries. Tuned by `correlated_subqueries_substitute_equivalent_expressions` (default `true`), `correlated_subqueries_default_join_kind` (default `right`) and `correlated_subqueries_use_in_memory_buffer` (default `true`).
- **Rewrite:** Implements "Unnesting Arbitrary Queries": the implicit dependent join is pushed down and then replaced by a `CROSS JOIN`, or by an equi-join where equivalent expressions can be substituted from the filters. The input of the outer query can be shared through an in-memory buffer.
- **Notes:** `make_distributed_plan` turns `correlated_subqueries_use_in_memory_buffer` off.

#### `collectFiltersForAnalysis`
- **Source:** `src/Planner/PlannerSteps.cpp`, used by `Planner::Planner` and `Planner::buildPlanForQueryNode`
- **Enabled by:** no setting. Runs only if the query reads a `Distributed`, `View` or cluster storage, a `Merge` table with such a child, or `MergeTree` when the parallel-replicas row estimate is active (`parallel_replicas_min_number_of_rows_per_replica > 0`).
- **Rewrite:** Replaces every table expression with a dummy table, plans and optimizes the whole query (filter push-down through joins), and reads the filter that reached each `ReadFromDummy`. The results go into `GlobalPlannerContext::filters_for_table_expressions`, and `buildPlanForQueryNode` sets them as `filter_actions_dag` / `prewhere_info` of each table. `optimize_skip_unused_shards`, `_path`/`_file` pruning of cluster engines, and parallel-replicas estimation depend on them.

#### `Row-policy / additional filter placement`
- **Source:** `src/Planner/PlannerJoinTree.cpp` (`buildRowPolicyFilterIfNeeded`, `buildAdditionalFiltersIfNeeded`), `src/Planner/Utils.cpp` (`buildFilterInfo`)
- **Enabled by:** present row policies / `additional_table_filters`
- **Rewrite:** Every such filter goes through `LogicalExpressionOptimizerPass` (for example an `OR` chain of equalities becomes `IN`). When `canPushDownRowPolicyFilter` allows it, the row policy becomes the `row_level_filter` of the read, which is evaluated before `PREWHERE`. Otherwise it becomes a `FilterStep` above the read. A `PREWHERE` on a `View` becomes a filter step above the plan of the view, which `QueryPlan::tryMoveRootFilterToPrewhere` later moves into the read.

#### `pushOrderByIntoView`
- **Source:** `src/Planner/PlannerJoinTree.cpp`
- **Enabled by:** no setting
- **Rewrite:** For a single-table outer query over a transparent `VIEW` (one `SELECT` over one table, with no join, aggregation, `DISTINCT`, window, `ORDER BY` or `LIMIT` of its own), the outer `ORDER BY` + `LIMIT` is copied into the inner query. For a view over `Distributed`, the shards can then sort and limit, and the initiator merges sorted streams.
- **Notes:** Not used with `OFFSET`, `WITH TIES`, `WITH FILL`, `LIMIT BY`, `FINAL`/`SAMPLE`/`STREAM` on the view, or `additional_table_filters`.

#### `optimize_trivial_view_pushdown_to_distributed`
- **Source:** `src/Planner/PlannerJoinTree.cpp` (`StorageView::tryGetUnderlyingDistributed`)
- **Enabled by:** `optimize_trivial_view_pushdown_to_distributed` (default `true`)
- **Rewrite:** For a trivial view over a `Distributed` table (projection only, no aggregation, ordering or join), the view body is inlined into the query tree and the read goes to the `Distributed` table, so every shard gets the whole outer query.
- **Notes:** Not used with `distributed_group_by_no_merge` or `build_logical_plan`. Shard pruning by `optimize_skip_unused_shards` does not happen for this read, because the stale filter is cleared.

#### `needRewriteQueryWithFinal`
- **Source:** `src/Planner/PlannerJoinTree.cpp`, `src/Storages/ReadFinalForExternalReplicaStorage.cpp`
- **Enabled by:** storage decision (only `MaterializedPostgreSQL` returns `true`)
- **Rewrite:** Adds `FINAL` to the table expression modifiers of the read.

#### `force_aggregation_in_order`
- **Source:** `src/Planner/PlannerSteps.cpp` (`addAggregationStep`)
- **Enabled by:** `force_aggregation_in_order` (default `false`)
- **Rewrite:** Gives the `AggregatingStep` a sort description over the `GROUP BY` keys, as if the input were sorted by them (not for `GROUPING SETS` or an overflow row).
- **Notes:** `optimize_read_in_order` (default `true`), `optimize_aggregation_in_order` (default `false`) and `optimize_move_to_prewhere` (default `true`) are not decided in the Planner. They are read into `QueryPlanOptimizationSettings` and applied by plan passes (covered in another section).

#### B. Other single-node rewrites

#### `optimize_trivial_insert_select`
- **Source:** `src/Interpreters/InterpreterInsertQuery.cpp` (`applyTrivialInsertSelectOptimization`)
- **Enabled by:** `optimize_trivial_insert_select` (default `false`)
- **Rewrite:** For `INSERT INTO t SELECT ... FROM ...` where every arm is a trivial select joined by `UNION ALL`, the `SELECT` runs with `max_threads` set to the effective `max_insert_threads`, and its block size is aligned with the insert block size, so no squashing is needed.

#### `optimize_count_from_files`
- **Source:** `src/Storages/StorageFile.cpp`, `src/Storages/StorageURL.cpp`, `src/Storages/ObjectStorage/StorageObjectStorage.cpp`
- **Enabled by:** `optimize_count_from_files` (default `true`)
- **Rewrite:** When the Planner set `optimize_trivial_count`, or no column is requested and there is no `PREWHERE`, the read only counts rows (`need_only_count`) from the format metadata instead of decoding data. Not used with a row-level filter or row-dependent virtual columns.

#### `optimize_trivial_approximate_count_query`
- **Source:** `src/Storages/RocksDB/StorageEmbeddedRocksDB.cpp`
- **Enabled by:** `optimize_trivial_approximate_count_query` (default `false`)
- **Rewrite:** Answers a trivial `count()` over `EmbeddedRocksDB` from the RocksDB estimate of the number of keys.

#### C. `PREWHERE` candidate selection

#### `MergeTreeWhereOptimizer`
- **Source:** `src/Storages/MergeTree/MergeTreeWhereOptimizer.cpp`. Invoked only from the plan pass `optimizePrewhere` (`src/Processors/QueryPlan/Optimizations/optimizePrewhere.cpp`), not from the Planner.
- **Enabled by:** `optimize_move_to_prewhere` (default `true`). With `FINAL`, also `optimize_move_to_prewhere_if_final` (default `true`). Tuned by `move_all_conditions_to_prewhere` (default `true`), `move_primary_key_columns_to_end_of_prewhere` (default `true`), `allow_reorder_prewhere_conditions` (default `true`), `optimize_move_to_prewhere_respect_short_circuit` (default `true`), `enable_multiple_prewhere_read_steps` (default `true`), `use_statistics` and `apply_string_filters_during_scan`. An existing `PREWHERE` is extended only with `optimize_prewhere_after_pushdown` (default `false`).
- **Rewrite:** Moves conjuncts of the filter `ActionsDAG` above the read into `PREWHERE`:
  1. `analyzeImpl` flattens the `AND` chain. Conjuncts that read the same column set are grouped (by physical column when a condition that may throw follows a guard).
  2. A conjunct is not viable if it is constant, reads `arrayJoin` results, contains `GLOBAL IN`, reads non-sorting-key columns under `FINAL`, reads columns without `PREWHERE` support, or reads all queried columns. The last rule has an exception for a string scan filter or `__topKFilter`.
  3. Candidates are ordered by the tuple (`!viable`, `expensive`, `!good`, `-min_position_in_primary_key`, `is_runtime_filter`, `bytes_per_rejected_row`, number of columns). "Good" means `column = constant` beyond a threshold. `bytes_per_rejected_row` is cost / (1 − selectivity) when statistics exist, otherwise the column size.
  4. `optimizeImpl` moves the best viable candidate greedily. An expensive one is moved only when nothing cheaper remains. A must-follow condition is moved only after the conditions before it. Without `move_all_conditions_to_prewhere`, it stops once the moved columns exceed 10% of the queried bytes (25% of the queried columns for compact parts).
  5. Primary-key conditions are put at the end of `PREWHERE`.

#### D. Distributed query rewrites (`StorageDistributed`, `buildQueryTreeForShard`, `ClusterProxy`)

#### `optimize_skip_unused_shards`
- **Source:** `src/Storages/StorageDistributed.cpp` (`getQueryProcessingStage`, `getOptimizedCluster`, `skipUnusedShardsWithAnalyzer`)
- **Enabled by:** `optimize_skip_unused_shards` (default `false`). Related: `force_optimize_skip_unused_shards` (default `0`), `optimize_skip_unused_shards_limit` (default `1000`), `optimize_skip_unused_shards_nesting` (default `0`), `force_optimize_skip_unused_shards_nesting`, `allow_nondeterministic_optimize_skip_unused_shards` (default `false`).
- **Rewrite:** `evaluateExpressionOverConstantCondition` evaluates the sharding key over the filter collected for the table (`collectFiltersForAnalysis`) and gets at most `limit` key values. `createSelector` maps them to shards, and the query is sent only to those shards (`query_info.optimized_cluster`). `ClusterProxy::executeQuery` decrements the `*_nesting` settings for nested `Distributed` tables.

#### `optimize_skip_unused_shards_rewrite_in`
- **Source:** `src/Interpreters/ClusterProxy/executeQuery.cpp`, `src/Interpreters/OptimizeShardingKeyRewriteInVisitor.cpp`
- **Enabled by:** `optimize_skip_unused_shards_rewrite_in` (default `true`). Needs a pruned cluster, more than one shard, and a single-column sharding key.
- **Rewrite:** For each shard, `sharding_key IN (...)` keeps only the values that map to that shard.

#### `Distributed processing stage choice`
- **Source:** `src/Storages/StorageDistributed.cpp` (`chooseQueryProcessingStage`, `getOptimizedQueryProcessingStageAnalyzer`)
- **Enabled by:** `distributed_group_by_no_merge` (default `0`), `optimize_distributed_group_by_sharding_key` (default `true`, also needs `optimize_skip_unused_shards`), `distributed_push_down_limit` (default `1`)
- **Rewrite:** Chooses how far the shards process the query.
  - `distributed_group_by_no_merge = 1`: shards go to `Complete` and the initiator concatenates.
  - `= 2`: `WithMergeableStateAfterAggregation[AndLimit]`.
  - One shard: `Complete`.
  - `GROUP BY` / `DISTINCT` / `LIMIT BY` that cover the sharding key: `Complete`, or `WithMergeableStateAfterAggregation[AndLimit]` when there is an `ORDER BY`/`LIMIT`.
  - Otherwise `WithMergeableState`.
  - The shard-final stages are not used with `WITH TOTALS`/`ROLLUP`/`CUBE`, window functions or `extremes`.

#### `prefer_global_in_and_join` (Distributed)
- **Source:** `src/Storages/StorageDistributed.cpp` (`buildQueryTreeDistributed`, `RewriteInToGlobalInVisitor`, `rewriteJoinToGlobalJoinIfNeeded`)
- **Enabled by:** `prefer_global_in_and_join` (default `false`)
- **Rewrite:** In the query sent to the shards, `IN` in `WHERE` over a subquery that reads a non-`Distributed` table becomes `globalIn`. A join whose right side is not `Distributed` becomes `GLOBAL`.

#### `distributed_product_mode` / `GLOBAL IN` / `GLOBAL JOIN`
- **Source:** `src/Storages/buildQueryTreeForShard.cpp` (`DistributedProductModeRewriteInJoinVisitor`, `executeSubqueryNode`, `buildQueryTreeForShard`)
- **Enabled by:** `distributed_product_mode` (default `deny`); also `prefer_global_in_and_join`
- **Rewrite:** For a `Distributed` table with 2 or more shards inside a local `IN`/`JOIN` of a query sent to shards:
  - `deny` throws `DISTRIBUTED_IN_JOIN_SUBQUERY_DENIED`.
  - `local` replaces it with its remote table (`StorageDummy`).
  - `global` (or `prefer_global_in_and_join`) changes the `IN` to `globalIn` / the join locality to `Global`.
  - `allow` leaves it unchanged.

  Then every `GLOBAL IN` / `GLOBAL JOIN` subquery is executed on the initiator into a temporary table `_data_<hash>`, which the tree refers to. The same subquery is materialized once. A `PREWHERE` bound to the broadcast table is moved into the subquery of the `GLOBAL JOIN`.

#### `enable_add_distinct_to_in_subqueries`
- **Source:** `src/Storages/buildQueryTreeForShard.cpp` (`addDistinctRecursively`)
- **Enabled by:** `enable_add_distinct_to_in_subqueries` (default `false`)
- **Rewrite:** Sets `DISTINCT` on the subquery of a `GLOBAL IN` (recursively through `UNION ALL`) before it is materialized, so fewer rows are sent.

#### `optimize_const_name_size` (shard query)
- **Source:** `src/Storages/buildQueryTreeForShard.cpp` (`ReplaceLongConstWithScalarVisitor`)
- **Enabled by:** `optimize_const_name_size` (default `256`; negative disables)
- **Rewrite:** In the query sent to remote servers, a constant whose text is longer than the threshold is replaced by `__getScalar('<hash>')`, and its value is sent as a scalar. `LIMIT`/`OFFSET`/`WITH FILL` constants and `grouping` state arguments are kept. The same setting shortens the planner's action names of constants (`PlannerActionsVisitor.cpp`).

#### `Shard query cleanup`
- **Source:** `src/Storages/buildQueryTreeForShard.cpp`, `src/Storages/StorageDistributed.cpp`
- **Enabled by:** no setting
- **Rewrite:** `inlineAliasColumns` replaces `ALIAS` columns with their expressions. `createUniqueAliasesIfNecessary` adds unique aliases. The `SETTINGS` clause is removed (the settings travel with the context). `removeGroupingFunctionSpecializations` turns `__groupingFor*` back into `grouping`. `JOIN USING` keys that no shard can resolve are rejected.

#### `prefer_localhost_replica`
- **Source:** `src/Interpreters/ClusterProxy/SelectStreamFactory.cpp` (`createForShard`)
- **Enabled by:** `prefer_localhost_replica` (default `true`)
- **Rewrite:** For a local shard, a local plan is built instead of a `ReadFromRemote` connection to itself. Not used with parallel replicas.

#### `Parallel replicas query selection`
- **Source:** `src/Planner/findParallelReplicasQuery.cpp`, `src/Planner/PlannerJoinTree.cpp`
- **Enabled by:** `enable_parallel_replicas` (alias of `allow_experimental_parallel_reading_from_replicas`, default `0`); `parallel_replicas_plan_based` (default `true`) selects the plan-based path instead
- **Rewrite:** On the analyzer path, `findQueryForParallelReplicas` chooses the deepest query node that can be processed up to `WithMergeableState` on replicas. `buildQueryTreeForShard` (with `allow_global_join_for_right_table = true`) rewrites it and sends it with `executeQueryWithParallelReplicas`. With `parallel_replicas_plan_based`, the plan pass `applyParallelReplicas` does this instead. The Planner turns parallel replicas off for shapes it cannot handle: `IN` subqueries without `parallel_replicas_allow_in_with_subquery`, `FINAL`, `additional_table_filters` without plan shipping, and joins with a custom key.

#### `parallel_distributed_insert_select`
- **Source:** `src/Storages/StorageDistributed.cpp` (`distributedWrite`, `distributedWriteBetweenDistributedTables`, `distributedWriteFromClusterStorage`)
- **Enabled by:** `parallel_distributed_insert_select` (default `2`)
- **Rewrite:** `INSERT INTO dist_a SELECT ... FROM dist_b` on the same cluster becomes a per-shard `INSERT INTO local_a SELECT ... FROM local_b` run on every shard (`1` runs only the `SELECT` on the shards, `2` the whole `INSERT SELECT`). When the source is a cluster storage (`distributedWriteFromClusterStorage`), `getFilterFromQuery` optimizes an analysis-only plan of the `SELECT` to get the pushed-down predicate for the task iterator of the source.

#### E. External databases

#### `transformQueryForExternalDatabase`
- **Source:** `src/Storages/transformQueryForExternalDatabase.cpp`. Called by `StorageMySQL`, `StoragePostgreSQL`, `StorageSQLite`, `StorageMSSQL`, `StorageOracle` and `StorageXDBC`.
- **Enabled by:** always for these engines; `external_table_strict_query` (default `false`), `external_storage_push_down_limit` (default `true`)
- **Rewrite:** Builds a new `SELECT <used columns> FROM db.table [WHERE ...] [LIMIT ...]` from the query tree (`getASTForExternalDatabaseFromQueryTree`).
  - Constant subexpressions are folded with `TreeRewriter::analyze`.
  - Only the compatible conjuncts of `WHERE` (and `PREWHERE`) are pushed down. The checks cover the dialect: `NUL` bytes, escaping, non-finite floats, `UUID` ranges, `Array`/`Map` literals, `NULL` members of `IN` sets, and the MSSQL literal range. `NULL` members are removed from `IN` sets where possible.
  - `LIMIT` (as `offset + length`) is pushed down only when the whole `WHERE` was copied and the query shape passes `isLimitPushDownSafe`.
  - With `external_table_strict_query`, an expression that cannot be pushed down throws instead of being evaluated locally.

#### F. Legacy `TreeRewriter` / `TreeOptimizer`

#### `TreeRewriter::analyze` (expression-level, still live)
- **Source:** `src/Interpreters/TreeRewriter.cpp`
- **Enabled by:** see below
- **Rewrite:** Callers are no longer `SELECT` queries. They are standalone expression ASTs: column defaults and materialized columns (`InterpreterCreateQuery`, `MaterializedColumnDependencies`), TTL (`TTLDescription`), skip and text indexes (`MutationsInterpreter`, `MergeTreeIndexTextPrePostProcessorUtils`), the sharding key (`StorageDistributed::buildShardingKeyExpression`), `PartsSplitter`, `ReadFromObjectStorageStep`, `TableJoin`, `InterpreterInsertQuery`, `MergeTreeData`, `ConstantExpressionTemplate` (`Values` format), and `transformQueryForExternalDatabase`. On these expressions `TreeRewriter::normalize` still applies:
  - the `count_distinct_implementation` customizations, and `rewrite_count_distinct_if_with_count_distinct_implementation` (default `false`);
  - `transform_null_in` (default `false`);
  - `aggregate_functions_null_for_empty` (default `false`) with the `-OrNull` move;
  - `FunctionNameNormalizer` (`normalize_function_names`, default `true`; not for secondary queries);
  - `ComparisonTupleEliminationVisitor` when `optimize_move_to_prewhere` is on;
  - `QueryNormalizer` (alias substitution);
  - `TreeOptimizer::optimizeIf` (constant `if` folding, and `optimize_if_chain_to_multiif`, default `false`, only when the `LowCardinality` result-type issue does not apply). `MergeTreeIndexTextPrePostProcessorUtils.cpp` also calls `optimizeIf` directly.
- **Notes:** The `SELECT`-level part (`TreeRewriter::analyzeSelect`, `TreeOptimizer::apply` and its visitors: `optimizeGroupBy`, `optimizeDuplicatesInOrderBy`, `optimizeWithConstraints`, `optimizeDateFilters`, and so on) is called only from `InterpreterSelectQuery` / `InterpreterSelectWithUnionQuery`, `JoinedTables`, `PredicateRewriteVisitor` and the `transformQueryForExternalDatabase` gtest. `InterpreterFactory` sends no `SELECT` to those interpreters. The only other branches that use them (`ObfuscateSource`, `TableFunctionObfuscate`) depend on `allow_experimental_analyzer = 0`, which can no longer happen. So none of those AST optimizations run on master.

### Part 3: Cascades optimizer

**Source:** `src/Processors/QueryPlan/Optimizations/Cascades/` (`ARCHITECTURE.md`, `Optimizer.cpp`, `Rule.h`, `Task.cpp`, `Memo.cpp`, `Group.cpp`, `Cost.cpp`, `Properties.cpp`, `StatisticsDerivation.cpp`, `Rules/*.cpp`).

#### When it runs

- **Settings:**
  - `enable_cascades_optimizer` (default `false`, tier `EXPERIMENTAL`, added in 26.8).
  - `make_distributed_plan` (default `false`, tier `BETA`).
  - `cascades_aggregation_pushdown` (default `true`, `BETA`) controls whether the `AggregationPushdown` rule is registered.

  Cascades is active only when both `make_distributed_plan = 1` and `enable_cascades_optimizer = 1`. The setting alone does not change single-node planning.
- **Call site:** `optimizeTreeSecondPass` (`optimizeTree.cpp`), after these steps:
  - `applyParallelReplicas`;
  - the text-index rewrite;
  - the `optimizeReadInOrder` / `optimizeDistinctInOrder` traversal (both skipped under `make_distributed_plan`);
  - `convertLogicalJoinToPhysical`;
  - `lowerArrayJoinFunctions`;
  - the runtime-filter expression merge;
  - `optimizeJoinLazyIndexing`.

  So the join order (`optimizeJoin`), filter push-down and runtime filters are already fixed. The call is `checkCascadesSupported(root)` (from `makeDistributed.cpp`), then `CascadesOptimizer(query_plan, settings).optimize()`. After it come the aggregate projections and the rest of the second pass. It does not run on a plan that already has logical exchanges (`planContainsLogicalExchange`).
- **Interaction with `make_distributed_plan`:**
  - When Cascades is active, the rule-based `tryMakeDistributedJoin` / `tryMakeDistributedAggregation` / `tryMakeDistributedSorting` / `tryMakeDistributedRead` in the same pass are skipped.
  - `applyDistributedPlanFallbackToLocal` uses `getReasonNodeCannotBeDistributed`, which adds `getReasonCascadesCannotDistribute` (no `LOCAL` join, no in-order aggregation, only `Full` sorting, no reads that cannot be cloned, no genuinely remote `Distributed` shards). The `enable_cascades_optimizer` branch of `getReasonAggregationCannotBeDistributed` also applies.
  - The Planner turns off trivial count/min/max (`PlannerJoinTree.cpp`), and so does `InverseDictionaryLookupPass`, because they produce leaves Cascades cannot clone.
  - `QueryPlan::optimize` returns before `addStepsToBuildSets`. `QueryPlan::buildQueryPipeline` calls `convertToDistributed` → `cutIntoDistributedPlan` → `makeDistributedPlan`, which splits the plan into stages at the exchange steps Cascades inserted.
  - Workers run their fragments with `make_distributed_plan = 0` and `enable_cascades_optimizer = 0` (`DistributedPlanExecutor.cpp`, `StatelessTaskExecutor.cpp`), so each fragment is optimized again on a single node.
  - `distributed_plan_default_*_bucket_count` and `distributed_plan_max_rows_to_broadcast` are not used: the fan-out comes from the cost model.

#### Algorithm

- **Input and output:** The input is the logical plan after rule-based optimization, with a fixed join order and no distribution. The output is a physical plan with exchange steps, parallel or replicated reads and distribution strategies. `replaceNodeWithPlan` swaps it in place of the old root.
- **Memo and groups:** `CascadesOptimizer::addGroup` puts each plan step into its own group. A group is a set of logically equivalent expressions, kept in separate lists `logical_expressions` / `physical_expressions`. A plain `SortingStep` (`Full`, no limit) becomes no group: its sort description becomes the required property of the parent's input link, so `SortingEnforcer` owns every plain sort. A sort with a limit stays an operator (top-N). Statistics (`estimated_row_count`, `max_row_count`, NDVs, row width) are computed on demand (`StatisticsDerivation.cpp`) and cached on the group. Reads take them from index analysis, column statistics or test hints.
- **Properties:**
  - Distribution: node count, replicated or not, partition columns. Only `{1 node}` and `{N nodes}` are explored. N comes from `stateless_worker_client.cluster` / `host`, or from `param__internal_cascades_cluster_node_count`. The query is rejected when N cannot be determined.
  - Sort order.
  - Stream layout: `Unknown`, `Single` or `Disjoint` on columns.

  The root group is optimized for `{1 node}`.
- **Tasks:** A LIFO stack of `OptimizeGroupTask`, `ExploreGroupTask`, `ExploreExpressionTask`, `OptimizeExpressionTask`, `ApplyRuleTask` and `OptimizeInputsTask`. Each group goes through these stages:
  1. Explore: transformation rules.
  2. Implement: implementation rules.
  3. Enforce: enforcer rules in a fixed-point loop until no new enforcer appears, for example a per-node sort and then a sorted gather. The `isEnforcedFor` check makes this run once per (group, properties) pair.
  4. Done.

  Applicable rules are pushed in order of their static `Promise`. The order only breaks ties: the first equal-cost best plan is kept.
- **Search bound:** There is no branch-and-bound. The budget is `CascadesDefaults::DEFAULT_TASK_LIMIT` = `100000` tasks; a query parameter can only lower it. When the budget runs out, the query is rejected with `SUPPORT_IS_DISABLED`. A plan is never built from a partial memo.
- **Cost model (`Cost.cpp`):** `total = work * work_weight + network * network_weight + sequential * sequential_weight * row_cost`. All parts are wall-clock per node.
  - Work is divided by the parallelism.
  - Network: a shuffle is divided by N, a broadcast is charged once, and a gather/scatter is not divided and also pays per-row sequential cost.
  - Every exchange adds `exchange_fixed_overhead` plus `task_start_overhead`.
  - Reads are priced on the scan volume after primary-key pruning, not on their output.

  Each operator family has its own implementation strategy that owns its cost (`LocalJoinStrategy`, `BroadcastJoinStrategy`, `ShuffleJoinStrategy`, `Local`/`Shuffle`/`PartialAggregationStrategy`, `ParallelReadStrategy`, `ReplicatedReadStrategy`, and the marker `ReplicatedSubplanStrategy`). All weights and constants can be overridden with `param__internal_cascades_cost_config` (JSON). An invalid value rejects the query.
- **Best plans:** `best_implementations` maps a distribution shape `(node_count, is_replicated)` to the expressions that are not dominated (a Pareto frontier among non-enforcers). An expression whose input has no implementation is never recorded. An enforcer answers only the required properties it was made for (`GroupExpression::enforced_for` / `answers`). `buildBestPlan` never selects the same single-input expression twice on one chain, so plan extraction always ends.
- **Enforcers:** `DistributionEnforcer` and `SortingEnforcer` create self-referential expressions in the same group. For example, a `GatherExchange` whose input is the same group with the relaxed requirement `{N nodes}`. The new exchange steps are `ShuffleExchange`, `GatherExchange` (also sorted-merge), `BroadcastExchange` and `ScatterExchange`.

#### Rules (registered in `CascadesOptimizer::CascadesOptimizer`, `Optimizer.cpp`)

| Rule (class / `getName`) | File | Kind | Promise | What it does |
|---|---|---|---|---|
| `JoinCommutativity` | `Rules/JoinCommutativity.cpp` | transformation | 2000 | Swaps the join sides where that keeps the result: `INNER ALL`, `CROSS`, and `SEMI`/`ANY`/`ANTI`. Never `ASOF`, `INNER ANY`, or `ANY` under `join_any_take_last_row`. |
| `TwoStageAggregationTransformation` / `TwoStageAggregation` | `Rules/AggregationImplementations.cpp` | transformation | 2000 | Splits an aggregation into a partial-aggregation group plus a `MergingAggregated` alternative. |
| `AggregationPushdown` | `Rules/AggregationPushdown.cpp` | transformation | 2000 | Eager aggregation below a join, as a cost-based alternative. Variant A pushes a partial aggregation by `G_L + J_L` with a merge above; variant B pushes the final aggregation when all keys come from one side. Needs NDV statistics (only hints today). Registered only when `cascades_aggregation_pushdown`. |
| `TwoStageTopN` | `Rules/TwoStageTopN.cpp` | transformation | 5000 | Splits a top-N into a bounded sort on each node (`isPartialTopN`), a sorted-merge gather and a limit on the coordinator. Off with `exact_rows_before_limit`. |
| `HashJoinImplementation` / `HashJoin` | `Rules/HashJoinImplementation.cpp` | implementation | 2000 | Local, broadcast (also keyed broadcast that keeps the left partitioning), full-key shuffle, and single-key shuffle variants of a hash join. |
| `AggregationImplementation` / `Aggregation` | `Rules/AggregationImplementations.cpp` | implementation | 3000 | Local and shuffle aggregation (also single-key variants), and the partial aggregations. No shuffle for global aggregation, grouping sets, overflow rows or `max_rows_to_group_by`. |
| `MergingAggregationImplementation` / `MergingAggregation` | `Rules/AggregationImplementations.cpp` | implementation | 3000 | The merge half of a two-stage aggregation: gather the states and merge them on one node, or merge per bucket over states shuffled by the keys. |
| `DistinctImplementation` / `Distinct` | `Rules/DistinctImplementation.cpp` | implementation | 3000 | Local or shuffle final `DISTINCT` (by all columns, or by each single column). A `DISTINCT` that keeps its input order stays local. |
| `LocalReadImplementation` / `LocalRead` | `Rules/LocalReadImplementation.cpp` | implementation | 1 | Plain single-node read. |
| `ParallelReadImplementation` / `ParallelRead` | `Rules/ParallelReadImplementation.cpp` | implementation | 5000 | Splits the parts of a table between N nodes. |
| `ReplicatedReadImplementation` / `ReplicatedRead` | `Rules/ReplicatedReadImplementation.cpp` | implementation | 5000 | Every node reads the whole table (assumes shared storage), so a small table needs no broadcast. |
| `ReplicatedSubplanImplementation` / `ReplicatedSubplan` | `Rules/ReplicatedSubplanImplementation.cpp` | implementation | 5000 | Runs a step that is safe to replicate identically on every node over replicated inputs, so a replicated result needs no `BroadcastExchange`. Not for `ANY` / `RightAny` joins. |
| `TopNImplementation` / `TopN` | `Rules/TopNImplementation.cpp` | implementation | 5000 | A bounded sort on one node, or on every node for the partial top-N. |
| `WindowImplementation` / `Window` | `Rules/WindowImplementation.cpp` | implementation | 5000 | A window on one node, or for `PARTITION BY` on every node, with the input required hashed by the partition keys, sorted, and disjoint on the keys. |
| `UnionImplementation` / `Union` | `Rules/UnionImplementation.cpp` | implementation | 1 | `UnionStep` on one node, or on every node when narrowing is allowed and the inputs have no requirements of their own. |
| `DistributionPassthrough` | `Rules/DistributionPassthrough.cpp` | implementation | 1 | Passes distribution and sort order through `ExpressionStep`, `FilterStep`, `BuildRuntimeFilterStep` and the preliminary `DistinctStep`, translating the column names through the `ActionsDAG`. Not for non-deterministic or per-block functions. |
| `DefaultImplementation` | `Rules/DefaultImplementation.cpp` | implementation | 1 | Wraps every other step at `{1 node}`. |
| `DistributionEnforcer` | `Rules/DistributionEnforcer.cpp` | enforcer (`addEnforcerRule`) | 1000 (not used) | Adds `GatherExchange` (plain and sorted-merge), `BroadcastExchange`, `ShuffleExchange` and `ScatterExchange` (keyed, or round-robin without columns). |
| `SortingEnforcer` | `Rules/SortingEnforcer.cpp` | enforcer (`addEnforcerRule`) | 1000 (not used) | Adds a `SortingStep` for the required sort order. For a `Disjoint` requirement whose columns cover a prefix of the sort, the sort is partitioned by those columns. |

Enforcers implement `isTransformation() == false` and are scheduled by the stage-3 fixed-point loop, not by promise.
