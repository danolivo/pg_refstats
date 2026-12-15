# Two sessions building statistics on the same table at the same time:
# the second one must wait for the first and then find its object.
# The same for an upgrade of a two-column object on a composite pair: the
# second session must find the replacement, not try to drop the old object
# again.

setup
{
	CREATE EXTENSION IF NOT EXISTS pg_refstats;
	SET pg_refstats.enable = off;
	CREATE TABLE race (xtref bytea, xrref bytea);
	CREATE TABLE race3 (y_type bytea, y_rtref bytea, y_rrref bytea);
	CREATE STATISTICS race3_y_refstat (ndistinct) ON y_rtref, y_rrref FROM race3;
	COMMENT ON STATISTICS race3_y_refstat IS 'pg_refstats - reference pair statistics';
}

teardown
{
	DROP TABLE race, race3;
	DROP EXTENSION pg_refstats;
}

session s1
setup		{ LOAD 'pg_refstats'; }
step s1b	{ BEGIN; }
step s1build	{ SELECT pg_refstats_build('race'); }
step s1upgrade	{ SELECT pg_refstats_build('race3', upgrade => true); }
step s1c	{ COMMIT; }

session s2
setup		{ LOAD 'pg_refstats'; }
step s2build	{ SELECT pg_refstats_build('race'); }
step s2upgrade	{ SELECT pg_refstats_build('race3', upgrade => true); }
step s2list	{ SELECT stxname FROM pg_statistic_ext WHERE stxrelid = 'race'::regclass; }
step s2list3	{ SELECT stxname, stxkeys FROM pg_statistic_ext WHERE stxrelid = 'race3'::regclass; }

permutation s1b s1build s2build s1c s2list
permutation s1b s1upgrade s2upgrade s1c s2list3
