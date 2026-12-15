# Two sessions building statistics on the same table at the same time:
# the second one must wait for the first and then find its object.

setup
{
	CREATE EXTENSION IF NOT EXISTS pg_refstats;
	SET pg_refstats.enable = off;
	CREATE TABLE race (xtref bytea, xrref bytea);
}

teardown
{
	DROP TABLE race;
	DROP EXTENSION pg_refstats;
}

session s1
setup		{ LOAD 'pg_refstats'; }
step s1b	{ BEGIN; }
step s1build	{ SELECT pg_refstats_build('race'); }
step s1c	{ COMMIT; }

session s2
setup		{ LOAD 'pg_refstats'; }
step s2build	{ SELECT pg_refstats_build('race'); }
step s2list	{ SELECT stxname FROM pg_statistic_ext WHERE stxrelid = 'race'::regclass; }

permutation s1b s1build s2build s1c s2list
