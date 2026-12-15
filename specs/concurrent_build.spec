# Two sessions building statistics on the same table at the same time:
# the second one must wait for the first and then find its object.
#
# CREATE STATISTICS under the name of one of our objects while another
# session drops that object: the module must decide under the table lock,
# find the object gone and let the statement run, not fail on a stale
# lookup.

setup
{
	CREATE EXTENSION IF NOT EXISTS pg_refstats;
	SET pg_refstats.enable = off;
	CREATE TABLE race (xtref bytea, xrref bytea);
	CREATE TABLE race2 (ztref bytea, zrref bytea);
	CREATE STATISTICS race2_z_refstat (ndistinct) ON ztref, zrref FROM race2;
	COMMENT ON STATISTICS race2_z_refstat IS 'pg_refstats - reference pair statistics';
}

teardown
{
	DROP TABLE race, race2;
	DROP EXTENSION pg_refstats;
}

session s1
setup		{ LOAD 'pg_refstats'; }
step s1b	{ BEGIN; }
step s1build	{ SELECT pg_refstats_build('race'); }
step s1drop	{ DROP STATISTICS race2_z_refstat; }
step s1c	{ COMMIT; }

session s2
setup		{ LOAD 'pg_refstats'; }
step s2build	{ SELECT pg_refstats_build('race'); }
step s2list	{ SELECT stxname FROM pg_statistic_ext WHERE stxrelid = 'race'::regclass; }
step s2create	{ CREATE STATISTICS race2_z_refstat (mcv) ON ztref, zrref FROM race2; }
step s2list2	{ SELECT stxname, stxkind, obj_description(oid, 'pg_statistic_ext') AS comment FROM pg_statistic_ext WHERE stxrelid = 'race2'::regclass; }

permutation s1b s1build s2build s1c s2list
permutation s1b s1drop s2create s1c s2list2
