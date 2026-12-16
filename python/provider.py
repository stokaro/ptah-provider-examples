"""The example's SQLite catalog, SQL rendering, execution and locks."""

from dataclasses import dataclass, field
import hashlib
import os
from pathlib import Path
import re
import sqlite3
from threading import RLock
import unicodedata
from urllib.parse import unquote, urlsplit
from uuid import uuid4

from grpclib.const import Status
import provider_pb2 as pb


ENGINE = "polyglot"
PROVIDER_ID = "github.com/stokaro/ptah-provider-examples/python"
REVISION = 26
LOCKS = "sessions.locks"
FEATURES = ("schema.inspect", "schema.render", "units.execute", "sql.analyze", LOCKS)
IDENTIFIER = r'"[A-Za-z_][A-Za-z_0-9]*"'
COLUMN = IDENTIFIER + r" (?:INTEGER NOT NULL PRIMARY KEY|(?:INTEGER|TEXT|REAL|BLOB)(?: NOT NULL)?)"
STATEMENT = re.compile(
    rf"(?:CREATE TABLE {IDENTIFIER} \({COLUMN}(?:, {COLUMN})*\)|DROP TABLE {IDENTIFIER});?",
    re.ASCII | re.IGNORECASE,
)
TOKEN = re.compile(rb'"[A-Za-z_][A-Za-z_0-9]*"|[A-Za-z_][A-Za-z_0-9]*|[(),]')


def identifiers():
    return pb.IdentifierRules(
        table_names=pb.IdentifierRules.ASCII_CASE_INSENSITIVE,
        column_names=pb.IdentifierRules.ASCII_CASE_INSENSITIVE,
        index_names=pb.IdentifierRules.ASCII_CASE_INSENSITIVE,
        index_namespace=pb.IdentifierRules.SCHEMA,
    )


def quote(name):
    value = f'"{name}"'
    if not re.fullmatch(IDENTIFIER, value):
        raise ValueError("a name must use ASCII letters, digits, or underscores")
    return value


def column_definition(column):
    kind = column.type.upper()
    if kind not in {"INTEGER", "TEXT", "REAL", "BLOB"} or column.HasField("default_expression") or column.facets:
        raise ValueError("unsupported column type, default or facet")
    if column.primary_key and (kind != "INTEGER" or column.nullable):
        raise ValueError("a primary key must be an INTEGER NOT NULL column")
    definition = f"{quote(column.name)} {kind}"
    if not column.nullable:
        definition += " NOT NULL"
    if column.primary_key:
        definition += " PRIMARY KEY"
    return definition


def create_table(name, columns):
    if not columns or sum(column.primary_key for column in columns) > 1:
        raise ValueError("a table needs columns and can have at most one primary key column")
    return f"CREATE TABLE {quote(name)} ({', '.join(map(column_definition, columns))});"


def database_path(address):
    url = urlsplit(address)
    if url.scheme != ENGINE or url.netloc or url.query or url.fragment:
        raise ValueError("the address must name an absolute polyglot database file")
    path = unquote(url.path, errors="strict")
    if os.name == "nt" and len(path) >= 3 and path[0] == "/" and path[2] == ":":
        path = path[1:]
    if not Path(path).is_absolute():
        raise ValueError("the address must name an absolute polyglot database file")
    return os.path.realpath(path)


def connect(path):
    return sqlite3.connect(path, isolation_level=None, timeout=0, check_same_thread=False)


def analyze(source):
    data = source.encode("utf-8")
    result = pb.SQLFile()
    start = 0
    while start < len(data):
        while start < len(data) and data[start] in b" \t\r\n":
            start += 1
        if start == len(data):
            break
        end = data.find(b";", start)
        end = len(data) if end < 0 else end + 1
        fragment = data[start:end].decode("utf-8").rstrip(" \t\r\n")
        if not STATEMENT.fullmatch(fragment):
            raise ValueError("the example analyzes only its CREATE TABLE and DROP TABLE grammar")
        words = [token.group().decode("ascii") for token in TOKEN.finditer(fragment.encode("utf-8"))]
        canonical = [word if word.startswith('"') else word.upper() for word in words]
        result.statements.append(pb.SQLStatement(
            start=start, end=start + len(fragment), line=1 + data.count(b"\n", 0, start),
            words=canonical, source_words=words, canonical=" ".join(canonical), safety=pb.SQLStatement.COMMON_DDL,
        ))
        start = end
    return result


@dataclass
class Lock:
    name: str
    outcome: int = pb.LockResult.NOT_ACQUIRED
    db: sqlite3.Connection | None = None

    def close(self):
        if self.db is not None:
            self.db.close()
            self.db = None


@dataclass
class Session:
    path: str
    db: sqlite3.Connection
    locks: dict[str, Lock] = field(default_factory=dict)
    lost: bool = False

    def close(self):
        for lock in self.locks.values():
            lock.close()
        self.db.close()

    def check_locks(self):
        for lock in self.locks.values():
            if lock.outcome == pb.LockResult.ACQUIRED and (lock.db is None or not lock.db.in_transaction):
                lock.outcome = pb.LockResult.LOST
                self.lost = True


class Provider:
    def __init__(self):
        self.sessions = {}
        self.guard = RLock()

    def Describe(self, request, context):
        if request.revision != REVISION or any(feature not in FEATURES for feature in request.required_features):
            context.abort(Status.FAILED_PRECONDITION, "the requested provider contract is unsupported")
        if request.HasField("host_contract") and request.host_contract.major != REVISION:
            context.abort(Status.FAILED_PRECONDITION, "the host contract major is unsupported")
        host_features = request.host_features
        if len(set(host_features)) != len(host_features) or any(
            not feature or any(c.isspace() or unicodedata.category(c) == "Cc" for c in feature)
            for feature in host_features
        ):
            context.abort(Status.INVALID_ARGUMENT, "invalid or repeated host feature")
        return pb.Description(
            revision=REVISION, provider_id=PROVIDER_ID, version="0.1.0", semantic_identity="polyglot-1",
            features=FEATURES, engines=[pb.Engine(
                id=ENGINE, default_schema="main", identifiers=identifiers(),
                features=["schema.common-table-identity.v1", LOCKS],
            )],
        )

    def Open(self, request, context):
        if request.engine != ENGINE:
            context.abort(Status.INVALID_ARGUMENT, "unknown engine")
        try:
            path = database_path(request.address)
            db = connect(path)
        except (ValueError, sqlite3.Error):
            context.abort(Status.INVALID_ARGUMENT, "the SQLite file could not be opened")
        session_id = uuid4().hex
        with self.guard:
            self.sessions[session_id] = Session(path, db)
        return pb.Session(id=session_id, engine=ENGINE, database=path, default_schema="main",
                          server_version=sqlite3.sqlite_version, identifiers=identifiers())

    def Close(self, request, context):
        with self.guard:
            session = self.sessions.pop(request.session_id, None)
            if session is not None:
                session.close()
        return pb.Empty()

    def close_all(self):
        with self.guard:
            for session in self.sessions.values():
                session.close()
            self.sessions.clear()

    def session(self, session_id, context):
        if session_id not in self.sessions:
            context.abort(Status.NOT_FOUND, "the session is closed or unknown")
        return self.sessions[session_id]

    def Inspect(self, request, context):
        with self.guard:
            session = self.session(request.session_id, context)
            if any(schema != "main" for schema in request.schemas):
                context.abort(Status.INVALID_ARGUMENT, "only the main schema is supported")
            try:
                return self.snapshot(session, request.schemas)
            except (ValueError, sqlite3.Error):
                context.abort(Status.FAILED_PRECONDITION, "the catalog exceeds the example's schema grammar")

    def snapshot(self, session, schemas):
        snapshot = pb.Schema(complete=True, engine=ENGINE, coverage=pb.ModelCoverage(representation=pb.ValueInput.OBSERVED))
        for kind, name, stored in session.db.execute(
            "SELECT type, name, sql FROM sqlite_schema WHERE substr(name, 1, 7) <> 'sqlite_' ORDER BY name"
        ):
            if kind != "table":
                raise ValueError("unsupported catalog object")
            columns = [pb.Column(name=name, type=kind, nullable=not required and not primary, primary_key=bool(primary))
                       for name, kind, required, primary in session.db.execute(
                           'SELECT name, type, "notnull", pk FROM pragma_table_info(?) ORDER BY cid', (name,)
                       )]
            if create_table(name, columns).rstrip(";") != stored:
                raise ValueError("the stored table has unsupported syntax")
            reference = pb.Reference(engine=ENGINE, database=session.path, kind="table", name=name, display_name=name)
            table = snapshot.tables.add(identity=reference, columns=columns, normalized_identity=reference)
            table.normalized_identity.name = name.lower()
        for selector in schemas:
            scope = snapshot.scope_bindings.add(selector=selector)
            scope.namespaces.add(database=pb.NamespaceComponent(source=session.path, normalized=session.path),
                                 schema=pb.NamespaceComponent(), catalog=pb.NamespaceComponent())
        return snapshot

    def Render(self, request, context):
        if request.engine != ENGINE:
            context.abort(Status.INVALID_ARGUMENT, "unknown engine")
        try:
            units = [self.render_change(change) for change in request.changes]
        except ValueError:
            context.abort(Status.INVALID_ARGUMENT, "only plain table creation and removal are supported")
        return pb.RenderResult(complete=True, units=units)

    def render_change(self, change):
        target = change.object
        if target.schema or target.kind != "table":
            raise ValueError("the example renders an unqualified table")
        operation = change.WhichOneof("operation")
        if operation == "create_table" and not change.create_table.facets:
            sql = create_table(target.name, change.create_table.columns)
        elif operation == "drop_table":
            sql = f"DROP TABLE {quote(target.name)};"
        else:
            raise ValueError("unsupported table operation")
        return pb.Unit(change_id=change.id, sql=sql)

    def AnalyzeSQL(self, request, context):
        if request.engine != ENGINE:
            context.abort(Status.INVALID_ARGUMENT, "unknown engine")
        try:
            return pb.SQLAnalysis(complete=True, files=[analyze(source) for source in request.sources])
        except ValueError:
            context.abort(Status.INVALID_ARGUMENT, "SQL falls outside the example's table grammar")

    def Execute(self, request, context):
        with self.guard:
            session = self.session(request.session_id, context)
            session.check_locks()
            if session.lost or request.transaction_id:
                return pb.Execution(outcome=pb.Execution.NOT_STARTED)
            applied = 0
            try:
                for unit in request.units:
                    if not STATEMENT.fullmatch(unit.sql):
                        raise ValueError("unsupported SQL unit")
                    session.db.execute(unit.sql)
                    applied += 1
            except (ValueError, sqlite3.Error):
                outcome = pb.Execution.PARTIAL if applied else pb.Execution.NOT_APPLIED
                return pb.Execution(outcome=outcome, applied_count=applied)
            return pb.Execution(outcome=pb.Execution.APPLIED, applied_count=applied)

    def lock_state(self, request, context):
        session = self.session(request.scope.session_id, context)
        lock_id, name = request.scope.lock_id, request.scope.name
        if not lock_id or not name:
            context.abort(Status.INVALID_ARGUMENT, "a lock ID and name are required")
        fresh = lock_id not in session.locks
        record = session.locks.setdefault(lock_id, Lock(name))
        if record.name != name:
            context.abort(Status.INVALID_ARGUMENT, "the lock ID already has a name")
        session.check_locks()
        return session, record, fresh

    def TryLock(self, request, context):
        with self.guard:
            session, record, fresh = self.lock_state(request, context)
            if fresh and not session.lost:
                key = hashlib.sha256(record.name.encode("utf-8")).hexdigest()
                try:
                    record.db = connect(session.path + ".lock-" + key)
                    record.db.execute("BEGIN IMMEDIATE")
                    record.outcome = pb.LockResult.ACQUIRED
                except sqlite3.Error as err:
                    record.close()
                    if err.sqlite_errorcode & 255 != sqlite3.SQLITE_BUSY:
                        context.abort(Status.UNAVAILABLE, "the lock file could not be used")
                    record.outcome = pb.LockResult.BUSY
            outcome = pb.LockResult.LOST if session.lost else record.outcome
            return pb.LockResult(scope=request.scope, request_id=request.request_id, outcome=outcome)

    def CheckLock(self, request, context):
        with self.guard:
            session, record, _ = self.lock_state(request, context)
            outcome = pb.LockResult.NOT_ACQUIRED if record.outcome == pb.LockResult.BUSY else record.outcome
            if session.lost:
                outcome = pb.LockResult.LOST
            return pb.LockResult(scope=request.scope, request_id=request.request_id, outcome=outcome)

    def ReleaseLock(self, request, context):
        with self.guard:
            _, record, _ = self.lock_state(request, context)
            record.close()
            if record.outcome == pb.LockResult.ACQUIRED:
                record.outcome = pb.LockResult.RELEASED
            elif record.outcome == pb.LockResult.BUSY:
                record.outcome = pb.LockResult.NOT_ACQUIRED
            return pb.LockResult(scope=request.scope, request_id=request.request_id, outcome=record.outcome)
