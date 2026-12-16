use std::collections::{HashMap, HashSet};
use std::fmt::Write as _;
use std::path::{Path, PathBuf};
use std::sync::{LazyLock, Mutex, MutexGuard};
use std::time::Duration;

use openssl::sha::sha256;
use percent_encoding::percent_decode_str;
use regex::Regex;
use rusqlite::{Connection, Error, ErrorCode};
use tonic::{Request, Response, Status};
use uuid::Uuid;

use crate::protocol::{self as pb, execution, lock_result, provider_server::Provider};

const ENGINE: &str = "polyglot";
const REVISION: u32 = 26;
const LOCKS: &str = "sessions.locks";
const FEATURES: [&str; 5] = [
    "schema.inspect",
    "schema.render",
    "units.execute",
    "sql.analyze",
    LOCKS,
];

const NAME: &str = r#""[A-Za-z_][A-Za-z_0-9]*""#;
static IDENTIFIER: LazyLock<Regex> = LazyLock::new(|| Regex::new(&format!(r"\A{NAME}\z")).unwrap());
static STATEMENT: LazyLock<Regex> = LazyLock::new(|| {
    let column = format!(
        r"{NAME} (?:INTEGER NOT NULL PRIMARY KEY|(?:INTEGER|TEXT|REAL|BLOB)(?: NOT NULL)?)"
    );
    Regex::new(&format!(
        r"\A(?i-u:CREATE TABLE {NAME} \({column}(?:, {column})*\)|DROP TABLE {NAME});?\z"
    ))
    .unwrap()
});
static TOKEN: LazyLock<Regex> =
    LazyLock::new(|| Regex::new(&format!(r"{NAME}|[A-Za-z_][A-Za-z_0-9]*|[(),]")).unwrap());

#[derive(Default)]
pub struct SqliteProvider {
    sessions: Mutex<HashMap<String, DatabaseSession>>,
}

#[tonic::async_trait]
impl Provider for SqliteProvider {
    async fn describe(
        &self,
        request: Request<pb::DescribeRequest>,
    ) -> Result<Response<pb::Description>, Status> {
        let request = request.into_inner();
        if request.revision != REVISION
            || request
                .host_contract
                .is_some_and(|version| version.major != REVISION)
            || request
                .required_features
                .iter()
                .any(|name| !FEATURES.contains(&name.as_str()))
        {
            return Err(Status::failed_precondition(
                "the requested provider contract is unsupported",
            ));
        }
        let mut features = HashSet::new();
        if request.host_features.iter().any(|feature| {
            feature.is_empty()
                || !features.insert(feature)
                || feature.chars().any(|c| c.is_whitespace() || c.is_control())
        }) {
            return Err(Status::invalid_argument("invalid or repeated host feature"));
        }
        Ok(Response::new(pb::Description {
            revision: REVISION,
            provider_id: "github.com/stokaro/ptah-provider-examples/rust".into(),
            version: "0.1.0".into(),
            semantic_identity: "polyglot-1".into(),
            features: FEATURES.map(String::from).to_vec(),
            engines: vec![pb::Engine {
                id: ENGINE.into(),
                default_schema: "main".into(),
                identifiers: Some(identifiers()),
                features: vec!["schema.common-table-identity.v1".into(), LOCKS.into()],
                ..Default::default()
            }],
            ..Default::default()
        }))
    }

    async fn open(
        &self,
        request: Request<pb::OpenRequest>,
    ) -> Result<Response<pb::Session>, Status> {
        let request = request.into_inner();
        require_engine(&request.engine)?;
        let invalid =
            || Status::invalid_argument("the address must name an absolute polyglot database file");
        let file = request
            .address
            .strip_prefix("polyglot://")
            .ok_or_else(invalid)?;
        if !file.starts_with('/') || file.starts_with("//") || file.contains(['?', '#']) {
            return Err(invalid());
        }
        let decoded = percent_decode_str(file)
            .decode_utf8()
            .map_err(|_| invalid())?;
        let path = PathBuf::from(decoded.as_ref());
        let database = connect(&path)
            .map_err(|_| Status::invalid_argument("the SQLite file could not be opened"))?;
        let path = path
            .canonicalize()
            .map_err(|_| Status::invalid_argument("the SQLite file path could not be resolved"))?;
        let path = path.to_str().ok_or_else(invalid)?.to_owned();
        let id = Uuid::new_v4().simple().to_string();
        self.sessions()?.insert(
            id.clone(),
            DatabaseSession {
                path: path.clone(),
                database,
                locks: HashMap::new(),
                lost: false,
            },
        );
        Ok(Response::new(pb::Session {
            id,
            engine: ENGINE.into(),
            database: path,
            default_schema: "main".into(),
            server_version: rusqlite::version().into(),
            identifiers: Some(identifiers()),
            ..Default::default()
        }))
    }

    async fn close(
        &self,
        request: Request<pb::CloseRequest>,
    ) -> Result<Response<pb::Empty>, Status> {
        self.sessions()?.remove(&request.into_inner().session_id);
        Ok(Response::new(pb::Empty {}))
    }

    async fn inspect(
        &self,
        request: Request<pb::InspectRequest>,
    ) -> Result<Response<pb::Schema>, Status> {
        let request = request.into_inner();
        if request.schemas.iter().any(|schema| schema != "main") {
            return Err(Status::invalid_argument(
                "only the main schema is supported",
            ));
        }
        let mut sessions = self.sessions()?;
        let session = find(&mut sessions, &request.session_id)?;
        Ok(Response::new(snapshot(session, request.schemas).map_err(
            |_| Status::failed_precondition("the catalog exceeds the example's schema grammar"),
        )?))
    }

    async fn render(
        &self,
        request: Request<pb::RenderRequest>,
    ) -> Result<Response<pb::RenderResult>, Status> {
        let request = request.into_inner();
        require_engine(&request.engine)?;
        let units = request
            .changes
            .into_iter()
            .map(render)
            .collect::<Result<_, _>>()?;
        Ok(Response::new(pb::RenderResult {
            complete: true,
            units,
            ..Default::default()
        }))
    }

    async fn analyze_sql(
        &self,
        request: Request<pb::AnalyzeSqlRequest>,
    ) -> Result<Response<pb::SqlAnalysis>, Status> {
        let request = request.into_inner();
        require_engine(&request.engine)?;
        let files = request
            .sources
            .iter()
            .map(|source| analyze(source))
            .collect::<Result<_, _>>()?;
        Ok(Response::new(pb::SqlAnalysis {
            complete: true,
            files,
        }))
    }

    async fn execute(
        &self,
        request: Request<pb::ExecuteRequest>,
    ) -> Result<Response<pb::Execution>, Status> {
        let request = request.into_inner();
        let mut sessions = self.sessions()?;
        let session = find(&mut sessions, &request.session_id)?;
        session.check_locks();
        if session.lost || !request.transaction_id.is_empty() {
            return Ok(Response::new(executed(execution::Outcome::NotStarted, 0)));
        }
        for (index, unit) in request.units.iter().enumerate() {
            let sql = match &unit.body {
                Some(pb::unit::Body::Sql(sql)) if STATEMENT.is_match(sql) => sql,
                _ => return Ok(Response::new(refused(index))),
            };
            if session.database.execute_batch(sql).is_err() {
                return Ok(Response::new(refused(index)));
            }
        }
        Ok(Response::new(executed(
            execution::Outcome::Applied,
            request.units.len(),
        )))
    }

    async fn try_lock(
        &self,
        request: Request<pb::LockRequest>,
    ) -> Result<Response<pb::LockResult>, Status> {
        Ok(Response::new(self.lock(request.into_inner(), Action::Try)?))
    }

    async fn check_lock(
        &self,
        request: Request<pb::LockRequest>,
    ) -> Result<Response<pb::LockResult>, Status> {
        Ok(Response::new(
            self.lock(request.into_inner(), Action::Check)?,
        ))
    }

    async fn release_lock(
        &self,
        request: Request<pb::LockRequest>,
    ) -> Result<Response<pb::LockResult>, Status> {
        Ok(Response::new(
            self.lock(request.into_inner(), Action::Release)?,
        ))
    }
}

impl SqliteProvider {
    fn sessions(&self) -> Result<MutexGuard<'_, HashMap<String, DatabaseSession>>, Status> {
        self.sessions
            .lock()
            .map_err(|_| Status::internal("the session store is unavailable"))
    }

    fn lock(&self, request: pb::LockRequest, action: Action) -> Result<pb::LockResult, Status> {
        use lock_result::Outcome;
        let scope = request
            .scope
            .ok_or_else(|| Status::invalid_argument("a lock scope is required"))?;
        if scope.lock_id.is_empty() || scope.name.is_empty() {
            return Err(Status::invalid_argument("a lock ID and name are required"));
        }
        let mut sessions = self.sessions()?;
        let session = find(&mut sessions, &scope.session_id)?;
        session.check_locks();
        let fresh = !session.locks.contains_key(&scope.lock_id);
        let lock = session
            .locks
            .entry(scope.lock_id.clone())
            .or_insert_with(|| Lock {
                name: scope.name.clone(),
                outcome: Outcome::NotAcquired,
                database: None,
            });
        if lock.name != scope.name {
            return Err(Status::invalid_argument("the lock ID already has a name"));
        }
        if action == Action::Try && fresh && !session.lost {
            acquire(&session.path, lock)?;
        }
        if action == Action::Release {
            lock.database.take();
            lock.outcome = match lock.outcome {
                Outcome::Acquired => Outcome::Released,
                Outcome::Busy => Outcome::NotAcquired,
                outcome => outcome,
            };
        }
        let outcome = match (action, session.lost, lock.outcome) {
            (Action::Try | Action::Check, true, _) => Outcome::Lost,
            (Action::Check, _, Outcome::Busy) => Outcome::NotAcquired,
            _ => lock.outcome,
        };
        Ok(pb::LockResult {
            scope: Some(scope),
            request_id: request.request_id,
            outcome: outcome as i32,
            ..Default::default()
        })
    }
}

fn acquire(path: &str, lock: &mut Lock) -> Result<(), Status> {
    let mut filename = format!("{path}.lock-");
    for byte in sha256(lock.name.as_bytes()) {
        write!(filename, "{byte:02x}").expect("writing to a String cannot fail");
    }
    let unavailable = |_| Status::unavailable("the lock file could not be used");
    let database = connect(Path::new(&filename)).map_err(unavailable)?;
    match database.execute_batch("BEGIN IMMEDIATE") {
        Ok(()) => {
            lock.database = Some(database);
            lock.outcome = lock_result::Outcome::Acquired;
        }
        Err(Error::SqliteFailure(error, _)) if error.code == ErrorCode::DatabaseBusy => {
            lock.outcome = lock_result::Outcome::Busy;
        }
        Err(error) => return Err(unavailable(error)),
    }
    Ok(())
}

#[derive(Clone, Copy, PartialEq)]
enum Action {
    Try,
    Check,
    Release,
}

struct Lock {
    name: String,
    outcome: lock_result::Outcome,
    database: Option<Connection>,
}

struct DatabaseSession {
    path: String,
    database: Connection,
    locks: HashMap<String, Lock>,
    lost: bool,
}

impl DatabaseSession {
    fn check_locks(&mut self) {
        for lock in self.locks.values_mut() {
            if lock.outcome == lock_result::Outcome::Acquired
                && lock.database.as_ref().is_none_or(Connection::is_autocommit)
            {
                lock.outcome = lock_result::Outcome::Lost;
                self.lost = true;
            }
        }
    }
}

fn find<'a>(
    sessions: &'a mut HashMap<String, DatabaseSession>,
    id: &str,
) -> Result<&'a mut DatabaseSession, Status> {
    sessions
        .get_mut(id)
        .ok_or_else(|| Status::not_found("the session is closed or unknown"))
}

fn connect(path: &Path) -> rusqlite::Result<Connection> {
    let database = Connection::open(path)?;
    database.busy_timeout(Duration::ZERO)?;
    Ok(database)
}

fn snapshot(
    session: &DatabaseSession,
    schemas: Vec<String>,
) -> Result<pb::Schema, Box<dyn std::error::Error>> {
    let mut snapshot = pb::Schema {
        complete: true,
        engine: ENGINE.into(),
        coverage: Some(pb::ModelCoverage {
            representation: pb::value_input::Representation::Observed as i32,
            ..Default::default()
        }),
        ..Default::default()
    };
    let mut catalog = session.database.prepare(
        "SELECT type, name, sql FROM sqlite_schema WHERE substr(name, 1, 7) <> 'sqlite_' ORDER BY name",
    )?;
    let mut entries = catalog.query([])?;
    while let Some(entry) = entries.next()? {
        if entry.get::<_, String>(0)? != "table" {
            return Err("unsupported catalog object".into());
        }
        let name: String = entry.get(1)?;
        let stored: String = entry.get(2)?;
        let mut column_rows = session.database.prepare(
            r#"SELECT name, type, "notnull", pk FROM pragma_table_info(?) ORDER BY cid"#,
        )?;
        let columns = column_rows
            .query_map([&name], |row| {
                let primary = row.get::<_, i64>(3)? != 0;
                Ok(pb::Column {
                    name: row.get(0)?,
                    r#type: row.get(1)?,
                    nullable: row.get::<_, i64>(2)? == 0 && !primary,
                    primary_key: primary,
                    ..Default::default()
                })
            })?
            .collect::<Result<Vec<_>, _>>()?;
        if create_table(&name, &columns)?.trim_end_matches(';') != stored {
            return Err("unsupported stored table".into());
        }
        let identity = pb::Reference {
            name: name.clone(),
            display_name: name.clone(),
            engine: ENGINE.into(),
            database: session.path.clone(),
            kind: "table".into(),
            ..Default::default()
        };
        let normalized_identity = pb::Reference {
            name: name.to_ascii_lowercase(),
            ..identity.clone()
        };
        snapshot.tables.push(pb::Table {
            identity: Some(identity),
            normalized_identity: Some(normalized_identity),
            columns,
            ..Default::default()
        });
    }
    snapshot.scope_bindings = schemas
        .into_iter()
        .map(|selector| pb::InspectionScopeBinding {
            selector,
            namespaces: vec![pb::ModelNamespace {
                database: Some(pb::NamespaceComponent {
                    source: session.path.clone(),
                    normalized: session.path.clone(),
                }),
                schema: Some(pb::NamespaceComponent::default()),
                catalog: Some(pb::NamespaceComponent::default()),
                ..Default::default()
            }],
        })
        .collect();
    Ok(snapshot)
}

fn render(change: pb::Change) -> Result<pb::Unit, Status> {
    let reference = change
        .object
        .filter(|object| object.kind == "table" && object.schema.is_empty())
        .ok_or_else(|| Status::invalid_argument("expected an unqualified table"))?;
    let sql = match change.operation {
        Some(pb::change::Operation::CreateTable(table)) if table.facets.is_empty() => {
            create_table(&reference.name, &table.columns)?
        }
        Some(pb::change::Operation::DropTable(_)) => {
            format!("DROP TABLE {};", quote(&reference.name)?)
        }
        _ => {
            return Err(Status::invalid_argument(
                "only plain table creation and removal are supported",
            ));
        }
    };
    Ok(pb::Unit {
        change_id: change.id,
        body: Some(pb::unit::Body::Sql(sql)),
    })
}

fn analyze(source: &str) -> Result<pb::SqlFile, Status> {
    let mut file = pb::SqlFile::default();
    let data = source.as_bytes();
    let mut start = 0;
    let mut line = 1;
    while start < data.len() {
        while start < data.len() && matches!(data[start], b' ' | b'\t' | b'\r' | b'\n') {
            if data[start] == b'\n' {
                line += 1;
            }
            start += 1;
        }
        if start == data.len() {
            break;
        }
        let stop = source[start..]
            .find(';')
            .map_or(data.len(), |index| start + index + 1);
        let statement = source[start..stop].trim_end_matches([' ', '\t', '\r', '\n']);
        if !STATEMENT.is_match(statement) {
            return Err(Status::invalid_argument(
                "the example analyzes only its CREATE TABLE and DROP TABLE grammar",
            ));
        }
        let source_words: Vec<_> = TOKEN
            .find_iter(statement)
            .map(|token| token.as_str().to_owned())
            .collect();
        let words: Vec<_> = source_words
            .iter()
            .map(|word| {
                if word.starts_with('"') {
                    word.clone()
                } else {
                    word.to_ascii_uppercase()
                }
            })
            .collect();
        file.statements.push(pb::SqlStatement {
            start: start as u32,
            end: (start + statement.len()) as u32,
            line,
            canonical: words.join(" "),
            words,
            source_words,
            safety: pb::sql_statement::Safety::CommonDdl as i32,
            ..Default::default()
        });
        start = stop;
    }
    Ok(file)
}

fn refused(count: usize) -> pb::Execution {
    let outcome = if count == 0 {
        execution::Outcome::NotApplied
    } else {
        execution::Outcome::Partial
    };
    executed(outcome, count)
}

fn executed(outcome: execution::Outcome, count: usize) -> pb::Execution {
    pb::Execution {
        outcome: outcome as i32,
        applied_count: count as u32,
        ..Default::default()
    }
}

fn identifiers() -> pb::IdentifierRules {
    let comparison = pb::identifier_rules::Comparison::AsciiCaseInsensitive as i32;
    pb::IdentifierRules {
        table_names: comparison,
        column_names: comparison,
        index_names: comparison,
        index_namespace: pb::identifier_rules::IndexNamespace::Schema as i32,
        ..Default::default()
    }
}

fn require_engine(engine: &str) -> Result<(), Status> {
    if engine != ENGINE {
        return Err(Status::invalid_argument("unknown engine"));
    }
    Ok(())
}

fn quote(name: &str) -> Result<String, Status> {
    let name = format!("\"{name}\"");
    if !IDENTIFIER.is_match(&name) {
        return Err(Status::invalid_argument(
            "a name must use ASCII letters, digits, or underscores",
        ));
    }
    Ok(name)
}

fn create_table(name: &str, columns: &[pb::Column]) -> Result<String, Status> {
    if columns.is_empty() || columns.iter().filter(|column| column.primary_key).count() > 1 {
        return Err(Status::invalid_argument(
            "a table needs columns and can have at most one primary key column",
        ));
    }
    let definitions = columns
        .iter()
        .map(|column| {
            let kind = column.r#type.to_ascii_uppercase();
            if !matches!(kind.as_str(), "INTEGER" | "TEXT" | "REAL" | "BLOB")
                || column.default_expression.is_some()
                || column.observed.is_some()
                || !column.facets.is_empty()
            {
                return Err(Status::invalid_argument(
                    "unsupported column type, default or facet",
                ));
            }
            if column.primary_key && (kind != "INTEGER" || column.nullable) {
                return Err(Status::invalid_argument(
                    "a primary key must be an INTEGER NOT NULL column",
                ));
            }
            let mut definition = format!("{} {kind}", quote(&column.name)?);
            if !column.nullable {
                definition.push_str(" NOT NULL");
            }
            if column.primary_key {
                definition.push_str(" PRIMARY KEY");
            }
            Ok(definition)
        })
        .collect::<Result<Vec<_>, _>>()?;
    Ok(format!(
        "CREATE TABLE {} ({});",
        quote(name)?,
        definitions.join(", ")
    ))
}
