import { createHash, randomUUID } from "node:crypto";
import { realpathSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { DatabaseSync } from "node:sqlite";
import * as grpc from "@grpc/grpc-js";

const engine = "polyglot";
const provider_id = "github.com/stokaro/ptah-provider-examples/typescript";
const locks = "sessions.locks";
const features = ["schema.inspect", "schema.render", "units.execute", "sql.analyze", locks];
// The bundled file descriptor preserves the field names from provider.proto.
const identifiers = {
  table_names: "ASCII_CASE_INSENSITIVE", column_names: "ASCII_CASE_INSENSITIVE",
  index_names: "ASCII_CASE_INSENSITIVE", index_namespace: "SCHEMA",
};
const identifier = '"[A-Za-z_][A-Za-z_0-9]*"';
const column = `${identifier} (?:INTEGER NOT NULL PRIMARY KEY|(?:INTEGER|TEXT|REAL|BLOB)(?: NOT NULL)?)`;
const ddl = new RegExp(`^(?:CREATE TABLE ${identifier} \\(${column}(?:, ${column})*\\)|DROP TABLE ${identifier});?$`, "i");

type Column = { name: string; type: string; nullable?: boolean; primary_key?: boolean; default_expression?: string; facets?: object[] };
type Change = { id: string; object: {name: string; kind: string; schema?: string}; drop_table?: object; create_table?: { columns: Column[]; facets?: object[] } };
type Unit = { change_id: string; sql?: string };
type SessionID = { session_id: string };
type LockRequest = { request_id: string; scope: SessionID & { lock_id: string; name: string } };
type Lock = { name: string; outcome: string; database?: DatabaseSync };
type Session = { path: string; database: DatabaseSync; locks: Map<string, Lock>; lost: boolean };

class Refusal extends Error {
  constructor(message: string, readonly status: grpc.status = grpc.status.INVALID_ARGUMENT) { super(message); }
}

export function unary<T>(operation: (request: T) => object): grpc.handleUnaryCall<T, object> {
  return ({ request }, reply) => {
    try {
      reply(null, operation(request));
    } catch (error) {
      const refusal = error instanceof Refusal ? error : new Refusal("the SQLite operation failed", grpc.status.INTERNAL);
      reply({ code: refusal.status, message: refusal.message });
    }
  };
}

function quote(name: string) {
  const quoted = `"${name}"`;
  if (!new RegExp(`^${identifier}$`).test(quoted)) throw new Refusal("unsupported identifier");
  return quoted;
}

function defineColumn(value: Column) {
  const type = value.type.toUpperCase();
  if (!["INTEGER", "TEXT", "REAL", "BLOB"].includes(type) || value.default_expression !== undefined || value.facets?.length) {
    throw new Refusal("unsupported column type, default or facet");
  }
  if (value.primary_key && (type !== "INTEGER" || value.nullable)) {
    throw new Refusal("a primary key must be an INTEGER NOT NULL column");
  }
  return `${quote(value.name)} ${type}${value.nullable ? "" : " NOT NULL"}${value.primary_key ? " PRIMARY KEY" : ""}`;
}

function createTable(name: string, columns: Column[]) {
  if (!columns?.length || columns.filter(value => value.primary_key).length > 1) {
    throw new Refusal("a table needs columns and can have at most one primary key column");
  }
  return `CREATE TABLE ${quote(name)} (${columns.map(defineColumn).join(", ")});`;
}

function analyze(source: string) {
  const statements = [];
  const data = Buffer.from(source);
  for (let start = 0; start < data.length;) {
    while (start < data.length && [32, 9, 13, 10].includes(data[start])) start++;
    if (start === data.length) break;
    const semicolon = data.indexOf(59, start);
    const stop = semicolon < 0 ? data.length : semicolon + 1;
    const statement = data.subarray(start, stop).toString().replace(/[ \t\r\n]+$/, "");
    if (!ddl.test(statement)) throw new Refusal("SQL falls outside the example's table grammar");
    const source_words = statement.match(/"[A-Za-z_][A-Za-z_0-9]*"|[A-Za-z_][A-Za-z_0-9]*|[(),]/g) ?? [];
    const words = source_words.map(word => word.startsWith('"') ? word : word.toUpperCase());
    statements.push({ start, end: start + statement.length, line: data.subarray(0, start).toString().split("\n").length,
      source_words, words, canonical: words.join(" "), safety: "COMMON_DDL" });
    start = stop;
  }
  return { statements };
}

function openFile(path: string) {
  const database = new DatabaseSync(path);
  database.exec("PRAGMA busy_timeout = 0");
  return database;
}

function closeLock(lock: Lock) {
  lock.database?.close();
  delete lock.database;
}

function checkLocks(session: Session) {
  for (const lock of session.locks.values()) {
    if (lock.outcome === "ACQUIRED" && !lock.database?.isTransaction) {
      lock.outcome = "LOST";
      session.lost = true;
    }
  }
}

export class Provider {
  private sessions = new Map<string, Session>();

  handlers(): grpc.UntypedServiceImplementation {
    return {
      Describe: unary((request: { revision: number; required_features?: string[]; host_contract?: {major?: number}; host_features?: string[] }) => {
        if (request.revision !== 26 || request.required_features?.some(feature => !features.includes(feature))) {
          throw new Refusal("the requested provider contract is unsupported", grpc.status.FAILED_PRECONDITION);
        }
        if (request.host_contract && request.host_contract.major !== 26) {
          throw new Refusal("the host contract major is unsupported", grpc.status.FAILED_PRECONDITION);
        }
        const host_features = request.host_features ?? [];
        if (new Set(host_features).size !== host_features.length ||
            host_features.some(feature => !feature || /[\p{White_Space}\p{Cc}]/u.test(feature))) {
          throw new Refusal("invalid or repeated host feature");
        }
        return { revision: 26, provider_id, version: "0.1.0", semantic_identity: "polyglot-1", features,
          engines: [{ id: engine, default_schema: "main", identifiers, features: ["schema.common-table-identity.v1", locks] }] };
      }),
      Open: unary((request: { engine: string; address: string }) => this.open(request)),
      Close: unary(({ session_id }: SessionID) => { this.close(session_id); return {}; }),
      Inspect: unary((request: SessionID & { schemas?: string[] }) => this.inspect(request)),
      Render: unary((request: { engine: string; changes?: Change[] }) => this.render(request)),
      AnalyzeSQL: unary((request: { engine: string; sources?: string[] }) => {
        if (request.engine !== engine) throw new Refusal("unknown engine");
        return { complete: true, files: (request.sources ?? []).map(analyze) };
      }),
      Execute: unary((request: SessionID & { units?: Unit[]; transaction_id?: string }) => this.execute(request)),
      TryLock: unary((request: LockRequest) => this.tryLock(request)),
      CheckLock: unary((request: LockRequest) => this.checkLock(request)),
      ReleaseLock: unary((request: LockRequest) => this.releaseLock(request)),
    };
  }

  private open(request: {engine: string; address: string}) {
    if (request.engine !== engine) throw new Refusal("unknown engine");
    const url = new URL(request.address);
    if (!url.pathname.startsWith("/") || url.protocol !== `${engine}:` || url.host || url.username || url.password || url.search || url.hash) {
      throw new Refusal("the address must name an absolute polyglot database file");
    }
    const path = fileURLToPath(`file:${url.pathname}`);
    const database = openFile(path);
    try {
      const actualPath = realpathSync(path);
      const server_version = database.prepare("SELECT sqlite_version() AS version").get()?.version;
      const id = randomUUID();
      this.sessions.set(id, { path: actualPath, database, locks: new Map(), lost: false });
      return { id, engine, database: actualPath, default_schema: "main", identifiers, server_version };
    } catch (error) {
      database.close();
      throw error;
    }
  }

  private close(id: string) {
    const session = this.sessions.get(id);
    if (!session) return;
    this.sessions.delete(id);
    for (const lock of session.locks.values()) closeLock(lock);
    session.database.close();
  }

  closeAll() { for (const id of this.sessions.keys()) this.close(id); }

  private session(id: string) {
    const session = this.sessions.get(id);
    if (!session) throw new Refusal("the session is closed or unknown", grpc.status.NOT_FOUND);
    return session;
  }

  private inspect(request: SessionID & { schemas?: string[] }) {
    const session = this.session(request.session_id);
    const schemas = request.schemas ?? [];
    if (schemas.some(schema => schema !== "main")) throw new Refusal("only the main schema is supported");
    const tables = session.database.prepare(
      "SELECT type, name, sql FROM sqlite_schema WHERE substr(name, 1, 7) <> 'sqlite_' ORDER BY name"
    ).all().map(row => {
      const name = String(row.name);
      if (row.type !== "table") throw new Refusal("unsupported catalog object", grpc.status.FAILED_PRECONDITION);
      const columns = session.database.prepare('SELECT name, type, "notnull", pk FROM pragma_table_info(?) ORDER BY cid')
        .all(name).map(row => ({ name: String(row.name), type: String(row.type), nullable: !row.notnull && !row.pk, primary_key: Boolean(row.pk) }));
      if (createTable(name, columns).slice(0, -1) !== row.sql) throw new Refusal("unsupported stored table");
      const identity = { engine, database: session.path, kind: "table", name, display_name: name };
      return { identity, normalized_identity: { ...identity, name: name.toLowerCase() }, columns };
    });
    return { complete: true, engine, tables, coverage: { representation: "OBSERVED" }, scope_bindings: schemas.map(selector => ({
      selector, namespaces: [{ database: { source: session.path, normalized: session.path }, schema: {}, catalog: {} }],
    })) };
  }

  private render(request: {engine: string; changes?: Change[]}) {
    if (request.engine !== engine) throw new Refusal("unknown engine");
    const units = (request.changes ?? []).map(change => {
      if (change.object.kind !== "table" || change.object.schema) throw new Refusal("expected an unqualified table");
      const name = change.object.name;
      if (change.create_table && !change.create_table.facets?.length) {
        return { change_id: change.id, sql: createTable(name, change.create_table.columns) };
      }
      if (change.drop_table) return { change_id: change.id, sql: `DROP TABLE ${quote(name)};` };
      throw new Refusal("only plain table creation and removal are supported");
    });
    return { complete: true, units };
  }

  private execute(request: SessionID & { units?: Unit[]; transaction_id?: string }) {
    const session = this.session(request.session_id);
    const units = request.units ?? [];
    checkLocks(session);
    if (session.lost || request.transaction_id) return { outcome: "NOT_STARTED" };
    let applied_count = 0;
    try {
      for (const unit of units) {
        if (!unit.sql || !ddl.test(unit.sql)) throw new Refusal("unsupported SQL unit");
        session.database.exec(unit.sql);
        applied_count++;
      }
      return { outcome: "APPLIED", applied_count };
    } catch {
      return { outcome: applied_count ? "PARTIAL" : "NOT_APPLIED", applied_count };
    }
  }

  private lockState(request: LockRequest) {
    const { session_id, lock_id, name } = request.scope;
    const session = this.session(session_id);
    if (!lock_id || !name) throw new Refusal("a lock ID and name are required");
    const previous = session.locks.get(lock_id);
    if (previous && previous.name !== name) throw new Refusal("the lock ID already has a name");
    const lock = previous ?? { name, outcome: "NOT_ACQUIRED" };
    session.locks.set(lock_id, lock);
    checkLocks(session);
    return { session, lock, fresh: !previous };
  }

  private tryLock(request: LockRequest) {
    const { session, lock, fresh } = this.lockState(request);
    if (fresh && !session.lost) {
      const key = createHash("sha256").update(lock.name).digest("hex");
      try {
        lock.database = openFile(`${session.path}.lock-${key}`);
        lock.database.exec("BEGIN IMMEDIATE");
        lock.outcome = "ACQUIRED";
      } catch (error) {
        closeLock(lock);
        if ((Number((error as { errcode?: number }).errcode) & 255) !== 5) {
          throw new Refusal("the lock file could not be used", grpc.status.UNAVAILABLE);
        }
        lock.outcome = "BUSY";
      }
    }
    return { scope: request.scope, request_id: request.request_id, outcome: session.lost ? "LOST" : lock.outcome };
  }

  private checkLock(request: LockRequest) {
    const { session, lock } = this.lockState(request);
    const outcome = lock.outcome === "BUSY" ? "NOT_ACQUIRED" : lock.outcome;
    return { scope: request.scope, request_id: request.request_id, outcome: session.lost ? "LOST" : outcome };
  }

  private releaseLock(request: LockRequest) {
    const { lock } = this.lockState(request);
    closeLock(lock);
    if (lock.outcome === "ACQUIRED") lock.outcome = "RELEASED";
    if (lock.outcome === "BUSY") lock.outcome = "NOT_ACQUIRED";
    return { scope: request.scope, request_id: request.request_id, outcome: lock.outcome };
  }
}
