# lang_python: Current Limitations

The current limitations of the plugin and their causes.  Each item
notes the roadmap phase that addresses it where applicable (see
[ROADMAP.md](ROADMAP.md)).  General items cover the inline functions
(`py_eval` / `py_exec`); named functions and in-process DB access have
their own sections below.

## Server version

- **Requires MariaDB `main` (13.3, alpha) at the pinned commit** (see
  [BUILD.md](BUILD.md)).  No released (GA) server is supported.
- **Bound to the exact server build.**  Function plugins carry
  `MariaDB_FUNCTION_INTERFACE_VERSION` (`MYSQL_VERSION_ID << 8`) and use
  internal server C++ classes, so the plugin is rebuilt for every server
  version.

## Concurrency & performance

- **Python execution is globally serialized by the GIL.**  The GIL is
  acquired per call (`PyGILState_Ensure`) around every `py_eval`/`py_exec`.
  SQL processing between calls runs in parallel, but the Python portion of
  all connections passes through one lock and does not scale across cores.
  Addressed by Phase 4 (free-threaded CPython; subinterpreters are the
  fallback, limited by numpy not supporting PEP 684).

- **Per-row calls from several connections slow each other down.**  Every
  call takes and releases the GIL, and a contended handover costs more
  than the call itself: measured, the total throughput of a per-row
  `py_call` statement falls from 1.3 million rows per second with one
  connection to about 0.22 million with eight.  The batch forms (`py_agg`,
  `inhost.sql.query_array`) call Python once per group or chunk and are
  not affected to that degree.

- **Python per-thread state within a statement is unspecified.**  The
  Python thread state is kept from the first Python call of a statement
  to its end, so `threading.local` data and context variables set by one
  call can be visible to the following calls of the same statement.
  They never outlive the statement.  Do not rely on either behaviour.

- **A runaway Python call blocks the whole server's Python, not just its own
  connection.**  Because of the single GIL, an infinite loop or a
  long-running `py_exec` holds the GIL and stalls every other connection's
  Python calls.  There is no memory cap.  `KILL` and
  `max_statement_time` end a body only when it asks with
  `inhost.check_killed()`; a body that does not ask runs to its end.

- **`py_eval` compiles its expression on every call**, so per-row use
  pays the parse and compile cost for every row (about 23 µs per row
  measured, against about 0.55 µs for `py_exec` and `py_call`).  This is
  deliberate: `py_eval` is the one-off form.  `py_exec` compiles once per
  statement and reuses the code for the following rows; named functions
  compile once at create time.  For per-row work use `py_exec` or a
  named function.

- **The `py_exec` compile cache is per statement.**  Every new statement
  compiles its block once again; there is no cache shared between
  statements or connections.

- **One shared interpreter across all connections.**  Module-level state
  (anything in `sys.modules` / module globals) is process-wide and visible to
  all threads, so shared state can race; user code must add its own
  `threading.Lock`.  Each call gets a fresh namespace dict (no per-call
  leakage), but there is no connection-scoped state.

## Functionality

- **Scalar-only, single value per row.**  `py_eval`/`py_exec` are scalar
  functions: one scalar result per row.  No table-valued functions, no result
  sets, no multi-column returns.  Aggregation is available only through
  `py_agg` (see Aggregates below).
  True table-valued results need Phase 6 (only the JSON + `JSON_TABLE`
  convention before then).

- **SQL from Python runs outside the calling statement.**  `inhost.sql`
  (Phase 1.6) reads and writes through a separate internal connection; see
  In-process DB access below.  SQL atomic with the outer statement is
  addressed by Phase 6.

- **No SQL DDL for named functions.**  Named functions are created with
  `py_create_function` (Phase 1.5) and called through `py_call('name', ...)`.
  `SELECT name(...)` and `CREATE FUNCTION ... LANGUAGE PYTHON` are
  provided by the routine language (Phase 5), see
  [Routines in the language PYTHON](#routines-in-the-language-python).

- **Limited, fixed return types**: INT, DOUBLE, VARCHAR, BLOB, DECIMAL, BOOL.
  The return type must be a compile-time string constant (`args[1]` must
  be constant) and cannot be computed at runtime.  Inline `py_eval`/`py_exec`
  arguments are positional only (`args[0]`, `args[1]`, ...); named parameters
  exist for named functions (`param_names`, Phase 1.5).

- **Coarse error reporting.**  Python exceptions surface as a generic
  `ER_UNKNOWN_ERROR` carrying the exception text; there is no fine-grained
  SQLSTATE mapping.  Behavior is governed by the strict/lax toggle
  (`lang_python_strict_errors`).

## Code delivery

- **Escaping is not fully solvable while the body is a quoted SQL string
  literal** (quotes/backslashes collide with SQL syntax).  Mitigations:
  parameter binding, quote choice, `NO_BACKSLASH_ESCAPES`, base64 (see
  the Escaping section in [USAGE.md](USAGE.md)).  The structural fix is
  the dollar-quoted string of the server branch (`$$text$$`), which is
  taken as it is.  Indentation is solved via auto-dedent.

## Named functions (Phase 1.5)

- **Catalog changes are not replicated.**  `py_create_function` /
  `py_create_aggregate` / `py_drop_function` run inside a `SELECT`
  (never binlogged), and the internal connection writing
  `mysql.lang_python_func` runs with `sql_log_bin=0`.  On a replicated
  topology, run the management calls on every server (or replicate the
  catalog table out of band).

- **No dedicated privilege model.**  Anyone who can execute the functions
  can create/replace/drop named functions and aggregates; the catalog
  table itself is written by an internal grants-free connection, so
  `INSERT`/`DELETE` grants on `mysql.lang_python_func` are not consulted.

- **`py_call`'s function name must be a string constant.**  It is resolved
  at prepare time because the catalog entry determines the statement's
  return type.  A statement keeps the entry it resolved: a concurrent
  `py_replace_function` affects the next statement, not one in flight,
  which makes drop/replace safe under load.

## The inhost module

- **`inhost.check_killed()` is cooperative.**  The body decides where
  it can be interrupted.  Python code that does not call it, and C
  extension code (a numpy operation, a model forward pass), run to
  their end after a `KILL`.

- **`inhost.warn()` can fail the statement.**  In `INSERT` and `UPDATE`
  under a strict `sql_mode` the server turns every warning into an
  error.  All messages carry the error number 1105.

- **No session on threads that Python starts.**  `check_killed()`,
  `warn()` and `inhost.session` raise `RuntimeError` there.

- **`inhost.session` has three attributes** (`connection_id`,
  `tx_isolation`, `tx_read_only`).  The plugin interface of the server
  has no function to read other system or status variables.

- **Not included:** a progress report (`thd_progress_init()` may be
  called once per statement and shares its state with the progress of
  `ALTER TABLE` and `LOAD DATA`) and a write to the server error log
  (a file shared by all sessions).

## In-process DB access (Phase 1.6)

- **Every `inhost.sql` call (`query`, `execute`, `query_array`) is its
  own session and transaction.**  No visibility into the outer
  statement's uncommitted changes, independent autocommit writes, no
  session state between calls (temp tables, user variables,
  BEGIN/COMMIT), no access to the caller's user variables, no current
  database (qualify table names).  Atomic-with-the-caller SQL is Phase 6;
  the cost of a new internal THD per call is a Phase 3 (reuse) item.

- **One statement per call.**  Multi-statement text
  (`SELECT 1; SELECT 2`) is a syntax error.  Of several result sets
  (`CALL`), `query()` and `query_array()` raise an error,
  `query_sets()` returns all, and `execute()` counts the first and
  discards the rest.  The error is raised when the second result set
  starts: the procedure stops there, and changes it made before that
  point can already be committed.

- **`query_sets()` holds every result set in memory** until the
  statement ends; there is no streaming across sets.

- **`columns` is lost on a slice or copy** of a `query()` result
  (`rows[:10]`, `list(rows)` are plain lists).  Rows are plain tuples;
  there is no access to a cell by column name.

- **Internal SQL runs grants-free**, like the catalog writes: there is
  no per-user credential model for the internal connection.  The
  `lang_python_db_access` global is the only control (ON by default).

- **Deadlock/timeout risk against the outer statement's locks.**  An
  internal query touching a table the calling statement has locked
  exclusively waits until lock timeout.

- **`inhost.sql` depends on server internals beyond the plugin SQL
  service** (a private THD and a `Protocol` subclass; see
  `docs/BULK_DATA.md` §2).  The internal statement is invisible to
  `KILL`; a kill of the calling statement is forwarded only when a row
  is produced, so a long scan that returns no rows, or a long write, is
  not interrupted.

- **The built-in `inhost` module shadows any pip-installed package named
  `inhost`** in the bundled interpreter (built-in modules win over
  site-packages).  The real PyPI `mariadb` connector is unaffected and
  can be pip-installed normally.

## Aggregates (Phase 2)

- **`py_agg` with a function buffers a whole group in memory** before
  calling Python, bounded by `lang_python_agg_max_mem`.  Larger groups
  need a Python aggregate (`py_create_aggregate`), which receives the
  group in chunks.
- **A Python aggregate must be written to be independent of chunk
  boundaries, and its `finalize` must be repeatable.**  The plugin cannot
  check either; a class that violates them returns results that vary
  with `lang_python_agg_chunk_rows` or with the window frame type.
- **Memory held by a Python aggregate's own state is not limited**;
  `lang_python_agg_max_mem` covers the argument buffers only.
- **No incremental window frames** (`inverse`): see the frame item below.
- **No parallel aggregation** (`merge`).
- **A NULL in an integer or VECTOR argument is an error**; there is no
  per-function option to map it.
- **Window frames are recomputed in full** for every output row
  (`supports_removal()` is false): quadratic cost on large frames.
- **Row order inside a group is undefined**, also under `DISTINCT`.
- **The Python call of a group is interrupted by `KILL` only when it
  asks** (`inhost.check_killed()`); the row scan before it is always
  interruptible.
- **DECIMAL results are declared as `DECIMAL(64,38)`** in
  `CREATE TABLE ... SELECT`, since the function declares no precision.

## Routines in the language PYTHON

Stored functions and procedures created with
`CREATE FUNCTION ... LANGUAGE PYTHON` and
`CREATE PROCEDURE ... LANGUAGE PYTHON`.

- **Default values of parameters are not applied.**  A routine declared
  with `DEFAULT` (for example `b INT DEFAULT 10`) is accepted, and a call
  that leaves the argument out passes NULL: the body receives `None`.
  The server evaluates the default of a routine in SQL as part of its
  body, which a routine in an external language does not have.  Pass
  every argument, or test for `None` in the body.

- **Requires a server with the language plugin type**
  (`MariaDB_LANGUAGE_PLUGIN`), which MariaDB 13.3 does not have.

- **`KILL` and `max_statement_time` stop a running body only when it
  asks** (`inhost.check_killed()`).  Otherwise the statement ends when
  the body returns.

- **The Python thread state is created and destroyed for every call.**
  The per-row cost is higher than that of `py_call`, which keeps the
  thread state for the statement.

- **No aggregate functions.**  `CREATE AGGREGATE FUNCTION ... LANGUAGE
  PYTHON` is refused; `py_agg` is the aggregate form.

- **No SQL from the body on the calling session.**  The `inhost` module
  can be imported in a body, and `inhost.sql` works there as in the
  functions of the plugin.  It is not the SQL interface of routines and
  has these problems when used from one (see also
  [In-process DB access](#in-process-db-access-phase-16)):
  - **No privilege checks.**  The internal session runs grants-free: a
    body reads and writes any table, whatever the privileges of the
    definer or of the caller.  `SQL SECURITY` has no effect on it.  A
    user with `CREATE ROUTINE` reaches all data of the server through
    it.
  - **The declared data access is not enforced.**  A routine declared
    `NO SQL` or `READS SQL DATA` can write through `inhost.sql`.
  - **Writes are not written to the binary log.**  The routine is
    replicated, the changes its body makes through `inhost.sql` are
    not: a replica diverges.
  - **Not part of the transaction of the caller.**  Each call is its own
    session and transaction: it does not see uncommitted changes of the
    calling statement, and its writes stay when the caller rolls back.
  - **Lock waits against the caller.**  A statement on a table that the
    calling statement has locked waits until the lock wait timeout.
  - **Not interruptible.**  `KILL` and `max_statement_time` do not reach
    the internal statement.
  - **One internal session per call**, created and destroyed each time.
  `SET GLOBAL lang_python_db_access = OFF` disables `inhost.sql` for the
  whole server.

- **Temporal arguments are `str`**, not objects of `datetime`.

- **Containers are not results.**  A `dict`, `list`, `tuple` or `set`
  is an error; a JSON result is returned as text (`json.dumps`).

- **A parameter declared `JSON` arrives as `str`**, not parsed.

- **ROW parameters and ROW return values are refused at `CREATE`.**

- **No lax error mode.**  A Python exception always ends the statement;
  `lang_python_strict_errors` is not read.

- **A body that stops compiling** (for example after a change of the
  interpreter version) is reported at the call as "Failed to load
  routine"; the Python error is in `SHOW WARNINGS`.

- **State in the namespace of a routine is per session.**  It is lost
  when the session ends and is not shared with other sessions.

## Safety & operations

- **No sandboxing: arbitrary code execution as the server user.**  Any
  caller of `py_eval`/`py_exec` runs arbitrary Python in the `mariadbd`
  process with its privileges (filesystem, network, etc.).  There is no
  per-function privilege model or capability restriction beyond controlling
  who can call the functions at all.  In untrusted environments this is
  the main operational constraint.

- **In-process embedding means the crash blast radius is the whole server.**
  A segfault in Python or a buggy C extension takes down `mariadbd`, not just
  the connection.

- **The incompatibility of numpy with subinterpreters** limits the
  subinterpreter fallback of Phase 4 (the primary route is free-threaded
  CPython).

- **Package management is interpreter-global.**  `pip install` goes into the
  one bundled interpreter; the numpy version drifts on clean rebuilds, and
  some package changes require a server restart to take effect.
