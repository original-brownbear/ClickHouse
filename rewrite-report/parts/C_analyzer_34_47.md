#### 34. `OrderByTupleEliminationPass`
- **Source:** `src/Analyzer/Passes/OrderByTupleEliminationPass.cpp`
- **Enabled by:** always (no setting)
- **Rewrite:** Splits an `ORDER BY` element that is a `tuple` call into one sort element per tuple element. Each new element gets the direction, `NULLS` direction and collator of the original.
- **Example:** `SELECT * FROM t ORDER BY (a, b) DESC` → `SELECT * FROM t ORDER BY a DESC, b DESC`
- **Conditions:** The element is skipped if it has `WITH FILL`, or if the tuple is itself a `GROUP BY` key read after aggregation (its arguments no longer exist there; the `group_by_use_nulls` `Nullable` copy of a key counts too). It is also skipped if it has `COLLATE` and some tuple element's column type does not support collation.
- **Notes:** Runs right before `OrderByLimitByDuplicateEliminationPass` (37), so duplicates that the split creates (`ORDER BY (a, b), a`) are removed there.

#### 35. `OptimizeLimitByFunctionKeysPass`
- **Source:** `src/Analyzer/Passes/OptimizeLimitByFunctionKeysPass.cpp`
- **Enabled by:** `optimize_limit_by_function_keys` (default `1`)
- **Rewrite:** Removes every `LIMIT BY` key that is a deterministic function of the other `LIMIT BY` keys. Such a key does not change the grouping.
- **Example:** `SELECT * FROM t LIMIT 2 BY x, x + 1` → `SELECT * FROM t LIMIT 2 BY x`
- **Conditions:** It shares the helper `removeKeysThatAreFunctionsOfOtherKeys` (`OptimizeKeyExpressionsUtils.cpp`) with `GROUP BY`. The key must be an ordinary function with at least one argument, and every column it reads must be one of the other keys. Every function on the path must be deterministic in the scope of the query and not stateful (`rand64(x)` is kept). Aggregate and window keys are never removed. A key whose type can hold floats (`0.` vs `-0.`, NaN bit patterns), `Dynamic`, `Variant` or `JSON` does not count as a determining key (`equalKeysCanDiffer`).

#### 36. `OptimizeLimitByInjectiveFunctionsPass`
- **Source:** `src/Analyzer/Passes/OptimizeLimitByInjectiveFunctionsPass.cpp`
- **Enabled by:** `optimize_injective_functions_in_limit_by` (default `1`)
- **Rewrite:** Replaces an injective function in `LIMIT BY` with its non-constant arguments, applied recursively. Constant arguments are dropped.
- **Example:** `SELECT * FROM t LIMIT 1 BY toString(x)` → `SELECT * FROM t LIMIT 1 BY x`; `LIMIT 1 BY tuple(a, b)` → `LIMIT 1 BY a, b`
- **Conditions:** Only ordinary functions where `isInjective` holds for the actual argument columns are unwrapped. Aggregate and window keys are kept. A function is not unwrapped if that would make a `Dynamic` or `Variant` argument a key. A node that is a `GROUP BY` key is kept as it is, because `LIMIT BY` runs after aggregation. Under `group_by_use_nulls` with `ROLLUP`/`CUBE`/`GROUPING SETS`, the `Nullable`-converted copy of a function key is also treated as a key. If unwrapping would leave no key at all, the original list is kept.
- **Notes:** Per the pass's own comment, the result of the `GROUP BY` counterpart (`optimize_injective_functions_in_group_by`, run earlier by `OptimizeGroupByInjectiveFunctionsPass`) is already visible here.

#### 37. `OrderByLimitByDuplicateEliminationPass`
- **Source:** `src/Analyzer/Passes/OrderByLimitByDuplicateEliminationPass.cpp`
- **Enabled by:** always (no setting)
- **Rewrite:** Removes repeated expressions from `ORDER BY` and from `LIMIT BY`, keeping the first occurrence of each. Expressions are compared by structure (local hash and equality), and the sort direction is ignored.
- **Example:** `SELECT * FROM t ORDER BY id, id DESC LIMIT 5 BY id, id` → `SELECT * FROM t ORDER BY id LIMIT 5 BY id`
- **Conditions:** `ORDER BY` elements with `WITH FILL` are always kept and never act as a "seen" key. An element with `COLLATE` is kept, but it is not recorded as seen: values that are equal under the collation can differ, so a later copy of the same expression is not redundant.

#### 38. `TruncateOrderByAfterGroupByKeysPass`
- **Source:** `src/Analyzer/Passes/TruncateOrderByAfterGroupByKeysPass.cpp`
- **Enabled by:** `optimize_truncate_order_by_after_group_by_keys` (default `1`)
- **Rewrite:** In a query with `GROUP BY` and `ORDER BY`, the pass scans the `ORDER BY` prefix. Once that prefix covers all `GROUP BY` keys, each row is unique, so the remaining `ORDER BY` elements are dropped. A key is covered by an element equal to it, or by an injective function whose arguments (recursively) cover it.
- **Example:** `SELECT a, b, sum(x) FROM t GROUP BY a, b ORDER BY a, b, sum(x)` → `... ORDER BY a, b`; `GROUP BY a ORDER BY toString(a), count()` → `ORDER BY toString(a)`
- **Conditions:** It does not apply with `WITH CUBE`, `WITH ROLLUP` or `GROUPING SETS`, or with `LIMIT ... WITH TIES`. It also does not apply if any `ORDER BY` element uses `WITH FILL` or `COLLATE`, or if the projection or `ORDER BY` contains `arrayJoin` (which multiplies rows after aggregation).
- **Notes:** The keys used are the `GROUP BY` keys as left by the earlier `GROUP BY` key passes.

#### 39. `FuseFunctionsPass`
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

#### 40. `ConvertOrLikeChainPass`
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

#### 41. `LikePerfectAffixRewritePass`
- **Source:** `src/Analyzer/Passes/LikePerfectAffixRewritePass.cpp`
- **Enabled by:** `optimize_rewrite_like_perfect_affix` (default `1`)
- **Rewrite:** Rewrites `col LIKE 'prefix%'` to `startsWith(col, 'prefix')` and `col LIKE '%suffix'` to `endsWith(col, 'suffix')`. `NOT LIKE` becomes `NOT startsWith`/`NOT endsWith`.
- **Example:** `WHERE URL LIKE 'https://%'` → `WHERE startsWith(URL, 'https://')`; `WHERE s NOT LIKE '%.com'` → `WHERE NOT endsWith(s, '.com')`
- **Conditions:** Only `like`/`notLike` with a constant `String` pattern, and the left side must be a column node. For prefixes, the pattern must be a non-empty exact prefix followed only by `%`. For suffixes, the pattern is one or more leading `%` followed by a non-empty part with no wildcards. Supported column types are `String`/`FixedString`, alone or inside `Nullable`, `LowCardinality` or `LowCardinality(Nullable)`. The suffix form excludes `FixedString` because of trailing `\0` padding. `ILIKE` is not rewritten. A `group_by_use_nulls` `Nullable` copy of a key stays `Nullable`.

#### 42. `LogicalExpressionOptimizerPass`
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

#### 43. `RewriteAggregateFunctionOrNullPass`
- **Source:** `src/Analyzer/Passes/RewriteAggregateFunctionOrNullPass.cpp`
- **Enabled by:** `optimize_rewrite_aggregate_function_or_null` (default `1`)
- **Rewrite:** Rewrites `sumOrNull`, `avgOrNull`, `minOrNull` and `maxOrNull` into the plain function. For a non-`Nullable` argument the result is `if(count() = 0, NULL, f(x))`; for a `Nullable` argument it is just `f(x)`, because both forms skip NULLs. The plain function is then usable by the query plan's statistics-based answers and by projections.
- **Example:** `SELECT sumOrNull(x) FROM t` → `SELECT if(count() = 0, NULL, sum(x)) FROM t`; `SELECT maxOrNull(nullable_x) FROM t` → `SELECT max(nullable_x) FROM t`
- **Conditions:**
  - The call must be an aggregate call with no `RESPECT/IGNORE NULLS`, no parameters, exactly one argument and a `Nullable` result type (so not for `Array`). The node must not be a `group_by_use_nulls` `Nullable` copy. The new expression must have exactly the original type.
  - It is skipped if a projection of a table in the query stores that `-OrNull` function's state.
  - With `aggregate_functions_null_for_empty = 1` (default `0`), it is skipped when the query text can be analyzed again: when the query reads anything other than local `MergeTree` tables (table functions, views, remote storages), or uses parallel replicas.
- **Notes:** Per the ordering comment in `addQueryTreePasses`, this pass runs after all passes that match plain aggregate functions by name, so those passes still see the `-OrNull` forms. The argument is used as is: `sumOrNull(x + 1)` becomes `sum(x + 1)`, not `sum(x) + count(x)`.

#### 44. `CrossToInnerJoinPass`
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

#### 45. `ShardNumColumnToFunctionPass`
- **Source:** `src/Analyzer/Passes/ShardNumColumnToFunctionPass.cpp`
- **Enabled by:** always (no setting)
- **Rewrite:** Replaces the virtual column `_shard_num` of a remote storage with a call to `shardNum`. If the column is `Nullable`, a `CAST` keeps that type.
- **Example:** `SELECT _shard_num, count() FROM dist GROUP BY _shard_num` → `SELECT shardNum(), count() FROM dist GROUP BY shardNum()`
- **Conditions:** The column source must be a table or table function whose storage is remote (`isRemote`, for example `Distributed` or `remote`). `_shard_num` must be a virtual column of it, and the type must match the result type of `shardNum`.
- **Notes:** This is not really an optimization. The shards do not have the `_shard_num` virtual column, so the column is turned into a function that each shard evaluates locally.

#### 46. `InjectRandomOrderIfNoOrderByPass`
- **Source:** `src/Analyzer/Passes/InjectRandomOrderIfNoOrderByPass.cpp`
- **Enabled by:** `inject_random_order_for_select_without_order_by` (default `0`)
- **Rewrite:** Wraps a top-level `SELECT` that has no `ORDER BY` and no `SHUFFLE` into `SELECT <cols> FROM (<query>) SHUFFLE`. For a top-level `UNION`, each such branch is wrapped separately. Output column names are kept by using internal UUID-suffixed aliases.
- **Example:** `SELECT number FROM numbers(10)` → `SELECT number FROM (SELECT number FROM numbers(10)) SHUFFLE`
- **Conditions:** Only the root query node (subquery depth 0) is affected, not nested subqueries. The wrapper sets `allow_experimental_shuffle_query = 1` on its own context, so replicas accept the injected `SHUFFLE`.
- **Notes:** This is not an optimization but a testing aid: it makes result order random so that tests which depend on implicit row order fail.

#### 47. `DisableParallelReplicasPass`
- **Source:** `src/Analyzer/Passes/DisableParallelReplicasPass.cpp`
- **Enabled by:** runs only when `Context::canUseParallelReplicasOnInitiator` is true, which in practice requires `allow_experimental_parallel_reading_from_replicas` (alias `enable_parallel_replicas`, default `0`) and related conditions
- **Rewrite:** After it meets the first correlated `QueryNode`/`UnionNode` in a depth-first walk, the pass sets `allow_experimental_parallel_reading_from_replicas = 0` in the context of that node. It does the same for every query and union left after that point: its ancestors, including the root, and siblings visited later. Queries and unions left earlier keep parallel replicas.
- **Example:** `SELECT * FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.k = t.k) SETTINGS enable_parallel_replicas = 1` → the same query tree, executed without parallel replicas in the affected scopes
- **Conditions:** It needs a correlated subquery. `disablesParallelReplicasInWholeTree` is a dry-run variant used by the planner: it reports whether every scope loses parallel replicas, and a non-`MergeTree` storage counts as possibly still using them.
- **Notes:** This is not an optimization but a correctness/compatibility pass: parallel replicas do not support correlated subqueries. It does not change the shape of the tree.
