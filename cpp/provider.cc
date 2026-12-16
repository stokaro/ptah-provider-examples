#include "provider.h"

#include <openssl/rand.h>
#include <openssl/sha.h>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <regex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace {
namespace pb = ptah::provider::experimental;
using grpc::Status;
using grpc::StatusCode;
using Database = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;
using Query = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

constexpr char kEngine[] = "polyglot";
constexpr char kLocks[] = "sessions.locks";
constexpr std::array kFeatures = {"schema.inspect", "schema.render", "units.execute", "sql.analyze", kLocks};
constexpr unsigned kRevision = 26;
constexpr char kName[] = R"regex("[A-Za-z_][A-Za-z_0-9]*")regex";
const std::string kColumn = std::string(kName) + " (?:INTEGER NOT NULL PRIMARY KEY|(?:INTEGER|TEXT|REAL|BLOB)(?: NOT NULL)?)";
const std::regex kIdentifier(kName);
const std::regex kToken(std::string(kName) + "|[A-Za-z_][A-Za-z_0-9]*|[(),]");
const std::regex kStatement(std::string("(?:CREATE TABLE ") + kName + " \\(" + kColumn + "(?:, " +
                            kColumn + ")*\\)|DROP TABLE " + kName + ");?", std::regex::icase);

Status invalid(std::string message) { return {StatusCode::INVALID_ARGUMENT, std::move(message)}; }

bool supported_statement(const std::string& sql) {
  return sql.size() <= 8192 && std::regex_match(sql, kStatement);
}

bool space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

bool host_feature(std::string_view text) {
  if (text.empty()) return false;
  // Protobuf validates UTF-8. Decode the code points needed for whitespace and control checks.
  for (std::size_t offset = 0; offset < text.size();) {
    const auto lead = static_cast<unsigned char>(text[offset++]);
    const int continuation = lead < 0x80 ? 0 : lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
    auto point = static_cast<std::uint32_t>(lead & (0x7f >> continuation));
    if (continuation != 0) point &= (0x3f >> continuation);
    if (offset + continuation > text.size()) return false;
    for (int j = 0; j < continuation; ++j) {
      point = (point << 6) | (static_cast<unsigned char>(text[offset++]) & 0x3f);
    }
    if (point <= 0x20 || (point >= 0x7f && point <= 0xa0) || point == 0x1680 ||
        (point >= 0x2000 && point <= 0x200a) || point == 0x2028 || point == 0x2029 ||
        point == 0x202f || point == 0x205f || point == 0x3000) return false;
  }
  return true;
}

bool engine(std::string_view name) { return name == kEngine; }

void identifiers(pb::IdentifierRules* rules) {
  rules->set_table_names(pb::IdentifierRules::ASCII_CASE_INSENSITIVE);
  rules->set_column_names(pb::IdentifierRules::ASCII_CASE_INSENSITIVE);
  rules->set_index_names(pb::IdentifierRules::ASCII_CASE_INSENSITIVE);
  rules->set_index_namespace(pb::IdentifierRules::SCHEMA);
}

std::string upper(std::string text) {
  for (char& c : text) if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
  return text;
}

std::string lower(std::string text) {
  for (char& c : text) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
  return text;
}

std::string quote(const std::string& name) {
  const auto quoted = '"' + name + '"';
  if (!std::regex_match(quoted, kIdentifier)) throw std::invalid_argument("unsupported identifier");
  return quoted;
}

std::string create_table(const std::string& name, const google::protobuf::RepeatedPtrField<pb::Column>& columns) {
  if (columns.empty()) throw std::invalid_argument("a table needs columns");
  auto sql = "CREATE TABLE " + quote(name) + " (";
  bool has_primary = false;
  bool first = true;
  for (const auto& column : columns) {
    const auto type = upper(column.type());
    if ((type != "INTEGER" && type != "TEXT" && type != "REAL" && type != "BLOB") ||
        column.has_default_expression() || !column.facets().empty() || column.has_observed())
      throw std::invalid_argument("unsupported column type, default or facet");
    if (column.primary_key() && (has_primary || type != "INTEGER" || column.nullable()))
      throw std::invalid_argument("a table supports one INTEGER NOT NULL primary key");
    if (!first) sql += ", ";
    first = false;
    sql += quote(column.name()) + " " + type;
    if (!column.nullable()) sql += " NOT NULL";
    if (column.primary_key()) {
      sql += " PRIMARY KEY";
      has_primary = true;
    }
  }
  sql += ");";
  if (sql.size() > 8192) throw std::invalid_argument("table definition exceeds 8192 bytes");
  return sql;
}

int hex_digit(char input) {
  if (input >= '0' && input <= '9') return input - '0';
  if (input >= 'A' && input <= 'F') return input - 'A' + 10;
  if (input >= 'a' && input <= 'f') return input - 'a' + 10;
  return -1;
}

std::string database_path(std::string_view address) {
  constexpr std::string_view prefix = "polyglot://";
  if (address.substr(0, prefix.size()) != prefix) throw std::invalid_argument("invalid scheme");
  address.remove_prefix(prefix.size());
  if (address.empty() || address.front() != '/' || address.substr(0, 2) == "//" || address.find_first_of("?#") != address.npos)
    throw std::invalid_argument("invalid file address");
  std::string path;
  for (std::size_t i = 0; i < address.size(); ++i) {
    char value = address[i];
    if (value == '%') {
      if (i + 2 >= address.size()) throw std::invalid_argument("invalid escape");
      const auto high = hex_digit(address[i + 1]);
      const auto low = hex_digit(address[i + 2]);
      if (high < 0 || low < 0) throw std::invalid_argument("invalid escape");
      value = static_cast<char>(high * 16 + low);
      i += 2;
    }
    if (value == '\0') throw std::invalid_argument("invalid file address");
    path += value;
  }
  return path;
}

std::string hex(const unsigned char* bytes, std::size_t count) {
  constexpr std::string_view digits = "0123456789abcdef";
  std::string result;
  result.reserve(count * 2);
  for (std::size_t i = 0; i < count; ++i) {
    result += digits[bytes[i] >> 4];
    result += digits[bytes[i] & 15];
  }
  return result;
}

Database open_file(const std::string& path) {
  sqlite3* raw = nullptr;
  const auto result = sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_CREATE | SQLITE_OPEN_READWRITE, nullptr);
  Database database(raw, sqlite3_close);
  if (result != SQLITE_OK || sqlite3_busy_timeout(raw, 0) != SQLITE_OK)
    throw std::runtime_error("database could not be opened");
  return database;
}

Query prepare(sqlite3* database, const char* text) {
  sqlite3_stmt* raw = nullptr;
  const auto result = sqlite3_prepare_v2(database, text, -1, &raw, nullptr);
  Query query(raw, sqlite3_finalize);
  if (result != SQLITE_OK) throw std::runtime_error("catalog query could not be prepared");
  return query;
}

bool next(sqlite3_stmt* query) {
  const auto result = sqlite3_step(query);
  if (result == SQLITE_ROW) return true;
  if (result == SQLITE_DONE) return false;
  throw std::runtime_error("catalog query could not be read");
}

std::string text(sqlite3_stmt* query, int column) {
  const auto* value = sqlite3_column_text(query, column);
  if (value == nullptr) throw std::invalid_argument("catalog field is null");
  return std::string(reinterpret_cast<const char*>(value), sqlite3_column_bytes(query, column));
}

struct Lock {
  std::string name;
  pb::LockResult::Outcome outcome = pb::LockResult::NOT_ACQUIRED;
  Database database{nullptr, sqlite3_close};
};

struct Session {
  std::string path;
  Database database;
  std::unordered_map<std::string, Lock> locks;
  bool lost = false;

  void check_locks() {
    for (auto& [id, lock] : locks) {
      if (lock.outcome == pb::LockResult::ACQUIRED &&
          (!lock.database || sqlite3_get_autocommit(lock.database.get()))) {
        lock.outcome = pb::LockResult::LOST;
        lost = true;
      }
    }
  }
};

void snapshot(const Session& session, const pb::InspectRequest& request, pb::Schema* output) {
  output->set_complete(true);
  output->set_engine(kEngine);
  output->mutable_coverage()->set_representation(pb::ValueInput::OBSERVED);
  auto* database = session.database.get();
  auto catalog = prepare(database,
      "SELECT type, name, sql FROM sqlite_schema WHERE substr(name, 1, 7) <> 'sqlite_' ORDER BY name");
  while (next(catalog.get())) {
    if (text(catalog.get(), 0) != "table") throw std::invalid_argument("unsupported catalog object");
    const auto name = text(catalog.get(), 1);
    const auto stored = text(catalog.get(), 2);
    auto* table = output->add_tables();
    auto* id = table->mutable_identity();
    id->set_engine(kEngine);
    id->set_database(session.path);
    id->set_kind("table");
    id->set_name(name);
    id->set_display_name(name);
    *table->mutable_normalized_identity() = *id;
    table->mutable_normalized_identity()->set_name(lower(name));
    auto columns = prepare(database, R"(SELECT name, type, "notnull", pk FROM pragma_table_info(?) ORDER BY cid)");
    if (sqlite3_bind_text(columns.get(), 1, name.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK)
      throw std::runtime_error("catalog query rejected the table name");
    while (next(columns.get())) {
      auto* column = table->add_columns();
      column->set_name(text(columns.get(), 0));
      column->set_type(text(columns.get(), 1));
      const bool primary = sqlite3_column_int(columns.get(), 3) != 0;
      column->set_nullable(!primary && sqlite3_column_int(columns.get(), 2) == 0);
      column->set_primary_key(primary);
    }
    auto expected = create_table(name, table->columns());
    expected.pop_back();
    if (expected != stored) throw std::invalid_argument("the stored table has unsupported syntax");
  }
  for (const auto& schema : request.schemas()) {
    auto* binding = output->add_scope_bindings();
    binding->set_selector(schema);
    auto* scope = binding->add_namespaces();
    scope->mutable_database()->set_source(session.path);
    scope->mutable_database()->set_normalized(session.path);
    scope->mutable_schema();
    scope->mutable_catalog();
  }
}

bool analyze(const std::string& source, pb::SQLFile* file) {
  std::uint32_t line = 1;
  for (std::size_t start = 0; start < source.size();) {
    while (start < source.size() && space(source[start])) {
      if (source[start++] == '\n') ++line;
    }
    if (start == source.size()) break;
    const auto separator = source.find(';', start);
    const auto stop = separator == source.npos ? source.size() : separator + 1;
    auto end = stop;
    while (end > start && space(source[end - 1])) --end;
    const auto sql = source.substr(start, end - start);
    if (!supported_statement(sql)) return false;
    auto* statement = file->add_statements();
    statement->set_start(start);
    statement->set_end(end);
    statement->set_line(line);
    statement->set_safety(pb::SQLStatement::COMMON_DDL);
    std::string canonical;
    for (std::sregex_iterator token(sql.begin(), sql.end(), kToken), finished; token != finished; ++token) {
      const auto spelling = token->str();
      statement->add_source_words(spelling);
      const auto word = spelling.front() == '"' ? spelling : upper(spelling);
      statement->add_words(word);
      if (!canonical.empty()) canonical += ' ';
      canonical += word;
    }
    statement->set_canonical(std::move(canonical));
    start = stop;
  }
  return true;
}

enum class Action { Try, Check, Release };

void acquire(const std::string& path, Lock& lock) {
  std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
  SHA256(reinterpret_cast<const unsigned char*>(lock.name.data()), lock.name.size(), digest.data());
  auto database = open_file(path + ".lock-" + hex(digest.data(), digest.size()));
  const auto result = sqlite3_exec(database.get(), "BEGIN IMMEDIATE", nullptr, nullptr, nullptr);
  if (result == SQLITE_BUSY) {
    lock.outcome = pb::LockResult::BUSY;
    return;
  }
  if (result != SQLITE_OK) throw std::runtime_error("the lock file could not be used");
  lock.database = std::move(database);
  lock.outcome = pb::LockResult::ACQUIRED;
}
}  // namespace

class SqliteProvider::State {
 public:
  std::mutex guard;
  std::unordered_map<std::string, Session> sessions;

  Status lock(const pb::LockRequest& request, Action action, pb::LockResult* output) {
    using Outcome = pb::LockResult;
    const auto& scope = request.scope();
    if (scope.lock_id().empty() || scope.name().empty()) return invalid("a lock ID and name are required");
    std::scoped_lock lock_guard(guard);
    const auto entry = sessions.find(scope.session_id());
    if (entry == sessions.end()) return {StatusCode::NOT_FOUND, "the session is closed or unknown"};
    auto& session = entry->second;
    session.check_locks();
    const auto [lock_entry, fresh] = session.locks.try_emplace(scope.lock_id(), Lock{scope.name()});
    auto& record = lock_entry->second;
    if (record.name != scope.name()) return invalid("the lock ID already has a name");
    if (action == Action::Try && fresh && !session.lost) {
      try {
        acquire(session.path, record);
      } catch (const std::exception&) {
        return {StatusCode::UNAVAILABLE, "the lock file could not be used"};
      }
    }
    if (action == Action::Release) {
      record.database.reset();
      if (record.outcome == Outcome::ACQUIRED) record.outcome = Outcome::RELEASED;
      if (record.outcome == Outcome::BUSY) record.outcome = Outcome::NOT_ACQUIRED;
    }
    auto outcome = record.outcome;
    if (action == Action::Check && outcome == Outcome::BUSY) outcome = Outcome::NOT_ACQUIRED;
    if (action != Action::Release && session.lost) outcome = Outcome::LOST;
    *output->mutable_scope() = scope;
    output->set_request_id(request.request_id());
    output->set_outcome(outcome);
    return Status::OK;
  }
};

SqliteProvider::SqliteProvider() : state_(std::make_unique<State>()) {}
SqliteProvider::~SqliteProvider() = default;

Status SqliteProvider::Describe(grpc::ServerContext*, const pb::DescribeRequest* request, pb::Description* output) {
  if (request->revision() != kRevision || (request->has_host_contract() && request->host_contract().major() != kRevision))
    return {StatusCode::FAILED_PRECONDITION, "the requested provider contract is unsupported"};
  for (const auto& name : request->required_features()) {
    if (std::find(kFeatures.begin(), kFeatures.end(), name) == kFeatures.end())
      return {StatusCode::FAILED_PRECONDITION, "the requested provider feature is unsupported"};
  }
  std::unordered_set<std::string_view> seen;
  for (const auto& name : request->host_features())
    if (!host_feature(name) || !seen.insert(name).second) return invalid("invalid or repeated host feature");
  output->set_revision(kRevision);
  output->set_provider_id("github.com/stokaro/ptah-provider-examples/cpp");
  output->set_version("0.1.0");
  output->set_semantic_identity("polyglot-1");
  for (const auto* feature : kFeatures) output->add_features(feature);
  auto* declared = output->add_engines();
  declared->set_id(kEngine);
  declared->set_default_schema("main");
  declared->add_features("schema.common-table-identity.v1");
  declared->add_features(kLocks);
  identifiers(declared->mutable_identifiers());
  return Status::OK;
}

Status SqliteProvider::Open(grpc::ServerContext*, const pb::OpenRequest* request, pb::Session* output) {
  if (!engine(request->engine())) return invalid("unknown engine");
  try {
    auto path = database_path(request->address());
    auto database = open_file(path);
    path = std::filesystem::canonical(path).string();
    std::array<unsigned char, 16> random{};
    if (RAND_bytes(random.data(), random.size()) != 1) return {StatusCode::INTERNAL, "could not allocate a session ID"};
    const auto id = hex(random.data(), random.size());
    std::scoped_lock lock(state_->guard);
    state_->sessions.emplace(id, Session{path, std::move(database), {}});
    output->set_id(id);
    output->set_engine(kEngine);
    output->set_database(path);
    output->set_default_schema("main");
    output->set_server_version(sqlite3_libversion());
    identifiers(output->mutable_identifiers());
    return Status::OK;
  } catch (const std::exception&) {
    return invalid("the SQLite file could not be opened");
  }
}

Status SqliteProvider::Close(grpc::ServerContext*, const pb::CloseRequest* request, pb::Empty*) {
  std::scoped_lock lock(state_->guard);
  state_->sessions.erase(request->session_id());
  return Status::OK;
}

Status SqliteProvider::Inspect(grpc::ServerContext*, const pb::InspectRequest* request, pb::Schema* output) {
  if (std::any_of(request->schemas().begin(), request->schemas().end(), [](const auto& schema) { return schema != "main"; }))
    return invalid("only the main schema is supported");
  std::scoped_lock lock(state_->guard);
  const auto entry = state_->sessions.find(request->session_id());
  if (entry == state_->sessions.end()) return {StatusCode::NOT_FOUND, "the session is closed or unknown"};
  try {
    snapshot(entry->second, *request, output);
    return Status::OK;
  } catch (const std::exception&) {
    return {StatusCode::FAILED_PRECONDITION, "the catalog exceeds the example's schema grammar"};
  }
}

Status SqliteProvider::Render(grpc::ServerContext*, const pb::RenderRequest* request, pb::RenderResult* output) {
  if (!engine(request->engine())) return invalid("unknown engine");
  try {
    for (const auto& change : request->changes()) {
      const auto& target = change.object();
      if (target.kind() != "table" || !target.schema().empty()) return invalid("expected an unqualified table");
      auto* unit = output->add_units();
      unit->set_change_id(change.id());
      if (change.has_create_table() && change.create_table().facets().empty())
        unit->set_sql(create_table(target.name(), change.create_table().columns()));
      else if (change.has_drop_table())
        unit->set_sql("DROP TABLE " + quote(target.name()) + ";");
      else
        return invalid("only plain table creation and removal are supported");
    }
    output->set_complete(true);
    return Status::OK;
  } catch (const std::invalid_argument&) {
    return invalid("only plain table creation and removal are supported");
  }
}

Status SqliteProvider::AnalyzeSQL(grpc::ServerContext*, const pb::AnalyzeSQLRequest* request, pb::SQLAnalysis* output) {
  if (!engine(request->engine())) return invalid("unknown engine");
  for (const auto& source : request->sources())
    if (!analyze(source, output->add_files())) return invalid("SQL falls outside the example's table grammar");
  output->set_complete(true);
  return Status::OK;
}

Status SqliteProvider::Execute(grpc::ServerContext*, const pb::ExecuteRequest* request, pb::Execution* output) {
  std::scoped_lock lock(state_->guard);
  const auto entry = state_->sessions.find(request->session_id());
  if (entry == state_->sessions.end()) return {StatusCode::NOT_FOUND, "the session is closed or unknown"};
  auto& session = entry->second;
  session.check_locks();
  if (session.lost || !request->transaction_id().empty()) {
    output->set_outcome(pb::Execution::NOT_STARTED);
    return Status::OK;
  }
  unsigned applied = 0;
  for (const auto& unit : request->units()) {
    if (!unit.has_sql() || !supported_statement(unit.sql()) ||
        sqlite3_exec(session.database.get(), unit.sql().c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
      output->set_applied_count(applied);
      output->set_outcome(applied == 0 ? pb::Execution::NOT_APPLIED : pb::Execution::PARTIAL);
      return Status::OK;
    }
    ++applied;
  }
  output->set_applied_count(applied);
  output->set_outcome(pb::Execution::APPLIED);
  return Status::OK;
}

Status SqliteProvider::TryLock(grpc::ServerContext*, const pb::LockRequest* request, pb::LockResult* output) {
  return state_->lock(*request, Action::Try, output);
}
Status SqliteProvider::CheckLock(grpc::ServerContext*, const pb::LockRequest* request, pb::LockResult* output) {
  return state_->lock(*request, Action::Check, output);
}
Status SqliteProvider::ReleaseLock(grpc::ServerContext*, const pb::LockRequest* request, pb::LockResult* output) {
  return state_->lock(*request, Action::Release, output);
}
