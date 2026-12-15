--
-- Composite-type attributes: <p>_TYPE, <p>_RTRef, <p>_RRRef
--
LOAD 'pg_refstats';
RESET pg_refstats.kinds;    -- the default: ndistinct, mcv
CREATE EXTENSION pg_refstats;

-- A composite pair with a type column gets one object on all three columns;
-- a composite pair without one, a type column of a wrong type and a plain
-- pair (even next to a <p>_type column) keep two columns
CREATE TABLE c_mixed (
  _recordertref  bytea,
  _recorderrref  bytea,
  _fld1_type     bytea,
  _fld1_rtref    bytea,
  _fld1_rrref    bytea,
  _fld1_n        numeric,
  _fld1_s        text,
  _fld2_rtref    bytea,
  _fld2_rrref    bytea,
  _fld3_type     integer,
  _fld3_rtref    bytea,
  _fld3_rrref    bytea,
  _fld4_type     bytea,
  _fld4tref      bytea,
  _fld4rref      bytea
);
SELECT * FROM pg_refstats_pairs('c_mixed');
SELECT statname, columns, kinds FROM pg_refstats_objects
WHERE rel = 'c_mixed'::regclass ORDER BY 1;
-- Nothing new on a second pass
SELECT pg_refstats_build('c_mixed');

-- Mixed-case quoted names, as 1C spells them
CREATE TABLE c_case ("_Fld5_TYPE" bytea, "_Fld5_RTRef" bytea, "_Fld5_RRRef" bytea);
SELECT statname, columns FROM pg_refstats_objects WHERE rel = 'c_case'::regclass;

--
-- ALTER TABLE ADD COLUMN
--
-- The type column first, the pair later
CREATE TABLE c_add1 (_fld6_type bytea);
ALTER TABLE c_add1 ADD COLUMN _fld6_rtref bytea, ADD COLUMN _fld6_rrref bytea;
SELECT statname, columns FROM pg_refstats_objects WHERE rel = 'c_add1'::regclass;
-- The type column together with the column that completes the pair
CREATE TABLE c_add2 (_fld7_rtref bytea);
ALTER TABLE c_add2 ADD COLUMN _fld7_rrref bytea, ADD COLUMN _fld7_type bytea;
SELECT statname, columns FROM pg_refstats_objects WHERE rel = 'c_add2'::regclass;
-- The type column after the pair: the two-column object stays, also for a
-- manual build
CREATE TABLE c_add3 (_fld8_rtref bytea, _fld8_rrref bytea);
SELECT statname, columns FROM pg_refstats_objects WHERE rel = 'c_add3'::regclass;
ALTER TABLE c_add3 ADD COLUMN _fld8_type bytea;
SELECT * FROM pg_refstats_pairs('c_add3');
SELECT statname, columns FROM pg_refstats_objects WHERE rel = 'c_add3'::regclass;
SELECT pg_refstats_build('c_add3');

--
-- Changing the column set of existing objects: two-column objects on
-- composite pairs, marked as the module's own (as an earlier version of the
-- module created them), next to one made by hand
--
SET pg_refstats.enable = off;
CREATE TABLE c_old (_recordertref bytea, _recorderrref bytea,
                    _fld9_type bytea, _fld9_rtref bytea, _fld9_rrref bytea,
                    _fld10_type bytea, _fld10_rtref bytea, _fld10_rrref bytea);
RESET pg_refstats.enable;
CREATE STATISTICS c_old_recorder_refstat (ndistinct, mcv) ON _recordertref, _recorderrref FROM c_old;
CREATE STATISTICS c_old_fld9_refstat (ndistinct, mcv) ON _fld9_rtref, _fld9_rrref FROM c_old;
COMMENT ON STATISTICS c_old_recorder_refstat IS 'pg_refstats - reference pair statistics';
COMMENT ON STATISTICS c_old_fld9_refstat IS 'pg_refstats - reference pair statistics';
CREATE STATISTICS c_old_hand (ndistinct) ON _fld10_rtref, _fld10_rrref FROM c_old;
-- A build leaves them as they are
SELECT pg_refstats_build_all();
SELECT stxname, stxkeys FROM pg_statistic_ext WHERE stxrelid = 'c_old'::regclass ORDER BY 1;
-- Drop everything the module created and build it again; the object made by
-- hand stays
SELECT pg_refstats_remove() > 0 AS removed;
SELECT pg_refstats_build_all() > 0 AS built;
SELECT stxname, stxkeys, obj_description(oid, 'pg_statistic_ext') AS comment
FROM pg_statistic_ext WHERE stxrelid = 'c_old'::regclass ORDER BY 1;
-- c_add3 got its three-column object the same way
SELECT statname, columns FROM pg_refstats_objects WHERE rel = 'c_add3'::regclass;

--
-- ANALYZE builds the statistics: 500 references to 5 objects of 2 types,
-- and 500 values of 5 other types with the all-zero pair as filler
--
CREATE TABLE c_data (_fld11_type bytea, _fld11_rtref bytea, _fld11_rrref bytea,
                     _fld11_n numeric);
INSERT INTO c_data
SELECT '\x08', decode(lpad(to_hex(10 + o % 2), 8, '0'), 'hex'),
       decode(lpad(to_hex(o), 32, '0'), 'hex'), NULL
FROM generate_series(1, 5) o, generate_series(1, 100) l;
INSERT INTO c_data
SELECT decode(lpad(to_hex(t), 2, '0'), 'hex'), '\x00000000',
       decode(repeat('00', 16), 'hex'), l
FROM generate_series(1, 5) t, generate_series(1, 100) l;
ANALYZE c_data;
SELECT s.stxname, s.stxkeys,
       d.stxdndistinct IS NOT NULL AS has_ndistinct,
       d.stxdmcv IS NOT NULL AS has_mcv
FROM pg_statistic_ext s JOIN pg_statistic_ext_data d ON d.stxoid = s.oid
WHERE s.stxrelid = 'c_data'::regclass;
SELECT n_distinct FROM pg_stats_ext WHERE statistics_name = 'c_data_fld11_refstat';
-- The MCV list has three columns: every non-zero pair has one type, the
-- zero pair groups the other types
SELECT m.values, m.frequency
FROM pg_statistic_ext s JOIN pg_statistic_ext_data d ON d.stxoid = s.oid,
     pg_mcv_list_items(d.stxdmcv) m
WHERE s.stxrelid = 'c_data'::regclass ORDER BY m.values::text;

CREATE FUNCTION est_rows(q text) RETURNS integer AS $$
DECLARE j json;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO j;
  RETURN (j->0->'Plan'->>'Plan Rows')::integer;
END $$ LANGUAGE plpgsql;
-- 100 rows each; the type clause is covered by the object too
SELECT est_rows($$SELECT * FROM c_data WHERE _fld11_type = '\x08'
  AND _fld11_rtref = '\x0000000b' AND _fld11_rrref = decode(lpad(to_hex(3), 32, '0'), 'hex')$$);
SELECT est_rows($$SELECT * FROM c_data WHERE _fld11_type = '\x03'
  AND _fld11_rtref = '\x00000000' AND _fld11_rrref = decode(repeat('00', 16), 'hex')$$);
-- With the pair alone, the type clause is multiplied in: 50 instead of 100
DROP STATISTICS c_data_fld11_refstat;
CREATE STATISTICS c_data_pair (ndistinct, mcv) ON _fld11_rtref, _fld11_rrref FROM c_data;
ANALYZE c_data;
SELECT est_rows($$SELECT * FROM c_data WHERE _fld11_type = '\x08'
  AND _fld11_rtref = '\x0000000b' AND _fld11_rrref = decode(lpad(to_hex(3), 32, '0'), 'hex')$$);
SELECT est_rows($$SELECT * FROM c_data WHERE _fld11_type = '\x03'
  AND _fld11_rtref = '\x00000000' AND _fld11_rrref = decode(repeat('00', 16), 'hex')$$);

--
-- Temporary tables, as 1C builds them for query results
--
CREATE TEMP TABLE tt_c (
  _q_001_f_012_type  bytea,
  _q_001_f_012_rtref bytea,
  _q_001_f_012_rrref bytea,
  _q_001_f_012_n     numeric,
  _q_001_f_013_rtref bytea,
  _q_001_f_013_rrref bytea,
  _q_001_f_014tref   bytea,
  _q_001_f_014rref   bytea
);
SELECT * FROM pg_refstats_pairs('tt_c');
SELECT s.stxname, s.stxkeys, s.stxnamespace = pg_my_temp_schema() AS in_temp_schema
FROM pg_statistic_ext s WHERE s.stxrelid = 'tt_c'::regclass ORDER BY 1;
INSERT INTO tt_c (_q_001_f_012_type, _q_001_f_012_rtref, _q_001_f_012_rrref)
SELECT '\x08', decode(lpad(to_hex(20 + o % 3), 8, '0'), 'hex'),
       decode(lpad(to_hex(o), 32, '0'), 'hex')
FROM generate_series(1, 6) o, generate_series(1, 50) l;
INSERT INTO tt_c (_q_001_f_012_type, _q_001_f_012_rtref, _q_001_f_012_rrref)
SELECT '\x01', '\x00000000', decode(repeat('00', 16), 'hex')
FROM generate_series(1, 100) l;
ANALYZE tt_c;
SELECT m.values, m.frequency
FROM pg_statistic_ext s JOIN pg_statistic_ext_data d ON d.stxoid = s.oid,
     pg_mcv_list_items(d.stxdmcv) m
WHERE s.stxrelid = 'tt_c'::regclass AND s.stxkeys::text = '1 2 3'
ORDER BY m.values::text;
-- A two-column object on a temporary composite pair counts as statistics
-- on the pair
CREATE TEMP TABLE tt_c2 (_fld12_type bytea, _fld12_rtref bytea, _fld12_rrref bytea);
DROP STATISTICS pg_temp.tt_c2_fld12_refstat;
CREATE STATISTICS pg_temp.tt_c2_fld12_refstat ON _fld12_rtref, _fld12_rrref FROM tt_c2;
SELECT pg_refstats_build('tt_c2');
SELECT stxname, stxkeys FROM pg_statistic_ext WHERE stxrelid = 'tt_c2'::regclass;
DROP TABLE tt_c, tt_c2;

--
-- Restore from pg_dump: the dump's definition wins over the object the
-- module has just created under the same name
--
-- a dump made with this version: three columns
CREATE TABLE r3 (_fld13_type bytea, _fld13_rtref bytea, _fld13_rrref bytea);
CREATE STATISTICS public.r3_fld13_refstat (ndistinct) ON _fld13_type, _fld13_rtref, _fld13_rrref FROM public.r3;
COMMENT ON STATISTICS public.r3_fld13_refstat IS 'pg_refstats - reference pair statistics';
SELECT statname, columns, kinds FROM pg_refstats_objects WHERE rel = 'r3'::regclass;
-- a dump made with an earlier version: the pair alone
CREATE TABLE r4 (_fld14_type bytea, _fld14_rtref bytea, _fld14_rrref bytea, x bytea);
CREATE STATISTICS public.r4_fld14_refstat (ndistinct) ON _fld14_rtref, _fld14_rrref FROM public.r4;
COMMENT ON STATISTICS public.r4_fld14_refstat IS 'pg_refstats - reference pair statistics';
SELECT statname, columns, kinds FROM pg_refstats_objects WHERE rel = 'r4'::regclass;
-- the name with other columns is a conflict, as before
CREATE STATISTICS public.r4_fld14_refstat ON _fld14_type, x FROM public.r4;

-- An explicit definition with our name yields only on the pair or on the
-- pair with its type column: other column sets are a conflict, and our
-- object stays
CREATE TABLE r5 (_fld16_type bytea, _fld16_rtref bytea, _fld16_rrref bytea);
CREATE STATISTICS public.r5_fld16_refstat ON _fld16_type, _fld16_rtref FROM public.r5;
CREATE TABLE r6 (_fld17_rtref bytea, _fld17_rrref bytea, x bytea);
CREATE STATISTICS public.r6_fld17_refstat ON _fld17_rtref, _fld17_rrref, x FROM public.r6;
SELECT statname, columns FROM pg_refstats_objects
WHERE rel IN ('r5'::regclass, 'r6'::regclass) ORDER BY 1;
SELECT pg_refstats_build('r5') + pg_refstats_build('r6') AS created;

--
-- Dropping a column drops the statistics objects on it
--
CREATE TABLE d1 (_fld18_type bytea, _fld18_rtref bytea, _fld18_rrref bytea,
                 _recordertref bytea, _recorderrref bytea);
-- the type column: the pair gets its two-column object back
ALTER TABLE d1 DROP COLUMN _fld18_type;
SELECT statname, columns FROM pg_refstats_objects WHERE rel = 'd1'::regclass ORDER BY 1;
-- a reference column: the pair is gone, nothing is created
ALTER TABLE d1 DROP COLUMN _fld18_rtref;
SELECT statname, columns FROM pg_refstats_objects WHERE rel = 'd1'::regclass ORDER BY 1;
-- a column outside any pair changes nothing
ALTER TABLE d1 ADD COLUMN y int;
ALTER TABLE d1 DROP COLUMN y;
SELECT statname, columns FROM pg_refstats_objects WHERE rel = 'd1'::regclass ORDER BY 1;
-- temporary tables too
CREATE TEMP TABLE tt_d (_q_002_f_001_type bytea, _q_002_f_001_rtref bytea,
                        _q_002_f_001_rrref bytea);
ALTER TABLE tt_d DROP COLUMN _q_002_f_001_type;
SELECT stxname, stxkeys FROM pg_statistic_ext WHERE stxrelid = 'tt_d'::regclass;
-- DROP TABLE is not affected
DROP TABLE d1, tt_d;
SELECT count(*) FROM pg_statistic_ext WHERE stxname LIKE 'd1%' OR stxname LIKE 'tt_d%';

--
-- Locks: a table that needs no new object is not kept locked; one that gets
-- an object keeps only its ShareUpdateExclusiveLock until commit
--
CREATE TABLE lk1 (atref bytea, arref bytea);
SET pg_refstats.enable = off;
CREATE TABLE lk2 (btref bytea, brref bytea);
RESET pg_refstats.enable;
BEGIN;
SELECT pg_refstats_build('lk1') AS lk1, pg_refstats_build('lk2') AS lk2;
SELECT relation::regclass, mode FROM pg_locks
WHERE pid = pg_backend_pid() AND locktype = 'relation'
  AND relation IN ('lk1'::regclass, 'lk2'::regclass) ORDER BY 1, 2;
COMMIT;
BEGIN;
SELECT pg_refstats_build_all();
SELECT count(*) FROM pg_locks
WHERE pid = pg_backend_pid() AND locktype = 'relation'
  AND mode IN ('ShareUpdateExclusiveLock', 'AccessShareLock')
  AND relation IN (SELECT oid FROM pg_class
                   WHERE relnamespace = 'public'::regnamespace);
COMMIT;
DROP TABLE lk1, lk2;

--
-- Restore yield looks only in the namespace the statement creates in: a
-- statement that creates an object of the same name in another schema
-- leaves ours alone
--
CREATE SCHEMA y_a;
CREATE SCHEMA y_b;
CREATE TABLE y_a.y1 (_fld23_rtref bytea, _fld23_rrref bytea);
SET search_path = y_b, y_a, public;
CREATE STATISTICS y1_fld23_refstat ON _fld23_rtref, _fld23_rrref FROM y_a.y1;
RESET search_path;
SELECT stxnamespace::regnamespace AS schema, stxname,
       obj_description(oid, 'pg_statistic_ext') IS NOT NULL AS ours
FROM pg_statistic_ext WHERE stxrelid = 'y_a.y1'::regclass ORDER BY 1;
-- The module raises no errors of its own there: core reports what is wrong,
-- in its own order (the table first)
CREATE STATISTICS no_such_schema.s1 ON a, b FROM no_such_table;
CREATE STATISTICS no_such_schema.s1 ON _fld23_rtref, _fld23_rrref FROM y_a.y1;
-- IF NOT EXISTS keeps our object, as it keeps any existing one
CREATE TABLE r7 (_fld24_rtref bytea, _fld24_rrref bytea);
CREATE STATISTICS IF NOT EXISTS public.r7_fld24_refstat (ndistinct) ON _fld24_rtref, _fld24_rrref FROM public.r7;
SELECT statname, kinds FROM pg_refstats_objects WHERE rel = 'r7'::regclass;
DROP TABLE r7;
DROP SCHEMA y_a, y_b CASCADE;

--
-- The SQL interface of an interim build declared pg_refstats_build() with an
-- upgrade flag on the same C function: it is refused
--
CREATE FUNCTION refstats_interim_build(regclass, boolean) RETURNS integer
AS '$libdir/pg_refstats', 'pg_refstats_build' LANGUAGE C STRICT;
SELECT refstats_interim_build('c_case', true);
DROP FUNCTION refstats_interim_build(regclass, boolean);

-- The extension's functions
SELECT p.proname, pg_get_function_arguments(p.oid) AS args
FROM pg_proc p JOIN pg_depend d ON d.objid = p.oid AND d.classid = 'pg_proc'::regclass
WHERE d.refclassid = 'pg_extension'::regclass AND d.deptype = 'e'
  AND d.refobjid = (SELECT oid FROM pg_extension WHERE extname = 'pg_refstats')
ORDER BY 1, 2;

DROP EXTENSION pg_refstats;
DROP TABLE c_mixed, c_case, c_add1, c_add2, c_add3, c_old, c_data, r3, r4, r5, r6;
DROP FUNCTION est_rows(text);
