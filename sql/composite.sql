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
SELECT pg_refstats_build('c_mixed', upgrade => true);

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
-- The type column after the pair: the two-column object stays ...
CREATE TABLE c_add3 (_fld8_rtref bytea, _fld8_rrref bytea);
SELECT statname, columns FROM pg_refstats_objects WHERE rel = 'c_add3'::regclass;
ALTER TABLE c_add3 ADD COLUMN _fld8_type bytea;
SELECT * FROM pg_refstats_pairs('c_add3');
SELECT statname, columns FROM pg_refstats_objects WHERE rel = 'c_add3'::regclass;
SELECT pg_refstats_build('c_add3');
-- ... until an upgrade replaces it, under the same name
SELECT pg_refstats_build('c_add3', upgrade => true);
SELECT statname, columns FROM pg_refstats_objects WHERE rel = 'c_add3'::regclass;
SELECT pg_refstats_build('c_add3', upgrade => true);

--
-- Upgrading a database built by an earlier version: two-column objects on
-- composite pairs, marked as the module's own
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
-- A two-column object somebody created by hand is never replaced
CREATE STATISTICS c_old_hand (ndistinct) ON _fld10_rtref, _fld10_rrref FROM c_old;
-- Without upgrade, nothing changes
SELECT pg_refstats_build_all();
SELECT stxname, stxkeys FROM pg_statistic_ext WHERE stxrelid = 'c_old'::regclass ORDER BY 1;
-- With it, the module's own object on the composite pair is replaced; the
-- plain pair and the object made by hand are left alone
SELECT pg_refstats_build_all(upgrade => true);
SELECT stxname, stxkeys, obj_description(oid, 'pg_statistic_ext') AS comment
FROM pg_statistic_ext WHERE stxrelid = 'c_old'::regclass ORDER BY 1;
SELECT pg_refstats_build_all(upgrade => true);
-- The other way: drop everything the module created and build it again
DROP STATISTICS c_old_fld9_refstat;
CREATE STATISTICS c_old_fld9_refstat (ndistinct, mcv) ON _fld9_rtref, _fld9_rrref FROM c_old;
COMMENT ON STATISTICS c_old_fld9_refstat IS 'pg_refstats - reference pair statistics';
SELECT pg_refstats_remove() > 0 AS removed;
SELECT pg_refstats_build_all() > 0 AS built;
SELECT stxname, stxkeys FROM pg_statistic_ext WHERE stxrelid = 'c_old'::regclass ORDER BY 1;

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
-- Objects on temporary tables carry no mark, so an upgrade leaves a
-- two-column object there alone
CREATE TEMP TABLE tt_c2 (_fld12_type bytea, _fld12_rtref bytea, _fld12_rrref bytea);
DROP STATISTICS pg_temp.tt_c2_fld12_refstat;
CREATE STATISTICS pg_temp.tt_c2_fld12_refstat ON _fld12_rtref, _fld12_rrref FROM tt_c2;
SELECT pg_refstats_build('tt_c2', upgrade => true);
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
-- a dump made with an earlier version: the pair alone; an upgrade fixes it
CREATE TABLE r4 (_fld14_type bytea, _fld14_rtref bytea, _fld14_rrref bytea, x bytea);
CREATE STATISTICS public.r4_fld14_refstat (ndistinct) ON _fld14_rtref, _fld14_rrref FROM public.r4;
COMMENT ON STATISTICS public.r4_fld14_refstat IS 'pg_refstats - reference pair statistics';
SELECT statname, columns, kinds FROM pg_refstats_objects WHERE rel = 'r4'::regclass;
SELECT pg_refstats_build('r4', upgrade => true);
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
-- An upgrade keeps the identity of the replaced object
--
SET pg_refstats.enable = off;
CREATE TABLE u1 (_fld19_type bytea, _fld19_rtref bytea, _fld19_rrref bytea,
                 _fld20_type bytea, _fld20_rtref bytea, _fld20_rrref bytea,
                 _fld21_type bytea, _fld21_rtref bytea, _fld21_rrref bytea,
                 _fld22_type bytea, _fld22_rtref bytea, _fld22_rrref bytea);
RESET pg_refstats.enable;
CREATE SCHEMA u_stats;
-- created under the table's old name, with a numeric suffix
CREATE STATISTICS u1_old_fld19_refstat1 (ndistinct) ON _fld19_rtref, _fld19_rrref FROM u1;
-- moved to another schema
CREATE STATISTICS u1_fld20_refstat (ndistinct) ON _fld20_rtref, _fld20_rrref FROM u1;
ALTER STATISTICS u1_fld20_refstat SET SCHEMA u_stats;
-- with its own statistics target
CREATE STATISTICS u1_fld21_refstat (ndistinct) ON _fld21_rtref, _fld21_rrref FROM u1;
ALTER STATISTICS u1_fld21_refstat SET STATISTICS 50;
-- a hand-made object created first (lower OID) next to the module's own one
CREATE STATISTICS u1_hand (ndistinct) ON _fld22_rtref, _fld22_rrref FROM u1;
CREATE STATISTICS u1_fld22_refstat (ndistinct) ON _fld22_rtref, _fld22_rrref FROM u1;
COMMENT ON STATISTICS u1_old_fld19_refstat1 IS 'pg_refstats - reference pair statistics';
COMMENT ON STATISTICS u_stats.u1_fld20_refstat IS 'pg_refstats - reference pair statistics';
COMMENT ON STATISTICS u1_fld21_refstat IS 'pg_refstats - reference pair statistics';
COMMENT ON STATISTICS u1_fld22_refstat IS 'pg_refstats - reference pair statistics';
ALTER TABLE u1 RENAME TO u1_new;
SET pg_refstats.kinds = 'ndistinct, mcv, dependencies';
SELECT pg_refstats_build('u1_new', upgrade => true);
RESET pg_refstats.kinds;
-- names, schemas and the target are kept; kinds come from pg_refstats.kinds
SELECT s.stxnamespace::regnamespace AS schema, s.stxname, s.stxkeys,
       s.stxstattarget, s.stxkind,
       obj_description(s.oid, 'pg_statistic_ext') IS NOT NULL AS ours
FROM pg_statistic_ext s WHERE s.stxrelid = 'u1_new'::regclass ORDER BY 2;
SELECT pg_refstats_build('u1_new', upgrade => true);
-- objects without data are ignored by the planner: ANALYZE fills them
INSERT INTO u1_new (_fld21_type, _fld21_rtref, _fld21_rrref)
SELECT '\x08', '\x00000001', decode(lpad(to_hex(i % 7), 32, '0'), 'hex')
FROM generate_series(1, 100) i;
ANALYZE u1_new;
SELECT s.stxname, d.stxdndistinct IS NOT NULL AS has_ndistinct,
       d.stxdmcv IS NOT NULL AS has_mcv
FROM pg_statistic_ext s JOIN pg_statistic_ext_data d ON d.stxoid = s.oid
WHERE s.stxrelid = 'u1_new'::regclass AND s.stxname = 'u1_fld21_refstat';
DROP TABLE u1_new;
DROP SCHEMA u_stats;

--
-- Version 1.0 of the SQL interface works with the new library, and the
-- update adds the type column and the upgrade option
--
DROP EXTENSION pg_refstats;
CREATE EXTENSION pg_refstats VERSION '1.0';
CREATE ROLE refstats_builder;
GRANT EXECUTE ON FUNCTION pg_refstats_build(regclass) TO refstats_builder;
SELECT * FROM pg_refstats_pairs('c_case');
SELECT pg_refstats_build('c_case');
-- automatic mode does not depend on the SQL interface
CREATE TABLE c_v10 (_fld15_type bytea, _fld15_rtref bytea, _fld15_rrref bytea);
SELECT statname, columns FROM pg_refstats_objects WHERE rel = 'c_v10'::regclass;
ALTER EXTENSION pg_refstats UPDATE TO '1.1';
SELECT * FROM pg_refstats_pairs('c_case');
SELECT p.proname, pg_get_function_arguments(p.oid) AS args
FROM pg_proc p JOIN pg_depend d ON d.objid = p.oid AND d.classid = 'pg_proc'::regclass
WHERE d.refclassid = 'pg_extension'::regclass AND d.deptype = 'e'
  AND d.refobjid = (SELECT oid FROM pg_extension WHERE extname = 'pg_refstats')
ORDER BY 1, 2;
-- the one-argument functions are kept, with their privileges
SELECT has_function_privilege('refstats_builder', 'pg_refstats_build(regclass)', 'EXECUTE');
SELECT pg_refstats_build('c_case') AS one_table, pg_refstats_build_all() > 0 AS all_tables;
SELECT pg_refstats_build_all(NULL);

DROP EXTENSION pg_refstats;
DROP ROLE refstats_builder;
DROP TABLE c_mixed, c_case, c_add1, c_add2, c_add3, c_old, c_data, c_v10, r3, r4, r5, r6;
DROP FUNCTION est_rows(text);
