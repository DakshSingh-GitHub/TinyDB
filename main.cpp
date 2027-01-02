#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#if !defined(_WIN32)
#include <csignal>
#include <termios.h>
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>

#include "tdb/cli/pg_proxy.hpp"
#include "tdb/cli/remote_client.hpp"
#include "tdb/database.hpp"
#include "tdb/server/wire_server.hpp"
#include "tdb/version.hpp"

namespace {

using namespace tdb;

std::string trim(std::string_view sv)
{
    std::size_t start = 0;
    while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start])) != 0) {
        ++start;
    }
    std::size_t end = sv.size();
    while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1])) != 0) {
        --end;
    }
    return std::string(sv.substr(start, end - start));
}

std::string format_duration(double ms)
{
    std::ostringstream oss;
    if (ms < 1.0) {
        oss << std::fixed << std::setprecision(1) << (ms * 1000.0) << " µs";
    } else {
        oss << std::fixed << std::setprecision(2) << ms << " ms";
    }
    return oss.str();
}

void print_table(const std::vector<std::string>& headers,
                 const std::vector<std::vector<std::string>>& rows,
                 const std::vector<bool>& right_align = {})
{
    const std::size_t ncols = headers.size();
    if (ncols == 0) {
        return;
    }

    std::vector<std::size_t> widths(ncols, 0);
    for (std::size_t c = 0; c < ncols; ++c) {
        widths[c] = headers[c].size();
    }
    for (const auto& row : rows) {
        for (std::size_t c = 0; c < ncols && c < row.size(); ++c) {
            widths[c] = std::max(widths[c], row[c].size());
        }
    }

    auto print_border = [&](const char* left, const char* mid, const char* right) {
        std::cout << left;
        for (std::size_t c = 0; c < ncols; ++c) {
            for (std::size_t i = 0; i < widths[c] + 2; ++i) {
                std::cout << "─";
            }
            std::cout << (c + 1 < ncols ? mid : right);
        }
        std::cout << "\n";
    };

    auto print_row = [&](const std::vector<std::string>& cols, bool use_align) {
        std::cout << "│";
        for (std::size_t c = 0; c < ncols; ++c) {
            const std::string& cell = (c < cols.size()) ? cols[c] : "";
            const bool ralign = use_align && c < right_align.size() && right_align[c];
            const std::size_t pad = widths[c] - cell.size();
            std::cout << ' ';
            if (ralign) {
                std::cout << std::string(pad, ' ') << cell;
            } else {
                std::cout << cell << std::string(pad, ' ');
            }
            std::cout << " │";
        }
        std::cout << "\n";
    };

    print_border("┌", "┬", "┐");
    print_row(headers, false);
    print_border("├", "┼", "┤");
    for (const auto& row : rows) {
        print_row(row, true);
    }
    print_border("└", "┴", "┘");
}

enum class OutputFormat { Table, Csv, Json };

struct RemoteReplState {
    bool active{false};
    std::string url;
    std::string token;
    std::string db_name;
    std::string role;
    std::string session_id;
    bool in_transaction{false};
};

struct ReplOptions {
    OutputFormat format{OutputFormat::Table};
    bool show_timing{true};
    RemoteReplState remote{};
};

void print_repl_help();

void print_remote_query_result(const cli::RemoteQueryResult& res)
{
    if (!res.ok) {
        std::cerr << "Error: " << (res.error.empty() ? "Query failed" : res.error) << "\n";
        return;
    }
    if (res.kind == "result_set") {
        std::vector<std::vector<std::string>> rows;
        rows.reserve(res.cells.size());
        for (const auto& r : res.cells) {
            std::vector<std::string> line;
            line.reserve(r.size());
            for (const auto& c : r) {
                line.push_back(c.is_null ? "NULL" : c.text);
            }
            rows.push_back(std::move(line));
        }
        std::vector<bool> align(res.columns.size(), false);
        for (std::size_t i = 0; i < res.column_types.size() && i < align.size(); ++i) {
            align[i] = (res.column_types[i] == "INT64" || res.column_types[i] == "DOUBLE" ||
                        res.column_types[i] == "NUMERIC");
        }
        print_table(res.columns, rows, align);
        std::cout << "(" << rows.size() << (rows.size() == 1 ? " row" : " rows")
                  << ", " << std::fixed << std::setprecision(2) << res.elapsed_ms << " ms)\n";
    } else {
        if (!res.message.empty()) {
            std::cout << res.message << "\n";
        } else {
            std::cout << "OK (" << res.affected_rows << " rows affected)\n";
        }
    }
}

void close_remote_session(RemoteReplState& remote)
{
    if (!remote.active && remote.session_id.empty()) {
        return;
    }
    if (!remote.session_id.empty() && !remote.url.empty() && !remote.token.empty()) {
        cli::RemoteClient client(remote.url, remote.token);
        (void)client.close_session(remote.session_id);
    }
    remote.session_id.clear();
    remote.in_transaction = false;
    remote.active = false;
}

std::string upper_keyword_prefix(std::string_view sql)
{
    const std::string t = trim(sql);
    std::string out;
    out.reserve(16);
    for (char c : t) {
        if (std::isspace(static_cast<unsigned char>(c)) != 0 || c == ';') {
            break;
        }
        out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        if (out.size() >= 16) {
            break;
        }
    }
    return out;
}

void execute_remote_repl_sql(RemoteReplState& remote, std::string_view sql)
{
    cli::RemoteClient client(remote.url, remote.token);
    const auto res = client.query(remote.db_name, std::string(sql), {}, remote.session_id);
    if (!res.session_id.empty()) {
        remote.session_id = res.session_id;
    }
    const std::string kw = upper_keyword_prefix(sql);
    if (res.ok) {
        if (kw == "BEGIN") {
            remote.in_transaction = true;
        } else if (kw == "COMMIT" || kw == "ROLLBACK") {
            remote.in_transaction = false;
        }
    }
    print_remote_query_result(res);
}

void print_remote_table_schema(const cli::RemoteTableInfo& t)
{
    std::vector<std::vector<std::string>> rows;
    rows.reserve(t.columns.size());
    for (const auto& c : t.columns) {
        std::string key_info;
        if (c.primary_key) {
            key_info = "PRIMARY KEY";
        } else if (c.indexed) {
            key_info = "INDEX";
        }
        rows.push_back({c.name, c.type, c.nullable ? "YES" : "NO", key_info});
    }
    print_table({"column", "type", "nullable", "key"}, rows, {false, false, false, false});
}

bool handle_remote_dot_command(RemoteReplState& remote, std::string_view raw_line)
{
    std::istringstream iss{std::string(raw_line)};
    std::string cmd;
    iss >> cmd;

    if (cmd == ".exit" || cmd == ".quit") {
        close_remote_session(remote);
        return false;
    }
    if (cmd == ".help") {
        print_repl_help();
        return true;
    }
    cli::RemoteClient client(remote.url, remote.token);
    if (cmd == ".ping") {
        const auto h = client.health();
        if (h.ok) {
            std::cout << "PONG (scope=" << h.db_scope << ", role=" << h.role << ")\n";
        } else {
            std::cerr << "Error: " << h.error << "\n";
        }
        return true;
    }
    if (cmd == ".dbs") {
        const auto dbs = client.list_databases();
        if (!dbs.ok) {
            std::cerr << "Error: " << dbs.error << "\n";
        } else if (dbs.databases.empty()) {
            std::cout << "(no remote databases)\n";
        } else {
            std::vector<std::vector<std::string>> rows;
            for (const auto& d : dbs.databases) {
                rows.push_back({d.name, std::to_string(d.size_bytes)});
            }
            print_table({"database", "size_bytes"}, rows, {false, true});
        }
        return true;
    }
    if (cmd == ".tables" || cmd == ".schema") {
        const auto sc = client.schema(remote.db_name, remote.session_id);
        if (!sc.session_id.empty()) {
            remote.session_id = sc.session_id;
        }
        if (!sc.ok) {
            std::cerr << "Error: " << sc.error << "\n";
            return true;
        }
        if (cmd == ".tables") {
            if (sc.tables.empty()) {
                std::cout << "(no tables)\n";
            } else {
                std::vector<std::vector<std::string>> rows;
                for (const auto& t : sc.tables) {
                    rows.push_back({t.name});
                }
                print_table({"table_name"}, rows, {false});
            }
        } else {
            std::string filter;
            iss >> filter;
            bool found = false;
            for (const auto& t : sc.tables) {
                if (!filter.empty() && t.name != filter) {
                    continue;
                }
                found = true;
                std::cout << "TABLE " << t.name << ":\n";
                std::vector<std::vector<std::string>> rows;
                for (const auto& c : t.columns) {
                    rows.push_back({c.name, c.type, c.nullable ? "YES" : "NO",
                                    c.primary_key ? "PK" : (c.indexed ? "IDX" : "")});
                }
                print_table({"column", "type", "nullable", "key"}, rows,
                            {false, false, false, false});
            }
            if (!found) {
                std::cerr << (filter.empty() ? "(no tables)\n"
                                             : ("Error: Table '" + filter + "' not found\n"));
            }
        }
        return true;
    }
    std::cerr << "Command '" << cmd << "' is not available in remote mode. Use '/disconnect-remote' or '/connect-local <path>' to switch back.\n";
    return true;
}

std::string csv_escape(std::string_view field)
{
    const bool needs_quotes =
        field.find_first_of(",\"\n\r") != std::string_view::npos;
    if (!needs_quotes) {
        return std::string(field);
    }
    std::string out = "\"";
    for (char c : field) {
        if (c == '"') {
            out += "\"\"";
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
    return out;
}

std::string json_escape(std::string_view s)
{
    std::string out = "\"";
    for (char raw_c : s) {
        const auto c = static_cast<unsigned char>(raw_c);
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                std::ostringstream oss;
                oss << "\\u00" << std::hex << std::setw(2) << std::setfill('0')
                    << static_cast<int>(c);
                out += oss.str();
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

std::string sql_literal(const Value& v)
{
    if (is_null(v)) {
        return "NULL";
    }
    switch (value_type(v)) {
    case DataType::INT64:
    case DataType::DOUBLE:
    case DataType::BOOL:
        return value_to_string(v);
    case DataType::VARCHAR:
    case DataType::TIMESTAMP:
    case DataType::DATE:
    case DataType::JSON:
    case DataType::NUMERIC:
    case DataType::UUID: {
        const std::string s = value_to_string(v);
        std::string out = "'";
        for (char c : s) {
            if (c == '\'') {
                out += "''";
            } else {
                out.push_back(c);
            }
        }
        out.push_back('\'');
        return out;
    }
    case DataType::BLOB: {
        const std::string hex = value_to_string(v);
        return "X'" + (hex.size() >= 2 ? hex.substr(2) : hex) + "'";
    }
    case DataType::NULL_TYPE:
        return "NULL";
    }
    return "NULL";
}

void print_query_result(const QueryResult& res, const ReplOptions& opts = {})
{
    if (!res.columns.empty()) {
        if (opts.format == OutputFormat::Csv) {
            for (std::size_t c = 0; c < res.columns.size(); ++c) {
                if (c > 0) std::cout << ',';
                std::cout << csv_escape(res.columns[c]);
            }
            std::cout << '\n';
            for (const auto& row : res.rows) {
                for (std::size_t c = 0; c < row.size(); ++c) {
                    if (c > 0) std::cout << ',';
                    std::cout << csv_escape(value_to_string(row[c]));
                }
                std::cout << '\n';
            }
            return;
        }

        if (opts.format == OutputFormat::Json) {
            std::cout << "[\n";
            for (std::size_t r = 0; r < res.rows.size(); ++r) {
                std::cout << "  {";
                for (std::size_t c = 0; c < res.columns.size(); ++c) {
                    if (c > 0) std::cout << ", ";
                    std::cout << json_escape(res.columns[c]) << ": ";
                    const Value& val = res.rows[r][c];
                    if (is_null(val)) {
                        std::cout << "null";
                    } else if (value_type(val) == DataType::VARCHAR) {
                        std::cout << json_escape(std::get<std::string>(val));
                    } else {
                        std::cout << value_to_string(val);
                    }
                }
                std::cout << "}" << (r + 1 < res.rows.size() ? "," : "") << "\n";
            }
            std::cout << "]\n";
            return;
        }

        std::vector<std::vector<std::string>> cells;
        cells.reserve(res.rows.size());
        std::vector<bool> right_align(res.columns.size(), true);

        for (const auto& tuple : res.rows) {
            std::vector<std::string> row;
            row.reserve(tuple.size());
            for (std::size_t c = 0; c < tuple.size(); ++c) {
                const auto t = value_type(tuple[c]);
                if (t == DataType::VARCHAR || t == DataType::BOOL) {
                    right_align[c] = false;
                }
                row.push_back(value_to_string(tuple[c]));
            }
            cells.push_back(std::move(row));
        }

        print_table(res.columns, cells, right_align);
        if (opts.show_timing) {
            std::cout << "(" << res.rows.size() << " row" << (res.rows.size() == 1 ? "" : "s")
                      << (res.used_index ? ", index scan" : "") << ", "
                      << format_duration(res.elapsed_ms) << ")\n";
        }
    } else {
        std::cout << (res.message.empty() ? "OK" : res.message);
        if (opts.show_timing) {
            std::cout << " (" << format_duration(res.elapsed_ms) << ")";
        }
        std::cout << "\n";
    }
}

void print_schema(const TableInfo& t)
{
    std::cout << "CREATE TABLE " << t.name << " (\n";
    for (std::size_t i = 0; i < t.columns.size(); ++i) {
        const auto& c = t.columns[i];
        std::cout << "  " << c.name << " " << data_type_to_string(c.type);
        if (c.primary_key) {
            std::cout << " PRIMARY KEY";
        } else if (!c.nullable) {
            std::cout << " NOT NULL";
        }
        std::cout << (i + 1 < t.columns.size() ? "," : "") << "\n";
    }
    std::cout << ");\n";
    for (const auto& idx : t.indexes) {
        std::cout << "CREATE " << (idx.is_unique ? "UNIQUE " : "") << "INDEX " << idx.name
                  << " ON " << idx.table_name << " (" << idx.column_name << ");\n";
    }
}

void print_cli_help()
{
    std::cout << "TDB " << tdb::version() << " - Embedded ACID SQL Database Engine\n\n"
              << "Usage:\n"
              << "  tdb [--db <path>] [--user <name>] [--password <pass>] [--exec \"<sql>\"] "
                 "[--version] [--help]\n"
              << "  tdb serve <db_path> [--host 127.0.0.1] [--port 9090] "
                 "[--max-connections 64] [--encryption-key-env <ENV>] "
                 "[--require-auth] [--allow-insecure-no-auth] "
                 "[--tls-cert <pem>] [--tls-key <pem>] [--require-tls]\n"
              << "  tdb login [--url https://tdb-studio.web.app] [--token <pat>]\n"
              << "  tdb connect <db-name> [--url <url>] [--token <pat>] [--exec \"<sql>\"]\n"
              << "  tdb proxy <db-name> [--listen 127.0.0.1:5433] [--url <url>] [--token <pat>]\n"
              << "  tdb backup <source_db> <dest_db> [--encryption-key-env <ENV>]\n\n"
              << "Options:\n"
              << "  --db <path>        Database file path (default: tdb.db)\n"
              << "  --user <name>      Username for authentication\n"
              << "  --password <pass>  Password for authentication\n"
              << "  --exec \"<sql>\"     Execute SQL statement(s) non-interactively and exit\n"
              << "  --version          Print version and exit\n"
              << "  --help, -h         Show this help message\n";
}

void print_repl_help()
{
    std::cout << "Dot-commands:\n"
              << "  .tables                    List all tables in the active database\n"
              << "  .schema [table]            Show DDL schema for one table or all tables\n"
              << "  .checkpoint                Flush dirty pages and checkpoint WAL (admin, local)\n"
              << "  .stats                     Display storage and buffer pool statistics (local)\n"
              << "  .ping                      Ping the remote TDB server (remote)\n"
              << "  .dbs                       List remote databases available to your token (remote)\n"
              << "  .tdb-user <u> <p> <role>   Create or update a global parent user (tdb only)\n"
              << "  .tdb-switch <u> <p>        Switch to a global parent user\n"
              << "  .help                      Show this help message\n"
              << "  .exit / .quit              Exit TDB cleanly\n\n"
              << "Slash-commands:\n"
              << "  /clear (/cls)              Clear the terminal screen\n"
              << "  /connect-local <path>      Connect or switch to a local database file\n"
              << "  /connect-remote <db-name>  Connect to a remote database (requires tdb login)\n"
              << "  /disconnect-remote         Disconnect remote DB and return to local database\n"
              << "  /list-remote               List all databases on the remote Tdb Net web app\n"
              << "  /savedb <name>             Save temp tdb.db as <name>.db (or rename DB)\n"
              << "  /desc <table> (/describe)  Show columns, types, constraints, and indexes\n"
              << "  /indexes [table] (/idx)    List B+ Tree indexes for one or all tables\n"
              << "  /count [table]             Show row counts for one or all tables\n"
              << "  /explain <sql>             Show Volcano execution plan without running SQL\n"
              << "  /dump [table] [file.sql]   Export DDL + INSERT statements (admin)\n"
              << "  /format <table|csv|json>   Set query result output format\n"
              << "  /timing [on|off]           Toggle or show execution timing footer\n"
              << "  /wal                       Show WAL LSNs and startup recovery statistics\n"
              << "  /history [clear] (/hist)   Show or clear session SQL history\n"
              << "  /run <file> (/source)      Execute SQL statements/commands from a file\n"
              << "  /export <file.csv> <sql>   Export SELECT query results to CSV\n"
              << "  /create-user <u> <p> <r> [{}] Create or update a DB user (admin)\n"
              << "  /alter-user <u> <p> <a> <v> Alter user username, role, or password (admin)\n"
              << "  /user                      List database users and roles (admin)\n"
              << "  /switch-user <u> <p>       Switch to another user account\n"
              << "  /whoami                    Show current authenticated user and role\n"
              << "  /help (/?)                 Show this help message\n"
              << "  /exit / /quit              Exit TDB cleanly\n\n"
              << "Terminate SQL statements with ';'. Multi-line SQL is supported.\n";
}

bool has_statement_terminator(std::string_view sql)
{
    bool in_single_quote = false;
    bool in_line_comment = false;
    for (std::size_t i = 0; i < sql.size(); ++i) {
        const char c = sql[i];
        if (in_line_comment) {
            if (c == '\n') {
                in_line_comment = false;
            }
            continue;
        }
        if (in_single_quote) {
            if (c == '\'') {
                if (i + 1 < sql.size() && sql[i + 1] == '\'') {
                    ++i;
                } else {
                    in_single_quote = false;
                }
            }
            continue;
        }
        if (c == '-' && i + 1 < sql.size() && sql[i + 1] == '-') {
            in_line_comment = true;
            ++i;
            continue;
        }
        if (c == '\'') {
            in_single_quote = true;
            continue;
        }
        if (c == ';') {
            return true;
        }
    }
    return false;
}

bool is_interactive_tty();

class EchoOffGuard {
public:
    EchoOffGuard()
    {
#if !defined(_WIN32)
        if (is_interactive_tty() && ::tcgetattr(STDIN_FILENO, &orig_) == 0) {
            termios no_echo = orig_;
            no_echo.c_lflag &= ~static_cast<tcflag_t>(ECHO);
            if (::tcsetattr(STDIN_FILENO, TCSANOW, &no_echo) == 0) {
                active_ = true;
            }
        }
#endif
    }

    ~EchoOffGuard()
    {
#if !defined(_WIN32)
        if (active_) {
            (void)::tcsetattr(STDIN_FILENO, TCSANOW, &orig_);
        }
#endif
    }

    EchoOffGuard(const EchoOffGuard&) = delete;
    EchoOffGuard& operator=(const EchoOffGuard&) = delete;

private:
#if !defined(_WIN32)
    termios orig_{};
    bool active_{false};
#endif
};

bool read_password_masked(std::string_view prompt, std::string& out_password)
{
    std::cout << prompt << std::flush;
    const bool tty = is_interactive_tty();
    {
        EchoOffGuard guard;
        if (!std::getline(std::cin, out_password)) {
            if (tty) {
                std::cout << "\n";
            }
            return false;
        }
    }
    if (tty) {
        std::cout << "\n";
    }
    if (!out_password.empty() && out_password.back() == '\r') {
        out_password.pop_back();
    }
    return true;
}

bool prompt_login_attempts(Session& session)
{
    constexpr int kMaxAttempts = 3;
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        std::cout << "username: " << std::flush;
        std::string uname;
        if (!std::getline(std::cin, uname)) {
            return false;
        }
        uname = trim(uname);

        std::string pw;
        if (!read_password_masked("password: ", pw)) {
            return false;
        }

        auto res = session.authenticate(uname, pw);
        if (res) {
            return true;
        }
        std::cerr << "Error [" << error_code_to_string(res.error().code)
                  << "]: " << res.error().message << "\n";
    }
    std::cerr << "Authentication failed.\n";
    return false;
}

bool perform_startup_auth(Session& session, const std::optional<std::string>& cli_user,
                          const std::optional<std::string>& cli_password)
{
    if (!auth::master_user_exists()) {
        while (true) {
            std::string pw;
            if (!read_password_masked("tdb > set a password for tdb: ", pw)) {
                std::cerr << "Error: Master password setup aborted.\n";
                return false;
            }
            if (pw.empty()) {
                std::cerr << "Error: Password cannot be empty.\n";
                continue;
            }
            auto created = auth::create_master_user(pw);
            if (!created) {
                std::cerr << "Error [" << error_code_to_string(created.error().code)
                          << "]: " << created.error().message << "\n";
                return false;
            }
            auto auth_res = session.authenticate(auth::kMasterUsername, pw);
            if (!auth_res) {
                std::cerr << "Error [" << error_code_to_string(auth_res.error().code)
                          << "]: " << auth_res.error().message << "\n";
                return false;
            }
            std::cout << "tdb > password set\n";
            return true;
        }
    }

    if (cli_user.has_value() && cli_password.has_value()) {
        auto auth_res = session.authenticate(*cli_user, *cli_password);
        if (!auth_res) {
            std::cerr << "Error [" << error_code_to_string(auth_res.error().code)
                      << "]: " << auth_res.error().message << "\n";
            return false;
        }
        return true;
    }

    if (cli_user.has_value()) {
        constexpr int kMaxAttempts = 3;
        for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
            std::string pw;
            if (!read_password_masked("password: ", pw)) {
                return false;
            }
            auto auth_res = session.authenticate(*cli_user, pw);
            if (auth_res) {
                return true;
            }
            std::cerr << "Error [" << error_code_to_string(auth_res.error().code)
                      << "]: " << auth_res.error().message << "\n";
        }
        std::cerr << "Authentication failed.\n";
        return false;
    }

    return prompt_login_attempts(session);
}

std::vector<std::string> visible_tables_for_session(const Database& db, const Session& session)
{
    std::vector<std::string> tables = db.list_tables();
    std::erase_if(tables, [&](const std::string& name) {
        return !session.principal().can_access_table(name);
    });
    return tables;
}

bool check_table_scope(const Session& session, std::string_view table_name)
{
    if (auth::is_internal_table(table_name) || !session.principal().can_access_table(table_name)) {
        std::cerr << "Error [PermissionDenied]: Permission denied for table '" << table_name
                  << "'\n";
        return false;
    }
    return true;
}

bool handle_dot_command(Database& db, Session& session, std::string_view raw_line)
{
    std::istringstream iss{std::string(raw_line)};
    std::string cmd;
    iss >> cmd;

    if (cmd == ".exit" || cmd == ".quit") {
        return false;
    }
    if (cmd == ".help") {
        print_repl_help();
        return true;
    }
    if (cmd == ".tables") {
        const auto tables = visible_tables_for_session(db, session);
        if (tables.empty()) {
            std::cout << "(no tables)\n";
        } else {
            std::vector<std::vector<std::string>> rows;
            for (const auto& t : tables) {
                rows.push_back({t});
            }
            print_table({"table_name"}, rows, {false});
        }
        return true;
    }
    if (cmd == ".schema") {
        std::string target;
        iss >> target;
        if (!target.empty()) {
            if (!check_table_scope(session, target)) {
                return true;
            }
            auto schema = db.table_schema(target);
            if (!schema) {
                std::cerr << "Error: Table '" << target << "' not found\n";
            } else {
                print_schema(*schema);
            }
        } else {
            const auto tables = visible_tables_for_session(db, session);
            if (tables.empty()) {
                std::cout << "(no tables)\n";
            }
            for (const auto& name : tables) {
                if (auto schema = db.table_schema(name)) {
                    print_schema(*schema);
                }
            }
        }
        return true;
    }
    if (cmd == ".checkpoint") {
        if (auto res = session.checkpoint(); !res) {
            std::cerr << "Error [" << error_code_to_string(res.error().code)
                      << "]: " << res.error().message << "\n";
        } else {
            std::cout << "Checkpoint completed.\n";
        }
        return true;
    }
    if (cmd == ".stats") {
        const auto s = db.stats();
        const uint64_t total_lookups = s.buffer_hits + s.buffer_misses;
        const double hit_ratio =
            total_lookups > 0 ? (100.0 * static_cast<double>(s.buffer_hits) /
                                 static_cast<double>(total_lookups))
                              : 0.0;
        std::ostringstream ratio_str;
        ratio_str << std::fixed << std::setprecision(1) << hit_ratio << "%";

        print_table(
            {"metric", "value"},
            {
                {"db_path", s.db_path.string()},
                {"pages", std::to_string(s.num_pages)},
                {"wal_bytes", std::to_string(s.wal_bytes)},
                {"tables", std::to_string(s.table_count)},
                {"buffer_pool_frames", std::to_string(s.buffer_pool_size)},
                {"buffer_hits", std::to_string(s.buffer_hits)},
                {"buffer_misses", std::to_string(s.buffer_misses)},
                {"buffer_hit_ratio", ratio_str.str()},
                {"buffer_evictions", std::to_string(s.buffer_evictions)},
                {"disk_pages_read", std::to_string(s.pages_read)},
                {"disk_pages_written", std::to_string(s.pages_written)},
                {"active_transaction", s.in_transaction ? "yes" : "no"},
            },
            {false, true});
        return true;
    }
    if (cmd == ".tdb-user") {
        if (session.principal().role != UserRole::ParentSuperuser &&
            session.principal().role != UserRole::System) {
            std::cerr << "Error [PermissionDenied]: .tdb-user requires parent superuser (tdb) "
                         "privileges\n";
            return true;
        }
        std::string username;
        std::string password;
        std::string role_str;
        iss >> username >> password >> role_str;
        std::string extra;
        std::getline(iss, extra);
        extra = trim(extra);

        if (username.empty() || password.empty() || role_str.empty()) {
            std::cerr << "Usage: .tdb-user <username> <password> <admin|editor|viewer>\n";
            return true;
        }
        if (!extra.empty()) {
            std::cerr << "Error [InvalidArgument]: .tdb-user does not accept table scope "
                         "parameters\n";
            return true;
        }
        const auto role_opt = auth::parse_user_role(role_str);
        if (!role_opt.has_value()) {
            std::cerr << "Error [InvalidArgument]: Invalid role '" << role_str
                      << "'. Must be admin, editor, or viewer.\n";
            return true;
        }
        auto res = auth::upsert_parent_user(username, password, *role_opt);
        if (!res) {
            std::cerr << "Error [" << error_code_to_string(res.error().code)
                      << "]: " << res.error().message << "\n";
            return true;
        }
        std::cout << "Parent user '" << username << "' saved with role "
                  << auth::role_to_string(*role_opt) << " (applies to all databases).\n";
        return true;
    }
    if (cmd == ".tdb-switch") {
        if (session.in_transaction()) {
            std::cerr << "Error: Active transaction in progress. COMMIT or ROLLBACK before "
                         "switching users.\n";
            return true;
        }
        std::string username;
        std::string password;
        iss >> username >> password;
        if (username.empty() || password.empty()) {
            std::cerr << "Usage: .tdb-switch <username> <password>\n";
            return true;
        }
        auto res = auth::authenticate_parent_user(username, password);
        if (!res) {
            std::cerr << "Error [" << error_code_to_string(res.error().code)
                      << "]: " << res.error().message << "\n";
            return true;
        }
        if (!res->has_value()) {
            std::cerr << "Error [PermissionDenied]: Invalid parent username or password\n";
            return true;
        }
        session.set_principal(std::move(**res));
        std::cout << "Switched to parent user '" << session.principal().display_name() << "' ("
                  << auth::role_to_string(session.principal().role) << ").\n";
        return true;
    }

    std::cerr << "Unknown dot-command: " << cmd << " (try .help)\n";
    return true;
}

std::string make_repl_prompt(const std::filesystem::path& db_path, std::string_view username,
                             bool in_transaction, const RemoteReplState* remote = nullptr)
{
    if (remote != nullptr && remote->active) {
        return "tdb [remote] (" + remote->db_name + ", " +
               (remote->role.empty() ? "remote" : remote->role) +
               (remote->in_transaction ? ")* > " : ") > ");
    }
    std::string name = db_path.stem().string();
    if (name.empty()) {
        name = db_path.filename().string();
    }
    if (name.empty()) {
        name = db_path.string();
    }
    return "tdb (" + name + ", " + std::string(username) +
           (in_transaction ? ")* > " : ") > ");
}

void remove_db_files(const std::filesystem::path& db_path)
{
    std::error_code ec;
    std::filesystem::remove(db_path, ec);
    std::filesystem::remove(std::filesystem::path(db_path.string() + ".wal"), ec);
}

void close_and_cleanup_if_empty(std::unique_ptr<Database>& db_ptr,
                                const std::filesystem::path& db_path)
{
    if (!db_ptr) {
        return;
    }
    const auto s = db_ptr->stats();
    const bool is_empty = (s.table_count == 0 && s.num_pages <= 1);
    db_ptr.reset();
    if (is_empty) {
        remove_db_files(db_path);
    }
}

bool handle_slash_command(std::unique_ptr<Database>& db_ptr,
                          std::unique_ptr<Session>& session_ptr, std::filesystem::path& db_path,
                          std::string_view raw_line, std::vector<std::string>& history,
                          ReplOptions& opts, int run_depth = 0);

bool run_sql_stream(std::unique_ptr<Database>& db_ptr, std::unique_ptr<Session>& session_ptr,
                    std::filesystem::path& db_path, std::istream& in, bool show_prompts,
                    std::vector<std::string>& history, ReplOptions& opts, int run_depth)
{
    std::string buffer;
    std::string line;
    while (true) {
        if (show_prompts) {
            std::cout << (buffer.empty()
                              ? make_repl_prompt(db_path, session_ptr->principal().display_name(),
                                                 session_ptr->in_transaction(), &opts.remote)
                              : "   ...> ")
                      << std::flush;
        }
        if (!std::getline(in, line)) {
            if (show_prompts) {
                std::cout << "\n";
            }
            break;
        }

        const std::string trimmed = trim(line);
        if (buffer.empty() && trimmed.empty()) {
            continue;
        }

        if (buffer.empty() && trimmed[0] == '.') {
            const bool keep_going = opts.remote.active
                                        ? handle_remote_dot_command(opts.remote, trimmed)
                                        : handle_dot_command(*db_ptr, *session_ptr, trimmed);
            if (!keep_going) {
                return false;
            }
            continue;
        }

        if (buffer.empty() && trimmed[0] == '/') {
            if (!handle_slash_command(db_ptr, session_ptr, db_path, trimmed, history, opts,
                                      run_depth)) {
                return false;
            }
            continue;
        }

        if (!buffer.empty()) {
            buffer.push_back('\n');
        }
        buffer += line;

        if (!has_statement_terminator(buffer)) {
            continue;
        }

        history.push_back(trim(buffer));
        if (opts.remote.active) {
            execute_remote_repl_sql(opts.remote, buffer);
            buffer.clear();
            continue;
        }
        auto res = session_ptr->execute(buffer);
        buffer.clear();
        if (!res) {
            std::cerr << "Error [" << error_code_to_string(res.error().code)
                      << "]: " << res.error().message << "\n";
        } else {
            print_query_result(*res, opts);
        }
    }
    return true;
}

bool handle_slash_command(std::unique_ptr<Database>& db_ptr,
                          std::unique_ptr<Session>& session_ptr, std::filesystem::path& db_path,
                          std::string_view raw_line, std::vector<std::string>& history,
                          ReplOptions& opts, int run_depth)
{
    Database& db = *db_ptr;
    Session& session = *session_ptr;
    std::istringstream iss{std::string(raw_line)};
    std::string cmd;
    iss >> cmd;
    for (char& c : cmd) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }

    if (cmd == "/exit" || cmd == "/quit") {
        close_remote_session(opts.remote);
        return false;
    }
    if (cmd == "/help" || cmd == "/?") {
        print_repl_help();
        return true;
    }
    if (cmd == "/clear" || cmd == "/cls") {
        std::cout << "\x1b[2J\x1b[H" << std::flush;
        return true;
    }
    if (cmd == "/list-remote") {
        const auto creds = cli::load_credentials();
        if (!creds.has_value()) {
            std::cerr << "Error: Not logged in. Run 'tdb login' with your PAT first.\n";
            return true;
        }
        cli::RemoteClient client(creds->url, creds->token);
        const auto dbs = client.list_databases();
        if (!dbs.ok) {
            std::cerr << "Error: " << (dbs.error.empty() ? ("HTTP " + std::to_string(dbs.http_status)) : dbs.error) << "\n";
            return true;
        }
        if (dbs.databases.empty()) {
            std::cout << "No remote databases found on " << creds->url << ".\n";
            return true;
        }
        std::vector<std::vector<std::string>> rows;
        rows.reserve(dbs.databases.size());
        for (const auto& d : dbs.databases) {
            rows.push_back({d.name, std::to_string(d.size_bytes)});
        }
        std::cout << "Remote databases on " << creds->url << ":\n";
        print_table({"database", "size_bytes"}, rows, {false, true});
        return true;
    }
    if (cmd == "/connect-remote") {
        std::string target;
        std::getline(iss, target);
        target = trim(target);
        if (target.size() >= 2 &&
            ((target.front() == '"' && target.back() == '"') ||
             (target.front() == '\'' && target.back() == '\''))) {
            target = target.substr(1, target.size() - 2);
        }
        if (target.empty()) {
            std::cerr << "Usage: /connect-remote <db-name>\n";
            return true;
        }
        const auto creds = cli::load_credentials();
        if (!creds.has_value()) {
            std::cerr << "Error: Not logged in. Run 'tdb login' with your PAT first.\n";
            return true;
        }
        if (!opts.remote.active && session.in_transaction()) {
            std::cerr << "Error: Active local transaction in progress. COMMIT or ROLLBACK before "
                         "switching to a remote database.\n";
            return true;
        }
        cli::RemoteClient client(creds->url, creds->token);
        const auto health = client.health();
        if (!health.ok) {
            std::cerr << "Remote connection failed: "
                      << (health.error.empty() ? ("HTTP " + std::to_string(health.http_status)) : health.error)
                      << "\n";
            return true;
        }
        const auto sc = client.schema(target);
        if (!sc.ok) {
            std::cerr << "Failed to open remote database '" << target << "': "
                      << (sc.error.empty() ? ("HTTP " + std::to_string(sc.http_status)) : sc.error)
                      << "\n";
            return true;
        }
        close_remote_session(opts.remote);
        opts.remote.active = true;
        opts.remote.url = creds->url;
        opts.remote.token = creds->token;
        opts.remote.db_name = target;
        opts.remote.role = health.role;
        opts.remote.session_id = sc.session_id;
        opts.remote.in_transaction = false;
        std::cout << "Connected to remote database '" << target << "' on " << creds->url
                  << " (role=" << health.role << ").\n";
        return true;
    }
    if (cmd == "/disconnect-remote") {
        if (!opts.remote.active) {
            std::cout << "Not connected to any remote database.\n";
            return true;
        }
        const std::string prev_db = opts.remote.db_name;
        close_remote_session(opts.remote);
        std::cout << "Disconnected from remote database '" << prev_db
                  << "'. Back on local database '" << db_path.string() << "'.\n";
        return true;
    }
    if (cmd == "/connect-local") {
        std::string target;
        std::getline(iss, target);
        target = trim(target);
        if (target.size() >= 2 &&
            ((target.front() == '"' && target.back() == '"') ||
             (target.front() == '\'' && target.back() == '\''))) {
            target = target.substr(1, target.size() - 2);
        }
        if (target.empty()) {
            std::cerr << "Usage: /connect-local <path_to_db>\n";
            return true;
        }
        const bool was_remote = opts.remote.active;
        if (was_remote) {
            close_remote_session(opts.remote);
        }
        if (!was_remote && session.in_transaction()) {
            std::cerr << "Error: Active transaction in progress. COMMIT or ROLLBACK before "
                         "switching databases.\n";
            return true;
        }

        const std::filesystem::path next_path(target);
        std::error_code ec;
        const auto cur_norm = std::filesystem::weakly_canonical(db_path, ec);
        const auto next_norm = std::filesystem::weakly_canonical(next_path, ec);
        if (!was_remote && !ec && cur_norm == next_norm) {
            std::cout << "Already connected to " << db_path.string() << "\n";
            return true;
        }

        const auto cur_stats = db_ptr->stats();
        const bool cur_was_empty = (cur_stats.table_count == 0 && cur_stats.num_pages <= 1);
        const std::filesystem::path prev_path = db_path;
        const AuthPrincipal prev_principal = session.principal();

        session_ptr.reset();
        (void)db_ptr->checkpoint();
        db_ptr.reset();
        auto next_db = Database::open(next_path);
        if (!next_db) {
            std::cerr << "Failed to open '" << next_path.string() << "' ["
                      << error_code_to_string(next_db.error().code)
                      << "]: " << next_db.error().message << "\n";
            auto restore = Database::open(prev_path);
            if (!restore) {
                std::cerr << "Fatal: Could not reopen previous database '" << prev_path.string()
                          << "'\n";
                return false;
            }
            db_ptr = std::move(*restore);
            session_ptr = db_ptr->create_session();
            session_ptr->set_principal(prev_principal);
            return true;
        }
        if (cur_was_empty) {
            remove_db_files(prev_path);
        }
        db_ptr = std::move(*next_db);
        session_ptr = db_ptr->create_session();
        db_path = next_path;
        if (prev_principal.is_parent) {
            session_ptr->set_principal(prev_principal);
        } else {
            std::cout << "Switched database; authenticate as a parent user for '"
                      << db_path.string() << "'.\n";
            constexpr int kMaxAttempts = 3;
            bool authenticated = false;
            for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
                std::cout << "parent username: " << std::flush;
                std::string uname;
                if (!std::getline(std::cin, uname)) {
                    return false;
                }
                uname = trim(uname);

                std::string pw;
                if (!read_password_masked("password: ", pw)) {
                    return false;
                }
                auto auth_res = auth::authenticate_parent_user(uname, pw);
                if (!auth_res) {
                    std::cerr << "Error [" << error_code_to_string(auth_res.error().code)
                              << "]: " << auth_res.error().message << "\n";
                    continue;
                }
                if (auth_res->has_value()) {
                    session_ptr->set_principal(std::move(**auth_res));
                    authenticated = true;
                    break;
                }
                std::cerr << "Error [PermissionDenied]: Invalid parent username or password\n";
            }
            if (!authenticated) {
                std::cerr << "Authentication failed.\n";
                return false;
            }
        }
        std::cout << "Connected to " << db_path.string() << "\n";
        return true;
    }
    if (cmd == "/savedb") {
        std::string target;
        std::getline(iss, target);
        target = trim(target);
        if (target.size() >= 2 &&
            ((target.front() == '"' && target.back() == '"') ||
             (target.front() == '\'' && target.back() == '\''))) {
            target = target.substr(1, target.size() - 2);
        }
        if (target.empty()) {
            std::cerr << "Usage: /savedb <name>\n";
            return true;
        }
        if (session.in_transaction()) {
            std::cerr << "Error: Active transaction in progress. COMMIT or ROLLBACK before "
                         "saving/renaming the database.\n";
            return true;
        }

        const bool is_temp_db = (db_path.filename() == "tdb.db");
        if (!is_temp_db) {
            std::cout << "rename (y/n): " << std::flush;
            std::string answer;
            if (!std::getline(std::cin, answer)) {
                return false;
            }
            answer = auth::to_lower_ascii(trim(answer));
            if (answer != "y" && answer != "yes") {
                std::cout << "Cancelled.\n";
                return true;
            }
        }

        std::filesystem::path target_path(target);
        if (target_path.extension() != ".db") {
            target_path += ".db";
        }
        if (!target_path.has_parent_path() && db_path.has_parent_path()) {
            target_path = db_path.parent_path() / target_path;
        }

        std::error_code ec;
        const auto cur_norm = std::filesystem::weakly_canonical(db_path, ec);
        const auto next_norm = std::filesystem::weakly_canonical(target_path, ec);
        if (!ec && cur_norm == next_norm) {
            std::cout << "Database is already named '" << db_path.string() << "'.\n";
            return true;
        }
        if (std::filesystem::exists(target_path, ec)) {
            std::cerr << "Error: Target database '" << target_path.string()
                      << "' already exists\n";
            return true;
        }

        const AuthPrincipal prev_principal = session.principal();
        const std::filesystem::path prev_path = db_path;
        const std::filesystem::path prev_wal(prev_path.string() + ".wal");
        const std::filesystem::path next_wal(target_path.string() + ".wal");

        session_ptr.reset();
        (void)db_ptr->checkpoint();
        db_ptr.reset();

        std::filesystem::rename(prev_path, target_path, ec);
        if (ec) {
            std::cerr << "Error: Failed to rename '" << prev_path.string() << "' to '"
                      << target_path.string() << "': " << ec.message() << "\n";
            auto restore = Database::open(prev_path);
            if (!restore) {
                std::cerr << "Fatal: Could not reopen '" << prev_path.string() << "'\n";
                return false;
            }
            db_ptr = std::move(*restore);
            session_ptr = db_ptr->create_session();
            session_ptr->set_principal(prev_principal);
            return true;
        }

        if (std::filesystem::exists(prev_wal, ec)) {
            std::filesystem::rename(prev_wal, next_wal, ec);
        }

        auto reopened = Database::open(target_path);
        if (!reopened) {
            std::cerr << "Error [" << error_code_to_string(reopened.error().code)
                      << "]: " << reopened.error().message << "\n";
            return false;
        }
        db_ptr = std::move(*reopened);
        session_ptr = db_ptr->create_session();
        session_ptr->set_principal(prev_principal);
        db_path = target_path;
        std::cout << (is_temp_db ? "Saved database as '" : "Renamed database to '")
                  << db_path.string() << "'.\n";
        return true;
    }
    if (cmd == "/history" || cmd == "/hist") {
        std::string sub;
        iss >> sub;
        for (char& c : sub) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (sub == "clear") {
            history.clear();
            std::cout << "Session history cleared.\n";
            return true;
        }
        if (history.empty()) {
            std::cout << "(no history)\n";
            return true;
        }
        for (std::size_t i = 0; i < history.size(); ++i) {
            std::cout << std::setw(4) << (i + 1) << "  " << history[i] << "\n";
        }
        return true;
    }
    if (cmd == "/desc" || cmd == "/describe") {
        std::string target;
        iss >> target;
        if (target.empty()) {
            std::cerr << "Usage: /desc <table>\n";
            return true;
        }
        if (opts.remote.active) {
            cli::RemoteClient client(opts.remote.url, opts.remote.token);
            const auto sc = client.schema(opts.remote.db_name, opts.remote.session_id);
            if (!sc.session_id.empty()) {
                opts.remote.session_id = sc.session_id;
            }
            if (!sc.ok) {
                std::cerr << "Error: " << sc.error << "\n";
                return true;
            }
            const std::string target_lc = auth::to_lower_ascii(target);
            for (const auto& t : sc.tables) {
                if (auth::to_lower_ascii(t.name) == target_lc) {
                    print_remote_table_schema(t);
                    return true;
                }
            }
            std::cerr << "Error: Table '" << target << "' not found\n";
            return true;
        }
        if (!check_table_scope(session, target)) {
            return true;
        }
        auto schema = db.table_schema(target);
        if (!schema) {
            std::cerr << "Error: Table '" << target << "' not found\n";
            return true;
        }
        std::vector<std::vector<std::string>> rows;
        rows.reserve(schema->columns.size());
        for (const auto& c : schema->columns) {
            std::string key_info;
            if (c.primary_key) {
                key_info = "PRIMARY KEY";
            } else if (const auto idx_it = std::find_if(
                           schema->indexes.begin(), schema->indexes.end(),
                           [&](const IndexInfo& idx) { return idx.column_name == c.name; });
                       idx_it != schema->indexes.end()) {
                key_info = idx_it->is_unique ? "UNIQUE INDEX" : "INDEX";
            }
            rows.push_back({c.name, std::string(data_type_to_string(c.type)),
                            c.nullable ? "YES" : "NO", key_info});
        }
        print_table({"column", "type", "nullable", "key"}, rows, {false, false, false, false});
        return true;
    }
    if (cmd == "/indexes" || cmd == "/idx") {
        std::string target;
        iss >> target;
        if (opts.remote.active) {
            cli::RemoteClient client(opts.remote.url, opts.remote.token);
            const auto sc = client.schema(opts.remote.db_name, opts.remote.session_id);
            if (!sc.session_id.empty()) {
                opts.remote.session_id = sc.session_id;
            }
            if (!sc.ok) {
                std::cerr << "Error: " << sc.error << "\n";
                return true;
            }
            const std::string target_lc = auth::to_lower_ascii(target);
            bool matched_table = target.empty();
            std::vector<std::vector<std::string>> rows;
            for (const auto& t : sc.tables) {
                if (!target.empty() && auth::to_lower_ascii(t.name) != target_lc) {
                    continue;
                }
                matched_table = true;
                for (const auto& c : t.columns) {
                    if (c.primary_key || c.indexed) {
                        rows.push_back({t.name, c.name, c.type, c.primary_key ? "PK" : "INDEX"});
                    }
                }
            }
            if (!matched_table) {
                std::cerr << "Error: Table '" << target << "' not found\n";
            } else if (rows.empty()) {
                std::cout << "(no indexes)\n";
            } else {
                print_table({"table", "column", "type", "key"}, rows, {false, false, false, false});
            }
            return true;
        }
        std::vector<std::string> tables;
        if (!target.empty()) {
            if (!check_table_scope(session, target)) {
                return true;
            }
            if (!db.table_schema(target)) {
                std::cerr << "Error: Table '" << target << "' not found\n";
                return true;
            }
            tables.push_back(target);
        } else {
            tables = visible_tables_for_session(db, session);
        }
        std::vector<std::vector<std::string>> rows;
        for (const auto& tname : tables) {
            if (auto schema = db.table_schema(tname)) {
                for (const auto& idx : schema->indexes) {
                    rows.push_back({idx.name, idx.table_name, idx.column_name,
                                    std::string(data_type_to_string(idx.key_type)),
                                    idx.is_unique ? "yes" : "no",
                                    std::to_string(idx.root_page_id)});
                }
            }
        }
        if (rows.empty()) {
            std::cout << "(no indexes)\n";
        } else {
            print_table({"index", "table", "column", "type", "unique", "root_page"}, rows,
                        {false, false, false, false, false, true});
        }
        return true;
    }
    if (cmd == "/run" || cmd == "/source") {
        std::string file_path;
        iss >> file_path;
        if (file_path.empty()) {
            std::cerr << "Usage: /run <path_to_sql_file>\n";
            return true;
        }
        if (run_depth >= 8) {
            std::cerr << "Error: Maximum /run include depth (8) exceeded\n";
            return true;
        }
        std::ifstream fin(file_path);
        if (!fin) {
            std::cerr << "Error: Could not open script file '" << file_path << "'\n";
            return true;
        }
        return run_sql_stream(db_ptr, session_ptr, db_path, fin, false, history, opts,
                              run_depth + 1);
    }
    if (cmd == "/explain") {
        std::string sql;
        std::getline(iss, sql);
        sql = trim(sql);
        if (sql.empty()) {
            std::cerr << "Usage: /explain <sql>\n";
            return true;
        }
        auto plan = session.explain(sql);
        if (!plan) {
            std::cerr << "Error [" << error_code_to_string(plan.error().code)
                      << "]: " << plan.error().message << "\n";
            return true;
        }
        std::cout << *plan << "\n";
        return true;
    }
    if (cmd == "/count") {
        std::string target;
        iss >> target;
        if (opts.remote.active) {
            cli::RemoteClient client(opts.remote.url, opts.remote.token);
            const auto sc = client.schema(opts.remote.db_name, opts.remote.session_id);
            if (!sc.session_id.empty()) {
                opts.remote.session_id = sc.session_id;
            }
            if (!sc.ok) {
                std::cerr << "Error: " << sc.error << "\n";
                return true;
            }
            std::vector<std::string> remote_tables;
            if (!target.empty()) {
                const std::string target_lc = auth::to_lower_ascii(target);
                bool found = false;
                for (const auto& t : sc.tables) {
                    if (auth::to_lower_ascii(t.name) == target_lc) {
                        remote_tables.push_back(t.name);
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    std::cerr << "Error: Table '" << target << "' not found\n";
                    return true;
                }
            } else {
                for (const auto& t : sc.tables) {
                    remote_tables.push_back(t.name);
                }
            }
            if (remote_tables.empty()) {
                std::cout << "(no tables)\n";
                return true;
            }
            std::vector<std::vector<std::string>> rows;
            for (const auto& tname : remote_tables) {
                const auto res = client.query(opts.remote.db_name, "SELECT COUNT(*) FROM " + tname + ";", {}, opts.remote.session_id);
                if (!res.session_id.empty()) {
                    opts.remote.session_id = res.session_id;
                }
                if (!res.ok) {
                    std::cerr << "Error: " << res.error << "\n";
                    return true;
                }
                const std::string cnt = (!res.cells.empty() && !res.cells[0].empty()) ? res.cells[0][0].text : "0";
                rows.push_back({tname, cnt});
            }
            print_table({"table", "rows"}, rows, {false, true});
            return true;
        }
        std::vector<std::string> tables;
        if (!target.empty()) {
            if (!check_table_scope(session, target)) {
                return true;
            }
            if (!db.table_schema(target)) {
                std::cerr << "Error: Table '" << target << "' not found\n";
                return true;
            }
            tables.push_back(target);
        } else {
            tables = visible_tables_for_session(db, session);
        }
        if (tables.empty()) {
            std::cout << "(no tables)\n";
            return true;
        }
        std::vector<std::vector<std::string>> rows;
        rows.reserve(tables.size());
        for (const auto& tname : tables) {
            auto res = session.execute("SELECT * FROM " + tname + ";");
            if (!res) {
                std::cerr << "Error [" << error_code_to_string(res.error().code)
                          << "]: " << res.error().message << "\n";
                return true;
            }
            rows.push_back({tname, std::to_string(res->rows.size())});
        }
        print_table({"table", "rows"}, rows, {false, true});
        return true;
    }
    if (cmd == "/format") {
        std::string arg;
        iss >> arg;
        for (char& c : arg) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (arg.empty()) {
            const char* cur = opts.format == OutputFormat::Table ? "table"
                              : opts.format == OutputFormat::Csv ? "csv"
                                                                 : "json";
            std::cout << "Current format: " << cur << "\n";
            return true;
        }
        if (arg == "table") {
            opts.format = OutputFormat::Table;
        } else if (arg == "csv") {
            opts.format = OutputFormat::Csv;
        } else if (arg == "json") {
            opts.format = OutputFormat::Json;
        } else {
            std::cerr << "Usage: /format <table|csv|json>\n";
            return true;
        }
        std::cout << "Output format set to " << arg << ".\n";
        return true;
    }
    if (cmd == "/timing") {
        std::string arg;
        iss >> arg;
        for (char& c : arg) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (arg.empty()) {
            std::cout << "Timing is " << (opts.show_timing ? "on" : "off") << ".\n";
            return true;
        }
        if (arg == "on") {
            opts.show_timing = true;
        } else if (arg == "off") {
            opts.show_timing = false;
        } else {
            std::cerr << "Usage: /timing [on|off]\n";
            return true;
        }
        std::cout << "Timing set to " << arg << ".\n";
        return true;
    }
    if (cmd == "/wal") {
        const auto s = db.stats();
        const auto* wal = db.wal_manager();
        const LSN next_lsn = wal != nullptr ? wal->next_lsn() : INVALID_LSN;
        const LSN flushed_lsn = wal != nullptr ? wal->flushed_lsn() : INVALID_LSN;
        print_table(
            {"metric", "value"},
            {
                {"wal_bytes", std::to_string(s.wal_bytes)},
                {"next_lsn", std::to_string(next_lsn)},
                {"flushed_lsn", std::to_string(flushed_lsn)},
                {"recovery_records_scanned", std::to_string(s.last_recovery.records_scanned)},
                {"recovery_redone_ops", std::to_string(s.last_recovery.redone_ops)},
                {"recovery_undone_ops", std::to_string(s.last_recovery.undone_ops)},
                {"recovery_committed_txns", std::to_string(s.last_recovery.committed_txns)},
                {"recovery_aborted_txns", std::to_string(s.last_recovery.aborted_txns)},
            },
            {false, true});
        return true;
    }
    if (cmd == "/dump") {
        if (!session.principal().is_privileged()) {
            std::cerr << "Error [PermissionDenied]: /dump requires admin privileges\n";
            return true;
        }
        std::string arg1;
        std::string arg2;
        iss >> arg1 >> arg2;

        std::string target_table;
        std::string out_path;
        if (!arg1.empty() && !arg2.empty()) {
            target_table = arg1;
            out_path = arg2;
        } else if (!arg1.empty()) {
            if (arg1.find('.') != std::string::npos || arg1.find('/') != std::string::npos) {
                out_path = arg1;
            } else {
                target_table = arg1;
            }
        }

        std::vector<std::string> tables;
        if (!target_table.empty()) {
            if (!db.table_schema(target_table)) {
                std::cerr << "Error: Table '" << target_table << "' not found\n";
                return true;
            }
            tables.push_back(target_table);
        } else {
            tables = db.list_tables();
        }

        std::ostringstream dump_sql;
        for (const auto& tname : tables) {
            auto schema = db.table_schema(tname);
            if (!schema) {
                continue;
            }
            dump_sql << "CREATE TABLE " << schema->name << " (\n";
            for (std::size_t i = 0; i < schema->columns.size(); ++i) {
                const auto& c = schema->columns[i];
                dump_sql << "  " << c.name << " " << data_type_to_string(c.type);
                if (c.primary_key) {
                    dump_sql << " PRIMARY KEY";
                } else if (!c.nullable) {
                    dump_sql << " NOT NULL";
                }
                dump_sql << (i + 1 < schema->columns.size() ? "," : "") << "\n";
            }
            dump_sql << ");\n";
            for (const auto& idx : schema->indexes) {
                if (idx.name.rfind("__pk_", 0) == 0) {
                    continue;
                }
                dump_sql << "CREATE " << (idx.is_unique ? "UNIQUE " : "") << "INDEX " << idx.name
                         << " ON " << idx.table_name << " (" << idx.column_name << ");\n";
            }
            auto res = session.execute("SELECT * FROM " + tname + ";");
            if (!res) {
                std::cerr << "Error [" << error_code_to_string(res.error().code)
                          << "]: " << res.error().message << "\n";
                return true;
            }
            for (const auto& row : res->rows) {
                dump_sql << "INSERT INTO " << tname << " VALUES (";
                for (std::size_t c = 0; c < row.size(); ++c) {
                    if (c > 0) dump_sql << ", ";
                    dump_sql << sql_literal(row[c]);
                }
                dump_sql << ");\n";
            }
            dump_sql << "\n";
        }

        if (out_path.empty()) {
            std::cout << dump_sql.str();
        } else {
            std::ofstream fout(out_path);
            if (!fout) {
                std::cerr << "Error: Could not open '" << out_path << "' for writing\n";
                return true;
            }
            fout << dump_sql.str();
            std::cout << "Dumped " << tables.size() << " table(s) to " << out_path << "\n";
        }
        return true;
    }
    if (cmd == "/export") {
        std::string out_path;
        iss >> out_path;
        std::string sql;
        std::getline(iss, sql);
        sql = trim(sql);
        if (out_path.empty() || sql.empty()) {
            std::cerr << "Usage: /export <output.csv> <SELECT ...;>\n";
            return true;
        }
        auto res = session.execute(sql);
        if (!res) {
            std::cerr << "Error [" << error_code_to_string(res.error().code)
                      << "]: " << res.error().message << "\n";
            return true;
        }
        if (res->columns.empty()) {
            std::cerr << "Error: /export requires a query that returns rows (e.g. SELECT)\n";
            return true;
        }
        std::ofstream fout(out_path);
        if (!fout) {
            std::cerr << "Error: Could not open '" << out_path << "' for writing\n";
            return true;
        }
        for (std::size_t c = 0; c < res->columns.size(); ++c) {
            if (c > 0) fout << ',';
            fout << csv_escape(res->columns[c]);
        }
        fout << '\n';
        for (const auto& row : res->rows) {
            for (std::size_t c = 0; c < row.size(); ++c) {
                if (c > 0) fout << ',';
                fout << csv_escape(value_to_string(row[c]));
            }
            fout << '\n';
        }
        std::cout << "Exported " << res->rows.size() << " row(s) to " << out_path << "\n";
        return true;
    }
    if (cmd == "/create-user") {
        std::string username;
        std::string password;
        std::string role_str;
        iss >> username >> password >> role_str;
        std::string rest;
        std::getline(iss, rest);
        rest = trim(rest);

        if (username.empty() || password.empty() || role_str.empty()) {
            std::cerr << "Usage: /create-user <username> <password> <admin|editor|viewer> "
                         "[{table1, table2, ...}]\n";
            return true;
        }

        const auto role_opt = auth::parse_user_role(role_str);
        if (!role_opt.has_value()) {
            std::cerr << "Error [InvalidArgument]: Invalid role '" << role_str
                      << "'. Must be admin, editor, or viewer.\n";
            return true;
        }

        std::vector<std::string> allowed_tables;
        if (!rest.empty()) {
            if (*role_opt == UserRole::Admin) {
                std::cerr << "Error [InvalidArgument]: Admin role cannot be restricted to "
                             "specific tables\n";
                return true;
            }
            if (rest.size() < 2 || rest.front() != '{' || rest.back() != '}') {
                std::cerr << "Error [InvalidArgument]: Invalid table scope syntax. Expected "
                             "{table1, table2, ...}\n";
                return true;
            }
            const std::string inner = rest.substr(1, rest.size() - 2);
            if (trim(inner).empty()) {
                std::cerr << "Error [InvalidArgument]: Table scope list '{}' cannot be empty\n";
                return true;
            }
            std::stringstream tss(inner);
            std::string item;
            while (std::getline(tss, item, ',')) {
                std::string tbl = trim(item);
                if (tbl.empty()) {
                    std::cerr << "Error [InvalidArgument]: Empty table name in scope list\n";
                    return true;
                }
                allowed_tables.push_back(std::move(tbl));
            }
        }

        auto res = db.upsert_user(session, username, password, *role_opt, allowed_tables);
        if (!res) {
            std::cerr << "Error [" << error_code_to_string(res.error().code)
                      << "]: " << res.error().message << "\n";
            return true;
        }
        std::cout << "User '" << username << "' saved with role "
                  << auth::role_to_string(*role_opt);
        if (!allowed_tables.empty()) {
            std::cout << " on {" << auth::serialize_allowed_tables(allowed_tables) << "}";
        }
        std::cout << ".\n";
        return true;
    }
    if (cmd == "/user" || cmd == "/users") {
        auto res = db.list_users(session);
        if (!res) {
            std::cerr << "Error [" << error_code_to_string(res.error().code)
                      << "]: " << res.error().message << "\n";
            return true;
        }
        if (res->empty()) {
            std::cout << "(no database users)\n";
            return true;
        }
        std::vector<std::vector<std::string>> rows;
        rows.reserve(res->size());
        for (const auto& u : *res) {
            std::string tables_str = "(all)";
            if (!u.allowed_tables.empty()) {
                tables_str.clear();
                for (std::size_t i = 0; i < u.allowed_tables.size(); ++i) {
                    if (i > 0) tables_str += ", ";
                    tables_str += u.allowed_tables[i];
                }
            }
            rows.push_back(
                {u.username, std::string(auth::role_to_string(u.role)), tables_str});
        }
        print_table({"username", "role", "allowed_tables"}, rows, {false, false, false});
        return true;
    }
    if (cmd == "/switch-user") {
        if (session.in_transaction()) {
            std::cerr << "Error: Active transaction in progress. COMMIT or ROLLBACK before "
                         "switching users.\n";
            return true;
        }
        std::string username;
        std::string password;
        iss >> username >> password;
        if (username.empty() || password.empty()) {
            std::cerr << "Usage: /switch-user <username> <password>\n";
            return true;
        }
        auto auth_res = session.authenticate(username, password);
        if (!auth_res) {
            std::cerr << "Error [" << error_code_to_string(auth_res.error().code)
                      << "]: " << auth_res.error().message << "\n";
            return true;
        }
        std::cout << "Switched to user '" << session.principal().username << "' ("
                  << auth::role_to_string(session.principal().role) << ").\n";
        return true;
    }
    if (cmd == "/alter-user") {
        std::string username;
        std::string password;
        std::string attribute;
        iss >> username >> password >> attribute;
        std::string rest;
        std::getline(iss, rest);
        rest = trim(rest);

        if (username.empty() || password.empty() || attribute.empty()) {
            std::cerr << "Usage: /alter-user <user> <password> <username|role|password> "
                         "<new_value>\n";
            return true;
        }

        std::string attr_lower = auth::to_lower_ascii(attribute);
        std::string new_value = rest;
        std::string scope_rest;
        std::vector<std::string> new_allowed_tables;

        if (auth::parse_user_role(attr_lower).has_value()) {
            new_value = attr_lower;
            scope_rest = rest;
            attr_lower = "role";
        } else if (attr_lower == "role") {
            if (rest.empty()) {
                std::cerr << "Usage: /alter-user <user> <password> role "
                             "<admin|editor|viewer> [{table1, ...}]\n";
                return true;
            }
            std::istringstream rss(rest);
            rss >> new_value;
            std::getline(rss, scope_rest);
            scope_rest = trim(scope_rest);
        } else if (rest.empty()) {
            std::cerr << "Usage: /alter-user <user> <password> <username|role|password> "
                         "<new_value>\n";
            return true;
        }

        if (attr_lower == "role" && !scope_rest.empty()) {
            const auto role_opt = auth::parse_user_role(new_value);
            if (!role_opt.has_value()) {
                std::cerr << "Error [InvalidArgument]: Invalid role '" << new_value
                          << "'. Must be admin, editor, or viewer.\n";
                return true;
            }
            if (*role_opt == UserRole::Admin) {
                std::cerr << "Error [InvalidArgument]: Admin role cannot be restricted to "
                             "specific tables\n";
                return true;
            }
            if (scope_rest.size() < 2 || scope_rest.front() != '{' ||
                scope_rest.back() != '}') {
                std::cerr << "Error [InvalidArgument]: Invalid table scope syntax. Expected "
                             "{table1, table2, ...}\n";
                return true;
            }
            const std::string inner = scope_rest.substr(1, scope_rest.size() - 2);
            if (trim(inner).empty()) {
                std::cerr << "Error [InvalidArgument]: Table scope list '{}' cannot be "
                             "empty\n";
                return true;
            }
            std::stringstream tss(inner);
            std::string item;
            while (std::getline(tss, item, ',')) {
                std::string tbl = trim(item);
                if (tbl.empty()) {
                    std::cerr << "Error [InvalidArgument]: Empty table name in scope list\n";
                    return true;
                }
                new_allowed_tables.push_back(std::move(tbl));
            }
        }

        auto res = db.alter_user(session, username, password, attr_lower, new_value,
                                 new_allowed_tables);
        if (!res) {
            std::cerr << "Error [" << error_code_to_string(res.error().code)
                      << "]: " << res.error().message << "\n";
            return true;
        }
        if (session.principal().username == username && attr_lower == "username") {
            AuthPrincipal updated = session.principal();
            updated.username = new_value;
            session.set_principal(std::move(updated));
        }
        std::cout << "Updated " << attr_lower << " for user '" << username << "'.\n";
        return true;
    }
    if (cmd == "/whoami") {
        const auto& p = session.principal();
        std::string tables_str = "(all)";
        if (!p.allowed_tables.empty()) {
            std::vector<std::string> sorted(p.allowed_tables.begin(), p.allowed_tables.end());
            std::sort(sorted.begin(), sorted.end());
            tables_str.clear();
            for (std::size_t i = 0; i < sorted.size(); ++i) {
                if (i > 0) tables_str += ", ";
                tables_str += sorted[i];
            }
        }
        print_table(
            {"username", "role", "allowed_tables"},
            {{p.display_name(), std::string(auth::role_to_string(p.role)), tables_str}},
            {false, false, false});
        return true;
    }

    std::cerr << "Unknown slash-command: " << cmd << " (try /help)\n";
    return true;
}

bool is_interactive_tty()
{
#if !defined(_WIN32)
    return ::isatty(STDIN_FILENO) != 0 && ::isatty(STDOUT_FILENO) != 0;
#else
    return false;
#endif
}

#if !defined(_WIN32)
class RawTerminalGuard {
public:
    RawTerminalGuard()
    {
        if (::tcgetattr(STDIN_FILENO, &orig_) == 0) {
            termios raw = orig_;
            raw.c_iflag &= ~static_cast<tcflag_t>(IXON);
            raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO | ISIG);
            raw.c_cc[VMIN] = 1;
            raw.c_cc[VTIME] = 0;
            if (::tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == 0) {
                active_ = true;
            }
        }
    }

    ~RawTerminalGuard()
    {
        if (active_) {
            ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_);
        }
    }

    RawTerminalGuard(const RawTerminalGuard&) = delete;
    RawTerminalGuard& operator=(const RawTerminalGuard&) = delete;

    [[nodiscard]] bool active() const noexcept { return active_; }

private:
    termios orig_{};
    bool active_{false};
};

std::string join_lines(const std::vector<std::string>& lines)
{
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) {
            out.push_back('\n');
        }
        out += lines[i];
    }
    return out;
}

/// Reads a complete dot-command or `;`-terminated SQL statement in raw terminal mode,
/// supporting multi-line editing and Backspace across line boundaries.
std::optional<std::string> read_interactive_statement(std::string_view first_prompt)
{
    constexpr std::string_view kContPrompt = "   ...> ";
    RawTerminalGuard guard;
    if (!guard.active()) {
        std::cout << first_prompt << std::flush;
        std::string fallback;
        if (!std::getline(std::cin, fallback)) {
            std::cout << "\n";
            return std::nullopt;
        }
        return fallback;
    }

    std::vector<std::string> lines{""};
    std::size_t row = 0;
    std::size_t col = 0;
    std::size_t cursor_row = 0;

    auto prompt_for = [&](std::size_t r) -> std::string_view {
        return r == 0 ? first_prompt : kContPrompt;
    };

    auto redraw = [&]() {
        if (cursor_row > 0) {
            std::cout << "\x1b[" << cursor_row << "A";
        }
        std::cout << "\r\x1b[J";
        for (std::size_t i = 0; i < lines.size(); ++i) {
            std::cout << prompt_for(i) << lines[i];
            if (i + 1 < lines.size()) {
                std::cout << "\r\n";
            }
        }
        const std::size_t last_row = lines.size() - 1;
        if (last_row > row) {
            std::cout << "\x1b[" << (last_row - row) << "A";
        }
        const std::size_t target_col = prompt_for(row).size() + col;
        std::cout << "\r";
        if (target_col > 0) {
            std::cout << "\x1b[" << target_col << "C";
        }
        std::cout << std::flush;
        cursor_row = row;
    };

    auto move_to_end_and_newline = [&]() {
        const std::size_t last_row = lines.size() - 1;
        if (last_row > cursor_row) {
            std::cout << "\x1b[" << (last_row - cursor_row) << "B";
        }
        std::cout << "\r\n" << std::flush;
    };

    redraw();

    while (true) {
        unsigned char ch = 0;
        const ssize_t n = ::read(STDIN_FILENO, &ch, 1);
        if (n <= 0) {
            move_to_end_and_newline();
            return std::nullopt;
        }

        // Ctrl+D: EOF when buffer is empty, otherwise delete char at cursor
        if (ch == 4) {
            if (lines.size() == 1 && lines[0].empty()) {
                move_to_end_and_newline();
                return std::nullopt;
            }
            if (col < lines[row].size()) {
                lines[row].erase(col, 1);
                redraw();
            }
            continue;
        }

        // Ctrl+C: cancel current multi-line buffer
        if (ch == 3) {
            const std::size_t last_row = lines.size() - 1;
            if (last_row > cursor_row) {
                std::cout << "\x1b[" << (last_row - cursor_row) << "B";
            }
            std::cout << "^C\r\n" << std::flush;
            return std::string{};
        }

        // Ctrl+A (Home) / Ctrl+E (End)
        if (ch == 1) {
            col = 0;
            redraw();
            continue;
        }
        if (ch == 5) {
            col = lines[row].size();
            redraw();
            continue;
        }

        // Enter (\r or \n)
        if (ch == '\r' || ch == '\n') {
            if (lines.size() == 1) {
                const std::string t = trim(lines[0]);
                if (t.empty() || t[0] == '.' || t[0] == '/') {
                    move_to_end_and_newline();
                    return lines[0];
                }
            }

            const std::string joined = join_lines(lines);
            if (row + 1 == lines.size() && has_statement_terminator(joined)) {
                move_to_end_and_newline();
                return joined;
            }

            std::string tail = lines[row].substr(col);
            lines[row].erase(col);
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(row + 1), std::move(tail));
            ++row;
            col = 0;
            redraw();
            continue;
        }

        // Backspace (DEL 127 or BS 8)
        if (ch == 127 || ch == 8) {
            if (col > 0) {
                lines[row].erase(col - 1, 1);
                --col;
                redraw();
            } else if (row > 0) {
                const std::size_t prev_len = lines[row - 1].size();
                lines[row - 1] += lines[row];
                lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(row));
                --row;
                col = prev_len;
                redraw();
            }
            continue;
        }

        // Escape sequences (arrows, Home, End, Delete)
        if (ch == 27) {
            unsigned char seq[4] = {};
            if (::read(STDIN_FILENO, &seq[0], 1) <= 0) {
                continue;
            }
            if (seq[0] == '[') {
                if (::read(STDIN_FILENO, &seq[1], 1) <= 0) {
                    continue;
                }
                if (seq[1] >= '0' && seq[1] <= '9') {
                    if (::read(STDIN_FILENO, &seq[2], 1) <= 0) {
                        continue;
                    }
                    if (seq[2] == '~') {
                        if (seq[1] == '3') { // Delete
                            if (col < lines[row].size()) {
                                lines[row].erase(col, 1);
                            } else if (row + 1 < lines.size()) {
                                lines[row] += lines[row + 1];
                                lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(row + 1));
                            }
                            redraw();
                        } else if (seq[1] == '1' || seq[1] == '7') { // Home
                            col = 0;
                            redraw();
                        } else if (seq[1] == '4' || seq[1] == '8') { // End
                            col = lines[row].size();
                            redraw();
                        }
                    }
                } else {
                    switch (seq[1]) {
                    case 'A': // Up
                        if (row > 0) {
                            --row;
                            col = std::min(col, lines[row].size());
                            redraw();
                        }
                        break;
                    case 'B': // Down
                        if (row + 1 < lines.size()) {
                            ++row;
                            col = std::min(col, lines[row].size());
                            redraw();
                        }
                        break;
                    case 'C': // Right
                        if (col < lines[row].size()) {
                            ++col;
                            redraw();
                        } else if (row + 1 < lines.size()) {
                            ++row;
                            col = 0;
                            redraw();
                        }
                        break;
                    case 'D': // Left
                        if (col > 0) {
                            --col;
                            redraw();
                        } else if (row > 0) {
                            --row;
                            col = lines[row].size();
                            redraw();
                        }
                        break;
                    case 'H': // Home
                        col = 0;
                        redraw();
                        break;
                    case 'F': // End
                        col = lines[row].size();
                        redraw();
                        break;
                    default:
                        break;
                    }
                }
            }
            continue;
        }

        // Printable ASCII characters
        if (ch >= 32 && ch != 127) {
            lines[row].insert(col, 1, static_cast<char>(ch));
            ++col;
            redraw();
        }
    }
}
#endif

} // namespace

int run_remote_login(int argc, char* argv[])
{
    std::string url = "https://tdb-studio.web.app";
    std::string token;
    for (int i = 2; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--url" && i + 1 < argc) {
            url = argv[++i];
        } else if (arg == "--token" && i + 1 < argc) {
            token = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            print_cli_help();
            return 0;
        } else {
            std::cerr << "Error: Unknown login option '" << arg << "'\n";
            return 1;
        }
    }
    if (token.empty()) {
        std::cout << "Enter Personal Access Token (from Settings -> API Tokens): " << std::flush;
        if (!std::getline(std::cin, token)) {
            std::cerr << "Error: No token provided.\n";
            return 1;
        }
        token = trim(token);
    }
    if (token.empty()) {
        std::cerr << "Error: Token cannot be empty.\n";
        return 1;
    }

    cli::RemoteClient client(url, token);
    const auto health = client.health();
    if (!health.ok) {
        std::cerr << "Authentication failed: "
                  << (health.error.empty() ? ("HTTP " + std::to_string(health.http_status)) : health.error)
                  << "\n";
        return 1;
    }

    std::string save_err;
    if (!cli::save_credentials({url, token}, cli::default_credentials_path(), &save_err)) {
        std::cerr << "Warning: authenticated, but failed to save credentials: " << save_err << "\n";
        return 1;
    }
    std::cout << "Authenticated against " << url
              << " (scope=" << health.db_scope << ", role=" << health.role << ")\n";
    return 0;
}

int run_remote_connect(int argc, char* argv[])
{
    if (argc < 3 || std::string_view(argv[2]) == "--help" || std::string_view(argv[2]) == "-h") {
        std::cout << "Usage: tdb connect <db-name> [--url <url>] [--token <pat>] [--exec \"<sql>\"]\n";
        return argc < 3 ? 1 : 0;
    }
    const std::string db_name = argv[2];
    std::string url;
    std::string token;
    std::optional<std::string> exec_sql;

    for (int i = 3; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--url" && i + 1 < argc) {
            url = argv[++i];
        } else if (arg == "--token" && i + 1 < argc) {
            token = argv[++i];
        } else if (arg == "--exec" && i + 1 < argc) {
            exec_sql = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            print_cli_help();
            return 0;
        } else {
            std::cerr << "Error: Unknown connect option '" << arg << "'\n";
            return 1;
        }
    }

    if (url.empty() || token.empty()) {
        const auto saved = cli::load_credentials();
        if (saved.has_value()) {
            if (url.empty()) { url = saved->url; }
            if (token.empty()) { token = saved->token; }
        }
    }
    if (url.empty() || token.empty()) {
        std::cerr << "Error: Missing credentials. Run 'tdb login' or pass --url and --token.\n";
        return 1;
    }

    cli::RemoteClient client(url, token);
    if (exec_sql.has_value()) {
        const auto res = client.query(db_name, *exec_sql);
        print_remote_query_result(res);
        if (!res.session_id.empty()) {
            (void)client.close_session(res.session_id);
        }
        return res.ok ? 0 : 1;
    }

    std::string session_id;
    std::cout << "Connected to " << url << " / " << db_name
              << " (type .help for commands, .exit to quit)\n";

    std::string line;
    while (true) {
        std::cout << "tdb[cloud:" << db_name << "]> " << std::flush;
        if (!std::getline(std::cin, line)) {
            std::cout << "\n";
            break;
        }
        const std::string cmd = trim(line);
        if (cmd.empty()) {
            continue;
        }
        if (cmd == ".exit" || cmd == ".quit") {
            break;
        }
        if (cmd == ".help") {
            std::cout << "Remote commands: .tables, .schema [table], /desc <table>, .dbs, .ping, .exit / .quit\n";
            continue;
        }
        if (cmd == ".ping") {
            const auto h = client.health();
            if (h.ok) {
                std::cout << "PONG (scope=" << h.db_scope << ", role=" << h.role << ")\n";
            } else {
                std::cerr << "Error: " << h.error << "\n";
            }
            continue;
        }
        if (cmd == ".dbs") {
            const auto dbs = client.list_databases();
            if (!dbs.ok) {
                std::cerr << "Error: " << dbs.error << "\n";
            } else {
                std::vector<std::vector<std::string>> rows;
                for (const auto& d : dbs.databases) {
                    rows.push_back({d.name, std::to_string(d.size_bytes)});
                }
                print_table({"database", "size_bytes"}, rows, {false, true});
            }
            continue;
        }
        if (cmd.rfind("/desc ", 0) == 0 || cmd.rfind("/describe ", 0) == 0) {
            const std::size_t sp = cmd.find(' ');
            const std::string target = trim(std::string_view(cmd).substr(sp + 1));
            const auto sc = client.schema(db_name, session_id);
            if (!sc.session_id.empty()) {
                session_id = sc.session_id;
            }
            if (!sc.ok) {
                std::cerr << "Error: " << sc.error << "\n";
                continue;
            }
            const std::string target_lc = auth::to_lower_ascii(target);
            bool found = false;
            for (const auto& t : sc.tables) {
                if (auth::to_lower_ascii(t.name) == target_lc) {
                    print_remote_table_schema(t);
                    found = true;
                    break;
                }
            }
            if (!found) {
                std::cerr << "Error: Table '" << target << "' not found\n";
            }
            continue;
        }
        if (cmd == ".tables" || cmd.rfind(".schema", 0) == 0) {
            const auto sc = client.schema(db_name, session_id);
            if (!sc.session_id.empty()) {
                session_id = sc.session_id;
            }
            if (!sc.ok) {
                std::cerr << "Error: " << sc.error << "\n";
                continue;
            }
            if (cmd == ".tables") {
                std::vector<std::vector<std::string>> rows;
                for (const auto& t : sc.tables) {
                    rows.push_back({t.name});
                }
                print_table({"table_name"}, rows, {false});
            } else {
                const std::string filter = trim(std::string_view(cmd).substr(7));
                for (const auto& t : sc.tables) {
                    if (!filter.empty() && t.name != filter) {
                        continue;
                    }
                    std::cout << "TABLE " << t.name << ":\n";
                    std::vector<std::vector<std::string>> rows;
                    for (const auto& c : t.columns) {
                        rows.push_back({c.name, c.type, c.nullable ? "YES" : "NO",
                                        c.primary_key ? "PK" : (c.indexed ? "IDX" : "")});
                    }
                    print_table({"column", "type", "nullable", "key"}, rows,
                                {false, false, false, false});
                }
            }
            continue;
        }

        const auto res = client.query(db_name, cmd, {}, session_id);
        if (!res.session_id.empty()) {
            session_id = res.session_id;
        }
        print_remote_query_result(res);
    }

    if (!session_id.empty()) {
        (void)client.close_session(session_id);
    }
    return 0;
}

int run_remote_proxy(int argc, char* argv[])
{
    if (argc < 3 || std::string_view(argv[2]) == "--help" || std::string_view(argv[2]) == "-h") {
        std::cout << "Usage: tdb proxy <db-name> [--listen 127.0.0.1:5433] [--url <url>] [--token <pat>]\n";
        return argc < 3 ? 1 : 0;
    }

    cli::PgProxyConfig cfg{};
    cfg.db_name = argv[2];
    for (int i = 3; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--listen" && i + 1 < argc) {
            const std::string listen = argv[++i];
            const std::size_t colon = listen.rfind(':');
            if (colon == std::string::npos) {
                cfg.listen_port = static_cast<uint16_t>(std::stoul(listen));
            } else {
                cfg.listen_host = listen.substr(0, colon);
                cfg.listen_port = static_cast<uint16_t>(std::stoul(listen.substr(colon + 1)));
            }
        } else if (arg == "--url" && i + 1 < argc) {
            cfg.remote_url = argv[++i];
        } else if (arg == "--token" && i + 1 < argc) {
            cfg.bearer_token = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            print_cli_help();
            return 0;
        } else {
            std::cerr << "Error: Unknown proxy option '" << arg << "'\n";
            return 1;
        }
    }

    if (cfg.remote_url.empty() || cfg.bearer_token.empty()) {
        const auto saved = cli::load_credentials();
        if (saved.has_value()) {
            if (cfg.remote_url.empty()) { cfg.remote_url = saved->url; }
            if (cfg.bearer_token.empty()) { cfg.bearer_token = saved->token; }
        }
    }
    if (cfg.remote_url.empty() || cfg.bearer_token.empty()) {
        std::cerr << "Error: Missing credentials. Run 'tdb login' or pass --url and --token.\n";
        return 1;
    }

    cli::PgProxy proxy(cfg);
    std::string err;
    if (!proxy.start(&err)) {
        std::cerr << "Failed to start proxy: " << err << "\n";
        return 1;
    }

    static std::atomic<bool> g_proxy_stop{false};
    g_proxy_stop.store(false);
    std::signal(SIGINT, [](int) { g_proxy_stop.store(true); });
#if !defined(_WIN32)
    std::signal(SIGTERM, [](int) { g_proxy_stop.store(true); });
#endif
    std::cout << "TDB Cloud Proxy listening on postgresql://" << cfg.listen_host << ":"
              << proxy.bound_port() << "/" << cfg.db_name << "\n"
              << "Connect with DBeaver, DataGrip, psql, or psycopg (SSL: disabled, auth: trust).\n"
              << std::flush;
    while (!g_proxy_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    proxy.stop();
    return 0;
}

int main(int argc, char* argv[])
{
    if (argc >= 2 && std::string_view(argv[1]) == "login") {
        return run_remote_login(argc, argv);
    }
    if (argc >= 2 && std::string_view(argv[1]) == "connect") {
        return run_remote_connect(argc, argv);
    }
    if (argc >= 2 && std::string_view(argv[1]) == "proxy") {
        return run_remote_proxy(argc, argv);
    }
    if (argc >= 2 && std::string_view(argv[1]) == "backup") {
        if (argc < 4) {
            std::cerr << "Usage: tdb backup <source_db> <dest_db> [--encryption-key-env <ENV>]\n";
            return 1;
        }
        const std::filesystem::path src_db = argv[2];
        const std::filesystem::path dst_db = argv[3];
        Config db_cfg{};
        for (int i = 4; i < argc; ++i) {
            const std::string_view arg = argv[i];
            if (arg == "--encryption-key-env" && i + 1 < argc) {
                const char* env_name = argv[++i];
                const char* env_val = std::getenv(env_name);
                if (env_val == nullptr || env_val[0] == '\0') {
                    std::cerr << "Error: Environment variable '" << env_name
                              << "' is not set or empty\n";
                    return 1;
                }
                db_cfg.encryption_key = env_val;
            } else {
                std::cerr << "Error: Unknown backup option '" << arg << "'\n";
                return 1;
            }
        }
        auto db_res = Database::open(src_db, db_cfg);
        if (!db_res) {
            std::cerr << "Failed to open source database ["
                      << error_code_to_string(db_res.error().code)
                      << "]: " << db_res.error().message << "\n";
            return 1;
        }
        if (auto br = (*db_res)->backup_to(dst_db); !br) {
            std::cerr << "Backup failed [" << error_code_to_string(br.error().code)
                      << "]: " << br.error().message << "\n";
            return 1;
        }
        std::cout << "Backup written to " << dst_db.string() << "\n";
        return 0;
    }
    if (argc >= 2 && std::string_view(argv[1]) == "serve") {
        if (argc < 3) {
            std::cerr << "Usage: tdb serve <db_path> [--host 127.0.0.1] [--port 9090] "
                         "[--max-connections 64] [--encryption-key-env <ENV>] "
                         "[--require-auth] [--allow-insecure-no-auth] "
                         "[--tls-cert <pem>] [--tls-key <pem>] [--require-tls]\n";
            return 1;
        }
        std::filesystem::path serve_db = argv[2];
        server::WireServerConfig srv_cfg{};
        if (const char* req_auth_env = std::getenv("TDB_REQUIRE_AUTH"); req_auth_env != nullptr) {
            const std::string_view val = req_auth_env;
            if (val == "1" || val == "true" || val == "TRUE" || val == "yes") {
                srv_cfg.require_auth = true;
            }
        }
        Config db_cfg{};
        for (int i = 3; i < argc; ++i) {
            const std::string_view arg = argv[i];
            if (arg == "--host" && i + 1 < argc) {
                srv_cfg.host = argv[++i];
            } else if (arg == "--port" && i + 1 < argc) {
                srv_cfg.port = static_cast<uint16_t>(std::stoul(argv[++i]));
            } else if (arg == "--max-connections" && i + 1 < argc) {
                srv_cfg.max_connections = static_cast<std::size_t>(std::stoull(argv[++i]));
            } else if (arg == "--encryption-key-env" && i + 1 < argc) {
                const char* env_name = argv[++i];
                const char* env_val = std::getenv(env_name);
                if (env_val == nullptr || env_val[0] == '\0') {
                    std::cerr << "Error: Environment variable '" << env_name
                              << "' is not set or empty\n";
                    return 1;
                }
                db_cfg.encryption_key = env_val;
                srv_cfg.encryption_key = env_val;
            } else if (arg == "--require-auth") {
                srv_cfg.require_auth = true;
            } else if (arg == "--allow-insecure-no-auth") {
                srv_cfg.allow_insecure_no_auth = true;
            } else if (arg == "--tls-cert" && i + 1 < argc) {
                srv_cfg.tls_cert_path = argv[++i];
            } else if (arg == "--tls-key" && i + 1 < argc) {
                srv_cfg.tls_key_path = argv[++i];
            } else if (arg == "--require-tls") {
                srv_cfg.require_tls = true;
            } else if (arg == "--help" || arg == "-h") {
                print_cli_help();
                return 0;
            } else {
                std::cerr << "Error: Unknown serve option '" << arg << "'\n";
                return 1;
            }
        }

        auto db_res = Database::open(serve_db, db_cfg);
        if (!db_res) {
            std::cerr << "Failed to open database [" << error_code_to_string(db_res.error().code)
                      << "]: " << db_res.error().message << "\n";
            return 1;
        }
        auto shared_db = std::shared_ptr<Database>(std::move(*db_res));
        server::WireServer wire_server(shared_db, srv_cfg);
        if (auto sr = wire_server.start(); !sr) {
            std::cerr << "Failed to start server [" << error_code_to_string(sr.error().code)
                      << "]: " << sr.error().message << "\n";
            return 1;
        }

        static std::atomic<bool> g_stop_requested{false};
        g_stop_requested.store(false);
        std::signal(SIGINT, [](int) { g_stop_requested.store(true); });
#if !defined(_WIN32)
        std::signal(SIGTERM, [](int) { g_stop_requested.store(true); });
#endif
        const bool auth_enabled =
            srv_cfg.require_auth ||
            (!server::is_loopback_host(srv_cfg.host) && !srv_cfg.allow_insecure_no_auth);
        const bool tls_enabled =
            srv_cfg.require_tls || !srv_cfg.tls_cert_path.empty() || !srv_cfg.tls_key_path.empty();
        std::cout << "TDB native server listening on " << srv_cfg.host << ":"
                  << wire_server.bound_port() << " (db=" << serve_db.string()
                  << ", auth=" << (auth_enabled ? "required" : "disabled")
                  << ", tls=" << (tls_enabled ? "TLSv1.3" : "plaintext") << ")\n"
                  << std::flush;
        while (!g_stop_requested.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        wire_server.stop();
        return 0;
    }

    std::filesystem::path db_path = "tdb.db";
    std::optional<std::string> exec_sql;
    std::optional<std::string> cli_user;
    std::optional<std::string> cli_password;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--version" || arg == "-v") {
            std::cout << "TDB " << tdb::version() << "\n";
            return 0;
        }
        if (arg == "--help" || arg == "-h") {
            print_cli_help();
            return 0;
        }
        if (arg == "--db") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --db requires a file path argument\n";
                return 1;
            }
            db_path = argv[++i];
            continue;
        }
        if (arg == "--user") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --user requires a username argument\n";
                return 1;
            }
            cli_user = argv[++i];
            continue;
        }
        if (arg == "--password") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --password requires a password argument\n";
                return 1;
            }
            cli_password = argv[++i];
            continue;
        }
        if (arg == "--exec") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --exec requires a SQL string argument\n";
                return 1;
            }
            exec_sql = argv[++i];
            continue;
        }
        std::cerr << "Error: Unknown argument '" << arg << "'\n";
        print_cli_help();
        return 1;
    }

    auto db_res = Database::open(db_path);
    if (!db_res) {
        std::cerr << "Failed to open database [" << error_code_to_string(db_res.error().code)
                  << "]: " << db_res.error().message << "\n";
        return 1;
    }
    std::unique_ptr<Database> db_ptr = std::move(*db_res);
    std::unique_ptr<Session> session_ptr = db_ptr->create_session();

    if (!perform_startup_auth(*session_ptr, cli_user, cli_password)) {
        session_ptr.reset();
        close_and_cleanup_if_empty(db_ptr, db_path);
        return 1;
    }

    // One-shot execution mode
    if (exec_sql.has_value()) {
        auto res = session_ptr->execute(*exec_sql);
        if (!res) {
            std::cerr << "Error [" << error_code_to_string(res.error().code)
                      << "]: " << res.error().message << "\n";
            session_ptr.reset();
            close_and_cleanup_if_empty(db_ptr, db_path);
            return 1;
        }
        print_query_result(*res);
        session_ptr.reset();
        close_and_cleanup_if_empty(db_ptr, db_path);
        return 0;
    }

    // Interactive REPL mode
    std::cout << "TDB " << tdb::version() << " (" << db_path.string() << ")\n"
              << "Enter SQL terminated by ';', '.help' for dot-commands, or '/help' for slash-commands.\n";

    std::vector<std::string> history;
    ReplOptions opts;

    if (is_interactive_tty()) {
#if !defined(_WIN32)
        while (true) {
            const std::string prompt =
                make_repl_prompt(db_path, session_ptr->principal().display_name(),
                                 session_ptr->in_transaction(), &opts.remote);
            auto input = read_interactive_statement(prompt);
            if (!input.has_value()) {
                break;
            }
            const std::string trimmed = trim(*input);
            if (trimmed.empty()) {
                continue;
            }
            if (trimmed[0] == '.') {
                const bool keep_going = opts.remote.active
                                            ? handle_remote_dot_command(opts.remote, trimmed)
                                            : handle_dot_command(*db_ptr, *session_ptr, trimmed);
                if (!keep_going) {
                    break;
                }
                continue;
            }
            if (trimmed[0] == '/') {
                if (!handle_slash_command(db_ptr, session_ptr, db_path, trimmed, history, opts)) {
                    break;
                }
                continue;
            }
            history.push_back(trimmed);
            if (opts.remote.active) {
                execute_remote_repl_sql(opts.remote, *input);
                continue;
            }
            auto res = session_ptr->execute(*input);
            if (!res) {
                std::cerr << "Error [" << error_code_to_string(res.error().code)
                          << "]: " << res.error().message << "\n";
            } else {
                print_query_result(*res, opts);
            }
        }
        close_remote_session(opts.remote);
        session_ptr.reset();
        close_and_cleanup_if_empty(db_ptr, db_path);
        return 0;
#endif
    }

    run_sql_stream(db_ptr, session_ptr, db_path, std::cin, true, history, opts, 0);
    close_remote_session(opts.remote);
    session_ptr.reset();
    close_and_cleanup_if_empty(db_ptr, db_path);

    return 0;
}
