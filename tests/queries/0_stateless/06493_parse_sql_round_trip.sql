-- `sql_to_str(parse_sql(query))` has the same tokens as `query`, and is equal to it if there is no redundant whitespace.
DROP TABLE IF EXISTS queries;
CREATE TABLE queries (id UInt32, query String) ENGINE = Memory;

INSERT INTO queries VALUES
    (1, 'SELECT 1'),
    (2, '  \n\t select\t1 ,2  ;; \n '),
    (3, '/* before */ SELECT -- first\n a /* x */ , /* y */ b # after\n'),
    (4, 'select 1 union   all select 2 UNION ALL select 3 union /* why */ distinct (select 4 except select 5)'),
    (5, 'WITH RECURSIVE a AS (SELECT 1), 2 AS b SELECT * FROM a, b x, (SELECT 1) AS y GLOBAL LEFT ANY JOIN c USING a, b ORDER BY ALL'),
    (6, 'SELECT a.b.1, `x y`."z", t.*, * EXCEPT (a, b) REPLACE (1 AS c), COLUMNS(''a'') APPLY(sum) FROM {db:Identifier}.t FINAL SAMPLE 1/2'),
    (7, 'SELECT -1, - 1, +1, 1.5e3, 0x1F, x[1][2].3, a ? b : c, [1, [2, 3]], (1,), (), $$here''doc$$, x::Decimal(10, 2)::String'),
    (8, 'SELECT NOT a AND b or c AND NOT (d OR e), x NOT BETWEEN 1 AND 2 AND y, a IS NOT NULL = b, x LIKE ''a'' || ''b'' ESCAPE ''#'', a = ANY (SELECT 1)'),
    (9, 'SELECT CAST(a AS Nullable(String)), EXTRACT(DAY FROM d), INTERVAL 1 DAY + interval, case, trim(BOTH ''x'' FROM y), (x, y) -> x + y, z -> z'),
    (10, 'SELECT sum(x) FILTER (WHERE y > 1) OVER (PARTITION BY a, b ORDER BY c ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM t WINDOW w AS (ORDER BY z)'),
    (11, 'SELECT a, b, FROM t WHERE x ORDER BY a LIMIT 5, 10 BY a LIMIT 1 WITH TIES SETTINGS max_threads = 1, a = ''b'' FORMAT Null'),
    (12, 'FROM t |> WHERE x > 1 |> SELECT a, b |> LIMIT 1'),
    (13, 'INSERT INTO t (a, b) VALUES (1, ''x''), (2, '';''), broken '' data ((('),
    (14, 'INSERT INTO t FORMAT CSV\n1,"a\n -- not a comment'),
    (15, 'EXPLAIN AST SELECT 1'),
    (16, 'CREATE TABLE IF NOT EXISTS db.t (`a` UInt8 DEFAULT 1 COMMENT ''c'' CODEC(Delta, ZSTD(1)), b Array(Tuple(x Enum(''a''=1,''b'' = 2), y String)), INDEX i (a, b) TYPE minmax) ENGINE=MergeTree() ORDER BY tuple() TTL d + INTERVAL 1 DAY'),
    (17, 'CREATE MATERIALIZED VIEW v TO t AS SELECT 1 AS x'),
    (18, 'ALTER TABLE t (ADD COLUMN x UInt8), (DELETE WHERE a = 1 AND b)'),
    (19, 'GRANT SELECT(a, b), INSERT ON db.t TO u1, u2 WITH GRANT OPTION'),
    (20, 'DROP TABLE a PARALLEL WITH DROP TABLE b'),
    (21, 'SELECT ''привет'' AS `имя`, \'\\\'\', '''''''' '),
    (22, 'SELECT 1 − 2'),
    (23, 'SELECT 0 .* , - -1, - - x, a.1 .2, .5, 5. , @@max_threads'),
    (24, 'INSERT INTO t FORMAT CSV ;'),
    (25, 'INSERT INTO t FORMAT TSV\n\t1\t\n\n'),
    (26, 'SELECT -- a\n1 -- b\n, -- c\n2 # d\nFROM t -- e');

CREATE TEMPORARY TABLE rendered AS SELECT id, query, sql_to_str(parse_sql(query)) AS text FROM queries;

-- For every query: the text, whether the tokens are the same, and whether the text is stable.
WITH q -> arrayMap(t -> substring(q, t.begin + 1, t.end - t.begin), arrayFilter(t -> t.type != 'Whitespace', tokenizeQuery(q))) AS tokens
SELECT id, text, arrayMap(t -> trimRight(t, '\n'), tokens(query)) = arrayMap(t -> trimRight(t, '\n'), tokens(text)) AS same_tokens, sql_to_str(parse_sql(text)) = text AS stable
FROM rendered ORDER BY id;

SELECT 'the style is the same as in formatQuerySingleLine';
SELECT id, text, formatted FROM (SELECT id, formatQuerySingleLine(query) AS formatted, sql_to_str(parse_sql(formatted)) AS text FROM queries WHERE query NOT LIKE 'INSERT%')
WHERE text != formatted ORDER BY id;

SELECT 'the data of INSERT is not trimmed';
SELECT toString(text) = query FROM rendered WHERE id = 25;

SELECT 'ids are consecutive and every node goes after its parent';
SELECT countIf(NOT arrayAll((node, i) -> node.id = i AND if(i = 1, node.parent IS NULL, node.parent < i), nodes, arrayEnumerate(nodes)))
FROM (SELECT parse_sql(query) AS nodes FROM queries);

DROP TABLE queries;

SELECT 'the order of rows does not matter';
SELECT sql_to_str(arrayReverse(parse_sql('SELECT a, b, c FROM t WHERE x AND y')));

SELECT 'changing a query';
SELECT sql_to_str(groupArray((id, val, parent, if(relation = 'INNER JOIN', 'LEFT JOIN', relation))))
FROM parse_sql('SELECT * FROM t1 INNER JOIN t2 USING (id)');

SELECT sql_to_str(arrayFilter(node -> node.val != 'b', parse_sql('SELECT a, b, c')));

SELECT 'without a query';
SELECT sql_to_str(parse_sql(CAST(NULL AS Nullable(String)))) = '';

SELECT 'many nodes';
WITH 'SELECT f(' || arrayStringConcat(range(10000), ', ') || ')' AS query
SELECT sql_to_str(parse_sql(query)) = query, length(parse_sql(query));
