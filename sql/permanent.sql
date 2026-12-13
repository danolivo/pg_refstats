--
-- Permanent tables
--
LOAD 'pg_refstats';
-- These tests show what functional dependencies do for the estimates; the
-- default kinds (ndistinct, mcv) are covered in functions.sql.
SET pg_refstats.kinds = 'dependencies, ndistinct';
CREATE EXTENSION pg_refstats;

-- A register-like table: recorder pair, composite-type attribute, single-type
-- reference (no pair), a "tref" column of a wrong type.
CREATE TABLE _accumrg100 (
  _period        timestamp,
  _recordertref  bytea,
  _recorderrref  bytea,
  _lineno        numeric(9,0),
  _fld101rref    bytea,
  _fld102_type   bytea,
  _fld102_rtref  bytea,
  _fld102_rrref  bytea,
  _fld103tref    integer,
  _fld103rref    bytea
);
SELECT * FROM pg_refstats_pairs('_accumrg100');
SELECT statname, rel, columns, kinds FROM pg_refstats_objects ORDER BY 1;

-- Nothing new on a second pass: the pairs already have statistics
SELECT pg_refstats_build('_accumrg100');

-- Schema-qualified table, mixed-case quoted column names
CREATE SCHEMA s1;
CREATE TABLE s1."Doc" ("Ref_TRef" bytea, "Ref_RRef" bytea, x int);
SELECT statschema, statname, rel, columns FROM pg_refstats_objects WHERE rel = 's1."Doc"'::regclass;

-- ALTER TABLE ADD COLUMN completes a pair
CREATE TABLE t_add (ytref bytea);
SELECT count(*) FROM pg_refstats_objects WHERE rel = 't_add'::regclass;
ALTER TABLE t_add ADD COLUMN yrref bytea;
SELECT statname, columns FROM pg_refstats_objects WHERE rel = 't_add'::regclass;

-- CREATE TABLE AS and SELECT INTO
CREATE TABLE t_ctas AS SELECT _recordertref, _recorderrref FROM _accumrg100;
SELECT _fld102_rtref, _fld102_rrref INTO t_into FROM _accumrg100;
SELECT statname, rel, columns FROM pg_refstats_objects
WHERE rel IN ('t_ctas'::regclass, 't_into'::regclass) ORDER BY 1;

-- Partitioned table and its partition
CREATE TABLE t_part (ztref bytea, zrref bytea, k int) PARTITION BY RANGE (k);
CREATE TABLE t_part_1 PARTITION OF t_part FOR VALUES FROM (0) TO (100);
SELECT statname, rel FROM pg_refstats_objects WHERE rel::text LIKE 't_part%' ORDER BY 1;

-- Statistics name already taken: the module picks the next free one
CREATE TABLE t_other (a int, b int);
CREATE STATISTICS t_name_w_refstat ON a, b FROM t_other;
CREATE TABLE t_name (wtref bytea, wrref bytea);
SELECT statname FROM pg_refstats_objects WHERE rel = 't_name'::regclass;

-- A pair that already has a statistics object (e.g. created by a script) is
-- left alone; switched off creation, then manual build
SET pg_refstats.permanent_tables = off;
CREATE TABLE t_manual (mtref bytea, mrref bytea, ntref bytea, nrref bytea);
SELECT count(*) FROM pg_statistic_ext WHERE stxrelid = 't_manual'::regclass;
RESET pg_refstats.permanent_tables;
CREATE STATISTICS t_manual_hand (ndistinct) ON mrref, mtref FROM t_manual;
SELECT pg_refstats_build('t_manual');
SELECT stxname, obj_description(oid, 'pg_statistic_ext') AS comment
FROM pg_statistic_ext WHERE stxrelid = 't_manual'::regclass ORDER BY 1;

-- Master switch
SET pg_refstats.enable = off;
CREATE TABLE t_off (otref bytea, orref bytea);
SELECT count(*) FROM pg_statistic_ext WHERE stxrelid = 't_off'::regclass;
RESET pg_refstats.enable;

-- A failed command leaves nothing behind and doesn't confuse the next one
BEGIN;
CREATE TABLE t_abort (atref bytea, arref bytea);
SELECT 1/0;
ROLLBACK;
CREATE TABLE t_after (btref bytea, brref bytea);
SELECT statname FROM pg_refstats_objects WHERE rel = 't_after'::regclass;

-- The point of it all: the type is determined by the reference
INSERT INTO _accumrg100 (_recordertref, _recorderrref, _lineno)
SELECT decode(lpad(to_hex(1 + d % 20), 8, '0'), 'hex'), decode(md5('d' || d), 'hex'), l
FROM generate_series(1, 2000) d, generate_series(1, 10) l;
ANALYZE _accumrg100;
SELECT dependencies FROM pg_stats_ext
WHERE tablename = '_accumrg100' AND statistics_name = '_accumrg100_recorder_refstat';
CREATE FUNCTION est_rows(q text) RETURNS integer AS $$
DECLARE j json;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO j;
  RETURN (j->0->'Plan'->>'Plan Rows')::integer;
END $$ LANGUAGE plpgsql;
-- 10 rows per document; with the statistics the estimate is 10, without it 1
SELECT est_rows($$SELECT * FROM _accumrg100
  WHERE _recordertref = decode(lpad(to_hex(8), 8, '0'), 'hex')
    AND _recorderrref = decode(md5('d7'), 'hex')$$);
DROP STATISTICS _accumrg100_recorder_refstat;
SELECT est_rows($$SELECT * FROM _accumrg100
  WHERE _recordertref = decode(lpad(to_hex(8), 8, '0'), 'hex')
    AND _recorderrref = decode(md5('d7'), 'hex')$$);

-- Dropping a table drops its statistics
DROP TABLE t_add;
SELECT count(*) FROM pg_refstats_objects WHERE statname LIKE 't_add%';

-- pg_refstats_remove() drops what the module created, nothing else
SELECT pg_refstats_remove() > 0 AS removed;
SELECT count(*) FROM pg_refstats_objects;
SELECT stxname FROM pg_statistic_ext WHERE stxname IN ('t_manual_hand', 't_name_w_refstat') ORDER BY 1;

-- Objects created while the extension exists depend on it
SELECT pg_refstats_build('_accumrg100');
DROP EXTENSION pg_refstats;
SELECT count(*) FROM pg_statistic_ext WHERE stxrelid = '_accumrg100'::regclass;

DROP SCHEMA s1 CASCADE;
DROP TABLE _accumrg100, t_ctas, t_into, t_part, t_other, t_name, t_manual, t_off, t_after;
DROP FUNCTION est_rows(text);

-- Restore from pg_dump: CREATE TABLE fires the module, then the dump recreates
-- the original object under the same name.  The explicit definition wins.
LOAD 'pg_refstats';
CREATE EXTENSION pg_refstats;
CREATE TABLE r1 (_recordertref bytea, _recorderrref bytea);
SELECT statname, kinds FROM pg_refstats_objects WHERE rel = 'r1'::regclass;
CREATE STATISTICS public.r1_recorder_refstat (mcv) ON _recordertref, _recorderrref FROM public.r1;
COMMENT ON STATISTICS public.r1_recorder_refstat IS 'pg_refstats - reference pair statistics';
SELECT statname, kinds FROM pg_refstats_objects WHERE rel = 'r1'::regclass;
-- A user object with that name is never touched
CREATE TABLE r2 (a int, b int);
CREATE STATISTICS r2_ab ON a, b FROM r2;
CREATE STATISTICS r2_ab ON a, b FROM r2;
DROP EXTENSION pg_refstats;
DROP TABLE r1, r2;
