# Two sessions building statistics on the same table at the same time:
# the second one must wait for the first and then find its object.
#
# A build on a table that already has its object keeps no lock on it:
# ANALYZE (which takes the same lock) does not wait.
#
# CREATE STATISTICS under the name of one of our objects (as a restore
# does) while other sessions drop, comment on or lock it: the module takes
# the object lock before the table lock, as DROP STATISTICS does, checks
# everything again under them, and neither fails on a stale lookup nor
# deadlocks.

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
step s1build2	{ SELECT pg_refstats_build('race2'); }
step s1drop	{ DROP STATISTICS race2_z_refstat; }
step s1comment	{ COMMENT ON STATISTICS race2_z_refstat IS 'pg_refstats - reference pair statistics'; }
step s1analyze	{ ANALYZE race2; }
step s1c	{ COMMIT; }

session s2
setup		{ LOAD 'pg_refstats'; }
step s2build	{ SELECT pg_refstats_build('race'); }
step s2list	{ SELECT stxname FROM pg_statistic_ext WHERE stxrelid = 'race'::regclass; }
step s2create	{ CREATE STATISTICS race2_z_refstat (mcv) ON ztref, zrref FROM race2; }
step s2analyze	{ ANALYZE race2; }
step s2list2	{ SELECT stxname, stxkind, obj_description(oid, 'pg_statistic_ext') AS comment FROM pg_statistic_ext WHERE stxrelid = 'race2'::regclass; }

session s3
setup		{ LOAD 'pg_refstats'; }
step s3b	{ BEGIN; }
step s3lock	{ LOCK race2 IN SHARE UPDATE EXCLUSIVE MODE; }
step s3c	{ COMMIT; }

permutation s1b s1build s2build s1c s2list
permutation s1b s1build2 s2analyze s1c
permutation s1b s1drop s2create s1c s2list2
permutation s1b s1comment s2create s1analyze s1c s2list2
permutation s3b s3lock s2create s1drop(s2create) s3c s2list2
