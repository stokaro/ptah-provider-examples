#!/usr/bin/env python3
"""Run the same live conformance and Ptah checks for any example executable."""

import argparse
import base64
from contextlib import suppress
import hashlib
import json
import os
from pathlib import Path
import re
import select
import socket
import ssl
import sqlite3
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parent
REQUIRED_CHECKS = {
    "bootstrap.start", "description.identity", "handshake.other-major", "handshake.host-features",
    "calls.analyze-example-ddl", "calls.refuse-unsupported-sql", "live.open", "live.close",
    "live.sessions", "live.restart", "live.inspect", "live.locks", "live.changes.round-trip-table", "live.refused",
}
LANGUAGES = ("python", "csharp", "cpp", "rust", "typescript")


def run(command, cwd, environment=None):
    return subprocess.run(command, cwd=cwd, env=environment, check=True, text=True, capture_output=True, timeout=180)


def database_url(path):
    return "polyglot" + path.as_uri()[4:]


def inspect(ptah, manifest, address, cwd):
    response = run([ptah, "schema", "inspect", "--provider-config", manifest,
                    "--db-url", address, "--format", "json"], cwd)
    return json.loads(response.stdout)


def check_bootstrap(executable, workspace):
    # A sentinel process lets the harness exercise parent death and observe
    # shutdown independently of the conformance host's normal cleanup.
    host_cert = workspace / "host.crt"
    run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:secp521r1",
         "-sha512", "-nodes", "-days", "1", "-subj", "/CN=localhost",
         "-keyout", workspace / "host.key", "-out", host_cert], workspace)
    with subprocess.Popen([sys.executable, "-c", "import sys; sys.stdin.buffer.read()"], stdin=subprocess.PIPE) as parent:
        environment = dict(os.environ, PTAH_PROVIDER_BOOTSTRAP="ptah-provider-experimental-1",
                           PTAH_PROVIDER_PARENT_PID=str(parent.pid), PLUGIN_CLIENT_CERT=host_cert.read_text())
        with (workspace / "bootstrap.stderr").open("w+b") as stderr:
            provider = subprocess.Popen([executable], env=environment, cwd=workspace, stdout=subprocess.PIPE, stderr=stderr)
            try:
                if not select.select([provider.stdout], [], [], 20)[0]:
                    raise RuntimeError("no authenticated bootstrap line arrived")
                line = provider.stdout.readline()
                match = re.fullmatch(rb"1\|1\|tcp\|127\.0\.0\.1:([1-9][0-9]*)\|grpc\|([a-zA-Z0-9+/]+)\r?\n", line)
                if match is None:
                    raise RuntimeError("the provider printed an invalid bootstrap line")
                port = int(match[1])
                certificate = base64.b64decode(match[2] + b"=" * (-len(match[2]) % 4), validate=True)
                tls = ssl.create_default_context(cadata=ssl.DER_cert_to_PEM_cert(certificate))
                tls.set_alpn_protocols(["h2"])
                # At TLS 1.3 the client can finish its part of the handshake
                # before receiving the server's rejection of the missing cert.
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=5) as raw:
                        with tls.wrap_socket(raw, server_hostname="localhost") as connection:
                            connection.sendall(b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n")
                            if connection.recv(1):
                                raise RuntimeError("the provider served a connection without a client certificate")
                except (ssl.SSLError, ConnectionResetError, BrokenPipeError):
                    pass
                if provider.poll() is not None:
                    raise RuntimeError("the provider stopped before its parent")
                parent.stdin.close()
                parent.wait(timeout=5)
                trailing_output, _ = provider.communicate(timeout=10)
                if trailing_output or provider.returncode != 0:
                    raise RuntimeError("the provider emitted extra stdout or failed to stop cleanly when its parent died")
            finally:
                parent.stdin.close()
                parent.wait(timeout=5)
                if provider.poll() is None:
                    try:
                        provider.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        with suppress(PermissionError, ProcessLookupError):
                            provider.kill()
                            provider.wait(timeout=5)
                provider.stdout.close()


def verify(options):
    executable = options.executable.resolve(strict=True)
    provider = f"github.com/stokaro/ptah-provider-examples/{options.language}"
    with executable.open("rb") as binary:
        digest = hashlib.file_digest(binary, "sha256").hexdigest()

    with tempfile.TemporaryDirectory(prefix="ptah-example-") as temp:
        workspace = Path(temp)
        # A provider must never offer a stream or print a handshake without the host's authentication.
        standalone = subprocess.run([executable], env={}, cwd=workspace, capture_output=True, timeout=15)
        if standalone.returncode == 0 or standalone.stdout:
            raise RuntimeError("the provider accepted an unauthenticated bootstrap")
        check_bootstrap(executable, workspace)

        conformance_env = dict(os.environ, PTAH_CONFORMANCE_ADDRESS=database_url(workspace / "conformance.db"))
        conformance = run([
            options.conformance, "-executable", executable, "-provider-id", provider, "-engine", "polyglot",
            "-sha256", digest, "-fixtures", ROOT / "fixtures.json", "-json",
        ], workspace, conformance_env)
        print(conformance.stdout, end="")
        checks = json.loads(conformance.stdout)["results"]
        passed = {check["id"] for check in checks if check["status"] == "passed"}
        missing = REQUIRED_CHECKS - passed
        if missing:
            raise RuntimeError("required conformance checks did not pass: " + ", ".join(sorted(missing)))

        manifest = workspace / "providers.json"
        entry = {"executable": str(executable), "sha256": digest, "provider_id": provider,
                 "engines": [{"id": "polyglot", "aliases": []}]}
        if options.unpinned:
            del entry["sha256"]
        manifest.write_text(json.dumps({"format_version": 2, "providers": [entry]}), encoding="utf-8")
        command = [options.ptah, "providers", "check", "--provider-config", manifest,
                   "--provider-engine", "polyglot", "--json"]
        checked = run(command, workspace)
        report = json.loads(checked.stdout)
        if report["status"] != "compatible":
            raise RuntimeError("Ptah did not confirm provider compatibility")
        if options.unpinned and (report.get("pin_status") != "unpinned" or checked.stderr.count("starting unpinned provider") != 1):
            raise RuntimeError("Ptah did not record and warn about the missing pin")

        database = workspace / "round-trip.db"
        address = database_url(database)
        if '"notes"' in json.dumps(inspect(options.ptah, manifest, address, workspace)):
            raise RuntimeError("the fresh database was not empty")
        plan = workspace / "change.plan.json"
        plan_command = [options.ptah, "schema", "plan", "--provider-config", manifest,
                        "--db-url", address, "--schema-file", ROOT / "schema.yaml", "--json"]
        planned = run(plan_command + ["--output", plan], workspace)
        if json.loads(planned.stdout)["outcome"] != "changes":
            raise RuntimeError("Ptah did not plan the requested table")
        applied = run([options.ptah, "schema", "apply", "--provider-config", manifest,
                       "--db-url", address, "--plan", plan, "--tx-mode", "none", "--auto-approve", "--json"], workspace)
        if json.loads(applied.stdout)["outcome"] != "applied":
            raise RuntimeError("Ptah did not report applying the plan")
        if '"notes"' not in json.dumps(inspect(options.ptah, manifest, address, workspace)):
            raise RuntimeError("Ptah did not inspect the applied table")
        with sqlite3.connect(database) as direct:
            columns = [(row[1], row[2]) for row in direct.execute('PRAGMA table_info("notes")')]
        if columns != [("id", "INTEGER"), ("body", "TEXT")]:
            raise RuntimeError("the provider did not persist the expected SQLite schema")
        replanned = run(plan_command + ["--dry-run"], workspace)
        if json.loads(replanned.stdout)["outcome"] != "no-changes":
            raise RuntimeError("the applied schema did not round-trip")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("language", choices=LANGUAGES)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--ptah", type=Path, required=True)
    parser.add_argument("--conformance", type=Path, required=True)
    parser.add_argument("--unpinned", action="store_true", help="exercise a Ptah build that accepts an omitted manifest pin")
    options = parser.parse_args()
    options.ptah = options.ptah.resolve(strict=True)
    options.conformance = options.conformance.resolve(strict=True)
    try:
        verify(options)
    except subprocess.CalledProcessError as error:
        print(error.stdout, end="")
        print(error.stderr, end="")
        parser.exit(error.returncode, "A provider check failed.\n")
    print(f"{options.language}: conformance and Ptah inspect, plan, apply, and replan passed")


if __name__ == "__main__":
    main()
