# Query rewrite optimization passes in ClickHouse

This overview covers ClickHouse `master` at commit `87c4efdb4a00` (2026-12-19). Every setting name and default was checked against the `DECLARE` in `src/Core/Settings.cpp`, and every pass was read from its source at that commit. The defaults given are those of a fresh server with no `compatibility` setting.

## How to read this document

On master a `SELECT` is rewritten in two main stages:

1. **The analyzer's query-tree passes** (section 2) rewrite the resolved query tree, the logical form of the query. There are 47 of them, registered in `addQueryTreePasses` (`src/Analyzer/QueryTreePassManager.cpp`), and they run once each in a fixed order. They are labelled `A1` to `A47` here, in execution order.
2. **The query-plan optimizer** (section 3) rewrites the `QueryPlan` that `Planner` builds from the tree.
   - The *first pass* (`P1.*`) is a set of local rewrites applied bottom-up until nothing changes, followed by global column pruning.
   - The *second pass* (`P2.*`) is a fixed sequence of whole-plan traversals: index analysis, join reordering, `PREWHERE`, read-in-order, projections, lazy materialization, set building, and so on.

Some rewrites happen outside these two pass managers: in AST preprocessing, in `Planner`, in storages (`Distributed`, `MergeTree`) and in the experimental Cascades optimizer. They are covered in sections 1, 4 and 5.

The old (non-analyzer) query analysis was removed in v26.10. `enable_analyzer = 0` is still accepted but is replaced with `1`, so `TreeOptimizer`/`TreeRewriter` optimizations no longer run for `SELECT` (see [4.F](#4f-legacy-treerewriter--treeoptimizer)).

Each pass entry has these fields:
- **Source**: the file that implements the pass.
- **Enabled by**: the user-facing setting and its default. "always" means no setting turns it off. For plan optimizations, most settings also require `query_plan_enable_optimizations = 1`.
- **Rewrite** and **Example**: what the pass changes.
- **Conditions**: preconditions.
- **Notes**: ordering dependencies and caveats.

To see the passes in action, use `EXPLAIN QUERY TREE passes = N` (which runs the first `N` analyzer passes; `dump_passes = 1` lists them), `EXPLAIN SYNTAX run_query_tree_passes = 1`, `EXPLAIN PLAN` (optimized plan) and `EXPLAIN PLAN optimize = 0`.

## Contents

1. [End-to-end pipeline](#1-end-to-end-pipeline)
2. [Analyzer query-tree passes](#2-analyzer-query-tree-passes)
3. [Query-plan optimizations](#3-query-plan-optimizations)
4. [Rewrites outside the two pass managers](#4-rewrites-outside-the-two-pass-managers)
5. [The Cascades optimizer](#5-the-cascades-optimizer)
6. [Appendix: comments and docs that disagree with the code](#6-appendix-comments-and-docs-that-disagree-with-the-code)

## 1. End-to-end pipeline

This part traces a `SELECT` from the query text to the executable pipeline on master (commit `87c4efdb4a00`). The old analyzer is gone: `InterpreterFactory` sends every `ASTSelectQuery`, `ASTSelectWithUnionQuery` and `ASTSelectIntersectExceptQuery` to `InterpreterSelectQueryAnalyzer` (`src/Interpreters/InterpreterFactory.cpp`). `enable_analyzer = 0` is accepted, but `normalizeAnalyzerSettings` (`executeQuery.cpp`) and `Context` (`src/Interpreters/Context.cpp`) both change it back to `1`.

### 1.1 Ordered pipeline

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
| 12 | `QueryTreePassManager` (`buildQueryTreeAndRunPasses`) | `addQueryTreePasses` registers the passes (see [section 2](#2-analyzer-query-tree-passes)). The first `QueryTreePassManager::resolve_passes_count` = 4 passes do the resolution: `QueryAnalysisPass`, `GroupingFunctionsResolvePass`, `AutoFinalOnQueryPass` and `RemoveUnusedProjectionColumnsPass`. If `ignore_ast_optimizations`, `is_create_view` or a `SECONDARY_QUERY` applies, only `runOnlyResolve` and then `DisableParallelReplicasPass` run, so a shard does not change its output header. Otherwise `runOnlyResolve` runs, `getResultColumnOrigins` is collected, and then `runFrom(resolve_passes_count)` runs all optimization passes. Last, `replaceStorageInQueryTree` puts the view source of an MV insert in place of the table. | `InterpreterSelectQueryAnalyzer.cpp`, `src/Analyzer/QueryTreePassManager.cpp` |
| 13 | `Planner` constructor | `buildPlannerContext` builds the `GlobalPlannerContext` from `findQueryForParallelReplicas`, `findTableForParallelReplicas`, `findTableUnionForParallelReplicas` and `collectFiltersForAnalysis`. The last one builds a plan over dummy tables and runs `QueryPlan::optimize` on it to compute the filter pushed down to every table (see [section 4](#4-rewrites-outside-the-two-pass-managers)). | `src/Planner/Planner.cpp`, `src/Planner/PlannerSteps.cpp` |
| 14 | Automatic parallel replicas builder (optional) | If `automatic_parallel_replicas_mode` is non-zero (default `0`), stores a closure that later builds a second plan with parallel replicas from a clone of the AST. The plan pass `considerEnablingParallelReplicas` compares the two plans. | `buildQueryPlanForAutomaticParallelReplicas`, `InterpreterSelectQueryAnalyzer.cpp` |
| 15 | `Planner::buildQueryPlanIfNeeded` | `buildPlanForUnionNode` / `buildPlanForQueryNode` turn the query tree into a logical `QueryPlan`. Planner-level rewrites happen here (trivial count/min/max, `HAVING`→`WHERE`, decorrelation, `IN`→join, `PREWHERE` / row-policy placement, distributed reads, and so on; see [section 4](#4-rewrites-outside-the-two-pass-managers)). Storages get `read` calls, where `StorageDistributed` and the others do their own rewrites. | `src/Planner/Planner.cpp`, `src/Planner/PlannerJoinTree.cpp`, `src/Planner/PlannerSteps.cpp` |
| 16 | `applyDistributedPlanFallbackIfNeeded` | Only with `make_distributed_plan` (default `false`, beta): decides on the unoptimized plan whether it can be distributed. If it cannot, it falls back to local execution (`distributed_plan_fallback_to_local_execution`, default `true`). | `InterpreterSelectQueryAnalyzer.cpp`, `QueryPlan::applyDistributedPlanFallbackToLocal` |
| 17 | `QueryPlan::optimize` | Runs `tryRemoveRedundantSorting`, then `optimizeTreeFirstPass`, then `optimizeTreeSecondPass` (which contains the Cascades optimizer, see [section 5](#5-the-cascades-optimizer)), then `addStepsToBuildSets`, then `resolveMaterializingCTEs`. The last two are skipped when `make_distributed_plan` is on. Called up front from `InterpreterSelectQueryAnalyzer::buildQueryPipeline` so the time is attributed to `QueryPlanOptimizeMicroseconds`. | `src/Processors/QueryPlan/QueryPlan.cpp`, `.../Optimizations/optimizeTree.cpp` |
| 18 | `QueryPlan::buildQueryPipeline(do_optimize = false)` | With `make_distributed_plan`, `convertToDistributed` → `cutIntoDistributedPlan` → `makeDistributedPlan` splits the plan into stages at the exchange steps. Then the processors are built. | `QueryPlan.cpp`, `.../Optimizations/makeDistributed.cpp` |

A shard that receives a serialized plan (`serialize_query_plan`, default `false`) skips stages 9–15. `executeQuery.cpp` calls `QueryPlan::makeSets`, `resolveStorages`, `applyDistributedPlanFallbackToLocal` and `QueryPlan::optimize` on the deserialized plan.

### 1.2 Other callers of `QueryTreePassManager`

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

### 1.3 Other callers of `QueryPlan::optimize`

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

## 2. Analyzer query-tree passes

`QueryTreePassManager::run` runs each pass once, in registration order, over the whole query tree, including subqueries, CTEs and `UNION` arms. In debug and sanitizer builds a `ValidationChecker` runs after every pass. The first four passes (`QueryTreePassManager::resolve_passes_count = 4`) do resolution and do not change the result header. Only these four run for:
- secondary (shard) queries,
- `CREATE VIEW`,
- interpreters created with `ignore_ast_optimizations`.

In those cases `DisableParallelReplicasPass` also runs, as a correctness step (`InterpreterSelectQueryAnalyzer.cpp`). So every optimization pass from `A5` on runs **only on the initiator**, and the shards receive the already-optimized query.

### 2.1 Index of analyzer passes

| # | Pass | Enabled by |
|---|---|---|
| [A1](#a1-queryanalysispass) | `QueryAnalysisPass` | always (it is the resolver). |
| [A2](#a2-groupingfunctionsresolvepass) | `GroupingFunctionsResolvePass` | always. |
| [A3](#a3-autofinalonquerypass) | `AutoFinalOnQueryPass` | `final` (default `0`) |
| [A4](#a4-removeunusedprojectioncolumnspass) | `RemoveUnusedProjectionColumnsPass` | always. |
| [A5](#a5-prunearrayjoincolumnspass) | `PruneArrayJoinColumnsPass` | always, unless `enable_unaligned_array_join` (default `0`) is set. |
| [A6](#a6-dictgettupleelementpass) | `DictGetTupleElementPass` | `optimize_dictget_tuple_element` (default `1`) |
| [A7](#a7-convertemptystringcomparisontofunctionpass) | `ConvertEmptyStringComparisonToFunctionPass` | `optimize_empty_string_comparisons` (default `1`) |
| [A8](#a8-aggregatefunctionifconstantconditionpass) | `AggregateFunctionIfConstantConditionPass` | always. |
| [A9](#a9-functiontosubcolumnspass) | `FunctionToSubcolumnsPass` | `optimize_functions_to_subcolumns` (default `1`) |
| [A10](#a10-convertlogicalexpressiontocnfpass) | `ConvertLogicalExpressionToCNFPass` | `convert_query_to_cnf` (default `0`). |
| [A11](#a11-regexpfunctionrewritepass) | `RegexpFunctionRewritePass` | `optimize_rewrite_regexp_functions` (default `1`) |
| [A12](#a12-rewritesumfunctionwithsumandcountpass) | `RewriteSumFunctionWithSumAndCountPass` | `optimize_arithmetic_operations_in_aggregate_functions` (default `1`) |
| [A13](#a13-uniqtocountpass) | `UniqToCountPass` | `optimize_uniq_to_count` (default `1`) |
| [A14](#a14-rewritearrayexiststohaspass) | `RewriteArrayExistsToHasPass` | `optimize_rewrite_array_exists_to_has` (default `1`) |
| [A15](#a15-rewritearrayfilterlengthtoarraycountpass) | `RewriteArrayFilterLengthToArrayCountPass` | `optimize_rewrite_array_filter_length_to_array_count` (default `1`) |
| [A16](#a16-rewritehastoinpass) | `RewriteHasToInPass` | `optimize_rewrite_has_to_in` (default `1`) |
| [A17](#a17-normalizecountvariantspass) | `NormalizeCountVariantsPass` | `optimize_normalize_count_variants` (default `1`) |
| [A18](#a18-distancetransposedpartialreadspass) | `DistanceTransposedPartialReadsPass` | `optimize_qbit_distance_function_reads` (default `1`) |
| [A19](#a19-aggregatefunctionofgroupbykeyspass) | `AggregateFunctionOfGroupByKeysPass` | `optimize_aggregators_of_group_by_keys` (default `1`) |
| [A20](#a20-aggregatefunctionsarithmeticoperationspass) | `AggregateFunctionsArithmeticOperationsPass` | `optimize_arithmetic_operations_in_aggregate_functions` (default `1`) |
| [A21](#a21-uniqinjectivefunctionseliminationpass) | `UniqInjectiveFunctionsEliminationPass` | `optimize_injective_functions_inside_uniq` (default `1`) |
| [A22](#a22-iftransformstringstoenumpass) | `IfTransformStringsToEnumPass` | `optimize_if_transform_strings_to_enum` (default `0`) |
| [A23](#a23-inversedictionarylookuppass) | `InverseDictionaryLookupPass` | `optimize_inverse_dictionary_lookup` (default `1`, since 25.12) |
| [A24](#a24-optimizedateordatetimeconverterwithpreimagepass) | `OptimizeDateOrDateTimeConverterWithPreimagePass` | `optimize_time_filter_with_preimage` (default `1`) |
| [A25](#a25-comparisontupleeliminationpass) | `ComparisonTupleEliminationPass` | always |
| [A26](#a26-optimizegroupbyfunctionkeyspass) | `OptimizeGroupByFunctionKeysPass` | `optimize_group_by_function_keys` (default `1`) |
| [A27](#a27-optimizegroupbyinjectivefunctionspass) | `OptimizeGroupByInjectiveFunctionsPass` | `optimize_injective_functions_in_group_by` (default `1`) |
| [A28](#a28-multiiftoifpass) | `MultiIfToIfPass` | `optimize_multiif_to_if` (default `1`) |
| [A29](#a29-ifconstantconditionpass) | `IfConstantConditionPass` | always |
| [A30](#a30-ifchaintomultiifpass) | `IfChainToMultiIfPass` | `optimize_if_chain_to_multiif` (default `0`) |
| [A31](#a31-rewriteaggregatefunctionwithifpass) | `RewriteAggregateFunctionWithIfPass` | `optimize_rewrite_aggregate_function_with_if` (default `1`) |
| [A32](#a32-sumiftocountifpass) | `SumIfToCountIfPass` | `optimize_rewrite_sum_if_to_count_if` (default `1`; analyzer only, enabled in 24.4) |
| [A33](#a33-optimizeredundantfunctionsinorderbypass) | `OptimizeRedundantFunctionsInOrderByPass` | `optimize_redundant_functions_in_order_by` (default `1`) |
| [A34](#a34-orderbytupleeliminationpass) | `OrderByTupleEliminationPass` | always (no setting) |
| [A35](#a35-optimizelimitbyfunctionkeyspass) | `OptimizeLimitByFunctionKeysPass` | `optimize_limit_by_function_keys` (default `1`) |
| [A36](#a36-optimizelimitbyinjectivefunctionspass) | `OptimizeLimitByInjectiveFunctionsPass` | `optimize_injective_functions_in_limit_by` (default `1`) |
| [A37](#a37-orderbylimitbyduplicateeliminationpass) | `OrderByLimitByDuplicateEliminationPass` | always (no setting) |
| [A38](#a38-truncateorderbyaftergroupbykeyspass) | `TruncateOrderByAfterGroupByKeysPass` | `optimize_truncate_order_by_after_group_by_keys` (default `1`) |
| [A39](#a39-fusefunctionspass) | `FuseFunctionsPass` | `optimize_syntax_fuse_functions` (default `1`) |
| [A40](#a40-convertorlikechainpass) | `ConvertOrLikeChainPass` | `optimize_or_like_chain` (default `1`). |
| [A41](#a41-likeperfectaffixrewritepass) | `LikePerfectAffixRewritePass` | `optimize_rewrite_like_perfect_affix` (default `1`) |
| [A42](#a42-logicalexpressionoptimizerpass) | `LogicalExpressionOptimizerPass` | each sub-rewrite has its own setting (see below); the pass itself always runs |
| [A43](#a43-rewriteaggregatefunctionornullpass) | `RewriteAggregateFunctionOrNullPass` | `optimize_rewrite_aggregate_function_or_null` (default `1`) |
| [A44](#a44-crosstoinnerjoinpass) | `CrossToInnerJoinPass` | `cross_to_inner_join_rewrite` (default `1`; `0` = off, `2` = force for comma joins) |
| [A45](#a45-shardnumcolumntofunctionpass) | `ShardNumColumnToFunctionPass` | always (no setting) |
| [A46](#a46-injectrandomorderifnoorderbypass) | `InjectRandomOrderIfNoOrderByPass` | `inject_random_order_for_select_without_order_by` (default `0`) |
| [A47](#a47-disableparallelreplicaspass) | `DisableParallelReplicasPass` | runs only when `Context::canUseParallelReplicasOnInitiator` is true, which in practice requires `allow_experimental_parallel_reading_from_replicas` (alias … |

### 2.2 Pass details

#### A1. `QueryAnalysisPass`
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

#### A2. `GroupingFunctionsResolvePass`
- **Source:** `src/Analyzer/Passes/GroupingFunctionsResolvePass.cpp`
- **Enabled by:** always.
- **Rewrite:** Replaces `grouping(...)` with an internal function that matches the `GROUP BY` modifier: `__groupingOrdinary`, `__groupingForRollup`, `__groupingForCube` or `__groupingForGroupingSets`. The `ROLLUP`/`CUBE`/`GROUPING SETS` variants take the `__grouping_set` column as their first argument, and the key indexes are passed as constant arguments. A `GROUPING SETS` with a single grouping set is flattened into a plain `GROUP BY`. It is not flattened under `group_by_use_nulls`, or for `GROUPING SETS (())` when there are no aggregate functions.
- **Example:** `SELECT grouping(id), grouping(value) FROM t GROUP BY GROUPING SETS ((id), (value))` → `SELECT __groupingForGroupingSets(__grouping_set, id), __groupingForGroupingSets(__grouping_set, value) FROM t GROUP BY GROUPING SETS ((id), (value))`
- **Conditions:** The arguments of `grouping` must be `GROUP BY` keys, otherwise a `BAD_ARGUMENTS` exception is thrown. `force_grouping_standard_compatibility` (default `1`) selects the SQL-standard bit semantics (bit set = key not grouped).
- **Notes:** This is required for correctness rather than being an optional optimization. It runs as one of the four resolve passes, so it also runs on shards.

#### A3. `AutoFinalOnQueryPass`
- **Source:** `src/Analyzer/Passes/AutoFinalOnQueryPass.cpp`
- **Enabled by:** `final` (default `0`)
- **Rewrite:** Adds the `FINAL` modifier to every table and table-function expression in each query's join tree whose storage supports it.
- **Example:** `SELECT id, value FROM t SETTINGS final = 1` → `SELECT id, value FROM t FINAL`
- **Conditions:** Only for storages where `supportsFinal` is true and that are not remote (`!isRemote`), so `Distributed` is skipped and the shards apply it themselves. Existing table-expression modifiers (`SAMPLE`) are kept.
- **Notes:** It recurses into all subqueries. It is a resolve pass, so it also runs on secondary queries.

#### A4. `RemoveUnusedProjectionColumnsPass`
- **Source:** `src/Analyzer/Passes/RemoveUnusedProjectionColumnsPass.cpp`
- **Enabled by:** always.
- **Rewrite:** Removes projection columns of `FROM` subqueries and unions that the outer query never references, through `QueryNode::removeUnusedProjectionColumns` and `UnionNode::removeUnusedProjectionColumns`. It proceeds top-down, level by level.
- **Example:** `SELECT a FROM (SELECT a, b FROM t)` → `SELECT a FROM (SELECT a FROM t)`
- **Conditions:** Subqueries with `DISTINCT` are left alone, including those reached through a `UNION ALL`. Only `UNION ALL` can lose columns: other union modes and recursive CTEs keep all of them. A column is always kept if it is an aggregate in a query without `GROUP BY` (which would change the row count) or if it contains `arrayJoin`. At least one column is kept. Columns referenced as correlated columns of nested subqueries count as used.
- **Notes:** The comment in `addQueryTreePasses` says it must also run for secondary queries, so that only the needed columns are read from views on the shards. That is why it is the fourth and last resolve pass.

#### A5. `PruneArrayJoinColumnsPass`
- **Source:** `src/Analyzer/Passes/PruneArrayJoinColumnsPass.cpp`
- **Enabled by:** always, unless `enable_unaligned_array_join` (default `0`) is set. In that case the pass does nothing, because removing a padded array can change the row count.
- **Rewrite:** (1) Drops `ARRAY JOIN` expressions that are not referenced anywhere in the tree. (2) Removes unreferenced subcolumn arguments from the `nested(...)` function that the analyzer builds for a `Nested` column. (3) Splits a named `Array(Tuple(...))` table column into `nested(['a', ...], tupleElement(arr, 'a'), ...)` and prunes it the same way. Numeric `tupleElement` indexes are remapped, and the types of references are updated.
- **Example:** `SELECT n.a FROM t ARRAY JOIN n` with `ARRAY JOIN nested(['a','b','c'], n.a, n.b, n.c) AS n` → `ARRAY JOIN nested(['a'], n.a) AS n`. Also `SELECT b FROM t ARRAY JOIN a, b` → `... ARRAY JOIN b`.
- **Conditions:** At least one expression and one subcolumn are always kept, so rows are still multiplied. An expression containing `arrayJoin` counts as fully used. A direct reference to the `ARRAY JOIN` column (not through `tupleElement`/`getSubcolumn`) marks it as fully used. `ALIAS` columns are not split, because of grants. A `nested` over several dimensions (an array of tuples) is not pruned.
- **Notes:** It collects `ARRAY JOIN` nodes and references from the whole tree, including subqueries, CTEs and `UNION` branches. The split in (3) lets `FunctionToSubcolumnsPass` (pass 9) read `arr.a` instead of `arr`.

#### A6. `DictGetTupleElementPass`
- **Source:** `src/Analyzer/Passes/DictGetTupleElementPass.cpp`
- **Enabled by:** `optimize_dictget_tuple_element` (default `1`)
- **Rewrite:** `tupleElement(dictGet(dict, ('a','b',...), key), i)` → `dictGet(dict, '<i-th attribute>', key)`. `dictGetOrDefault` is handled too, by also selecting the i-th element of the default tuple. `.name` access, which is `tupleElement(..., 'name')`, is handled as well.
- **Example:** `SELECT tupleElement(dictGet('dict', ('a', 'b', 'c'), key), 2)` → `SELECT dictGet('dict', 'b', key)`
- **Conditions:** There must be at least two attribute names and a constant index or name that is in range. For `dictGetOrDefault`, the default must be a tuple of constants whose element types exactly match the attribute types, otherwise exceptions from the cast or side effects could be lost. The rewrite is skipped if the result type changes (`LowCardinality` key) and when the node is a `GROUP BY` key read after aggregation (`readsGroupByKey`).
- **Notes:** The `dictGet` node is cloned rather than changed in place, because it may be shared by several parents (for example `ORDER BY ALL`).

#### A7. `ConvertEmptyStringComparisonToFunctionPass`
- **Source:** `src/Analyzer/Passes/ConvertEmptyStringComparisonToFunctionPass.cpp`
- **Enabled by:** `optimize_empty_string_comparisons` (default `1`)
- **Rewrite:** `x = ''` and `'' = x` → `empty(x)`. `x != ''` and `'' != x` → `notEmpty(x)`.
- **Example:** `SELECT * FROM t WHERE s = ''` → `SELECT * FROM t WHERE empty(s)`
- **Conditions:** The literal must be an empty `String`/`FixedString` constant. `x` must be `String`, `FixedString`, `Nullable(String)`, `LowCardinality(String)` or `LowCardinality(Nullable(String))`. `Nullable(FixedString)` is excluded, because `empty` on it is neither read from a subcolumn nor analyzed by the primary key.
- **Notes:** It runs before `FunctionToSubcolumnsPass`, which can then turn `empty(s)` into `s.size = 0`.

#### A8. `AggregateFunctionIfConstantConditionPass`
- **Source:** `src/Analyzer/Passes/IfConstantConditionPass.cpp` (declared in `IfConstantConditionPass.h`)
- **Enabled by:** always.
- **Rewrite:** Removes the outermost `-If` combinator, and its condition argument, from an aggregate function whose condition is a constant `true`. The later passes then see the plain function.
- **Example:** `SELECT uniqExactIf(s, 1) FROM t` → `SELECT uniqExact(s) FROM t`
- **Conditions:** The condition must be a constant that `tryGetConstantCondition` evaluates to `true`. The rewrite is skipped when the plain name would itself be renamed by `rewriteAggregateFunctionNameIfNeeded` (for example `countDistinctIf`), when a user-defined SQL or executable function has the plain name, and when the plain function's result type differs from the `-If` version (which happens for some `Nullable` arguments).
- **Notes:** The comment in `addQueryTreePasses` says it must run "before the passes that match the aggregate functions by name" (for example `UniqToCountPass`, `NormalizeCountVariantsPass`, `AggregateFunctionOfGroupByKeysPass`).

#### A9. `FunctionToSubcolumnsPass`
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

#### A10. `ConvertLogicalExpressionToCNFPass`
- **Source:** `src/Analyzer/Passes/ConvertQueryToCNFPass.cpp` (with `CNF.cpp`)
- **Enabled by:** `convert_query_to_cnf` (default `0`). Sub-features: `optimize_using_constraints` (default `0`), `optimize_append_index` (default `0`), `optimize_substitute_columns` (default `0`).
- **Rewrite:** Converts `WHERE`, `PREWHERE` and `HAVING` to conjunctive normal form, pushing `NOT` inward and distributing `OR` over `AND`. With `optimize_using_constraints`, it removes `OR` groups that are always true and atoms that are always false according to the table's `CONSTRAINT ... ASSUME` definitions and their comparison graph, and replaces terms that the constraints prove equal to a constant. With `optimize_append_index`, it adds `indexHint(...)` conditions on primary-key expressions derived from the constraints. With `optimize_substitute_columns`, it replaces columns in the projection and filters with equivalent, cheaper expressions from the constraints, chosen by a cost search over column sizes (primary-key columns are preferred).
- **Example:** `SELECT * FROM t WHERE (a AND b) OR c` → `SELECT * FROM t WHERE (a OR c) AND (b OR c)`
- **Conditions:** Conversion is abandoned if the atom count grows beyond `max(200, atoms * DEFAULT_MAX_GROWTH_MULTIPLIER)`. Filters that contain a correlated subquery are skipped, and so are results that collapse into a standalone correlated subquery. Subqueries are treated as opaque.
- **Notes:** None.

#### A11. `RegexpFunctionRewritePass`
- **Source:** `src/Analyzer/Passes/RegexpFunctionRewritePass.cpp`
- **Enabled by:** `optimize_rewrite_regexp_functions` (default `1`)
- **Rewrite:** (1) `replaceRegexpAll`/`REGEXP_REPLACE` → `replaceRegexpOne` when the pattern can match only once: it starts with an anchoring `^`, or ends with an anchoring `$` and cannot match the empty string at the end. (2) `extract(s, 'pat.*$')` → `extract(s, 'pat')`, stripping every trailing unescaped `.*$` when the pattern has a capture group.
- **Example:** `SELECT replaceRegexpAll(s, '^foo', 'bar')` → `SELECT replaceRegexpOne(s, '^foo', 'bar')`
- **Conditions:** The function must be an ordinary call returning `String` or `Nullable(String)`, and the pattern must be a non-empty constant `String`. (1) is skipped for patterns with alternatives (`|`), an inline `m` flag, a quantified or `\Q`-quoted anchor, or a nullable tail before `$`. (2) is skipped for patterns containing NUL, an inline `(?-s)`, or a trailing `\Q` section without `\E`. A leading `^.*` is deliberately kept, because it changes which match is captured.
- **Notes:** The header comment is out of date. It describes a `replaceRegexpOne` → `extract` rewrite and the removal of a `^.*` prefix, and the code does neither.

#### A12. `RewriteSumFunctionWithSumAndCountPass`
- **Source:** `src/Analyzer/Passes/RewriteSumFunctionWithSumAndCountPass.cpp`
- **Enabled by:** `optimize_arithmetic_operations_in_aggregate_functions` (default `1`)
- **Rewrite:** `sum(col ± c)` → `sum(col) ± c * count(col)`, and `sum(c ± col)` → `c * count(col) ± sum(col)`. A final `CAST` restores the original result type if it differs.
- **Example:** `SELECT sum(x + 1) FROM t` → `SELECT sum(x) + (1 * count(x)) FROM t`
- **Conditions:** The argument must be exactly `plus`/`minus` of a column and a numeric literal. The column type must be a number, possibly `Nullable`. `Decimal` columns and `Decimal` literals are excluded because of per-row overflow checks. Floats must add like `sum` (`BFloat16` arithmetic is rejected). If needed, the column or the literal is cast to the type of `sum`, to keep wrap-around and overflow behaviour.
- **Notes:** It is one of the arithmetic-in-aggregates optimizations controlled by the same setting as `AggregateFunctionsArithmeticOperationsPass` (pass 20).

#### A13. `UniqToCountPass`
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

#### A14. `RewriteArrayExistsToHasPass`
- **Source:** `src/Analyzer/Passes/ArrayExistsToHasPass.cpp`
- **Enabled by:** `optimize_rewrite_array_exists_to_has` (default `1`)
- **Rewrite:** `arrayExists(x -> x = c, arr)` and `arrayExists(x -> c = x, arr)` → `has(arr, c)`.
- **Example:** `SELECT arrayExists(x -> x = 1, arr) FROM t` → `SELECT has(arr, 1) FROM t`
- **Conditions:** The lambda must have one argument and a body that is exactly `equals` of the lambda argument and a constant. The constant must not be `NULL` and must not contain a `NULL` tuple element. The element type and the constant type (with `Nullable`/`LowCardinality` removed) must compare the same way under `equals` and `has`: identical types, or native numbers (or an `Enum` element with a native-number needle) at the top level. `Dynamic`/`Variant` types and string-family mismatches (padding) are excluded. A least supertype must exist.
- **Notes:** The result can then be rewritten by `RewriteHasToInPass` (pass 16) if the array is constant.

#### A15. `RewriteArrayFilterLengthToArrayCountPass`
- **Source:** `src/Analyzer/Passes/RewriteArrayFilterLengthToArrayCountPass.cpp`
- **Enabled by:** `optimize_rewrite_array_filter_length_to_array_count` (default `1`)
- **Rewrite:** `length(arrayFilter(f, arr, ...))` → `arrayCount(f, arr, ...)`, which avoids building the filtered array.
- **Example:** `SELECT length(arrayFilter(x -> x > 1, arr)) FROM t` → `SELECT arrayCount(x -> x > 1, arr) FROM t`
- **Conditions:** `arrayFilter` must have at least a lambda and one array. The result type must stay `UInt64`. The rewrite is skipped when the node is a `GROUP BY` key read after aggregation.
- **Notes:** A new node is built, because the `arrayFilter` node may be shared. It gets the original `length(...)` text as its alias, so consumers that match columns by name still find it.

#### A16. `RewriteHasToInPass`
- **Source:** `src/Analyzer/Passes/HasToInPass.cpp`
- **Enabled by:** `optimize_rewrite_has_to_in` (default `1`)
- **Rewrite:** `has(const_array, x)` → `in(x, const_array)` and `notHas(const_array, x)` → `notIn(x, const_array)`. A `Nullable` needle gets `nullIn`/`notNullIn`. With `transform_null_in`, the `null*` names are used, or the rewrite is skipped when the needle can contain NULL. A `LowCardinality` needle is cast to its dictionary type.
- **Example:** `SELECT * FROM t WHERE has([1, 2, 3], x)` → `SELECT * FROM t WHERE x IN [1, 2, 3]`
- **Conditions:** The first argument must be a non-empty constant array with no `NULL` elements, and the element type must not be `Nullable`, `Map`, `Array`, `Tuple`, `Object`, `Dynamic` or `Nothing`. The needle (with wrappers removed) must not be `Map`, `Array`, `Tuple`, `Object`, `Dynamic`, `Variant` or `Nothing`. Floats (including `BFloat16`, because of the ±0 difference) and `Bool` are excluded. The element and needle types must be identical, or both native integers.
- **Notes:** It runs after `RewriteArrayExistsToHasPass`, so `arrayExists(x -> x = a, [consts])` can end up as `IN`. The node keeps the `UInt8` result type of `has`.

#### A17. `NormalizeCountVariantsPass`
- **Source:** `src/Analyzer/Passes/NormalizeCountVariantsPass.cpp`
- **Enabled by:** `optimize_normalize_count_variants` (default `1`)
- **Rewrite:** `count(<non-NULL literal>)` → `count()` and `sum(1)` → `count()`.
- **Example:** `SELECT count(1), sum(1) FROM t` → `SELECT count(), count() FROM t`
- **Conditions:** It must be an aggregate call with one constant argument, and the result type must be exactly `UInt64` (so `sum` returning `Nullable` is excluded). For `sum`, the literal must be the `UInt64` value `1`.
- **Notes:** None.

#### A18. `DistanceTransposedPartialReadsPass`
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

#### A19. `AggregateFunctionOfGroupByKeysPass`
- **Source:** `src/Analyzer/Passes/AggregateFunctionOfGroupByKeysPass.cpp`
- **Enabled by:** `optimize_aggregators_of_group_by_keys` (default `1`)
- **Rewrite:** Replaces an aggregate of an expression that depends only on `GROUP BY` keys with the expression itself. This applies to `min`, `max`, `any`, `anyLast`, `anyHeavy`, `any_respect_nulls`, `anyLast_respect_nulls`, `quantileExact`, `quantileExactLow`, `quantileExactHigh`, `groupBitAnd` and `groupBitOr`. In output positions a `CAST` back to the original type is added if needed, for example a `LowCardinality` difference. In filters, the bare key is kept and the parent functions are re-resolved.
- **Example:** `SELECT max(a), any(a + 1) FROM t GROUP BY a` → `SELECT a, a + 1 FROM t GROUP BY a`
- **Conditions:** The argument must be built only from `GROUP BY` keys, constants and functions that are deterministic in the scope of the query. Keys whose equal values can differ (for example `0.` and `-0.`) are excluded. The aggregate's result type must equal the argument type, ignoring `LowCardinality`. The pass is turned off for a query with `WITH TOTALS`/`ROLLUP`/`CUBE`, `ORDER BY ... WITH FILL`, `GROUPING SETS` together with `group_by_use_nulls`, or `empty_result_for_aggregation_by_constant_keys_on_empty_set = 0` (default `1`). With `GROUPING SETS`, only keys present in every set are used. `ARRAY JOIN` subtrees are not visited.
- **Notes:** The comment in `addQueryTreePasses` says it should run before `AggregateFunctionsArithmeticOperationsPass`. It visits the tree twice: first it collects the output-position nodes, so that nodes shared with filters through aliases are rewritten correctly, and then it rewrites.

#### A20. `AggregateFunctionsArithmeticOperationsPass`
- **Source:** `src/Analyzer/Passes/AggregateFunctionsArithmeticOperationsPass.cpp`
- **Enabled by:** `optimize_arithmetic_operations_in_aggregate_functions` (default `1`)
- **Rewrite:** Moves an arithmetic operation with one constant operand out of a single-argument aggregate: `sum` accepts `multiply`, `divide` and `divideExact`; `min`, `max` and `avg` also accept `plus` and `minus`. `min` and `max` are swapped when the operation reverses the order: a negative factor or divisor, or `const - x`.
- **Example:** `SELECT sum(a * 2), max(-1 * a), min(10 - a) FROM t` → `SELECT sum(a) * 2, -1 * min(a), 10 - max(a) FROM t`
- **Conditions:** The aggregate name is matched case-insensitively. Exactly one of the two operands is a constant. Both operands must be integer or float. The one exception is `min` and `max`, which also accept a `Date`, `Date32`, `DateTime`, `DateTime64`, `Time`, `Time64` or `Interval` operand, but not a day-or-longer `Interval` combined with a `DateTime`, `DateTime64` or `Time64`. `Decimal`, `Array`, `Tuple` and IP operands are refused. For `multiply`, `divide` and `divideExact`, the constant must be finite and non-zero. Two forms are not rewritten: a constant on the left of `divide` or `divideExact` (`sum(1 / x)`, refused for accuracy), and `divideExact` with an integer result (it keeps the per-row truncation and overflow checks). The rewrite is applied only if the result type stays the same.
- **Notes:** Registered right after `AggregateFunctionOfGroupByKeysPass`, which, per the comment in `addQueryTreePasses`, must run before this pass.

#### A21. `UniqInjectiveFunctionsEliminationPass`
- **Source:** `src/Analyzer/Passes/UniqInjectiveFunctionsEliminationPass.cpp`
- **Enabled by:** `optimize_injective_functions_inside_uniq` (default `1`)
- **Rewrite:** Removes an injective single-argument ordinary function from each argument of `uniq`, `uniqExact`, `uniqHLL12`, `uniqCombined`, `uniqCombined64` and `uniqTheta`. It repeats while the argument is still such a function.
- **Example:** `SELECT uniq(toString(x)) FROM t` → `SELECT uniq(x) FROM t`
- **Conditions:** Injectivity is checked with the actual argument types. For example, `toString` of a date-time in a time zone with a fall-back transition is not injective. Several kinds of rewrite are refused:
  - Functions with more than one argument, such as `tuple(a, b)`.
  - Rewrites that change whether the argument can contain `NULL` (`Nullable`, `Variant`, `Dynamic`), for example `uniq(tuple(x))` with `x Nullable`.
  - Rewrites where the new argument is an aggregate function state that would make `uniq*` merge the states (`tryGetNameWithMergeOfStates`).
  - Rewrites that change the result type (`uniqCombined` with `Nullable` arguments).

#### A22. `IfTransformStringsToEnumPass`
- **Source:** `src/Analyzer/Passes/IfTransformStringsToEnumPass.cpp`
- **Enabled by:** `optimize_if_transform_strings_to_enum` (default `0`)
- **Rewrite:** Casts the constant `String` result arguments of `if` and `transform` to an `Enum8` built from the set of all their values. The values are numbered in sorted order, and `Enum16` is used for 255 or more values. The whole call is wrapped in `toString`, so the result type stays `String`.
- **Example:** `SELECT if(number > 5, 'a', 'b') FROM numbers(10)` → `SELECT toString(if(number > 5, _CAST('a', 'Enum8(\'a\' = 1, \'b\' = 2)'), _CAST('b', 'Enum8(\'a\' = 1, \'b\' = 2)'))) FROM numbers(10)`
- **Conditions:** For `if`: 3 arguments, both branches constants of type `String` (not `Nullable`, not `FixedString`). For `transform`: 4 arguments, a `String` result (possibly `Nullable`), a non-empty constant `Array(String)` as `array_to`, a constant `String` default, and at most 65536 distinct values. The `_CAST` is constant-folded (`foldConstantCast`), so that shards and parallel replicas name the folded constant the same way as the initiator.
- **Notes:** The comment in `addQueryTreePasses` says it runs before the `GROUP BY` key passes, so that the `toString` wrapper can be removed. `toString` of an `Enum` is injective, so `OptimizeGroupByInjectiveFunctionsPass` can unwrap it. The setting description says it is off by default because it "could make inconsistent change in distributed query". While it is on, it disables `optimize_if_transform_const_strings_to_lowcardinality`.

#### A23. `InverseDictionaryLookupPass`
- **Source:** `src/Analyzer/Passes/InverseDictionaryLookupPass.cpp`
- **Enabled by:** `optimize_inverse_dictionary_lookup` (default `1`, since 25.12)
- **Rewrite:** Replaces a comparison of a `dictGet*` result with a constant by a membership test on the key: `dictGet(d, 'attr', key) <op> const` becomes `key IN (SELECT <key columns> FROM dictionary(d) WHERE attr <op> const)`. The pass first tries a cheaper path for `=`: it constant-folds `dictGetKeys(d, 'attr', const)`. This gives `key = k` for one key, `key IN [k1, ...]` for several, and `0` when no key matches and the predicate is not `Nullable`. `dictGet(...) [NOT] IN (consts)` becomes `key [NOT] IN (SELECT key ... WHERE attr [NOT] IN (consts))`. The pass chooses between `IN` and `NOT IN` depending on whether the attribute `DEFAULT` (the value for a missing key) is in the list.
- **Example:** `SELECT * FROM t WHERE dictGet('d', 'name', id) = 'x'` → `SELECT * FROM t WHERE id IN (SELECT id FROM dictionary('d') WHERE name = 'x')`
- **Conditions:**
  - *Functions and operators:*
    - Allowed: `dictGet` or a typed `dictGet<Type>` with exactly 3 arguments, where the dictionary name and the attribute name are constant strings.
    - Not allowed: `dictGet*OrDefault` and `dictGetOrNull`.
    - Supported operators: `equals`, `notEquals`, `less`, `lessOrEquals`, `greater`, `greaterOrEquals`, `like`, `notLike`, `ilike`, `notILike`, `match`, and the `in` family. The other operand must be a constant.
  - *Dictionary:* The layout must be in-memory: `Flat`, `Hashed`, `HashedArray`, `SparseHashed`, `ComplexKeyHashed`, `ComplexHashedArray` or `ComplexKeySparseHashed`.
  - *Attribute:*
    - The attribute must not be `Nullable`.
    - The comparison must be false for the attribute `DEFAULT`, which is the value returned for a missing key. If the constant fold throws, the pass skips the rewrite.
    - A typed `dictGet<Type>` must not cast the attribute.
    - `Bool` attributes and comparisons in a common type are refused on the `dictGetKeys` path.
  - *Key:*
    - The key expression must have a shape that `dictGet` accepts.
    - Complex keys must not have `Nullable` key columns.
    - Keys of type `Variant`, `Dynamic`, `JSON`, floating point or `Bool` are refused.
    - A key that needs an explicit conversion is refused. The one exception is a signed integer probe of a simple key, which is wrapped into `accurateCast(..., 'UInt64')`.
    - The pass skips nodes that read a `GROUP BY` key after aggregation.
  - *`IN (SELECT ... FROM dictionary(...))` form:* This form also requires all of the following:
    - Not both `make_distributed_plan` and `enable_cascades_optimizer`.
    - Not `set_overflow_mode = 'break'` combined with set limits.
    - The `CREATE TEMPORARY TABLE` grant.
    - No row policy on the dictionary.
- **Notes:** The pass, together with `OptimizeDateOrDateTimeConverterWithPreimagePass` and `ComparisonTupleEliminationPass`, must run before `OptimizeGroupByFunctionKeysPass` and `OptimizeGroupByInjectiveFunctionsPass`. These passes can make a predicate depend on base columns instead of on the `GROUP BY` expression, and the `GROUP BY` passes remove keys based on the current tree (comment in `addQueryTreePasses`). The rewrite applies anywhere in the query, not only in `WHERE`.

#### A24. `OptimizeDateOrDateTimeConverterWithPreimagePass`
- **Source:** `src/Analyzer/Passes/OptimizeDateOrDateTimeConverterWithPreimagePass.cpp`
- **Enabled by:** `optimize_time_filter_with_preimage` (default `1`)
- **Rewrite:** Replaces a comparison of a date converter of a column with a constant by a range comparison on the raw column, computed from the preimage of the constant. `=` becomes `c >= start AND c < end`, and `!=` becomes `c < start OR c >= end`. `<`, `<=`, `>` and `>=` become a single bound. The bounds are emitted as string literals. When the constant is on the left side, the operator is mirrored.
- **Example:** `SELECT * FROM t WHERE toYear(d) = 2023` → `SELECT * FROM t WHERE d >= '2023-01-01' AND d < '2024-01-01'`
- **Conditions:**
  - The converter has a single argument, so there is no explicit time zone argument.
  - The argument is a plain column of type `Date`, `Date32`, `DateTime` or `DateTime64`, other than `__grouping_set`.
  - The converter has a preimage: `toYear`, `toISOYear`, `toYYYYMM`, `toYYYYMMDD`, `toStartOfDay`, `toMonday`, `toStartOfMonth`, `toLastDayOfMonth`, `toStartOfQuarter`, `toStartOfYear`, `toStartOfISOYear`, or `toDate`.
  - The constant's type is represented by an unsigned integer, and `canCalculatePreimageForConstant` holds. That check refuses `Nullable` and `LowCardinality` types, and date types other than the converter's result type.
  - The node does not read a `GROUP BY` key after aggregation.
  - The visitor does not descend into the arguments of comparison functions.
- **Notes:** The pass must run before the `GROUP BY` key passes (see pass 23). The comment in `addQueryTreePasses` gives an example: `SELECT toYear(d), toYear(d) = 2024, count() ... GROUP BY ALL`.

#### A25. `ComparisonTupleEliminationPass`
- **Source:** `src/Analyzer/Passes/ComparisonTupleEliminationPass.cpp`
- **Enabled by:** always
- **Rewrite:** Expands `equals` and `notEquals` between two tuples into element-wise `equals` joined by `and`, with an outer `not` for `notEquals`. One side must be a `tuple(...)` call, and the other side another `tuple(...)` call or a constant `Tuple`. A one-element tuple becomes a direct comparison of its elements, with the original operator. The pass then applies again to the result, in case the elements are tuples too.
- **Example:** `SELECT id FROM t WHERE (id, value) = (1, 'Value')` → `SELECT id FROM t WHERE id = 1 AND value = 'Value'`
- **Conditions:**
  - Both sides must have the same number of elements.
  - The pass does not apply in the `JOIN ON` expression, where joins treat `NULL` only at the top level, or in table function arguments.
  - It skips nodes that read a `GROUP BY` key after aggregation.
  - It skips comparisons with result type `Nullable(Nothing)`.
  - A generated element comparison must not constant-fold while it references a column. The generated `and` must not fold either. This keeps remote servers naming constants the same way.
  - The result type must be unchanged, or differ only by the `Nullable` wrapper added by `group_by_use_nulls`.
- **Notes:** The pass must run before the `GROUP BY` key passes (see pass 23).

#### A26. `OptimizeGroupByFunctionKeysPass`
- **Source:** `src/Analyzer/Passes/OptimizeGroupByFunctionKeysPass.cpp`
- **Enabled by:** `optimize_group_by_function_keys` (default `1`)
- **Rewrite:** Removes from `GROUP BY` every key that is a deterministic function computed only from other keys. Before that, the pass looks at keys that are columns of a subquery in `FROM` and are calculated there from other keys or are constants. It replaces each such column by its expression everywhere in the outer query, so that the key becomes removable.
- **Example:** `SELECT x, f(x), count() FROM t GROUP BY x, f(x)` → `... GROUP BY x`; `SELECT x, y, count() FROM (SELECT x, x + 1 AS y FROM t) GROUP BY x, y` → `SELECT x, x + 1 AS y, count() FROM (...) GROUP BY x`
- **Conditions:**
  - *Whole query:* `group_by_use_nulls = 0`, and no `WITH ROLLUP`, `WITH CUBE`, `GROUPING SETS` or `WITH TOTALS`.
  - *Removed key:* The function must be deterministic in the scope of the query and not stateful. Every column it reads must be a key, and it must use at least one key. It must not reach a key through a non-deterministic function. Keys whose equal values can differ in a function (floating point, `Dynamic`, `Variant`, `JSON`) do not count as keys.
  - *Subquery substitution:* All of the following must hold:
    - The subquery has no totals, subtotals or grouping sets.
    - Neither the subquery nor the outer query has `WITH FILL` or `INTERPOLATE`.
    - The subquery has no `SETTINGS`.
    - The subquery reads no remote table, and no table function without storage.
    - Parallel replicas are off.
    - The expression is purely deterministic: no server constants such as `shardNum` or `hostName`, and no `arrayJoin`.
    - The outer query has no correlated subquery outside `FROM`.
    - Keys in an `ORDER BY` prefix of a query with `LIMIT` are kept, for the top-K aggregation optimization.
- **Notes:** Runs after passes 23–25 (see pass 23). Constant keys are not removed here: the planner removes them (`PlannerExpressionAnalysis.cpp`).

#### A27. `OptimizeGroupByInjectiveFunctionsPass`
- **Source:** `src/Analyzer/Passes/OptimizeGroupByInjectiveFunctionsPass.cpp`
- **Enabled by:** `optimize_injective_functions_in_group_by` (default `1`)
- **Rewrite:** Replaces each injective ordinary function in the `GROUP BY` keys by its non-constant arguments, recursively. This includes multi-argument injective functions, so `tuple(a, b)` becomes `a, b`.
- **Example:** `SELECT toString(x), count() FROM t GROUP BY toString(x)` → `... GROUP BY x`
- **Conditions:**
  - `group_by_use_nulls = 0`, and no `WITH ROLLUP`, `WITH CUBE`, `GROUPING SETS` or `WITH TOTALS`.
  - Injectivity is checked with the actual argument types.
  - Unless `allow_suspicious_types_in_group_by` is set, a function is not unwrapped if that would make a key of a `Dynamic` or `Variant` argument.
  - The key list is not changed if the rewrite would leave it empty, which happens when all arguments are constants.
- **Notes:** Runs after `IfTransformStringsToEnumPass` (it removes its `toString`) and after passes 23–25.

#### A28. `MultiIfToIfPass`
- **Source:** `src/Analyzer/Passes/MultiIfToIfPass.cpp`
- **Enabled by:** `optimize_multiif_to_if` (default `1`)
- **Rewrite:** Replaces `multiIf` with a single condition (3 arguments) by `if`.
- **Example:** `SELECT multiIf(x > 0, 1, 0) FROM t` → `SELECT if(x > 0, 1, 0) FROM t`
- **Conditions:** The result type of the `if` must equal the result type of the `multiIf`. For example, `if(NULL, a, b)` returns the type of `a`, while `multiIf` returns the supertype. The `if` is built to match `FunctionIf::create`, including `optimize_if_transform_const_strings_to_lowcardinality`, so that the type check does not refuse it without reason.
- **Notes:** `addQueryTreePasses` says the order of passes 28–32 "is important as we want to keep collapsing in order". The `if` produced here can be folded by `IfConstantConditionPass` next.

#### A29. `IfConstantConditionPass`
- **Source:** `src/Analyzer/Passes/IfConstantConditionPass.cpp`
- **Enabled by:** always
- **Rewrite:** Replaces an `if`, or a 3-argument `multiIf`, whose condition is a constant (`Int64`, `UInt64` or `Bool` value) by the selected branch.
- **Example:** `SELECT if(1, x, y) FROM t` → `SELECT x FROM t`
- **Conditions:**
  - A `NULL` condition is not handled.
  - The pass does not drop a branch that contains an aggregate function or `arrayJoin`, unless that branch is a subquery.
  - The branch must have the same type as the result, as checked by `isSameType`, which tells `Bool` from `UInt8`. The one exception is the `Nullable` copy of a `GROUP BY` key under `group_by_use_nulls`: a column or ordinary function branch is converted to `Nullable`.
  - For `WITH ROLLUP`, `WITH CUBE` or `GROUPING SETS`, the pass skips the whole query if folding would make two keys equal that are in different grouping sets.
  - Nodes are processed on leave, so a chain collapses in one visit.
- **Notes:** The same file defines `AggregateFunctionIfConstantConditionPass`, which runs much earlier (`xIf(..., 1)` → `x(...)`).

#### A30. `IfChainToMultiIfPass`
- **Source:** `src/Analyzer/Passes/IfChainToMultiIfPass.cpp`
- **Enabled by:** `optimize_if_chain_to_multiif` (default `0`)
- **Rewrite:** Merges a chain of `if` nested in the else branches into one `multiIf`.
- **Example:** `SELECT if(c1, a, if(c2, b, c)) FROM t` → `SELECT multiIf(c1, a, c2, b, c) FROM t`
- **Conditions:**
  - The rewrite applies only if the result has more than 3 arguments.
  - A nested `if` is not merged if it is a `GROUP BY` key read from the aggregation result, or a `Nullable` copy of a key under `group_by_use_nulls`. The outer node keeps such a conversion to `Nullable`.
  - The `multiIf` is built without `optimize_if_transform_const_strings_to_lowcardinality`, so that its type matches the `if` chain.
  - The rewrite is skipped if the result type changes.
- **Notes:** The setting description says: "Currently it's not beneficial for numeric types."

#### A31. `RewriteAggregateFunctionWithIfPass`
- **Source:** `src/Analyzer/Passes/RewriteAggregateFunctionWithIfPass.cpp`
- **Enabled by:** `optimize_rewrite_aggregate_function_with_if` (default `1`)
- **Rewrite:** Moves the condition of an `if` argument into the `-If` combinator. `f(if(c, x, NULL))` → `fIf(x, c)` and `f(if(c, NULL, x))` → `fIf(x, not(c))`. For `sum`, a `0` branch also works when the `if` result is not `Nullable`: `sum(if(c, x, 0))` → `sumIf(x, c)`. If needed, `x` is cast to the `if` result type (constants are converted to `Nullable` directly), so the output type is kept.
- **Example:** `SELECT avg(if(c, x, NULL)), sum(if(c, 0, x)) FROM t` → `SELECT avgIf(CAST(x, 'Nullable(...)'), c), sumIf(x, not(c)) FROM t`
- **Conditions:**
  - *Aggregate:* One argument, and its name must not already end in `if`. The `*_respect_nulls` family is refused, including behind combinators.
  - *`if` result type:* The rewrite is skipped if the type can contain `NULL` without being `Nullable`, as with `Variant` and `Dynamic`.
  - *Negated form:* The condition must not be `Nullable`.
  - *Short-circuit evaluation:* With `short_circuit_function_evaluation` other than `disable` (default `enable`), the pass skips the rewrite if the lifted branch contains a function that would be evaluated lazily. Under `force_enable`, any function counts. The `-If` form evaluates the branch on every row.
  - *Result type:* The result type must be equal. `AggregateFunction` states that are compatible but not strictly equal are wrapped in `_CAST`.
- **Notes:** Runs before `SumIfToCountIfPass`: `sum(if(c, 1, 0))` becomes `sumIf(1, c)` here, and then `countIf(c)`.

#### A32. `SumIfToCountIfPass`
- **Source:** `src/Analyzer/Passes/SumIfToCountIfPass.cpp`
- **Enabled by:** `optimize_rewrite_sum_if_to_count_if` (default `1`; analyzer only, enabled in 24.4)
- **Rewrite:** Rewrites `sumIf(N, c)` → `countIf(c)`, or `N * countIf(c)` when `N` is not 1. Also rewrites `sum(if(c, N, 0))` → `countIf(c)` / `N * countIf(c)`, and `sum(if(c, 0, N))` → `countIf(not(c))` / `N * countIf(not(c))`.
- **Example:** `SELECT sum(if(x > 1, 1, 0)), sumIf(3, y) FROM t` → `SELECT countIf(x > 1), 3 * countIf(y) FROM t`
- **Conditions:** The aggregate result type must be exactly `UInt64` (not `Nullable`). The name is `sum` in any case; for `sumIf`, any case is accepted except that the `If` suffix must be written exactly so. The constants must be native integers. The `sumIf` form is skipped under `aggregate_functions_null_for_empty`. The `sum(if(c, 0, N))` form requires a non-`Nullable` condition, because `not(NULL)` is `NULL`.
- **Notes:** The result node is a new node, because the visited node can be shared within the tree.

#### A33. `OptimizeRedundantFunctionsInOrderByPass`
- **Source:** `src/Analyzer/Passes/OptimizeRedundantFunctionsInOrderByPass.cpp`
- **Enabled by:** `optimize_redundant_functions_in_order_by` (default `1`)
- **Rewrite:** Removes an `ORDER BY` element that is a function of plain-column elements appearing earlier in the same `ORDER BY`.
- **Example:** `SELECT * FROM t ORDER BY x, y, toString(x), x * y` → `SELECT * FROM t ORDER BY x, y`
- **Conditions:**
  - Every function in the element must be deterministic in the scope of the query and not stateful.
  - The leaves of the element must all be such earlier column keys. Constants are not handled yet (a `TODO`), so `ORDER BY x, x + 1` is not rewritten.
  - An earlier key does not count if it has a collation, or a type whose comparison can merge distinct values (floating point `-0.0`/`0.0` and `NaN`, `Dynamic`, `Variant`, `Object`).
  - Queries with `WITH FILL` on any element are skipped.
  - Under `WITH ROLLUP`, `WITH CUBE` or `GROUPING SETS`, redundant functions are kept and only their aliases are removed.
  - The pass removes only functions that follow their arguments: `ORDER BY f(x), x` is not optimized.

#### A34. `OrderByTupleEliminationPass`
- **Source:** `src/Analyzer/Passes/OrderByTupleEliminationPass.cpp`
- **Enabled by:** always (no setting)
- **Rewrite:** Splits an `ORDER BY` element that is a `tuple` call into one sort element per tuple element. Each new element gets the direction, `NULLS` direction and collator of the original.
- **Example:** `SELECT * FROM t ORDER BY (a, b) DESC` → `SELECT * FROM t ORDER BY a DESC, b DESC`
- **Conditions:** The element is skipped if it has `WITH FILL`, or if the tuple is itself a `GROUP BY` key read after aggregation (its arguments no longer exist there; the `group_by_use_nulls` `Nullable` copy of a key counts too). It is also skipped if it has `COLLATE` and some tuple element's column type does not support collation.
- **Notes:** Runs right before `OrderByLimitByDuplicateEliminationPass` (37), so duplicates that the split creates (`ORDER BY (a, b), a`) are removed there.

#### A35. `OptimizeLimitByFunctionKeysPass`
- **Source:** `src/Analyzer/Passes/OptimizeLimitByFunctionKeysPass.cpp`
- **Enabled by:** `optimize_limit_by_function_keys` (default `1`)
- **Rewrite:** Removes every `LIMIT BY` key that is a deterministic function of the other `LIMIT BY` keys. Such a key does not change the grouping.
- **Example:** `SELECT * FROM t LIMIT 2 BY x, x + 1` → `SELECT * FROM t LIMIT 2 BY x`
- **Conditions:** It shares the helper `removeKeysThatAreFunctionsOfOtherKeys` (`OptimizeKeyExpressionsUtils.cpp`) with `GROUP BY`. The key must be an ordinary function with at least one argument, and every column it reads must be one of the other keys. Every function on the path must be deterministic in the scope of the query and not stateful (`rand64(x)` is kept). Aggregate and window keys are never removed. A key whose type can hold floats (`0.` vs `-0.`, NaN bit patterns), `Dynamic`, `Variant` or `JSON` does not count as a determining key (`equalKeysCanDiffer`).

#### A36. `OptimizeLimitByInjectiveFunctionsPass`
- **Source:** `src/Analyzer/Passes/OptimizeLimitByInjectiveFunctionsPass.cpp`
- **Enabled by:** `optimize_injective_functions_in_limit_by` (default `1`)
- **Rewrite:** Replaces an injective function in `LIMIT BY` with its non-constant arguments, applied recursively. Constant arguments are dropped.
- **Example:** `SELECT * FROM t LIMIT 1 BY toString(x)` → `SELECT * FROM t LIMIT 1 BY x`; `LIMIT 1 BY tuple(a, b)` → `LIMIT 1 BY a, b`
- **Conditions:** Only ordinary functions where `isInjective` holds for the actual argument columns are unwrapped. Aggregate and window keys are kept. A function is not unwrapped if that would make a `Dynamic` or `Variant` argument a key. A node that is a `GROUP BY` key is kept as it is, because `LIMIT BY` runs after aggregation. Under `group_by_use_nulls` with `ROLLUP`/`CUBE`/`GROUPING SETS`, the `Nullable`-converted copy of a function key is also treated as a key. If unwrapping would leave no key at all, the original list is kept.
- **Notes:** Per the pass's own comment, the result of the `GROUP BY` counterpart (`optimize_injective_functions_in_group_by`, run earlier by `OptimizeGroupByInjectiveFunctionsPass`) is already visible here.

#### A37. `OrderByLimitByDuplicateEliminationPass`
- **Source:** `src/Analyzer/Passes/OrderByLimitByDuplicateEliminationPass.cpp`
- **Enabled by:** always (no setting)
- **Rewrite:** Removes repeated expressions from `ORDER BY` and from `LIMIT BY`, keeping the first occurrence of each. Expressions are compared by structure (local hash and equality), and the sort direction is ignored.
- **Example:** `SELECT * FROM t ORDER BY id, id DESC LIMIT 5 BY id, id` → `SELECT * FROM t ORDER BY id LIMIT 5 BY id`
- **Conditions:** `ORDER BY` elements with `WITH FILL` are always kept and never act as a "seen" key. An element with `COLLATE` is kept, but it is not recorded as seen: values that are equal under the collation can differ, so a later copy of the same expression is not redundant.

#### A38. `TruncateOrderByAfterGroupByKeysPass`
- **Source:** `src/Analyzer/Passes/TruncateOrderByAfterGroupByKeysPass.cpp`
- **Enabled by:** `optimize_truncate_order_by_after_group_by_keys` (default `1`)
- **Rewrite:** In a query with `GROUP BY` and `ORDER BY`, the pass scans the `ORDER BY` prefix. Once that prefix covers all `GROUP BY` keys, each row is unique, so the remaining `ORDER BY` elements are dropped. A key is covered by an element equal to it, or by an injective function whose arguments (recursively) cover it.
- **Example:** `SELECT a, b, sum(x) FROM t GROUP BY a, b ORDER BY a, b, sum(x)` → `... ORDER BY a, b`; `GROUP BY a ORDER BY toString(a), count()` → `ORDER BY toString(a)`
- **Conditions:** It does not apply with `WITH CUBE`, `WITH ROLLUP` or `GROUPING SETS`, or with `LIMIT ... WITH TIES`. It also does not apply if any `ORDER BY` element uses `WITH FILL` or `COLLATE`, or if the projection or `ORDER BY` contains `arrayJoin` (which multiplies rows after aggregation).
- **Notes:** The keys used are the `GROUP BY` keys as left by the earlier `GROUP BY` key passes.

#### A39. `FuseFunctionsPass`
- **Source:** `src/Analyzer/Passes/FuseFunctionsPass.cpp`
- **Enabled by:** `optimize_syntax_fuse_functions` (default `1`)
- **Rewrite:** Merges aggregate functions of one family over the same argument into one call, which is then computed once by common subexpression elimination. There are two sub-rewrites:
  1. `sum`/`count`/`avg` → `sumCount`. `sum(x)` becomes `tupleElement(sumCount(x), 1)`, `count(x)` becomes `tupleElement(..., 2)`, and `avg(x)` becomes `sum / toFloat64(count)`.
  2. `quantile` at different levels → one `quantiles` call over the sorted distinct levels, with an `arrayElement` index per original call.

  Each replacement gets the original column name as its alias, so `Buffer`/`Distributed` name matching still works.
- **Example:** `SELECT sum(x), count(x), avg(x) FROM t` → `SELECT sumCount(x).1, sumCount(x).2, sumCount(x).1 / toFloat64(sumCount(x).2) FROM t`; `SELECT quantile(0.5)(x), quantile(0.9)(x) FROM t` → `SELECT quantiles(0.5, 0.9)(x)[1], quantiles(0.5, 0.9)(x)[2] FROM t`
- **Conditions:**
  - All calls: the function must be an aggregate call with exactly one argument (`count()`/`count(*)` are excluded), and its result type must not be `Nullable`. All columns of the argument must come from a single table expression.
  - `sumCount`: needs at least two distinct function names. The argument must not be `Nullable`/`LowCardinality(Nullable)`, and its type must be an integer, float or `Decimal`. It is not applied if the source table has an aggregate projection while `optimize_use_projections` is on, because `sumCount` would break projection matching.
  - `quantiles`: needs at least two distinct levels. Only plain `quantile` is fused, not other quantile variants.

#### A40. `ConvertOrLikeChainPass`
- **Source:** `src/Analyzer/Passes/ConvertOrLikeChainPass.cpp`
- **Enabled by:** `optimize_or_like_chain` (default `1`). Thresholds: `optimize_or_like_chain_min_substrings` (default `4`) and `optimize_or_like_chain_min_patterns` (default `10`); `0` or `1` disables a threshold. The regexp path also needs `allow_hyperscan` (default `1`).
- **Rewrite:** Within one `OR`, groups the `like`/`ilike`/`match` branches by their left-hand expression. A large enough group is replaced by a single multi-pattern function:
  - `multiSearchAny`, or `multiSearchAnyCaseInsensitiveUTF8` when all patterns are `ILIKE`, if every pattern is a pure `%substring%` with the same case sensitivity. This needs at least `optimize_or_like_chain_min_substrings` branches.
  - Otherwise `multiMatchAny` (Vectorscan), which needs at least `optimize_or_like_chain_min_patterns` branches.

  If every branch of the `OR` is such a pattern, the result is `rewritten AND indexHint(<original OR>)`, so index analysis is kept.
- **Example:** `WHERE s LIKE '%a%' OR s LIKE '%b%' OR s LIKE '%c%' OR s LIKE '%d%'` → `WHERE multiSearchAny(s, ['a','b','c','d']) AND indexHint(s LIKE '%a%' OR ...)`
- **Conditions:**
  - All groups: the pattern must be a constant `String`. The left-hand side must be deterministic, and its type must be `String` (possibly inside `LowCardinality`/`Nullable`; `FixedString` and `Enum` are excluded). A `multiSearchAny` group can have at most 255 needles.
  - `multiMatchAny` groups: Vectorscan must be compiled in, and the group must have no `ILIKE` branch and no raw `match` regexp. Every regexp must be valid UTF-8, contain no embedded NUL and no end anchor, so the pattern must end in an unescaped `%`. The regexps must fit `max_hyperscan_regexp_length`/`max_hyperscan_regexp_total_length`, must not be expensive when `reject_expensive_hyperscan_regexps` is set, and must actually compile with Vectorscan.
  - A pattern that fails to convert to a regexp keeps its group as written.
  - A combined `match('(a)|(b)')` is never emitted; ineligible groups keep their original branches.
  - Mixed chains (with non-`LIKE` branches) get no `indexHint`. `OR` nodes that read a `GROUP BY` key after aggregation are skipped, and the pass does not descend into `indexHint`.
- **Notes:** Runs before `LikePerfectAffixRewritePass` (41), so short prefix chains below the threshold can still become `startsWith` there.

#### A41. `LikePerfectAffixRewritePass`
- **Source:** `src/Analyzer/Passes/LikePerfectAffixRewritePass.cpp`
- **Enabled by:** `optimize_rewrite_like_perfect_affix` (default `1`)
- **Rewrite:** Rewrites `col LIKE 'prefix%'` to `startsWith(col, 'prefix')` and `col LIKE '%suffix'` to `endsWith(col, 'suffix')`. `NOT LIKE` becomes `NOT startsWith`/`NOT endsWith`.
- **Example:** `WHERE URL LIKE 'https://%'` → `WHERE startsWith(URL, 'https://')`; `WHERE s NOT LIKE '%.com'` → `WHERE NOT endsWith(s, '.com')`
- **Conditions:** Only `like`/`notLike` with a constant `String` pattern, and the left side must be a column node. For prefixes, the pattern must be a non-empty exact prefix followed only by `%`. For suffixes, the pattern is one or more leading `%` followed by a non-empty part with no wildcards. Supported column types are `String`/`FixedString`, alone or inside `Nullable`, `LowCardinality` or `LowCardinality(Nullable)`. The suffix form excludes `FixedString` because of trailing `\0` padding. `ILIKE` is not rewritten. A `group_by_use_nulls` `Nullable` copy of a key stays `Nullable`.

#### A42. `LogicalExpressionOptimizerPass`
- **Source:** `src/Analyzer/Passes/LogicalExpressionOptimizerPass.cpp`
- **Enabled by:** each sub-rewrite has its own setting (see below); the pass itself always runs
- **Rewrite:** Several independent rewrites of `and`/`or`/comparison expressions, done in two traversals. The first traversal does the `JOIN ON` rewrites (a–b) and the derivation of transitive comparisons (c). The second traversal does the rest (d–h), so the conflict detection in (g) sees the derived conjuncts (`x = 3 AND x = y AND y = 5` → `false`).
  - **(a) `JOIN ON` `IS NULL` elimination** (always): `a = b OR (a IS NULL AND b IS NULL)` → `a <=> b` (`isNotDistinctFrom`). Also, `a = b AND a IS NOT NULL AND b IS NOT NULL` → `a = b` (`NULL` and `false` are equivalent in `ON`), and `false` constants are removed from `OR`.
    - Example: `SELECT * FROM t1 JOIN t2 ON t1.a = t2.b OR (t1.a IS NULL AND t2.b IS NULL)` → `... ON t1.a <=> t2.b`
    - Conditions: only for the top-level `ON` expression or operands of `and`/`or` inside it. The two sides of the equality must come from different sides of the join. `IS NOT NULL` guards are dropped only if the join's null-key map excludes the key's NULLs (not for `Variant`/`Dynamic` NULLs). Shared nodes are cloned first, so an alias used in `SELECT` is not affected.
  - **(b) Common subexpression extraction in `JOIN ON`** (`optimize_extract_common_expressions`, default `1`): the same as (h), applied to the top-level `ON` expression.
  - **(c) Transitive comparison derivation** (`optimize_and_compare_chain`, default `1`; budget `optimize_and_compare_chain_max_hash_work`, default `5000000`, `0` = unlimited): in an `AND` of `<`, `<=`, `>`, `>=`, `=`, the pass derives bounds against constants. A derived bound within one table expression is added as `indexHint(...)`, which helps pruning only and costs nothing per row. A derived bound across join sides is added as a plain conjunct so that it can be pushed down. A derived bound that contradicts an existing one is added as plain, so (g) folds the `AND` to `false`.
    - Example: `WHERE a < b AND b < c AND c < 5` → `WHERE a < b AND b < c AND c < 5 AND indexHint(b < 5) AND indexHint(a < 5)`
    - Conditions: the `AND` must not be `Nullable`. It is skipped if it contains a correlated subquery or reads a `GROUP BY` key after aggregation. Operands with non-deterministic functions are skipped, and only comparisons in the same order domain are chained. No `indexHint` is added when the join's left side is preserved, and bounds over the preserved side of an outer join are only derived to expose contradictions. If the hash budget is exceeded, all derivations for the query are reverted.
  - **(d) `OR` of equalities → `IN`, plus de-duplication** (always). The threshold is `optimize_min_equality_disjunction_chain_length` (default `3`); a `LowCardinality` expression is rewritten regardless. `x = c1 OR x = c2 OR x = c3` → `x IN (c1, c2, c3)`. Repeated `x = c` branches are removed even below the threshold.
    - Example: `WHERE a = 1 OR b = 'x' OR a = 2 OR a = 3` → `WHERE b = 'x' OR a IN (1, 2, 3)`
    - Conditions: the constant must not be `NULL`. The expression type must not have a dynamic structure and must not contain `Variant`. Every constant must convert to the expression type without loss, and a `Dynamic` or multi-alternative `Variant` constant is rejected. The result must not be more `Nullable` than the original; if the original was `Nullable`, a `CAST` restores that type. The function name follows `transform_null_in` (`getInFunctionNameForPassCreatedNode`).
  - **(e) `AND` of inequalities → `NOT IN`** (always). The threshold is `optimize_min_inequality_conjunction_chain_length` (default `3`), or any length for a `LowCardinality` expression.
    - Example: `WHERE a <> 1 AND a <> 2 AND a <> 3` → `WHERE a NOT IN (1, 2, 3)`
    - Conditions: the `AND` must not be `Nullable`, and operands must not contain non-deterministic functions. There must be no dynamic-structure type, every constant must convert without loss, and the `notIn` result must not be `Nullable`.
  - **(f) Redundant boolean comparison removal** (always): `f = 1`, `f = 0`, `f != 0/1`, `f <=> 0/1` and `f IN (0/1)`, where `f` is a boolean-valued function, become `f` or `NOT f`. Example: `WHERE a IN (1, 2) = 1` → `WHERE a IN (1, 2)`; `WHERE (a IN (1, 2)) = 0` → `WHERE NOT a IN (1, 2)`.
    - Conditions: `f` must not be `Nullable`. For the forms other than `equals`, `f` must not be `and`/`or`/`not` or of type `Bool`. A `CAST` restores the original type if it differed only by `Nullable`/`LowCardinality`; otherwise the rewrite is abandoned. The rewrite is kept off in clauses that read filled-in key values (with `ROLLUP`, `CUBE`, `GROUPING SETS`, `WITH TOTALS` or `WITH FILL`), and off for nodes that read a `GROUP BY` key after aggregation.
  - **(g) Redundant/conflicting comparison pruning** (`optimize_redundant_comparisons`, default `1`; an always-false pair of `equals` is detected regardless): within an `AND` on the same expression against constants, the pass removes duplicates, keeps the tighter bound, folds contradictions and out-of-range bounds on integer types to `false`, and turns `!=` plus an inclusive bound into a strict bound.
    - Example: `WHERE a = 3 AND a < 5` → `WHERE a = 3`; `WHERE a < 5 AND a < 3` → `WHERE a < 3`; `WHERE a = 1 AND a = 2` → `WHERE false`; `WHERE a != 3 AND a <= 3` → `WHERE a < 3`
    - Conditions: the `AND` must not be `Nullable`, and operands with non-deterministic functions are excluded. Constants are converted to the column type first.
  - **(h) Common subexpression extraction from `OR`** (`optimize_extract_common_expressions`, default `1`): `(A AND B) OR (A AND C)` → `A AND (B OR C)`, flattening nested `and`/`or`. This includes absorption: `(A AND B) OR (A AND B AND C)` → `A AND B`, and `A OR B OR (B AND C)` → `A OR B`.
    - Example: `WHERE (a AND b AND c) OR (a AND b AND d)` → `WHERE a AND b AND (c OR d)`
    - Conditions: only the top-level `WHERE` and `PREWHERE` (plus `JOIN ON`, see (b)). `HAVING`/`QUALIFY` are not handled, despite what the setting's documentation says (there is a `TODO` in the code). A disjunct with `arrayJoin` is never dropped.
- **Example:** see each sub-rewrite above.
- **Conditions:** see each sub-rewrite above. Comparison and logical rewrites outside `JOIN ON` skip nodes that read a `GROUP BY` key after aggregation.
- **Notes:** The pass may break lazy (short-circuit) evaluation; `optimize_extract_common_expressions = 0` turns the extraction off. Shared nodes are rewritten once and reused.

#### A43. `RewriteAggregateFunctionOrNullPass`
- **Source:** `src/Analyzer/Passes/RewriteAggregateFunctionOrNullPass.cpp`
- **Enabled by:** `optimize_rewrite_aggregate_function_or_null` (default `1`)
- **Rewrite:** Rewrites `sumOrNull`, `avgOrNull`, `minOrNull` and `maxOrNull` into the plain function. For a non-`Nullable` argument the result is `if(count() = 0, NULL, f(x))`; for a `Nullable` argument it is just `f(x)`, because both forms skip NULLs. The plain function is then usable by the query plan's statistics-based answers and by projections.
- **Example:** `SELECT sumOrNull(x) FROM t` → `SELECT if(count() = 0, NULL, sum(x)) FROM t`; `SELECT maxOrNull(nullable_x) FROM t` → `SELECT max(nullable_x) FROM t`
- **Conditions:**
  - The call must be an aggregate call with no `RESPECT/IGNORE NULLS`, no parameters, exactly one argument and a `Nullable` result type (so not for `Array`). The node must not be a `group_by_use_nulls` `Nullable` copy. The new expression must have exactly the original type.
  - It is skipped if a projection of a table in the query stores that `-OrNull` function's state.
  - With `aggregate_functions_null_for_empty = 1` (default `0`), it is skipped when the query text can be analyzed again: when the query reads anything other than local `MergeTree` tables (table functions, views, remote storages), or uses parallel replicas.
- **Notes:** Per the ordering comment in `addQueryTreePasses`, this pass runs after all passes that match plain aggregate functions by name, so those passes still see the `-OrNull` forms. The argument is used as is: `sumOrNull(x + 1)` becomes `sum(x + 1)`, not `sum(x) + count(x)`.

#### A44. `CrossToInnerJoinPass`
- **Source:** `src/Analyzer/Passes/CrossToInnerJoinPass.cpp`
- **Enabled by:** `cross_to_inner_join_rewrite` (default `1`; `0` = off, `2` = force for comma joins)
- **Rewrite:** For a `CROSS`/comma join, the pass moves top-level `AND`ed `equals` conditions from `WHERE` that link two different tables into the `ON` of an `INNER JOIN`. It builds a graph of tables connected by these equalities and turns each connected component into a left-deep `INNER JOIN` chain, using BFS and preferring the leftmost table. A `CROSS JOIN` connects the components. The remaining conditions stay in `WHERE`.
- **Example:** `SELECT * FROM t1, t2 WHERE t1.a = t2.a AND t1.b > 10` → `SELECT * FROM t1 INNER JOIN t2 ON t1.a = t2.a WHERE t1.b > 10`
- **Conditions:**
  - The query must have a `WHERE`, and its join tree must be a `CROSS_JOIN` node.
  - A condition qualifies only if every function in it is an ordinary call that is deterministic in the scope of the query, not stateful and not a server constant. Window and aggregate calls are not allowed; subqueries inside the condition are ignored by this check.
  - Both sides of the condition must have a common supertype. A `Dynamic` key requires `allow_dynamic_type_in_join_keys` (default `0`).
  - If the key type can match pairs that `equals` rejects (`keyMatchesValuesEqualsRejects`), the condition is also kept in `WHERE`.
  - With value `2`, a comma join that cannot be rewritten throws `INCORRECT_QUERY`.
- **Notes:** Table sizes and join selectivity are not taken into account.

#### A45. `ShardNumColumnToFunctionPass`
- **Source:** `src/Analyzer/Passes/ShardNumColumnToFunctionPass.cpp`
- **Enabled by:** always (no setting)
- **Rewrite:** Replaces the virtual column `_shard_num` of a remote storage with a call to `shardNum`. If the column is `Nullable`, a `CAST` keeps that type.
- **Example:** `SELECT _shard_num, count() FROM dist GROUP BY _shard_num` → `SELECT shardNum(), count() FROM dist GROUP BY shardNum()`
- **Conditions:** The column source must be a table or table function whose storage is remote (`isRemote`, for example `Distributed` or `remote`). `_shard_num` must be a virtual column of it, and the type must match the result type of `shardNum`.
- **Notes:** This is not really an optimization. The shards do not have the `_shard_num` virtual column, so the column is turned into a function that each shard evaluates locally.

#### A46. `InjectRandomOrderIfNoOrderByPass`
- **Source:** `src/Analyzer/Passes/InjectRandomOrderIfNoOrderByPass.cpp`
- **Enabled by:** `inject_random_order_for_select_without_order_by` (default `0`)
- **Rewrite:** Wraps a top-level `SELECT` that has no `ORDER BY` and no `SHUFFLE` into `SELECT <cols> FROM (<query>) SHUFFLE`. For a top-level `UNION`, each such branch is wrapped separately. Output column names are kept by using internal UUID-suffixed aliases.
- **Example:** `SELECT number FROM numbers(10)` → `SELECT number FROM (SELECT number FROM numbers(10)) SHUFFLE`
- **Conditions:** Only the root query node (subquery depth 0) is affected, not nested subqueries. The wrapper sets `allow_experimental_shuffle_query = 1` on its own context, so replicas accept the injected `SHUFFLE`.
- **Notes:** This is not an optimization but a testing aid: it makes result order random so that tests which depend on implicit row order fail.

#### A47. `DisableParallelReplicasPass`
- **Source:** `src/Analyzer/Passes/DisableParallelReplicasPass.cpp`
- **Enabled by:** runs only when `Context::canUseParallelReplicasOnInitiator` is true, which in practice requires `allow_experimental_parallel_reading_from_replicas` (alias `enable_parallel_replicas`, default `0`) and related conditions
- **Rewrite:** After it meets the first correlated `QueryNode`/`UnionNode` in a depth-first walk, the pass sets `allow_experimental_parallel_reading_from_replicas = 0` in the context of that node. It does the same for every query and union left after that point: its ancestors, including the root, and siblings visited later. Queries and unions left earlier keep parallel replicas.
- **Example:** `SELECT * FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.k = t.k) SETTINGS enable_parallel_replicas = 1` → the same query tree, executed without parallel replicas in the affected scopes
- **Conditions:** It needs a correlated subquery. `disablesParallelReplicasInWholeTree` is a dry-run variant used by the planner: it reports whether every scope loses parallel replicas, and a non-`MergeTree` storage counts as possibly still using them.
- **Notes:** This is not an optimization but a correctness/compatibility pass: parallel replicas do not support correlated subqueries. It does not change the shape of the tree.

## 3. Query-plan optimizations

`QueryPlan::optimize` (`src/Processors/QueryPlan/QueryPlan.cpp`) runs these steps:
1. `tryRemoveRedundantSorting`, if `query_plan_remove_redundant_sorting` is set.
2. `optimizeTreeFirstPass` (`P1.*`).
3. `optimizeTreeSecondPass` (`P2.*`).
4. Unless `make_distributed_plan` is set: `addStepsToBuildSets` and `resolveMaterializingCTEs`, the last entries of the second-pass list here.

Both passes are in `src/Processors/QueryPlan/Optimizations/optimizeTree.cpp`. `query_plan_enable_optimizations = 0` turns off almost all of them. The entries mark the exceptions, which still run because the plan is not executable without them or because they are not gated by that setting.

### 3.1 Index of first-pass optimizations

| # | Optimization | Enabled by |
|---|---|---|
| [P1.0a](#p10a-removeredundantsorting-tryremoveredundantsorting) | `removeRedundantSorting` (`tryRemoveRedundantSorting`) | `query_plan_remove_redundant_sorting` (default `1`), ANDed with `query_plan_enable_optimizations` |
| [P1.0b](#p10b-lowerarrayjoinfunctions-lowerarrayjoinfunctions) | `lowerArrayJoinFunctions` (`lowerArrayJoinFunctions`) | `query_plan_lower_array_join_function` (default `1`) AND NOT `legacy_array_join_function_nondeterministic_evaluation` (default `0`). |
| [P1.1](#p11-shortcircuitconstantfalsejoin-tryshortcircuitconstantfalsejoin) | `shortCircuitConstantFalseJoin` (`tryShortCircuitConstantFalseJoin`) | `query_plan_short_circuit_constant_false_join` (default `1`, new in 26.8) |
| [P1.2](#p12-removeunusedjoin-tryremoveunusedjoin) | `removeUnusedJoin` (`tryRemoveUnusedJoin`) | `query_plan_remove_unused_joins` (default `1`, new in 26.12) |
| [P1.3](#p13-lowerarrayjoinfunction-trylowerarrayjoinfunction) | `lowerArrayJoinFunction` (`tryLowerArrayJoinFunction`) | `query_plan_lower_array_join_function` (default `1`) AND NOT `legacy_array_join_function_nondeterministic_evaluation`. |
| [P1.4](#p14-liftuparrayjoin-tryliftuparrayjoin) | `liftUpArrayJoin` (`tryLiftUpArrayJoin`) | `query_plan_lift_up_array_join` (default `1`) |
| [P1.5](#p15-pushdownlimit-trypushdownlimit) | `pushDownLimit` (`tryPushDownLimit`) | `query_plan_push_down_limit` (default `1`) |
| [P1.6](#p16-aggregationbuckettopk-trypushbuckettopkintoaggregation) | `aggregationBucketTopK` (`tryPushBucketTopKIntoAggregation`) | `query_plan_aggregation_bucket_top_k` (default `1`, new in 26.8) |
| [P1.7](#p17-splitfilter-trysplitfilter) | `splitFilter` (`trySplitFilter`) | `query_plan_split_filter` (default `1`; expert-level debugging setting) |
| [P1.8](#p18-mergeexpressions-trymergeexpressions) | `mergeExpressions` (`tryMergeExpressions`) | `query_plan_merge_expressions` (default `1`) |
| [P1.9](#p19-replacealwaystruefilter-tryreplacealwaystruefilter) | `replaceAlwaysTrueFilter` (`tryReplaceAlwaysTrueFilter`) | `query_plan_replace_always_true_filter` (default `1`, new in 26.10) |
| [P1.10](#p110-mergefilters-trymergefilters) | `mergeFilters` (`tryMergeFilters`) | `query_plan_merge_filters` (default `1`) |
| [P1.11](#p111-pushdownfilter-trypushdownfilter) | `pushDownFilter` (`tryPushDownFilter`) | `query_plan_filter_push_down` (default `1`). |
| [P1.12](#p112-fusefilterintoarrayjoin-tryfusefilterintoarrayjoin) | `fuseFilterIntoArrayJoin` (`tryFuseFilterIntoArrayJoin`) | `query_plan_fuse_filter_into_array_join` (default `1`), requires `query_plan_enable_optimizations` (default `1`) |
| [P1.13](#p113-convertouterjointoinnerjoin-tryconvertouterjointoinnerjoin) | `convertOuterJoinToInnerJoin` (`tryConvertOuterJoinToInnerJoin`) | `query_plan_convert_outer_join_to_inner_join` (default `1`), requires `query_plan_enable_optimizations` |
| [P1.14](#p114-pushdownvolumereducingfunction-trypushdownvolumereducingfunction) | `pushDownVolumeReducingFunction` (`tryPushDownVolumeReducingFunction`) | `query_plan_push_down_volume_reducing_functions` (default `1`), requires `query_plan_enable_optimizations` |
| [P1.15](#p115-liftupfunctions-tryexecutefunctionsaftersorting) | `liftUpFunctions` (`tryExecuteFunctionsAfterSorting`) | `query_plan_execute_functions_after_sorting` (default `1`), requires `query_plan_enable_optimizations` |
| [P1.16](#p116-liftupunion-tryliftupunion) | `liftUpUnion` (`tryLiftUpUnion`) | `query_plan_lift_up_union` (default `1`), requires `query_plan_enable_optimizations` |
| [P1.17](#p117-removeredundantdistinct-tryremoveredundantdistinct) | `removeRedundantDistinct` (`tryRemoveRedundantDistinct`) | `query_plan_remove_redundant_distinct` (default `1`), requires `query_plan_enable_optimizations` |
| [P1.18](#p118-usevectorsearch-tryusevectorsearchwithvectorindexfirstpass) | `useVectorSearch` (`tryUseVectorSearchWithVectorIndexFirstPass`) | `query_plan_try_use_vector_search` (default `1`), requires `query_plan_enable_optimizations`. |
| [P1.19](#p119-convertjointoin-tryconvertjointoin) | `convertJoinToIn` (`tryConvertJoinToIn`) | `query_plan_convert_join_to_in` (default `0`), requires `query_plan_enable_optimizations` |
| [P1.20](#p120-mergefilterintojoincondition-trymergefilterintojoincondition) | `mergeFilterIntoJoinCondition` (`tryMergeFilterIntoJoinCondition`) | `query_plan_merge_filter_into_join_condition` (default `1`), requires `query_plan_enable_optimizations` |
| [P1.21](#p121-convertanyjointosemiorantijoin-tryconvertanyjointosemiorantijoin) | `convertAnyJoinToSemiOrAntiJoin` (`tryConvertAnyJoinToSemiOrAntiJoin`) | `query_plan_convert_any_join_to_semi_or_anti_join` (default `1`), requires `query_plan_enable_optimizations` |
| [P1.22](#p122-tryoptimizetopk-tryoptimizetopk) | `tryOptimizeTopK` (`tryOptimizeTopK`) | `use_skip_indexes_for_top_k` (default `1`) OR `use_top_k_dynamic_filtering` (default `1`). |
| [P1.23](#p123-topkthroughjoin-trytopkthroughjoin) | `topKThroughJoin` (`tryTopKThroughJoin`) | `query_plan_top_k_through_join` (default `1`), requires `query_plan_enable_optimizations`. |
| [P1.24](#p124-topkthrougharrayjoin-trytopkthrougharrayjoin) | `topKThroughArrayJoin` (`tryTopKThroughArrayJoin`) | `query_plan_top_k_through_array_join` (default `1`), requires `query_plan_enable_optimizations`. |
| [P1.25](#p125-minmaxfromformatstatistics-tryminmaxfromformatstatistics) | `minMaxFromFormatStatistics` (`tryMinMaxFromFormatStatistics`) | `optimize_min_max_from_files` (default `1`), requires `query_plan_enable_optimizations` |
| [P1.26](#p126-removeunusedsubcolumns-removeunusedsubcolumns) | `removeUnusedSubcolumns` (`removeUnusedSubcolumns`) | `query_plan_remove_unused_subcolumns` (default `1`), requires `query_plan_enable_optimizations` |
| [P1.27](#p127-removeunusedcolumns-removeunusedcolumns-local-mode-tryremoveunusedcolumns) | `removeUnusedColumns` (`removeUnusedColumns`, local mode `tryRemoveUnusedColumns`) | `query_plan_remove_unused_columns` (default `1`), requires `query_plan_enable_optimizations` |

### 3.2 Mechanics of the first pass

`QueryPlan::optimize` (`src/Processors/QueryPlan/QueryPlan.cpp`) first runs `tryRemoveRedundantSorting` as a standalone tree visitor (if `remove_redundant_sorting`), then `optimizeTreeFirstPass`, `optimizeTreeSecondPass`, and finally `addStepsToBuildSets` / `resolveMaterializingCTEs` (skipped for `make_distributed_plan`). Redundant-sorting removal runs before the first pass on purpose: it removes `SortingStep`s but leaves the surrounding `ExpressionStep`s, which `mergeExpressions` then fuses.

`optimizeTreeFirstPass` (`src/Processors/QueryPlan/Optimizations/optimizeTree.cpp`) works as follows:

1. It calls `lowerArrayJoinFunctions` unconditionally (it checks only its own gate, `lower_array_join_function`), so the `arrayJoin` function becomes an `ArrayJoinStep` even when plan optimizations are off.
2. If `optimize_plan` (`query_plan_enable_optimizations`, default `1`) is false, it returns here. Almost every other member of `QueryPlanOptimizationSettings` is also computed as `query_plan_enable_optimizations && <own setting>`. `lower_array_join_function` is an exception: it is not ANDed with that setting.
3. **Local optimizations to a fixpoint.** The pass walks the tree depth-first with an explicit stack, children first, so optimizations are tried bottom-up. At each node it first refreshes stale input headers of the step from its children's current output headers. It then applies every enabled entry of `getOptimizations()`, in list order, to that node. Each optimization returns the number of plan layers it changed (`0` means no change). The largest value returned at a node becomes `depth_limit` for that frame, and the pass traverses again that many layers below and including the node. This is repeated until nothing applies at the node, and then the frame is popped. A few optimizations change or annotate the plan but still return `0`, for example `pushDownLimit` on a `UnionStep` and `aggregationBucketTopK`. Their changes do not trigger a re-traversal and do not count toward the limit. Debug and sanitizer builds run `checkHeaders` after every successful optimization.
4. **Limit on applied optimizations.** Every application that returns a non-zero value increments `total_applied_optimizations`. Before each attempt the pass checks `max_optimizations_to_apply` (`query_plan_max_optimizations_to_apply`, default `10000`; `0` means unlimited). When the count exceeds the limit, a normal query throws `TOO_MANY_QUERY_PLAN_OPTIMIZATIONS`. `EXPLAIN` instead stops silently and shows the plan as it is.
5. **Global follow-up rounds.** After the fixpoint, if `remove_unused_subcolumns` (`query_plan_remove_unused_subcolumns`) is on and `removeUnusedSubcolumns` changes the plan, the change counts as one optimization and the local fixpoint runs again. Then, if `remove_unused_columns` (`query_plan_remove_unused_columns`) is on and `removeUnusedColumns(root, RemoveUnusedColumnsMode::Global)` changes the plan, that also counts as one optimization. The local fixpoint then runs a last time with the local mode `tryRemoveUnusedColumns` added after the list. These rounds are documented separately.

The list order matters. For example, `shortCircuitConstantFalseJoin` comes first so that it sees the constant-false `ON` condition before `splitFilter` / `pushDownFilter` / `mergeFilterIntoJoinCondition` lower it off the join. `pushDownLimit` comes before `aggregationBucketTopK`, so the `SortingStep` already has its limit when the latter runs on the same `LimitStep` node.

### 3.3 First-pass optimizations

#### P1.0a. `removeRedundantSorting` (`tryRemoveRedundantSorting`)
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

#### P1.0b. `lowerArrayJoinFunctions` (`lowerArrayJoinFunctions`)
- **Source:** `src/Processors/QueryPlan/Optimizations/lowerArrayJoinFunction.cpp`
- **Enabled by:** `query_plan_lower_array_join_function` (default `1`) AND NOT `legacy_array_join_function_nondeterministic_evaluation` (default `0`). Not gated by `query_plan_enable_optimizations`.
- **Rewrite:** A single walk over the whole plan. On each `ExpressionStep` or `FilterStep` whose DAG contains an `arrayJoin` function node, it calls `tryLowerArrayJoinFunction` repeatedly. Each call peels off the first `ARRAY_JOIN` node (`ActionsDAG::extractFirstArrayJoin`) and turns it into a real `ArrayJoinStep`. Several independent `arrayJoin`s therefore become nested `ArrayJoinStep`s, which give their cross product.
- **Example:** `SELECT arrayJoin(arr) + 1 FROM t`: `Expression(arrayJoin(arr) + 1) → Read` ⇒ `Expression(after) → ArrayJoin("ARRAY JOIN") → Expression("Before ARRAY JOIN") → Read`. A `FilterStep` stays a `FilterStep` on top, with the same filter column and the same `removesFilterColumn`.
- **Conditions:** The step has one child, and its DAG `hasArrayJoin`.
- **Notes:**
  - `arrayJoin(emptyArrayToSingle(x))` is recognized and lowered as `LEFT ARRAY JOIN x`.
  - An `arrayJoin` whose result nobody reads is still lowered, because it multiplies rows.
  - The purpose is that non-deterministic and block-dependent functions next to `arrayJoin` (`rand`, `runningDifference`, `neighbor`) behave as they do with the `ARRAY JOIN` clause.

#### P1.1. `shortCircuitConstantFalseJoin` (`tryShortCircuitConstantFalseJoin`)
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

#### P1.2. `removeUnusedJoin` (`tryRemoveUnusedJoin`)
- **Source:** `src/Processors/QueryPlan/Optimizations/removeUnusedJoin.cpp`
- **Enabled by:** `query_plan_remove_unused_joins` (default `1`, new in 26.12)
- **Rewrite:** A `LEFT` or `RIGHT` `JoinStepLogical` is replaced by an `ExpressionStep` named `Output of removed JOIN` over the preserved side. This applies when no output column comes from the other side and the join emits each preserved row exactly once. The expression computes the join outputs from the preserved side alone. Constants that the join would have materialized are materialized.
- **Example:** `SELECT a.* FROM a LEFT JOIN (SELECT id FROM b GROUP BY id) AS s ON a.id = s.id`: `JoinLogical(LEFT) ← [A, Aggregating(B)]` ⇒ `Expression → A`.
- **Conditions:**
  - The join has two children, no correlated expressions, and no `arrayJoin` in the join DAG.
  - No residual (post-join) filter.
  - Strictness must be `ANY`; or `RightAny` (old `ANY`) when the other side is the right side; or `ALL` when `matchesAtMostOneRow` proves the other side unique by the equi-join keys, for example `GROUP BY` or `DISTINCT` on them, or a table without a partition key whose `UNIQUE KEY` they cover. `ASOF`, `SEMI`, and `ANTI` do not qualify.
  - The other side must not produce totals, and the right child must not be a prepared join storage (`isPreparedJoinStorage`).

#### P1.3. `lowerArrayJoinFunction` (`tryLowerArrayJoinFunction`)
- **Source:** `src/Processors/QueryPlan/Optimizations/lowerArrayJoinFunction.cpp`
- **Enabled by:** `query_plan_lower_array_join_function` (default `1`) AND NOT `legacy_array_join_function_nondeterministic_evaluation`. In the fixpoint it effectively also requires `query_plan_enable_optimizations`, because the loop runs only then.
- **Rewrite:** The same rewrite as 0b, one `arrayJoin` per call (it returns `3`). In the list it lowers `arrayJoin` nodes in steps that other optimizations create after the initial `lowerArrayJoinFunctions` walk, for example merged or split DAGs.
- **Example:** `Filter(arrayJoin(x) > 0)` ⇒ `Filter(after) → ArrayJoin → Expression(before)`.
- **Conditions:** The node is an `ExpressionStep` or `FilterStep` with one child, and its DAG contains an `ARRAY_JOIN` node.

#### P1.4. `liftUpArrayJoin` (`tryLiftUpArrayJoin`)
- **Source:** `src/Processors/QueryPlan/Optimizations/liftUpArrayJoin.cpp`
- **Enabled by:** `query_plan_lift_up_array_join` (default `1`)
- **Rewrite:** An `ExpressionStep` or `FilterStep` directly above an `ArrayJoinStep` is split by `ActionsDAG::splitActionsBeforeArrayJoin`. The part that does not depend on the joined columns moves into a new `ExpressionStep` below the `ARRAY JOIN`, where it runs on fewer, not yet expanded rows. The rest stays above as `<description> [split]`.
- **Example:** `SELECT lower(s), a FROM t ARRAY JOIN arr AS a`: `Expression(lower(s), a) → ArrayJoin(arr) → Read` ⇒ `Expression[split](a) → ArrayJoin(arr) → Expression(lower(s)) → Read`.
- **Conditions:**
  - The parent has one child, and the child is an `ArrayJoinStep`.
  - These stay above the `ARRAY JOIN`: nodes that depend on joined columns or on columns read by the `ArrayJoinStep` element filter (from `fuseFilterIntoArrayJoin`), other `arrayJoin` nodes, and non-deterministic or stateful functions.
  - No-op if the movable part is trivial.

#### P1.5. `pushDownLimit` (`tryPushDownLimit`)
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

#### P1.6. `aggregationBucketTopK` (`tryPushBucketTopKIntoAggregation`)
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
- **Notes:** It depends on `pushDownLimit` (entry P1.5) having set the sort limit first. The setting documentation warns that it can suppress exceptions raised while merging or finalizing pruned groups.

#### P1.7. `splitFilter` (`trySplitFilter`)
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

#### P1.8. `mergeExpressions` (`tryMergeExpressions`)
- **Source:** `src/Processors/QueryPlan/Optimizations/mergeExpressions.cpp`
- **Enabled by:** `query_plan_merge_expressions` (default `1`)
- **Rewrite:** `Expression → Expression` ⇒ one `Expression` with `ActionsDAG::merge`. `Filter → Expression` ⇒ one `Filter` over the merged DAG, deduplicated with `deduplicateSubtrees`. The merged description is `(<parent> + <child>)`.
- **Example:** `Filter(y > 1) → Expression(y = x * 2) → Read` ⇒ `Filter(x * 2 > 1) → Read`.
- **Conditions:** The parent has exactly one child. Not if the child DAG has `arrayJoin` and the parent has stateful functions or functions that are non-deterministic in the scope of the query. For example, `SELECT rowNumberInBlock() FROM (SELECT arrayJoin([1, 2]))` must not merge.
- **Notes:**
  - This is what lets a `Filter` reach the step below an `Expression`: `pushDownFilter` has no `ExpressionStep` case of its own.
  - The setting's documentation says it "merges consecutive filters", but the code merges expressions (and an expression into a filter). Consecutive filters are `mergeFilters`.

#### P1.9. `replaceAlwaysTrueFilter` (`tryReplaceAlwaysTrueFilter`)
- **Source:** `src/Processors/QueryPlan/Optimizations/mergeExpressions.cpp`
- **Enabled by:** `query_plan_replace_always_true_filter` (default `1`, new in 26.10)
- **Rewrite:** A `FilterStep` whose filter column is a constant that is always true, and which is removed from the output, becomes an `ExpressionStep` with the same DAG minus the filter column.
- **Example:** `Filter(1, removed) → Join` ⇒ `Expression → Join`.
- **Conditions:** `removesFilterColumn`. The filter node is an `ActionType::COLUMN` with `ConstantFilterDescription::always_true`.
- **Notes:** The motivation is join reordering: an always-true `FilterStep` above a join splits the join graph and stops reordering.

#### P1.10. `mergeFilters` (`tryMergeFilters`)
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

#### P1.11. `pushDownFilter` (`tryPushDownFilter`)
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

#### P1.12. `fuseFilterIntoArrayJoin` (`tryFuseFilterIntoArrayJoin`)
- **Source:** `src/Processors/QueryPlan/Optimizations/fuseFilterIntoArrayJoin.cpp`
- **Enabled by:** `query_plan_fuse_filter_into_array_join` (default `1`), requires `query_plan_enable_optimizations` (default `1`)
- **Rewrite:** A `FilterStep` directly above an `ArrayJoinStep` that has conjuncts on the joined elements gets those conjuncts installed as the element filter of the `ArrayJoinStep`. The filter then runs on array elements before expansion, so rejected elements are never expanded and their row columns never replicated. The original `FilterStep` becomes a residual `FilterStep` with the remaining conjuncts, or an `ExpressionStep` if everything was fused.
- **Example:** `SELECT id, x FROM t ARRAY JOIN arr AS x WHERE x > 10`: `Filter(x > 10) → ArrayJoin(arr)` ⇒ `Expression → ArrayJoin(arr, element filter x > 10)`.
- **Conditions:** The `ArrayJoinStep` has no element filter yet. The filter expression has no `arrayJoin` and nothing that could be computed before the `ARRAY JOIN`: `pushDownFilter` (entry P1.11) runs first and has already pushed the non-element conjuncts down. The fused part must read at least one joined column and is split with non-deterministic functions disallowed. A partial fusion needs a residual that removes its filter column, with no other node reading the whole predicate. It also needs every function to be stateless and free of side effects, and every conjunct to satisfy `canBeMovedToTheFrontOfAndChain`. A full fusion requires the remaining expression to be stateless, because otherwise a function such as `rowNumberInAllBlocks` would see fewer rows. With `short_circuit_function_evaluation = 'disable'`, an `and` predicate is not fused.
- **Notes:** Skipped when `make_distributed_plan` or `serialize_query_plan` is set, because older workers cannot read the fused filter. `topKThroughArrayJoin` (entry P1.24) refuses to move a sort below an `ArrayJoinStep` that has an element filter.

#### P1.13. `convertOuterJoinToInnerJoin` (`tryConvertOuterJoinToInnerJoin`)
- **Source:** `src/Processors/QueryPlan/Optimizations/convertOuterJoinToInnerJoin.cpp`
- **Enabled by:** `query_plan_convert_outer_join_to_inner_join` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** If the `FilterStep` above an outer join always rejects the rows that the outer join fills with default values for the non-preserved side, the join kind becomes `INNER`. For `FULL`, if only one side is safe, the kind is narrowed to `LEFT` or `RIGHT`. An `ANY LEFT`/`ANY RIGHT` join becomes `ALL INNER` when the non-preserved side matches at most one row per key.
- **Example:** `SELECT * FROM l LEFT JOIN r ON l.k = r.k WHERE r.v > 0`: `Filter(r.v > 0) → Join(LEFT)` ⇒ `Filter(r.v > 0) → Join(INNER)`. The default `r.v = 0` of non-matched rows makes the filter `false`.
- **Conditions:** The parent is a `FilterStep` and the child is a `JoinStepLogical` with two inputs. `filterResultForNotMatchedRows` must return `FALSE` for each side whose not-matched rows have to be checked. A filter with non-deterministic functions gives `UNKNOWN`, and an unbuilt set counts as an unknown argument. Only `ALL` strictness is handled, except for the `ANY` path above, which needs `matchesAtMostOneRow` for the non-preserved side. The pass is skipped when the right input is a prepared `Join` or key-value storage (`isPreparedJoinStorage`, issue #106949). A legacy path also handles a physical `JoinStep`: there it requires `ALL` strictness, `join_use_nulls = 0` and a clonable join.
- **Notes:** The separate transitive variant, gated by `query_plan_convert_outer_join_to_inner_join_transitively` (default `1`), is in `convertOuterJoinToInnerJoinTransitively.cpp` and is not part of `getOptimizations`.

#### P1.14. `pushDownVolumeReducingFunction` (`tryPushDownVolumeReducingFunction`)
- **Source:** `src/Processors/QueryPlan/Optimizations/pushDownVolumeReducingFunctions.cpp`
- **Enabled by:** `query_plan_push_down_volume_reducing_functions` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** The functions `length`, `lengthUTF8`, `empty` and `notEmpty`, computed in an `Expression`/`Filter` step, are moved below the `SortingStep` or `FilterStep` under it. The wide `String`/`FixedString` argument is then replaced below that step by its fixed-size result, so the sort or filter carries a `UInt64`/`UInt8` instead of the string. The parent is split with `ActionsDAG::split`: it reads the results as inputs, and a new `ExpressionStep` below the child computes them.
- **Example:** `SELECT lengthUTF8(s) FROM t ORDER BY id`: `Expression(lengthUTF8(s)) → Sorting(id) → X` ⇒ `Expression(INPUT lengthUTF8(s)) → Sorting(id) → Expression(lengthUTF8(s)) → X`.
- **Conditions:** The parent has one child and no `arrayJoin`, and its DAG has no duplicated input names. The argument type is `String` or `FixedString`; for `lengthUTF8`, a `FixedString(N)` qualifies only with `N > 8`. Nothing else in the parent may read the argument, so the wide column really disappears. The child must be one of two step types:
  - A `SortingStep` without `PARTITION BY`, whose sort keys do not include the argument.
  - A `FilterStep` whose predicate itself reads the argument. Only cheap functions qualify there (`length`, and `empty`/`notEmpty` on `String`), and the predicate must not already compute the same function.

  The wide column must stop flowing through the child, with no sibling alias surfacing the same source. The headers must not contain duplicated names, and the result names must not shadow existing columns.
- **Notes:** `liftUpFunctions` (entry P1.15) and `splitFilter` consult `collectVolumeReducingFunctionsToKeepBelow`, so they do not move these functions back up and cause an endless loop. The header comment of the function also mentions `Array`/`Map` arguments, but `isSupportedArgumentType` accepts only `String`/`FixedString`.

#### P1.15. `liftUpFunctions` (`tryExecuteFunctionsAfterSorting`)
- **Source:** `src/Processors/QueryPlan/Optimizations/liftUpFunctions.cpp`
- **Enabled by:** `query_plan_execute_functions_after_sorting` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** The `ExpressionStep` below a `SortingStep` is split by `splitActionsBySortingDescription`. The part needed to compute the sort keys stays below the sort, and the rest moves above it as an `ExpressionStep` described as `[lifted up part]`. With a sort `LIMIT`, those functions then run on fewer rows, and the sort carries fewer columns.
- **Example:** `SELECT a, heavy(b) FROM t ORDER BY a LIMIT 10`: `Sorting(a) → Expression(a, heavy(b))` ⇒ `Expression(heavy(b)) [lifted up part] → Sorting(a) → Expression(a, b)`.
- **Conditions:** The parent is a `SortingStep` and its only child is an `ExpressionStep`. The step below the expression must not be a `FillingStep`. All sort columns must be outputs of the expression, which does not hold, for example, for the qualified names that `convertJoinToIn` introduces. The lifted part must be non-trivial. An `arrayJoin` is never lifted above a sort that has a `LIMIT` (#82279). Names in the needed outputs and the lifted inputs must be unique.
- **Notes:** When `push_down_volume_reducing_functions` is set (`ExtraSettings`, from `query_plan_push_down_volume_reducing_functions`), the volume-reducing functions pushed by entry P1.14 are kept below the sort.

#### P1.16. `liftUpUnion` (`tryLiftUpUnion`)
- **Source:** `src/Processors/QueryPlan/Optimizations/liftUpUnion.cpp`
- **Enabled by:** `query_plan_lift_up_union` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** An `ExpressionStep`, or a preliminary `DistinctStep`, directly above a `UnionStep` is pushed below the `UnionStep` and cloned into every branch. Optimizations can then apply to each branch separately, for example to reach the read of each branch.
- **Example:** `Expression → Union(A, B, C)` ⇒ `Union(Expression → A, Expression → B, Expression → C)`. The same applies to `Distinct(preliminary) → Union`.
- **Conditions:** Every input header of the `UnionStep` must equal its output header structurally, so the union does not normalize any branch, such as dropping a `Const` that differs across branches. A `DistinctStep` qualifies only if `isPreliminary`.

#### P1.17. `removeRedundantDistinct` (`tryRemoveRedundantDistinct`)
- **Source:** `src/Processors/QueryPlan/Optimizations/removeRedundantDistinct.cpp`
- **Enabled by:** `query_plan_remove_redundant_distinct` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** A child `DistinctStep` of the current node is removed when its input is already distinct on its columns. This holds in two cases:
  - Below it there is an `AggregatingStep` or `MergingAggregatedStep` whose `GROUP BY` keys are all among the `DISTINCT` columns, after tracing aliases back through the `Expression`/`Filter` DAGs.
  - Below it there is a final `DistinctStep` on the same set of non-constant columns.
- **Example:** `SELECT DISTINCT * FROM (SELECT DISTINCT * FROM numbers(3))`, or `SELECT DISTINCT k FROM (SELECT k, sum(v) FROM t GROUP BY k)`: `Distinct(k) → Expression → Aggregating(keys: k)` ⇒ `Expression → Aggregating(keys: k)`.
- **Conditions:** The walk down may only pass `Expression` and `Filter` steps without `arrayJoin`, plus `Limit`, `LimitBy`, `Sorting`, `Window`, `Cube`, `Rollup`, `TotalsHaving` and `Distinct`. Any other step, such as a `Join` or `Union`, stops it. In the aggregation case, the walk fails if it meets another `DistinctStep` first, if a `CUBE`/`ROLLUP` step is in between, or if the aggregation uses `GROUPING SETS`. In the `DISTINCT` case, the inner `DistinctStep` must not be preliminary and must have the same number of non-constant columns.
- **Notes:** The outer `DISTINCT` is the one that is removed.

#### P1.18. `useVectorSearch` (`tryUseVectorSearchWithVectorIndexFirstPass`)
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

#### P1.19. `convertJoinToIn` (`tryConvertJoinToIn`)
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

#### P1.20. `mergeFilterIntoJoinCondition` (`tryMergeFilterIntoJoinCondition`)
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
- **Notes:** This pass runs after `pushDownFilter` (entry P1.11), which has usually already moved single-side conjuncts below the join. `shortCircuitConstantFalseJoin` (entry P1.1) has to run before this pass and `pushDownFilter`, otherwise they would hide a constant-false `ON` condition from it.

#### P1.21. `convertAnyJoinToSemiOrAntiJoin` (`tryConvertAnyJoinToSemiOrAntiJoin`)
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

#### P1.22. `tryOptimizeTopK` (`tryOptimizeTopK`)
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

#### P1.23. `topKThroughJoin` (`tryTopKThroughJoin`)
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

#### P1.24. `topKThroughArrayJoin` (`tryTopKThroughArrayJoin`)
- **Source:** `src/Processors/QueryPlan/Optimizations/topKThroughArrayJoin.cpp`
- **Enabled by:** `query_plan_top_k_through_array_join` (default `1`), requires `query_plan_enable_optimizations`. `ExtraSettings` used: `optimize_read_in_order` and `query_plan_read_in_order_through_join`.
- **Rewrite:** A `Sorting(limit n)` above an `ARRAY JOIN` whose sort keys are not joined columns is moved below the `ArrayJoinStep`. Each output row has the keys of its input row, so the top `n` input rows give the top `n` output rows. Fewer rows are expanded as a result. For a non-`LEFT` `ARRAY JOIN`, a `Filter` (`Non-empty arrays for ARRAY JOIN`) with `notEmpty(arr1) OR ...` is inserted below the moved sort. Inputs whose arrays are all empty produce no output rows, so they must not take top-`n` slots.
- **Example:** `SELECT id, x FROM t ARRAY JOIN arr AS x ORDER BY id LIMIT 5`: `Limit → Sorting(id) → ArrayJoin(arr) → X` ⇒ `Limit → ArrayJoin(arr) → Sorting(id, 5) → Filter(notEmpty(arr)) → X`.
- **Conditions:**
  - The top step is a `LimitStep` without `WITH TIES` or `alwaysReadTillEnd`, or an `ArrayJoinStep`, which lets an already moved sort move again.
  - The `SortingStep` is `Full`, has no `PARTITION BY` and no `LIMIT BY` hint.
  - Only pass-through `ExpressionStep`s lie between the sort and the `ArrayJoinStep`.
  - The `ArrayJoinStep` has no element filter (from entry P1.12). It joins a single array, or its arrays are unaligned, so that `SIZES_OF_ARRAYS_DONT_MATCH` is still thrown for the rows the sort drops.
  - No sort key is a joined column, and every sort key is in the input header of the `ARRAY JOIN`.
  - `n > 0`.
  - The pass is skipped when the `MergeTree` read below uses parallel replicas. It is also skipped when the second-pass read-in-order would apply to that read (`optimize_read_in_order`, a reachable read, and a forward read or a possible reverse read).
- **Notes:** It runs after `liftUpArrayJoin`, so the sort keys are already computed below the `ARRAY JOIN`. It returns a depth that reaches below the moved sort, so the emptiness filter is merged before `tryOptimizeTopK` sees the chain.

#### P1.25. `minMaxFromFormatStatistics` (`tryMinMaxFromFormatStatistics`)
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

#### P1.26. `removeUnusedSubcolumns` (`removeUnusedSubcolumns`)
- **Source:** `src/Processors/QueryPlan/Optimizations/removeUnusedSubcolumns.cpp`
- **Enabled by:** `query_plan_remove_unused_subcolumns` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** This is a global pass over the whole plan. It runs once after the local optimizations reach a fixpoint, and if it changed anything, the local optimizations run again. Going down, each step reports through `getNeededSubcolumns` which columns of its children are needed only as certain subcolumns. Coming back up, `replaceColumnsWithSubcolumns` lets the read take, for example, `t.a` instead of `t`, and each step above adapts its header and actions.
- **Example:** `SELECT t.a FROM (SELECT * FROM tab ORDER BY id LIMIT 2)` with `t Tuple(a UInt64, b String)`: the read changes from `[id, t]` to `[id, t.a]`, and `Sorting`, `Limit` and `Expression` change from `__table2.t` to `__table2.t.a`.
- **Conditions:** Only steps that implement the interface take part: `ExpressionStep`, `FilterStep`, `LimitStep`, `OffsetStep`, `SortingStep` and `ReadFromMergeTree`, where the source decides whether the replacement is safe. Any other step reports nothing, which stops the propagation. The output header of the root must stay unchanged, and this is asserted. The pass counts as one optimization toward `query_plan_max_optimizations_to_apply`.

#### P1.27. `removeUnusedColumns` (`removeUnusedColumns`, local mode `tryRemoveUnusedColumns`)
- **Source:** `src/Processors/QueryPlan/Optimizations/removeUnusedColumns.cpp`
- **Enabled by:** `query_plan_remove_unused_columns` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** This pass removes input and output columns that no step above needs. Such columns can appear after other rewrites, for example when a filter is pushed into a join condition and the column it used is no longer read. The global mode (`RemoveUnusedColumnsMode::Global`) walks the whole plan once:
  - Going down, each step that supports pruning (`canRemoveUnusedColumns`) reports via `getUnneededColumns` which of its children's columns it does not need.
  - Coming back up, `removeUnusedColumns` prunes each step after its children.

  If the global walk changed something, the local optimizations run again, now with `tryRemoveUnusedColumns` (`RemoveUnusedColumnsMode::Local`) applied to each node as an extra local optimization. The local mode only walks down while something of a child is unneeded, to find the columns a local rewrite left unread.
- **Example:** `Expression(a) → Filter(b > 0, removes b) → Read([a, b, c])`: the read drops `c`, and the intermediate steps drop the outputs that nothing above uses.
- **Conditions:** The pass runs only after the local fixpoint and the optional `removeUnusedSubcolumns` pass. Pruning is supported by `ExpressionStep`, `FilterStep`, `LimitStep`, `ArrayJoinStep`, `JoinStepLogical`, `BuildRuntimeFilterStep` and `ReadFromMergeTree`. Any other step, and any sink, needs all columns of its children. The root keeps all its outputs. The surviving columns must keep their order, and columns may only be appended after them (asserted). The global run counts as one optimization toward `query_plan_max_optimizations_to_apply`, and each local application counts separately.
- **Notes:** `tryRemoveUnusedColumns` is deliberately not in `getOptimizations`; see the comment in `Optimizations.h`. The setting is documented as an expert-level setting for debugging.

### 3.4 Structure of the second pass

`optimizeTreeSecondPass` (`src/Processors/QueryPlan/Optimizations/optimizeTree.cpp`) is not a fixpoint loop like the first pass. It is a fixed sequence of whole-plan traversals, each running one or a few rewrites, mostly with `traverseQueryPlan` (pre-order `on_enter`, post-order `on_leave`). A few are hand-written DFS loops that call a stack-based rewrite at every step. A rewrite that needs the plan cleaned up again does not loop back. It calls the local helper `rerun_filter_push_down`, which is a single traversal that re-merges and re-pushes filters at each node until nothing changes, then splits filters. The order of the traversals is what makes it work: join kinds are fixed before index analysis, index analysis runs before join reordering (so reordering sees row estimates from the primary key), runtime filters are added after reordering, PREWHERE is chosen only after all filters have been pushed down, and joins stay `JoinStepLogical` until `convertLogicalJoinToPhysical` near the end. Unlike the first pass, the second pass runs even when `query_plan_enable_optimizations = 0`. Most rewrites are switched off then because their `QueryPlanOptimizationSettings` member is ANDed with that setting, but a few are not (see "Enabled by" below). The `query_plan_max_optimizations_to_apply` limit does not apply to any step described here.

### 3.5 Index of second-pass steps

| # | Step | Enabled by |
|---|---|---|
| [P2.1](#p21-convertouterjointoinnerjointransitively) | `convertOuterJoinToInnerJoinTransitively` | `query_plan_convert_outer_join_to_inner_join_transitively` (default `true`) AND `query_plan_convert_outer_join_to_inner_join` (default `true`) AND … |
| [P2.2](#p22-rerun_filter_push_down-after-the-outer-to-inner-conversion) | `rerun_filter_push_down` (after the outer-to-inner conversion) | runs only when step P2.1 converted at least one join. |
| [P2.3](#p23-trypropagatepredicateacrossequijoin) | `tryPropagatePredicateAcrossEquiJoin` | `query_plan_propagate_predicate_across_join` (default `true`) AND `query_plan_enable_optimizations` AND the internal `query_plan_optimize_primary_key` (true, except in th … |
| [P2.4](#p24-optimizeprimarykeyconditionandlimit) | `optimizePrimaryKeyConditionAndLimit` | the internal `QueryPlanOptimizationSettings::query_plan_optimize_primary_key` (always `true`, except in the probe plan of automatic parallel replicas, which reuses the in … |
| [P2.5](#p25-updatequeryconditioncache) | `updateQueryConditionCache` | `use_query_condition_cache` (default `true`). |
| [P2.6](#p26-processandoptimizetextindexfunctions-steps-above-the-read) | `processAndOptimizeTextIndexFunctions` (steps above the read) | always for reads with a text index. |
| [P2.7](#p27-materializequeryplanreferences) | `materializeQueryPlanReferences` | runs only when the derived `correlated_subqueries_use_in_memory_buffer` member is `false`. |
| [P2.8](#p28-optimizeunusedcommonsubplans-materialization-path) | `optimizeUnusedCommonSubplans` (materialization path) | same as step P2.7 |
| [P2.9](#p29-setaggregationhashtablecachekeys) | `setAggregationHashTableCacheKeys` | `collect_hash_table_stats_during_aggregation` (default `true`) |
| [P2.10](#p210-optimizejoinlogical-join-reordering-and-side-selection) | `optimizeJoinLogical` (join reordering and side selection) | `query_plan_optimize_join_order_limit` (default `10`, maximum `64`; `0` disables reordering and swapping). |
| [P2.11](#p211-optimizejoinlegacy) | `optimizeJoinLegacy` | always (same traversal as step P2.10). |
| [P2.12](#p212-usememorybufferforcommonsubplanresult) | `useMemoryBufferForCommonSubplanResult` | effectively the derived `correlated_subqueries_use_in_memory_buffer` member (see step P2.7; on with defaults). |
| [P2.13](#p213-markjoininputssortedbykey) | `markJoinInputsSortedByKey` | always |
| [P2.14](#p214-tryaddjoinruntimefilter) | `tryAddJoinRuntimeFilter` | `enable_join_runtime_filters` (default `true`) AND `query_plan_enable_optimizations`, and only when the thread has a query context |
| [P2.15](#p215-optimizeunusedcommonsubplans-in-memory-buffer-path) | `optimizeUnusedCommonSubplans` (in-memory buffer path) | the derived `correlated_subqueries_use_in_memory_buffer` member (on with defaults) |
| [P2.16](#p216-removeunusedcolumns-global-after-runtime-filters) | `removeUnusedColumns` (global, after runtime filters) | `query_plan_remove_unused_columns` (default `true`) AND `query_plan_enable_optimizations`, and only when step P2.14 added a filter |
| [P2.17](#p217-rerun_filter_push_down-after-runtime-filters-or-predicate-propagation) | `rerun_filter_push_down` (after runtime filters or predicate propagation) | runs if step P2.14 added a runtime filter or step P2.3 propagated a predicate. |
| [P2.18](#p218-collectappliedjoinruntimefilters) | `collectAppliedJoinRuntimeFilters` | a runtime filter was added AND (`enable_join_runtime_filters_index_analysis` (default `true`) OR `enable_join_seal_gated_reading` (default `false`, experimental)) |
| [P2.19](#p219-disabletopkqueryconditioncacheundernondeterministicfilters) | `disableTopKQueryConditionCacheUnderNonDeterministicFilters` | a runtime filter was added AND `use_query_condition_cache` (default `true`) |
| [P2.20](#p220-applyparallelreplicas) | `applyParallelReplicas` | the derived `enable_parallel_replicas` member: `enable_parallel_replicas` (alias of `allow_experimental_parallel_reading_from_replicas`, default `0`) set, with read-tasks … |
| [P2.21](#p221-processandoptimizetextindexfunctions-read-filters-direct-read) | `processAndOptimizeTextIndexFunctions` (read filters, direct read) | as step P2.6. |
| [P2.22](#p222-optimizeprewhere) | `optimizePrewhere` | `optimize_move_to_prewhere` (default `true`) AND `query_plan_enable_optimizations`. |
| [P2.23](#p223-optimizelazymaterialization3-lazy-materialization-over-joins) | `optimizeLazyMaterialization3` (lazy materialization over joins) | `query_plan_optimize_lazy_materialization` (default `true`) AND `query_plan_lazy_materialization_for_join` (default `true`) AND NOT the derived `enable_parallel_replicas` … |
| [P2.24](#p224-optimizereadinorder) | `optimizeReadInOrder` | `optimize_read_in_order` (default `true`) AND `query_plan_enable_optimizations` AND the local `make_distributed_plan` flag off (`make_distributed_plan` set and no exchang … |
| [P2.25](#p225-optimizedistinctinorder) | `optimizeDistinctInOrder` | `optimize_distinct_in_order` (default `true`) AND `query_plan_enable_optimizations` AND the local `make_distributed_plan` flag off |
| [P2.26](#p226-trymakedistributedjoin-trymakedistributedaggregation-trymakedistributedsorting-trymakedistributedread) | `tryMakeDistributedJoin`, `tryMakeDistributedAggregation`, `tryMakeDistributedSorting`, `tryMakeDistributedRead` | `make_distributed_plan` (default `false`, beta) AND NOT `enable_cascades_optimizer` (default `false`, experimental) AND no logical exchange in the plan yet (the transform … |
| [P2.27](#p227-convertlogicaljointophysical-join-algorithm-selection) | `convertLogicalJoinToPhysical` (join algorithm selection) | always, except with `make_distributed_plan` (each worker converts its own fragment) or `EXPLAIN PLAN keep_logical_steps = 1` |
| [P2.28](#p228-lowerarrayjoinfunctions) | `lowerArrayJoinFunctions` | `query_plan_lower_array_join_function` (default `true`) AND NOT `legacy_array_join_function_nondeterministic_evaluation` (default `false`). |
| [P2.29](#p229-trymergeexpressions--trymergefilters-after-join-runtime-filters) | `tryMergeExpressions` / `tryMergeFilters` after join runtime filters | always, but only if join runtime filters were added earlier in the pass (`join_runtime_filters_were_added`, i.e. |
| [P2.30](#p230-optimizejoinlazyindexing) | `optimizeJoinLazyIndexing` | `query_plan_min_columns_for_join_lazy_indexing` (default `3`; `0` disables it). |
| [P2.31](#p231-cascadesoptimizeroptimize) | `CascadesOptimizer::optimize` | `enable_cascades_optimizer` (default `0`, experimental) together with `make_distributed_plan` (default `0`, beta) |
| [P2.32](#p232-optimizeuseaggregateprojections) | `optimizeUseAggregateProjections` | `optimize_use_projections` (default `1`; alias `allow_experimental_projection_optimization`). |
| [P2.33](#p233-optimizetrivialcountfromtextindex) | `optimizeTrivialCountFromTextIndex` | `query_plan_optimize_count_from_text_index` (default `1`), together with `query_plan_direct_read_from_text_index` (default `1`), `use_skip_indexes` (default `1`) and … |
| [P2.34](#p234-optimizeaggregationongpu) | `optimizeAggregationOnGPU` | `allow_experimental_gpu_aggregation` (default `0`, experimental) |
| [P2.35](#p235-optimizeaggregationinorder-before-projections) | `optimizeAggregationInOrder` (before projections) | `optimize_aggregation_in_order` (default `0`), requires `query_plan_enable_optimizations`; not under `make_distributed_plan` |
| [P2.36](#p236-optimizeusenormalprojections) | `optimizeUseNormalProjections` | `optimize_use_projections` (default `1`); off for `make_distributed_plan` |
| [P2.37](#p237-optimizeaggregationinorder) | `optimizeAggregationInOrder` | `optimize_aggregation_in_order` (default `0`), requires `query_plan_enable_optimizations`; not under `make_distributed_plan` |
| [P2.38](#p238-optimizeaggregationperpartition) | `optimizeAggregationPerPartition` | `allow_aggregate_partitions_independently` (default `1`), requires `query_plan_enable_optimizations`. |
| [P2.39](#p239-optimizelimitbyperpartition) | `optimizeLimitByPerPartition` | `allow_limit_by_partitions_independently` (default `1`), requires `query_plan_enable_optimizations` |
| [P2.40](#p240-optimizedistinctperpartition) | `optimizeDistinctPerPartition` | `allow_distinct_partitions_independently` (default `1`), requires `query_plan_enable_optimizations`. |
| [P2.41](#p241-optimizecreatingsetperpartition) | `optimizeCreatingSetPerPartition` | `allow_creating_set_partitions_independently` (default `1`), requires `query_plan_enable_optimizations` |
| [P2.42](#p242-optimizereadinorder) | `optimizeReadInOrder` | `optimize_read_in_order` (default `1`), requires `query_plan_enable_optimizations`. |
| [P2.43](#p243-optimizewindowperpartition) | `optimizeWindowPerPartition` | `allow_window_partitions_independently` (default `1`), requires `query_plan_enable_optimizations`. |
| [P2.44](#p244-optimizedistinctinorder) | `optimizeDistinctInOrder` | `optimize_distinct_in_order` (default `1`), requires `query_plan_enable_optimizations`; skipped when Cascades is active |
| [P2.45](#p245-optimizelimitbyinorder) | `optimizeLimitByInOrder` | `optimize_limit_by_in_order` (default `1`), requires `query_plan_enable_optimizations` |
| [P2.46](#p246-pushlimitbyintosort) | `pushLimitByIntoSort` | `query_plan_push_limit_by_into_sort` (default `1`), requires `query_plan_enable_optimizations`. |
| [P2.47](#p247-installtopkdynamicfilter) | `installTopKDynamicFilter` | always. |
| [P2.48](#p248-expansion-of-readfromlocalparallelreplicastep--readfromtimeseriesstep) | Expansion of `ReadFromLocalParallelReplicaStep` / `ReadFromTimeSeriesStep` | always, when such steps exist. |
| [P2.49](#p249-tryremoveredundantsorting-re-run) | `tryRemoveRedundantSorting` (re-run) | `query_plan_remove_redundant_sorting` (default `1`), requires `query_plan_enable_optimizations` |
| [P2.50](#p250-optimizeexchanges) | `optimizeExchanges` | `distributed_plan_optimize_exchanges` (default `1`) with `make_distributed_plan` (default `0`, beta) |
| [P2.51](#p251-materializeconstantsforsetoperationbranches) | `materializeConstantsForSetOperationBranches` | always under `make_distributed_plan`, if the plan contains a `LogicalExchangeStep` |
| [P2.52](#p252-optimizevectorsearchwithvectorindexsecondpass) | `optimizeVectorSearchWithVectorIndexSecondPass` | `query_plan_try_use_vector_search` (default `1`), requires `query_plan_enable_optimizations`. |
| [P2.53](#p253-optimizevectorsearchwithquantizedcodes) | `optimizeVectorSearchWithQuantizedCodes` | `query_plan_try_use_vector_search` (default `1`) and `vector_search_use_quantized_codes` (default `0`). |
| [P2.54](#p254-optimizelazymaterialization2) | `optimizeLazyMaterialization2` | `query_plan_optimize_lazy_materialization` (default `1`), with the limit `query_plan_max_limit_for_lazy_materialization` (default `10000`). |
| [P2.55](#p255-optimizelazyfinal) | `optimizeLazyFinal` | `query_plan_optimize_lazy_final` (default `0`); not under `make_distributed_plan`. |
| [P2.56](#p256-trymergeexpressions-final-merge) | `tryMergeExpressions` (final merge) | `query_plan_merge_expressions` (default `1`) and `query_plan_enable_optimizations` (default `1`) |
| [P2.57](#p257-updatequeryconditioncache-re-walk) | `updateQueryConditionCache` (re-walk) | `use_query_condition_cache` (default `1`), here only if join runtime filters were added, predicates were propagated across joins, or lazy materialization was applied |
| [P2.58](#p258-force_optimize_projection--force_optimize_projection_name-check) | `force_optimize_projection` / `force_optimize_projection_name` check | `force_optimize_projection` (default `0`) or `force_optimize_projection_name` (default `''`), both only with `optimize_use_projections = 1` |
| [P2.59](#p259-optimizewindowbylayers) | `optimizeWindowByLayers` | `optimize_read_in_order` (default `1`), requires `query_plan_enable_optimizations`; not under `make_distributed_plan` |
| [P2.60](#p260-applyorder) | `applyOrder` | always. |
| [P2.61](#p261-optimizelimitforaggregationinorder) | `optimizeLimitForAggregationInOrder` | `optimize_aggregation_in_order_limit` (default `1`), requires `query_plan_enable_optimizations`. |
| [P2.62](#p262-applystreamdisjointness) | `applyStreamDisjointness` | always. |
| [P2.63](#p263-optimizemultiwaymergejoin) | `optimizeMultiwayMergeJoin` | `query_plan_join_multiway_merge` (default `0`, experimental); not under `make_distributed_plan` |
| [P2.64](#p264-optimizejoinbyshards) | `optimizeJoinByShards` | `query_plan_join_shard_by_pk_ranges` (default `1`) |
| [P2.65](#p265-optimizejoinbypartitions) | `optimizeJoinByPartitions` | `query_plan_join_shard_by_partitions` (default `0`, experimental) |
| [P2.66](#p266-marksealgatedreading) | `markSealGatedReading` | `enable_join_seal_gated_reading` (default `0`, experimental). |
| [P2.67](#p267-optimizeparallelfullsortingmergejoin) | `optimizeParallelFullSortingMergeJoin` | `join_algorithm` containing `parallel_full_sorting_merge` and actually selected (default `'direct,hash,inequality'`, so off). |
| [P2.68](#p268-disablespreadingsmallreadunderfullsorting) | `disableSpreadingSmallReadUnderFullSorting` | always |
| [P2.69](#p269-applygroupbytopkofinitiator) | `applyGroupByTopKOfInitiator` | `enable_group_by_top_k_optimization` (default `1`), requires `query_plan_enable_optimizations`. |
| [P2.70](#p270-tryoptimizegroupbytopk) | `tryOptimizeGroupByTopK` | `enable_group_by_top_k_optimization` (default `1`), requires `query_plan_enable_optimizations`. |
| [P2.71](#p271-trypushhavingprefilterintoaggregation) | `tryPushHavingPrefilterIntoAggregation` | `query_plan_aggregation_having_prefilter` (default `1`), requires `query_plan_enable_optimizations` |
| [P2.72](#p272-considerenablingparallelreplicas) | `considerEnablingParallelReplicas` | `automatic_parallel_replicas_mode` (default `0`; `1` = switch, `2` = only collect statistics). |
| [P2.73](#p273-optimizeaggregationinorderlayers) | `optimizeAggregationInOrderLayers` | `optimize_aggregation_in_order` (default `0`), requires `query_plan_enable_optimizations`; not under `make_distributed_plan` |
| [P2.74](#p274-useshufflefororderbyrand) | `useShuffleForOrderByRand` | `query_plan_use_shuffle_for_order_by_rand` (default `1`), requires `query_plan_enable_optimizations`; not under `make_distributed_plan` |
| [P2.75](#p275-useconcatforreadinorderofsinglepart) | `useConcatForReadInOrderOfSinglePart` | always for executable plans: not under `make_distributed_plan`, and not in the automatic parallel replicas probe plan (`query_plan_optimize_primary_key` is internal and o … |
| [P2.76](#p276-disablecompilationoveratmostonerow) | `disableCompilationOverAtMostOneRow` | always. |
| [P2.77](#p277-allowreadingshardsfromseveralreplicas) | `allowReadingShardsFromSeveralReplicas` | always. |
| [P2.78](#p278-removesetsofalwaysfalsescope) | `removeSetsOfAlwaysFalseScope` | always. |
| [P2.79](#p279-addplansforsets) | `addPlansForSets` | always (`build_sets`, internal, default true); not under `make_distributed_plan`, where the initiator builds the sets and ships their values |
| [P2.80](#p280-resolvematerializingctes) | `resolveMaterializingCTEs` | always (`materialize_ctes`, internal, default true); not under `make_distributed_plan`. |

### 3.6 Second-pass steps

#### P2.1. `convertOuterJoinToInnerJoinTransitively`
- **Source:** `src/Processors/QueryPlan/Optimizations/convertOuterJoinToInnerJoinTransitively.cpp`
- **Enabled by:** `query_plan_convert_outer_join_to_inner_join_transitively` (default `true`) AND `query_plan_convert_outer_join_to_inner_join` (default `true`) AND `query_plan_enable_optimizations`
- **Rewrite:** One top-down walk carries a set of "null-rejected" columns (columns that a `Filter` predicate or an enclosing join's `ON` condition rejects when they are NULL or default). It remaps the set through `Expression`/`Filter` steps and passes it through `Aggregating` (grouping keys only), `Window` (`PARTITION BY` only), `LimitBy`, `Sorting`/`Distinct` without a limit, `ArrayJoin`, `Union` and the set-building steps. At each `JoinStepLogical` it turns `LEFT`/`RIGHT` into `INNER`, and `FULL` into `LEFT`/`RIGHT`/`INNER`, when the rows that would be null-extended cannot survive above. Unlike the first-pass local rule `tryConvertOuterJoinToInnerJoin`, which sees only the filter directly above the join, the rejecting filter can be several steps higher, or can be the `ON` clause of an outer join.
- **Example:** `SELECT ... FROM a LEFT JOIN b ON a.k = b.k JOIN c ON b.x = c.x`: the inner join on `b.x` rejects the padded `b` rows, so `a LEFT JOIN b` becomes `a INNER JOIN b`.
- **Conditions:** `ALL` strictness only; not when one input is a `JoinStepLogicalLookup` with a prepared `Join` storage; not when a non-deterministic function above reads a constant of the padded side; filters or expressions with stateful or non-deterministic functions clear the set; `ASOF` clears the right set.
- **Notes:** Runs first because join reordering and index analysis read the join kinds it rewrites. If anything changed, `rerun_filter_push_down(false)` (step P2.2) runs right after it, so filters can now move below the converted joins.

#### P2.2. `rerun_filter_push_down` (after the outer-to-inner conversion)
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeTree.cpp` (lambda). It calls `tryMergeExpressions` (`mergeExpressions.cpp`), `tryMergeFilters`, `tryPushDownFilter` (`filterPushDown.cpp`, which also does the partial disjunction push-down of `partialJoinFilterPushDown.cpp`) and `trySplitFilter` (`splitFilter.cpp`).
- **Enabled by:** runs only when step P2.1 converted at least one join. Each rewrite inside it is gated by its own setting: `query_plan_merge_expressions`, `query_plan_merge_filters`, `query_plan_filter_push_down`, `query_plan_split_filter` (all default `true`, all ANDed with `query_plan_enable_optimizations`).
- **Rewrite:** At each node (pre-order) it repeats merge-expressions, merge-filters and push-down-filter until none of them changes anything. Then, if the node is a `FilterStep`, it splits the filter into a minimal `Filter` plus an `Expression` (`trySplitFilter`), so that expressions merged into the filter are not computed for rows the filter drops. Inside `tryPushDownFilter`, `use_join_disjunctions_push_down` (default `true`) also derives one-side partial predicates from `OR`s that span both join inputs (`(n1.a='X' AND n2.a='Y') OR (n1.a='Y' AND n2.a='X')` gives `n1.a IN ('X','Y')` for `n1`) and adds them with `addFilterOnTop`.
- **Example:** `Filter(b.y > 0) -> Join(LEFT -> INNER)` becomes `Join(INNER) -> [..., Filter(b.y > 0) -> Read b]`.
- **Conditions:** Same as the first-pass rewrites it reuses. A disjunction is pushed down at most once per join (`isDisjunctionsOptimizationApplied`).
- **Notes:** `trySplitFilter` can also extract a logical join's single-side `ON` conditions into `Join filter` steps (`trySplitJoin`), but the rerun calls it only on `FilterStep` nodes, so that branch is never reached from here. The same helper runs again as step P2.17.

#### P2.3. `tryPropagatePredicateAcrossEquiJoin`
- **Source:** `src/Processors/QueryPlan/Optimizations/propagatePredicateAcrossEquiJoin.cpp`
- **Enabled by:** `query_plan_propagate_predicate_across_join` (default `true`) AND `query_plan_enable_optimizations` AND the internal `query_plan_optimize_primary_key` (true, except in the probe plan of automatic parallel replicas)
- **Rewrite:** Post-order over `JoinStepLogical`. It finds the `Filter` below one join input (through an `Expression`/`Filter` chain only) and keeps the conjuncts that compare a key column with a constant, or test it with `IN` against a constant set. It substitutes the equi-join key of the other side and adds the copy as a new `Filter` ("Propagated equi-join filter") on top of the other input, so that input's primary key or data skipping can use it.
- **Example:** `SELECT ... FROM l JOIN r ON l.k = r.k WHERE l.k BETWEEN 10 AND 20` adds `Filter(r.k BETWEEN 10 AND 20)` above `Read r` when `k` is in the primary key of `r`.
- **Conditions:** Strictness `ALL`/`ANY`/`SEMI`/`RightAny`; kind `INNER` (both directions), `LEFT` (left to right only) or `RIGHT` (right to left only); not `FULL`/`PASTE`. Key pairs must be `=` or `<=>` with identical types. The target read must be a `MergeTree` with the substituted column in its primary key (and `use_primary_key = 1`), or a source whose `canSkipDataByFilterOn` accepts the column. The atom must be deterministic and must not throw on rows of the target, and conjuncts the target already has are dropped.
- **Notes:** Runs before index analysis, so the copies take part in it, and before runtime filters, which would hide the source filter. If anything was propagated, step P2.17 re-runs the filter push-down.

#### P2.4. `optimizePrimaryKeyConditionAndLimit`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizePrimaryKeyConditionAndLimit.cpp`
- **Enabled by:** the internal `QueryPlanOptimizationSettings::query_plan_optimize_primary_key` (always `true`, except in the probe plan of automatic parallel replicas, which reuses the index analysis of the single-node plan). There is no user setting.
- **Rewrite:** For every `SourceStepWithFilterBase` (`ReadFromMergeTree`, object storage, and others), it walks up the stack. It adds the row policy, the existing `PREWHERE`, every `Filter` it meets (composed through the `Expression` and `ArrayJoin` DAGs in between so names resolve to physical columns), the element filter of a fused `ArrayJoin`, and `ObjectFilterStep` to the source with `addFilter`. A `LimitStep` gives `setLimit` (and `setNoRowsNeeded` for `LIMIT 0`). It then calls `applyFilters`, which runs primary key, partition and skip index analysis.
- **Example:** `Filter(a = 5) -> Expression(rename) -> ReadFromMergeTree`: the read receives `a = 5` and selects only matching granules. `Limit 10 -> ReadFromMergeTree` tells the read it needs at most 10 rows.
- **Conditions:** The walk stops at any other step, at an `Expression` containing `arrayJoin`, and at row-dependent (stateful) functions in the filters or below them. A limit counts only when there is no `ArrayJoin` below it.
- **Notes:** This is the second-pass DFS that also drives steps P2.5 and P2.6 at every node. Its estimates (`RowEstimateSource::PrimaryIndex`) are what join reordering (step P2.10) uses when no column statistics exist.

#### P2.5. `updateQueryConditionCache`
- **Source:** `src/Processors/QueryPlan/Optimizations/updateQueryConditionCache.cpp`
- **Enabled by:** `use_query_condition_cache` (default `true`). It is not ANDed with `query_plan_enable_optimizations`. `use_query_condition_cache_for_top_k` (default `true`) and `use_query_condition_cache_for_time_conditions` (default `false`, experimental) refine it.
- **Rewrite:** Not a plan rewrite. For a `ReadFromMergeTree`, it tags the `FilterStep` above the read with the hash of the condition analyzed in step P2.4 (`setConditionForQueryConditionCache`). At execution, that filter records the granules that matched no rows. The hash is salted with the TopK plan for `ORDER BY ... LIMIT` reads. A condition that is non-deterministic only through folded current-time constants is replaced by a grid-rounded, stronger condition. For a `Memory` table, the source side is prepared instead.
- **Example:** `WHERE status = 'error'` on a `MergeTree` table: the filter writes "no match" mark ranges to the query condition cache, and the next run skips those granules.
- **Conditions:** The filter DAG has a single output; the read is not `FINAL`; the filter does not depend on non-deterministic virtual columns; the tagged filter is a conjunction of the conditions collected at index analysis; a non-deterministic filter (for example a runtime filter) in the stack of a TopK read disables tagging.

#### P2.6. `processAndOptimizeTextIndexFunctions` (steps above the read)
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeDirectReadFromTextIndex.cpp`
- **Enabled by:** always for reads with a text index. Direct read additionally needs `query_plan_direct_read_from_text_index` (default `true`) AND `use_skip_indexes` (default `true`).
- **Rewrite:** Called with `rewrite_read_filters = false`. For each `ReadFromMergeTree` with text indexes, it rewrites the text-search functions (`hasToken`, `hasAllTokens`, `hasAnyTokens`, ...) in the `Expression`/`Filter` steps above the read's own filters. It applies the index's tokenizer and preprocessor to the arguments (`hasAllTokens(s, 'a b')` becomes `hasAllTokens(lower(s), ['a','b'], 'splitByNonAlpha')`), so that evaluating them row by row gives the same result as reading the index. It walks through row-preserving steps (`Sorting`, `Limit`, `Distinct`, `Window`, ...) and stops at steps that change the columns.
- **Example:** `SELECT hasToken(text, 'Error') FROM t ORDER BY ts LIMIT 10`: the `SELECT`-list expression above the sort is rewritten to the preprocessed form.
- **Conditions:** The read's own `PREWHERE` and the filters directly above it are left alone here. They are rewritten in step P2.21, after `applyParallelReplicas`, because a read shipped to replicas is rewritten by the replicas.

#### P2.7. `materializeQueryPlanReferences`
- **Source:** `src/Processors/QueryPlan/Optimizations/materializeQueryPlanReferences.cpp`
- **Enabled by:** runs only when the derived `correlated_subqueries_use_in_memory_buffer` member is `false`. That member is `correlated_subqueries_use_in_memory_buffer` (default `true`) AND `correlated_subqueries_default_join_kind = 'right'` (default `right`) AND NOT `make_distributed_plan`. With defaults this step does not run.
- **Rewrite:** Each `CommonSubplanReferenceStep` (a second use of a decorrelated subquery's input) is replaced by a clone of the referenced subplan, topped with a projection of the used columns. `IN` sets inside the cloned fragment are taken out first. If any were taken out, a single `DelayedCreatingSetsStep` is added above the plan root, so every set has exactly one builder that dominates every copy.
- **Example:** A correlated `EXISTS (SELECT ... WHERE inner.k = outer.k)` decorrelated with the outer input used twice: the reference becomes a full copy of the outer input plan.
- **Notes:** Runs before join optimization, so the clones take part in reordering and runtime filters.

#### P2.8. `optimizeUnusedCommonSubplans` (materialization path)
- **Source:** `src/Processors/QueryPlan/Optimizations/materializeQueryPlanReferences.cpp`
- **Enabled by:** same as step P2.7
- **Rewrite:** Removes every `CommonSubplanStep` marker (whole chains of them, which decorrelation can stack) by splicing its child into its place, because after step P2.7 no references are left.
- **Example:** `CommonSubplanStep -> Expression -> Read` becomes `Expression -> Read`.

#### P2.9. `setAggregationHashTableCacheKeys`
- **Source:** `src/Processors/QueryPlan/Optimizations/calculateHashTableCacheKeys.cpp`
- **Enabled by:** `collect_hash_table_stats_during_aggregation` (default `true`)
- **Rewrite:** Not a structural rewrite. For every `AggregatingStep` that has `GROUP BY` keys (or can use the radix-partitioned `uniqExact`) and a non-zero `max_entries_for_hash_table_stats`, it hashes the input subtree and stamps the result as the key under which hash table size statistics are stored and read for preallocation. The `GROUP BY` caps and the limit of the adaptive top-K pruning are mixed into the key.
- **Conditions:** A subtree that cannot be serialized is skipped with a trace message. Must run before step P2.14: runtime filters put a random constant into the probe-side filter, which would change the hash on every run.

#### P2.10. `optimizeJoinLogical` (join reordering and side selection)
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeJoin.cpp`, `joinOrder.cpp`, `joinOrderGreedy.cpp`, `joinOrderDPSize.cpp`, `joinOrderDPSub.cpp`, `joinOrderDPHyp.cpp`, `joinOrderDP.cpp`, `conflictDetector.cpp`, `RelationStatisticsEstimator.cpp`
- **Enabled by:** `query_plan_optimize_join_order_limit` (default `10`, maximum `64`; `0` disables reordering and swapping). It is tuned by `query_plan_optimize_join_order_algorithm` (default `'dpsub,greedy'`, beta; an empty value means `greedy`), `query_plan_optimize_join_order_conflict_detector` (default `'c'`, beta), `query_plan_join_order_use_interesting_orders` (default `true`, beta), `enable_join_transitive_predicates` (default `true`, beta), `query_plan_optimize_join_order_max_searched_plans` (default `100000`, experimental), `query_plan_optimize_join_order_randomize` (default `0`, experimental, for testing) and `query_plan_join_swap_table` (default `'auto'`). It is not gated by `query_plan_enable_optimizations`.
- **Rewrite:** Pre-order, at the topmost not-yet-optimized `JoinStepLogical`. `buildQueryGraph` flattens the subtree of inner/cross joins (through expressions when `query_plan_merge_expression_into_join` is on), up to `query_plan_optimize_join_order_limit` relations, into a query graph. Each relation gets a `RelationStats` estimate from `estimateReadRowsCount`: column statistics when `use_statistics` is on, else selected granules from the index analysis of step P2.4, data lake metadata, exact counts for `Memory` and similar storages, or, with `use_hash_table_stats_for_join_reordering` (default `true`), the smaller row count measured by an earlier run's hash table. `optimizeJoinOrder` then tries the algorithms in the configured order and uses the first one that returns a plan. The resulting tree is rebuilt as new `JoinStepLogical` steps with recomputed join expressions, and a converting `Expression` is added on top if the header changed.
  - `greedy`: repeatedly joins the cheapest pair of components, preferring equi-connected pairs over cross products. It always succeeds.
  - `dpsize`: dynamic programming over component sizes. Inner joins only. Bounded by `max_searched_plans`.
  - `dpsub`: subset-enumeration dynamic programming over at most `DPSUB_MAX_RELATIONS = 12` relations, on native bit masks. With a conflict detector (CD-A, or the correct and complete CD-C) it can also reorder `LEFT`/`RIGHT`/`FULL` and semi/anti joins. With interesting orders it chooses, by cost, between hash join and `full_sorting_merge` (possibly sharded by primary key ranges, `query_plan_join_shard_by_pk_ranges`), keeps the cheapest plan for each sort order, and records the chosen algorithm as `planned_algorithm`. It declines a disconnected graph or more than 12 relations, which then go to the next algorithm.
  - `dphyp`: DPhyp of Moerkotte and Neumann ("Dynamic Programming Strikes Back"). It enumerates only connected subgraph and complement pairs over hyperedges, with synthetic edges from column equivalence classes. Inner joins only, bounded by `max_searched_plans`, no cross products.
  - The cost is the sum of the estimated output rows of all joins (`computeJoinCost`); DPsub with interesting orders adds hash build/probe and sort-merge per-row costs. Selectivity comes from NDVs in column statistics. With `enable_join_transitive_predicates`, column equivalence classes connect transitively joined tables, and `cleanupJoinPredicates` adds or drops the implied predicates afterwards.
  - At each emitted join, the smaller estimated side becomes the right (build) side unless `query_plan_join_swap_table` pins it (`true` or `false`), the join is a merge join, or one side is a prepared-storage lookup (which is always put on the right). This is where `query_plan_join_swap_table` acts for analyzer plans.
- **Example:** `SELECT ... FROM big b JOIN mid m ON b.m_id = m.id JOIN small s ON m.s_id = s.id` can become `(m JOIN s) JOIN b`, with `b` on the probe side and the smaller intermediate result building the hash table.
- **Conditions:** Strictness `ALL`, or a swap-only strictness (`ANY`/`SEMI`/`ANTI`); locality unspecified; not `PASTE`; no residual filter. Swap-only strictnesses, `FULL` joins and set-operation joins are limited to a graph of size 2 (swap only), unless DPsub with a conflict detector leads the algorithm list and the flattened graph has at most 12 relations, in which case semi/anti/`FULL` joins are fully reordered. Skipped if two relations of the graph have overlapping column names. A graph that only the conflict detector can describe must be planned by `dpsub`, otherwise an exception is thrown.
- **Notes:** `JoinStepLogicalLookup` inputs (dictionary or `Join` engine) are optimized first. Hash table cache keys for the rebuilt joins are derived (`deriveCacheKeysForNewJoin`) so that the statistics from earlier runs stay usable after reordering.

#### P2.11. `optimizeJoinLegacy`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeJoin.cpp`
- **Enabled by:** always (same traversal as step P2.10). It does not read `query_plan_join_swap_table`. It reads the member `JoinStep::swap_join_tables`.
- **Rewrite:** For a physical `JoinStep` with a `FillRightFirst` algorithm that supports cloning, it swaps the two inputs (`TableJoin::swapSides` and a cloned `IJoin`, `swap_streams = true`) if `swap_join_tables` says so. If `swap_join_tables` is unset, it swaps when the left side's `estimateReadRowsCount` is smaller than the right side's.
- **Example:** `JoinStep(big, small)` would become `JoinStep(small, big)` with swapped streams.
- **Conditions:** `INNER` join (any kind for `HashJoin`); `ALL` strictness; no `USING`. Skipped if the swapped algorithm's output would lose a column needed above.
- **Notes:** Effectively a no-op on master. Physical `JoinStep` exists at this point only in plans built by the old `InterpreterSelectQuery` (the analyzer produces `JoinStepLogical`). `swap_join_tables` is declared as `std::optional<bool> swap_join_tables = false` in `JoinStep.h`, and nothing in `src/` assigns it, so `need_swap` is never set.

#### P2.12. `useMemoryBufferForCommonSubplanResult`
- **Source:** `src/Processors/QueryPlan/Optimizations/useMemoryBufferForCommonSubplanResult.cpp`
- **Enabled by:** effectively the derived `correlated_subqueries_use_in_memory_buffer` member (see step P2.7; on with defaults). The function itself is called unconditionally, but on the materialization path step P2.7 has already removed all references.
- **Rewrite:** Each `CommonSubplanReferenceStep` becomes a `ReadFromCommonBufferStep`, and the referenced `CommonSubplanStep` becomes a `SaveSubqueryResultToBufferStep` that writes the used columns into a shared `ChunkBuffer`. The decorrelated subquery input is then computed once and read again from memory instead of being recomputed.
- **Example:** `RIGHT JOIN` with the subquery input on the right side and `CommonSubplanReference` on the left: the left side reads the buffer that the right side fills.
- **Notes:** Runs after step P2.10 in the same pre-order visit, so the reference is turned into a buffer read only after the join above it has been reordered.

#### P2.13. `markJoinInputsSortedByKey`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeJoin.cpp`
- **Enabled by:** always
- **Rewrite:** Marks a `JoinStepLogical` with `setInputsSortedByKey(true)` when, for some equi-condition `l.c = r.c` on plain input columns, both inputs could be read in the order of that column from `MergeTree` (`getInputOrderIfReadInOrderIsUseful`, a filter may fix leading key columns). The flag becomes `JoinAlgorithmParams::inputs_sorted_by_join_key`, which keeps the hash join from building its row-store payload, because the probe reads the build side in order anyway.
- **Example:** `t1 JOIN t2 ON t1.id = t2.id` where both tables have `ORDER BY id`.

#### P2.14. `tryAddJoinRuntimeFilter`
- **Source:** `src/Processors/QueryPlan/Optimizations/joinRuntimeFilter.cpp`
- **Enabled by:** `enable_join_runtime_filters` (default `true`) AND `query_plan_enable_optimizations`, and only when the thread has a query context
- **Rewrite:** Post-order over `JoinStepLogical`. `preCalculateKeys` computes the join keys below the join. A `BuildRuntimeFilterStep` is put on the build (right) side for each key: an exact set up to `join_runtime_filter_exact_values_limit` (default `10000`), else a dense bitset for 8- and 16-bit keys or a bloom filter of `join_runtime_bloom_filter_bytes` bytes. A `FilterStep` "Apply runtime join filter" with `__applyFilter(id, key)` is put on the probe side, with the conditions for several keys combined by `and`. For `LEFT ANTI`, it is a `NOT IN` filter (a single tuple filter for several keys) with a NULL bypass. Afterwards, algorithms that cannot use the filter are removed from the join's `join_algorithm` list, leaving only `hash`, and `grace_hash` if it can run.
- **Example:** `SELECT ... FROM facts f JOIN dim d ON f.d_id = d.id WHERE d.region = 'EU'` gives `Filter(__applyFilter(rf, f.d_id)) -> Read facts` on the probe side and `BuildRuntimeFilter(d.id)` on the build side.
- **Conditions:** `INNER` with `ALL`/`ANY`/`ASOF`, `LEFT`/`RIGHT` with `SEMI`/`ANTI`, or `RIGHT` with `ALL`/`ANY`. Locality unspecified or local. At least one equi key. The right input is not a prepared-storage lookup and neither header is empty. `join_algorithm` contains `hash` (or a runnable `grace_hash`). The join was not planned as `full_sorting_merge`, and `inequality` is not preferred. For `ASOF`, `hash` must be the algorithm that would be chosen. No duplicated build-key names. For `LEFT ANTI`, all conditions must be left-to-right equalities. The key types have a common supertype. The estimated probe side has more than `join_runtime_filter_min_probe_rows` rows (default `1000`); this decision is stored on the step.
- **Notes:** Steps 16 to 19 run only if at least one filter was added.

#### P2.15. `optimizeUnusedCommonSubplans` (in-memory buffer path)
- **Source:** `src/Processors/QueryPlan/Optimizations/materializeQueryPlanReferences.cpp`
- **Enabled by:** the derived `correlated_subqueries_use_in_memory_buffer` member (on with defaults)
- **Rewrite:** Splices out any `CommonSubplanStep` that is still in the plan, which happens when every reference to it was removed by an optimization (for example an unused join with a decorrelated subquery was removed), because only a reference turns it into an executable buffer writer.

#### P2.16. `removeUnusedColumns` (global, after runtime filters)
- **Source:** `src/Processors/QueryPlan/Optimizations/removeUnusedColumns.cpp`
- **Enabled by:** `query_plan_remove_unused_columns` (default `true`) AND `query_plan_enable_optimizations`, and only when step P2.14 added a filter
- **Rewrite:** A top-down pass (`RemoveUnusedColumnsMode::Global`) over the whole plan that drops unused input and output columns of every step. It is needed because `preCalculateKeys` computed expression keys below the join: the join no longer reads the source columns of those keys, which would otherwise be carried as payload.

#### P2.17. `rerun_filter_push_down` (after runtime filters or predicate propagation)
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeTree.cpp` (see step P2.2)
- **Enabled by:** runs if step P2.14 added a runtime filter or step P2.3 propagated a predicate. If runtime filters were added, it is called with `rewrite_regardless_of_settings = true`, so the merge, push-down and split rewrites run even when their settings are off. With only propagated predicates, their individual settings apply.
- **Rewrite:** As in step P2.2: the new `Filter` steps (`__applyFilter` and the propagated conjuncts) are merged with the filters and expressions below them and pushed further down toward the reads, then split.
- **Example:** `Filter(__applyFilter) -> Expression -> Filter(WHERE) -> Read` becomes one filter right above `Read`, ready for step P2.18 and for PREWHERE (step P2.22).

#### P2.18. `collectAppliedJoinRuntimeFilters`
- **Source:** `src/Processors/QueryPlan/Optimizations/joinRuntimeFilter.cpp`
- **Enabled by:** a runtime filter was added AND (`enable_join_runtime_filters_index_analysis` (default `true`) OR `enable_join_seal_gated_reading` (default `false`, experimental))
- **Rewrite:** For each `ReadFromMergeTree` or `ReadFromObjectStorageStep`, it walks up through the `Filter`/`Expression` chain (composing DAGs, as step P2.4 does) and registers the `__applyFilter` conjuncts it finds on the read (`addJoinRuntimeFilterIndexAnalysisOnDataRead`). Once the build side has finished, the read can then prune granules with the filter's key range or set, and with seal-gated reading it waits for the filter before creating read tasks.
- **Conditions:** No row-dependent functions in the read's own filters or in the chain; it stops at `arrayJoin`.

#### P2.19. `disableTopKQueryConditionCacheUnderNonDeterministicFilters`
- **Source:** `src/Processors/QueryPlan/Optimizations/updateQueryConditionCache.cpp`
- **Enabled by:** a runtime filter was added AND `use_query_condition_cache` (default `true`)
- **Rewrite:** Walks the plan again. For a TopK (`ORDER BY ... LIMIT`) read with a non-deterministic filter anywhere above it, it disables the TopK `PREWHERE` cache (both reuse and write) and drops the TopK-salted `WHERE` key that step P2.5 attached. For a TopN read from object storage it disables the TopK cache key. The runtime filter changes the running TopK threshold, but its contents are not part of the cache key. `__topKFilter` itself is allowed.

#### P2.20. `applyParallelReplicas`
- **Source:** `src/Processors/QueryPlan/Optimizations/applyParallelReplicas.cpp`
- **Enabled by:** the derived `enable_parallel_replicas` member: `enable_parallel_replicas` (alias of `allow_experimental_parallel_reading_from_replicas`, default `0`) set, with read-tasks mode, `max_parallel_replicas > 1` (or `parallel_replicas_prefer_local_replica = 0`), automatic mode off or a follower, no transaction, AND `parallel_replicas_plan_based` (default `true`) AND no foreign shard scope. Off by default.
- **Rewrite:** Plan-based parallel replicas. `insertParallelReplicasSplit` puts a `ParallelReplicasSplitStep` marker above every eligible `MergeTree` read. `Merge` tables are expanded into a union first, and plans with `FINAL` are kept local. `ApplyParallelReplicasVisitor` lifts the markers up through expressions, filters, partial aggregation, sorts with `LIMIT`, unions whose branches all have a marker, and joins whose coordinated side has a marker (the other side is broadcast). A marker is put back below the lowest `BuildRuntimeFilterStep` it passed if the join stays local. `ConvertToDistributedVisitor` then clones the subtree under each marker as a plan fragment, marks the coordinated reads for parallel reading, and replaces it with the plan from `ClusterProxy::createParallelReplicasPlan` (remote replica reads plus the merge on the initiator).
- **Example:** `SELECT k, count() FROM mt GROUP BY k`: the partial aggregation and the read are shipped to the replicas, and the initiator runs `MergingAggregated`.
- **Conditions:** A fragment that references an `IN` set which is neither built with its values nor shippable as a plan is dropped, and the plan runs single-node.
- **Notes:** Runs after reordering and runtime filters, because it needs the final logical join shape, and only `JoinStepLogical` supports cloning a fragment. Steps 21 and 22 skip shipped reads, which the replicas optimize themselves.

#### P2.21. `processAndOptimizeTextIndexFunctions` (read filters, direct read)
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeDirectReadFromTextIndex.cpp`
- **Enabled by:** as step P2.6. The direct-read part needs `query_plan_direct_read_from_text_index` (default `true`) AND `use_skip_indexes` (default `true`).
- **Rewrite:** Called with `rewrite_read_filters = true`. It rewrites the read's `PREWHERE` and the `Filter` directly above the read. With direct read, a text-search predicate that the index answers exactly is replaced by a virtual column `__text_index_<idx>_<fn>_<hash>` that is read from the inverted index alone, without reading the text column (for example, `WHERE hasToken(text, 'x')` becomes `WHERE __text_index_idx_hasToken_0`). An `Expression` left between the filter and the read is first merged into the filter.
- **Conditions:** The filter must be directly above the read. Direct read is applied at most once per read (not again if the read already has index read tasks), and not for a `PREWHERE` deferred after `FINAL`.
- **Notes:** Runs before PREWHERE optimization, so the cheap virtual column can be moved to `PREWHERE`.

#### P2.22. `optimizePrewhere`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizePrewhere.cpp`
- **Enabled by:** `optimize_move_to_prewhere` (default `true`) AND `query_plan_enable_optimizations`. For `FINAL` reads, `optimize_move_to_prewhere_if_final` (default `true`) is also needed. `optimize_prewhere_after_pushdown` (default `false`) allows adding to an existing `PREWHERE`.
- **Rewrite:** For each `Filter` directly above a `SourceStepWithFilter` whose storage supports `PREWHERE`, `MergeTreeWhereOptimizer` picks the conjuncts to move to `PREWHERE`. It orders them by compressed column size, using the size of the parts left after index analysis when available, and by statistics-based selectivity when `use_statistics` and `allow_reorder_prewhere_conditions` (both default `true`) apply. It then splits the filter DAG into the `PrewhereInfo` of the read and a remaining `Filter`, or an `Expression` if the whole filter moved. Unused columns are then pruned locally. For `FINAL`, the `PREWHERE` computes only the conditions, and if a `Filter` remains above `FINAL`, `trySplitFilter` runs on it (when `query_plan_split_filter` is on).
- **Example:** `Filter(url LIKE '%x%' AND id = 5) -> ReadFromMergeTree` becomes `ReadFromMergeTree(PREWHERE id = 5 AND url LIKE '%x%')`, with the cheap `id` condition first.
- **Conditions:** Not `ReadFromMerge`. No row-dependent functions in the filter. No existing `PREWHERE` unless `optimize_prewhere_after_pushdown` is on and the read allows it. Not for a `PREWHERE` deferred after `FINAL`, not when a missing column's default is stateful, and suppressed when a vector search read would use its hints. The conditions read before the filter (existing `PREWHERE`, row policy, pending `__topKFilter`) are taken into account.
- **Notes:** Runs this late so that all filters, including runtime filters and the text index rewrite, are already in place. It is suppressed for vector search here (`suppress_for_vector_search = true`).

#### P2.23. `optimizeLazyMaterialization3` (lazy materialization over joins)
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeLazyMaterialization3.cpp`
- **Enabled by:** `query_plan_optimize_lazy_materialization` (default `true`) AND `query_plan_lazy_materialization_for_join` (default `true`) AND NOT the derived `enable_parallel_replicas` AND NOT `make_distributed_plan`. It is not gated by `query_plan_enable_optimizations`.
- **Rewrite:** For a `LimitStep` (optionally above a full `SortingStep`) over a subtree that contains a `JoinStepLogical` and at least two sources (`MergeTree`, or object storage with `query_plan_optimize_lazy_materialization_for_object_storage`), it chooses a "lazy frontier" of columns not needed for sorting, filtering or joining. Those columns are removed from the main reads, a row index is carried through the joins, and after the `LIMIT` they are fetched by a second read through `JoinLazyColumnsStep`. Values from a padded outer join side are masked to the default value with `if(mask, value, default)`.
- **Example:** `SELECT a.*, b.* FROM a JOIN b ON a.k = b.k ORDER BY a.ts LIMIT 10` reads only `k` and `ts` before the `LIMIT`, and the wide columns for just 10 rows.
- **Conditions:** Not `WITH TIES`. `0 < LIMIT <= query_plan_max_limit_for_lazy_materialization` (default `10000`; `0` means no bound). The plan must not produce totals. A `MergeTree` source must allow lazy reading (not `FINAL` merging by every column, not `GraphiteMergeTree`, no non-deterministic recomputation of columns).
- **Notes:** Placed after PREWHERE, which needs a filter right above the read, and before read-in-order, which would turn the full sort it starts from into a partial one. The single-source lazy materialization (`optimizeLazyMaterialization2`) is a different pass that runs later.

#### P2.24. `optimizeReadInOrder`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** `optimize_read_in_order` (default `true`) AND `query_plan_enable_optimizations` AND the local `make_distributed_plan` flag off (`make_distributed_plan` set and no exchange in the plan yet)
- **Rewrite:** For a full `SortingStep`, `findReadingStep` goes down through `Expression`, `Filter`, `ArrayJoin`, preliminary `Distinct` and set-building steps to a `ReadFromMergeTree`. If a prefix of the sort description matches the sorting key (columns fixed by filters count as matching), the read is asked to read in that order (`requestReadingInOrder`, possibly with virtual rows), and the sort becomes `FinishSorting` that only merges the sorted streams. Over a `Union`, each branch gets its order info or an extra sort, and the union keeps its streams apart.
- **Example:** `SELECT * FROM t ORDER BY ts LIMIT 10` with `ORDER BY ts` in the table reads granules in order and stops early.
- **Conditions:** A partitioned (window) sort needs `query_plan_reuse_storage_ordering_for_window_functions` (default `true`), and is skipped when `allow_window_partitions_independently` processes each partition by its own window instead. Not for parallel-replica reads in a union.
- **Notes:** At this point joins are still `JoinStepLogical`, and `findReadingStep` goes through physical `JoinStep`/`FilledJoinStep` only (with `query_plan_read_in_order_through_join`, default `true`). Read-in-order through joins therefore happens when the same function runs again in the later traversal of the second pass, after step P2.27.

#### P2.25. `optimizeDistinctInOrder`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** `optimize_distinct_in_order` (default `true`) AND `query_plan_enable_optimizations` AND the local `make_distributed_plan` flag off
- **Rewrite:** For a preliminary `DistinctStep` without a sort description, if some of its columns form a prefix of the read's sorting key, it requests reading in order and calls `applyOrder`, so `DISTINCT` runs as a streaming in-order deduplication.
- **Example:** `SELECT DISTINCT a, b FROM t` with `ORDER BY (a, b)`.
- **Conditions:** An existing read-in-order request may be improved (`allow_existing_order = true`). Through a join it is skipped for parallel-replica reads. For vertical `FINAL`, it applies only when a `LIMIT` lets the `DISTINCT` stop reading early.

#### P2.26. `tryMakeDistributedJoin`, `tryMakeDistributedAggregation`, `tryMakeDistributedSorting`, `tryMakeDistributedRead`
- **Source:** `src/Processors/QueryPlan/Optimizations/makeDistributed.cpp`
- **Enabled by:** `make_distributed_plan` (default `false`, beta) AND NOT `enable_cascades_optimizer` (default `false`, experimental) AND no logical exchange in the plan yet (the transforms are not idempotent). Post-order, in the same traversal as steps P2.24 and P2.25, which are off in this mode.
- **Rewrite:** Builds a distributed plan out of logical exchange steps:
  - `Join`: `Gather -> Join -> {Scatter by hash(key) | Broadcast}` over both inputs. Broadcast is used when the right side is estimated at `distributed_plan_max_rows_to_broadcast` rows or fewer (default `20000`, experimental) and the kind allows splitting the left side; otherwise both sides are shuffled into `distributed_plan_default_shuffle_join_bucket_count` buckets (default `8`, experimental), with keys cast to a common supertype for hashing.
  - `Aggregation`: partial aggregation then `Gather` and `MergingAggregated`; or `Shuffle` when the estimated number of groups (max NDV of the keys, else input rows) is above `distributed_plan_max_rows_to_broadcast` or unknown; `ShufflePartialStates` when `distributed_plan_partial_aggregation_before_shuffle` (default `true`, beta) is on. `GROUPING SETS` and order-dependent aggregation always use partial aggregation.
  - `Sorting`: `Gather(merge sorted) -> [Limit] -> Sorting -> Scatter(any)`.
  - `Read`: `Gather -> ReadFromMergeTree` split into buckets (contiguous marks, or primary-key layers for `FINAL`) when more than `distributed_plan_max_rows_to_broadcast` rows are selected. The bucket count is `selected_rows / distributed_plan_min_rows_per_reader` (default `1000000`), capped by the worker count, unless `distributed_plan_default_reader_bucket_count` (default `0`) sets it. Object storage reads are split in the same way in ClickHouse Cloud builds only.
- **Example:** `SELECT ... FROM a JOIN b ON a.k = b.k` becomes `Gather -> Join -> [Scatter(hash a.k) -> Read a, Scatter(hash b.k) -> Read b]`.
- **Conditions:** A join needs at least one `=` condition and unspecified or `GLOBAL` locality. Unserializable or non-distributable shapes are left local.
- **Notes:** With `enable_cascades_optimizer`, these heuristics are replaced by the Cascades optimizer, which runs later in the second pass.

#### P2.27. `convertLogicalJoinToPhysical` (join algorithm selection)
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeJoin.cpp`, `src/Processors/QueryPlan/JoinStepLogical.cpp` (`buildPhysicalJoin`), `src/Planner/PlannerJoins.cpp` (`chooseJoinAlgorithm`)
- **Enabled by:** always, except with `make_distributed_plan` (each worker converts its own fragment) or `EXPLAIN PLAN keep_logical_steps = 1`
- **Rewrite:** Post-order. Each `JoinStepLogical` is turned into the physical steps: pre-join `Expression`s for each side, the join, and a residual or post-join `Expression`/`Filter`. The algorithm is chosen as follows. `inequality` (`InequalityJoinStep`) is used when it is first in `join_algorithm` and there are at least two inequality conditions. A block nested loop join is used for non-equi `ON` with `allow_block_nested_loop_join`. A `ConstantJoin` is used for `CROSS` joins and constant conditions, and a `Join` engine right side uses its stored join. Otherwise `chooseJoinAlgorithm` walks the `join_algorithm` list (default `'direct,hash,inequality'`), with the optimizer's `planned_algorithm` (for example `full_sorting_merge` from DPsub) put first, and builds the first algorithm that can run the join: `PasteJoin`, `direct` with key-value storages, `MergeJoin` (`partial_merge`), `HashJoin` (one-bucket or two-level parallel build layout, chosen by `preferParallelHashLayout` from the size estimate; wrapped in `SpillingHashJoin` when `max_bytes_before_external_join` is set), `FullSortingMergeJoin`, `GraceHashJoin`, or `JoinSwitcher` for `auto`. The hash table size hint (`rhs_size_estimation`), previous-run statistics, and the probe-stream cutoff are filled in from row estimates and the hash table statistics cache. A filled algorithm becomes a `FilledJoinStep`, anything else a `JoinStep`.
- **Example:** `JoinStepLogical(a.k = b.k)` becomes `JoinStep(ConcurrentHashJoin)` over `Expression(a keys)` and `Expression(b keys)`.
- **Notes:** In the same `on_leave` callback, `skipDeduplicationAfterSetOperationJoin` (`skipDeduplicationAfterSetOperationJoin.cpp`, always on) marks the `DISTINCT` above an `EXCEPT DISTINCT` join that ended up as `RIGHT ANTI` as limit-only, because a `RIGHT ANTI` join already emits each key once.

#### P2.28. `lowerArrayJoinFunctions`
- **Source:** `src/Processors/QueryPlan/Optimizations/lowerArrayJoinFunction.cpp`
- **Enabled by:** `query_plan_lower_array_join_function` (default `true`) AND NOT `legacy_array_join_function_nondeterministic_evaluation` (default `false`). It is not gated by `query_plan_enable_optimizations`.
- **Rewrite:** Every `Expression`/`Filter` whose DAG contains the `arrayJoin` function is split into `Expression/Filter(after) -> ArrayJoinStep -> Expression("Before ARRAY JOIN")`, one `arrayJoin` at a time. `arrayJoin(emptyArrayToSingle(x))` is recognized as `LEFT ARRAY JOIN x`. The function then runs exactly like the `ARRAY JOIN` clause.
- **Example:** `SELECT arrayJoin(arr) AS x, rand() FROM t` becomes `Expression(x, rand()) -> ArrayJoin(arr) -> Expression(before)`.
- **Notes:** This also runs at the start of the first pass. It runs again here because step P2.27 creates new pre-join expressions, which may contain `arrayJoin`, even when plan optimizations are off.

#### P2.29. `tryMergeExpressions` / `tryMergeFilters` after join runtime filters
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeTree.cpp` (calls into `mergeExpressions.cpp`)
- **Enabled by:** always, but only if join runtime filters were added earlier in the pass (`join_runtime_filters_were_added`, i.e. `enable_join_runtime_filters`, default `1`, requires `query_plan_enable_optimizations`)
- **Rewrite:** Repeatedly merges adjacent `ExpressionStep`/`FilterStep` pairs over the whole plan. The runtime filters were pushed down while the joins were still logical, and `convertLogicalJoinToPhysical` then added pre-join expressions around them. This merge gives the same plan shape as when the joins were converted before the push-down.
- **Example:** `Expression → Expression → Filter(__applyFilter(...)) → ReadFromMergeTree` ⇒ `Filter(merged) → ReadFromMergeTree`.
- **Conditions:** Runs regardless of `query_plan_merge_expressions` / `query_plan_merge_filters`. It is a cleanup step, not a separate optimization.
- **Notes:** It uses the same `extra_settings` as the main passes, so `max_step_description_length` keeps the step descriptions.

#### P2.30. `optimizeJoinLazyIndexing`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeJoinLazyIndexing.cpp`
- **Enabled by:** `query_plan_min_columns_for_join_lazy_indexing` (default `3`; `0` disables it). The value is forced to `0` when `query_plan_enable_optimizations = 0`. The limit is `query_plan_max_limit_for_join_lazy_indexing` (default `1000`).
- **Rewrite:** Calls `setEnableLazyColumnsIndexing(true)` on the `IJoin` of a physical hash `JoinStep`. The join then emits its probe-side columns as `ColumnReplicated` (the input column plus an index) instead of filtering or replicating them. There are two triggers: the join sits under a `LimitStep`/`SortingStep` with a small limit, or the join is on the probe (first) side of another `JoinStep`. Only `ExpressionStep`/`FilterStep` may be between them.
- **Example:** `SELECT * FROM a JOIN b ON ... JOIN c ON ... LIMIT 10`: the inner join's probe columns are materialized lazily.
- **Conditions:** The probe input header has at least `min_columns_for_join_lazy_indexing` columns. For a limit/sort parent, the limit must be non-zero and not larger than `max_limit_for_join_lazy_indexing`, unless that setting is `0`.
- **Notes:** This is the first point where the pass can run, because it only matches a physical `JoinStep`. Joins inside shipped distributed fragments get this pass when the fragment is re-optimized.

#### P2.31. `CascadesOptimizer::optimize`
- **Source:** `src/Processors/QueryPlan/Optimizations/Cascades/Optimizer.cpp` (see `Cascades/ARCHITECTURE.md` and [section 5](#5-the-cascades-optimizer))
- **Enabled by:** `enable_cascades_optimizer` (default `0`, experimental) together with `make_distributed_plan` (default `0`, beta)
- **Rewrite:** A Cascades top-down, memoized, cost-based search over physical alternatives for the logical plan, whose join order is already fixed. It chooses shuffle or broadcast joins, partial or two-stage aggregation, parallel or replicated reads and two-stage TopN, and places exchange steps where needed. The rules are in `Cascades/Rules/`.
- **Example:** an illustrative shape: `Aggregating → Join(a, b)` ⇒ a plan with exchange steps, such as a gather above the merge of partial aggregations over a join with one side shuffled and the other broadcast, whichever variant is estimated as cheapest.
- **Conditions:** `checkCascadesSupported(root)` must pass. The plan must not already contain exchanges, because `make_distributed_plan` here is local and false for a re-optimized plan with exchanges. The search fails closed with `SUPPORT_IS_DISABLED` when the task budget runs out.
- **Notes:** When Cascades is active (`cascades_active`), the later `optimizeReadInOrder` and `optimizeDistinctInOrder` calls (entries P2.42 and P2.44) are skipped.

#### P2.32. `optimizeUseAggregateProjections`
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
- **Notes:** The traversal is top-down, so it runs before normal projections (entry P2.36). Rejection reasons are collected for the `force_optimize_projection` check (entry P2.58). An `EXPLAIN WHATIF` hypothetical projection is weighed but never read.

#### P2.33. `optimizeTrivialCountFromTextIndex`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeTrivialCountFromTextIndex.cpp`
- **Enabled by:** `query_plan_optimize_count_from_text_index` (default `1`), together with `query_plan_direct_read_from_text_index` (default `1`), `use_skip_indexes` (default `1`) and `optimize_trivial_count_query` (default `1`)
- **Rewrite:** For a bare `count()` aggregation over a text-index predicate, the `ReadFromMergeTree` is replaced by `ReadFromTextIndexCount`, which counts from the cardinalities of the posting lists. If every part has the index, the aggregation becomes merge-only. If only some parts have it, the unindexed parts are still read as rows and the two inputs are merged, as with aggregate projections.
- **Example:** `SELECT count() FROM t WHERE hasToken(body, 'error')` ⇒ `Aggregating(only merge) → ReadFromTextIndexCount`.
- **Conditions:** Not under `make_distributed_plan`, `enable_parallel_replicas` (plan-based) or the automatic parallel replicas probe plan (`find_single_node_read`). The search query must be recoverable from the index read tasks, which only the direct-read rewrite builds. Correctness guards must hold (`guardsHold`). At least one part has the index materialized and no lightweight delete.
- **Notes:** Runs in the same top-down visit as entry P2.32.

#### P2.34. `optimizeAggregationOnGPU`
- **Source:** `src/GPU/QueryPlan/optimizeAggregationOnGPU.cpp` (compiled only with `USE_GPU`)
- **Enabled by:** `allow_experimental_gpu_aggregation` (default `0`, experimental)
- **Rewrite:** A final `GROUP BY` over a `MergeTree` read, with at most one `ExpressionStep` in between, is replaced by these device steps: `ReadFromGPUCompressedColumns`, an optional `GPUFilterStep` for `PREWHERE`, `GPUExpressionStep` for computed arguments, `GPUAggregatingStep` and `GPUToHostStep`. A `HAVING` filter directly above it is also evaluated on the device.
- **Example:** `SELECT k, sum(v) FROM t GROUP BY k HAVING sum(v) > 0` ⇒ `Filter → GPUToHost → GPUFilter(HAVING) → GPUAggregating → ReadFromGPUCompressedColumns`.
- **Conditions:** The aggregation is final, without `GROUPING SETS`, `group_by_use_nulls`, in-order or explicit sorting, `only_merge`, overflow row or `max_rows_to_group_by`. Every aggregate must be computable on the device. There is no `arrayJoin` and no forced projection. The read and its `PREWHERE` must be supported on the device (`canReadOnDevice`, `prewhereOnDevice`).
- **Notes:** Runs in the top-down visit, after aggregate projections and before aggregation in order.

#### P2.35. `optimizeAggregationInOrder` (before projections)
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** `optimize_aggregation_in_order` (default `0`), requires `query_plan_enable_optimizations`; not under `make_distributed_plan`
- **Rewrite:** Same rewrite as entry P2.37, called with `before_projections = true`. It applies only when the aggregation reads with parallel replicas. In that case it decides the in-order mode from the table before any projection is chosen and marks the step (`setOrderDecidedBeforeProjections`).
- **Example:** see entry P2.37.
- **Conditions:** `readsWithParallelReplicas`. All replicas must agree on the read order, and one replica may read the table while another reads a projection.
- **Notes:** Once the order is decided here, the later visit in entry P2.37 skips the step.

#### P2.36. `optimizeUseNormalProjections`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeUseNormalProjection.cpp`
- **Enabled by:** `optimize_use_projections` (default `1`); off for `make_distributed_plan`
- **Rewrite:** Runs bottom-up on each `ReadFromMergeTree` that has `Normal` projections. It analyzes every candidate: the projection `WHERE` must be implied by the query filter, and the candidate's primary key may prune marks or match the order of an outer `ORDER BY`. It picks the candidate with the fewest marks, breaking ties by sort order. That candidate is compared against the parent read, refining the parent estimate with skip indexes if needed (`optimize_projection_skip_index_ratio`). The read is then replaced by a projection read with its own `PREWHERE`, plus a `UnionStep` with the parent read if some parts lack the projection.
- **Example:** `SELECT * FROM t WHERE user_id = 5` with `PROJECTION by_user (SELECT * ORDER BY user_id)`: `Filter → ReadFromMergeTree(t)` ⇒ `Filter → ReadFromMergeTree(by_user)`.
- **Conditions:** Same `canUseProjectionForReadingStep` guards as entry P2.32. `preferred_optimize_projection_name` limits the candidates. The projection is accepted only if it reads fewer marks than the parent, or if it ties and one of these holds: `force_optimize_projection`/`prefer_optimize_projection` is set, the parent selects zero marks, or the projection order matches the `ORDER BY`.
- **Notes:** The TopK stamp, the query condition cache gate and the join runtime filter descriptors are carried over to the projection read. After a successful rewrite, the stack frame is re-entered so the new steps are optimized. `query_plan_max_optimizations_to_apply` (default `10000`) limits the number of applied projections, with `TOO_MANY_QUERY_PLAN_OPTIMIZATIONS` outside `EXPLAIN`.

#### P2.37. `optimizeAggregationInOrder`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** `optimize_aggregation_in_order` (default `0`), requires `query_plan_enable_optimizations`; not under `make_distributed_plan`
- **Rewrite:** If the `GROUP BY` keys form a prefix of the sorting key of the read (through `Expression`/`Filter` and fixed columns from `WHERE`), the read is requested in order and the aggregation becomes in-order (`AggregatingStep::applyOrder`). The remaining keys are appended to the group-by sort description. Separately, a single `uniqExact(x)` without `GROUP BY` over input sorted by `x` becomes a count of value changes (`applyUniqExactInOrder`).
- **Example:** `SELECT a, b, count() FROM t GROUP BY a, b` with `ORDER BY (a, b)`: `Aggregating → ReadFromMergeTree` ⇒ `Aggregating(in order a, b) → ReadFromMergeTree(in order)`.
- **Conditions:** The step is not already in order, has no `GROUPING SETS`, no overflow row (`WITH TOTALS`), and its order was not decided in entry P2.35. For `uniqExact`: `canUseRadixUniqExact`; the argument is not a float nested in a type; with several streams, a layer split must be possible.
- **Notes:** Runs after normal projections, because reading in order rules projections out. The layer split is finished in `optimizeAggregationInOrderLayers` (entry P2.73). `optimizeLimitForAggregationInOrder` (entry P2.61) builds on it.

#### P2.38. `optimizeAggregationPerPartition`
- **Source:** `src/Processors/QueryPlan/Optimizations/useDataParallelAggregation.cpp`
- **Enabled by:** `allow_aggregate_partitions_independently` (default `1`), requires `query_plan_enable_optimizations`. The cost heuristic is bypassed with `force_aggregate_partitions_independently` (default `0`).
- **Rewrite:** If the partition key is a deterministic function of the `GROUP BY` keys (`isPartitionKeyFunctionOfKeys`, after injective functions are removed), the read outputs each partition through its own port. The aggregation then skips the cross-stream merge (`skipMerging`).
- **Example:** `PARTITION BY toYYYYMM(d)`, `SELECT d, count() FROM t GROUP BY d` ⇒ each partition is aggregated independently, with no merge.
- **Conditions:** Shape `Aggregating → Expression → [Filter →] ReadFromMergeTree`. No `GROUPING SETS`, no `max_rows_to_group_by`, no `FINAL`, no parallel replicas, no float inputs in the partition key (`-0.`/`0.`). `isPartitionIndependentProcessingProfitable` must hold unless forced.
- **Notes:** The file name is historical: there is no function `useDataParallelAggregation`. The file holds all the per-partition passes (entries P2.38 to P2.41 and P2.43).

#### P2.39. `optimizeLimitByPerPartition`
- **Source:** `src/Processors/QueryPlan/Optimizations/useDataParallelAggregation.cpp`
- **Enabled by:** `allow_limit_by_partitions_independently` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** When the partition key is a deterministic function of the `LIMIT BY` columns, the read outputs one port per partition and `LimitByStep::skipStreamMerging` evaluates `LIMIT BY` per stream.
- **Example:** `SELECT * FROM t LIMIT 1 BY d`, where `PARTITION BY toYYYYMM(d)`.
- **Conditions:** Only `Expression`/`Filter`/`ArrayJoin` steps between the `LIMIT BY` and the read. No `FINAL`, no parallel replicas. There is no cost heuristic: any parallelism beats the single-stream `LIMIT BY`.

#### P2.40. `optimizeDistinctPerPartition`
- **Source:** `src/Processors/QueryPlan/Optimizations/useDataParallelAggregation.cpp`
- **Enabled by:** `allow_distinct_partitions_independently` (default `1`), requires `query_plan_enable_optimizations`. The heuristic is bypassed with `force_distinct_partitions_independently` (default `0`).
- **Rewrite:** On the preliminary `DistinctStep`, when the partition key is a function of the `DISTINCT` columns (all columns if the list is empty), it requests per-partition output ports from the read. The final `DISTINCT` skips its merge later, in `applyStreamDisjointness` (entry P2.62).
- **Example:** `SELECT DISTINCT d, x FROM t`, where `PARTITION BY d`.
- **Conditions:** The step is a preliminary `DISTINCT` and only transparent steps lead to the read. The same read guards apply as in entry P2.38, plus the cost heuristic.

#### P2.41. `optimizeCreatingSetPerPartition`
- **Source:** `src/Processors/QueryPlan/Optimizations/useDataParallelAggregation.cpp`
- **Enabled by:** `allow_creating_set_partitions_independently` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** For a `CreatingSetStep` of `IN (subquery)` whose key columns determine the partition, it requests per-partition output ports. Each partition is then pre-deduplicated in parallel before the single set fill; the pre-deduplication is enabled in entry P2.62.
- **Example:** `WHERE x IN (SELECT d FROM t2)`, where `t2` is `PARTITION BY d`.
- **Conditions:** Not `GLOBAL IN` (`usesExternalTable`), because of the transfer limits. The partition skew is checked unless `force_creating_set_partitions_independently` is set.

#### P2.42. `optimizeReadInOrder`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** `optimize_read_in_order` (default `1`), requires `query_plan_enable_optimizations`. Skipped when Cascades is active. Window sortings also need `query_plan_reuse_storage_ordering_for_window_functions` (default `1`). Reading in order through joins is controlled by `query_plan_read_in_order_through_join` (default `1`).
- **Rewrite:** A full `SortingStep` whose description (or a prefix of it) matches the sorting key of the read is converted to `FinishSorting` (`convertToFinishSorting`), and the read is requested in order, optionally with virtual rows. Over a `UnionStep`, each branch is matched separately and gets a partial or full helper `SortingStep` if needed. Narrowing of the union is disabled.
- **Example:** `SELECT * FROM t ORDER BY a LIMIT 10` with `ORDER BY (a, b)` ⇒ `Sorting(FinishSorting) → ReadFromMergeTree(in order)`.
- **Conditions:** Full sorting with one child. With window partitions, it skips when `canOptimizeWindowPerPartition` holds and `allow_window_partitions_independently` is on, so that the per-partition plan wins. A union is skipped when any branch reads from parallel replicas.
- **Notes:** The same pass already ran in the earlier distributed traversal (before this range). After this pass, `installTopKDynamicFilter` (entry P2.47) drops the TopK filter of reads that are now read in order.

#### P2.43. `optimizeWindowPerPartition`
- **Source:** `src/Processors/QueryPlan/Optimizations/useDataParallelAggregation.cpp`
- **Enabled by:** `allow_window_partitions_independently` (default `1`), requires `query_plan_enable_optimizations`. The heuristic is bypassed with `force_window_partitions_independently` (default `0`).
- **Rewrite:** For a window `SortingStep` (full, with `PARTITION BY` scatter) whose window partition columns determine the table partition, it requests per-partition output ports. The scatter is skipped later, in entry P2.62 (`skipScatterByPartition`).
- **Example:** `SELECT d, row_number() OVER (PARTITION BY d ORDER BY x) FROM t`, where `PARTITION BY d`.
- **Conditions:** Not a merge-join sorting. No `max_rows_to_sort`/`max_bytes_to_sort`, which are enforced per stream. Runs after `optimizeReadInOrder`, so a sorting already converted to `FinishSorting` does not match.

#### P2.44. `optimizeDistinctInOrder`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** `optimize_distinct_in_order` (default `1`), requires `query_plan_enable_optimizations`; skipped when Cascades is active
- **Rewrite:** For a preliminary `DistinctStep` with no sort description, it requests a read in order on the `DISTINCT` columns that form a prefix of the sorting key, and switches the step to the in-order `DISTINCT` (`applyOrder`).
- **Example:** `SELECT DISTINCT a FROM t` with `ORDER BY (a, b)`.
- **Conditions:** Preliminary `DISTINCT` only. `canStopReadingEarly(stack)` is passed to the analysis.

#### P2.45. `optimizeLimitByInOrder`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** `optimize_limit_by_in_order` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** If the `LIMIT BY` columns, in any order, form a prefix of the sorting key (possibly after `WHERE col = const` fixes leading columns), it requests a read in order. The `LimitByStep` then uses the sorted-stream transform, a linear scan with O(1) memory (`applyOrder`).
- **Example:** `SELECT * FROM t LIMIT 1 BY a` with `ORDER BY (a, b)`.
- **Conditions:** Every `LIMIT BY` key must be in the collation-aware sort prefix.

#### P2.46. `pushLimitByIntoSort`
- **Source:** `src/Processors/QueryPlan/Optimizations/limitPushDown.cpp`
- **Enabled by:** `query_plan_push_limit_by_into_sort` (default `1`), requires `query_plan_enable_optimizations`. Using the `LIMIT` above is controlled by `query_plan_push_down_limit_below_limit_by` (default `1`).
- **Rewrite:** For `LimitBy → Expression → Sorting`, where the `LIMIT BY` columns form a prefix of the `ORDER BY`, it installs a limit-by hint on the `SortingStep` (`updateLimitByHint`). Each sorted stream is then pre-capped in order before the final single-stream `LIMIT BY`. A plain `LIMIT` directly above the `LIMIT BY` also bounds this pre-cap.
- **Example:** `SELECT * FROM t ORDER BY a, b LIMIT 2 BY a LIMIT 100`.
- **Conditions:** No `arrayJoin` in the expression (issue #82279), a non-zero group length, no `WITH TIES`, no read-till-end.

#### P2.47. `installTopKDynamicFilter`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeTopK.cpp`
- **Enabled by:** always. It acts only on reads stamped by `tryOptimizeTopK` in the first pass, which is gated by `use_top_k_dynamic_filtering` (default `1`) or `use_skip_indexes_for_top_k` (default `1`).
- **Rewrite:** For a `ReadFromMergeTree` with a pending TopK dynamic filter, it adds the internal `__topKFilter` threshold function as the first `PREWHERE` step of the read. A converting `ExpressionStep` is added if the header changes.
- **Example:** `SELECT * FROM t ORDER BY x LIMIT 10` ⇒ `ReadFromMergeTree(PREWHERE __topKFilter(x) AND ...)`.
- **Conditions:** The read is not read in order; in that case the pending filter is cleared, but the stamp stays for the query condition cache. The sort column is still among the read columns, which is not the case for a projection that reads `_parent_part_offset`.
- **Notes:** It runs after `PREWHERE` promotion, projection replacement and the read-in-order decision, because each of them changes the result.

#### P2.48. Expansion of `ReadFromLocalParallelReplicaStep` / `ReadFromTimeSeriesStep`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeTree.cpp`
- **Enabled by:** always, when such steps exist. `ReadFromLocalParallelReplicaStep` comes from parallel replicas (`enable_parallel_replicas`, default `0`) with `parallel_replicas_local_plan` (default `1`) or `parallel_replicas_plan_based` (default `1`). `ReadFromTimeSeriesStep` comes from reads of `TimeSeries` tables.
- **Rewrite:** The opaque step is replaced by its embedded plan, optimized recursively with `QueryPlan::optimize`. For the local parallel replica plan, the settings are the outer ones, except that the gates of every pass that can call `requestReadingInOrder` are taken from the subquery context: `read_in_order`, `read_in_order_through_join`, `aggregation_in_order`, `distinct_in_order`, `limit_by_in_order`, `reuse_storage_ordering_for_window_functions` and `distributed_plan_read_in_order`. `enable_parallel_replicas` is off, and join runtime filters are off for plan-based parallel replicas. The seam is then merged with `tryMergeExpressions`.
- **Example:** `Union → [ReadFromLocalParallelReplica, ReadFromRemoteParallelReplicas]` ⇒ `Union → [Aggregating → … → ReadFromMergeTree, ReadFromRemoteParallelReplicas]`.
- **Conditions:** The expansion runs after the projection optimization, so that `force_optimize_projection` is not checked twice.

#### P2.49. `tryRemoveRedundantSorting` (re-run)
- **Source:** `src/Processors/QueryPlan/Optimizations/removeRedundantSorting.cpp`
- **Enabled by:** `query_plan_remove_redundant_sorting` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** Removes a `SortingStep` that a later order-changing step makes redundant, for example a sorting below an aggregation or another sorting. The underlying expressions are kept.
- **Example:** `SELECT count() FROM (SELECT * FROM t ORDER BY x)` ⇒ the inner `Sorting` is removed.
- **Conditions:** Here it runs only if a `ReadFromLocalParallelReplicaStep` was expanded in entry P2.48. It normally runs once in `QueryPlan::optimize`, before the first pass. Sortings under `LIMIT`, `LIMIT BY`, `OFFSET`, `WITH FILL`, order-dependent aggregates (`sum` of floats) and similar steps are kept.

#### P2.50. `optimizeExchanges`
- **Source:** `src/Processors/QueryPlan/Optimizations/makeDistributed.cpp`
- **Enabled by:** `distributed_plan_optimize_exchanges` (default `1`) with `make_distributed_plan` (default `0`, beta)
- **Rewrite:** Pushes window computation below the gather exchange, turning matched scatter/gather pairs into shuffles. It moves a `GatherExchangeStep` above `Expression`/`Filter` steps so they run in parallel, and removes redundant exchanges, such as a shuffle with empty keys or an exchange directly under another exchange.
- **Example:** `Filter → GatherExchange → X` ⇒ `GatherExchange → Filter → X`.
- **Conditions:** For a sorted gather, every sort column must pass through the moved step unchanged.

#### P2.51. `materializeConstantsForSetOperationBranches`
- **Source:** `src/Processors/QueryPlan/Optimizations/makeDistributed.cpp`
- **Enabled by:** always under `make_distributed_plan`, if the plan contains a `LogicalExchangeStep`
- **Rewrite:** Wraps every constant column produced by a `UnionStep` branch, or by `IntersectOrExceptStep` inputs, in `materialize`. All branches then agree on the column constness after serialization re-derives it.
- **Example:** `Union(SELECT 1 AS c …, SELECT c FROM t …)` ⇒ `Union(SELECT materialize(1) AS c …, …)`.
- **Conditions:** Plans without exchanges keep their constants.
- **Notes:** This is a correctness fix-up, not a performance rewrite.

#### P2.52. `optimizeVectorSearchWithVectorIndexSecondPass`
- **Source:** `src/Processors/QueryPlan/Optimizations/useVectorSearch.cpp`
- **Enabled by:** `query_plan_try_use_vector_search` (default `1`), requires `query_plan_enable_optimizations`. The mode is chosen by `vector_search_with_rescoring` (default `0`).
- **Rewrite:** On the shape `Limit → Sorting → Expression → [Filter | PREWHERE Expression] → ReadFromMergeTree`, where the first pass (`tryUseVectorSearchWithVectorIndexFirstPass`) set `VectorSearchParameters`, there are two modes:
  - Without rescoring: the vector column is removed from the read, the `L2Distance`/`cosineDistance` output node is replaced by an alias of the virtual `_distance` column, and the reader filters to the exact row IDs returned by the index.
  - With rescoring: the candidate-row filter from the index is applied before the distance is computed. This mode is not used with `FINAL`.
- **Example:** `SELECT id FROM t ORDER BY L2Distance(vec, [..]) LIMIT 10` ⇒ `ReadFromMergeTree` reads `_distance` instead of `vec`.
- **Conditions:** Only for the first matching `ORDER BY … LIMIT` subtree. Index analysis and execution must run on the same node, and there is no explicit `PREWHERE`. The vector column must not be needed by a row policy, a filter or other outputs. The query condition cache writes are disabled for such reads.

#### P2.53. `optimizeVectorSearchWithQuantizedCodes`
- **Source:** `src/Processors/QueryPlan/Optimizations/useVectorSearchWithQuantizedCodes.cpp`
- **Enabled by:** `query_plan_try_use_vector_search` (default `1`) and `vector_search_use_quantized_codes` (default `0`). The shortlist is controlled by `vector_search_quantized_codes_with_rescoring` (default `1`).
- **Rewrite:** A brute-force two-stage search for a vector column with a `Quantized(...)` codec and no vector similarity index. An inner shortlist sorts by `__quantizeDistance(vec.quantized, ref)` with limit `k * vector_search_index_fetch_multiplier` (default `1.0`). The outer stage rescores the shortlisted rows against the full-precision vector. Without rescoring, the original sort ranks by the approximate distance.
- **Example:** `Limit(k) → Sorting(L2Distance) → Expression → Limit(k') → Sorting(_approx) → Expression(_approx) → [Filter] → ReadFromMergeTree(vec.quantized)`.
- **Conditions:** The read was not claimed by the vector index, is not a parallel replicas read, and is not under `make_distributed_plan`. The limit satisfies `0 < limit ≤ max_limit_for_vector_search_queries`, with no `WITH TIES` and no read-till-end. The `ORDER BY` is a single supported distance function (not `dotProduct`), and there is no `arrayJoin` in the expression.
- **Notes:** It runs before lazy materialization (entry P2.54) on purpose: lazy materialization then defers the heavy `vec` column to the `k'` shortlisted rows.

#### P2.54. `optimizeLazyMaterialization2`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeLazyMaterialization.cpp`
- **Enabled by:** `query_plan_optimize_lazy_materialization` (default `1`), with the limit `query_plan_max_limit_for_lazy_materialization` (default `10000`). Object storage reads also need `query_plan_optimize_lazy_materialization_for_object_storage` (default `1`), and file reads need `query_plan_optimize_lazy_materialization_for_file` (default `1`). It never runs under `make_distributed_plan`.
- **Rewrite:** For `Limit → Sorting|Shuffle → Expression/Filter chain → read`, the columns not needed for sorting or filtering are deferred. The plan is split into a main branch, which reads the needed columns plus `__global_row_index`, and a lazy branch. `JoinLazyColumnsStep` reads the remaining columns only for the rows that survive the `LIMIT`. Every chain step is split into a main half and a lazy half.
- **Example:** `SELECT * FROM t ORDER BY ts DESC LIMIT 10` ⇒ `Expression(lazy) → JoinLazyColumns(Limit → Sorting → ReadFromMergeTree(ts, _part_offset, …), LazilyReadFromMergeTree)`.
- **Conditions:** Works for `ReadFromMergeTree`, `ReadFromObjectStorageStep`, `ReadFromFile` and `ReadFromMemoryStorageStep` (`canUseLazyMaterialization`). The limit must be non-zero, without `WITH TIES`, and within the configured limit. There is no `arrayJoin` in the chain. A `LIMIT` without sorting is allowed only for `FINAL` with a filter. Read in order without a filter is skipped. The pass does not descend below a `LogicalExchangeStep`.
- **Notes:** After a successful rewrite, the transformed subtree gets `tryMergeExpressions`/`tryMergeFilters` and `optimizeLazyFinal`. The join variant `optimizeLazyMaterialization3` runs earlier, before this range, while the joins are still logical.

#### P2.55. `optimizeLazyFinal`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeLazyFinal.cpp`
- **Enabled by:** `query_plan_optimize_lazy_final` (default `0`); not under `make_distributed_plan`. The thresholds are `max_rows_for_lazy_final` (default `10000000`), `max_bytes_for_lazy_final` (default `256000000`) and `min_filtered_ratio_for_lazy_final` (default `0.5`).
- **Rewrite:** For a filtered `FINAL` read of a `ReplacingMergeTree`, the parts are first split into non-intersecting parts, which need no `FINAL` and are filtered by `is_deleted = 0`, and intersecting parts. For the intersecting parts, a sub-plan reads the filter and primary key columns without `FINAL` into a set through `CreatingSetStep`. `LazyFinalKeyAnalysisStep` then re-runs the index analysis with `PK IN set`. `InputSelectorStep` chooses the lazy `FINAL` read (`LazyReadReplacingFinalSource` and `JoinLazyColumnsStep`) if enough marks were filtered, and the original read otherwise.
- **Example:** `SELECT * FROM rmt FINAL WHERE status = 'x'` ⇒ `Union(non-intersecting read, InputSelector(signal = set plan, true = lazy FINAL, false = original FINAL read))`.
- **Conditions:** The table is a `ReplacingMergeTree` with a non-empty primary key. There is a `WHERE`, `PREWHERE` or row policy, no stateful function in the filter, no projection, no distributed bucket read, and no early-exit `LIMIT`/`DISTINCT` above it. The pass is not already under an `InputSelectorStep`. Read-in-order reads only use the full non-intersecting replacement.
- **Notes:** It runs on leaving each node of the same traversal as entry P2.54, also inside subtrees that lazy materialization transformed.

#### P2.56. `tryMergeExpressions` (final merge)
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeTree.cpp` (calls into `mergeExpressions.cpp`)
- **Enabled by:** `query_plan_merge_expressions` (default `1`) and `query_plan_enable_optimizations` (default `1`)
- **Rewrite:** Merges adjacent `ExpressionStep`s left by the passes above. `PREWHERE` replaces a fully consumed filter with an expression, and lazy materialization adds an expression above `JoinLazyColumnsStep`.
- **Example:** `Expression → Expression → JoinLazyColumns` ⇒ `Expression → JoinLazyColumns`.
- **Conditions:** It needs plan optimizations on. This keeps mutation chains unmerged, because each mutation is one expression step. Without this merge, a re-optimized plan-based parallel replicas fragment would not match this plan for automatic parallel replicas.

#### P2.57. `updateQueryConditionCache` (re-walk)
- **Source:** `src/Processors/QueryPlan/Optimizations/updateQueryConditionCache.cpp`
- **Enabled by:** `use_query_condition_cache` (default `1`), here only if join runtime filters were added, predicates were propagated across joins, or lazy materialization was applied
- **Rewrite:** Sets the query condition cache key (`setConditionForQueryConditionCache`) on the `FilterStep` above each `ReadFromMergeTree`/`ReadFromMemoryStorageStep` again, because the merges above rebuilt the `FilterStep`s and dropped the key.
- **Example:** `Filter(x > 5) → ReadFromMergeTree` ⇒ the same plan, with the filter tagged to record granules without matches.
- **Conditions:** A single deterministic filter output; time conditions derived from `now()` are allowed with `use_query_condition_cache_for_time_conditions`. No `FINAL` and no `arrayJoin`. TopK reads are skipped unless `use_query_condition_cache_for_top_k` is set.

#### P2.58. `force_optimize_projection` / `force_optimize_projection_name` check
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeTree.cpp`
- **Enabled by:** `force_optimize_projection` (default `0`) or `force_optimize_projection_name` (default `''`), both only with `optimize_use_projections = 1`
- **Rewrite:** None; this is an enforcement check. If the plan reads a `MergeTree` table and no projection was applied, it throws `PROJECTION_NOT_USED`. If the named projection was not applied, it throws `INCORRECT_DATA`. The message includes the rejection reasons that entries P2.32 and P2.36 collected.
- **Example:** `SET force_optimize_projection = 1; SELECT * FROM t WHERE non_key = 1` ⇒ exception.
- **Conditions:** Skipped when the context sets `skipsForcedProjectionCheck`. The rejection reasons can be hidden (`hide_projection_reject_reasons`).

#### P2.59. `optimizeWindowByLayers`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeWindowByLayers.cpp`
- **Enabled by:** `optimize_read_in_order` (default `1`), requires `query_plan_enable_optimizations`; not under `make_distributed_plan`
- **Rewrite:** A window `FinishSorting` with `PARTITION BY` over a read in order is changed so the read is split into primary-key layers (`splitIntersectingPartsRangesIntoLayers`). Rows with equal window partition keys stay in one layer, and the sorting becomes `convertToPartitionedFinishSorting`. Each layer is merged by itself and needs no global merge and scatter.
- **Example:** `SELECT k, sum(v) OVER (PARTITION BY k ORDER BY ts) FROM t` with `ORDER BY (k, ts)` ⇒ a layered read and a partitioned `FinishSorting`.
- **Conditions:** The read is in order with direction `1`, uses several streams, and has no `FINAL`, no parallel reading or replicas, no distributed buckets, and no per-partition ports. No limit or limit-by hint on the sorting. The `PARTITION BY` contains table columns that determine a primary-key prefix (without `NaN`-capable types). The layer prefix is capped by the read-in-order prefix.
- **Notes:** It runs before `applyOrder`, because the layered sorting keeps one stream per layer.

#### P2.60. `applyOrder`
- **Source:** `src/Processors/QueryPlan/Optimizations/applyOrder.cpp` (calls `enableMemoryBoundMerging.cpp`)
- **Enabled by:** always. The sorting conversion uses `optimize_sorting_by_input_stream_properties` (default `1`), requires `query_plan_enable_optimizations`; the `DISTINCT` part uses `optimize_distinct_in_order` (default `1`).
- **Rewrite:** A bottom-up pass that propagates sorting properties (per stream or global) from sources, in-order aggregations, `MergingAggregatedStep`, sortings and `full_sorting_merge` joins. With these properties:
  - a `Full` `SortingStep` becomes `FinishSorting` on the common prefix;
  - a `DistinctStep` or `LimitByStep` (also `NegativeLimitByStep`) switches to in-order mode;
  - the final `DISTINCT` or a spilling `LIMIT BY` is told to preserve the input order;
  - memory-bound merging is enabled for remote reads under `MergingAggregatedStep`.
- **Example:** `SELECT * FROM (SELECT * FROM t ORDER BY a) ORDER BY a, b` ⇒ the outer `Sorting` becomes `FinishSorting(prefix a)`.
- **Conditions:** A partitioned `FinishSorting` does not advertise its order, to avoid deadlock. `parallel_full_sorting_merge` joins advertise no order.

#### P2.61. `optimizeLimitForAggregationInOrder`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeLimitForAggregationInOrder.cpp`
- **Enabled by:** `optimize_aggregation_in_order_limit` (default `1`), requires `query_plan_enable_optimizations`. It only acts on aggregations in order, which need `optimize_aggregation_in_order`.
- **Rewrite:** For `Limit → Sorting → AggregatingStep (in order)`, with transparent steps in between, where the `ORDER BY` is a prefix of the group-by sort description, it sets a limit hint on the aggregation (`setLimitHint`), so it stops after enough groups.
- **Example:** `SELECT a, count() FROM t GROUP BY a ORDER BY a LIMIT 10` with `optimize_aggregation_in_order = 1`.
- **Conditions:** No `WITH TIES` and no read-till-end. The aggregation is final, without overflow row or `GROUPING SETS`. No `TotalsHavingStep`, `ExtremesStep`, `WindowStep` or query result cache step in between. Expressions must pass the sort columns through unchanged.
- **Notes:** It must run after `applyOrder`, which converts the `SortingStep` to `FinishSorting`.

#### P2.62. `applyStreamDisjointness`
- **Source:** `src/Processors/QueryPlan/Optimizations/applyStreamDisjointness.cpp`
- **Enabled by:** always. Each consumer has its own gate: `allow_parallel_distinct` (default `1`), `allow_distinct_partitions_independently`, `allow_window_partitions_independently`, `allow_limit_by_partitions_independently`, `allow_creating_set_partitions_independently` and `allow_aggregate_partitions_independently` (all default `1`).
- **Rewrite:** Propagates a "streams are disjoint by key" property bottom-up through unary steps. Its sources are per-partition reads (entries P2.38 to P2.43) and window hash scatters. Its consumers use it as follows:
  - the final `DISTINCT` skips its merge (`skipStreamMerging`) or switches to parallel hash `DISTINCT` (`enableParallelDistinct`);
  - a window sorting skips its scatter (`skipScatterByPartition`);
  - `LIMIT BY` skips its merge;
  - `CreatingSetStep` gets a preliminary `DISTINCT` (`enablePreliminaryDistinct`);
  - `AggregatingStep` skips its merge (`skipMerging`).

  A preliminary `DISTINCT` over a finite read also coalesces its output.
- **Example:** `SELECT DISTINCT d FROM t` with `PARTITION BY d` ⇒ the final `DISTINCT` deduplicates each partition stream without a merge.
- **Conditions:** Joins and unions reset the property. `max_rows_to_group_by` and sort size limits block reuse. The cost heuristics apply unless forced.

#### P2.63. `optimizeMultiwayMergeJoin`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeMultiwayMergeJoin.cpp`
- **Enabled by:** `query_plan_join_multiway_merge` (default `0`, experimental); not under `make_distributed_plan`
- **Rewrite:** Replaces a subtree of `full_sorting_merge` `INNER ALL` joins whose keys are all equal to each other with one `MultiwayMergeJoinStep` over all the leaf inputs. The intermediate merge-join sorts and pure projections are dropped, and every leaf keeps its own sort.
- **Example:** `a JOIN b ON a.k = b.k JOIN c ON b.k = c.k` with `join_algorithm = 'full_sorting_merge'` ⇒ `MultiwayMergeJoin(sort(a), sort(b), sort(c))`.
- **Conditions:** Every output row must combine leaf rows with equal key tuples, and every output column must come from one leaf (`isValidGroup`). No `arrayJoin` in the connecting projections.
- **Notes:** It runs before `optimizeJoinByShards`, which then shards all inputs of the multiway join by the same ranges.

#### P2.64. `optimizeJoinByShards`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeJoinByShards.cpp`
- **Enabled by:** `query_plan_join_shard_by_pk_ranges` (default `1`)
- **Rewrite:** When the join keys contain a common primary-key prefix of the leftmost `MergeTree` read on both sides, all parts of all sources are split together into primary-key range layers. Each read outputs one port per layer, and the joins are executed per shard (`enableJoinByLayers`). The merge-join sortings sort each shard independently. Chains of joins are supported, using the minimum common prefix.
- **Example:** `SELECT * FROM a JOIN b ON a.id = b.id`, both `ORDER BY id` ⇒ N independent joins, each over one id range of `a` and `b`.
- **Conditions:** A single equality clause and no `ASOF`. The kind is `LEFT`, `RIGHT`, `INNER` or `FULL`; `RIGHT` and `FULL` end the chain. The reads have no `FINAL`, no parallel reading, no distributed buckets and no per-partition ports. Only `Expression`/`Filter`/preliminary `DISTINCT`/hash join steps lie on the path. `join_use_nulls` is not supported.

#### P2.65. `optimizeJoinByPartitions`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeJoinByShards.cpp`
- **Enabled by:** `query_plan_join_shard_by_partitions` (default `0`, experimental)
- **Rewrite:** For a hash join of two `MergeTree` reads partitioned by the same function of the join keys, the partitions are grouped into layers, one port per layer on both reads. The join runs port by port, with an independent hash table per group (`IJoin::cloneForShard`). Partitions that exist on one side only, and cannot produce output, are not read.
- **Example:** `l JOIN r ON l.date = r.date`, both `PARTITION BY toYYYYMM(date)`.
- **Conditions:** The inputs read `MergeTree` directly. A hash join (also one that can spill). Every part must be in the partition that the current partition key gives on its minmax values; types that could have been `Enum` are refused. The pass runs after `optimizeJoinByShards`, which claims its reads first.

#### P2.66. `markSealGatedReading`
- **Source:** `src/Processors/QueryPlan/Optimizations/markSealGatedReading.cpp`
- **Enabled by:** `enable_join_seal_gated_reading` (default `0`, experimental). It needs join runtime filters (`enable_join_runtime_filters`, default `1`).
- **Rewrite:** Marks the probe-side read of a hash join so that it is gated on the completion ("seal") of the build-side runtime filters. Once they are sealed, the read refines its mark ranges by the exact key values or the range envelope. It covers the longest primary-key prefix that this join's filters cover.
- **Example:** `SELECT … FROM big JOIN small ON big.pk = small.k` ⇒ `big` is not read until the filter of `small` is complete, and then only the matching mark ranges are read.
- **Conditions:** The join pipeline is `FillRightFirst`, not a set-operation join. The probe input is a plain read, without `FINAL` and without parallel reading. The covering filters are built by this join, can become positive predicates (no anti filter) and record exact values.
- **Notes:** It runs after the runtime filters were pushed into the read, because the mark is detected from the `__applyFilter` conjunct of the read's own filter.

#### P2.67. `optimizeParallelFullSortingMergeJoin`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeJoinByShards.cpp`
- **Enabled by:** `join_algorithm` containing `parallel_full_sorting_merge` and actually selected (default `'direct,hash,inequality'`, so off). It uses `max_threads` shards and never runs under `make_distributed_plan`.
- **Rewrite:** The pre-join full sorts of both sides scatter rows by the hash of the join keys into independent partitions (`convertToScatteredFullSort`), and the merge join runs shard by shard (`enableJoinByLayers`). The output is unordered.
- **Example:** `SET join_algorithm = 'parallel_full_sorting_merge'; SELECT … FROM a JOIN b USING k` ⇒ `max_threads` merge joins.
- **Conditions:** `FullSortingMergeJoin::isParallel`, not `ASOF`, at least two shards.

#### P2.68. `disableSpreadingSmallReadUnderFullSorting`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** always
- **Rewrite:** Under a `Full` sorting without `LIMIT` or `PARTITION BY`, which merges all its streams on one thread, it disables `allow_spreading_small_read` on the `MergeTree` reads that feed it. A small read then keeps its default stream count instead of being cut into more, smaller tasks.
- **Example:** `SELECT * FROM small_t ORDER BY x`.
- **Conditions:** Only reads reached through `Union`, `Expression`/`Filter`/`ArrayJoin`/`FilledJoin`/sets steps, or the probe side of a non-parallel `FillRightFirst` join.
- **Notes:** It runs after every pass that converts a full sorting or gives it partitions.

#### P2.69. `applyGroupByTopKOfInitiator`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeGroupByTopK.cpp`
- **Enabled by:** `enable_group_by_top_k_optimization` (default `1`), requires `query_plan_enable_optimizations`. Also `distributed_group_by_top_k` (internal; non-zero only on a parallel replicas follower, set by the initiator).
- **Rewrite:** On a parallel replica, whose plan is rooted at a partial aggregation (possibly below `CreatingSetsStep`/`BlocksMarshallingStep`), it applies the top-K heap to the partial `AggregatingStep` by all keys with the `K` that the initiator sent.
- **Example:** a follower of `SELECT k, count() FROM t GROUP BY k LIMIT 10` keeps at most a bounded set of groups.
- **Conditions:** Not under `make_distributed_plan`, and the root passes `validateAggregatingStep(final = false)`.

#### P2.70. `tryOptimizeGroupByTopK`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeGroupByTopK.cpp`
- **Enabled by:** `enable_group_by_top_k_optimization` (default `1`), requires `query_plan_enable_optimizations`. Also `query_plan_max_limit_for_top_k_optimization` (default `1000`).
- **Rewrite:** For `Limit → [Sorting(Full)] → [Expression] → AggregatingStep`, where the `ORDER BY` is a prefix of the keys (or there is no `ORDER BY`), the aggregation keeps only a top-K heap of groups (`applyTopKOptimization`). Without a sorting, a synthetic sort is added. It can also attach a dynamic threshold filter to the read (`enable_group_by_top_k_dynamic_filtering`). Over a `MergingAggregatedStep` of parallel replicas, with no `ORDER BY`, it applies the heap to the local aggregation and sends `K` to the replicas through `distributed_group_by_top_k` (`tryOptimizeGroupByTopKOverRemoteMerge`).
- **Example:** `SELECT k, count() FROM t GROUP BY k ORDER BY k LIMIT 10`.
- **Conditions:** No `WITH TIES` and no read-till-end. `limit ≥ 1`, `limit ≤ query_plan_max_limit_for_top_k_optimization` (unless that setting is `0`) and `limit ≤ TopKParams::max_k`. No `arrayJoin` in between. Not under `make_distributed_plan`. Skipped when hash table statistics predict at most `1.5 * limit` groups.
- **Notes:** It runs after every pass that can rewrite aggregation, sorting, projections, distributed fragments or parallel replicas, so nothing later has to retract the heap.

#### P2.71. `tryPushHavingPrefilterIntoAggregation`
- **Source:** `src/Processors/QueryPlan/Optimizations/aggregationHavingPrefilter.cpp`
- **Enabled by:** `query_plan_aggregation_having_prefilter` (default `1`), requires `query_plan_enable_optimizations`
- **Rewrite:** For `Filter(HAVING count() <cmp> const AND …) → AggregatingStep`, the bound on `count()` is installed in the aggregation. While a two-level bucket is converted to chunks, groups whose count cannot satisfy the bound are skipped before their keys are materialized and finalized.
- **Example:** `SELECT k FROM t GROUP BY k HAVING count() > 100`.
- **Conditions:** Not under `make_distributed_plan` or `serialize_query_plan`. The aggregation is final, with keys, no `GROUPING SETS`, no overflow row, no `only_merge`, not in order, no skipped merging, and no top-K or bucket top-K. The filter has no `arrayJoin` and is not sensitive to the evaluation count. Only a no-argument `count()` qualifies.
- **Notes:** This changes semantics in edge cases, which is documented: a conjunct that would throw on rejected groups is not evaluated. `compatibility` < `26.10` turns it off. It runs after `tryOptimizeGroupByTopK`, and refuses an aggregation that has `top_k`.

#### P2.72. `considerEnablingParallelReplicas`
- **Source:** `src/Processors/QueryPlan/Optimizations/considerEnablingParallelReplicas.cpp`
- **Enabled by:** `automatic_parallel_replicas_mode` (default `0`; `1` = switch, `2` = only collect statistics). It requires `enable_parallel_replicas`, `parallel_replicas_local_plan = 1`, `enable_shared_storage_snapshot_in_query = 1` and `cluster_for_parallel_replicas`. The threshold is `automatic_parallel_replicas_min_bytes_per_replica`.
- **Rewrite:** Builds a parallel-replicas variant of the plan with `query_plan_with_parallel_replicas_builder` and matches its boundary to the single-node plan by node hashes. It instruments the matched node to collect dataflow statistics, then uses statistics collected in earlier executions to decide whether parallel replicas pay off. If they do, the plan is replaced with the parallel-replicas plan (`replaceNodeWithPlan`). Boundaries are remembered per plan (`automatic_parallel_replicas_remember_boundary`).
- **Example:** a large aggregation over `MergeTree` that was measured as reading many bytes ⇒ switched to plan-based parallel replicas on the next execution.
- **Conditions:** No forced projection. The root is not a set-building `CreatingSetStep`, and there is no `DelayedMaterializingCTEsStep`. The largest read is above the byte threshold (mode `1`). All instrumented steps support statistics collection.
- **Notes:** It runs after every pass that changes the plan, so that it measures and switches the settled plan.

#### P2.73. `optimizeAggregationInOrderLayers`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** `optimize_aggregation_in_order` (default `0`), requires `query_plan_enable_optimizations`; not under `make_distributed_plan`
- **Rewrite:** For an in-order `GROUP BY` whose keys are table columns that cover a primary-key prefix, it splits the read into layers that share no group (`splitReadInOrderIntoLayers`, "like streams"). The aggregation then skips merging (`skipMerging`). For the in-order `uniqExact` from entry P2.37, it applies the layer split, or clears the in-order mode if the read changed and has several streams.
- **Example:** `SELECT a, count() FROM t GROUP BY a` in order ⇒ the layers are aggregated in parallel without `FinishAggregatingInOrderTransform`.
- **Conditions:** In order, without explicit sorting, `GROUPING SETS`, memory-bound merging or `max_rows_to_group_by`. No small limit hint. Read direction `1`, no parallel reading, no distributed buckets, no per-partition ports, no masking policy. Not too many parts, and the statistics show few rows per group (`hasManyRowsPerGroup` is false).
- **Notes:** It runs after every pass that can replace the read.

#### P2.74. `useShuffleForOrderByRand`
- **Source:** `src/Processors/QueryPlan/Optimizations/useShuffleForOrderByRand.cpp`
- **Enabled by:** `query_plan_use_shuffle_for_order_by_rand` (default `1`), requires `query_plan_enable_optimizations`; not under `make_distributed_plan`
- **Rewrite:** A `Full` `SortingStep` by a single key that is computed only as `rand()` or `rand64()` in the `ExpressionStep` right below is replaced by a `ShuffleStep`. The step shuffles the rows in O(n) and fills the key column with sorted random keys of the same distribution.
- **Example:** `SELECT * FROM t ORDER BY rand() LIMIT 100` ⇒ `Shuffle → Expression(rand())`.
- **Conditions:** No partitions, no merge-join sorting, no TopK threshold tracker, no `WITH FILL` and no collation. No external-sort thresholds and no size limits. The key is not used elsewhere, and its type is `UInt32`/`UInt64`; `rand64` with a `LIMIT` is excluded.
- **Notes:** It runs late, so that every pass that works with `SortingStep` has already run.

#### P2.75. `useConcatForReadInOrderOfSinglePart`
- **Source:** `src/Processors/QueryPlan/Optimizations/optimizeReadInOrder.cpp`
- **Enabled by:** always for executable plans: not under `make_distributed_plan`, and not in the automatic parallel replicas probe plan (`query_plan_optimize_primary_key` is internal and on by default)
- **Rewrite:** A `FinishSorting`/`PartialSorting` whose streams come, in order, from consecutive ranges of one data part (through stream-preserving steps) is marked so that the streams are concatenated instead of merged (`setInputStreamsAreConsecutiveRanges`). The same applies to the branches of a `UnionStep` (`concatStreamsOfInputs`) and to `ReadFromMerge` children.
- **Example:** `SELECT * FROM t WHERE f(x) ORDER BY pk` over a single part with `PREWHERE` ⇒ concatenated streams instead of a k-way merge.
- **Conditions:** The read is in order with direction `1`, with no `FINAL`, no per-partition ports, no parallel replicas and no distributed buckets. It has a `PREWHERE` or row policy, does not emit virtual rows, and reads exactly one part without layers. Buffering is on and `read_in_order_max_bytes_to_prefetch` is non-zero. No limit and no limit-by hint.

#### P2.76. `disableCompilationOverAtMostOneRow`
- **Source:** `src/Processors/QueryPlan/Optimizations/disableCompilationOverAtMostOneRow.cpp`
- **Enabled by:** always. It affects JIT, `compile_expressions` (default `1`).
- **Rewrite:** Disables JIT compilation (`disableCompilation`) of an `ExpressionStep` whose input has at most one row (`isUniqueByColumns` with no columns), because compilation cannot pay off there.
- **Example:** `SELECT sum(x) * 2 + 1 FROM t` ⇒ the expression above the aggregation without keys is not compiled.
- **Conditions:** The step has one child and no `arrayJoin`.

#### P2.77. `allowReadingShardsFromSeveralReplicas`
- **Source:** `src/Processors/QueryPlan/Optimizations/allowReadingShardsFromSeveralReplicas.cpp`
- **Enabled by:** always. It is effective only with offset-based parallel replicas (`parallel_replicas_mode` = `sampling_key`/`custom_key_sampling`/`custom_key_range`, `enable_parallel_replicas > 0`, `max_parallel_replicas > 1`).
- **Rewrite:** For each `ReadFromRemote`, it looks at the first consumer that does not just pass the streams on (that is, not `Expression`/`Filter`/`Union`). If that consumer ignores the stream order (hash aggregation, non-memory-bound merge, full sort), several replicas may read one shard (`PoolMode::GET_MANY`). Otherwise one replica is used per shard.
- **Example:** `SELECT k, count() FROM dist GROUP BY k` ⇒ each shard is read from several replicas.
- **Conditions:** If the same read feeds several consumers, all of them must allow it.
- **Notes:** It runs last, because it reads the final consumers of every remote read.

#### P2.78. `removeSetsOfAlwaysFalseScope`
- **Source:** `src/Processors/QueryPlan/Optimizations/addPlansForSets.cpp`
- **Enabled by:** always. It is part of `addStepsToBuildSets`, which runs with the internal `build_sets` (default true), outside `make_distributed_plan`.
- **Rewrite:** If a `DelayedCreatingSetsStep` sits above a constant always-false `FilterStep` or a `LIMIT 0` (through `Expression`, `Extremes`, `BlocksMarshalling` and nested delayed-sets steps), its input is replaced by `ReadNothingStep` and its sets are detached, so they are never built.
- **Example:** `SELECT * FROM t WHERE 0 AND x IN (SELECT …)` ⇒ the subquery set is not built.
- **Conditions:** The `LIMIT` is not read-till-end, and the input cannot produce totals (`canProduceTotals`).
- **Notes:** It runs on entering each node, before `addPlansForSets` runs on the same node.

#### P2.79. `addPlansForSets`
- **Source:** `src/Processors/QueryPlan/Optimizations/addPlansForSets.cpp`
- **Enabled by:** always (`build_sets`, internal, default true); not under `make_distributed_plan`, where the initiator builds the sets and ships their values
- **Rewrite:** Replaces each `DelayedCreatingSetsStep` with a `CreatingSetsStep` ("Create sets before main query execution"). The step's children are the main input and the optimized plans that build each set (`DelayedCreatingSetsStep::makePlansForSets`).
- **Example:** `SELECT * FROM t WHERE x IN (SELECT y FROM u)` ⇒ `CreatingSets → [main plan, CreatingSet ← plan of u]`.
- **Conditions:** It runs bottom-up, on leaving each node.
- **Notes:** It runs before `resolveMaterializingCTEs`, so that a synchronous `buildSetInplace` can materialize a referenced CTE through the safety-net `DelayedMaterializingCTEsStep` that `forceMaterializeCTE` planted.

#### P2.80. `resolveMaterializingCTEs`
- **Source:** `src/Processors/QueryPlan/Optimizations/addPlansForMaterializingCTEs.cpp`
- **Enabled by:** always (`materialize_ctes`, internal, default true); not under `make_distributed_plan`. Such steps exist only with `enable_materialized_cte` (default `0`, experimental).
- **Rewrite:** The first traversal optimizes the plan of every materialized CTE referenced by a `DelayedMaterializingCTEsStep` (`optimizePlans`). The second traversal replaces each such step with a `MaterializingCTEsStep` ("Materialize CTEs before main query execution"). Its children are the plans of the CTEs that were not already materialized in place.
- **Example:** `WITH c AS MATERIALIZED (SELECT …) SELECT * FROM c JOIN c AS c2 …` ⇒ `MaterializingCTEs → [main plan, plan of c]`.
- **Conditions:** The second traversal is skipped when the first one found no `DelayedMaterializingCTEsStep`.

**Optimization files not reached from this range:** `optimizeMinMaxFromStatistics.cpp` (`tryMinMaxFromFormatStatistics`, `optimize_min_max_from_files`), `aggregationBucketTopK.cpp` (`tryPushBucketTopKIntoAggregation`, `query_plan_aggregation_bucket_top_k`) and `optimizeTopK.cpp` (`tryOptimizeTopK`) are first-pass optimizations registered in `getOptimizations` in `Optimizations.h`. `optimizeTopK.cpp` also provides `installTopKDynamicFilter` (entry P2.47). `optimizeDirectReadFromTextIndex.cpp` (`processAndOptimizeTextIndexFunctions`) and `optimizeLazyMaterialization3.cpp` are called earlier in `optimizeTreeSecondPass`, before `lowerArrayJoinFunctions`. Column-statistics min/max aggregates are a candidate inside `optimizeUseAggregateProjections` (entry P2.32). `enableMemoryBoundMerging.cpp` is called from `applyOrder` (entry P2.60).

## 4. Rewrites outside the two pass managers

The entries are grouped by area. Each setting default was checked against its `DECLARE` in `src/Core/Settings.cpp`. "No setting" means the rewrite always applies when its preconditions hold.

### 4.A Planner-level rewrites (`src/Planner/`)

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

### 4.B Other single-node rewrites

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

### 4.C `PREWHERE` candidate selection

#### `MergeTreeWhereOptimizer`
- **Source:** `src/Storages/MergeTree/MergeTreeWhereOptimizer.cpp`. Invoked only from the plan pass `optimizePrewhere` (`src/Processors/QueryPlan/Optimizations/optimizePrewhere.cpp`), not from the Planner.
- **Enabled by:** `optimize_move_to_prewhere` (default `true`). With `FINAL`, also `optimize_move_to_prewhere_if_final` (default `true`). Tuned by `move_all_conditions_to_prewhere` (default `true`), `move_primary_key_columns_to_end_of_prewhere` (default `true`), `allow_reorder_prewhere_conditions` (default `true`), `optimize_move_to_prewhere_respect_short_circuit` (default `true`), `enable_multiple_prewhere_read_steps` (default `true`), `use_statistics` and `apply_string_filters_during_scan`. An existing `PREWHERE` is extended only with `optimize_prewhere_after_pushdown` (default `false`).
- **Rewrite:** Moves conjuncts of the filter `ActionsDAG` above the read into `PREWHERE`:
  1. `analyzeImpl` flattens the `AND` chain. Conjuncts that read the same column set are grouped (by physical column when a condition that may throw follows a guard).
  2. A conjunct is not viable if it is constant, reads `arrayJoin` results, contains `GLOBAL IN`, reads non-sorting-key columns under `FINAL`, reads columns without `PREWHERE` support, or reads all queried columns. The last rule has an exception for a string scan filter or `__topKFilter`.
  3. Candidates are ordered by the tuple (`!viable`, `expensive`, `!good`, `-min_position_in_primary_key`, `is_runtime_filter`, `bytes_per_rejected_row`, number of columns). "Good" means `column = constant` beyond a threshold. `bytes_per_rejected_row` is cost / (1 − selectivity) when statistics exist, otherwise the column size.
  4. `optimizeImpl` moves the best viable candidate greedily. An expensive one is moved only when nothing cheaper remains. A must-follow condition is moved only after the conditions before it. Without `move_all_conditions_to_prewhere`, it stops once the moved columns exceed 10% of the queried bytes (25% of the queried columns for compact parts).
  5. Primary-key conditions are put at the end of `PREWHERE`.

### 4.D Distributed query rewrites (`StorageDistributed`, `buildQueryTreeForShard`, `ClusterProxy`)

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

### 4.E External databases

#### `transformQueryForExternalDatabase`
- **Source:** `src/Storages/transformQueryForExternalDatabase.cpp`. Called by `StorageMySQL`, `StoragePostgreSQL`, `StorageSQLite`, `StorageMSSQL`, `StorageOracle` and `StorageXDBC`.
- **Enabled by:** always for these engines; `external_table_strict_query` (default `false`), `external_storage_push_down_limit` (default `true`)
- **Rewrite:** Builds a new `SELECT <used columns> FROM db.table [WHERE ...] [LIMIT ...]` from the query tree (`getASTForExternalDatabaseFromQueryTree`).
  - Constant subexpressions are folded with `TreeRewriter::analyze`.
  - Only the compatible conjuncts of `WHERE` (and `PREWHERE`) are pushed down. The checks cover the dialect: `NUL` bytes, escaping, non-finite floats, `UUID` ranges, `Array`/`Map` literals, `NULL` members of `IN` sets, and the MSSQL literal range. `NULL` members are removed from `IN` sets where possible.
  - `LIMIT` (as `offset + length`) is pushed down only when the whole `WHERE` was copied and the query shape passes `isLimitPushDownSafe`.
  - With `external_table_strict_query`, an expression that cannot be pushed down throws instead of being evaluated locally.

### 4.F Legacy `TreeRewriter` / `TreeOptimizer`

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

## 5. The Cascades optimizer

**Source:** `src/Processors/QueryPlan/Optimizations/Cascades/` (`ARCHITECTURE.md`, `Optimizer.cpp`, `Rule.h`, `Task.cpp`, `Memo.cpp`, `Group.cpp`, `Cost.cpp`, `Properties.cpp`, `StatisticsDerivation.cpp`, `Rules/*.cpp`).

### 5.1 When it runs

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

### 5.2 Algorithm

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

### 5.3 Rules (registered in `CascadesOptimizer::CascadesOptimizer`, `Optimizer.cpp`)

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

## 6. Appendix: comments and docs that disagree with the code

While writing this overview we found these places where a code comment or a setting's documentation does not match what the code does. The entries above describe the code.

| Where | Says | Code does |
|---|---|---|
| `optimize_extract_common_expressions` documentation (`src/Core/Settings.cpp`) | Extracts common expressions in `WHERE`, `PREWHERE`, `ON`, `HAVING` and `QUALIFY` | Only `WHERE`, `PREWHERE` and `JOIN ON`; a `TODO` in `LogicalExpressionOptimizerPass.cpp` (around line 2197) says `HAVING`/`QUALIFY` are not done |
| Header comment of `RegexpFunctionRewritePass` | Rewrites `replaceRegexpOne` to `extract`, and drops a `^.*` prefix | Neither rewrite is implemented |
| `query_plan_merge_expressions` documentation | "merges consecutive filters" | Merges `Expression → Expression` and `Filter → Expression`; consecutive filters are `mergeFilters` (`P1.10`) |
| Comment on `tryMergeFilters` in `Optimizations.h` | "breaks short-circuit logic, so it is disabled for now" | Enabled: `query_plan_merge_filters` defaults to `true` |
| Comment in `pushDownVolumeReducingFunctions.cpp` (around line 429) | The wide argument may be `String`/`FixedString`/`Array`/`Map` | Only `String`/`FixedString` arguments are accepted (`isSupportedArgumentType`, lines 29–60) |
| `optimizeJoinLegacy` table swap (`optimizeJoin.cpp`) | Swaps join sides according to `JoinStep::swap_join_tables` | `swap_join_tables` defaults to `false` and nothing assigns it, so this path never swaps; `query_plan_join_swap_table` acts only through join reordering (`chooseJoinOrder`) |
