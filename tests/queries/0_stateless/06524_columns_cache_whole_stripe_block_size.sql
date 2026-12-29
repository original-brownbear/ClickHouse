-- Tags: no-random-merge-tree-settings, no-parallel-replicas
-- Tag no-random-merge-tree-settings: a stripe of the columns cache is a number of granules, so the test needs the exact index_granularity it creates the table with.
-- Tag no-parallel-replicas: with another replica doing the read, the reader of this server does not decide the size of the blocks.

-- Whether a read of a wide part takes a whole stripe of the columns cache as one block
-- (`MergeTreeReaderWide::canReadWholeColumnsCacheStripe`). The answer of the query is the same either way, which
-- `06220_columns_cache_whole_stripe_block` checks, so this test looks at the sizes of the blocks.

DROP TABLE IF EXISTS t_whole_stripe_size;

CREATE TABLE t_whole_stripe_size (id UInt64, v UInt64)
ENGINE = MergeTree ORDER BY id
SETTINGS min_bytes_for_wide_part = 0, index_granularity = 1000, index_granularity_bytes = 0;

-- One part of 150 granules of 1000 rows. A stripe is about 65536 rows, so 66 granules here.
INSERT INTO t_whole_stripe_size SELECT number, number FROM numbers(150000)
SETTINGS max_block_size = 1000000, max_insert_block_size = 1000000;
OPTIMIZE TABLE t_whole_stripe_size FINAL;

-- One granule per block, and a PREWHERE that keeps one row of each granule: a block has one row,
-- unless it is a whole stripe, which has 66.
SET max_threads = 1;
SET max_block_size = 65536;
SET preferred_block_size_bytes = 4096;
SET preferred_max_column_in_block_size_bytes = 0;
SET use_query_condition_cache = 0;
SET enable_parallel_replicas = 0;
SET use_uncompressed_cache = 0;

SELECT 'cache off', max(blockSize()), sum(v) FROM t_whole_stripe_size PREWHERE id % 1000 = 0
SETTINGS use_columns_cache = 0;

-- Nothing is served and nothing may be written.
SELECT 'reads only, not in the cache', max(blockSize()), sum(v) FROM t_whole_stripe_size PREWHERE id % 1000 = 0
SETTINGS use_columns_cache = 1, enable_reads_from_columns_cache = 1, enable_writes_to_columns_cache = 0;

-- Nothing is served, but the stripe will be written, so it is read whole.
SELECT 'writes only', max(blockSize()), sum(v) FROM t_whole_stripe_size PREWHERE id % 1000 = 0
SETTINGS use_columns_cache = 1, enable_reads_from_columns_cache = 0, enable_writes_to_columns_cache = 1;

-- The read above filled only the column of the PREWHERE. A read without a filter fills both, and then the stripe is served.
SELECT id, v FROM t_whole_stripe_size FORMAT Null
SETTINGS use_columns_cache = 1, enable_reads_from_columns_cache = 1, enable_writes_to_columns_cache = 1;

SELECT 'reads only, in the cache', max(blockSize()), sum(v) FROM t_whole_stripe_size PREWHERE id % 1000 = 0
SETTINGS use_columns_cache = 1, enable_reads_from_columns_cache = 1, enable_writes_to_columns_cache = 0;

DROP TABLE t_whole_stripe_size;
