# Ptah provider examples

Each example implements the same file-backed `polyglot` engine. Choose one
example per manifest. They all claim the same scheme and use the same SQLite
schema, so you can switch implementations by changing the manifest.

| Example | What the build produces |
| --- | --- |
| [Python](python/) | PyInstaller executable with CPython and its dependencies |
| [C#](csharp/) | .NET self-contained single-file application |
| [C++](cpp/) | Native executable using gRPC, OpenSSL, and SQLite |
| [Rust](rust/) | Native executable using Tonic, OpenSSL, and bundled SQLite |
| [TypeScript](typescript/) | Node.js single executable application |

The provider contract minimum is **26.0**. The shared definitions are from
[provider SDK v0.50.0](https://github.com/stokaro/ptah/tree/provider-sdk/v0.50.0/provider-sdk),
which speaks contract **26.6**. Each build generates bindings from [the pinned
protocol files](proto/README.md).

The examples create and drop plain tables with `INTEGER`, `TEXT`, `REAL`, and
`BLOB` columns. A table can have one `INTEGER NOT NULL` primary key.
Identifiers use ASCII letters, digits, or underscores and start with a letter
or underscore. The examples inspect the tables they create, report a catalog
outside that grammar as unsupported, and use SQLite lock files to exclude
other participating writers. Use an empty disposable file.

The repository distributes source under the [MIT license](LICENSE). See the
[protocol notes](proto/README.md) for licenses of the shared definitions.

## Run the same checks as CI

Install Ptah v0.42.1 from its [release page](https://github.com/stokaro/ptah/releases/tag/v0.42.1).
Verify the archive against the published checksums before extracting it. Build
an example from its README and install the conformance runner with Go:

```bash
go install ptah.run/provider-sdk/cmd/ptah-provider-conformance@v0.50.0
```

With Ptah and the conformance runner on `PATH`, test the Python example as
follows. Pass the corresponding language and executable path for another
example. The harness requires Python 3.13 and the `openssl` command.

```bash
python3 check.py python build/python/ptah-provider-python \
  --ptah "$(command -v ptah)" \
  --conformance "$(command -v ptah-provider-conformance)"
```

The check exercises authentication, parent exit, protocol negotiation, SQL
analysis, lock contention, and refusal outcomes. It then uses Ptah to check
the provider, inspect a fresh database, plan and apply [the one-table
schema](schema.yaml), read the table through Ptah and SQLite, and confirm the
next plan is empty. The CI matrix builds and tests each example separately on
Ubuntu against the same pinned Ptah and conformance versions.

## Use an unpinned development build

In a Ptah build that accepts an optional manifest checksum, omit the
`sha256` key to let Ptah run the file at the absolute manifest path after
each rebuild. `ptah providers list` and `ptah providers check` identify it as
unpinned. Ptah warns on standard error when it starts the executable. Anyone
who can replace the file can change what runs. Keep the checksum on shared
machines and in CI. Ptah v0.42.1 requires the checksum.
