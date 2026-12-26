-- The column `literal_type` of `parse_sql`.
SET output_format_pretty_row_numbers = 0;

SELECT * FROM parse_sql('SELECT a, 1 FROM t WHERE x = ''1'' AND y IN (1.5, NULL)') ORDER BY id FORMAT PrettyCompactMonoBlock;

SELECT '-- the same types as the server gives to the literals';
SELECT val, literal_type FROM parse_sql($$SELECT 0, 255, 256, 65536, 4294967296, 18446744073709551615, 18446744073709551616, -1, - 1, -129, -9223372036854775808, 1_000, 0xFF, 0b11,
    1., .5, -1.5, 1e3, inf, nan, true, FALSE, NULL, 'a', '', $a$b$a$, x'41', b'01'$$)
WHERE literal_type IS NOT NULL ORDER BY id;
SELECT arrayMap(node -> node.literal_type, arrayFilter(node -> node.literal_type IS NOT NULL, parse_sql('SELECT 0, 256, -1, -129, 1.5, inf, true, NULL, ''a''')))
    = [toTypeName(0), toTypeName(256), toTypeName(-1), toTypeName(-129), toTypeName(1.5), toTypeName(inf), toTypeName(true), toTypeName(NULL), toTypeName('a')];

SELECT '-- elements of collections, arguments, and everything that is not an expression';
SELECT query, arrayMap(node -> (node.val, node.literal_type), arrayFilter(node -> node.literal_type IS NOT NULL, parse_sql(query))) FROM values('query String',
    ('SELECT [1, -2, NULL], (3, ''a''), [[4], [x]], [], ()'),
    ('SELECT f(1, ''a'')(2), arr[3], t.4, 5 AS c, (6), -x, - (7)'),
    ('SELECT 1::Int8, -1.5::Decimal(3, 1), ''5''::Int8, [1, 2]::Array(UInt8), (1, ''a'', NULL)::Tuple(UInt8, String, Nullable(UInt8)), (1 + 2)::Int8'),
    ('SELECT DATE ''2020-01-01'', INTERVAL 1 DAY, INTERVAL ''1'' DAY, x LIKE ''a'' ESCAPE ''#'''),
    ('SELECT /* 1 */ 2 /* 3 */ FROM t LIMIT 4 OFFSET 5 SETTINGS a = 6, b = ''7'''),
    ('SELECT "a", `1`, {x:UInt8}, @@max_threads FROM ''table'' FORMAT Null'),
    ('CREATE TABLE t (a Enum8(''x'' = 1) DEFAULT ''x'' COMMENT ''c'' CODEC(ZSTD(3)), b INT(11) NULL, INDEX i a TYPE minmax GRANULARITY 4) ENGINE = MergeTree'),
    ('ATTACH TABLE t UUID ''00000000-0000-0000-0000-000000000001'' (a Enum(''x'' = -1, ''y'')) ENGINE = Log'),
    ('SELECT * FROM t SAMPLE 1/2 OFFSET 0.5'),
    ('INSERT INTO t VALUES (1, ''x'')')) SETTINGS output_format_pretty_named_tuples_as_json = 0 FORMAT Vertical;

SELECT '-- too large for the types that the parser knows about, such a literal is read as a string';
SELECT val, literal_type FROM parse_sql('SELECT 1e1000::String') WHERE literal_type IS NOT NULL;

SELECT '-- replace literals with parameters';
SELECT sql_to_str(groupArray((id, ifNull('{p' || toString(id) || ':' || literal_type || '}', val), parent, relation, literal_type)))
FROM parse_sql('SELECT a + 1 FROM t WHERE b = ''x'' LIMIT 10');

SELECT '-- rendering does not depend on the type';
SELECT sql_to_str(parse_sql('SELECT 1, a')), sql_to_str(groupArray((id, val, parent, relation))), sql_to_str(groupArray((id, val, parent, relation, NULL)))
FROM parse_sql('SELECT 1, a');
