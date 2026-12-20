#### 100. `tryMergeExpressions` / `tryMergeFilters` after join runtime filters
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeTree.cpp` (calls into `mergeExpressions.cpp`)
- **Enabled by:** always, but only if join runtime filters were added earlier in the pass (`join_runtime_filters_were_added`, i.e. `enable_join_runtime_filters`, default `1`, requires `query_plan_enable_optimizations`)
- **Rewrite:** Repeatedly merges adjacent `ExpressionStep`/`FilterStep` pairs over the whole plan. The runtime filters were pushed down while the joins were still logical, and `convertLogicalJoinToPhysical` then added pre-join expressions around them. This merge gives the same plan shape as when the joins were converted before the push-down.
- **Example:** `Expression → Expression → Filter(__applyFilter(...)) → ReadFromMergeTree` ⇒ `Filter(merged) → ReadFromMergeTree`.
- **Conditions:** Runs regardless of `query_plan_merge_expressions` / `query_plan_merge_filters`. It is a cleanup step, not a separate optimization.
- **Notes:** It uses the same `extra_settings` as the main passes, so `max_step_description_length` keeps the step descriptions.

#### 101. `optimizeJoinLazyIndexing`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeJoinLazyIndexing.cpp`
- **Enabled by:** `query_plan_min_columns_for_join_lazy_indexing` (default `3`; `0` disables it). The value is forced to `0` when `query_plan_enable_optimizations = 0`. The limit is `query_plan_max_limit_for_join_lazy_indexing` (default `1000`).
- **Rewrite:** Calls `setEnableLazyColumnsIndexing(true)` on the `IJoin` of a physical hash `JoinStep`. The join then emits its probe-side columns as `ColumnReplicated` (the input column plus an index) instead of filtering or replicating them. There are two triggers: the join sits under a `LimitStep`/`SortingStep` with a small limit, or the join is on the probe (first) side of another `JoinStep`. Only `ExpressionStep`/`FilterStep` may be between them.
- **Example:** `SELECT * FROM a JOIN b ON ... JOIN c ON ... LIMIT 10`: the inner join's probe columns are materialized lazily.
- **Conditions:** The probe input header has at least `min_columns_for_join_lazy_indexing` columns. For a limit/sort parent, the limit must be non-zero and not larger than `max_limit_for_join_lazy_indexing`, unless that setting is `0`.
- **Notes:** This is the first point where the pass can run, because it only matches a physical `JoinStep`. Joins inside shipped distributed fragments get this pass when the fragment is re-optimized.

#### 102. `CascadesOptimizer::optimize`
- **Source:** `src/Processors/QueryPlan/Optimizations/Cascades/Optimizer.cpp` (see `Cascades/ARCHITECTURE.md`)
- **Enabled by:** `enable_cascades_optimizer` (default `0`, experimental) together with `make_distributed_plan` (default `0`, beta)
- **Rewrite:** A Cascades top-down, memoized, cost-based search over physical alternatives for the logical plan, whose join order is already fixed. It chooses shuffle or broadcast joins, partial or two-stage aggregation, parallel or replicated reads and two-stage TopN, and places exchange steps where needed. The rules are in `Cascades/Rules/`.
- **Example:** an illustrative shape: `Aggregating → Join(a, b)` ⇒ a plan with exchange steps, such as a gather above the merge of partial aggregations over a join with one side shuffled and the other broadcast, whichever variant is estimated as cheapest.
- **Conditions:** `checkCascadesSupported(root)` must pass. The plan must not already contain exchanges, because `make_distributed_plan` here is local and false for a re-optimized plan with exchanges. The search fails closed with `SUPPORT_IS_DISABLED` when the task budget runs out.
- **Notes:** When Cascades is active (`cascades_active`), the later `optimizeReadInOrder` and `optimizeDistinctInOrder` calls (entries 113 and 115) are skipped.

#### 103. `optimizeUseAggregateProjections`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeUseAggregateProjection.cpp`
- **Enabled by:** `optimize_use_projections` (default `1`; alias `allow_experimental_projection_optimization`). Implicit projections are controlled by `optimize_use_implicit_projections` (default `1`). All of these are forced off for `make_distributed_plan` (`disableProjectionsForDistributedPlan`).
- **Rewrite:** Runs on entering an `AggregatingStep` or `DistinctStep` whose input chain leads to a `ReadFromMergeTree`. It picks the cheapest of these candidates, by `sum_marks`:
  - the implicit `_minmax_count_projection`;
  - aggregates computed from column statistics (min/max);
  - an exact `count` from primary-key exact ranges;
  - a user aggregate projection, whose `WHERE` must be implied by the query filter.

  The read is replaced by a projection read, or by a `ReadFromPreparedSource` for minmax, statistics or exact count. The aggregation becomes merge-only (`requestOnlyMergeForAggregateProjection`). If some parts lack the projection, it becomes a merge of both the parent read and the projection read (`convertToAggregatingProjection`); `DISTINCT` gets a `UnionStep` instead.
- **Example:** `SELECT k, sum(v) FROM t GROUP BY k` with `PROJECTION p (SELECT k, sum(v) GROUP BY k)`: `Aggregating → Expression → ReadFromMergeTree` ⇒ `Aggregating(only merge) → Expression → ReadFromMergeTree(p)`. `SELECT min(x), max(x), count() FROM t` ⇒ `ReadFromPreparedSource (_minmax_count_projection)`.
- **Conditions:** `canUseProjectionForReadingStep` must pass: no `FINAL`, no `SAMPLE`, no `UNIQUE KEY`, not read in order, no unmaterialized mutations or patch parts, not already a projection read, not a distributed read, and parallel replicas only with projection support. The read has no lazily read columns, and the aggregation is not `only_merge` and passes `canUseProjection`. Unless `force_optimize_projection` or `prefer_optimize_projection` is set, the read must select at least one part.
- **Notes:** The traversal is top-down, so it runs before normal projections (entry 107). Rejection reasons are collected for the `force_optimize_projection` check (entry 129). An `EXPLAIN WHATIF` hypothetical projection is weighed but never read.

#### 104. `optimizeTrivialCountFromTextIndex`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeTrivialCountFromTextIndex.cpp`
- **Enabled by:** `query_plan_optimize_count_from_text_index` (default `1`), together with `query_plan_direct_read_from_text_index` (default `1`), `use_skip_indexes` (default `1`) and `optimize_trivial_count_query` (default `1`)
- **Rewrite:** For a bare `count()` aggregation over a text-index predicate, the `ReadFromMergeTree` is replaced by `ReadFromTextIndexCount`, which counts from the cardinalities of the posting lists. If every part has the index, the aggregation becomes merge-only. If only some parts have it, the unindexed parts are still read as rows and the two inputs are merged, as with aggregate projections.
- **Example:** `SELECT count() FROM t WHERE hasToken(body, 'error')` ⇒ `Aggregating(only merge) → ReadFromTextIndexCount`.
- **Conditions:** Not under `make_distributed_plan`, `enable_parallel_replicas` (plan-based) or the automatic parallel replicas probe plan (`find_single_node_read`). The search query must be recoverable from the index read tasks, which only the direct-read rewrite builds. Correctness guards must hold (`guardsHold`). At least one part has the index materialized and no lightweight delete.
- **Notes:** Runs in the same top-down visit as entry 103.

#### 105. `optimizeAggregationOnGPU`
- **Source:** `src/GPU/QueryPlan/optimizeAggregationOnGPU.cpp` (compiled only with `USE_GPU`)
- **Enabled by:** `allow_experimental_gpu_aggregation` (default `0`, experimental)
- **Rewrite:** A final `GROUP BY` over a `MergeTree` read, with at most one `ExpressionStep` in between, is replaced by these device steps: `ReadFromGPUCompressedColumns`, an optional `GPUFilterStep` for `PREWHERE`, `GPUExpressionStep` for computed arguments, `GPUAggregatingStep` and `GPUToHostStep`. A `HAVING` filter directly above it is also evaluated on the device.
- **Example:** `SELECT k, sum(v) FROM t GROUP BY k HAVING sum(v) > 0` ⇒ `Filter → GPUToHost → GPUFilter(HAVING) → GPUAggregating → ReadFromGPUCompressedColumns`.
- **Conditions:** The aggregation is final, without `GROUPING SETS`, `group_by_use_nulls`, in-order or explicit sorting, `only_merge`, overflow row or `max_rows_to_group_by`. Every aggregate must be computable on the device. There is no `arrayJoin` and no forced projection. The read and its `PREWHERE` must be supported on the device (`canReadOnDevice`, `prewhereOnDevice`).
- **Notes:** Runs in the top-down visit, after aggregate projections and before aggregation in order.

#### 106. `optimizeAggregationInOrder` (before projections)
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** `optimize_aggregation_in_order` (default `0`), requires `query_plan_enable_optimizations`; not under `make_distributed_plan`
- **Rewrite:** Same rewrite as entry 108, called with `before_projections = true`. It applies only when the aggregation reads with parallel replicas. In that case it decides the in-order mode from the table before any projection is chosen and marks the step (`setOrderDecidedBeforeProjections`).
- **Example:** see entry 108.
- **Conditions:** `readsWithParallelReplicas`. All replicas must agree on the read order, and one replica may read the table while another reads a projection.
- **Notes:** Once the order is decided here, the later visit in entry 108 skips the step.

#### 107. `optimizeUseNormalProjections`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeUseNormalProjection.cpp`
- **Enabled by:** `optimize_use_projections` (default `1`); off for `make_distributed_plan`
- **Rewrite:** Runs bottom-up on each `ReadFromMergeTree` that has `Normal` projections. It analyzes every candidate: the projection `WHERE` must be implied by the query filter, and the candidate's primary key may prune marks or match the order of an outer `ORDER BY`. It picks the candidate with the fewest marks, breaking ties by sort order. That candidate is compared against the parent read, refining the parent estimate with skip indexes if needed (`optimize_projection_skip_index_ratio`). The read is then replaced by a projection read with its own `PREWHERE`, plus a `UnionStep` with the parent read if some parts lack the projection.
- **Example:** `SELECT * FROM t WHERE user_id = 5` with `PROJECTION by_user (SELECT * ORDER BY user_id)`: `Filter → ReadFromMergeTree(t)` ⇒ `Filter → ReadFromMergeTree(by_user)`.
- **Conditions:** Same `canUseProjectionForReadingStep` guards as entry 103. `preferred_optimize_projection_name` limits the candidates. The projection is accepted only if it reads fewer marks than the parent, or if it ties and one of these holds: `force_optimize_projection`/`prefer_optimize_projection` is set, the parent selects zero marks, or the projection order matches the `ORDER BY`.
- **Notes:** The TopK stamp, the query condition cache gate and the join runtime filter descriptors are carried over to the projection read. After a successful rewrite, the stack frame is re-entered so the new steps are optimized. `query_plan_max_optimizations_to_apply` (default `10000`) limits the number of applied projections, with `TOO_MANY_QUERY_PLAN_OPTIMIZATIONS` outside `EXPLAIN`.

#### 108. `optimizeAggregationInOrder`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** `optimize_aggregation_in_order` (default `0`), requires `query_plan_enable_optimizations`; not under `make_distributed_plan`
- **Rewrite:** If the `GROUP BY` keys form a prefix of the sorting key of the read (through `Expression`/`Filter` and fixed columns from `WHERE`), the read is requested in order and the aggregation becomes in-order (`AggregatingStep::applyOrder`). The remaining keys are appended to the group-by sort description. Separately, a single `uniqExact(x)` without `GROUP BY` over input sorted by `x` becomes a count of value changes (`applyUniqExactInOrder`).
- **Example:** `SELECT a, b, count() FROM t GROUP BY a, b` with `ORDER BY (a, b)`: `Aggregating → ReadFromMergeTree` ⇒ `Aggregating(in order a, b) → ReadFromMergeTree(in order)`.
- **Conditions:** The step is not already in order, has no `GROUPING SETS`, no overflow row (`WITH TOTALS`), and its order was not decided in entry 106. For `uniqExact`: `canUseRadixUniqExact`; the argument is not a float nested in a type; with several streams, a layer split must be possible.
- **Notes:** Runs after normal projections, because reading in order rules projections out. The layer split is finished in `optimizeAggregationInOrderLayers` (entry 144). `optimizeLimitForAggregationInOrder` (entry 132) builds on it.

#### 109. `optimizeAggregationPerPartition`
- **Source:** `src/Processors/QueryPlan/Optimizations/useDataParallelAggregation.cpp`
- **Enabled by:** `allow_aggregate_partitions_independently` (default `1`), requires `query_plan_enable_optimizations`. The cost heuristic is bypassed with `force_aggregate_partitions_independently` (default `0`).
- **Rewrite:** If the partition key is a deterministic function of the `GROUP BY` keys (`isPartitionKeyFunctionOfKeys`, after injective functions are removed), the read outputs each partition through its own port. The aggregation then skips the cross-stream merge (`skipMerging`).
- **Example:** `PARTITION BY toYYYYMM(d)`, `SELECT d, count() FROM t GROUP BY d` ⇒ each partition is aggregated independently, with no merge.
- **Conditions:** Shape `Aggregating → Expression → [Filter →] ReadFromMergeTree`. No `GROUPING SETS`, no `max_rows_to_group_by`, no `FINAL`, no parallel replicas, no float inputs in the partition key (`-0.`/`0.`). `isPartitionIndependentProcessingProfitable` must hold unless forced.
- **Notes:** The file name is historical: there is no function `useDataParallelAggregation`. The file holds all the per-partition passes (entries 109 to 112 and 114).

#### 110. `optimizeLimitByPerPartition`
- **Source:** `src/Processors/QueryPlan/Optimizations/useDataParallelAggregation.cpp`
- **Enabled by:** `allow_limit_by_partitions_independently` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** When the partition key is a deterministic function of the `LIMIT BY` columns, the read outputs one port per partition and `LimitByStep::skipStreamMerging` evaluates `LIMIT BY` per stream.
- **Example:** `SELECT * FROM t LIMIT 1 BY d`, where `PARTITION BY toYYYYMM(d)`.
- **Conditions:** Only `Expression`/`Filter`/`ArrayJoin` steps between the `LIMIT BY` and the read. No `FINAL`, no parallel replicas. There is no cost heuristic: any parallelism beats the single-stream `LIMIT BY`.

#### 111. `optimizeDistinctPerPartition`
- **Source:** `src/Processors/QueryPlan/Optimizations/useDataParallelAggregation.cpp`
- **Enabled by:** `allow_distinct_partitions_independently` (default `1`), requires `query_plan_enable_optimizations`. The heuristic is bypassed with `force_distinct_partitions_independently` (default `0`).
- **Rewrite:** On the preliminary `DistinctStep`, when the partition key is a function of the `DISTINCT` columns (all columns if the list is empty), it requests per-partition output ports from the read. The final `DISTINCT` skips its merge later, in `applyStreamDisjointness` (entry 133).
- **Example:** `SELECT DISTINCT d, x FROM t`, where `PARTITION BY d`.
- **Conditions:** The step is a preliminary `DISTINCT` and only transparent steps lead to the read. The same read guards apply as in entry 109, plus the cost heuristic.

#### 112. `optimizeCreatingSetPerPartition`
- **Source:** `src/Processors/QueryPlan/Optimizations/useDataParallelAggregation.cpp`
- **Enabled by:** `allow_creating_set_partitions_independently` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** For a `CreatingSetStep` of `IN (subquery)` whose key columns determine the partition, it requests per-partition output ports. Each partition is then pre-deduplicated in parallel before the single set fill; the pre-deduplication is enabled in entry 133.
- **Example:** `WHERE x IN (SELECT d FROM t2)`, where `t2` is `PARTITION BY d`.
- **Conditions:** Not `GLOBAL IN` (`usesExternalTable`), because of the transfer limits. The partition skew is checked unless `force_creating_set_partitions_independently` is set.

#### 113. `optimizeReadInOrder`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** `optimize_read_in_order` (default `1`), requires `query_plan_enable_optimizations`. Skipped when Cascades is active. Window sortings also need `query_plan_reuse_storage_ordering_for_window_functions` (default `1`). Reading in order through joins is controlled by `query_plan_read_in_order_through_join` (default `1`).
- **Rewrite:** A full `SortingStep` whose description (or a prefix of it) matches the sorting key of the read is converted to `FinishSorting` (`convertToFinishSorting`), and the read is requested in order, optionally with virtual rows. Over a `UnionStep`, each branch is matched separately and gets a partial or full helper `SortingStep` if needed. Narrowing of the union is disabled.
- **Example:** `SELECT * FROM t ORDER BY a LIMIT 10` with `ORDER BY (a, b)` ⇒ `Sorting(FinishSorting) → ReadFromMergeTree(in order)`.
- **Conditions:** Full sorting with one child. With window partitions, it skips when `canOptimizeWindowPerPartition` holds and `allow_window_partitions_independently` is on, so that the per-partition plan wins. A union is skipped when any branch reads from parallel replicas.
- **Notes:** The same pass already ran in the earlier distributed traversal (before this range). After this pass, `installTopKDynamicFilter` (entry 118) drops the TopK filter of reads that are now read in order.

#### 114. `optimizeWindowPerPartition`
- **Source:** `src/Processors/QueryPlan/Optimizations/useDataParallelAggregation.cpp`
- **Enabled by:** `allow_window_partitions_independently` (default `1`), requires `query_plan_enable_optimizations`. The heuristic is bypassed with `force_window_partitions_independently` (default `0`).
- **Rewrite:** For a window `SortingStep` (full, with `PARTITION BY` scatter) whose window partition columns determine the table partition, it requests per-partition output ports. The scatter is skipped later, in entry 133 (`skipScatterByPartition`).
- **Example:** `SELECT d, row_number() OVER (PARTITION BY d ORDER BY x) FROM t`, where `PARTITION BY d`.
- **Conditions:** Not a merge-join sorting. No `max_rows_to_sort`/`max_bytes_to_sort`, which are enforced per stream. Runs after `optimizeReadInOrder`, so a sorting already converted to `FinishSorting` does not match.

#### 115. `optimizeDistinctInOrder`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** `optimize_distinct_in_order` (default `1`), requires `query_plan_enable_optimizations`; skipped when Cascades is active
- **Rewrite:** For a preliminary `DistinctStep` with no sort description, it requests a read in order on the `DISTINCT` columns that form a prefix of the sorting key, and switches the step to the in-order `DISTINCT` (`applyOrder`).
- **Example:** `SELECT DISTINCT a FROM t` with `ORDER BY (a, b)`.
- **Conditions:** Preliminary `DISTINCT` only. `canStopReadingEarly(stack)` is passed to the analysis.

#### 116. `optimizeLimitByInOrder`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** `optimize_limit_by_in_order` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** If the `LIMIT BY` columns, in any order, form a prefix of the sorting key (possibly after `WHERE col = const` fixes leading columns), it requests a read in order. The `LimitByStep` then uses the sorted-stream transform, a linear scan with O(1) memory (`applyOrder`).
- **Example:** `SELECT * FROM t LIMIT 1 BY a` with `ORDER BY (a, b)`.
- **Conditions:** Every `LIMIT BY` key must be in the collation-aware sort prefix.

#### 117. `pushLimitByIntoSort`
- **Source:** `src/Processors/QueryPlan/Optimizations/limitPushDown.cpp`
- **Enabled by:** `query_plan_push_limit_by_into_sort` (default `1`), requires `query_plan_enable_optimizations`. Using the `LIMIT` above is controlled by `query_plan_push_down_limit_below_limit_by` (default `1`).
- **Rewrite:** For `LimitBy → Expression → Sorting`, where the `LIMIT BY` columns form a prefix of the `ORDER BY`, it installs a limit-by hint on the `SortingStep` (`updateLimitByHint`). Each sorted stream is then pre-capped in order before the final single-stream `LIMIT BY`. A plain `LIMIT` directly above the `LIMIT BY` also bounds this pre-cap.
- **Example:** `SELECT * FROM t ORDER BY a, b LIMIT 2 BY a LIMIT 100`.
- **Conditions:** No `arrayJoin` in the expression (issue #82279), a non-zero group length, no `WITH TIES`, no read-till-end.

#### 118. `installTopKDynamicFilter`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeTopK.cpp`
- **Enabled by:** always. It acts only on reads stamped by `tryOptimizeTopK` in the first pass, which is gated by `use_top_k_dynamic_filtering` (default `1`) or `use_skip_indexes_for_top_k` (default `1`).
- **Rewrite:** For a `ReadFromMergeTree` with a pending TopK dynamic filter, it adds the internal `__topKFilter` threshold function as the first `PREWHERE` step of the read. A converting `ExpressionStep` is added if the header changes.
- **Example:** `SELECT * FROM t ORDER BY x LIMIT 10` ⇒ `ReadFromMergeTree(PREWHERE __topKFilter(x) AND ...)`.
- **Conditions:** The read is not read in order; in that case the pending filter is cleared, but the stamp stays for the query condition cache. The sort column is still among the read columns, which is not the case for a projection that reads `_parent_part_offset`.
- **Notes:** It runs after `PREWHERE` promotion, projection replacement and the read-in-order decision, because each of them changes the result.

#### 119. Expansion of `ReadFromLocalParallelReplicaStep` / `ReadFromTimeSeriesStep`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeTree.cpp`
- **Enabled by:** always, when such steps exist. `ReadFromLocalParallelReplicaStep` comes from parallel replicas (`enable_parallel_replicas`, default `0`) with `parallel_replicas_local_plan` (default `1`) or `parallel_replicas_plan_based` (default `1`). `ReadFromTimeSeriesStep` comes from reads of `TimeSeries` tables.
- **Rewrite:** The opaque step is replaced by its embedded plan, optimized recursively with `QueryPlan::optimize`. For the local parallel replica plan, the settings are the outer ones, except that the gates of every pass that can call `requestReadingInOrder` are taken from the subquery context: `read_in_order`, `read_in_order_through_join`, `aggregation_in_order`, `distinct_in_order`, `limit_by_in_order`, `reuse_storage_ordering_for_window_functions` and `distributed_plan_read_in_order`. `enable_parallel_replicas` is off, and join runtime filters are off for plan-based parallel replicas. The seam is then merged with `tryMergeExpressions`.
- **Example:** `Union → [ReadFromLocalParallelReplica, ReadFromRemoteParallelReplicas]` ⇒ `Union → [Aggregating → … → ReadFromMergeTree, ReadFromRemoteParallelReplicas]`.
- **Conditions:** The expansion runs after the projection optimization, so that `force_optimize_projection` is not checked twice.

#### 120. `tryRemoveRedundantSorting` (re-run)
- **Source:** `src/Processors/QueryPlan/Optimizations/removeRedundantSorting.cpp`
- **Enabled by:** `query_plan_remove_redundant_sorting` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** Removes a `SortingStep` that a later order-changing step makes redundant, for example a sorting below an aggregation or another sorting. The underlying expressions are kept.
- **Example:** `SELECT count() FROM (SELECT * FROM t ORDER BY x)` ⇒ the inner `Sorting` is removed.
- **Conditions:** Here it runs only if a `ReadFromLocalParallelReplicaStep` was expanded in entry 119. It normally runs once in `QueryPlan::optimize`, before the first pass. Sortings under `LIMIT`, `LIMIT BY`, `OFFSET`, `WITH FILL`, order-dependent aggregates (`sum` of floats) and similar steps are kept.

#### 121. `optimizeExchanges`
- **Source:** `src/Processors/QueryPlan/Optimizations/makeDistributed.cpp`
- **Enabled by:** `distributed_plan_optimize_exchanges` (default `1`) with `make_distributed_plan` (default `0`, beta)
- **Rewrite:** Pushes window computation below the gather exchange, turning matched scatter/gather pairs into shuffles. It moves a `GatherExchangeStep` above `Expression`/`Filter` steps so they run in parallel, and removes redundant exchanges, such as a shuffle with empty keys or an exchange directly under another exchange.
- **Example:** `Filter → GatherExchange → X` ⇒ `GatherExchange → Filter → X`.
- **Conditions:** For a sorted gather, every sort column must pass through the moved step unchanged.

#### 122. `materializeConstantsForSetOperationBranches`
- **Source:** `src/Processors/QueryPlan/Optimizations/makeDistributed.cpp`
- **Enabled by:** always under `make_distributed_plan`, if the plan contains a `LogicalExchangeStep`
- **Rewrite:** Wraps every constant column produced by a `UnionStep` branch, or by `IntersectOrExceptStep` inputs, in `materialize`. All branches then agree on the column constness after serialization re-derives it.
- **Example:** `Union(SELECT 1 AS c …, SELECT c FROM t …)` ⇒ `Union(SELECT materialize(1) AS c …, …)`.
- **Conditions:** Plans without exchanges keep their constants.
- **Notes:** This is a correctness fix-up, not a performance rewrite.

#### 123. `optimizeVectorSearchWithVectorIndexSecondPass`
- **Source:** `src/Processors/QueryPlan/Optimizations/useVectorSearch.cpp`
- **Enabled by:** `query_plan_try_use_vector_search` (default `1`), requires `query_plan_enable_optimizations`. The mode is chosen by `vector_search_with_rescoring` (default `0`).
- **Rewrite:** On the shape `Limit → Sorting → Expression → [Filter | PREWHERE Expression] → ReadFromMergeTree`, where the first pass (`tryUseVectorSearchWithVectorIndexFirstPass`) set `VectorSearchParameters`, there are two modes:
  - Without rescoring: the vector column is removed from the read, the `L2Distance`/`cosineDistance` output node is replaced by an alias of the virtual `_distance` column, and the reader filters to the exact row IDs returned by the index.
  - With rescoring: the candidate-row filter from the index is applied before the distance is computed. This mode is not used with `FINAL`.
- **Example:** `SELECT id FROM t ORDER BY L2Distance(vec, [..]) LIMIT 10` ⇒ `ReadFromMergeTree` reads `_distance` instead of `vec`.
- **Conditions:** Only for the first matching `ORDER BY … LIMIT` subtree. Index analysis and execution must run on the same node, and there is no explicit `PREWHERE`. The vector column must not be needed by a row policy, a filter or other outputs. The query condition cache writes are disabled for such reads.

#### 124. `optimizeVectorSearchWithQuantizedCodes`
- **Source:** `src/Processors/QueryPlan/Optimizations/useVectorSearchWithQuantizedCodes.cpp`
- **Enabled by:** `query_plan_try_use_vector_search` (default `1`) and `vector_search_use_quantized_codes` (default `0`). The shortlist is controlled by `vector_search_quantized_codes_with_rescoring` (default `1`).
- **Rewrite:** A brute-force two-stage search for a vector column with a `Quantized(...)` codec and no vector similarity index. An inner shortlist sorts by `__quantizeDistance(vec.quantized, ref)` with limit `k * vector_search_index_fetch_multiplier` (default `1.0`). The outer stage rescores the shortlisted rows against the full-precision vector. Without rescoring, the original sort ranks by the approximate distance.
- **Example:** `Limit(k) → Sorting(L2Distance) → Expression → Limit(k') → Sorting(_approx) → Expression(_approx) → [Filter] → ReadFromMergeTree(vec.quantized)`.
- **Conditions:** The read was not claimed by the vector index, is not a parallel replicas read, and is not under `make_distributed_plan`. The limit satisfies `0 < limit ≤ max_limit_for_vector_search_queries`, with no `WITH TIES` and no read-till-end. The `ORDER BY` is a single supported distance function (not `dotProduct`), and there is no `arrayJoin` in the expression.
- **Notes:** It runs before lazy materialization (entry 125) on purpose: lazy materialization then defers the heavy `vec` column to the `k'` shortlisted rows.

#### 125. `optimizeLazyMaterialization2`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeLazyMaterialization.cpp`
- **Enabled by:** `query_plan_optimize_lazy_materialization` (default `1`), with the limit `query_plan_max_limit_for_lazy_materialization` (default `10000`). Object storage reads also need `query_plan_optimize_lazy_materialization_for_object_storage` (default `1`), and file reads need `query_plan_optimize_lazy_materialization_for_file` (default `1`). It never runs under `make_distributed_plan`.
- **Rewrite:** For `Limit → Sorting|Shuffle → Expression/Filter chain → read`, the columns not needed for sorting or filtering are deferred. The plan is split into a main branch, which reads the needed columns plus `__global_row_index`, and a lazy branch. `JoinLazyColumnsStep` reads the remaining columns only for the rows that survive the `LIMIT`. Every chain step is split into a main half and a lazy half.
- **Example:** `SELECT * FROM t ORDER BY ts DESC LIMIT 10` ⇒ `Expression(lazy) → JoinLazyColumns(Limit → Sorting → ReadFromMergeTree(ts, _part_offset, …), LazilyReadFromMergeTree)`.
- **Conditions:** Works for `ReadFromMergeTree`, `ReadFromObjectStorageStep`, `ReadFromFile` and `ReadFromMemoryStorageStep` (`canUseLazyMaterialization`). The limit must be non-zero, without `WITH TIES`, and within the configured limit. There is no `arrayJoin` in the chain. A `LIMIT` without sorting is allowed only for `FINAL` with a filter. Read in order without a filter is skipped. The pass does not descend below a `LogicalExchangeStep`.
- **Notes:** After a successful rewrite, the transformed subtree gets `tryMergeExpressions`/`tryMergeFilters` and `optimizeLazyFinal`. The join variant `optimizeLazyMaterialization3` runs earlier, before this range, while the joins are still logical.

#### 126. `optimizeLazyFinal`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeLazyFinal.cpp`
- **Enabled by:** `query_plan_optimize_lazy_final` (default `0`); not under `make_distributed_plan`. The thresholds are `max_rows_for_lazy_final` (default `10000000`), `max_bytes_for_lazy_final` (default `256000000`) and `min_filtered_ratio_for_lazy_final` (default `0.5`).
- **Rewrite:** For a filtered `FINAL` read of a `ReplacingMergeTree`, the parts are first split into non-intersecting parts, which need no `FINAL` and are filtered by `is_deleted = 0`, and intersecting parts. For the intersecting parts, a sub-plan reads the filter and primary key columns without `FINAL` into a set through `CreatingSetStep`. `LazyFinalKeyAnalysisStep` then re-runs the index analysis with `PK IN set`. `InputSelectorStep` chooses the lazy `FINAL` read (`LazyReadReplacingFinalSource` and `JoinLazyColumnsStep`) if enough marks were filtered, and the original read otherwise.
- **Example:** `SELECT * FROM rmt FINAL WHERE status = 'x'` ⇒ `Union(non-intersecting read, InputSelector(signal = set plan, true = lazy FINAL, false = original FINAL read))`.
- **Conditions:** The table is a `ReplacingMergeTree` with a non-empty primary key. There is a `WHERE`, `PREWHERE` or row policy, no stateful function in the filter, no projection, no distributed bucket read, and no early-exit `LIMIT`/`DISTINCT` above it. The pass is not already under an `InputSelectorStep`. Read-in-order reads only use the full non-intersecting replacement.
- **Notes:** It runs on leaving each node of the same traversal as entry 125, also inside subtrees that lazy materialization transformed.

#### 127. `tryMergeExpressions` (final merge)
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeTree.cpp` (calls into `mergeExpressions.cpp`)
- **Enabled by:** `query_plan_merge_expressions` (default `1`) and `query_plan_enable_optimizations` (default `1`)
- **Rewrite:** Merges adjacent `ExpressionStep`s left by the passes above. `PREWHERE` replaces a fully consumed filter with an expression, and lazy materialization adds an expression above `JoinLazyColumnsStep`.
- **Example:** `Expression → Expression → JoinLazyColumns` ⇒ `Expression → JoinLazyColumns`.
- **Conditions:** It needs plan optimizations on. This keeps mutation chains unmerged, because each mutation is one expression step. Without this merge, a re-optimized plan-based parallel replicas fragment would not match this plan for automatic parallel replicas.

#### 128. `updateQueryConditionCache` (re-walk)
- **Source:** `src/Processors/QueryPlan/Optimizations/updateQueryConditionCache.cpp`
- **Enabled by:** `use_query_condition_cache` (default `1`), here only if join runtime filters were added, predicates were propagated across joins, or lazy materialization was applied
- **Rewrite:** Sets the query condition cache key (`setConditionForQueryConditionCache`) on the `FilterStep` above each `ReadFromMergeTree`/`ReadFromMemoryStorageStep` again, because the merges above rebuilt the `FilterStep`s and dropped the key.
- **Example:** `Filter(x > 5) → ReadFromMergeTree` ⇒ the same plan, with the filter tagged to record granules without matches.
- **Conditions:** A single deterministic filter output; time conditions derived from `now()` are allowed with `use_query_condition_cache_for_time_conditions`. No `FINAL` and no `arrayJoin`. TopK reads are skipped unless `use_query_condition_cache_for_top_k` is set.

#### 129. `force_optimize_projection` / `force_optimize_projection_name` check
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeTree.cpp`
- **Enabled by:** `force_optimize_projection` (default `0`) or `force_optimize_projection_name` (default `''`), both only with `optimize_use_projections = 1`
- **Rewrite:** None; this is an enforcement check. If the plan reads a `MergeTree` table and no projection was applied, it throws `PROJECTION_NOT_USED`. If the named projection was not applied, it throws `INCORRECT_DATA`. The message includes the rejection reasons that entries 103 and 107 collected.
- **Example:** `SET force_optimize_projection = 1; SELECT * FROM t WHERE non_key = 1` ⇒ exception.
- **Conditions:** Skipped when the context sets `skipsForcedProjectionCheck`. The rejection reasons can be hidden (`hide_projection_reject_reasons`).

#### 130. `optimizeWindowByLayers`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeWindowByLayers.cpp`
- **Enabled by:** `optimize_read_in_order` (default `1`), requires `query_plan_enable_optimizations`; not under `make_distributed_plan`
- **Rewrite:** A window `FinishSorting` with `PARTITION BY` over a read in order is changed so the read is split into primary-key layers (`splitIntersectingPartsRangesIntoLayers`). Rows with equal window partition keys stay in one layer, and the sorting becomes `convertToPartitionedFinishSorting`. Each layer is merged by itself and needs no global merge and scatter.
- **Example:** `SELECT k, sum(v) OVER (PARTITION BY k ORDER BY ts) FROM t` with `ORDER BY (k, ts)` ⇒ a layered read and a partitioned `FinishSorting`.
- **Conditions:** The read is in order with direction `1`, uses several streams, and has no `FINAL`, no parallel reading or replicas, no distributed buckets, and no per-partition ports. No limit or limit-by hint on the sorting. The `PARTITION BY` contains table columns that determine a primary-key prefix (without `NaN`-capable types). The layer prefix is capped by the read-in-order prefix.
- **Notes:** It runs before `applyOrder`, because the layered sorting keeps one stream per layer.

#### 131. `applyOrder`
- **Source:** `src/Processors/QueryPlan/Optimizations/applyOrder.cpp` (calls `enableMemoryBoundMerging.cpp`)
- **Enabled by:** always. The sorting conversion uses `optimize_sorting_by_input_stream_properties` (default `1`), requires `query_plan_enable_optimizations`; the `DISTINCT` part uses `optimize_distinct_in_order` (default `1`).
- **Rewrite:** A bottom-up pass that propagates sorting properties (per stream or global) from sources, in-order aggregations, `MergingAggregatedStep`, sortings and `full_sorting_merge` joins. With these properties:
  - a `Full` `SortingStep` becomes `FinishSorting` on the common prefix;
  - a `DistinctStep` or `LimitByStep` (also `NegativeLimitByStep`) switches to in-order mode;
  - the final `DISTINCT` or a spilling `LIMIT BY` is told to preserve the input order;
  - memory-bound merging is enabled for remote reads under `MergingAggregatedStep`.
- **Example:** `SELECT * FROM (SELECT * FROM t ORDER BY a) ORDER BY a, b` ⇒ the outer `Sorting` becomes `FinishSorting(prefix a)`.
- **Conditions:** A partitioned `FinishSorting` does not advertise its order, to avoid deadlock. `parallel_full_sorting_merge` joins advertise no order.

#### 132. `optimizeLimitForAggregationInOrder`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeLimitForAggregationInOrder.cpp`
- **Enabled by:** `optimize_aggregation_in_order_limit` (default `1`), requires `query_plan_enable_optimizations`. It only acts on aggregations in order, which need `optimize_aggregation_in_order`.
- **Rewrite:** For `Limit → Sorting → AggregatingStep (in order)`, with transparent steps in between, where the `ORDER BY` is a prefix of the group-by sort description, it sets a limit hint on the aggregation (`setLimitHint`), so it stops after enough groups.
- **Example:** `SELECT a, count() FROM t GROUP BY a ORDER BY a LIMIT 10` with `optimize_aggregation_in_order = 1`.
- **Conditions:** No `WITH TIES` and no read-till-end. The aggregation is final, without overflow row or `GROUPING SETS`. No `TotalsHavingStep`, `ExtremesStep`, `WindowStep` or query result cache step in between. Expressions must pass the sort columns through unchanged.
- **Notes:** It must run after `applyOrder`, which converts the `SortingStep` to `FinishSorting`.

#### 133. `applyStreamDisjointness`
- **Source:** `src/Processors/QueryPlan/Optimizations/applyStreamDisjointness.cpp`
- **Enabled by:** always. Each consumer has its own gate: `allow_parallel_distinct` (default `1`), `allow_distinct_partitions_independently`, `allow_window_partitions_independently`, `allow_limit_by_partitions_independently`, `allow_creating_set_partitions_independently` and `allow_aggregate_partitions_independently` (all default `1`).
- **Rewrite:** Propagates a "streams are disjoint by key" property bottom-up through unary steps. Its sources are per-partition reads (entries 109 to 114) and window hash scatters. Its consumers use it as follows:
  - the final `DISTINCT` skips its merge (`skipStreamMerging`) or switches to parallel hash `DISTINCT` (`enableParallelDistinct`);
  - a window sorting skips its scatter (`skipScatterByPartition`);
  - `LIMIT BY` skips its merge;
  - `CreatingSetStep` gets a preliminary `DISTINCT` (`enablePreliminaryDistinct`);
  - `AggregatingStep` skips its merge (`skipMerging`).

  A preliminary `DISTINCT` over a finite read also coalesces its output.
- **Example:** `SELECT DISTINCT d FROM t` with `PARTITION BY d` ⇒ the final `DISTINCT` deduplicates each partition stream without a merge.
- **Conditions:** Joins and unions reset the property. `max_rows_to_group_by` and sort size limits block reuse. The cost heuristics apply unless forced.

#### 134. `optimizeMultiwayMergeJoin`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeMultiwayMergeJoin.cpp`
- **Enabled by:** `query_plan_join_multiway_merge` (default `0`, experimental); not under `make_distributed_plan`
- **Rewrite:** Replaces a subtree of `full_sorting_merge` `INNER ALL` joins whose keys are all equal to each other with one `MultiwayMergeJoinStep` over all the leaf inputs. The intermediate merge-join sorts and pure projections are dropped, and every leaf keeps its own sort.
- **Example:** `a JOIN b ON a.k = b.k JOIN c ON b.k = c.k` with `join_algorithm = 'full_sorting_merge'` ⇒ `MultiwayMergeJoin(sort(a), sort(b), sort(c))`.
- **Conditions:** Every output row must combine leaf rows with equal key tuples, and every output column must come from one leaf (`isValidGroup`). No `arrayJoin` in the connecting projections.
- **Notes:** It runs before `optimizeJoinByShards`, which then shards all inputs of the multiway join by the same ranges.

#### 135. `optimizeJoinByShards`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeJoinByShards.cpp`
- **Enabled by:** `query_plan_join_shard_by_pk_ranges` (default `1`)
- **Rewrite:** When the join keys contain a common primary-key prefix of the leftmost `MergeTree` read on both sides, all parts of all sources are split together into primary-key range layers. Each read outputs one port per layer, and the joins are executed per shard (`enableJoinByLayers`). The merge-join sortings sort each shard independently. Chains of joins are supported, using the minimum common prefix.
- **Example:** `SELECT * FROM a JOIN b ON a.id = b.id`, both `ORDER BY id` ⇒ N independent joins, each over one id range of `a` and `b`.
- **Conditions:** A single equality clause and no `ASOF`. The kind is `LEFT`, `RIGHT`, `INNER` or `FULL`; `RIGHT` and `FULL` end the chain. The reads have no `FINAL`, no parallel reading, no distributed buckets and no per-partition ports. Only `Expression`/`Filter`/preliminary `DISTINCT`/hash join steps lie on the path. `join_use_nulls` is not supported.

#### 136. `optimizeJoinByPartitions`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeJoinByShards.cpp`
- **Enabled by:** `query_plan_join_shard_by_partitions` (default `0`, experimental)
- **Rewrite:** For a hash join of two `MergeTree` reads partitioned by the same function of the join keys, the partitions are grouped into layers, one port per layer on both reads. The join runs port by port, with an independent hash table per group (`IJoin::cloneForShard`). Partitions that exist on one side only, and cannot produce output, are not read.
- **Example:** `l JOIN r ON l.date = r.date`, both `PARTITION BY toYYYYMM(date)`.
- **Conditions:** The inputs read `MergeTree` directly. A hash join (also one that can spill). Every part must be in the partition that the current partition key gives on its minmax values; types that could have been `Enum` are refused. The pass runs after `optimizeJoinByShards`, which claims its reads first.

#### 137. `markSealGatedReading`
- **Source:** `src/Processors/QueryPlan/Optimizations/markSealGatedReading.cpp`
- **Enabled by:** `enable_join_seal_gated_reading` (default `0`, experimental). It needs join runtime filters (`enable_join_runtime_filters`, default `1`).
- **Rewrite:** Marks the probe-side read of a hash join so that it is gated on the completion ("seal") of the build-side runtime filters. Once they are sealed, the read refines its mark ranges by the exact key values or the range envelope. It covers the longest primary-key prefix that this join's filters cover.
- **Example:** `SELECT … FROM big JOIN small ON big.pk = small.k` ⇒ `big` is not read until the filter of `small` is complete, and then only the matching mark ranges are read.
- **Conditions:** The join pipeline is `FillRightFirst`, not a set-operation join. The probe input is a plain read, without `FINAL` and without parallel reading. The covering filters are built by this join, can become positive predicates (no anti filter) and record exact values.
- **Notes:** It runs after the runtime filters were pushed into the read, because the mark is detected from the `__applyFilter` conjunct of the read's own filter.

#### 138. `optimizeParallelFullSortingMergeJoin`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeJoinByShards.cpp`
- **Enabled by:** `join_algorithm` containing `parallel_full_sorting_merge` and actually selected (default `'direct,hash,inequality'`, so off). It uses `max_threads` shards and never runs under `make_distributed_plan`.
- **Rewrite:** The pre-join full sorts of both sides scatter rows by the hash of the join keys into independent partitions (`convertToScatteredFullSort`), and the merge join runs shard by shard (`enableJoinByLayers`). The output is unordered.
- **Example:** `SET join_algorithm = 'parallel_full_sorting_merge'; SELECT … FROM a JOIN b USING k` ⇒ `max_threads` merge joins.
- **Conditions:** `FullSortingMergeJoin::isParallel`, not `ASOF`, at least two shards.

#### 139. `disableSpreadingSmallReadUnderFullSorting`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** always
- **Rewrite:** Under a `Full` sorting without `LIMIT` or `PARTITION BY`, which merges all its streams on one thread, it disables `allow_spreading_small_read` on the `MergeTree` reads that feed it. A small read then keeps its default stream count instead of being cut into more, smaller tasks.
- **Example:** `SELECT * FROM small_t ORDER BY x`.
- **Conditions:** Only reads reached through `Union`, `Expression`/`Filter`/`ArrayJoin`/`FilledJoin`/sets steps, or the probe side of a non-parallel `FillRightFirst` join.
- **Notes:** It runs after every pass that converts a full sorting or gives it partitions.

#### 140. `applyGroupByTopKOfInitiator`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeGroupByTopK.cpp`
- **Enabled by:** `enable_group_by_top_k_optimization` (default `1`), requires `query_plan_enable_optimizations`. Also `distributed_group_by_top_k` (internal; non-zero only on a parallel replicas follower, set by the initiator).
- **Rewrite:** On a parallel replica, whose plan is rooted at a partial aggregation (possibly below `CreatingSetsStep`/`BlocksMarshallingStep`), it applies the top-K heap to the partial `AggregatingStep` by all keys with the `K` that the initiator sent.
- **Example:** a follower of `SELECT k, count() FROM t GROUP BY k LIMIT 10` keeps at most a bounded set of groups.
- **Conditions:** Not under `make_distributed_plan`, and the root passes `validateAggregatingStep(final = false)`.

#### 141. `tryOptimizeGroupByTopK`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeGroupByTopK.cpp`
- **Enabled by:** `enable_group_by_top_k_optimization` (default `1`), requires `query_plan_enable_optimizations`. Also `query_plan_max_limit_for_top_k_optimization` (default `1000`).
- **Rewrite:** For `Limit → [Sorting(Full)] → [Expression] → AggregatingStep`, where the `ORDER BY` is a prefix of the keys (or there is no `ORDER BY`), the aggregation keeps only a top-K heap of groups (`applyTopKOptimization`). Without a sorting, a synthetic sort is added. It can also attach a dynamic threshold filter to the read (`enable_group_by_top_k_dynamic_filtering`). Over a `MergingAggregatedStep` of parallel replicas, with no `ORDER BY`, it applies the heap to the local aggregation and sends `K` to the replicas through `distributed_group_by_top_k` (`tryOptimizeGroupByTopKOverRemoteMerge`).
- **Example:** `SELECT k, count() FROM t GROUP BY k ORDER BY k LIMIT 10`.
- **Conditions:** No `WITH TIES` and no read-till-end. `limit ≥ 1`, `limit ≤ query_plan_max_limit_for_top_k_optimization` (unless that setting is `0`) and `limit ≤ TopKParams::max_k`. No `arrayJoin` in between. Not under `make_distributed_plan`. Skipped when hash table statistics predict at most `1.5 * limit` groups.
- **Notes:** It runs after every pass that can rewrite aggregation, sorting, projections, distributed fragments or parallel replicas, so nothing later has to retract the heap.

#### 142. `tryPushHavingPrefilterIntoAggregation`
- **Source:** `src/Processors/QueryPlan/Optimizations/aggregationHavingPrefilter.cpp`
- **Enabled by:** `query_plan_aggregation_having_prefilter` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** For `Filter(HAVING count() <cmp> const AND …) → AggregatingStep`, the bound on `count()` is installed in the aggregation. While a two-level bucket is converted to chunks, groups whose count cannot satisfy the bound are skipped before their keys are materialized and finalized.
- **Example:** `SELECT k FROM t GROUP BY k HAVING count() > 100`.
- **Conditions:** Not under `make_distributed_plan` or `serialize_query_plan`. The aggregation is final, with keys, no `GROUPING SETS`, no overflow row, no `only_merge`, not in order, no skipped merging, and no top-K or bucket top-K. The filter has no `arrayJoin` and is not sensitive to the evaluation count. Only a no-argument `count()` qualifies.
- **Notes:** This changes semantics in edge cases, which is documented: a conjunct that would throw on rejected groups is not evaluated. `compatibility` < `26.10` turns it off. It runs after `tryOptimizeGroupByTopK`, and refuses an aggregation that has `top_k`.

#### 143. `considerEnablingParallelReplicas`
- **Source:** `src/Processors/QueryPlan/Optimizations/considerEnablingParallelReplicas.cpp`
- **Enabled by:** `automatic_parallel_replicas_mode` (default `0`; `1` = switch, `2` = only collect statistics). It requires `enable_parallel_replicas`, `parallel_replicas_local_plan = 1`, `enable_shared_storage_snapshot_in_query = 1` and `cluster_for_parallel_replicas`. The threshold is `automatic_parallel_replicas_min_bytes_per_replica`.
- **Rewrite:** Builds a parallel-replicas variant of the plan with `query_plan_with_parallel_replicas_builder` and matches its boundary to the single-node plan by node hashes. It instruments the matched node to collect dataflow statistics, then uses statistics collected in earlier executions to decide whether parallel replicas pay off. If they do, the plan is replaced with the parallel-replicas plan (`replaceNodeWithPlan`). Boundaries are remembered per plan (`automatic_parallel_replicas_remember_boundary`).
- **Example:** a large aggregation over `MergeTree` that was measured as reading many bytes ⇒ switched to plan-based parallel replicas on the next execution.
- **Conditions:** No forced projection. The root is not a set-building `CreatingSetStep`, and there is no `DelayedMaterializingCTEsStep`. The largest read is above the byte threshold (mode `1`). All instrumented steps support statistics collection.
- **Notes:** It runs after every pass that changes the plan, so that it measures and switches the settled plan.

#### 144. `optimizeAggregationInOrderLayers`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** `optimize_aggregation_in_order` (default `0`), requires `query_plan_enable_optimizations`; not under `make_distributed_plan`
- **Rewrite:** For an in-order `GROUP BY` whose keys are table columns that cover a primary-key prefix, it splits the read into layers that share no group (`splitReadInOrderIntoLayers`, "like streams"). The aggregation then skips merging (`skipMerging`). For the in-order `uniqExact` from entry 108, it applies the layer split, or clears the in-order mode if the read changed and has several streams.
- **Example:** `SELECT a, count() FROM t GROUP BY a` in order ⇒ the layers are aggregated in parallel without `FinishAggregatingInOrderTransform`.
- **Conditions:** In order, without explicit sorting, `GROUPING SETS`, memory-bound merging or `max_rows_to_group_by`. No small limit hint. Read direction `1`, no parallel reading, no distributed buckets, no per-partition ports, no masking policy. Not too many parts, and the statistics show few rows per group (`hasManyRowsPerGroup` is false).
- **Notes:** It runs after every pass that can replace the read.

#### 145. `useShuffleForOrderByRand`
- **Source:** `src/Processors/QueryPlan/Optimizations/useShuffleForOrderByRand.cpp`
- **Enabled by:** `query_plan_use_shuffle_for_order_by_rand` (default `1`), requires `query_plan_enable_optimizations`; not under `make_distributed_plan`
- **Rewrite:** A `Full` `SortingStep` by a single key that is computed only as `rand()` or `rand64()` in the `ExpressionStep` right below is replaced by a `ShuffleStep`. The step shuffles the rows in O(n) and fills the key column with sorted random keys of the same distribution.
- **Example:** `SELECT * FROM t ORDER BY rand() LIMIT 100` ⇒ `Shuffle → Expression(rand())`.
- **Conditions:** No partitions, no merge-join sorting, no TopK threshold tracker, no `WITH FILL` and no collation. No external-sort thresholds and no size limits. The key is not used elsewhere, and its type is `UInt32`/`UInt64`; `rand64` with a `LIMIT` is excluded.
- **Notes:** It runs late, so that every pass that works with `SortingStep` has already run.

#### 146. `useConcatForReadInOrderOfSinglePart`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** always for executable plans: not under `make_distributed_plan`, and not in the automatic parallel replicas probe plan (`query_plan_optimize_primary_key` is internal and on by default)
- **Rewrite:** A `FinishSorting`/`PartialSorting` whose streams come, in order, from consecutive ranges of one data part (through stream-preserving steps) is marked so that the streams are concatenated instead of merged (`setInputStreamsAreConsecutiveRanges`). The same applies to the branches of a `UnionStep` (`concatStreamsOfInputs`) and to `ReadFromMerge` children.
- **Example:** `SELECT * FROM t WHERE f(x) ORDER BY pk` over a single part with `PREWHERE` ⇒ concatenated streams instead of a k-way merge.
- **Conditions:** The read is in order with direction `1`, with no `FINAL`, no per-partition ports, no parallel replicas and no distributed buckets. It has a `PREWHERE` or row policy, does not emit virtual rows, and reads exactly one part without layers. Buffering is on and `read_in_order_max_bytes_to_prefetch` is non-zero. No limit and no limit-by hint.

#### 147. `disableCompilationOverAtMostOneRow`
- **Source:** `src/Processors/QueryPlan/Optimizations/disableCompilationOverAtMostOneRow.cpp`
- **Enabled by:** always. It affects JIT, `compile_expressions` (default `1`).
- **Rewrite:** Disables JIT compilation (`disableCompilation`) of an `ExpressionStep` whose input has at most one row (`isUniqueByColumns` with no columns), because compilation cannot pay off there.
- **Example:** `SELECT sum(x) * 2 + 1 FROM t` ⇒ the expression above the aggregation without keys is not compiled.
- **Conditions:** The step has one child and no `arrayJoin`.

#### 148. `allowReadingShardsFromSeveralReplicas`
- **Source:** `src/Processors/QueryPlan/Optimizations/allowReadingShardsFromSeveralReplicas.cpp`
- **Enabled by:** always. It is effective only with offset-based parallel replicas (`parallel_replicas_mode` = `sampling_key`/`custom_key_sampling`/`custom_key_range`, `enable_parallel_replicas > 0`, `max_parallel_replicas > 1`).
- **Rewrite:** For each `ReadFromRemote`, it looks at the first consumer that does not just pass the streams on (that is, not `Expression`/`Filter`/`Union`). If that consumer ignores the stream order (hash aggregation, non-memory-bound merge, full sort), several replicas may read one shard (`PoolMode::GET_MANY`). Otherwise one replica is used per shard.
- **Example:** `SELECT k, count() FROM dist GROUP BY k` ⇒ each shard is read from several replicas.
- **Conditions:** If the same read feeds several consumers, all of them must allow it.
- **Notes:** It runs last, because it reads the final consumers of every remote read.

#### 149. `removeSetsOfAlwaysFalseScope`
- **Source:** `src/Processors/QueryPlan/Optimizations/addPlansForSets.cpp`
- **Enabled by:** always. It is part of `addStepsToBuildSets`, which runs with the internal `build_sets` (default true), outside `make_distributed_plan`.
- **Rewrite:** If a `DelayedCreatingSetsStep` sits above a constant always-false `FilterStep` or a `LIMIT 0` (through `Expression`, `Extremes`, `BlocksMarshalling` and nested delayed-sets steps), its input is replaced by `ReadNothingStep` and its sets are detached, so they are never built.
- **Example:** `SELECT * FROM t WHERE 0 AND x IN (SELECT …)` ⇒ the subquery set is not built.
- **Conditions:** The `LIMIT` is not read-till-end, and the input cannot produce totals (`canProduceTotals`).
- **Notes:** It runs on entering each node, before `addPlansForSets` runs on the same node.

#### 150. `addPlansForSets`
- **Source:** `src/Processors/QueryPlan/Optimizations/addPlansForSets.cpp`
- **Enabled by:** always (`build_sets`, internal, default true); not under `make_distributed_plan`, where the initiator builds the sets and ships their values
- **Rewrite:** Replaces each `DelayedCreatingSetsStep` with a `CreatingSetsStep` ("Create sets before main query execution"). The step's children are the main input and the optimized plans that build each set (`DelayedCreatingSetsStep::makePlansForSets`).
- **Example:** `SELECT * FROM t WHERE x IN (SELECT y FROM u)` ⇒ `CreatingSets → [main plan, CreatingSet ← plan of u]`.
- **Conditions:** It runs bottom-up, on leaving each node.
- **Notes:** It runs before `resolveMaterializingCTEs`, so that a synchronous `buildSetInplace` can materialize a referenced CTE through the safety-net `DelayedMaterializingCTEsStep` that `forceMaterializeCTE` planted.

#### 151. `resolveMaterializingCTEs`
- **Source:** `src/Processors/QueryPlan/Optimizations/addPlansForMaterializingCTEs.cpp`
- **Enabled by:** always (`materialize_ctes`, internal, default true); not under `make_distributed_plan`. Such steps exist only with `enable_materialized_cte` (default `0`, experimental).
- **Rewrite:** The first traversal optimizes the plan of every materialized CTE referenced by a `DelayedMaterializingCTEsStep` (`optimizePlans`). The second traversal replaces each such step with a `MaterializingCTEsStep` ("Materialize CTEs before main query execution"). Its children are the plans of the CTEs that were not already materialized in place.
- **Example:** `WITH c AS MATERIALIZED (SELECT …) SELECT * FROM c JOIN c AS c2 …` ⇒ `MaterializingCTEs → [main plan, plan of c]`.
- **Conditions:** The second traversal is skipped when the first one found no `DelayedMaterializingCTEsStep`.

**Optimization files not reached from this range:** `optimizeMinMaxFromStatistics.cpp` (`tryMinMaxFromFormatStatistics`, `optimize_min_max_from_files`), `aggregationBucketTopK.cpp` (`tryPushBucketTopKIntoAggregation`, `query_plan_aggregation_bucket_top_k`) and `optimizeTopK.cpp` (`tryOptimizeTopK`) are first-pass optimizations registered in `getOptimizations` in `Optimizations.h`. `optimizeTopK.cpp` also provides `installTopKDynamicFilter` (entry 118). `optimizeDirectReadFromTextIndex.cpp` (`processAndOptimizeTextIndexFunctions`) and `optimizeLazyMaterialization3.cpp` are called earlier in `optimizeTreeSecondPass`, before `lowerArrayJoinFunctions`. Column-statistics min/max aggregates are a candidate inside `optimizeUseAggregateProjections` (entry 103). `enableMemoryBoundMerging.cpp` is called from `applyOrder` (entry 131).
