# pg_refstats

A small PostgreSQL extension that creates extended statistics on the
reference column pairs of 1C:Enterprise databases, both in permanent and in
temporary tables, at the moment the table (or the missing column) is created.

It follows the idea of [pg_index_stats](https://github.com/danolivo/pg_index_stats):
take the knowledge that is already present in the schema and turn it into
extended statistics automatically. pg_index_stats reads it from index
definitions; pg_refstats reads it from column names.

## The problem

A 1C:Enterprise database stores a reference to an object in two `bytea`
columns that share a name prefix:

| column | content |
|---|---|
| `<prefix>TRef` | 4 bytes: the type of the referenced object (the number of its table) |
| `<prefix>RRef` | 16 bytes: the identifier of the object |

The platform uses this layout everywhere:

| where | example |
|---|---|
| recorder of a register record | `_RecorderTRef`, `_RecorderRRef` |
| attribute of a composite type | `_Fld123_RTRef`, `_Fld123_RRRef` (plus `_Fld123_TYPE`) |
| field of a query result stored in a temporary table | `_Q_000_F_001TRef`, `_Q_000_F_001RRef` or `_Q_000_F_001_RTRef`, `_Q_000_F_001_RRRef` |
| value list passed to a query | `_INVALUELISTTRef`, `_INVALUELISTRRef` |

The identifier determines the type: every object lives in exactly one table.
PostgreSQL does not know that. For

```sql
WHERE _RecorderTRef = '\x000004d2' AND _RecorderRRef = '\x...'
```

it multiplies the selectivity of the type condition by the selectivity of the
identifier condition and underestimates the row count by a factor of
1 / (share of rows of that type). For a type that holds 2 % of a register the
estimate is 50 times too low, and the planner picks nested loops and index
probes for data that is much larger than it expects.

Extended statistics on the pair help in three ways, one per kind:

```
ndistinct:    {"2, 3": <number of distinct RRef>}  -- groups: GROUP BY, DISTINCT, Memoize
mcv:          the most frequent (TRef, RRef) pairs -- join estimation (pg_refjoinsel, branch master)
dependencies: {"3 => 2": 1.000000}                 -- RRef determines TRef: restriction clauses
```

The default kinds are `ndistinct, mcv`. See `pg_refstats.kinds` below for what
each choice costs.

## What it does

The module watches for new tables and new columns (`object_access_hook`) and,
after the command that created them has finished (`ProcessUtility_hook`),
looks for pairs of `bytea` columns named `<p>TRef` and `<p>RRef`. Names are
compared case-insensitively, so one rule covers all the spellings above,
including the composite `_RTRef`/`_RRRef` form. For each pair that has no
statistics object yet it runs

```sql
CREATE STATISTICS <schema>.<table>_<prefix>_refstat (ndistinct, mcv)  -- pg_refstats.kinds
    ON <p>tref, <p>rref FROM <schema>.<table>;
```

Everything that creates a table is covered: `CREATE TABLE`, `CREATE TABLE AS`,
`SELECT INTO`, partitions, and `ALTER TABLE ADD COLUMN` that completes a pair.
The statistics are built by the next `ANALYZE` (autovacuum for permanent
tables; 1C sends `ANALYZE` for its temporary tables itself).

### Permanent and temporary tables are handled differently

| | permanent tables | temporary tables |
|---|---|---|
| where the object goes | the table's schema | the session's temporary schema, so different sessions never collide even when the names are the same |
| comment `pg_refstats - reference pair statistics` | yes (this is how `pg_refstats_objects` and `pg_refstats_remove()` find them) | no |
| dependency on the extension | yes, if the extension is created: `DROP EXTENSION` removes the objects | no: they go with the table, and an extension-wide drop must not reach into other sessions' temporary schemas |
| switch | `pg_refstats.permanent_tables` | `pg_refstats.temp_tables` |

Temporary tables get the minimum: one catalog row for the statistics object
and its dependency on the table. 1C creates a temporary table once per session
and reuses it (emptying it between uses), so the object is created rarely and
survives the reuse.

Tantor SE builds have an in-memory catalog for temporary tables
(`enable_temp_memory_catalog`). While it is on, the module leaves temporary
tables alone instead of adding regular catalog rows on top of it.

### Care taken

- **It never breaks the user's command.** In automatic mode the work runs in a
  subtransaction; any error becomes a `WARNING`, and the table is created
  anyway. The manual functions report errors normally.
- **No duplicates.** A pair that already has a statistics object on exactly
  these two columns (created by hand, by a script, restored from a dump) is
  skipped. A name that is taken gets a numeric suffix (`..._refstat1`).
- **Restores are clean.** pg_dump dumps the objects with the tables. On
  restore with the module loaded, `CREATE TABLE` creates an object first, and
  then the dump's `CREATE STATISTICS` arrives with the same name. If that name
  belongs to an object the module created on the same two columns, the module
  drops its own object and lets the explicit definition win, so the restore
  runs without errors and ends exactly as dumped. User objects are never
  touched.
- **Runs as the table owner**, in a security-restricted operation with local
  GUC changes, like index builds do. Only the table owner may call
  `pg_refstats_build()` on it, and only the owner's explicit
  `CREATE STATISTICS` replaces an automatic object.
- **Concurrent manual builds are serialized.** The check for existing objects
  happens under the `ShareUpdateExclusiveLock` that `CREATE STATISTICS` takes
  anyway, so two sessions building on one table never race (see the isolation
  test).
- **Rolled-back tables are forgotten.** Relations created inside a
  subtransaction that is rolled back are dropped from the list of pending
  work, so their OIDs can't be picked up later.
- Skipped during `pg_upgrade` (binary upgrade mode), inside
  `CREATE EXTENSION` scripts, for system catalogs and TOAST tables.

## What it does not do

Extended statistics are applied to restriction clauses (`column = constant`)
and to grouping estimates. **They are not applied to join clauses.** A join on
the pair,

```sql
... JOIN reg r ON r._RecorderTRef = d._Q_000_F_001TRef
              AND r._RecorderRRef = d._Q_000_F_001RRef
```

is still estimated as the product of two independent selectivities. Fixing
that needs a change in join selectivity estimation, not statistics.

## Installation

```
git clone https://github.com/danolivo/pg_refstats
cd pg_refstats
make USE_PGXS=1 PG_CONFIG=/path/to/pg_config
make USE_PGXS=1 PG_CONFIG=/path/to/pg_config install
```

Supported: PostgreSQL 16, 17, 18 (CI runs all three).

Load the library for every session and create the extension in each database
where you want the helper functions and the extension-owned cleanup:

```
shared_preload_libraries = 'pg_refstats'      # or session_preload_libraries
```

```sql
CREATE EXTENSION pg_refstats;
```

The hooks work without `CREATE EXTENSION`; the extension adds the functions
and makes `DROP EXTENSION` remove the objects on permanent tables.

## Usage

New tables are handled automatically. For a database that existed before the
module was loaded:

```sql
SELECT pg_refstats_build_all();   -- all user tables; returns the number created
ANALYZE;                          -- or wait for autovacuum
```

Example:

```sql
CREATE TABLE _accumrg100 (_period timestamp, _recordertref bytea,
                          _recorderrref bytea, _lineno numeric(9,0),
                          _fld102_rtref bytea, _fld102_rrref bytea);

SELECT * FROM pg_refstats_pairs('_accumrg100');
     tref      |     rref
---------------+---------------
 _recordertref | _recorderrref
 _fld102_rtref | _fld102_rrref

SELECT statname, columns, kinds FROM pg_refstats_objects;
           statname           |            columns            | kinds
------------------------------+-------------------------------+-------
 _accumrg100_fld102_refstat   | {_fld102_rtref,_fld102_rrref} | {d,m}
 _accumrg100_recorder_refstat | {_recordertref,_recorderrref} | {d,m}
```

With 2 000 documents of 20 types, 10 records each, after `ANALYZE`:

```sql
EXPLAIN SELECT * FROM _accumrg100
WHERE _recordertref = '\x00000008' AND _recorderrref = '\x...';
-- rows=10 with kinds = 'dependencies, ndistinct'
-- rows=1 without statistics, and also with any kinds that include mcv:
--   this pair is not in the MCV list, see below
```

## Interface

| setting | default | meaning |
|---|---|---|
| `pg_refstats.enable` | `on` | master switch for automatic creation (set it `off` with `PGOPTIONS` if you want a restore not to create anything) |
| `pg_refstats.permanent_tables` | `on` | handle permanent (and unlogged) tables |
| `pg_refstats.temp_tables` | `on` | handle temporary tables; no effect while Tantor's `enable_temp_memory_catalog` is on |
| `pg_refstats.kinds` | `ndistinct, mcv` | statistics kinds: any combination of `ndistinct`, `mcv`, `dependencies` |

Which kinds to choose depends on what the statistics are for.

- **`ndistinct, mcv` (the default)** feeds a join estimator that looks up the
  most frequent pairs of the referencing table in the referenced one: the
  `master` branch of [pg_refjoinsel](https://github.com/danolivo/pg_refjoinsel)
  needs the MCV list and the number of distinct pairs. Without such an
  estimator, the MCV part costs more than it brings.
- **`dependencies, ndistinct`** is the behaviour of earlier versions. It gives
  the best estimates for restriction clauses on one reference.

An MCV list on a reference pair has its price. It was tried on the recorder
pair of a 1C:ERP base, with `default_statistics_target = 2500`:

- **Restriction estimates of rare references drop to one row.** A pair that
  is not in the list is estimated from what the list leaves over, and with
  far more references than MCV slots that comes out at the bottom.
  `dependencies` in the same object do not help: the MCV list takes the
  clauses first. In the example above, a lookup by one document is estimated
  at 1 row with `mcv` in the kinds and at 10 without it.
- **The frequencies are wrong.** ANALYZE samples whole blocks, and the rows of
  one document sit next to each other, so a document that makes it into the
  sample brings many of its rows along. One document got an MCV frequency nine
  times its real share, and the row estimate for a lookup by that reference was
  ten times too high.
- **Planning gets slow.** Every selectivity estimate on the pair walks the whole
  list (up to 5000 items), and a register with many indexes estimates the same
  clauses once per index path. Planning a simple lookup by recorder went from
  about 0.1 ms to 1–6 ms, and planning time over a whole load test grew about
  fourfold.

`dependencies` and `ndistinct` alone cost about 0.02 ms of planning on the same
queries. A shorter list makes the planning cost smaller and does not touch the
per-column statistics: `ALTER STATISTICS ... SET STATISTICS 200`, then
`ANALYZE`. pg_refjoinsel looks at no more than 128 items of the list with its
default settings.

The kinds apply only to objects created from now on. To switch existing
objects, drop them (`pg_refstats_remove()`) and build them again
(`pg_refstats_build_all()`), then `ANALYZE`.

| function / view | |
|---|---|
| `pg_refstats_pairs(regclass)` | reference pairs the module recognizes in a table |
| `pg_refstats_build(regclass)` | create statistics on all pairs of a table, regardless of the settings; returns the number created |
| `pg_refstats_build_all()` | the same for all user tables (and the session's temporary ones) |
| `pg_refstats_objects` | statistics objects the module created on permanent tables |
| `pg_refstats_remove()` | drop them; returns the number dropped |

## Costs

- One `CREATE STATISTICS` per pair when a table is created, plus a
  subtransaction around it in automatic mode. In 1C, permanent tables are
  created only by restructuring, temporary ones once per session.
- Measured on an assert-enabled debug build: creating and dropping a temporary
  table with two pairs, 1 000 times, took 4.5 s with the module and 2.5 s
  without it, so about 1 ms per pair. Tables without pairs cost nothing
  measurable: they are dismissed before any subtransaction is started.
- Each `ANALYZE` of such a table also computes the pair statistics: a pass
  over the same sample, cheap for two columns. 1C analyzes its temporary
  tables often, and each of those `ANALYZE` runs also updates one row in
  `pg_statistic_ext_data`.

## Tests

```
make USE_PGXS=1 installcheck
```

runs the regression tests (`sql/`) and the isolation test (`specs/`).

## License

MIT, see `LICENSE`.
