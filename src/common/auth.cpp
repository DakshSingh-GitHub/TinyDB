#include "tdb/common/auth.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <sstream>
#include <variant>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "tdb/common/crypto.hpp"

namespace tdb {

bool AuthPrincipal::can_access_table(std::string_view table_name) const
{
    if (is_privileged()) {
        return true;
    }
    if (allowed_tables.empty()) {
        return true;
    }
    return allowed_tables.contains(auth::to_lower_ascii(table_name));
}

namespace auth {

std::string to_lower_ascii(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

bool is_internal_table(std::string_view table_name)
{
    const std::string lower = to_lower_ascii(table_name);
    return lower.rfind(kInternalTablePrefix, 0) == 0;
}

std::string_view role_to_string(UserRole role) noexcept
{
    switch (role) {
    case UserRole::System:
        return "system";
    case UserRole::ParentSuperuser:
        return "parent_superuser";
    case UserRole::Admin:
        return "admin";
    case UserRole::Editor:
        return "editor";
    case UserRole::Viewer:
        return "viewer";
    }
    return "unknown";
}

std::optional<UserRole> parse_user_role(std::string_view role_str)
{
    const std::string lower = to_lower_ascii(role_str);
    if (lower == "admin") {
        return UserRole::Admin;
    }
    if (lower == "editor") {
        return UserRole::Editor;
    }
    if (lower == "viewer") {
        return UserRole::Viewer;
    }
    return std::nullopt;
}

std::filesystem::path resolve_auth_dir()
{
    if (const char* env_dir = std::getenv("TDB_AUTH_DIR");
        env_dir != nullptr && env_dir[0] != '\0') {
        return std::filesystem::path(env_dir);
    }
    if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        return std::filesystem::path(home) / ".tdb";
    }
#if defined(_WIN32)
    if (const char* profile = std::getenv("USERPROFILE");
        profile != nullptr && profile[0] != '\0') {
        return std::filesystem::path(profile) / ".tdb";
    }
#endif
    return std::filesystem::current_path() / ".tdb";
}

std::filesystem::path master_auth_path()
{
    return resolve_auth_dir() / "master.auth";
}

bool master_user_exists()
{
    std::error_code ec;
    const auto path = master_auth_path();
    return std::filesystem::exists(path, ec) && std::filesystem::is_regular_file(path, ec);
}

Result<void> create_master_user(std::string_view password)
{
    if (password.empty()) {
        return make_error(ErrorCode::InvalidArgument, "Password cannot be empty");
    }

    auto hashed = crypto::hash_password(password);
    if (!hashed) {
        return std::unexpected(hashed.error());
    }

    const std::filesystem::path dir = resolve_auth_dir();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        return make_error(ErrorCode::IOError,
                          "Failed to create auth directory '" + dir.string() +
                              "': " + ec.message());
    }

#if !defined(_WIN32)
    ::chmod(dir.c_str(), S_IRWXU);
#endif

    const std::filesystem::path file_path = dir / "master.auth";
    std::vector<std::string> preserved_lines;
    {
        std::ifstream in(file_path);
        std::string existing_line;
        while (std::getline(in, existing_line)) {
            while (!existing_line.empty() &&
                   (existing_line.back() == '\r' || existing_line.back() == '\n' ||
                    existing_line.back() == ' ')) {
                existing_line.pop_back();
            }
            if (existing_line.empty()) {
                continue;
            }
            const std::size_t colon = existing_line.find(':');
            if (colon != std::string::npos) {
                const std::string_view uname(existing_line.data(), colon);
                if (uname != kMasterUsername) {
                    preserved_lines.push_back(std::move(existing_line));
                }
            }
        }
    }

    std::string payload = std::string(kMasterUsername) + ":" + *hashed + "\n";
    for (const auto& l : preserved_lines) {
        payload += l + "\n";
    }

#if !defined(_WIN32)
    const std::filesystem::path tmp_path =
        file_path.string() + ".tmp." + std::to_string(::getpid());
    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, S_IRUSR | S_IWUSR);
    if (fd < 0) {
        return make_error(ErrorCode::IOError,
                          "Failed to open temp master auth file '" + tmp_path.string() + "'");
    }
    ::fchmod(fd, S_IRUSR | S_IWUSR);
    std::size_t written = 0;
    while (written < payload.size()) {
        const ssize_t n = ::write(fd, payload.data() + written, payload.size() - written);
        if (n <= 0) {
            ::close(fd);
            std::error_code rm_ec;
            std::filesystem::remove(tmp_path, rm_ec);
            return make_error(ErrorCode::IOError,
                              "Failed to write master auth file '" + file_path.string() + "'");
        }
        written += static_cast<std::size_t>(n);
    }
    (void)::fsync(fd);
    ::close(fd);
    if (::rename(tmp_path.c_str(), file_path.c_str()) != 0) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp_path, rm_ec);
        return make_error(ErrorCode::IOError,
                          "Failed to atomically replace master auth file '" +
                              file_path.string() + "'");
    }
#else
    std::ofstream out(file_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return make_error(ErrorCode::IOError,
                          "Failed to open master auth file '" + file_path.string() + "'");
    }
    out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    if (!out) {
        return make_error(ErrorCode::IOError,
                          "Failed to write master auth file '" + file_path.string() + "'");
    }
#endif
    return {};
}

Result<bool> verify_master_user(std::string_view username, std::string_view password)
{
    if (username != kMasterUsername) {
        return false;
    }
    auto auth_res = authenticate_parent_user(username, password);
    if (!auth_res) {
        return std::unexpected(auth_res.error());
    }
    return auth_res->has_value();
}

Result<void> upsert_parent_user(std::string_view username, std::string_view password, UserRole role)
{
    if (username.empty()) {
        return make_error(ErrorCode::InvalidArgument, "Username cannot be empty");
    }
    for (const char c : username) {
        if (std::isspace(static_cast<unsigned char>(c)) || c == ':') {
            return make_error(ErrorCode::InvalidArgument,
                              "Username cannot contain whitespace or ':'");
        }
    }
    if (username == kMasterUsername) {
        return make_error(ErrorCode::InvalidArgument,
                          "Cannot overwrite parent superuser 'tdb' via .tdb-user");
    }
    if (password.empty()) {
        return make_error(ErrorCode::InvalidArgument, "Password cannot be empty");
    }
    if (role != UserRole::Admin && role != UserRole::Editor && role != UserRole::Viewer) {
        return make_error(ErrorCode::InvalidArgument,
                          "Parent user role must be admin, editor, or viewer");
    }
    if (!master_user_exists()) {
        return make_error(ErrorCode::IOError, "Master auth file does not exist");
    }

    auto hashed = crypto::hash_password(password);
    if (!hashed) {
        return std::unexpected(hashed.error());
    }

    const std::filesystem::path file_path = master_auth_path();
    std::vector<std::string> lines;
    bool replaced = false;
    {
        std::ifstream in(file_path);
        if (!in) {
            return make_error(ErrorCode::IOError,
                              "Failed to read master auth file '" + file_path.string() + "'");
        }
        std::string line;
        while (std::getline(in, line)) {
            while (!line.empty() &&
                   (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
                line.pop_back();
            }
            if (line.empty()) {
                continue;
            }
            const std::size_t colon = line.find(':');
            const std::string_view uname =
                (colon != std::string::npos) ? std::string_view(line.data(), colon)
                                             : kMasterUsername;
            if (uname == username) {
                lines.push_back(std::string(username) + ":" + *hashed + ":" +
                                std::string(role_to_string(role)));
                replaced = true;
            } else {
                lines.push_back(std::move(line));
            }
        }
    }
    if (!replaced) {
        lines.push_back(std::string(username) + ":" + *hashed + ":" +
                        std::string(role_to_string(role)));
    }

    std::string payload;
    for (const auto& l : lines) {
        payload += l + "\n";
    }

#if !defined(_WIN32)
    const std::filesystem::path tmp_path =
        file_path.string() + ".tmp." + std::to_string(::getpid());
    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, S_IRUSR | S_IWUSR);
    if (fd < 0) {
        return make_error(ErrorCode::IOError,
                          "Failed to open temp master auth file '" + tmp_path.string() + "'");
    }
    ::fchmod(fd, S_IRUSR | S_IWUSR);
    std::size_t written = 0;
    while (written < payload.size()) {
        const ssize_t n = ::write(fd, payload.data() + written, payload.size() - written);
        if (n <= 0) {
            ::close(fd);
            std::error_code rm_ec;
            std::filesystem::remove(tmp_path, rm_ec);
            return make_error(ErrorCode::IOError,
                              "Failed to write master auth file '" + file_path.string() + "'");
        }
        written += static_cast<std::size_t>(n);
    }
    (void)::fsync(fd);
    ::close(fd);
    if (::rename(tmp_path.c_str(), file_path.c_str()) != 0) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp_path, rm_ec);
        return make_error(ErrorCode::IOError,
                          "Failed to atomically replace master auth file '" +
                              file_path.string() + "'");
    }
#else
    std::ofstream out(file_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return make_error(ErrorCode::IOError,
                          "Failed to open master auth file '" + file_path.string() + "'");
    }
    out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    if (!out) {
        return make_error(ErrorCode::IOError,
                          "Failed to write master auth file '" + file_path.string() + "'");
    }
#endif
    return {};
}

Result<std::optional<AuthPrincipal>> authenticate_parent_user(std::string_view username,
                                                              std::string_view password)
{
    if (!master_user_exists()) {
        return std::optional<AuthPrincipal>{};
    }

    const std::filesystem::path file_path = master_auth_path();
    std::ifstream in(file_path);
    if (!in) {
        return make_error(ErrorCode::IOError,
                          "Failed to read master auth file '" + file_path.string() + "'");
    }

    std::string line;
    bool any_line = false;
    while (std::getline(in, line)) {
        while (!line.empty() &&
               (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        any_line = true;

        std::string_view sv(line);
        std::string_view entry_user = kMasterUsername;
        std::string_view hash_sv = sv;
        UserRole entry_role = UserRole::ParentSuperuser;

        const std::size_t c1 = sv.find(':');
        if (c1 != std::string_view::npos) {
            entry_user = sv.substr(0, c1);
            const std::string_view rest = sv.substr(c1 + 1);
            const std::size_t c2 = rest.find(':');
            if (c2 == std::string_view::npos) {
                hash_sv = rest;
                if (entry_user != kMasterUsername) {
                    continue;
                }
            } else {
                hash_sv = rest.substr(0, c2);
                const auto parsed_role = parse_user_role(rest.substr(c2 + 1));
                if (!parsed_role.has_value()) {
                    continue;
                }
                entry_role = *parsed_role;
            }
        } else if (username != kMasterUsername) {
            continue;
        }

        if (entry_user != username) {
            continue;
        }
        if (!crypto::verify_password(password, hash_sv)) {
            return std::optional<AuthPrincipal>{};
        }
        return std::optional<AuthPrincipal>{
            AuthPrincipal{std::string(entry_user), entry_role, {}, true}};
    }

    if (!any_line) {
        return make_error(ErrorCode::IOError, "Master auth file is empty");
    }
    // Constant-time mitigation for username enumeration: perform a dummy PBKDF2
    // verification with the same cost when the username was not found.
    static constexpr std::string_view kDummyHash =
        "pbkdf2_sha256$100000$000102030405060708090a0b0c0d0e0f$"
        "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
    (void)crypto::verify_password(password, kDummyHash);
    return std::optional<AuthPrincipal>{};
}

Result<void> authorize_statement(const AuthPrincipal& principal, const query::Statement& stmt)
{
    const auto check_internal = [&](std::string_view table_name) -> Result<void> {
        if (principal.role != UserRole::System && is_internal_table(table_name)) {
            return make_error(ErrorCode::PermissionDenied,
                              "Direct access to internal table '" + std::string(table_name) +
                                  "' is not permitted");
        }
        return {};
    };

    std::unordered_set<std::string> cte_names;
    auto authorize_table = [&](std::string_view tname) -> Result<void> {
        if (tname.empty() || cte_names.contains(to_lower_ascii(tname))) {
            return {};
        }
        if (auto r = check_internal(tname); !r) {
            return r;
        }
        if (!principal.can_access_table(tname)) {
            return make_error(ErrorCode::PermissionDenied,
                              "Permission denied for table '" + std::string(tname) + "'");
        }
        return {};
    };
    std::function<Result<void>(const query::Expr&)> auth_expr;
    std::function<Result<void>(const query::SelectStmt&)> auth_select =
        [&](const query::SelectStmt& sel) -> Result<void> {
        for (const auto& cte : sel.ctes) {
            if (cte.query != nullptr) {
                if (auto r = auth_select(*cte.query); !r) return r;
            }
            cte_names.insert(to_lower_ascii(cte.name));
        }
        if (sel.from_table.has_value()) {
            if (sel.from_table->subquery != nullptr) {
                if (auto r = auth_select(*sel.from_table->subquery); !r) return r;
            } else {
                if (auto r = authorize_table(sel.from_table->table_name); !r) return r;
            }
        } else if (!sel.table_name.empty()) {
            if (auto r = authorize_table(sel.table_name); !r) return r;
        }
        for (const auto& j : sel.joins) {
            if (j.right.subquery != nullptr) {
                if (auto r = auth_select(*j.right.subquery); !r) return r;
            } else {
                if (auto r = authorize_table(j.right.table_name); !r) return r;
            }
            if (j.on_condition != nullptr) {
                if (auto r = auth_expr(*j.on_condition); !r) return r;
            }
        }
        for (const auto& item : sel.select_list) {
            if (item.expr != nullptr) {
                if (auto r = auth_expr(*item.expr); !r) return r;
            }
        }
        if (sel.where_clause != nullptr) {
            if (auto r = auth_expr(*sel.where_clause); !r) return r;
        }
        for (const auto& gb : sel.group_by) {
            if (gb != nullptr) {
                if (auto r = auth_expr(*gb); !r) return r;
            }
        }
        if (sel.having_clause != nullptr) {
            if (auto r = auth_expr(*sel.having_clause); !r) return r;
        }
        for (const auto& ob : sel.order_by) {
            if (ob.expr != nullptr) {
                if (auto r = auth_expr(*ob.expr); !r) return r;
            }
        }
        for (const auto& so : sel.set_ops) {
            if (so.rhs != nullptr) {
                if (auto r = auth_select(*so.rhs); !r) return r;
            }
        }
        return {};
    };
    auth_expr = [&](const query::Expr& e) -> Result<void> {
        return std::visit(
            [&](const auto& node) -> Result<void> {
                using N = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<N, query::UnaryExpr>) {
                    return node.operand ? auth_expr(*node.operand) : Result<void>{};
                } else if constexpr (std::is_same_v<N, query::BinaryExpr>) {
                    if (node.left) {
                        if (auto r = auth_expr(*node.left); !r) return r;
                    }
                    return node.right ? auth_expr(*node.right) : Result<void>{};
                } else if constexpr (std::is_same_v<N, query::FunctionCallExpr>) {
                    for (const auto& a : node.args) {
                        if (a) {
                            if (auto r = auth_expr(*a); !r) return r;
                        }
                    }
                    if (node.window_spec.has_value()) {
                        for (const auto& p : node.window_spec->partition_by) {
                            if (p) {
                                if (auto r = auth_expr(*p); !r) return r;
                            }
                        }
                        for (const auto& ob : node.window_spec->order_by) {
                            if (ob.expr) {
                                if (auto r = auth_expr(*ob.expr); !r) return r;
                            }
                        }
                    }
                    return {};
                } else if constexpr (std::is_same_v<N, query::CastExpr>) {
                    return node.expr ? auth_expr(*node.expr) : Result<void>{};
                } else if constexpr (std::is_same_v<N, query::CaseExpr>) {
                    if (node.operand) {
                        if (auto r = auth_expr(*node.operand); !r) return r;
                    }
                    for (const auto& b : node.branches) {
                        if (b.when_expr) {
                            if (auto r = auth_expr(*b.when_expr); !r) return r;
                        }
                        if (b.then_expr) {
                            if (auto r = auth_expr(*b.then_expr); !r) return r;
                        }
                    }
                    return node.else_expr ? auth_expr(*node.else_expr) : Result<void>{};
                } else if constexpr (std::is_same_v<N, query::InListExpr>) {
                    if (node.expr) {
                        if (auto r = auth_expr(*node.expr); !r) return r;
                    }
                    for (const auto& it : node.list) {
                        if (it) {
                            if (auto r = auth_expr(*it); !r) return r;
                        }
                    }
                    return {};
                } else if constexpr (std::is_same_v<N, query::BetweenExpr>) {
                    if (node.expr) {
                        if (auto r = auth_expr(*node.expr); !r) return r;
                    }
                    if (node.low) {
                        if (auto r = auth_expr(*node.low); !r) return r;
                    }
                    return node.high ? auth_expr(*node.high) : Result<void>{};
                } else if constexpr (std::is_same_v<N, query::SubqueryExpr>) {
                    return node.subquery ? auth_select(*node.subquery) : Result<void>{};
                } else if constexpr (std::is_same_v<N, query::InSubqueryExpr>) {
                    if (node.expr) {
                        if (auto r = auth_expr(*node.expr); !r) return r;
                    }
                    return node.subquery ? auth_select(*node.subquery) : Result<void>{};
                } else if constexpr (std::is_same_v<N, query::ExistsExpr>) {
                    return node.subquery ? auth_select(*node.subquery) : Result<void>{};
                } else {
                    return {};
                }
            },
            e.node);
    };

    return std::visit(
        [&](const auto& s) -> Result<void> {
            using T = std::decay_t<decltype(s)>;
            if constexpr (std::is_same_v<T, query::CreateTableStmt> ||
                          std::is_same_v<T, query::DropTableStmt> ||
                          std::is_same_v<T, query::AlterTableStmt> ||
                          std::is_same_v<T, query::CreateIndexStmt>) {
                if (auto r = check_internal(s.table_name); !r) {
                    return r;
                }
                if (!principal.is_privileged()) {
                    return make_error(ErrorCode::PermissionDenied,
                                      "DDL statements require admin privileges");
                }
                return {};
            } else if constexpr (std::is_same_v<T, query::DropIndexStmt> ||
                                 std::is_same_v<T, query::CreateViewStmt> ||
                                 std::is_same_v<T, query::DropViewStmt> ||
                                 std::is_same_v<T, query::CreateTriggerStmt> ||
                                 std::is_same_v<T, query::DropTriggerStmt>) {
                if (!principal.is_privileged()) {
                    return make_error(ErrorCode::PermissionDenied,
                                      "DDL statements require admin privileges");
                }
                return {};
            } else if constexpr (std::is_same_v<T, query::VacuumStmt>) {
                if (s.table_name.has_value()) {
                    if (auto r = check_internal(*s.table_name); !r) {
                        return r;
                    }
                }
                if (!principal.is_privileged()) {
                    return make_error(ErrorCode::PermissionDenied,
                                      "VACUUM requires admin privileges");
                }
                return {};
            } else if constexpr (std::is_same_v<T, query::AnalyzeStmt>) {
                if (s.table_name.has_value()) {
                    if (auto r = check_internal(*s.table_name); !r) {
                        return r;
                    }
                }
                if (!principal.is_privileged()) {
                    return make_error(ErrorCode::PermissionDenied,
                                      "ANALYZE requires admin privileges");
                }
                return {};
            } else if constexpr (std::is_same_v<T, query::BackupStmt>) {
                if (!principal.is_privileged()) {
                    return make_error(ErrorCode::PermissionDenied,
                                      "BACKUP TO requires admin privileges");
                }
                return {};
            } else if constexpr (std::is_same_v<T, query::PrepareTransactionStmt> ||
                                 std::is_same_v<T, query::CommitPreparedStmt> ||
                                 std::is_same_v<T, query::RollbackPreparedStmt>) {
                if (!principal.is_privileged()) {
                    return make_error(ErrorCode::PermissionDenied,
                                      "Two-phase commit requires admin privileges");
                }
                return {};
            } else if constexpr (std::is_same_v<T, query::SelectStmt>) {
                return auth_select(s);
            } else if constexpr (std::is_same_v<T, query::InsertStmt>) {
                if (auto r = check_internal(s.table_name); !r) {
                    return r;
                }
                if (principal.role == UserRole::Viewer) {
                    return make_error(ErrorCode::PermissionDenied,
                                      "Write operations are not permitted for viewer role");
                }
                if (!principal.can_access_table(s.table_name)) {
                    return make_error(ErrorCode::PermissionDenied,
                                      "Permission denied for table '" + s.table_name + "'");
                }
                for (const auto& row : s.rows) {
                    for (const auto& expr : row) {
                        if (expr != nullptr) {
                            if (auto r = auth_expr(*expr); !r) return r;
                        }
                    }
                }
                for (const auto& item : s.returning) {
                    if (item.expr != nullptr) {
                        if (auto r = auth_expr(*item.expr); !r) return r;
                    }
                }
                return {};
            } else if constexpr (std::is_same_v<T, query::UpdateStmt>) {
                if (auto r = check_internal(s.table_name); !r) {
                    return r;
                }
                if (principal.role == UserRole::Viewer) {
                    return make_error(ErrorCode::PermissionDenied,
                                      "Write operations are not permitted for viewer role");
                }
                if (!principal.can_access_table(s.table_name)) {
                    return make_error(ErrorCode::PermissionDenied,
                                      "Permission denied for table '" + s.table_name + "'");
                }
                for (const auto& a : s.assignments) {
                    if (a.value != nullptr) {
                        if (auto r = auth_expr(*a.value); !r) return r;
                    }
                }
                if (s.where_clause != nullptr) {
                    if (auto r = auth_expr(*s.where_clause); !r) return r;
                }
                for (const auto& item : s.returning) {
                    if (item.expr != nullptr) {
                        if (auto r = auth_expr(*item.expr); !r) return r;
                    }
                }
                return {};
            } else if constexpr (std::is_same_v<T, query::DeleteStmt>) {
                if (auto r = check_internal(s.table_name); !r) {
                    return r;
                }
                if (principal.role == UserRole::Viewer) {
                    return make_error(ErrorCode::PermissionDenied,
                                      "Write operations are not permitted for viewer role");
                }
                if (!principal.can_access_table(s.table_name)) {
                    return make_error(ErrorCode::PermissionDenied,
                                      "Permission denied for table '" + s.table_name + "'");
                }
                if (s.where_clause != nullptr) {
                    if (auto r = auth_expr(*s.where_clause); !r) return r;
                }
                for (const auto& item : s.returning) {
                    if (item.expr != nullptr) {
                        if (auto r = auth_expr(*item.expr); !r) return r;
                    }
                }
                return {};
            } else if constexpr (std::is_same_v<T, query::SavepointStmt> ||
                                 std::is_same_v<T, query::ReleaseSavepointStmt> ||
                                 std::is_same_v<T, query::RollbackToSavepointStmt>) {
                if (principal.role == UserRole::Viewer) {
                    return make_error(ErrorCode::PermissionDenied,
                                      "Savepoint statements are not permitted for viewer role");
                }
                return {};
            } else {
                // BeginStmt, CommitStmt, RollbackStmt, SetIsolationLevelStmt
                return {};
            }
        },
        stmt);
}

Result<void> authorize_explain(const AuthPrincipal& principal, const query::Statement& stmt)
{
    if (principal.role == UserRole::Editor || principal.role == UserRole::Viewer) {
        if (!std::holds_alternative<query::SelectStmt>(stmt)) {
            return make_error(ErrorCode::PermissionDenied,
                              "EXPLAIN is only permitted on SELECT statements for this role");
        }
    }
    return authorize_statement(principal, stmt);
}

std::string serialize_allowed_tables(const std::vector<std::string>& tables)
{
    std::vector<std::string> normalized;
    normalized.reserve(tables.size());
    for (const auto& t : tables) {
        std::string lower = to_lower_ascii(t);
        if (!lower.empty() &&
            std::find(normalized.begin(), normalized.end(), lower) == normalized.end()) {
            normalized.push_back(std::move(lower));
        }
    }
    std::sort(normalized.begin(), normalized.end());

    std::string out;
    for (std::size_t i = 0; i < normalized.size(); ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        out += normalized[i];
    }
    return out;
}

std::vector<std::string> parse_allowed_tables(std::string_view encoded)
{
    std::vector<std::string> result;
    if (encoded.empty()) {
        return result;
    }
    std::stringstream ss{std::string(encoded)};
    std::string item;
    while (std::getline(ss, item, ',')) {
        std::string lower = to_lower_ascii(item);
        if (!lower.empty() &&
            std::find(result.begin(), result.end(), lower) == result.end()) {
            result.push_back(std::move(lower));
        }
    }
    return result;
}

} // namespace auth

} // namespace tdb
