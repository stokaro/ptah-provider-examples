# TypeScript provider

Use Node.js 24.22.3 with npm, Protobuf's `protoc` and standard protobuf definitions, and Bash. macOS also needs `codesign` for the local executable. This example requires provider
contract 26.0. The [repository README](../README.md) lists its engine
and SQL scope.

## Build and pin the executable

Run these commands from the repository root. Add `ptah` from
[Ptah v0.42.1](https://github.com/stokaro/ptah/releases/tag/v0.42.1) to
`PATH` and use Python 3.13 to create the manifest.

```bash
typescript/build.sh
export EXAMPLE_EXE="$PWD/build/typescript/ptah-provider-typescript"
python3 - <<'MANIFEST'
import hashlib
import json
import os
from pathlib import Path

executable = Path(os.environ["EXAMPLE_EXE"]).resolve(strict=True)
with executable.open("rb") as binary:
    checksum = hashlib.file_digest(binary, "sha256").hexdigest()
print(checksum)
entry = {
    "executable": str(executable),
    "sha256": checksum,
    "provider_id": "github.com/stokaro/ptah-provider-examples/typescript",
    "engines": [{"id": "polyglot", "aliases": []}],
}
Path("build/providers-typescript.json").write_text(
    json.dumps({"format_version": 2, "providers": [entry]}, indent=2) + "\n",
    encoding="utf-8",
)
MANIFEST
```

The build bundles the TypeScript code, dependencies, and protocol descriptor, then embeds them in Node.js. The digest covers the complete Node SEA executable, including its runtime. Build on your target platform.

## Inspect and apply a schema

Use a fresh development database. The commands create its file and apply
[the example schema](../schema.yaml).

```bash
manifest="$PWD/build/providers-typescript.json"
db_url=$(python3 -c 'from pathlib import Path; import sys; print("polyglot" + Path(sys.argv[1]).as_uri()[4:])' "$PWD/build/typescript/round-trip.db")
ptah providers check --provider-config "$manifest" --provider-engine polyglot
ptah schema inspect --provider-config "$manifest" --db-url "$db_url" --format json
ptah schema plan --provider-config "$manifest" --db-url "$db_url" \
  --schema-file schema.yaml --output "build/typescript/notes.plan.json"
ptah schema apply --provider-config "$manifest" --db-url "$db_url" \
  --plan "build/typescript/notes.plan.json" --tx-mode none --auto-approve
ptah schema inspect --provider-config "$manifest" --db-url "$db_url" --format json
```

The first inspection has no tables in a fresh file. The last inspection
includes `notes` with its `id` and `body` columns.

For a Ptah build that accepts an optional manifest checksum, see
[unpinned development builds](../README.md#use-an-unpinned-development-build).
Use the checksum for the v0.42.1 round trip.
