--
-- Settings and functions
--
LOAD 'pg_refstats';
CREATE EXTENSION pg_refstats;

-- Statistics kinds
SET pg_refstats.kinds = 'ndistinct';
CREATE TABLE k1 (atref bytea, arref bytea);
SET pg_refstats.kinds = 'ndistinct,dependencies';
CREATE TABLE k2 (atref bytea, arref bytea);
SET pg_refstats.kinds = 'mcv';
CREATE TABLE k4 (atref bytea, arref bytea);
SET pg_refstats.kinds = 'ndistinct,dependencies,mcv';
CREATE TABLE k5 (atref bytea, arref bytea);
-- the default: ndistinct, mcv
RESET pg_refstats.kinds;
CREATE TABLE k3 (atref bytea, arref bytea);
SELECT rel, kinds FROM pg_refstats_objects WHERE rel::text LIKE 'k_' ORDER BY 1;
SET pg_refstats.kinds = 'histogram';
SET pg_refstats.kinds = '';
SHOW pg_refstats.kinds;

-- An error while creating statistics never breaks CREATE TABLE: an event
-- trigger that rejects CREATE STATISTICS turns it into a WARNING
CREATE FUNCTION no_stats() RETURNS event_trigger AS $$
BEGIN
  RAISE EXCEPTION 'statistics are not welcome here';
END $$ LANGUAGE plpgsql;
CREATE EVENT TRIGGER no_stats ON ddl_command_start
  WHEN TAG IN ('CREATE STATISTICS') EXECUTE FUNCTION no_stats();
CREATE TABLE e1 (etref bytea, erref bytea);
SELECT count(*) FROM pg_statistic_ext WHERE stxrelid = 'e1'::regclass;
-- ... while the manual build reports the error as is
SELECT pg_refstats_build('e1');
DROP EVENT TRIGGER no_stats;
DROP FUNCTION no_stats();
DROP TABLE e1;


-- Reserved prefix
SET pg_refstats.no_such_setting = on;

-- pg_refstats_build_all() for tables created before the module was loaded
SET pg_refstats.enable = off;
CREATE TABLE old1 (_recordertref bytea, _recorderrref bytea);
CREATE TABLE old2 (_fld1_rtref bytea, _fld1_rrref bytea, _fld2tref bytea, _fld2rref bytea);
CREATE TABLE old3 (a int);
RESET pg_refstats.enable;
SELECT pg_refstats_build_all();
SELECT pg_refstats_build_all();
SELECT rel, statname, columns FROM pg_refstats_objects WHERE rel::text LIKE 'old%' ORDER BY 2;

-- Not a table
CREATE VIEW v1 AS SELECT * FROM old1;
SELECT pg_refstats_build('v1');

-- CREATE TABLE inside a function
CREATE FUNCTION mk() RETURNS void AS $$
BEGIN
  EXECUTE 'CREATE TABLE f1 (ctref bytea, crref bytea)';
END $$ LANGUAGE plpgsql;
SELECT mk();
SELECT statname FROM pg_refstats_objects WHERE rel = 'f1'::regclass;

-- Table owned by another role: statistics are created as the table owner
CREATE ROLE refstats_owner;
GRANT CREATE ON SCHEMA public TO refstats_owner;
SET ROLE refstats_owner;
CREATE TABLE public.own1 (otref bytea, orref bytea);
RESET ROLE;
SELECT r.rolname FROM pg_statistic_ext s JOIN pg_roles r ON r.oid = s.stxowner
WHERE s.stxrelid = 'own1'::regclass;

-- Only the owner may build statistics on a table by hand
CREATE TABLE own2 (ptref bytea, prref bytea);
SET pg_refstats.enable = off;
CREATE TABLE own3 (qtref bytea, qrref bytea);
RESET pg_refstats.enable;
SET ROLE refstats_owner;
SELECT pg_refstats_build('own3');
SELECT pg_refstats_build_all();
RESET ROLE;
SELECT count(*) FROM pg_statistic_ext WHERE stxrelid = 'own3'::regclass;
DROP TABLE own2, own3;

DROP EXTENSION pg_refstats;
DROP TABLE k1, k2, k3, k4, k5, old1, old2, old3, f1, own1 CASCADE;
DROP FUNCTION mk();
REVOKE CREATE ON SCHEMA public FROM refstats_owner;
DROP ROLE refstats_owner;

-- A relation created and rolled back inside a subtransaction is forgotten;
-- the next table is handled as usual
LOAD 'pg_refstats';
CREATE EXTENSION pg_refstats;
DO $$
BEGIN
  BEGIN
    CREATE TABLE sx1 AS SELECT '\x01'::bytea AS atref, '\x02'::bytea AS arref, 1/0 AS boom;
  EXCEPTION WHEN division_by_zero THEN
    RAISE NOTICE 'rolled back';
  END;
  CREATE TABLE sx2 (btref bytea, brref bytea);
END $$;
SELECT to_regclass('sx1') IS NULL AS sx1_gone;
SELECT statname FROM pg_refstats_objects WHERE rel = 'sx2'::regclass;

-- Only the table owner may replace an automatic object with an explicit one
CREATE ROLE refstats_other;
GRANT CREATE ON SCHEMA public TO refstats_other;
CREATE TABLE sx3 (ctref bytea, crref bytea);
SET ROLE refstats_other;
CREATE STATISTICS public.sx3_c_refstat (dependencies) ON ctref, crref FROM public.sx3;
RESET ROLE;
SELECT statname, kinds FROM pg_refstats_objects WHERE rel = 'sx3'::regclass;
REVOKE CREATE ON SCHEMA public FROM refstats_other;
DROP ROLE refstats_other;
DROP TABLE sx2, sx3;
DROP EXTENSION pg_refstats;
