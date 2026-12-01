#include <algorithm>
#include <cctype>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "tinydb/database.hpp"
#include "tinydb/version.hpp"

namespace {

using namespace tinydb;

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

void print_query_result(const QueryResult& res)
{
    if (!res.columns.empty()) {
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
        std::cout << "(" << res.rows.size() << " row" << (res.rows.size() == 1 ? "" : "s")
                  << (res.used_index ? ", index scan" : "") << ", "
                  << format_duration(res.elapsed_ms) << ")\n";
    } else {
        std::cout << (res.message.empty() ? "OK" : res.message) << " ("
                  << format_duration(res.elapsed_ms) << ")\n";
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
    std::cout << "TinyDB " << tinydb::version() << " - Embedded ACID SQL Database Engine\n\n"
              << "Usage:\n"
              << "  tinydb [--db <path>] [--exec \"<sql>\"] [--version] [--help]\n\n"
              << "Options:\n"
              << "  --db <path>      Database file path (default: tinydb.db)\n"
              << "  --exec \"<sql>\"   Execute SQL statement(s) non-interactively and exit\n"
              << "  --version        Print version and exit\n"
              << "  --help, -h       Show this help message\n";
}

void print_repl_help()
{
    std::cout << "Dot-commands:\n"
              << "  .tables           List all tables in the database\n"
              << "  .schema [table]   Show DDL schema for one table or all tables\n"
              << "  .checkpoint       Flush dirty pages and checkpoint WAL\n"
              << "  .stats            Display storage and buffer pool statistics\n"
              << "  .help             Show this help message\n"
              << "  .exit / .quit     Exit TinyDB cleanly\n\n"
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

bool handle_dot_command(Database& db, std::string_view raw_line)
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
        const auto tables = db.list_tables();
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
            auto schema = db.table_schema(target);
            if (!schema) {
                std::cerr << "Error: Table '" << target << "' not found\n";
            } else {
                print_schema(*schema);
            }
        } else {
            const auto tables = db.list_tables();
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
        if (auto res = db.checkpoint(); !res) {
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

    std::cerr << "Unknown dot-command: " << cmd << " (try .help)\n";
    return true;
}

} // namespace

int main(int argc, char* argv[])
{
    std::filesystem::path db_path = "tinydb.db";
    std::optional<std::string> exec_sql;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--version" || arg == "-v") {
            std::cout << "TinyDB " << tinydb::version() << "\n";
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
    auto& db = **db_res;

    // One-shot execution mode
    if (exec_sql.has_value()) {
        auto res = db.execute(*exec_sql);
        if (!res) {
            std::cerr << "Error [" << error_code_to_string(res.error().code)
                      << "]: " << res.error().message << "\n";
            return 1;
        }
        print_query_result(*res);
        return 0;
    }

    // Interactive REPL mode
    std::cout << "TinyDB " << tinydb::version() << " (" << db_path.string() << ")\n"
              << "Enter SQL terminated by ';', or '.help' for commands.\n";

    std::string buffer;
    std::string line;
    while (true) {
        std::cout << (buffer.empty() ? (db.in_transaction() ? "tinydb*> " : "tinydb> ")
                                     : "   ...> ")
                  << std::flush;
        if (!std::getline(std::cin, line)) {
            std::cout << "\n";
            break;
        }

        const std::string trimmed = trim(line);
        if (buffer.empty() && trimmed.empty()) {
            continue;
        }

        if (buffer.empty() && trimmed[0] == '.') {
            if (!handle_dot_command(db, trimmed)) {
                break;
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

        auto res = db.execute(buffer);
        buffer.clear();
        if (!res) {
            std::cerr << "Error [" << error_code_to_string(res.error().code)
                      << "]: " << res.error().message << "\n";
        } else {
            print_query_result(*res);
        }
    }

    return 0;
}
