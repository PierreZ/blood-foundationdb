# blood-foundationdb

A [FoundationDB](https://www.foundationdb.org/) client for the [Blood](https://github.com/anomalyco/blood)
programming language.

> Blood is pre-alpha and so is this client: expect breaking changes.

## Development environment

The repository is a Nix flake. Its dev shell has the Blood compiler (from
[sakompella/blood.nix](https://github.com/sakompella/blood.nix)) and FoundationDB 7.4's client
library, server and CLI (from [foundationdb-rs/overlay](https://github.com/foundationdb-rs/overlay)):

```sh
nix develop
blood --version
fdbserver --version
```

Building the Blood compiler from source takes a while; the flake lists the Cachix cache of
blood.nix, which has it prebuilt. Accept the flake's `nixConfig` (or add the cache to your Nix
configuration) to use it.

In the shell, `LD_LIBRARY_PATH` (`DYLD_LIBRARY_PATH` on macOS) points at `libfdb_c`. The client
does not link it: it loads it the first time it boots, from `FDB_LIBRARY_PATH` when that is set,
else by name through those paths, like the Python bindings. Code that never talks to a cluster
runs without it.

## Supported versions

The client embeds the headers of FoundationDB 7.4 and runs with any `libfdb_c` from 7.1 on. Like
the official bindings, the API version is chosen at run time: `fdb.boot()` selects 740, or the
library's maximum when it is older (730 with a 7.3 library), and `fdb.boot_with_version(v)`
selects `v`, from `fdb.MIN_API_VERSION` (520) to that same maximum.

| `libfdb_c` | Status | Missing |
|---|---|---|
| 7.4 | tested in CI (tests, bindingtester) | |
| 7.3 | tested in CI (tests) | |
| 7.2 | not tested (no cluster packaged) | `Database.get_client_status` |
| 7.1 | tested in CI (tests) | `Database.get_client_status`, `Database.open_connection_string` |

An operation whose C function the library lacks fails with `UNSUPPORTED_OPERATION` (2108).
A cluster of another release than the library's is reached through the multi-version client
(`NetworkOption.external_client_directory` at boot, or `FDB_NETWORK_OPTION_EXTERNAL_CLIENT_DIRECTORY`).
The bindingtester runs at API 740 and, in turn, at older API versions down to 520
(`scripts/run_bindingtester.sh`).

## Options

Every option of `fdb_c_options.g.h` has a typed constructor (`fdb/option_types.blood`, generated
by `scripts/gen_options.py`) that takes the parameter type of the header: nothing, `str`, `[u8]`
or `i64`. Network options (tracing, TLS, external clients, knobs) only apply at boot, between
the selection of the API version and the setup of the network, so they go in a `BootConfig`:

```
fdb.boot_with(fdb.BootConfig.new()
    .option(fdb.NetworkOption.trace_enable("/var/log/app"))
    .option(fdb.NetworkOption.trace_format("json")))?
let db = fdb.Database.open_default()?
db.apply(fdb.DatabaseOption.transaction_timeout(5000))?
db.run { mut tr => try { tr.apply(fdb.TransactionOption.retry_limit(3))?; ... } }?
```

Boot before anything opens a database, since `Database.open` boots with no options. Once the
network is set up, a boot with options fails with `NETWORK_ALREADY_SETUP` (2009). The
`FDB_NETWORK_OPTION_*` environment variables still work. `set_option` takes a raw code and bytes.

## Layout

| Path | Package | What |
|---|---|---|
| `fdb/` | `fdb` | The client: `Database`, `Transaction`, futures, errors, over the `fdb.Sys` service. `Sys.Live` loads `libfdb_c` through a small C layer (`fdb/c/fdb_blood.c`) that runs the network thread; `Sys.Memory` is FoundationDB in memory, for tests. |
| `tuple/` | `fdb.tuple` | The tuple layer and `Subspace`, in pure Blood. |
| `directory/` | `fdb.directory` | The directory layer: `DirectoryLayer` with `create_or_open`, `create`, `create_with_prefix`, `open`, `exists`, `list` (the last three also with snapshot reads), `move_directory`, `remove` and `remove_if_exists`, which return a `DirectoryOutput` (a `DirectorySubspace`, or a `DirectoryPartition` with a directory layer of its own), and the high contention allocator that picks directory prefixes. |
| `recipes/` | `fdb.recipes` | The [design recipes](https://apple.github.io/foundationdb/design-recipes.html), all eleven: blob, queue, priority queues, simple indexes, multimap, table, hierarchical documents, vector, spatial indexing, subspace indirection, segmented range reads. |
| `sim/` | `fdb.sim` | Blood workloads inside FoundationDB's simulator: the factory and stage exports, the simulator's context (trace, options, time, randomness, metrics), and the C layer (`sim/c/fdb_sim.c`) that runs each stage on a stack of its own. Linux only. |
| `sims/` | `fdb.sims` | The simulation workloads (`Increment`, `Directory`, `Trap`) in one library, and their test files (`sims/test_files/`). |
| `examples/` | `hello`, `counter`, `scan`, `blob`, `directories`, `queue`, `priority_queue`, `simple_index`, `multimap`, `table`, `documents`, `vector`, `spatial`, `indirection`, `segmented`, `transfer`, `watch`, `timeout` | Small programs that show the client. |
| `checks/` | `exit_without_stop`, `boot_stop`, `descriptor_exhaustion` | Programs that CI runs to check the client as a whole process (`scripts/exit_check.sh`, `scripts/boot_check.sh`, `scripts/descriptor_check.sh`). |

## A first program

```rust
pub fn main() -> u8 {
    provide { std.sys.SystemStdio, fdb.Cluster } {
        let greeting = try { greet()? } catch { fdb.Error { code } => return 1 }
        std.sys.Stdio.write_out("$greeting\n") ?? ()
        fdb.stop() ?? ()
    }
    0
}

fn greet() -> str needs { fdb.Sys } fails { fdb.Error } {
    let db = fdb.Database.open_default()?
    defer db.close()
    let key = std.bytes.of_str("hello")
    let value = db.run { mut tr =>
        try {
            tr.set(key.view_of(), std.bytes.of_str("world").view_of())
            tr.get(key.view_of())?
        }
    }?
    if value is .Some(v) { std.text.from_utf8_lossy(v.view_of()) } else { "no value" }
}
```

`db.run` retries the closure and the commit on retryable errors. The closure returns a `Result`
(`try { ... }`), because Blood cannot forward a callback's failures to a concrete `fails` row and
`run` must see FoundationDB errors to retry them. `db.write { mut tr => ... }` is the same for a
body that only writes. A body that returns `.Err` commits nothing.

The body may run again after a commit that did land: a commit can fail with
`commit_unknown_result` (1021) and still have committed, and `run` retries it, as every binding
does. So a body must be idempotent: a blind `set` is, a read-modify-write increment or an atomic
`Add` is not (`examples/counter`). The usual fix is a marker key of the operation's own, written
in the same transaction and checked first; the documentation of `fdb.Database.run` shows it, and
`fdb/retry_tests.blood` checks the retry loop under scripted errors, this case included.

A body that fails with an error type of its own uses `db.transact`, which returns a `Result` of
that type. The type implements `fdb.Failure` (which of its values hold a FoundationDB error):
`transact` retries those, and stops on any other error without committing, as Python and Java
do on an exception (`examples/transfer`). It is the one retry loop: `run`, `write`,
`fdb.directory.run` and `fdb.recipes.run` call it.

A watch or a versionstamp future can't be dropped, so `run` refuses it as the body's value.
`db.run_with(body, abandon)` (and `db.transact_with`) takes it: each attempt that does not commit
hands its value to `abandon` (`fdb.UnitFuture.cancel` for a watch), and the caller gets the value
of the attempt that committed, with the commit version (`fdb.Committed`). A watch starts once its
transaction commits and outlives it (`examples/watch`).

`Database`, `Transaction` and futures are `linear`: the compiler makes sure every one of them is
closed, waited on or cancelled, on every path.

Every function of the client declares `needs { fdb.Sys }`, and the root chooses what is under
it. `fdb.Cluster` is a real cluster: it bundles `fdb.Sys.Live`, the C API, and `std.sys.Poll`,
because a wait parks the task on a file descriptor that the future's callback signals. A task
that is cancelled while it waits, such as the loser of a `race`, cancels the FoundationDB
operation and fails with `operation_cancelled` (1101). A commit is the exception: one already
sent cannot be taken back and usually lands, so its interrupted wait fails with
`commit_unknown_result` (1021), for which `is_maybe_committed()` is true, and a cancelled `run`
or `write` starts no new attempt. As in every binding, a body that `run` may apply twice should
be idempotent. A wait takes two descriptors while it is parked; when the process has none left,
it blocks its thread until the future is ready instead of failing, and such a wait cannot be
cancelled.

## Sharing a database between tasks

`with_timeout`, `race`, `all` and `fork` run their body in tasks, and Blood 0.0.20 lets only
`Shareable` values into those: a `linear` type of a user's package never is, so a body cannot
borrow a `fdb.Database`. A `shareable service` can be reached from every task, so `fdb.Db` holds
the database for a `provide`, and each task takes its own handle with `fdb.Db.database()`. The
handles are the same connection (`Database.share`), used by every task at once as the C API
allows: no mutex, no second database. The database closes once the `provide` ends and every
handle is closed.

```rust
// At the root: provide { fdb.Cluster, std.tasks.Tasks = std.tasks.PoolTasks } {
//     provide { fdb.Db.Open("") } { .. save(key, value)? .. }
// }
fn save(key: Vec<u8>, value: Vec<u8>) -> bool needs { fdb.Sys, fdb.Db, std.tasks.Tasks } fails { fdb.Error } {
    try {
        with_timeout(std.time.millis(300)) {
            let db = fdb.Db.database()
            defer db.close()
            db.write { mut tr => tr.set(key.view_of(), value.view_of()) }?
            true
        }
    } catch {
        std.tasks.Timeout { .. } => false,
        _ => ?,
    }
}
```

A time limit that runs out cancels the task: its pending waits fail with `operation_cancelled`,
the `defer`s close its transaction and its handle, and a commit already sent is reported as
`commit_unknown_result`, as above. `fdb.Db.Open("")` opens the default cluster file and fails
like `Database.open`. `examples/timeout` runs workers in parallel and cuts a wait short.

## Range limits are refined types

The row limit and byte target of a range read are `fdb.RangeLimit`, a `u64` the type keeps at
most 2^31 - 1, since the C API takes an `int`. The page number of `get_range_page` is
`fdb.Iteration`, which is never 0. A literal passes as is; the checker refuses a value it cannot
prove in range and names the fix:

```blood
let opts = fdb.RangeOptions { limit: 10 }           // a literal: checked when compiling
if n <= fdb.MAX_RANGE_LIMIT {
    let o = fdb.RangeOptions { limit: n }           // proven by the guard
}
let r = fdb.RangeLimit.check(n)                     // .None past the limit
let t = fdb.RangeLimit(n)                           // traps past the limit
```

## Testing without a cluster

`fdb.Sys.Memory` is FoundationDB in memory, in one process: provide it instead of `fdb.Cluster`
and the same code runs on a fresh, empty database that lives as long as the `provide`, with no
cluster and no `libfdb_c`. Its transactions read a snapshot at their read version, see their own
writes, conflict like FoundationDB's (a commit fails with `not_committed` when another commit
wrote what it read), and know every atomic operation and versionstamps. Such a test is pure, so
`blood test` caches its verdict.

```rust
test "increments" {
    provide { fdb.Sys.Memory } {
        let db = fdb.Database.open_default()?
        defer db.close()
        assert my_increment(db)? == 1
        // The same layer counts what is still open and fails the next commits on demand.
        assert fdb.MemoryControl.live_transactions() == 0
        fdb.MemoryControl.fail_commits([fdb.NOT_COMMITTED])
        assert my_increment(db)? == 2
    }
}
```

`fdb.Sys.Faulty` fails the next commits above either layer, the real cluster included:
`provide { fdb.Cluster, fdb.Sys.Faulty }`, then `fdb.Faults.fail_commits([..])`. A
`commit_unknown_result` (1021) commits and then fails, as it can on a cluster, which is how to
check that a transaction body is idempotent.

Futures in memory are ready at once, and only the newest version is kept. Watches, the client
status, estimated range sizes, split points, mapped ranges and the addresses of a key fail with
`unsupported_operation` (2108), and there are no shard boundaries. The top
of `fdb/memory.blood` lists every difference. The client's own tests run each body on both
layers (`fdb/database_tests.blood`), so a divergence shows up as a failing pair.

## Running the tests and examples

In the dev shell, start a throwaway cluster, then test and run:

```sh
eval "$(scripts/start-fdb.sh)"   # writes .fdb/fdb.cluster and exports FDB_CLUSTER_FILE
blood test
blood run hello.main
blood run counter.main
blood run scan.main
blood run directories.main
blood run blob.main
blood run queue.main
blood run priority_queue.main
blood run simple_index.main
blood run multimap.main
blood run table.main
blood run documents.main
blood run vector.main
blood run spatial.main
blood run transfer.main
blood run watch.main
blood run indirection.main
blood run segmented.main
blood run timeout.main
```

The tuple tests and the tests on `fdb.Sys.Memory` need no cluster. `nix develop .#fdb73` and
`nix develop .#fdb71` give the same shell over FoundationDB 7.3 or 7.1; start the cluster in a
fresh directory (`scripts/start-fdb.sh .fdb71`), since a data directory belongs to one release.

### Sanitizers

CI runs the C layer under AddressSanitizer and UndefinedBehaviorSanitizer, and also runs on macOS
(Apple silicon). To do the same locally, against the cluster above:

```sh
scripts/sanitizer_check.sh   # sanitizers/stress.c: threads, watches, cancelled waits, exit with and without stop
ASAN_OPTIONS=malloc_context_size=255 LSAN_OPTIONS=suppressions=$PWD/sanitizers/lsan.supp \
  blood test fdb directory recipes --asan
blood test fdb directory recipes --ubsan
```

`sanitizers/lsan.supp` only suppresses leaks that belong to libfdb_c's network thread and to the
Blood runtime. ThreadSanitizer is not run, because libfdb_c is not instrumented and every handoff
through its network thread then shows up as a race.

## Simulation

The client also runs inside FoundationDB's deterministic simulator, under network partitions,
machine reboots and rollbacks, from a seed. `fdbserver -r simulation` loads a workload library
through its C workload interface (`useCAPI = true`); `sims/` is such a library, built with
`blood build sims --emit cdylib`. In the dev shell:

```sh
scripts/sim.sh                 # every test file of sims/test_files, seeds 1 to 3
scripts/sim.sh 10 sims/test_files/increment_faults.toml
SIM_SEED_BASE=100 scripts/sim.sh 20
scripts/sim_refusal_check.sh   # a workload that uses threads, files or the host clock does not compile
```

A failed run prints the directory that keeps its output and traces, and the command that
replays it. `scripts/sim.sh` also runs the first seed of each file twice and compares the
unseeds: a run is a function of its seed.

The workloads:

- `Increment`: every client increments a shared counter with a read-modify-write in
  `Database.run`, and writes a marker key in the same transaction so that a commit retried
  after `commit_unknown_result` (1021) does not count twice. The check finds the counter equal
  to the number of increments, exactly. Without the marker the simulator finds the double count
  on most seeds of `increment_faults.toml`.
- `Directory`: the clients create directories at the same time, in a shared parent and in
  their own. The check opens each again and finds the prefix it got, and no prefix inside
  another (the allocator never gave one out twice).
- `Trap` (`test_files/must_fail/`): a stage that traps while the others wait must fail the test
  without crashing the simulator.

How it works: Blood has no async, and the simulator runs every client on its one thread, which
nothing may block. So `fdb.sim` runs each stage (setup, start, check) on a stack of its own, a
ucontext coroutine in `sim/c/fdb_sim.c`. In the simulator the client's C layer (`fdb_blood.c`,
"Inside FoundationDB's simulator") boots without a network thread, gives the stage's database
to `Database.open_default()`, and turns every wait into a switch back to the simulator; the
future's callback switches into the stage again. Blood's runtime keeps per-thread state (trap
handlers, arenas) in thread-local storage, so each stage gets its own copy of the library's TLS
block, swapped on every switch. A stage provides `fdb.sim.Simulation`, whose `std.sys.Clock`
and `std.sys.Random` are the simulator's and which has no file system, network, process or task
pool: a workload that reaches for one does not compile.

To write a workload, see the documentation at the top of `sim/sim.blood`. fdbserver and the
libfdb_c that the workload loads must come from the same build, 7.4.6 or newer (the dev shell's
are both 7.4.11). FoundationDB 8.0.1 crashes with any external workload
([apple/foundationdb#14791](https://github.com/apple/foundationdb/issues/14791)).

## Bindingtester

The client is checked against FoundationDB's
[bindingtester](https://github.com/apple/foundationdb/tree/main/bindings/bindingtester), which
runs random instruction streams through the Blood tester (`bindingtester/`) and compares the
results with the Python bindings. A round runs every test of the harness: `tuple`, `api` (alone
and with up to ten machines at once; both also at an older API version), `directory` (with and
without the snapshot variants of its reads, and with up to ten machines at once) and
`directory_hca` (up to ten machines creating directories at once). With the cluster running:

```sh
scripts/setup_bindingtester.sh   # builds the tester, pins the harness, makes a Python venv
scripts/run_bindingtester.sh 10  # the regression seeds, then 10 random rounds
```

As in the Python tester, `GET`, `COMMIT`, `ON_ERROR` and `GET_VERSIONSTAMP` push a future that
is waited for only when its item is popped, so several reads are in flight at once and an error
shows up where the value is used. `TUPLE_SORT` sorts with `fdb.tuple.compare`, and `UNIT_TESTS`
runs every unit test of the Python tester but the tenant ones, `test_locality` included.

Every run starts with the seeds of `bindingtester/regression_seeds.txt`. The comment at the top
of `scripts/run_bindingtester.sh` lists its settings: a base seed, a time budget, a failure
limit, the tests of a round, and a directory that keeps the output and client traces of failed
runs. A failure prints the command that replays it; pass the same arguments to
`scripts/bisect_bindingtester.sh` to shrink it to its smallest failing test.

CI runs two rounds on every push. The `Correctness` workflow runs a few hundred rounds every
night, on pull requests labelled `correctness`, and by hand, and uploads the logs of the runs
that failed.

## Roadmap

See [the roadmap issue](https://github.com/PierreZ/blood-foundationdb/issues/10).
