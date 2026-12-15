/* pg_refstats--1.0--1.1.sql */

-- complain if script is sourced in psql, rather than via ALTER EXTENSION
\echo Use "ALTER EXTENSION pg_refstats UPDATE TO '1.1'" to load this file. \quit

--
-- Reference pairs the module recognizes in a table.  type is the type column
-- (<p>_TYPE) of a composite pair (<p>_RTRef, <p>_RRRef), NULL if there is
-- none; such a pair gets a statistics object on all three columns.
--
-- The result type changes, so the function is dropped and created again:
-- privileges granted on it are lost, and the update fails if a view or
-- another object depends on it.
--
DROP FUNCTION pg_refstats_pairs(regclass);
CREATE FUNCTION pg_refstats_pairs(rel regclass,
                                  OUT tref text, OUT rref text, OUT type text)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'pg_refstats_pairs'
LANGUAGE C STRICT VOLATILE;

--
-- pg_refstats_build(rel) and pg_refstats_build_all() stay as they are.  The
-- variants with the upgrade flag also replace a two-column object the module
-- created on a composite pair that has a type column (permanent tables only)
-- by one on all three columns, keeping its name, schema and statistics
-- target.  They return the number of objects created, replacements included.
--
CREATE FUNCTION pg_refstats_build(rel regclass, upgrade boolean)
RETURNS integer
AS 'MODULE_PATHNAME', 'pg_refstats_build'
LANGUAGE C STRICT VOLATILE;

CREATE FUNCTION pg_refstats_build_all(upgrade boolean)
RETURNS integer AS $$
  SELECT coalesce(sum(@extschema@.pg_refstats_build(c.oid, pg_refstats_build_all.upgrade)), 0)::integer
  FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace
  WHERE c.relkind IN ('r', 'p')
    AND n.nspname NOT IN ('pg_catalog', 'information_schema')
    AND n.nspname NOT LIKE 'pg\_toast%'
    AND (c.relpersistence <> 't' OR n.oid = pg_my_temp_schema())
    AND pg_has_role(c.relowner, 'USAGE');
$$ LANGUAGE sql VOLATILE STRICT;
