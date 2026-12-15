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
 * A composite-type attribute (one that can hold a reference or a value of
 * another type) has a third column, the type discriminator <p>_TYPE, next to
 * <p>_RTRef/<p>_RRRef.  It is determined by the pair as well (the all-zero
 * pair of a non-reference value groups the other types), and queries compare
 * it together with the pair, so it goes into the same statistics object.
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
static char *refstats_kinds = "ndistinct, mcv";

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

/*
 * A pair of reference columns found in a table.  For a composite-type
 * attribute (prefix "<p>_r") also its type column <p>_type, if the table has
 * one: the statistics object then covers all three columns.
 */
typedef struct RefPair
{
	AttrNumber	tref;			/* <prefix>tref */
	AttrNumber	rref;			/* <prefix>rref */
	AttrNumber	type;			/* <p>_type, or InvalidAttrNumber */
	char	   *prefix;			/* common prefix, lower case */
} RefPair;

/*
 * Check the list of statistics kinds.  Accepts a comma-separated list of
 * "ndistinct", "mcv" and "dependencies", in any combination.
 *
 * The default is "ndistinct, mcv": the MCV list of the pair is what a join
 * estimator that probes the referenced table needs (pg_refjoinsel, branch
 * master).  It has a price, see the README: ANALYZE samples whole blocks, so
 * the documents that make it into the list get their frequency inflated, and
 * every selectivity estimate on the pair walks the whole list.  "dependencies,
 * ndistinct" gives the behaviour of earlier versions.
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

		if (strcmp(kind, "dependencies") != 0 &&
			strcmp(kind, "ndistinct") != 0 &&
			strcmp(kind, "mcv") != 0)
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
 * Find a live bytea column by name, case-insensitively.
 */
static AttrNumber
find_bytea_column(TupleDesc tupdesc, const char *name)
{
	for (int i = 0; i < tupdesc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(tupdesc, i);

		if (!att->attisdropped && att->atttypid == BYTEAOID &&
			pg_strcasecmp(NameStr(att->attname), name) == 0)
			return att->attnum;
	}
	return InvalidAttrNumber;
}

/*
 * Find reference pairs in a relation: bytea columns <p>tref and <p>rref.
 *
 * One rule covers all the 1C spellings, because names are compared in lower
 * case: _recordertref/_recorderrref, _fld1_rtref/_fld1_rrref,
 * _q_000_f_001tref/_q_000_f_001rref, _invaluelisttref/_invaluelistrref.
 *
 * A pair of a composite-type attribute, <x>_rtref/<x>_rrref (the common
 * prefix ends in "_r"), also picks up the bytea column <x>_type if there is
 * one: _fld1_type, _q_000_f_001_type.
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
		size_t		plen;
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
		rattnum = find_bytea_column(tupdesc, rname);
		pfree(rname);

		if (AttributeNumberIsValid(rattnum))
		{
			RefPair    *pair = palloc(sizeof(RefPair));

			pair->tref = att->attnum;
			pair->rref = rattnum;
			pair->type = InvalidAttrNumber;
			pair->prefix = prefix;

			plen = strlen(prefix);
			if (plen >= 2 && strcmp(prefix + plen - 2, "_r") == 0)
			{
				/* "_fld1_r" -> "_fld1_type" */
				char	   *tname = psprintf("%.*stype", (int) (plen - 1), prefix);

				pair->type = find_bytea_column(tupdesc, tname);
				pfree(tname);
			}
			pairs = lappend(pairs, pair);
		}
		else
			pfree(prefix);
	}

	return pairs;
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
 * Are two lists of column numbers the same set?  Checked both ways, so a
 * duplicate in one of them can't make the sets look equal.
 */
static bool
same_columns(const AttrNumber *a, int na, const AttrNumber *b, int nb)
{
	if (na != nb)
		return false;
	for (int pass = 0; pass < 2; pass++)
	{
		for (int i = 0; i < na; i++)
		{
			bool		found = false;

			for (int j = 0; j < nb; j++)
			{
				if (a[i] == b[j])
				{
					found = true;
					break;
				}
			}
			if (!found)
				return false;
		}
		/* swap and check the other way */
		{
			const AttrNumber *t = a;

			a = b;
			b = t;
		}
	}
	return true;
}

/*
 * Are the keys of a statistics object exactly these columns, in any order?
 */
static bool
keys_match(const int2vector *keys, const AttrNumber *cols, int ncols)
{
	return same_columns(keys->values, keys->dim1, cols, ncols);
}

/*
 * The columns a statistics object on this pair covers: tref, rref and, if the
 * pair has one, the type column.  The reference columns go first, so
 * cols[0..1] is the pair alone.  Returns the number of columns.
 */
static int
pair_columns(const RefPair *pair, AttrNumber *cols)
{
	int			ncols = 0;

	cols[ncols++] = pair->tref;
	cols[ncols++] = pair->rref;
	if (AttributeNumberIsValid(pair->type))
		cols[ncols++] = pair->type;
	return ncols;
}

static void
free_ref_pairs(List *pairs)
{
	ListCell   *lc;

	foreach(lc, pairs)
		pfree(((RefPair *) lfirst(lc))->prefix);
	list_free_deep(pairs);
}

/*
 * Does the relation already have a statistics object (any kinds, no
 * expressions) on exactly the columns of this pair: tref and rref, plus the
 * type column if the pair has one?  Then we don't add another one: it might
 * have been created by hand, by a script, or restored from a dump.
 *
 * For a pair with a type column, an object on the two reference columns alone
 * counts too: the module creates one while the pair has no type column yet
 * and keeps it when the type column is added later, and it may also have
 * been created by hand.  The module never drops statistics to change their
 * column set; see the README.
 */
static bool
pair_has_statistics(Relation rel, RefPair *pair)
{
	List	   *stats = RelationGetStatExtList(rel);
	ListCell   *lc;
	AttrNumber	cols[3];
	int			ncols = pair_columns(pair, cols);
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
		if (isnull &&
			(keys_match(&form->stxkeys, cols, ncols) ||
			 (ncols == 3 && keys_match(&form->stxkeys, cols, 2))))
			found = true;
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
	char	   *nspname;
	char	   *relname;
	char	   *trefname;
	char	   *rrefname;
	char	   *typecolname = NULL;
	char	   *statname;
	StringInfoData cols;
	StringInfoData sql;
	int			ret;
	Oid			statoid;

	/* Decide first: build_all() calls this for thousands of tables */
	if (pair_has_statistics(rel, pair))
		return false;

	/*
	 * Copy the names now: the CommandCounterIncrement() below rebuilds the
	 * relcache entry, and nothing guarantees that rd_att or rd_rel survive
	 * it at the same address.
	 */
	nspname = get_namespace_name(nspid);
	relname = pstrdup(RelationGetRelationName(rel));
	trefname = pstrdup(NameStr(TupleDescAttr(tupdesc, pair->tref - 1)->attname));
	rrefname = pstrdup(NameStr(TupleDescAttr(tupdesc, pair->rref - 1)->attname));
	if (AttributeNumberIsValid(pair->type))
		typecolname = pstrdup(NameStr(TupleDescAttr(tupdesc, pair->type - 1)->attname));

	statname = choose_stat_name(relname, pair->prefix, nspid);

	initStringInfo(&cols);
	if (typecolname != NULL)
		appendStringInfo(&cols, "%s, ", quote_identifier(typecolname));
	appendStringInfo(&cols, "%s, %s",
					 quote_identifier(trefname), quote_identifier(rrefname));

	initStringInfo(&sql);
	appendStringInfo(&sql, "CREATE STATISTICS %s (%s) ON %s FROM %s",
					 quote_qualified_identifier(nspname, statname),
					 refstats_kinds,
					 cols.data,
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

	elog(DEBUG1, "%s: created statistics %s.%s on %s.%s (%s)",
		 MODULE_NAME, nspname, statname, nspname, relname, cols.data);

	pfree(cols.data);
	pfree(sql.data);
	pfree(statname);
	if (typecolname)
		pfree(typecolname);
	pfree(rrefname);
	pfree(trefname);
	pfree(relname);
	pfree(nspname);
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
	 * invalidations).  It never waits for a table this transaction has just
	 * created or altered, which it already holds in AccessExclusiveLock.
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
	free_ref_pairs(pairs);

	/*
	 * Keep the ShareUpdateExclusiveLock only where catalog changes were made
	 * (CREATE STATISTICS keeps its own anyway).  Otherwise nothing was
	 * changed under it and nothing later relies on it: release it right
	 * away.  pg_refstats_build_all() runs over every table of the database in
	 * one transaction, and this lock never takes the fast path: keeping it
	 * for every table with a pair would exhaust the shared lock table on a
	 * large database.  The AccessShareLock is not needed after this point in
	 * either case.  Only our own acquisitions are released: a lock the
	 * transaction held before (say, on a table it has just created) stays.
	 */
	if (created == 0)
		UnlockRelationOid(relid, ShareUpdateExclusiveLock);
	relation_close(rel, AccessShareLock);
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
	free_ref_pairs(pairs);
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
	/*
	 * The list is normally emptied after each utility command.  Relations
	 * created outside of one leave entries behind: never let them reach the
	 * next transaction.
	 */
	switch (event)
	{
		case XACT_EVENT_COMMIT:
		case XACT_EVENT_PARALLEL_COMMIT:
		case XACT_EVENT_PREPARE:
		case XACT_EVENT_ABORT:
		case XACT_EVENT_PARALLEL_ABORT:
			/* The list lives in TopMemoryContext: free it explicitly */
			list_free_deep(candidates);
			candidates = NIL;
			break;
		default:
			break;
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

	if (classId != RelationRelationId)
		return;

	/*
	 * A dropped column takes the statistics objects on it along: dropping
	 * the type column of a composite pair removes the pair's object.  Queue
	 * the table, so that the pass after the command builds it again on the
	 * pair alone.  Dropping a reference column breaks the pair, and the pass
	 * finds nothing to do.  DROP TABLE deletes the table as a whole (subId
	 * 0) and is not queued.
	 */
	if (access != OAT_POST_CREATE && !(access == OAT_DROP && subId > 0))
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
 * The namespace a CREATE STATISTICS with these names will create its object
 * in, resolved the way core does it, but without side effects and without
 * errors: no temporary namespace is created, a missing schema is not
 * reported.  Returns InvalidOid if there is none (core will report it, or
 * create a new temporary namespace, where none of our objects can be).
 */
static Oid
statistics_creation_namespace(List *defnames, char **objname)
{
	char	   *schemaname;
	Oid			tempnsp;
	Oid			temptoastnsp;
	List	   *path;
	Oid			result = InvalidOid;

	DeconstructQualifiedName(defnames, &schemaname, objname);
	GetTempNamespaceState(&tempnsp, &temptoastnsp);

	if (schemaname != NULL)
	{
		if (strcmp(schemaname, "pg_temp") == 0)
			return tempnsp;
		return get_namespace_oid(schemaname, true);
	}

	/*
	 * Without a temporary namespace, a search path that lists pg_temp before
	 * any existing schema makes core create one and put the object there.
	 * Telling that case apart takes the search path logic of namespace.c:
	 * just don't yield when the session has no temporary namespace and the
	 * path mentions pg_temp at all.
	 */
	if (!OidIsValid(tempnsp))
	{
		char	   *raw = pstrdup(namespace_search_path);
		List	   *elems;
		ListCell   *lc;
		bool		mentions_temp = false;

		if (!SplitIdentifierString(raw, ',', &elems))
			mentions_temp = true;	/* can't tell: be safe */
		else
		{
			foreach(lc, elems)
			{
				if (strcmp((char *) lfirst(lc), "pg_temp") == 0)
					mentions_temp = true;
			}
		}
		list_free(elems);
		pfree(raw);
		if (mentions_temp)
			return InvalidOid;
	}

	/* The creation namespace is the first one of the explicit path */
	path = fetch_search_path(false);
	if (path != NIL)
		result = linitial_oid(path);
	list_free(path);
	return result;
}

/*
 * CREATE STATISTICS with the name of an object we created ourselves, on the
 * same table and the same columns.  This is what a restore from pg_dump does:
 * CREATE TABLE fires the module, then the dump recreates the original object
 * under the same name.  Let the explicit definition win: drop ours, so the
 * command succeeds and the result is exactly what was dumped.
 *
 * "The same columns" means: both our object and the explicit definition are
 * on one reference pair of the table, each either on the two reference
 * columns alone or on them and the pair's type column.  A dump taken with an
 * earlier build has an object on the two reference columns of a composite
 * pair, while the module now creates one that covers the type column too.
 *
 * Only an object in the namespace the statement creates in is considered.
 * Locks are taken in the order DROP STATISTICS takes them: the statistics
 * object first, then its table.  Everything is checked again under them, so
 * a concurrent DROP or COMMENT can't remove the object between the checks
 * and the drop.  DROP TABLE and ALTER TABLE DROP COLUMN / ALTER COLUMN TYPE
 * lock the table first, so racing one of them on the same table can still
 * deadlock; this path runs only for a CREATE STATISTICS naming our object,
 * i.e. during a restore.
 *
 * The table is looked up here separately from core's own lookup that
 * follows.  With an unqualified table name and a concurrent change of the
 * search path's contents the two could differ; then the object's table no
 * longer matches and nothing is dropped.  Restores qualify all names.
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
	AttrNumber	cols[3];
	int			ncols = 0;
	AttrNumber	keys[3];
	int			nkeys;
	Relation	rel;
	List	   *pairs;
	Oid			nspid;
	char	   *statname;

	/* IF NOT EXISTS keeps the existing object: nothing to yield */
	if (stmt->defnames == NIL || stmt->if_not_exists ||
		list_length(stmt->relations) != 1 ||
		list_length(stmt->exprs) < 2 || list_length(stmt->exprs) > 3)
		return;

	rv = (RangeVar *) linitial(stmt->relations);
	if (!IsA(rv, RangeVar))
		return;

	/*
	 * The namespace and name CREATE STATISTICS is going to use.  A cheap
	 * check first, without any lock: most statements have nothing to do with
	 * our objects.
	 */
	nspid = statistics_creation_namespace(stmt->defnames, &statname);
	if (!OidIsValid(nspid))
		return;
	statoid = GetSysCacheOid2(STATEXTNAMENSP, Anum_pg_statistic_ext_oid,
							  CStringGetDatum(statname),
							  ObjectIdGetDatum(nspid));
	if (!OidIsValid(statoid) || !is_our_statistics(statoid))
		return;

	/*
	 * Lock the object as DROP STATISTICS does (it takes this lock before the
	 * table lock), then make sure it is still the same object of ours:
	 * acquiring the lock processes pending invalidations.
	 */
	LockDatabaseObject(StatisticExtRelationId, statoid, 0, AccessExclusiveLock);
	if (!SearchSysCacheExists1(STATEXTOID, ObjectIdGetDatum(statoid)) ||
		GetSysCacheOid2(STATEXTNAMENSP, Anum_pg_statistic_ext_oid,
						CStringGetDatum(statname),
						ObjectIdGetDatum(nspid)) != statoid ||
		!is_our_statistics(statoid))
	{
		UnlockDatabaseObject(StatisticExtRelationId, statoid, 0, AccessExclusiveLock);
		return;
	}

	/*
	 * Then the table, with the lock CREATE STATISTICS is going to take anyway;
	 * it is kept until the end of the transaction.
	 */
	relid = RangeVarGetRelid(rv, ShareUpdateExclusiveLock, true);
	if (!OidIsValid(relid))
	{
		UnlockDatabaseObject(StatisticExtRelationId, statoid, 0, AccessExclusiveLock);
		return;
	}

	/*
	 * Only the table owner may replace the object.  Anyone else's CREATE
	 * STATISTICS would fail on the privilege check anyway; don't drop
	 * anything on their behalf, even inside a transaction that is going to
	 * roll back.
	 */
	if (!object_ownercheck(RelationRelationId, relid, GetUserId()))
		goto release;

	foreach(lc, stmt->exprs)
	{
		StatsElem  *selem = lfirst_node(StatsElem, lc);
		AttrNumber	attnum;

		if (selem->name == NULL)
			goto release;
		attnum = get_attnum(relid, selem->name);
		if (!AttributeNumberIsValid(attnum))
			goto release;
		cols[ncols++] = attnum;
	}

	tup = SearchSysCache1(STATEXTOID, ObjectIdGetDatum(statoid));
	if (!HeapTupleIsValid(tup))
		goto release;
	form = (Form_pg_statistic_ext) GETSTRUCT(tup);
	(void) SysCacheGetAttr(STATEXTOID, tup, Anum_pg_statistic_ext_stxexprs, &isnull);
	nkeys = form->stxkeys.dim1;
	if (form->stxrelid != relid || !isnull || nkeys < 2 || nkeys > 3)
	{
		ReleaseSysCache(tup);
		goto release;
	}
	for (int i = 0; i < nkeys; i++)
		keys[i] = form->stxkeys.values[i];
	ReleaseSysCache(tup);

	/* Both column sets must belong to the same reference pair */
	rel = relation_open(relid, NoLock);
	pairs = find_ref_pairs(rel);
	foreach(lc, pairs)
	{
		AttrNumber	pcols[3];
		int			npcols = pair_columns((RefPair *) lfirst(lc), pcols);
		bool		ours_ok;
		bool		explicit_ok;

		ours_ok = same_columns(keys, nkeys, pcols, 2) ||
			(npcols == 3 && same_columns(keys, nkeys, pcols, 3));
		explicit_ok = same_columns(cols, ncols, pcols, 2) ||
			(npcols == 3 && same_columns(cols, ncols, pcols, 3));
		if (ours_ok && explicit_ok)
		{
			same = true;
			break;
		}
	}
	free_ref_pairs(pairs);
	relation_close(rel, NoLock);

	if (same)
	{
		ObjectAddress obj;

		ObjectAddressSet(obj, StatisticExtRelationId, statoid);
		performDeletion(&obj, DROP_RESTRICT, PERFORM_DELETION_INTERNAL);
		CommandCounterIncrement();
		elog(DEBUG1, "%s: replaced automatic statistics object by an explicit one",
			 MODULE_NAME);
		return;
	}

release:
	/* Nothing changed: the object lock is not needed any more */
	UnlockDatabaseObject(StatisticExtRelationId, statoid, 0, AccessExclusiveLock);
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
	char		relkind;

	/*
	 * An interim build of the SQL script declared pg_refstats_build(regclass,
	 * boolean) and pg_refstats_build_all(boolean) on top of this function.
	 * Refuse them instead of silently ignoring the flag.
	 */
	if (PG_NARGS() > 1)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("%s: the upgrade argument is not supported", MODULE_NAME),
				 errdetail("The database has the SQL interface of an interim build of the extension."),
				 errhint("Drop and create the extension again, then run pg_refstats_remove(), pg_refstats_build_all() and ANALYZE.")));

	relkind = get_rel_relkind(relid);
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
 * pg_refstats_pairs(rel regclass) returns setof (tref text, rref text, type text)
 *
 * Show reference pairs the module recognizes in a table, with the type column
 * of a composite pair (NULL if there is none).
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
		Datum		values[3];
		bool		nulls[3] = {false, false, true};

		values[0] = CStringGetTextDatum(NameStr(TupleDescAttr(tupdesc, pair->tref - 1)->attname));
		values[1] = CStringGetTextDatum(NameStr(TupleDescAttr(tupdesc, pair->rref - 1)->attname));
		values[2] = (Datum) 0;
		if (AttributeNumberIsValid(pair->type))
		{
			values[2] = CStringGetTextDatum(NameStr(TupleDescAttr(tupdesc, pair->type - 1)->attname));
			nulls[2] = false;
		}
		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}
	free_ref_pairs(pairs);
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
							   "Statistics kinds to build: any of ndistinct, mcv, dependencies.",
							   NULL,
							   &refstats_kinds,
							   "ndistinct, mcv",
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
