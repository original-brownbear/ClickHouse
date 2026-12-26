SELECT parse_sql(''); -- { serverError SYNTAX_ERROR }
SELECT parse_sql('SELECT 1; SELECT 2'); -- { serverError SYNTAX_ERROR }
SELECT parse_sql(1); -- { serverError ILLEGAL_TYPE_OF_ARGUMENT }
SELECT * FROM parse_sql('SELECT (1'); -- { serverError SYNTAX_ERROR }
SELECT * FROM parse_sql(); -- { serverError NUMBER_OF_ARGUMENTS_DOESNT_MATCH }
SELECT * FROM parse_sql(1); -- { serverError BAD_ARGUMENTS }

SELECT sql_to_str('SELECT 1'); -- { serverError ILLEGAL_TYPE_OF_ARGUMENT }
SELECT sql_to_str([(1, 'a', NULL)]); -- { serverError ILLEGAL_TYPE_OF_ARGUMENT }
SELECT sql_to_str([(1, 'a', 'b', '')]); -- { serverError ILLEGAL_TYPE_OF_ARGUMENT }
SELECT sql_to_str([(1, 'a', NULL, '', 1)]); -- { serverError ILLEGAL_TYPE_OF_ARGUMENT }
SELECT sql_to_str([(1, 'a', NULL, '', NULL, '')]); -- { serverError ILLEGAL_TYPE_OF_ARGUMENT }

-- Not a tree.
SELECT sql_to_str([(1, 'a', NULL, ''), (1, 'b', 1, '')]); -- { serverError BAD_ARGUMENTS }
SELECT sql_to_str([(1, 'a', NULL, ''), (2, 'b', 3, '')]); -- { serverError BAD_ARGUMENTS }
SELECT sql_to_str([(1, 'a', NULL, ''), (2, 'b', NULL, '')]); -- { serverError BAD_ARGUMENTS }
SELECT sql_to_str([(1, 'a', 2, ''), (2, 'b', 1, '')]); -- { serverError BAD_ARGUMENTS }
SELECT sql_to_str([(1, 'a', NULL, ''), (2, 'b', 3, ''), (3, 'c', 2, '')]); -- { serverError BAD_ARGUMENTS }
SELECT sql_to_str([(-1, 'a', NULL, '')]); -- { serverError CANNOT_CONVERT_TYPE }
