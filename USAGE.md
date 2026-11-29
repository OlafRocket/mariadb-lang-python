# lang_python: Embedded Python for MariaDB

A MariaDB plugin that runs Python inside the server.  Ships with a
bundled Python 3.14 interpreter and numpy.  Requires MariaDB 13.3 or later
(see [BUILD.md](BUILD.md)).

| SQL function | Purpose |
|---|---|
| `py_eval(expr, type, ...)` | Evaluate one Python expression |
| `py_exec(code, type, ...)` | Execute a Python code block |
| `py_create_function`, `py_replace_function`, `py_drop_function` | Manage named, persistent Python functions |
| `py_call(name, ...)` | Call a named function once per row |
| `py_agg(name, cols...)` | Aggregate: pass each group to a named function or aggregate as numpy arrays |
| `py_create_aggregate`, `py_replace_aggregate` | Manage named Python aggregates (a class with `step` / `finalize`) |

Stored functions and procedures in Python are created with
`CREATE FUNCTION ... LANGUAGE PYTHON` and
`CREATE PROCEDURE ... LANGUAGE PYTHON`: see
[Routines in the language PYTHON](#routines-in-the-language-python).

Inside Python, the built-in `inhost` module gives access to the hosting
server: `inhost.sql.query()`, `inhost.sql.query_sets()`,
`inhost.sql.execute()` and
`inhost.sql.query_array()`.

## Loading the plugin

```sql
INSTALL SONAME 'lang_python';
```

To load the plugin automatically on startup, add to the server
configuration file:

```ini
[mariadbd]
plugin_load_add = lang_python.so
plugin_maturity = experimental
```

Verify the plugin is loaded:

```sql
SELECT * FROM information_schema.PLUGINS WHERE PLUGIN_NAME = 'lang_python';
SHOW PLUGINS;
```

## System variables

| Variable | Type | Default | Scope | Description |
|---|---|---|---|---|
| `lang_python_vector_numpy` | BOOL | ON | GLOBAL | When ON, VECTOR columns are passed to Python as `numpy.ndarray(float32)`.  When OFF, they are passed as raw `bytes`. |
| `lang_python_strict_errors` | BOOL | ON | SESSION + GLOBAL | When ON, Python exceptions and result-type conversion failures abort the query with `ER_UNKNOWN_ERROR`.  When OFF, they emit a MariaDB warning and return SQL NULL.  See [Error handling](#error-handling). |
| `lang_python_db_access` | BOOL | ON | GLOBAL | When OFF, the built-in `inhost.sql` module raises `inhost.sql.Error` instead of running SQL.  See [In-process server access](#in-process-server-access-the-inhost-module). |
| `lang_python_agg_max_mem` | BIGINT UNSIGNED | 268435456 | SESSION, GLOBAL | Maximum bytes of argument data one `py_agg` group may buffer.  A group that exceeds it aborts the statement.  See [Aggregates](#aggregates-py_agg). |
| `lang_python_agg_chunk_rows` | BIGINT UNSIGNED | 65536 | SESSION, GLOBAL | Rows `py_agg` collects before each `step()` call of a Python aggregate.  See [Python aggregates](#python-aggregates-py_create_aggregate). |

```sql
-- Check current value
SHOW VARIABLES LIKE 'lang_python%';

-- Change at runtime
SET GLOBAL lang_python_vector_numpy = OFF;
```

## SQL functions

### py_eval(expr, type [, arg0, arg1, ...])

Evaluates a single Python expression and returns its value.

```sql
SELECT py_eval('2 ** 32', 'INT');
-- 4294967296

SELECT py_eval('args[0] * args[1]', 'DOUBLE', price, quantity)
  FROM orders;

SELECT py_eval('"hello " + args[0].upper()', 'VARCHAR', name)
  FROM users;
```

### py_exec(code, type [, arg0, arg1, ...])

Executes a Python code block.  The block must assign its answer to
a variable named `result`.  If `result` is absent or `None`, SQL NULL
is returned.

```sql
SELECT py_exec('result = 2 ** 32', 'INT');
-- 4294967296

SELECT py_exec('
import math
result = math.sqrt(args[0] ** 2 + args[1] ** 2)
', 'DOUBLE', side_a, side_b);

SELECT py_exec('
import json
data = json.loads(args[0])
result = data["name"]
', 'VARCHAR', json_column)
  FROM documents;
```

### Which form to use

| Form | Compiles | Use for |
|---|---|---|
| `py_eval` | On every call | A one-off expression |
| `py_exec` | Once per statement; the following rows reuse the code | An inline block, also when evaluated per row |
| Named function + `py_call` | Once, when created | Code that is reused across statements |
| Named function or aggregate + `py_agg` | Once, when created | Work on many rows at once: one Python call per group or chunk |

Per row, `py_eval` costs about four times as much as `py_exec` or
`py_call`, because it parses and compiles its expression each time.
`py_agg` avoids the per-row Python call altogether.  Measured figures:
[bench/README.md](bench/README.md).

### Named functions: py_create_function / py_replace_function / py_drop_function / py_call

A named Python function is defined once, persisted, and called by name.
The body is compiled once, when the function is created, and cached:

```sql
SELECT py_create_function('multiply', 'INT', 'x,y', 'result = x * y');
SELECT py_call('multiply', 3, 4);            -- 12
SELECT py_call('multiply', price, quantity) FROM orders;
SELECT py_drop_function('multiply');
```

Signatures:

```
py_create_function(name, return_type, param_names, body [, strict_errors [, deterministic]])
py_replace_function(name, return_type, param_names, body [, strict_errors [, deterministic]])
py_drop_function(name [, if_exists])
py_call(name [, arg0, arg1, ...])
```

- `name`: identifier, max 64 chars of `[A-Za-z0-9_]`.  `py_call` requires
  it as a string constant (the return type is resolved at prepare time).
- `return_type`: same set as `py_eval`: INT, DOUBLE, VARCHAR, DECIMAL,
  BOOL, BLOB (and their aliases).
- `param_names`: a comma-separated list (`'x,y'`) injects call arguments
  as named variables; `NULL` exposes them as the `args` tuple instead.
  In named mode the call-site argument count must match.  The names
  `result`, `args`, and `__builtins__` are reserved (they already have a
  meaning in the call namespace).
- `body`: a code block with the same semantics as `py_exec`: assign
  the answer to `result` (absent or `None` returns SQL NULL).  It is
  compiled unmodified, by design without a hidden `def` wrapper, so a
  top-level `return` is a create-time syntax error.  Auto-dedent applies
  (see below).  Syntax errors are reported by `py_create_function`
  itself.
- `strict_errors`: frozen into the function at create time (default 1);
  it overrides the session `lang_python_strict_errors` for this function.
- `deterministic` (default 0): declares that the function returns the
  same result for the same arguments and has no side effects.  The
  declaration is not checked.  See
  [How the optimizer treats a Python call](#how-the-optimizer-treats-a-python-call).
  NULL for `strict_errors` or `deterministic` keeps the default, so
  `py_create_function('f', 'INT', 'x', 'result = x', NULL, 1)` sets
  only `deterministic`.

`py_create_function` errors if the name exists; `py_replace_function`
overwrites.  Functions are stored in the `mysql.lang_python_func` system
table (auto-created on first use) and reloaded+recompiled at server
start, so they survive restarts.  `SELECT * FROM mysql.lang_python_func`
is the catalog listing; its `kind` column tells functions from aggregates
(see [Python aggregates](#python-aggregates-py_create_aggregate)).

### Aggregates: py_agg

`py_agg(name, col0 [, col1, ...])` is an aggregate function.  With a
named function (this section) it calls the function once per group
and passes each argument as a numpy array covering all rows of the
group.  With a named aggregate it passes the group in chunks; see
[Python aggregates](#python-aggregates-py_create_aggregate).  Rows are collected without
running Python, so a batch computation costs one Python call instead of
one per row.  Requires MariaDB 13.3 or later.

```sql
SELECT py_create_function('mean_abs', 'DOUBLE', 'x',
                          'result = float(abs(x).mean())');

SELECT grp, py_agg('mean_abs', val) FROM t GROUP BY grp;
SELECT py_agg('mean_abs', val) FROM t;                       -- one group
SELECT py_agg(DISTINCT 'mean_abs', val) FROM t;
SELECT py_agg('mean_abs', val) FILTER (WHERE val > 0) FROM t;
SELECT id, py_agg('mean_abs', val) OVER (ORDER BY id) FROM t;
```

- The function is an ordinary named function (see above).  With
  `param_names` the arrays are bound to those names and the number of
  arguments must match; without, the body sees the tuple `args` of
  arrays.
- The function name must be a string constant.  The result type is the
  function's declared return type; `result` is converted as for
  `py_call`.  A VARCHAR result is a TEXT column in `CREATE TABLE ...
  SELECT`.
- Argument arrays use the type mapping of
  [`query_array`](#columnar-results-inhostsqlquery_array): integers map
  to `int64`/`uint64`, FLOAT/DOUBLE/DECIMAL to `float64`, VECTOR to 2-D
  `float32` (rows, dim), anything else to an `object` array of
  `str`/`bytes`.
- NULL: NaN in `float64` arrays, `None` in `object` arrays.  A NULL in
  an integer or VECTOR argument is an error; exclude it with
  `FILTER (WHERE col IS NOT NULL)` or replace it with `COALESCE`.
- A group without rows returns NULL and does not call Python.  A
  `result` of `None` returns NULL.
- Row order inside a group is not defined.
- `lang_python_agg_max_mem` limits the bytes buffered per group, and
  per frame when `py_agg` is a window function.
  `GROUP BY` an expression to form bounded batches, for example
  `GROUP BY id DIV 4096`.
- As a window function every frame is recomputed from its rows: one
  Python call per output row.
- Errors follow the function's `strict_errors` setting.

#### Python aggregates: py_create_aggregate

A whole group must fit in `lang_python_agg_max_mem`.  For larger groups,
or for computations that consume data in batches (online training,
running statistics), define an **aggregate**: a class that keeps state
and receives the group one chunk of rows at a time.

```sql
SELECT py_create_aggregate('mean', 'DOUBLE', 'x', '
class Aggregate:
    def __init__(self):
        self.n = 0
        self.total = 0.0
    def step(self, x):            # x: numpy array, one chunk of rows
        self.n += len(x)
        self.total += float(x.sum())
    def finalize(self):
        return self.total / self.n if self.n else None
');

SELECT grp, py_agg('mean', val) FROM big_table GROUP BY grp;
```

```
py_create_aggregate(name, return_type, param_names, body [, strict_errors])
py_replace_aggregate(name, return_type, param_names, body [, strict_errors])
```

The arguments are those of `py_create_function`.  The body must define a
class named `Aggregate`:

| Method | Called | Purpose |
|---|---|---|
| `__init__(self)` | Once per group, before its first chunk | Create the state |
| `step(self, x, y, ...)` | Once per chunk of at most `lang_python_agg_chunk_rows` rows | One numpy array per `py_agg` argument, in order |
| `finalize(self)` | When the group's result is read | Return the result; `None` is NULL |

- Rows are collected without running Python; Python runs once per chunk.
  Memory is bounded by one chunk, so a group can be of any size.
- **The result must not depend on where chunks are cut.**  A chunk
  boundary has no meaning; `SET SESSION lang_python_agg_chunk_rows` only
  tunes batch size.
- **`finalize` must not reset or consume the state.**  With a running
  window frame it is called, more rows are added, and it is called
  again.
- With `param_names` the argument count must match; without, write
  `def step(self, *cols)`.
- The body itself runs once per statement, so imports and model loading
  placed outside the class happen once, not per group.
- Array types, NULL handling, DISTINCT, FILTER, OVER and the result type
  are as for `py_agg` with a function.  A group without rows returns
  NULL and creates no instance.
- An exception in the body, `__init__`, `step` or `finalize` follows
  `strict_errors`: the statement aborts, or (lax) the group's result is
  NULL with a warning and its remaining rows are skipped.  After a lax
  error in the body, the body runs again for the next group.
- Functions and aggregates share one namespace.  `py_call` on an
  aggregate is an error; `py_agg` accepts both kinds;
  `py_drop_function` drops either; `py_replace_function` /
  `py_replace_aggregate` may change the kind.

### In-process server access (the inhost module)

The built-in `inhost` module is the namespace through which Python bodies
reach the hosting server's services (available in `py_eval`, `py_exec`,
and named-function bodies).  It is by design not a client library:
there is nothing to connect to, because the code already runs inside the
server.

| Member | Purpose |
|---|---|
| `inhost.version` | Server version string |
| `inhost.check_killed()`, `inhost.Killed` | End a long body on `KILL` and on `max_statement_time` |
| `inhost.warn(msg)` | Add an SQL warning to the calling statement |
| `inhost.session` | Connection id and transaction mode of the calling session |
| `inhost.sql` | SQL from Python |

`check_killed()`, `warn()` and `session` act on the session that runs
the calling statement, in `py_eval`, `py_exec`, named functions,
aggregates and routines in the language `PYTHON`.  On a thread that
Python code has started (`threading.Thread`), which has no session,
they raise `RuntimeError`.

#### Ending a long body: inhost.check_killed

The server cannot interrupt running Python code.  A body with a long
loop calls `inhost.check_killed()` in the loop:

```sql
SELECT py_exec('
import inhost
total = 0
for i in range(args[0]):
    if i % 10000 == 0:
        inhost.check_killed()
    total += i * i
result = total
', 'DECIMAL', 500000000);
```

- `inhost.check_killed()` returns `None` while the statement runs
  normally.  It raises `inhost.Killed` when the statement was killed
  (`KILL QUERY`, `KILL CONNECTION`) or has exceeded
  `max_statement_time`.
- `inhost.Killed` derives from `BaseException`, as `KeyboardInterrupt`
  does: `except Exception` does not catch it.  `finally` blocks and
  context managers run.
- The statement ends with the error of the kill
  (`ER_QUERY_INTERRUPTED`, `ER_STATEMENT_TIMEOUT`), in strict and in
  lax error mode.  The Python exception is not reported.
- The call reads one flag of the session.  Calling it every few
  thousand iterations is sufficient.

#### Warnings: inhost.warn

```sql
SELECT py_exec('
import inhost
x = args[0]
if x > 100:
    inhost.warn("value clipped to 100")
    x = 100
result = x
', 'INT', 250);
-- 100
SHOW WARNINGS;
-- Warning | 1105 | value clipped to 100
```

- `inhost.warn(msg)` adds a warning with the text `msg` (a `str`) to
  the calling statement.  The error number is 1105
  (`ER_UNKNOWN_ERROR`) for every message.
- The server keeps `max_error_count` messages per statement and counts
  the rest; it cuts a message at 512 bytes.
- The server turns the warning into an error in the statements where
  it does so for its own warnings: `INSERT` and `UPDATE` in a strict
  `sql_mode`.  The statement then fails with the text of the warning.

#### The calling session: inhost.session

| Attribute | Type | Value |
|---|---|---|
| `inhost.session.connection_id` | `int` | Connection id, as `CONNECTION_ID()` |
| `inhost.session.tx_isolation` | `str` | Isolation level of the current transaction, named as in `@@tx_isolation` (`REPEATABLE-READ`) |
| `inhost.session.tx_read_only` | `bool` | `True` when the current transaction is read only |

The attributes are read only and are evaluated at each access.

```sql
SELECT py_eval('__import__("inhost").session.connection_id', 'INT');
```

#### SQL from Python: inhost.sql

```sql
SELECT py_exec('
import inhost
rows = inhost.sql.query("SELECT id, name FROM test.users WHERE id > %s", (args[0],))
result = ";".join(r[1] for r in rows)
', 'VARCHAR', 100);

SELECT py_eval('__import__("inhost").sql.execute(
    "INSERT INTO test.audit (msg) VALUES (%s)", (args[0],))', 'INT', msg);
```

- `inhost.sql.query(sql, params=None)` returns the result set: a list of
  row tuples that also has a `columns` attribute, the tuple of column
  names (statements without a result set return an empty list).
- `inhost.sql.query_sets(sql, params=None)` returns a list of result
  sets, for statements that return more than one; see
  [Column names and several result sets](#column-names-and-several-result-sets).
- `inhost.sql.execute(sql, params=None)` returns the affected-row count;
  for a statement with a result set, the row count of its first result
  set.
- `inhost.sql.query_array(sql, params=None, nulls='error')` returns a
  dict with one numpy array per column; see
  [Columnar results](#columnar-results-inhostsqlquery_array).
- `%s` placeholders bind values with escaping (`%%` is a
  literal `%`): `None` becomes NULL, bool becomes 1/0, int/float a
  numeric literal, str a quoted string, `bytes` an `x'...'` hex literal.
- `query()` result cells map by column type: integer types map to `int`,
  FLOAT/DOUBLE to `float`, NULL to `None`, binary columns (BLOB,
  VARBINARY, BIT, VECTOR) to `bytes`, everything else (strings, DECIMAL,
  dates/times) to `str`.  DECIMAL keeps its exact digits.
- The statement text and all returned strings are UTF-8, whatever the
  server's default or the column's character set.
- One statement per call; `"SELECT 1; SELECT 2"` is a syntax error.
- SQL failures raise `inhost.sql.Error`, which follows the usual error
  handling (strict aborts the query, lax warns and returns NULL).

Execution context: every call runs in a separate internal session,
never in the session of the calling statement, whether or not the
calling statement reads a table:

- It cannot see the outer statement's uncommitted changes, and its
  writes commit independently (autocommit).  Transactional coupling with
  the calling statement is planned for Phase 6.
- There is **no current database**: always qualify table names
  (`test.t1`).  No session state survives between calls, and the
  caller's user variables and temporary tables are not visible.
- `KILL QUERY` on the calling statement stops the internal statement at
  the next row it returns.  The calling statement ends with
  `ER_QUERY_INTERRUPTED`.
- Reading a table the outer statement holds locked exclusively can
  block until timeout.
- Writes from a per-row scalar function are semantically hazardous (the
  optimizer may call the function any number of times, in any order).
  Prefer reads per row and writes in one-shot statements.

`SET GLOBAL lang_python_db_access = OFF` disables the module at runtime.

#### Column names and several result sets

`query()` returns an `inhost.sql.Rows` object.  It is a list of row
tuples and can be used as one everywhere; in addition, `columns` holds
the column names as the server reports them:

```python
rows = inhost.sql.query("SELECT id, name, COUNT(*) OVER () FROM test.users")
rows[0]            # (1, 'alice', 3)
rows.columns       # ('id', 'name', 'COUNT(*) OVER ()')
dicts = [dict(zip(rows.columns, r)) for r in rows]
```

- An expression without an alias is named by its text; duplicate names
  are reported as they are.
- A statement without a result set returns an empty `Rows` with
  `columns == ()`.
- A slice or a copy (`rows[:10]`, `list(rows)`) is a plain list without
  `columns`.

A statement can return several result sets, typically `CALL` of a
stored procedure that runs more than one `SELECT`.  `query()` raises
`inhost.sql.Error` for such a statement, so that no result set is
dropped unnoticed.  `query_sets()` returns all of them:

```python
for rows in inhost.sql.query_sets("CALL test.report(%s)", (year,)):
    print(rows.columns, len(rows))
```

| Function | One result set | Several result sets | No result set |
|---|---|---|---|
| `query()` | `Rows` | error (use `query_sets`) | empty `Rows` |
| `query_sets()` | list with one `Rows` | list of `Rows`, in order | `[]` |
| `execute()` | row count | row count of the first | affected rows |
| `query_array()` | dict of arrays | error | `{}` |

The number of result sets is decided by the procedure when it runs (a
`SELECT` inside an `IF`), so `query_sets()` can return lists of
different length for the same statement.

#### Columnar results: inhost.sql.query_array

`query_array` returns a result set as a dict of numpy arrays, one per
column, keyed by column name in select order.  It is the bulk path for
numeric data (ML batches, statistics): values travel from the executor
into the arrays in binary form with the GIL released, and no Python
object is created per cell for numeric columns.

```sql
SELECT py_exec('
import inhost, numpy
cols = inhost.sql.query_array(
    "SELECT x1, x2, label FROM test.samples WHERE split = %s", (args[0],))
X = numpy.stack([cols["x1"], cols["x2"]], axis=1)
result = float(X.mean())
', 'DOUBLE', 'train');
```

| SQL type | Array dtype | NULL |
|---|---|---|
| TINYINT, SMALLINT, MEDIUMINT, INT, BIGINT | `int64` (`uint64` if unsigned) | error, or NaN with `nulls='nan'` |
| YEAR | `uint64` | error, or NaN with `nulls='nan'` |
| FLOAT, DOUBLE, DECIMAL | `float64` | NaN |
| VECTOR | 2-D `float32`, shape (rows, dim) | error |
| anything else | `object` array of `str` / `bytes` | `None` |

- `nulls='nan'` returns an integer column that contains NULL as
  `float64` with NaN; integer columns without NULL keep their dtype.
  Values above 2^53 lose precision in that conversion.
- DECIMAL is returned as `float64` and loses exactness; use `query()`
  for exact DECIMAL values.
- Strings are returned as UTF-8 `str` whatever the column character
  set; binary columns as `bytes`; dates and times as `str`.
- Column names must be unique (use aliases); a statement with more
  than one result set is an error.  A statement without a result set
  returns `{}`.
- Parameters, the separate transaction, the missing current database
  and `lang_python_db_access` work as for `query()`.
- `KILL QUERY` on the calling statement stops the extraction at the
  next row it produces.

### Indentation

The code body is **auto-dedented** before it runs: the whitespace prefix
common to every non-blank line is stripped (the same rule as Python's
`textwrap.dedent`).  The Python code can therefore be indented to match
the surrounding SQL without triggering `IndentationError`:

```sql
SELECT py_exec('
    import math
    result = math.sqrt(args[0] ** 2 + args[1] ** 2)
', 'DOUBLE', 3, 4);
-- 5
```

Only the shared leading whitespace is removed, so nested indentation
(loops, `if` blocks, function bodies) is preserved exactly.  Code that is
already flush-left is unaffected.  Inconsistent indentation raises an
error, as in a `.py` file.

### Escaping

The Python body is a SQL string literal, so quotes and backslashes in the
code can collide with SQL's own syntax.  MariaDB has no dollar-quoting or
heredoc, so the body cannot be made fully escape-free while it is a
literal.  The following techniques reduce the escaping to a minimum.
None of them requires a change to the plugin.

**1. Bind the code as a parameter (best for application code).**  When
the Python source comes from an application, pass it as a placeholder.
The driver does the escaping, so quotes and backslashes need no
treatment:

```sql
SELECT py_exec(?, 'INT', col) FROM t;
```

```python
cur.execute("SELECT py_exec(?, 'INT', col) FROM t", (python_source,))
```

**2. Use the quote the Python code avoids.**  With the default `sql_mode`
(`ANSI_QUOTES` off) both `'...'` and `"..."` are valid SQL string
delimiters.  Python idiomatically prefers `"`, so keep the SQL literal
single-quoted and write the Python with double quotes.  The only
character that must then be doubled is a literal apostrophe in text or
comments (`it''s`):

```sql
SELECT py_exec('
    msg = "hello"
    result = f"{msg} world"
', 'VARCHAR');
```

**3. Disable backslash mangling for code with backslashes.**  By default
MariaDB processes C-style backslash escapes in the literal, before Python
sees it: `'\d+'` arrives as `d+` and `'\n'` becomes a real newline, which
silently breaks regexes, Windows paths, and `\t`/`\n` in code.  Either
double every backslash (`\\d+`) or turn the processing off so backslashes
pass through verbatim:

```sql
SET SESSION sql_mode = CONCAT(@@sql_mode, ',NO_BACKSLASH_ESCAPES');
SELECT py_exec('
    import re
    result = re.findall("\d+", args[0])[0]
', 'VARCHAR', 'abc123');
-- 123
```

**4. Encode the body (fallback for generated code).**  For
machine-generated or quote-heavy snippets, pass the code base64- or
hex-encoded; this needs no escaping at all:

```sql
SELECT py_exec(FROM_BASE64('aW1wb3J0IG9zCnJlc3VsdCA9IG9zLm5hbWU='), 'VARCHAR');
```

The encoded form is unreadable for humans, but trivial for a tool to emit
and completely escaping-free.

### Arguments

| Position | Name | Required | Description |
|---|---|---|---|
| 1 | expr / code | Yes | Python expression (py_eval) or code block (py_exec) |
| 2 | type | Yes | Return type (must be a string constant, see below) |
| 3+ | arg0, ... | No | Data arguments, available in Python as the tuple `args` |

Data arguments of any MariaDB type can be passed.  They are available
inside the Python code as `args[0]`, `args[1]`, etc.

### Supported return types

| Type keyword | Aliases | Python result type |
|---|---|---|
| `INT` | `INTEGER` | `int` |
| `DOUBLE` | `FLOAT` | `float` or any numeric |
| `VARCHAR` | `TEXT`, `STRING` | `str` (or any object, converted via `str()`) |
| `BLOB` | | `bytes`, `str`, or any object |
| `DECIMAL` | `NUMERIC` | `str`, `decimal.Decimal`, or any object (converted via `str()`) |
| `BOOL` | `BOOLEAN` | `int` |

The type keyword is case-insensitive.

## Routines in the language PYTHON

Stored functions and procedures whose body is Python.  They are created
with the DDL of stored routines, stored in `mysql.proc`, called by
name, replicated and dumped as routines in SQL are.

```sql
CREATE FUNCTION multiply(x INT, y INT) RETURNS INT
  LANGUAGE PYTHON DETERMINISTIC NO SQL AS $$
    return x * y
$$;
SELECT multiply(3, 4);                       -- 12
SELECT multiply(price, quantity) FROM orders;

CREATE PROCEDURE split_name(IN full VARCHAR(100), OUT first VARCHAR(100),
                            OUT rest VARCHAR(100))
  LANGUAGE PYTHON AS $$
    first, _, rest = full.partition(' ')
$$;
CALL split_name('Ada Lovelace', @first, @rest);

DROP FUNCTION multiply;
DROP PROCEDURE split_name;
```

Requirement: a server with the language plugin type
(`MariaDB_LANGUAGE_PLUGIN`).  The library registers the language plugin
`PYTHON` beside the function plugins; `INSTALL SONAME 'lang_python'`
loads all of them.

```sql
SELECT PLUGIN_NAME, PLUGIN_TYPE FROM information_schema.PLUGINS
  WHERE PLUGIN_NAME = 'PYTHON';              -- PYTHON, LANGUAGE
```

### Body

| Topic | Rule |
|---|---|
| Form | The body of a Python function.  The parameters are the SQL parameters, by name, in the spelling of the declaration |
| Quoting | A dollar-quoted string (`$$ ... $$`, `$tag$ ... $tag$`) or a string literal.  A dollar-quoted body needs no escaping |
| Indentation | The common leading whitespace of the body is removed before it is compiled, so a body can be indented to match the SQL.  The lines of a string that spans lines lose the same indentation |
| Function result | `return value`.  A body that ends without `return`, and `return` without a value, give NULL |
| OUT and INOUT parameters | Assigned by name.  The caller receives what the name holds when the body ends, also after `return`.  An OUT parameter starts as `None` |
| `return` in a procedure | Without a value only.  `return` with a value is an error at `CREATE` |
| Not allowed | `yield` and `await` in the body itself; they are allowed in functions defined inside the body |
| Parameter names | A Python identifier that is not a keyword.  Other names are refused at `CREATE` |
| NULL | A NULL argument is `None`.  Arithmetic with `None` raises an exception; the body tests for it |

### Values

SQL to Python (arguments):

| SQL type | Python |
|---|---|
| NULL | `None` |
| Integer types, BOOLEAN, YEAR, BIT | `int` |
| FLOAT, DOUBLE | `float` |
| DECIMAL | `decimal.Decimal` |
| CHAR, VARCHAR, TEXT, ENUM, JSON, UUID, INET6 | `str` |
| BINARY, VARBINARY, BLOB | `bytes` |
| VECTOR | `numpy.ndarray` of `float32`; `bytes` with `lang_python_vector_numpy = OFF` |
| DATE, TIME, DATETIME, TIMESTAMP | `str` |

Python to SQL (function result, OUT and INOUT parameters):

| Python | Stored as |
|---|---|
| `None` | NULL |
| `bool`, `int` | Integer; an `int` beyond 64 bits as its digits |
| `float` | Double.  NaN and the infinities are an error |
| `decimal.Decimal` | Its digits |
| `str` | Text |
| `bytes`, `bytearray`, `memoryview`, `numpy.ndarray` | Bytes |
| `dict`, `list`, `tuple`, `set`, functions, classes, generators | An error.  JSON is returned as text: `return json.dumps(value)` |
| Any other object | `str(object)`; for example `datetime.date` into a DATE |

The server converts the stored value to the declared type under the
`sql_mode` the routine was created with: in strict mode a value that
does not fit is an error, otherwise a warning.

### Errors

| Case | Result |
|---|---|
| The body does not compile | `CREATE` fails with `ER_PARSE_ERROR` |
| A Python exception at the call | The statement fails with `ER_UNKNOWN_ERROR` |
| A value without an SQL form | The statement fails with `ER_UNKNOWN_ERROR` |

Message form, with the line of the body as written:

```
Python: <schema>.<name>: <Exception>: <message> at line <N>
```

`lang_python_strict_errors` is not read for routines.  To continue after
an error, the body catches the exception, or a calling routine in SQL
declares a handler (`DECLARE CONTINUE HANDLER FOR SQLEXCEPTION`).

### Namespace

| Object | Lifetime and scope |
|---|---|
| Compiled code of a routine | Shared by all sessions |
| Namespace of a routine (its globals) | One per session and routine.  Created at the first call in the session, released when the session ends or the routine is replaced or dropped |
| Local variables of the body | One call |
| Imported modules (`sys.modules`) | The interpreter: shared by all sessions and all routines |

A body keeps state between the calls of one session with `global`:

```sql
CREATE FUNCTION counter() RETURNS INT LANGUAGE PYTHON AS $$
    global calls
    calls = globals().get('calls', 0) + 1
    return calls
$$;
SELECT counter(), counter();                 -- 1, 2
```

### Differences from py_call

| Topic | `py_call` | Routine in the language PYTHON |
|---|---|---|
| Definition | `py_create_function(...)`, table `mysql.lang_python_func` | `CREATE FUNCTION`, `CREATE PROCEDURE`, table `mysql.proc` |
| Call | `py_call('name', ...)` | `name(...)`, `CALL name(...)` |
| Body | Module-level code that assigns `result` | Function body with `return` |
| Types | Six return types; arguments by the type of the expression | Any SQL type for parameters and result, converted by the server |
| Error mode | `strict_errors`, frozen at create time | Always an error |
| Namespace | New for every call | One per session and routine |
| Privileges, replication, dump | None | Those of stored routines |

SQL from the body: there is no SQL interface on the calling session.
The `inhost` module can be imported in a body, but `inhost.sql` runs
without privilege checks, outside the transaction of the caller and
outside the binary log; the list of its problems in routines is in the
limits.

Limits: [LIMITATIONS.md](LIMITATIONS.md#routines-in-the-language-python).

## Type mapping

### MariaDB to Python (input arguments)

| MariaDB type | Python type | Notes |
|---|---|---|
| INT, BIGINT, etc. | `int` | Unsigned values handled correctly |
| DOUBLE, FLOAT | `float` | |
| DECIMAL, NUMERIC | `decimal.Decimal` | Preserves precision (never through `float`) |
| VARCHAR, TEXT, CHAR | `str` | |
| BLOB, VARBINARY | `bytes` | |
| VECTOR | `numpy.ndarray(float32)` | When `lang_python_vector_numpy = ON` (default) |
| VECTOR | `bytes` | When `lang_python_vector_numpy = OFF` |
| NULL | `None` | |

Numeric literal handling depends on the SQL syntax used:

```sql
-- Bare decimal: decimal.Decimal
SELECT py_eval('type(args[0]).__name__', 'VARCHAR', 2.5);
-- 'Decimal'

-- Scientific notation: float
SELECT py_eval('type(args[0]).__name__', 'VARCHAR', 2.5e0);
-- 'float'

-- Explicit cast: float
SELECT py_eval('type(args[0]).__name__', 'VARCHAR', CAST(2.5 AS DOUBLE));
-- 'float'
```

### Python to MariaDB (return values)

| Target type | Expected Python type | Conversion |
|---|---|---|
| INT | `int`, `float` | `float` is truncated with a warning |
| DOUBLE | `float`, `int`, `decimal.Decimal` | Via `float()` |
| VARCHAR | any | Via `str()` |
| BLOB | `bytes`, `str`, any | Via `str()` then UTF-8 |
| DECIMAL | `decimal.Decimal`, `str`, any | Via `str()`, never through `float`; preserves precision |
| BOOL | `int` | |

## NULL handling

The plugin follows a six-level NULL handling model.  Levels 4 and 6
depend on the `lang_python_strict_errors` session variable (default
ON):

| Level | Condition | strict ON (default) | strict OFF |
|---|---|---|---|
| 1 | Code/expression argument is NULL | SQL NULL (silent) | same |
| 2 | Type argument is NULL or not a constant | Error at prepare time | same |
| 3 | A data argument is NULL | Python sees `None` in `args` | same |
| 4 | Python code raises an exception | Query fails (`ER_UNKNOWN_ERROR`) | SQL NULL + MariaDB warning |
| 5 | `result` variable is absent or `None` (py_exec) | SQL NULL (silent) | same |
| 6 | Result cannot be converted to the declared type | Query fails (`ER_UNKNOWN_ERROR`) | SQL NULL + MariaDB warning |

Switch behaviour per session with `SET SESSION lang_python_strict_errors=OFF`
(see [Error handling](#error-handling) below).

## Execution model

### Namespace isolation

Each call to `py_eval()` or `py_exec()` runs in a fresh, private namespace.
A new `dict` with builtins is created for every call.  No state leaks between
calls, between connections, or between rows:

```sql
-- This does NOT accumulate across rows
SELECT py_exec('
counter = counter + 1  # NameError: counter is not defined
result = counter
', 'INT');
```

To share state across calls, use a Python module's global state
(e.g., write to a module attribute):

```sql
-- First, create a helper module that holds shared state
SELECT py_exec('
import types, sys
mod = types.ModuleType("shared")
mod.counter = 0
sys.modules["shared"] = mod
result = "initialized"
', 'VARCHAR');

-- Then, use it from any subsequent call (even from other connections)
SELECT py_exec('
import shared
shared.counter += 1
result = shared.counter
', 'INT');
-- 1  (increments on every call)
```

The interpreter is shared across all connections, so module-level state
is visible to all threads.  Use `threading.Lock` if concurrent updates
could race:

```sql
SELECT py_exec('
import shared, threading
if not hasattr(shared, "lock"):
    shared.lock = threading.Lock()
with shared.lock:
    shared.counter += 1
    result = shared.counter
', 'INT');
```

### Imports

Standard library modules and installed packages (numpy, etc.) can be imported
normally.  Each call gets a fresh namespace, so every call must import
the modules it uses:

```sql
SELECT py_exec('
import math
result = math.factorial(args[0])
', 'INT', n);
```

The import is fast after the first call because Python caches modules in
`sys.modules` for the lifetime of the interpreter (i.e., until the server
shuts down or the plugin is uninstalled).

### How the optimizer treats a Python call

The server treats every call of the plugin's functions as
non-deterministic and expensive, as it treats a stored function that is
not declared `DETERMINISTIC`:

| Rule | Effect |
|---|---|
| Never a constant | A call with constant arguments is evaluated once per row, not once per statement.  It is not evaluated while a statement is prepared, optimized or explained. |
| No index lookup | `WHERE id = py_eval('3', 'INT')` scans the table and compares per row.  Assign the value to a user variable first (`SET @v = py_eval('3', 'INT')`) when an index lookup is wanted. |
| Expensive | Cheaper conditions of the same `WHERE` clause are tested first where the optimizer can order them. |
| Not pushed into the storage engine | A condition with a Python call is evaluated by the server, never inside an engine index scan. |
| Generated columns | Allowed in `DEFAULT` and in `VIRTUAL` generated columns without an index.  Refused in `STORED` generated columns, indexed virtual columns and `CHECK` constraints. |

The same rules apply to the management functions (`py_create_function`,
`py_replace_function`, `py_drop_function`, `py_create_aggregate`,
`py_replace_aggregate`).

A named function created with `deterministic = 1` differs in the first
two rules when all its arguments are constants:

| Rule | Deterministic function, constant arguments |
|---|---|
| Constant | `py_call` is a constant of the statement.  The server may still call it more than once (once per use of the value); it does not call it during `PREPARE` or `EXPLAIN`. |
| Index lookup | `WHERE id = py_call('f', 3)` uses the index. |

The other rules are unchanged.  With column arguments the function is
called once per row.  A function that is declared deterministic but is
not gives wrong query results, as a SQL stored function does.

A VARCHAR result has the collation of the system character set with
coercible derivation, like the result of a built-in string function.

### Thread safety

The Python interpreter is initialized once when the plugin loads and shared
across all connections.  The GIL (Global Interpreter Lock) is acquired per
SQL function call via `PyGILState_Ensure()` and released afterward.
Python calls are therefore serialized, but SQL processing between calls
is fully parallel.  The Python thread state of a connection is created by
the first Python call of a statement and released when the statement
ends; the GIL is not held between calls.

### Error handling

By default, the plugin runs in **strict mode**
(`lang_python_strict_errors=ON`): Python exceptions and result-type
conversion failures abort the query with `ER_UNKNOWN_ERROR`, carrying
the Python exception class and message.

```sql
SELECT py_eval('1/0', 'INT');
-- ERROR HY000: py_eval: ZeroDivisionError: division by zero
```

To select lax mode (a failure becomes SQL NULL plus a warning and the
query continues), set the variable to OFF per session or globally:

```sql
SET SESSION lang_python_strict_errors=OFF;

SELECT py_eval('1/0', 'INT');
-- NULL
SHOW WARNINGS;
-- Warning | 1105 | py_eval: ZeroDivisionError: division by zero
```

Strict mode is recommended for production: silent NULLs are easy to
miss in row-by-row computation, and a failing UDF call usually means
the query is producing wrong results regardless of the NULL.

## Installing additional Python packages

The plugin ships with a bundled Python interpreter.  Install
additional packages into it with pip:

```bash
# The bundled Python is under the plugin directory (path depends on install layout):
<plugindir>/lang_python/bin/python3.14 -m pip install <package>

# Examples:
#   STANDALONE: /usr/lib/plugin/lang_python/bin/python3.14 -m pip install <package>
#   RPM:        /usr/lib64/mysql/plugin/lang_python/bin/python3.14 -m pip install <package>
```

Packages are installed into `lang_python/lib/python3.14/site-packages/` and
are immediately available to SQL functions (the interpreter caches modules
in `sys.modules`, so a server restart may be needed for packages that were
already unsuccessfully imported).

Example (installing `pandas`):

```bash
<plugindir>/lang_python/bin/python3.14 -m pip install pandas
```

```sql
SELECT py_exec('
import pandas as pd
df = pd.DataFrame({"a": [1, 2, 3]})
result = str(df.describe())
', 'VARCHAR');
```

## Container image

A ready-to-use container image is available.  See the `Containerfile` in the
plugin source directory for build instructions.

```bash
# Run
podman run -d --name mdb -p 3306:3306 mariadb-langpython

# Connect
podman exec -it mdb mariadb -h 127.0.0.1 -u root

# Run tests
podman run --rm --user root mariadb-langpython \
  bash -c "cd /usr/mariadb-test && \
           perl mariadb-test-run.pl --suite=lang_python --force"
```
