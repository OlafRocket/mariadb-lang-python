# lang_python: embedded Python for MariaDB

lang_python is a MariaDB server plugin that runs Python inside the
server process. It bundles a CPython 3.14 interpreter and numpy.

It is a research and development project. The question it investigates:
how far can an embedded language be taken beyond the classic stored
procedure and stored function?

Background: [Why I put Python inside MariaDB](https://olafrocket.github.io/blog/why-python-in-mariadb/),
a blog post on the motivation of the project.

Status: experimental. It requires a MariaDB server branch based on
`main` (13.3, alpha), see [Requirements](#requirements), and is not
intended for production use. See [LIMITATIONS.md](LIMITATIONS.md).

## Research scope

Stored procedures and functions in an embedded language are well
understood: a named routine, created with DDL, called once per row or
once per statement. This project explores the uses outside that shape.

| Area | Question | Result so far |
|---|---|---|
| Inline code | Can Python appear inside a SQL expression, with no DDL? | `py_eval`, `py_exec` |
| Named functions without grammar changes | How much of `CREATE FUNCTION` can a plugin provide on an unmodified server? | `py_create_function`, `py_call`: persistent, compiled once. Calling a function directly by its name needs the parser. |
| Columnar aggregates | Can Python receive a whole group of rows as numpy arrays, with one call per group instead of one per row? | `py_agg`, a native aggregate function plugin |
| Window functions | Can the same code run over window frames? | `py_agg(...) OVER (...)`, also with `DISTINCT` and `FILTER` |
| Incremental aggregates | Can groups larger than memory be processed? | Python aggregate classes (`step` / `finalize`) that receive chunks of rows |
| In-process server access | Can Python query the server it runs in, with no client connection and no text protocol? | The built-in `inhost` module; `inhost.sql.query_array()` returns one numpy array per column |
| Numerical and ML workloads | Can VECTOR columns and bulk numeric data reach numpy without a Python object per cell? | VECTOR as `float32` arrays; binary column buffers filled with the GIL released |
| Cost | What does a Python call cost per row? | About 0.55 µs per row for `py_call` and `py_exec`, 23 µs for `py_eval`, against 0.13 µs for native SQL; measured with the harness in [bench/](bench/README.md) |
| Parallelism | Can Python calls of concurrent connections run in parallel? | Planned: free-threaded CPython |
| Language integration | Can a stored routine be written in Python and called by its name? | `CREATE FUNCTION / PROCEDURE ... LANGUAGE PYTHON AS $$ ... $$`, on a server branch that adds a language plugin type. Triggers: later |

The first phases are restricted to an unmodified server on purpose:
they measure how much the existing plugin interfaces allow, and they
identify which features need a server change and why. The language
integration needs such a change: the plugin type
`MariaDB_LANGUAGE_PLUGIN`, developed on the branch `lang-ext` of
[OlafRocket/server](https://github.com/OlafRocket/server/tree/lang-ext). The questions,
results and rejected alternatives per phase are in
[ROADMAP.md](ROADMAP.md).

## Examples

Inline code:

```sql
SELECT py_eval('args[0] * args[1]', 'DOUBLE', price, quantity) FROM orders;

SELECT py_exec('
import json
result = json.loads(args[0])["name"]
', 'VARCHAR', json_column) FROM documents;
```

A named function, compiled once and stored in the server:

```sql
SELECT py_create_function('multiply', 'INT', 'x,y', 'result = x * y');
SELECT py_call('multiply', price, quantity) FROM orders;
```

An aggregate: the function runs once per group and receives numpy
arrays. The same function works as a window function.

```sql
SELECT py_create_function('mean_abs', 'DOUBLE', 'x',
                          'result = float(abs(x).mean())');

SELECT grp, py_agg('mean_abs', val) FROM t GROUP BY grp;
SELECT id, py_agg('mean_abs', val) OVER (ORDER BY id) FROM t;
```

An incremental aggregate for groups too large to buffer:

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

A query from inside Python, returned as numpy arrays:

```sql
SELECT py_exec('
import inhost, numpy
cols = inhost.sql.query_array(
    "SELECT x1, x2 FROM test.samples WHERE split = %s", (args[0],))
X = numpy.stack([cols["x1"], cols["x2"]], axis=1)
result = float(X.mean())
', 'DOUBLE', 'train');
```

More examples, including triggers that call external services, are in
[examples/](examples/README.md).

## SQL interface

| SQL function | Purpose |
|---|---|
| `py_eval(expr, type, ...)` | Evaluate one Python expression |
| `py_exec(code, type, ...)` | Execute a Python code block |
| `py_create_function`, `py_replace_function`, `py_drop_function` | Manage named, persistent Python functions |
| `py_call(name, ...)` | Call a named function once per row |
| `py_agg(name, cols...)` | Aggregate or window function: pass each group to a named function or aggregate as numpy arrays |
| `py_create_aggregate`, `py_replace_aggregate` | Manage named Python aggregates (a class with `step` / `finalize`) |

| SQL statement | Purpose |
|---|---|
| `CREATE FUNCTION ... LANGUAGE PYTHON AS $$ ... $$` | Stored function with a Python body, called by name |
| `CREATE PROCEDURE ... LANGUAGE PYTHON AS $$ ... $$` | Stored procedure with IN, OUT and INOUT parameters |

| Python module | Purpose |
|---|---|
| `inhost.check_killed()` | End a long body on `KILL` and on `max_statement_time` |
| `inhost.warn()` | Add an SQL warning to the calling statement |
| `inhost.session` | Connection id and transaction mode of the calling session |
| `inhost.sql.query()`, `query_sets()` | Run a statement in the hosting server, return rows |
| `inhost.sql.query_array()` | Run a statement, return one numpy array per column |
| `inhost.sql.execute()` | Run a statement, return the affected row count |

Reference: [USAGE.md](USAGE.md).

## Requirements

| Item | Requirement |
|---|---|
| Server | The branch `lang-ext` of [OlafRocket/server](https://github.com/OlafRocket/server/tree/lang-ext), at the commit pinned in the [Containerfile](Containerfile): MariaDB `main` (13.3) plus the language plugin interface. The plugin uses native aggregate function plugins (MDEV-40672), the language plugin type and internal server classes; it is built for one exact server version. |
| Python | CPython 3.14 and numpy, downloaded and built by the plugin's CMake. No system Python is used. |
| Platform | Linux |

## Quick start

Build the container image (server and plugin) and start it:

```bash
podman build -t mariadb-langpython .
podman run -d --name mdb -p 3306:3306 mariadb-langpython
podman exec -it mdb mariadb -h 127.0.0.1 -u root
```

```sql
SELECT py_eval('2 ** 32', 'INT');
```

The client runs inside the container: the image has only the account
`root@localhost` without a password, so a connection through the
published port is refused until an account for other hosts is created.

Building inside a MariaDB source tree, CMake options and the test suite
are described in [BUILD.md](BUILD.md).

## Security

The plugin has no sandbox. Python code runs inside the `mariadbd`
process with the privileges of the server user, including file system
and network access, and a crash in Python or in a C extension stops the
server. SQL issued through `inhost.sql` runs without grant checks. Any
account that can execute the `py_*` functions can run arbitrary code.
Install the plugin only on servers where every such account is trusted.
Details: [LIMITATIONS.md](LIMITATIONS.md).

## Documentation

| Document | Content |
|---|---|
| [USAGE.md](USAGE.md) | SQL functions, the `inhost` module, type mapping, error handling |
| [LIMITATIONS.md](LIMITATIONS.md) | What the plugin does not do, and why |
| [ROADMAP.md](ROADMAP.md) | Research questions, results, rejected alternatives, next phases |
| [BUILD.md](BUILD.md) | Container build, local build, server version pin |
| [DEVELOPER.md](DEVELOPER.md) | Source layout, development loop, tests |
| [bench/README.md](bench/README.md) | Benchmark harness and cases |
| [docs/NAMED_FUNCTIONS.md](docs/NAMED_FUNCTIONS.md) | Design: named functions and the catalog |
| [docs/BULK_DATA.md](docs/BULK_DATA.md) | Design: `query_array` and `py_agg` |
| [docs/AGGREGATE_PROTOCOL.md](docs/AGGREGATE_PROTOCOL.md) | Design: Python aggregates |
| [Why I put Python inside MariaDB](https://olafrocket.github.io/blog/why-python-in-mariadb/) | Blog post: motivation of the project, with the example `onnx_iris` |

## License

GPL version 2. See [COPYING](COPYING).
