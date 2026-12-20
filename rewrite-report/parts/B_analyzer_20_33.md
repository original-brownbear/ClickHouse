#### 20. `AggregateFunctionsArithmeticOperationsPass`
- **Source:** `src/Analyzer/Passes/AggregateFunctionsArithmeticOperationsPass.cpp`
- **Enabled by:** `optimize_arithmetic_operations_in_aggregate_functions` (default `1`)
- **Rewrite:** Moves an arithmetic operation with one constant operand out of a single-argument aggregate: `sum` accepts `multiply`, `divide` and `divideExact`; `min`, `max` and `avg` also accept `plus` and `minus`. `min` and `max` are swapped when the operation reverses the order: a negative factor or divisor, or `const - x`.
- **Example:** `SELECT sum(a * 2), max(-1 * a), min(10 - a) FROM t` → `SELECT sum(a) * 2, -1 * min(a), 10 - max(a) FROM t`
- **Conditions:** The aggregate name is matched case-insensitively. Exactly one of the two operands is a constant. Both operands must be integer or float. The one exception is `min` and `max`, which also accept a `Date`, `Date32`, `DateTime`, `DateTime64`, `Time`, `Time64` or `Interval` operand, but not a day-or-longer `Interval` combined with a `DateTime`, `DateTime64` or `Time64`. `Decimal`, `Array`, `Tuple` and IP operands are refused. For `multiply`, `divide` and `divideExact`, the constant must be finite and non-zero. Two forms are not rewritten: a constant on the left of `divide` or `divideExact` (`sum(1 / x)`, refused for accuracy), and `divideExact` with an integer result (it keeps the per-row truncation and overflow checks). The rewrite is applied only if the result type stays the same.
- **Notes:** Registered right after `AggregateFunctionOfGroupByKeysPass`, which, per the comment in `addQueryTreePasses`, must run before this pass.

#### 21. `UniqInjectiveFunctionsEliminationPass`
- **Source:** `src/Analyzer/Passes/UniqInjectiveFunctionsEliminationPass.cpp`
- **Enabled by:** `optimize_injective_functions_inside_uniq` (default `1`)
- **Rewrite:** Removes an injective single-argument ordinary function from each argument of `uniq`, `uniqExact`, `uniqHLL12`, `uniqCombined`, `uniqCombined64` and `uniqTheta`. It repeats while the argument is still such a function.
- **Example:** `SELECT uniq(toString(x)) FROM t` → `SELECT uniq(x) FROM t`
- **Conditions:** Injectivity is checked with the actual argument types. For example, `toString` of a date-time in a time zone with a fall-back transition is not injective. Several kinds of rewrite are refused:
  - Functions with more than one argument, such as `tuple(a, b)`.
  - Rewrites that change whether the argument can contain `NULL` (`Nullable`, `Variant`, `Dynamic`), for example `uniq(tuple(x))` with `x Nullable`.
  - Rewrites where the new argument is an aggregate function state that would make `uniq*` merge the states (`tryGetNameWithMergeOfStates`).
  - Rewrites that change the result type (`uniqCombined` with `Nullable` arguments).

#### 22. `IfTransformStringsToEnumPass`
- **Source:** `src/Analyzer/Passes/IfTransformStringsToEnumPass.cpp`
- **Enabled by:** `optimize_if_transform_strings_to_enum` (default `0`)
- **Rewrite:** Casts the constant `String` result arguments of `if` and `transform` to an `Enum8` built from the set of all their values. The values are numbered in sorted order, and `Enum16` is used for 255 or more values. The whole call is wrapped in `toString`, so the result type stays `String`.
- **Example:** `SELECT if(number > 5, 'a', 'b') FROM numbers(10)` → `SELECT toString(if(number > 5, _CAST('a', 'Enum8(\'a\' = 1, \'b\' = 2)'), _CAST('b', 'Enum8(\'a\' = 1, \'b\' = 2)'))) FROM numbers(10)`
- **Conditions:** For `if`: 3 arguments, both branches constants of type `String` (not `Nullable`, not `FixedString`). For `transform`: 4 arguments, a `String` result (possibly `Nullable`), a non-empty constant `Array(String)` as `array_to`, a constant `String` default, and at most 65536 distinct values. The `_CAST` is constant-folded (`foldConstantCast`), so that shards and parallel replicas name the folded constant the same way as the initiator.
- **Notes:** The comment in `addQueryTreePasses` says it runs before the `GROUP BY` key passes, so that the `toString` wrapper can be removed. `toString` of an `Enum` is injective, so `OptimizeGroupByInjectiveFunctionsPass` can unwrap it. The setting description says it is off by default because it "could make inconsistent change in distributed query". While it is on, it disables `optimize_if_transform_const_strings_to_lowcardinality`.

#### 23. `InverseDictionaryLookupPass`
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

#### 24. `OptimizeDateOrDateTimeConverterWithPreimagePass`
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

#### 25. `ComparisonTupleEliminationPass`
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

#### 26. `OptimizeGroupByFunctionKeysPass`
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

#### 27. `OptimizeGroupByInjectiveFunctionsPass`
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

#### 28. `MultiIfToIfPass`
- **Source:** `src/Analyzer/Passes/MultiIfToIfPass.cpp`
- **Enabled by:** `optimize_multiif_to_if` (default `1`)
- **Rewrite:** Replaces `multiIf` with a single condition (3 arguments) by `if`.
- **Example:** `SELECT multiIf(x > 0, 1, 0) FROM t` → `SELECT if(x > 0, 1, 0) FROM t`
- **Conditions:** The result type of the `if` must equal the result type of the `multiIf`. For example, `if(NULL, a, b)` returns the type of `a`, while `multiIf` returns the supertype. The `if` is built to match `FunctionIf::create`, including `optimize_if_transform_const_strings_to_lowcardinality`, so that the type check does not refuse it without reason.
- **Notes:** `addQueryTreePasses` says the order of passes 28–32 "is important as we want to keep collapsing in order". The `if` produced here can be folded by `IfConstantConditionPass` next.

#### 29. `IfConstantConditionPass`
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

#### 30. `IfChainToMultiIfPass`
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

#### 31. `RewriteAggregateFunctionWithIfPass`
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

#### 32. `SumIfToCountIfPass`
- **Source:** `src/Analyzer/Passes/SumIfToCountIfPass.cpp`
- **Enabled by:** `optimize_rewrite_sum_if_to_count_if` (default `1`; analyzer only, enabled in 24.4)
- **Rewrite:** Rewrites `sumIf(N, c)` → `countIf(c)`, or `N * countIf(c)` when `N` is not 1. Also rewrites `sum(if(c, N, 0))` → `countIf(c)` / `N * countIf(c)`, and `sum(if(c, 0, N))` → `countIf(not(c))` / `N * countIf(not(c))`.
- **Example:** `SELECT sum(if(x > 1, 1, 0)), sumIf(3, y) FROM t` → `SELECT countIf(x > 1), 3 * countIf(y) FROM t`
- **Conditions:** The aggregate result type must be exactly `UInt64` (not `Nullable`). The name is `sum` in any case; for `sumIf`, any case is accepted except that the `If` suffix must be written exactly so. The constants must be native integers. The `sumIf` form is skipped under `aggregate_functions_null_for_empty`. The `sum(if(c, 0, N))` form requires a non-`Nullable` condition, because `not(NULL)` is `NULL`.
- **Notes:** The result node is a new node, because the visited node can be shared within the tree.

#### 33. `OptimizeRedundantFunctionsInOrderByPass`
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
