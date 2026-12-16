using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using Grpc.Core;
using Microsoft.Data.Sqlite;
using Ptah.Provider.Experimental;

sealed class SqliteProvider : Provider.ProviderBase, IDisposable
{
    private const string EngineName = "polyglot";
    private const string Locks = "sessions.locks";
    private const uint Revision = 26;
    private static readonly string[] Features = ["schema.inspect", "schema.render", "units.execute", "sql.analyze", Locks];
    private const string NamePattern = "\"[A-Za-z_][A-Za-z_0-9]*\"";
    private const string ColumnPattern = NamePattern + " (?:INTEGER NOT NULL PRIMARY KEY|(?:INTEGER|TEXT|REAL|BLOB)(?: NOT NULL)?)";
    private static readonly Regex Name = new($@"\A{NamePattern}\z", RegexOptions.CultureInvariant);
    private static readonly Regex Statement = new(
        $@"\A(?:CREATE TABLE {NamePattern} \({ColumnPattern}(?:, {ColumnPattern})*\)|DROP TABLE {NamePattern});?\z",
        RegexOptions.IgnoreCase | RegexOptions.CultureInvariant);
    private static readonly Regex Token = new($@"{NamePattern}|[A-Za-z_][A-Za-z_0-9]*|[(),]", RegexOptions.CultureInvariant);
    private static readonly char[] Whitespace = [' ', '\t', '\r', '\n'];
    private readonly Dictionary<string, DatabaseSession> sessions = new();

    public override Task<Description> Describe(DescribeRequest request, ServerCallContext context)
    {
        if (request.Revision != Revision || request.HostContract is { Major: not Revision } ||
            request.RequiredFeatures.Any(feature => !Features.Contains(feature)))
            throw Refuse("the requested provider contract is unsupported", StatusCode.FailedPrecondition);
        if (request.HostFeatures.Distinct().Count() != request.HostFeatures.Count ||
            request.HostFeatures.Any(feature => feature.Length == 0 || feature.Any(c => char.IsWhiteSpace(c) || char.IsControl(c))))
            throw Refuse("invalid or repeated host feature");
        return Task.FromResult(new Description
        {
            Revision = Revision, ProviderId = "github.com/stokaro/ptah-provider-examples/csharp",
            Version = "0.1.0", SemanticIdentity = "polyglot-1", Features = { Features },
            Engines = { new Engine { Id = EngineName, DefaultSchema = "main", Identifiers = Identifiers(),
                Features = { "schema.common-table-identity.v1", Locks } } },
        });
    }

    public override Task<Session> Open(OpenRequest request, ServerCallContext context)
    {
        RequireEngine(request.Engine);
        if (!request.Address.StartsWith("polyglot:///", StringComparison.Ordinal) ||
            !Uri.TryCreate("file" + request.Address[EngineName.Length..], UriKind.Absolute, out var address) ||
            !address.IsFile || address.Host.Length != 0 || address.Query.Length != 0 || address.Fragment.Length != 0 ||
            !Path.IsPathFullyQualified(address.LocalPath))
            throw Refuse("the address must name an absolute polyglot database file");

        try
        {
            var path = Path.GetFullPath(address.LocalPath);
            if (File.Exists(path)) path = new FileInfo(path).ResolveLinkTarget(true)?.FullName ?? path;
            var database = OpenFile(path);
            var id = Guid.NewGuid().ToString("N");
            lock (sessions) sessions.Add(id, new DatabaseSession(path, database));
            return Task.FromResult(new Session { Id = id, Engine = EngineName, Database = path, DefaultSchema = "main",
                ServerVersion = database.ServerVersion, Identifiers = Identifiers() });
        }
        catch (Exception error) when (error is SqliteException or IOException or ArgumentException)
        {
            throw Refuse("the SQLite file could not be opened");
        }
    }

    public override Task<Empty> Close(CloseRequest request, ServerCallContext context)
    {
        lock (sessions)
        {
            if (sessions.Remove(request.SessionId, out var session)) session.Dispose();
        }
        return Task.FromResult(new Empty());
    }

    public override Task<Schema> Inspect(InspectRequest request, ServerCallContext context)
    {
        if (request.Schemas.Any(schema => schema != "main")) throw Refuse("only the main schema is supported");
        lock (sessions)
        {
            var session = Find(request.SessionId);
            try
            {
                return Task.FromResult(Snapshot(session, request.Schemas));
            }
            catch (Exception error) when (error is SqliteException or RpcException)
            {
                throw Refuse("the catalog exceeds the example's schema grammar", StatusCode.FailedPrecondition);
            }
        }
    }

    private static Schema Snapshot(DatabaseSession session, IEnumerable<string> schemas)
    {
        var snapshot = new Schema { Complete = true, Engine = EngineName,
            Coverage = new ModelCoverage { Representation = ValueInput.Types.Representation.Observed } };
        using var catalog = session.Database.CreateCommand();
        catalog.CommandText = "SELECT type, name, sql FROM sqlite_schema WHERE substr(name, 1, 7) <> 'sqlite_' ORDER BY name";
        using var entries = catalog.ExecuteReader();
        while (entries.Read())
        {
            if (entries.GetString(0) != "table") throw Refuse("unsupported catalog object");
            var name = entries.GetString(1);
            var identity = new Reference { Engine = EngineName, Database = session.Path, Kind = "table",
                Name = name, DisplayName = name };
            var table = new Table { Identity = identity, NormalizedIdentity = identity.Clone() };
            table.NormalizedIdentity.Name = name.ToLowerInvariant();
            using var columns = session.Database.CreateCommand();
            columns.CommandText = """SELECT name, type, "notnull", pk FROM pragma_table_info($table) ORDER BY cid""";
            columns.Parameters.AddWithValue("$table", name);
            using var reader = columns.ExecuteReader();
            while (reader.Read())
            {
                var primary = reader.GetInt64(3) != 0;
                table.Columns.Add(new Column { Name = reader.GetString(0), Type = reader.GetString(1),
                    Nullable = reader.GetInt64(2) == 0 && !primary, PrimaryKey = primary });
            }
            if (CreateTable(name, table.Columns).TrimEnd(';') != entries.GetString(2))
                throw Refuse("the stored table has unsupported syntax");
            snapshot.Tables.Add(table);
        }
        foreach (var selector in schemas)
        {
            snapshot.ScopeBindings.Add(new InspectionScopeBinding { Selector = selector, Namespaces =
                { new ModelNamespace { Database = new NamespaceComponent { Source = session.Path, Normalized = session.Path },
                    Schema = new NamespaceComponent(), Catalog = new NamespaceComponent() } } });
        }
        return snapshot;
    }

    public override Task<RenderResult> Render(RenderRequest request, ServerCallContext context)
    {
        RequireEngine(request.Engine);
        var result = new RenderResult { Complete = true };
        foreach (var change in request.Changes)
        {
            if (change.Object is not { Kind: "table", Schema: "" }) throw Refuse("expected an unqualified table");
            var name = change.Object.Name;
            var sql = change.OperationCase switch
            {
                Change.OperationOneofCase.CreateTable when change.CreateTable.Facets.Count == 0 =>
                    CreateTable(name, change.CreateTable.Columns),
                Change.OperationOneofCase.DropTable => $"DROP TABLE {Quote(name)};",
                _ => throw Refuse("only plain table creation and removal are supported"),
            };
            result.Units.Add(new Unit { ChangeId = change.Id, Sql = sql });
        }
        return Task.FromResult(result);
    }

    public override Task<SQLAnalysis> AnalyzeSQL(AnalyzeSQLRequest request, ServerCallContext context)
    {
        RequireEngine(request.Engine);
        return Task.FromResult(new SQLAnalysis { Complete = true, Files = { request.Sources.Select(Analyze) } });
    }

    private static SQLFile Analyze(string source)
    {
        var file = new SQLFile();
        int start = 0;
        uint line = 1;
        while (start < source.Length)
        {
            while (start < source.Length && Whitespace.Contains(source[start]))
            {
                if (source[start++] == '\n') line++;
            }
            if (start == source.Length) break;
            var separator = source.IndexOf(';', start);
            var end = separator < 0 ? source.Length : separator + 1;
            var text = source[start..end].TrimEnd(Whitespace);
            if (!Statement.IsMatch(text) || !text.All(char.IsAscii))
                throw Refuse("the example analyzes only its CREATE TABLE and DROP TABLE grammar");
            var words = Token.Matches(text).Select(match => match.Value).ToArray();
            var canonical = words.Select(word => word.StartsWith('"') ? word : word.ToUpperInvariant()).ToArray();
            file.Statements.Add(new SQLStatement { Start = (uint)start, End = (uint)(start + text.Length), Line = line,
                SourceWords = { words }, Words = { canonical }, Canonical = string.Join(' ', canonical),
                Safety = SQLStatement.Types.Safety.CommonDdl });
            start = end;
        }
        return file;
    }

    public override Task<Execution> Execute(ExecuteRequest request, ServerCallContext context)
    {
        lock (sessions)
        {
            var session = Find(request.SessionId);
            session.CheckLocks();
            if (session.Lost || request.TransactionId.Length != 0)
                return Task.FromResult(new Execution { Outcome = Execution.Types.Outcome.NotStarted });
            uint applied = 0;
            foreach (var unit in request.Units)
            {
                if (!Statement.IsMatch(unit.Sql) || !unit.Sql.All(char.IsAscii)) return Task.FromResult(RefusedExecution(applied));
                try
                {
                    using var statement = session.Database.CreateCommand();
                    statement.CommandText = unit.Sql;
                    statement.ExecuteNonQuery();
                    applied++;
                }
                catch (SqliteException)
                {
                    return Task.FromResult(RefusedExecution(applied));
                }
            }
            return Task.FromResult(new Execution { Outcome = Execution.Types.Outcome.Applied, AppliedCount = applied });
        }
    }

    public override Task<LockResult> TryLock(LockRequest request, ServerCallContext context) =>
        Task.FromResult(Lock(request, LockAction.Try));

    public override Task<LockResult> CheckLock(LockRequest request, ServerCallContext context) =>
        Task.FromResult(Lock(request, LockAction.Check));

    public override Task<LockResult> ReleaseLock(LockRequest request, ServerCallContext context) =>
        Task.FromResult(Lock(request, LockAction.Release));

    private LockResult Lock(LockRequest request, LockAction action)
    {
        if (request.Scope is not { LockId.Length: > 0, Name.Length: > 0 }) throw Refuse("a lock ID and name are required");
        lock (sessions)
        {
            var session = Find(request.Scope.SessionId);
            var fresh = !session.Locks.TryGetValue(request.Scope.LockId, out var record);
            if (fresh)
            {
                record = new LockRecord(request.Scope.Name);
                session.Locks.Add(request.Scope.LockId, record);
            }
            if (record!.Name != request.Scope.Name) throw Refuse("the lock ID already has a name");
            session.CheckLocks();
            if (action == LockAction.Try && fresh && !session.Lost) Acquire(session.Path, record);
            if (action == LockAction.Release)
            {
                record.Dispose();
                if (record.Outcome == LockResult.Types.Outcome.Acquired) record.Outcome = LockResult.Types.Outcome.Released;
                if (record.Outcome == LockResult.Types.Outcome.Busy) record.Outcome = LockResult.Types.Outcome.NotAcquired;
            }

            var outcome = record.Outcome;
            if (action != LockAction.Release && session.Lost) outcome = LockResult.Types.Outcome.Lost;
            if (action == LockAction.Check && outcome == LockResult.Types.Outcome.Busy) outcome = LockResult.Types.Outcome.NotAcquired;
            return new LockResult { Scope = request.Scope, RequestId = request.RequestId, Outcome = outcome };
        }
    }

    private static void Acquire(string path, LockRecord record)
    {
        var key = Convert.ToHexStringLower(SHA256.HashData(Encoding.UTF8.GetBytes(record.Name)));
        try
        {
            record.Database = OpenFile($"{path}.lock-{key}");
            var result = SQLitePCL.raw.sqlite3_exec(record.Database.Handle, "BEGIN IMMEDIATE", out _);
            if (result == SQLitePCL.raw.SQLITE_OK)
            {
                record.Outcome = LockResult.Types.Outcome.Acquired;
                return;
            }
            if ((result & 255) == SQLitePCL.raw.SQLITE_BUSY)
            {
                record.Dispose();
                record.Outcome = LockResult.Types.Outcome.Busy;
                return;
            }
        }
        catch (SqliteException)
        {
            record.Dispose();
            throw Refuse("the lock file could not be used", StatusCode.Unavailable);
        }
        record.Dispose();
        throw Refuse("the lock file could not be used", StatusCode.Unavailable);
    }

    public void Dispose()
    {
        lock (sessions)
        {
            foreach (var session in sessions.Values) session.Dispose();
            sessions.Clear();
        }
    }

    private DatabaseSession Find(string id) =>
        sessions.TryGetValue(id, out var session) ? session : throw Refuse("the session is closed or unknown", StatusCode.NotFound);

    private static SqliteConnection OpenFile(string path)
    {
        var options = new SqliteConnectionStringBuilder { DataSource = path, Pooling = false, DefaultTimeout = 1 };
        var database = new SqliteConnection(options.ToString());
        try { database.Open(); return database; }
        catch { database.Dispose(); throw; }
    }

    private static Execution RefusedExecution(uint applied) => new() { AppliedCount = applied,
        Outcome = applied == 0 ? Execution.Types.Outcome.NotApplied : Execution.Types.Outcome.Partial };

    private static IdentifierRules Identifiers() => new()
    {
        TableNames = IdentifierRules.Types.Comparison.AsciiCaseInsensitive,
        ColumnNames = IdentifierRules.Types.Comparison.AsciiCaseInsensitive,
        IndexNames = IdentifierRules.Types.Comparison.AsciiCaseInsensitive,
        IndexNamespace = IdentifierRules.Types.IndexNamespace.Schema,
    };

    private static void RequireEngine(string engine)
    {
        if (engine != EngineName) throw Refuse("unknown engine");
    }

    private static string Quote(string identifier)
    {
        var quoted = $"\"{identifier}\"";
        return Name.IsMatch(quoted) ? quoted : throw Refuse("a name must use ASCII letters, digits, or underscores");
    }

    private static string CreateTable(string name, IEnumerable<Column> columns)
    {
        var definitions = new List<string>();
        var primaryKeys = 0;
        foreach (var column in columns)
        {
            var kind = column.Type.ToUpperInvariant();
            if (kind is not ("INTEGER" or "TEXT" or "REAL" or "BLOB") ||
                column.HasDefaultExpression || column.Facets.Count != 0 || column.Observed is not null)
                throw Refuse("unsupported column type, default or facet");
            if (column.PrimaryKey && (kind != "INTEGER" || column.Nullable || ++primaryKeys > 1))
                throw Refuse("a table supports one INTEGER NOT NULL primary key");
            definitions.Add($"{Quote(column.Name)} {kind}{(column.Nullable ? "" : " NOT NULL")}{(column.PrimaryKey ? " PRIMARY KEY" : "")}");
        }
        if (definitions.Count == 0) throw Refuse("a table needs columns");
        return $"CREATE TABLE {Quote(name)} ({string.Join(", ", definitions)});";
    }

    private static RpcException Refuse(string message, StatusCode code = StatusCode.InvalidArgument) => new(new Status(code, message));

    private enum LockAction { Try, Check, Release }

    private sealed class DatabaseSession(string path, SqliteConnection database) : IDisposable
    {
        public string Path { get; } = path;
        public SqliteConnection Database { get; } = database;
        public Dictionary<string, LockRecord> Locks { get; } = new();
        public bool Lost { get; private set; }

        public void CheckLocks()
        {
            foreach (var record in Locks.Values)
            {
                if (record.Outcome == LockResult.Types.Outcome.Acquired &&
                    (record.Database is null || SQLitePCL.raw.sqlite3_get_autocommit(record.Database.Handle) != 0))
                {
                    record.Outcome = LockResult.Types.Outcome.Lost;
                    Lost = true;
                }
            }
        }

        public void Dispose()
        {
            foreach (var record in Locks.Values) record.Dispose();
            Database.Dispose();
        }
    }

    private sealed class LockRecord(string name) : IDisposable
    {
        public string Name { get; } = name;
        public LockResult.Types.Outcome Outcome { get; set; } = LockResult.Types.Outcome.NotAcquired;
        public SqliteConnection? Database { get; set; }
        public void Dispose()
        {
            Database?.Dispose();
            Database = null;
        }
    }
}
