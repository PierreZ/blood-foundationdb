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

In the shell, `LIBRARY_PATH` and `LD_LIBRARY_PATH` (`DYLD_LIBRARY_PATH` on macOS) point at
`libfdb_c`, so Blood can link it and the programs it builds can load it.

## Layout

| Path | Package | What |
|---|---|---|
| `fdb/` | `fdb` | The client: `Database`, `Transaction`, futures, errors. Links `libfdb_c` through a small C layer (`fdb/c/fdb_blood.c`) that runs the network thread. |
| `tuple/` | `fdb.tuple` | The tuple layer and `Subspace`, in pure Blood. |
| `directory/` | `fdb.directory` | The directory layer, in progress: `DirectoryLayer` with `create_or_open`, `create`, `create_with_prefix`, `open`, `exists`, `list`, `move_directory`, `remove` and `remove_if_exists`, `DirectorySubspace`, and the high contention allocator that picks directory prefixes. |
| `recipes/` | `fdb.recipes` | The [design recipes](https://apple.github.io/foundationdb/design-recipes.html), in progress: blob, queue, priority queues, simple indexes, multimap, table, hierarchical documents (#45 tracks the rest). |
| `examples/` | `hello`, `counter`, `scan`, `blob`, `directories`, `queue`, `priority_queue`, `simple_index`, `multimap`, `table`, `documents` | Small programs that show the client. |

## A first program

```rust
pub fn main() -> u8 {
    provide { std.sys.SystemStdio, fdb.Sys, std.sys.Poll.Live } {
        let greeting = try { greet()? } catch { fdb.Error { code } => return 1 }
        std.sys.Stdio.write_out("$greeting\n") ?? ()
        fdb.stop() ?? ()
    }
    0
}

fn greet() -> str needs { fdb.Sys, std.sys.Poll } fails { fdb.Error } {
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
body that only writes.

`Database`, `Transaction` and futures are `linear`: the compiler makes sure every one of them is
closed, waited on or cancelled, on every path.

Waiting on a future parks the task on a file descriptor that the future's callback signals, so a
wait needs `std.sys.Poll` (`provide { std.sys.Poll.Live }` at the root). A task that is
cancelled while it waits, such as the loser of a `race`, cancels the FoundationDB operation and
fails with `operation_cancelled` (1101).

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
```

The tuple tests need no cluster.

## Roadmap

See [the roadmap issue](https://github.com/PierreZ/blood-foundationdb/issues/10).
