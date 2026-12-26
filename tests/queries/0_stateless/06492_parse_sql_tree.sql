-- The shape of the tree returned by the table function `parse_sql`.
SET output_format_pretty_row_numbers = 0;

SELECT * FROM parse_sql('SELECT 1 UNION ALL SELECT 2') ORDER BY id FORMAT PrettyCompactMonoBlock;
SELECT * FROM parse_sql('SELECT a, b FROM t1 INNER JOIN t2 ON t1.id = t2.id WHERE a > 1 AND b < 2') ORDER BY id FORMAT PrettyCompactMonoBlock;

SELECT '-- different relations are nested, INTERSECT binds tighter';
SELECT * FROM parse_sql('SELECT 1 UNION ALL SELECT 2 UNION DISTINCT SELECT 3 INTERSECT SELECT 4') ORDER BY id FORMAT PrettyCompactMonoBlock;

SELECT '-- joins';
SELECT * FROM parse_sql('SELECT * FROM a LEFT JOIN b USING (x) GLOBAL ANY INNER JOIN c ON y ARRAY JOIN z, w') ORDER BY id FORMAT PrettyCompactMonoBlock;

SELECT '-- priorities of operators';
SELECT * FROM parse_sql('SELECT a + b * -c[1] IS NULL OR NOT d BETWEEN 1 AND 2 + 3') ORDER BY id FORMAT PrettyCompactMonoBlock;

SELECT '-- functions';
SELECT * FROM parse_sql('SELECT quantile(0.9)(x AS y), count(), CASE WHEN a = 1 THEN b ELSE c END') ORDER BY id FORMAT PrettyCompactMonoBlock;

SELECT '-- other statements';
SELECT * FROM parse_sql('CREATE TABLE t (a UInt8, b String) ENGINE = MergeTree ORDER BY (a, b)') ORDER BY id FORMAT PrettyCompactMonoBlock;
SELECT * FROM parse_sql('ALTER TABLE t ADD COLUMN x UInt8, DROP COLUMN y') ORDER BY id FORMAT PrettyCompactMonoBlock;
SELECT * FROM parse_sql('SET a = 1, b = 2') ORDER BY id FORMAT PrettyCompactMonoBlock;
SELECT * FROM parse_sql('INSERT INTO t (a, b) VALUES (1, ''x''), (2, '';'')') ORDER BY id FORMAT PrettyCompactMonoBlock;

SELECT '-- the regular function returns the same';
SELECT parse_sql('SELECT 1 UNION ALL SELECT 2') = (SELECT groupArray((id, val, parent, relation, literal_type)) FROM parse_sql('SELECT 1 UNION ALL SELECT 2'));
SELECT toTypeName(parse_sql('SELECT 1')) SETTINGS print_pretty_type_names = 0;
SELECT x, parse_sql(x) FROM values('x Nullable(String)', ('SELECT 1'), (NULL)) ORDER BY x;
