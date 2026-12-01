#include <algorithm>
#include <cctype>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#if !defined(_WIN32)
#include <termios.h>
#include <unistd.h>
#endif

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
                if (t.empty() || t[0] == '.') {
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

    if (is_interactive_tty()) {
#if !defined(_WIN32)
        while (true) {
            const std::string_view prompt = db.in_transaction() ? "tinydb*> " : "tinydb> ";
            auto input = read_interactive_statement(prompt);
            if (!input.has_value()) {
                break;
            }
            const std::string trimmed = trim(*input);
            if (trimmed.empty()) {
                continue;
            }
            if (trimmed[0] == '.') {
                if (!handle_dot_command(db, trimmed)) {
                    break;
                }
                continue;
            }
            auto res = db.execute(*input);
            if (!res) {
                std::cerr << "Error [" << error_code_to_string(res.error().code)
                          << "]: " << res.error().message << "\n";
            } else {
                print_query_result(*res);
            }
        }
        return 0;
#endif
    }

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
