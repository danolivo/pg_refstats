--
-- Temporary tables
--
LOAD 'pg_refstats';
-- These tests show what functional dependencies do for the estimates; the
-- default kinds (ndistinct, mcv) are covered in functions.sql.
SET pg_refstats.kinds = 'dependencies, ndistinct';
CREATE EXTENSION pg_refstats;

-- A temporary table as 1C builds it for a query result: composite-type field
-- and a multi-type reference field
CREATE TEMP TABLE tt1 (
  _q_000_f_000_type  bytea,
  _q_000_f_000_rtref bytea,
  _q_000_f_000_rrref bytea,
  _q_000_f_001tref   bytea,
  _q_000_f_001rref   bytea,
  _q_000_f_002       numeric(15,2)
);

-- The objects live in the session's temporary schema, carry no comment and do
-- not depend on the extension; pg_refstats_objects lists permanent ones only
SELECT s.stxname,
       s.stxnamespace = pg_my_temp_schema() AS in_temp_schema,
       obj_description(s.oid, 'pg_statistic_ext') AS comment,
       (SELECT count(*) FROM pg_depend d
         WHERE d.classid = 'pg_statistic_ext'::regclass AND d.objid = s.oid
           AND d.refclassid = 'pg_extension'::regclass) AS ext_deps
FROM pg_statistic_ext s WHERE s.stxrelid = 'tt1'::regclass ORDER BY 1;
SELECT count(*) FROM pg_refstats_objects;

-- 1C reuses temporary tables: emptying the table keeps the statistics
INSERT INTO tt1 (_q_000_f_000_type, _q_000_f_000_rtref, _q_000_f_000_rrref)
SELECT '\x08', decode(lpad(to_hex(r % 20), 8, '0'), 'hex'), decode(md5('r' || r), 'hex')
FROM generate_series(1, 2000) r, generate_series(1, 5) l;
TRUNCATE tt1;
SELECT count(*) FROM pg_statistic_ext WHERE stxrelid = 'tt1'::regclass;

-- ANALYZE builds them (1C sends ANALYZE for its temporary tables itself);
-- the composite field's object covers its type column too
INSERT INTO tt1 (_q_000_f_000_type, _q_000_f_000_rtref, _q_000_f_000_rrref)
SELECT '\x08', decode(lpad(to_hex(r % 20), 8, '0'), 'hex'), decode(md5('r' || r), 'hex')
FROM generate_series(1, 2000) r, generate_series(1, 5) l;
ANALYZE tt1;
SELECT statistics_name, attnames, dependencies FROM pg_stats_ext
WHERE tablename = 'tt1' AND statistics_name = 'tt1_q_000_f_000_refstat';

CREATE FUNCTION pg_temp.est_rows(q text) RETURNS integer AS $$
DECLARE j json;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO j;
  RETURN (j->0->'Plan'->>'Plan Rows')::integer;
END $$ LANGUAGE plpgsql;
-- 5 rows per reference
SELECT pg_temp.est_rows($$SELECT * FROM tt1
  WHERE _q_000_f_000_rtref = decode(lpad(to_hex(7), 8, '0'), 'hex')
    AND _q_000_f_000_rrref = decode(md5('r7'), 'hex')$$);

-- Switched off for temporary tables only
SET pg_refstats.temp_tables = off;
CREATE TEMP TABLE tt2 (atref bytea, arref bytea);
CREATE TABLE p2 (atref bytea, arref bytea);
SELECT c.relname, count(s.oid)
FROM pg_class c LEFT JOIN pg_statistic_ext s ON s.stxrelid = c.oid
WHERE c.relname IN ('tt2', 'p2') GROUP BY 1 ORDER BY 1;
RESET pg_refstats.temp_tables;

-- Manual build works for a temporary table regardless of the setting
SET pg_refstats.temp_tables = off;
SELECT pg_refstats_build('tt2');
RESET pg_refstats.temp_tables;

-- Switched off for permanent tables only
SET pg_refstats.permanent_tables = off;
CREATE TEMP TABLE tt3 (btref bytea, brref bytea);
CREATE TABLE p3 (btref bytea, brref bytea);
SELECT c.relname, count(s.oid)
FROM pg_class c LEFT JOIN pg_statistic_ext s ON s.stxrelid = c.oid
WHERE c.relname IN ('tt3', 'p3') GROUP BY 1 ORDER BY 1;
RESET pg_refstats.permanent_tables;

-- DROP TABLE drops the statistics of a temporary table
DROP TABLE tt1;
SELECT count(*) FROM pg_statistic_ext WHERE stxname LIKE 'tt1%';

-- DROP EXTENSION leaves temporary objects alone: they go with their tables
DROP EXTENSION pg_refstats;
SELECT count(*) FROM pg_statistic_ext WHERE stxrelid IN ('tt2'::regclass, 'tt3'::regclass);
DROP TABLE p2, p3;
