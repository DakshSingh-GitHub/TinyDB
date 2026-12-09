#include "tinydb/common/auth.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <variant>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "tinydb/common/crypto.hpp"

namespace tinydb {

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
    if (const char* env_dir = std::getenv("TINYDB_AUTH_DIR");
        env_dir != nullptr && env_dir[0] != '\0') {
        return std::filesystem::path(env_dir);
    }
    if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        return std::filesystem::path(home) / ".tinydb";
    }
#if defined(_WIN32)
    if (const char* profile = std::getenv("USERPROFILE");
        profile != nullptr && profile[0] != '\0') {
        return std::filesystem::path(profile) / ".tinydb";
    }
#endif
    return std::filesystem::current_path() / ".tinydb";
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
    const std::string payload = std::string(kMasterUsername) + ":" + *hashed + "\n";

#if !defined(_WIN32)
    const int fd = ::open(file_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, S_IRUSR | S_IWUSR);
    if (fd < 0) {
        return make_error(ErrorCode::IOError,
                          "Failed to open master auth file '" + file_path.string() + "'");
    }
    ::fchmod(fd, S_IRUSR | S_IWUSR);
    std::size_t written = 0;
    while (written < payload.size()) {
        const ssize_t n = ::write(fd, payload.data() + written, payload.size() - written);
        if (n <= 0) {
            ::close(fd);
            return make_error(ErrorCode::IOError,
                              "Failed to write master auth file '" + file_path.string() + "'");
        }
        written += static_cast<std::size_t>(n);
    }
    ::close(fd);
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
    const std::filesystem::path file_path = master_auth_path();
    std::ifstream in(file_path);
    if (!in) {
        return make_error(ErrorCode::IOError,
                          "Failed to read master auth file '" + file_path.string() + "'");
    }
    std::string line;
    if (!std::getline(in, line)) {
        return make_error(ErrorCode::IOError, "Master auth file is empty");
    }
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
        line.pop_back();
    }

    const std::string prefix = std::string(kMasterUsername) + ":";
    std::string_view hash_sv = line;
    if (hash_sv.rfind(prefix, 0) == 0) {
        hash_sv.remove_prefix(prefix.size());
    }
    return crypto::verify_password(password, hash_sv);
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

    return std::visit(
        [&](const auto& s) -> Result<void> {
            using T = std::decay_t<decltype(s)>;
            if constexpr (std::is_same_v<T, query::CreateTableStmt> ||
                          std::is_same_v<T, query::DropTableStmt> ||
                          std::is_same_v<T, query::CreateIndexStmt>) {
                if (auto r = check_internal(s.table_name); !r) {
                    return r;
                }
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
            } else if constexpr (std::is_same_v<T, query::PrepareTransactionStmt> ||
                                 std::is_same_v<T, query::CommitPreparedStmt> ||
                                 std::is_same_v<T, query::RollbackPreparedStmt>) {
                if (!principal.is_privileged()) {
                    return make_error(ErrorCode::PermissionDenied,
                                      "Two-phase commit requires admin privileges");
                }
                return {};
            } else if constexpr (std::is_same_v<T, query::SelectStmt>) {
                if (auto r = check_internal(s.table_name); !r) {
                    return r;
                }
                if (!principal.can_access_table(s.table_name)) {
                    return make_error(ErrorCode::PermissionDenied,
                                      "Permission denied for table '" + s.table_name + "'");
                }
                return {};
            } else if constexpr (std::is_same_v<T, query::InsertStmt> ||
                                 std::is_same_v<T, query::UpdateStmt> ||
                                 std::is_same_v<T, query::DeleteStmt>) {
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

} // namespace tinydb
