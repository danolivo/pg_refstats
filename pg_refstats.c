/*-------------------------------------------------------------------------
 *
 * pg_refstats.c
 *		Create extended statistics on 1C:Enterprise reference column pairs.
 *
 * A reference in a 1C:Enterprise database is stored in two bytea columns that
 * share a name prefix: <prefix>TRef holds the type (the number of the table
 * of the referenced object) and <prefix>RRef holds the object identifier.
 * Examples: _RecorderTRef/_RecorderRRef in registers, _Fld123_RTRef/
 * _Fld123_RRRef for composite-type attributes, _Q_000_F_001TRef/
 * _Q_000_F_001RRef in temporary tables built by 1C queries.  The identifier
 * determines the type, but the planner treats the two columns as independent
 * and multiplies their selectivities.
 *
 * The module watches for new tables and new columns and, after the command
 * that created them has finished, creates an extended statistics object
 * on each such pair.  Permanent and temporary tables are handled separately:
 * see create_pair_statistics().
 *
 * Copyright (c) 2026, Andrei Lepikhov
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/relation.h"
#include "access/xact.h"
#include "catalog/catalog.h"
#include "catalog/dependency.h"
#include "catalog/namespace.h"
#include "catalog/objectaccess.h"
#include "catalog/objectaddress.h"
#include "catalog/pg_class.h"
#include "catalog/pg_extension.h"
#include "catalog/pg_statistic_ext.h"
#include "catalog/pg_type.h"
#include "commands/comment.h"
#include "commands/defrem.h"
#include "commands/extension.h"
#include "executor/spi.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "nodes/pg_list.h"
#include "storage/lmgr.h"
#include "tcop/utility.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/resowner.h"
#include "utils/rel.h"
#include "utils/syscache.h"
#include "utils/varlena.h"

PG_MODULE_MAGIC;

#define MODULE_NAME		"pg_refstats"
#define STAT_COMMENT	MODULE_NAME " - reference pair statistics"

/* GUCs */
static bool refstats_enable = true;
static bool refstats_permanent = true;
static bool refstats_temp = true;
static char *refstats_kinds = "dependencies, ndistinct";

/* Previous hooks */
static object_access_hook_type prev_object_access_hook = NULL;
static ProcessUtility_hook_type prev_ProcessUtility_hook = NULL;

/*
 * Relations created or altered by the current utility command, with the
 * subtransaction nesting level at which that happened.  Lives in
 * TopMemoryContext; cleared after each utility command, on transaction abort,
 * and trimmed on subtransaction abort, so that an OID of a relation that was
 * rolled back never stays in the list.
 */
typedef struct Candidate
{
	Oid			relid;
	int			nestlevel;
} Candidate;

static List *candidates = NIL;
static bool xact_callback_registered = false;

void		_PG_init(void);

PG_FUNCTION_INFO_V1(pg_refstats_build);
PG_FUNCTION_INFO_V1(pg_refstats_pairs);

/* A pair of reference columns found in a table */
typedef struct RefPair
{
	AttrNumber	tref;			/* <prefix>tref */
	AttrNumber	rref;			/* <prefix>rref */
	char	   *prefix;			/* common prefix, lower case */
} RefPair;

/*
 * Check the list of statistics kinds.  Accepts a comma-separated list of
 * "dependencies" and "ndistinct".
 *
 * "mcv" is rejected on purpose.  A reference pair has far more distinct values
 * than MCV slots, and ANALYZE samples whole blocks while the rows of one
 * document sit next to each other: the documents that do make it into the
 * list get their frequency inflated several times.  Every selectivity
 * estimate on the pair also walks the whole list, and a register with many
 * indexes estimates the same clauses once per index path, so planning gets
 * an order of magnitude slower.  The MCV part pays off only once join
 * selectivity can use extended statistics; until then it is cost without
 * benefit.
 */
static bool
check_kinds(char **newval, void **extra, GucSource source)
{
	char	   *raw = pstrdup(*newval);
	List	   *elems;
	ListCell   *lc;

	if (!SplitIdentifierString(raw, ',', &elems))
	{
		GUC_check_errdetail("List syntax is invalid.");
		pfree(raw);
		list_free(elems);
		return false;
	}

	if (elems == NIL)
	{
		GUC_check_errdetail("At least one statistics kind is required.");
		pfree(raw);
		return false;
	}

	foreach(lc, elems)
	{
		char	   *kind = (char *) lfirst(lc);

		if (strcmp(kind, "mcv") == 0)
		{
			GUC_check_errdetail("Statistics kind \"mcv\" is not supported.");
			GUC_check_errhint("An MCV list on a reference pair inflates the frequency of sampled "
							  "references and makes planning slower; use \"dependencies\" and \"ndistinct\".");
			pfree(raw);
			list_free(elems);
			return false;
		}
		if (strcmp(kind, "dependencies") != 0 &&
			strcmp(kind, "ndistinct") != 0)
		{
			GUC_check_errdetail("Unrecognized statistics kind: \"%s\".", kind);
			pfree(raw);
			list_free(elems);
			return false;
		}
	}

	pfree(raw);
	list_free(elems);
	return true;
}

/*
 * Find reference pairs in a relation: bytea columns <p>tref and <p>rref.
 *
 * One rule covers all the 1C spellings, because names are compared in lower
 * case: _recordertref/_recorderrref, _fld1_rtref/_fld1_rrref,
 * _q_000_f_001tref/_q_000_f_001rref, _invaluelisttref/_invaluelistrref.
 */
static List *
find_ref_pairs(Relation rel)
{
	TupleDesc	tupdesc = RelationGetDescr(rel);
	List	   *pairs = NIL;
	int			i;

	for (i = 0; i < tupdesc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(tupdesc, i);
		const char *name = NameStr(att->attname);
		size_t		len = strlen(name);
		char	   *prefix;
		char	   *rname;
		AttrNumber	rattnum;

		if (att->attisdropped || att->atttypid != BYTEAOID)
			continue;
		if (len <= 4 || pg_strcasecmp(name + len - 4, "tref") != 0)
			continue;

		prefix = pnstrdup(name, len - 4);
		for (char *c = prefix; *c; c++)
			*c = pg_ascii_tolower((unsigned char) *c);
		rname = psprintf("%srref", prefix);

		rattnum = InvalidAttrNumber;
		for (int j = 0; j < tupdesc->natts; j++)
		{
			Form_pg_attribute ratt = TupleDescAttr(tupdesc, j);

			if (!ratt->attisdropped && ratt->atttypid == BYTEAOID &&
				pg_strcasecmp(NameStr(ratt->attname), rname) == 0)
			{
				rattnum = ratt->attnum;
				break;
			}
		}

		if (AttributeNumberIsValid(rattnum))
		{
			RefPair    *pair = palloc(sizeof(RefPair));

			pair->tref = att->attnum;
			pair->rref = rattnum;
			pair->prefix = prefix;
			pairs = lappend(pairs, pair);
		}
		pfree(rname);
	}

	return pairs;
}

/*
 * Does the relation already have a statistics object on exactly this pair of
 * columns (any kinds, no expressions)?  Then we don't add another one: it
 * might have been created by hand, by a script, or restored from a dump.
 */
static bool
pair_has_statistics(Relation rel, RefPair *pair)
{
	List	   *stats = RelationGetStatExtList(rel);
	ListCell   *lc;
	bool		found = false;

	foreach(lc, stats)
	{
		Oid			statoid = lfirst_oid(lc);
		HeapTuple	tup;
		Form_pg_statistic_ext form;
		bool		isnull;

		tup = SearchSysCache1(STATEXTOID, ObjectIdGetDatum(statoid));
		if (!HeapTupleIsValid(tup))
			continue;
		form = (Form_pg_statistic_ext) GETSTRUCT(tup);

		(void) SysCacheGetAttr(STATEXTOID, tup, Anum_pg_statistic_ext_stxexprs,
							   &isnull);
		if (isnull && form->stxkeys.dim1 == 2)
		{
			AttrNumber	a = form->stxkeys.values[0];
			AttrNumber	b = form->stxkeys.values[1];

			if ((a == pair->tref && b == pair->rref) ||
				(a == pair->rref && b == pair->tref))
				found = true;
		}
		ReleaseSysCache(tup);
		if (found)
			break;
	}

	list_free(stats);
	return found;
}

/*
 * Choose a name for the statistics object that is free in the namespace:
 * <relname>_<prefix>_refstat, refstat1, refstat2, ...
 */
static char *
choose_stat_name(const char *relname, const char *prefix, Oid nspid)
{
	char	   *p;
	size_t		len;
	int			pass = 0;
	char		label[NAMEDATALEN];

	/*
	 * "_recorder" -> "recorder", "_fld102_r" -> "fld102", "ref_" -> "ref":
	 * the separators come from makeObjectName.
	 */
	while (*prefix == '_')
		prefix++;
	p = pstrdup(prefix);
	len = strlen(p);
	if (len > 2 && strcmp(p + len - 2, "_r") == 0)
		p[len -= 2] = '\0';
	while (len > 0 && p[len - 1] == '_')
		p[--len] = '\0';

	strlcpy(label, "refstat", sizeof(label));
	for (;;)
	{
		char	   *name = makeObjectName(relname, p, label);

		if (!SearchSysCacheExists2(STATEXTNAMENSP,
								   CStringGetDatum(name),
								   ObjectIdGetDatum(nspid)))
			return name;

		pfree(name);
		snprintf(label, sizeof(label), "refstat%d", ++pass);
	}
}

/*
 * Create a statistics object on one reference pair.
 *
 * Permanent tables: the object goes into the table's schema, gets a comment
 * marking it as ours and, if the extension exists in this database, an AUTO
 * dependency on the extension, so DROP EXTENSION removes all of them and
 * pg_refstats_remove() can find them.
 *
 * Temporary tables: the object goes into the session's temporary schema (the
 * table's own namespace), so names of different sessions never collide, and
 * it is dropped together with the table.  No comment and no dependency on the
 * extension: temporary tables are created by every session (1C creates each
 * one once per session and then reuses it), and every extra catalog row
 * counts.  An extension-level DROP must not reach into other sessions'
 * temporary schemas either.
 *
 * Returns true if the object was created.
 */
static bool
create_pair_statistics(Relation rel, RefPair *pair)
{
	TupleDesc	tupdesc = RelationGetDescr(rel);
	bool		is_temp = RelationUsesLocalBuffers(rel);
	Oid			nspid = RelationGetNamespace(rel);
	char	   *nspname = get_namespace_name(nspid);
	/*
	 * Copy the names now: the CommandCounterIncrement() below rebuilds the
	 * relcache entry, and nothing guarantees that rd_att or rd_rel survive
	 * it at the same address.
	 */
	char	   *relname = pstrdup(RelationGetRelationName(rel));
	char	   *trefname = pstrdup(NameStr(TupleDescAttr(tupdesc, pair->tref - 1)->attname));
	char	   *rrefname = pstrdup(NameStr(TupleDescAttr(tupdesc, pair->rref - 1)->attname));
	char	   *statname;
	StringInfoData sql;
	int			ret;
	Oid			statoid;

	if (pair_has_statistics(rel, pair))
		return false;

	statname = choose_stat_name(relname, pair->prefix, nspid);

	initStringInfo(&sql);
	appendStringInfo(&sql, "CREATE STATISTICS %s (%s) ON %s, %s FROM %s",
					 quote_qualified_identifier(nspname, statname),
					 refstats_kinds,
					 quote_identifier(trefname),
					 quote_identifier(rrefname),
					 quote_qualified_identifier(nspname, relname));

	if (SPI_connect() != SPI_OK_CONNECT)
		elog(ERROR, "SPI_connect failed");
	ret = SPI_execute(sql.data, false, 0);
	if (ret != SPI_OK_UTILITY)
		elog(ERROR, "%s: SPI_execute returned %d for \"%s\"",
			 MODULE_NAME, ret, sql.data);
	SPI_finish();

	CommandCounterIncrement();

	statoid = get_statistics_object_oid(list_make2(makeString(nspname),
												   makeString(statname)),
										false);

	if (!is_temp)
	{
		Oid			extoid = get_extension_oid(MODULE_NAME, true);
		ObjectAddress obj;

		ObjectAddressSet(obj, StatisticExtRelationId, statoid);
		CreateComments(statoid, StatisticExtRelationId, 0, STAT_COMMENT);

		if (OidIsValid(extoid))
		{
			ObjectAddress ext;

			ObjectAddressSet(ext, ExtensionRelationId, extoid);
			recordDependencyOn(&obj, &ext, DEPENDENCY_AUTO);
		}
		CommandCounterIncrement();
	}

	elog(DEBUG1, "%s: created statistics %s.%s on %s.%s (%s, %s)",
		 MODULE_NAME, nspname, statname, nspname, relname, trefname, rrefname);

	pfree(sql.data);
	return true;
}

/*
 * Process one relation.  Runs as the table owner inside a security-restricted
 * operation with GUC changes local to it, as index builds do.
 * Returns the number of statistics objects created.
 */
static int
process_relation(Oid relid, bool forced, bool temp_ok)
{
	Relation	rel;
	List	   *pairs;
	ListCell   *lc;
	int			created = 0;
	bool		is_temp;
	Oid			save_userid;
	int			save_sec_context;
	int			save_nestlevel;

	rel = try_relation_open(relid, AccessShareLock);
	if (rel == NULL)
		return 0;

	if (rel->rd_rel->relkind != RELKIND_RELATION &&
		rel->rd_rel->relkind != RELKIND_PARTITIONED_TABLE)
	{
		relation_close(rel, AccessShareLock);
		return 0;
	}

	/* System catalogs and TOAST are never interesting */
	if (IsCatalogNamespace(RelationGetNamespace(rel)) ||
		IsToastNamespace(RelationGetNamespace(rel)))
	{
		relation_close(rel, AccessShareLock);
		return 0;
	}

	is_temp = RelationUsesLocalBuffers(rel);
	if (!forced &&
		((is_temp && (!refstats_temp || !temp_ok)) ||
		 (!is_temp && !refstats_permanent)))
	{
		relation_close(rel, AccessShareLock);
		return 0;
	}

	pairs = find_ref_pairs(rel);
	if (pairs == NIL)
	{
		/* Nothing done: don't keep thousands of locks in build_all() */
		relation_close(rel, AccessShareLock);
		return 0;
	}

	/*
	 * Take the lock CREATE STATISTICS will take anyway before checking for
	 * existing objects.  It conflicts with itself, so two sessions running
	 * pg_refstats_build() on one table are serialized, and the second one
	 * sees the objects of the first (acquiring the lock processes pending
	 * invalidations).  A no-op for a table this transaction has just created
	 * or altered: it already holds AccessExclusiveLock.
	 */
	LockRelationOid(relid, ShareUpdateExclusiveLock);

	GetUserIdAndSecContext(&save_userid, &save_sec_context);
	SetUserIdAndSecContext(rel->rd_rel->relowner,
						   save_sec_context | SECURITY_RESTRICTED_OPERATION);
	save_nestlevel = NewGUCNestLevel();

	foreach(lc, pairs)
	{
		if (create_pair_statistics(rel, (RefPair *) lfirst(lc)))
			created++;
	}

	AtEOXact_GUC(false, save_nestlevel);
	SetUserIdAndSecContext(save_userid, save_sec_context);

	/* Locks are kept until the end of the transaction */
	relation_close(rel, NoLock);
	return created;
}

/*
 * Is the automatic machinery allowed to run right now?
 */
static bool
auto_mode_allowed(void)
{
	if (!refstats_enable || (!refstats_permanent && !refstats_temp))
		return false;
	if (!IsNormalProcessingMode() || IsBinaryUpgrade || creating_extension)
		return false;
	return true;
}

/*
 * Temporary tables are skipped while Tantor's in-memory catalog for temporary
 * tables is on: we would add regular catalog rows on top of it.  The setting
 * doesn't exist in other builds.
 */
static bool
temp_tables_allowed(void)
{
	const char *memcat = GetConfigOption("enable_temp_memory_catalog", true, false);

	return !(memcat != NULL && strcmp(memcat, "on") == 0);
}

/*
 * Cheap pre-check outside of a subtransaction: is it a table we handle, and
 * does it have at least one reference pair?  Indexes, sequences and tables
 * without pairs (most of them) are dismissed here.
 */
static bool
relation_needs_work(Oid relid, bool temp_ok)
{
	char		relkind = get_rel_relkind(relid);
	char		persistence;
	Relation	rel;
	List	   *pairs;
	bool		result;

	if (relkind != RELKIND_RELATION && relkind != RELKIND_PARTITIONED_TABLE)
		return false;

	persistence = get_rel_persistence(relid);
	if (persistence == RELPERSISTENCE_TEMP ? (!refstats_temp || !temp_ok)
		: !refstats_permanent)
		return false;

	rel = try_relation_open(relid, AccessShareLock);
	if (rel == NULL)
		return false;
	pairs = find_ref_pairs(rel);
	result = (pairs != NIL);
	list_free_deep(pairs);
	relation_close(rel, AccessShareLock);

	return result;
}

/*
 * Automatic mode must never break the command that created the table (for
 * 1C that would be an application error).  Run the work in a subtransaction
 * and turn any error into a WARNING.
 */
static void
process_relation_safely(Oid relid, bool temp_ok)
{
	MemoryContext oldcontext = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;

	BeginInternalSubTransaction(NULL);
	MemoryContextSwitchTo(oldcontext);

	PG_TRY();
	{
		(void) process_relation(relid, false, temp_ok);
		ReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldcontext);
		CurrentResourceOwner = oldowner;
	}
	PG_CATCH();
	{
		ErrorData  *edata;
		char	   *relname;

		MemoryContextSwitchTo(oldcontext);
		edata = CopyErrorData();
		FlushErrorState();

		RollbackAndReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldcontext);
		CurrentResourceOwner = oldowner;

		relname = get_rel_name(relid);
		ereport(WARNING,
				(errmsg("%s: could not create statistics on table \"%s\": %s",
						MODULE_NAME, relname ? relname : "?", edata->message),
				 errhint("The table itself was created.")));
		FreeErrorData(edata);
	}
	PG_END_TRY();
}

static void
refstats_xact_callback(XactEvent event, void *arg)
{
	if (event == XACT_EVENT_ABORT || event == XACT_EVENT_PARALLEL_ABORT)
	{
		/* The list lives in TopMemoryContext: free it explicitly */
		list_free_deep(candidates);
		candidates = NIL;
	}
}

/*
 * A relation created inside a subtransaction that is rolled back no longer
 * exists, and its OID could in principle be reused: forget it.  On commit of
 * a subtransaction its candidates move to the parent level.
 */
static void
refstats_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
						  SubTransactionId parentSubid, void *arg)
{
	int			level = GetCurrentTransactionNestLevel();
	ListCell   *lc;

	if (candidates == NIL)
		return;

	foreach(lc, candidates)
	{
		Candidate  *c = (Candidate *) lfirst(lc);

		if (c->nestlevel < level)
			continue;
		if (event == SUBXACT_EVENT_ABORT_SUB)
		{
			candidates = foreach_delete_current(candidates, lc);
			pfree(c);
		}
		else if (event == SUBXACT_EVENT_COMMIT_SUB)
			c->nestlevel = level - 1;
	}
}

/*
 * Remember relations created by the current command, and relations that got
 * a new column.  We can't act here: the object isn't complete yet.
 */
static void
refstats_object_access(ObjectAccessType access, Oid classId, Oid objectId,
					   int subId, void *arg)
{
	ListCell   *lc;

	if (prev_object_access_hook)
		(*prev_object_access_hook) (access, classId, objectId, subId, arg);

	if (access != OAT_POST_CREATE || classId != RelationRelationId)
		return;
	if (!refstats_enable || !IsNormalProcessingMode())
		return;

	foreach(lc, candidates)
	{
		if (((Candidate *) lfirst(lc))->relid == objectId)
			return;
	}

	{
		MemoryContext oldctx = MemoryContextSwitchTo(TopMemoryContext);
		Candidate  *c = palloc(sizeof(Candidate));

		c->relid = objectId;
		c->nestlevel = GetCurrentTransactionNestLevel();
		candidates = lappend(candidates, c);
		MemoryContextSwitchTo(oldctx);
	}
}

/*
 * Is this statistics object one of ours (permanent tables carry the comment)?
 */
static bool
is_our_statistics(Oid statoid)
{
	char	   *comment = GetComment(statoid, StatisticExtRelationId, 0);

	return comment != NULL && strcmp(comment, STAT_COMMENT) == 0;
}

/*
 * CREATE STATISTICS with the name of an object we created ourselves, on the
 * same table and the same two columns.  This is what a restore from pg_dump
 * does: CREATE TABLE fires the module, then the dump recreates the original
 * object under the same name.  Let the explicit definition win: drop ours,
 * so the command succeeds and the result is exactly what was dumped.
 */
static void
yield_to_explicit_statistics(CreateStatsStmt *stmt)
{
	Oid			statoid;
	Oid			relid;
	HeapTuple	tup;
	Form_pg_statistic_ext form;
	bool		isnull;
	bool		same = false;
	RangeVar   *rv;
	ListCell   *lc;
	List	   *cols = NIL;

	if (stmt->defnames == NIL || list_length(stmt->relations) != 1 ||
		list_length(stmt->exprs) != 2)
		return;

	statoid = get_statistics_object_oid(stmt->defnames, true);
	if (!OidIsValid(statoid) || !is_our_statistics(statoid))
		return;

	rv = (RangeVar *) linitial(stmt->relations);
	if (!IsA(rv, RangeVar))
		return;
	relid = RangeVarGetRelid(rv, NoLock, true);
	if (!OidIsValid(relid))
		return;

	foreach(lc, stmt->exprs)
	{
		StatsElem  *selem = lfirst_node(StatsElem, lc);
		AttrNumber	attnum;

		if (selem->name == NULL)
			return;
		attnum = get_attnum(relid, selem->name);
		if (!AttributeNumberIsValid(attnum))
			return;
		cols = lappend_int(cols, attnum);
	}

	tup = SearchSysCache1(STATEXTOID, ObjectIdGetDatum(statoid));
	if (!HeapTupleIsValid(tup))
		return;
	form = (Form_pg_statistic_ext) GETSTRUCT(tup);
	(void) SysCacheGetAttr(STATEXTOID, tup, Anum_pg_statistic_ext_stxexprs, &isnull);
	if (form->stxrelid == relid && isnull && form->stxkeys.dim1 == 2 &&
		list_member_int(cols, form->stxkeys.values[0]) &&
		list_member_int(cols, form->stxkeys.values[1]))
		same = true;
	ReleaseSysCache(tup);

	/*
	 * Only the table owner may replace the object.  Anyone else's CREATE
	 * STATISTICS would fail on the privilege check anyway; don't drop
	 * anything on their behalf, even inside a transaction that is going to
	 * roll back.
	 */
	if (same && !object_ownercheck(RelationRelationId, relid, GetUserId()))
		same = false;

	if (same)
	{
		ObjectAddress obj;

		ObjectAddressSet(obj, StatisticExtRelationId, statoid);
		performDeletion(&obj, DROP_RESTRICT, PERFORM_DELETION_INTERNAL);
		CommandCounterIncrement();
		elog(DEBUG1, "%s: replaced automatic statistics object by an explicit one",
			 MODULE_NAME);
	}
}

static void
refstats_ProcessUtility(PlannedStmt *pstmt, const char *queryString,
						bool readOnlyTree, ProcessUtilityContext context,
						ParamListInfo params, QueryEnvironment *queryEnv,
						DestReceiver *dest, QueryCompletion *qc)
{
	List	   *todo;
	ListCell   *lc;

	if (IsA(pstmt->utilityStmt, CreateStatsStmt) && IsNormalProcessingMode())
		yield_to_explicit_statistics((CreateStatsStmt *) pstmt->utilityStmt);

	if (prev_ProcessUtility_hook)
		(*prev_ProcessUtility_hook) (pstmt, queryString, readOnlyTree, context,
									 params, queryEnv, dest, qc);
	else
		standard_ProcessUtility(pstmt, queryString, readOnlyTree, context,
								params, queryEnv, dest, qc);

	if (candidates == NIL)
		return;

	/*
	 * Take the list over before processing: our own CREATE STATISTICS goes
	 * through this hook too and must not see it.
	 */
	todo = candidates;
	candidates = NIL;

	if (!IsTransactionState() || !auto_mode_allowed())
	{
		list_free_deep(todo);
		return;
	}

	PG_TRY();
	{
		bool		temp_ok = temp_tables_allowed();

		foreach(lc, todo)
		{
			Oid			relid = ((Candidate *) lfirst(lc))->relid;

			if (relation_needs_work(relid, temp_ok))
				process_relation_safely(relid, temp_ok);
		}
	}
	PG_FINALLY();
	{
		list_free_deep(todo);
	}
	PG_END_TRY();
}

/*
 * pg_refstats_build(rel regclass) returns integer
 *
 * Create statistics on all reference pairs of an existing table.  Works
 * regardless of the automatic-mode settings.  Returns the number of objects
 * created (pairs that already have statistics are skipped).
 */
Datum
pg_refstats_build(PG_FUNCTION_ARGS)
{
	Oid			relid = PG_GETARG_OID(0);
	char		relkind = get_rel_relkind(relid);

	if (relkind == '\0')
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_TABLE),
				 errmsg("relation with OID %u does not exist", relid)));

	/*
	 * The objects are created as the table owner: only the owner (or a
	 * member of the owning role) may ask for that.
	 */
	if (!object_ownercheck(RelationRelationId, relid, GetUserId()))
		aclcheck_error(ACLCHECK_NOT_OWNER, get_relkind_objtype(relkind),
					   get_rel_name(relid));

	PG_RETURN_INT32(process_relation(relid, true, true));
}

/*
 * pg_refstats_pairs(rel regclass) returns setof (tref name, rref name)
 *
 * Show reference pairs the module recognizes in a table.
 */
Datum
pg_refstats_pairs(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	Oid			relid = PG_GETARG_OID(0);
	Relation	rel;
	List	   *pairs;
	ListCell   *lc;

	InitMaterializedSRF(fcinfo, 0);

	rel = relation_open(relid, AccessShareLock);
	pairs = find_ref_pairs(rel);
	foreach(lc, pairs)
	{
		RefPair    *pair = (RefPair *) lfirst(lc);
		TupleDesc	tupdesc = RelationGetDescr(rel);
		Datum		values[2];
		bool		nulls[2] = {false, false};

		values[0] = CStringGetTextDatum(NameStr(TupleDescAttr(tupdesc, pair->tref - 1)->attname));
		values[1] = CStringGetTextDatum(NameStr(TupleDescAttr(tupdesc, pair->rref - 1)->attname));
		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}
	relation_close(rel, AccessShareLock);

	return (Datum) 0;
}

void
_PG_init(void)
{
	DefineCustomBoolVariable(MODULE_NAME ".enable",
							 "Create extended statistics on reference column pairs of new tables.",
							 NULL,
							 &refstats_enable,
							 true,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	DefineCustomBoolVariable(MODULE_NAME ".permanent_tables",
							 "Handle permanent (and unlogged) tables.",
							 NULL,
							 &refstats_permanent,
							 true,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	DefineCustomBoolVariable(MODULE_NAME ".temp_tables",
							 "Handle temporary tables.",
							 "Has no effect while Tantor's enable_temp_memory_catalog is on.",
							 &refstats_temp,
							 true,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	DefineCustomStringVariable(MODULE_NAME ".kinds",
							   "Statistics kinds to build: dependencies, ndistinct.",
							   NULL,
							   &refstats_kinds,
							   "dependencies, ndistinct",
							   PGC_USERSET,
							   GUC_LIST_INPUT,
							   check_kinds, NULL, NULL);

	MarkGUCPrefixReserved(MODULE_NAME);

	prev_object_access_hook = object_access_hook;
	object_access_hook = refstats_object_access;

	prev_ProcessUtility_hook = ProcessUtility_hook;
	ProcessUtility_hook = refstats_ProcessUtility;

	if (!xact_callback_registered)
	{
		RegisterXactCallback(refstats_xact_callback, NULL);
		RegisterSubXactCallback(refstats_subxact_callback, NULL);
		xact_callback_registered = true;
	}
}
