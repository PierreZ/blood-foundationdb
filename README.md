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

## Roadmap

See [the roadmap issue](https://github.com/PierreZ/blood-foundationdb/issues/10).
