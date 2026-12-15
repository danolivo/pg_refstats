/* pg_refstats--1.0.sql */

-- complain if script is sourced in psql, rather than via CREATE EXTENSION
\echo Use "CREATE EXTENSION pg_refstats" to load this file. \quit

--
-- Reference pairs (<prefix>TRef, <prefix>RRef) the module recognizes in a
-- table.  type is the type column (<p>_TYPE) of a composite pair
-- (<p>_RTRef, <p>_RRRef), NULL if there is none; such a pair gets a
-- statistics object on all three columns.
--
CREATE FUNCTION pg_refstats_pairs(rel regclass,
                                  OUT tref text, OUT rref text, OUT type text)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'pg_refstats_pairs'
LANGUAGE C STRICT VOLATILE;

--
-- Create statistics on every reference pair of an existing table.
-- Pairs that already have a statistics object on exactly their columns
-- (or, for a composite pair with a type column, on the two reference
-- columns alone) are skipped.  Returns the number of objects created.
--
CREATE FUNCTION pg_refstats_build(rel regclass)
RETURNS integer
AS 'MODULE_PATHNAME', 'pg_refstats_build'
LANGUAGE C STRICT VOLATILE;

--
-- Run pg_refstats_build() over all user tables of the database the caller
-- owns (permanent ones; temporary tables of the current session too).
-- Returns the number of objects created.  Runs in one transaction: every
-- table that gets an object stays locked (ShareUpdateExclusiveLock) until
-- commit.
--
CREATE FUNCTION pg_refstats_build_all()
RETURNS integer AS $$
  SELECT coalesce(sum(@extschema@.pg_refstats_build(c.oid)), 0)::integer
  FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace
  WHERE c.relkind IN ('r', 'p')
    AND n.nspname NOT IN ('pg_catalog', 'information_schema')
    AND n.nspname NOT LIKE 'pg\_toast%'
    AND (c.relpersistence <> 't' OR n.oid = pg_my_temp_schema())
    AND pg_has_role(c.relowner, 'USAGE');
$$ LANGUAGE sql VOLATILE;

--
-- Statistics objects created by the module on permanent tables.
-- They carry the comment 'pg_refstats - reference pair statistics'.
--
CREATE VIEW pg_refstats_objects AS
  SELECT s.oid AS statoid,
         sn.nspname AS statschema, s.stxname AS statname,
         s.stxrelid::regclass AS rel,
         (SELECT array_agg(a.attname ORDER BY a.attnum)
            FROM pg_attribute a
           WHERE a.attrelid = s.stxrelid AND a.attnum = ANY (s.stxkeys)) AS columns,
         s.stxkind AS kinds
  FROM pg_statistic_ext s
  JOIN pg_namespace sn ON sn.oid = s.stxnamespace
  JOIN pg_description d ON d.objoid = s.oid AND d.classoid = 'pg_statistic_ext'::regclass
  WHERE d.description = 'pg_refstats - reference pair statistics';

--
-- Drop all statistics objects created by the module on permanent tables.
-- Returns the number of dropped objects.  DROP STATISTICS locks each table
-- (ShareUpdateExclusiveLock) until commit.
--
CREATE FUNCTION pg_refstats_remove()
RETURNS integer AS $$
DECLARE
  r record;
  n integer := 0;
BEGIN
  FOR r IN SELECT statschema, statname FROM @extschema@.pg_refstats_objects LOOP
    EXECUTE format('DROP STATISTICS %I.%I', r.statschema, r.statname);
    n := n + 1;
  END LOOP;
  RETURN n;
END;
$$ LANGUAGE plpgsql VOLATILE;
