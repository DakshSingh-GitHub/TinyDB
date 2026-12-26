#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "tinydb/common/status.hpp"
#include "tinydb/query/ast.hpp"

namespace tinydb {

enum class UserRole : uint8_t {
    System,
    ParentSuperuser,
    Admin,
    Editor,
    Viewer,
};

struct AuthPrincipal {
    std::string username{"system"};
    UserRole role{UserRole::System};
    std::unordered_set<std::string> allowed_tables; // Lowercase; empty means all tables.
    bool is_parent{false};

    [[nodiscard]] std::string display_name() const
    {
        return is_parent ? (username + "@tdb") : username;
    }

    [[nodiscard]] bool is_privileged() const noexcept
    {
        return role == UserRole::System || role == UserRole::ParentSuperuser ||
               role == UserRole::Admin;
    }

    [[nodiscard]] bool can_access_table(std::string_view table_name) const;
};

struct UserSummary {
    std::string username;
    UserRole role{UserRole::Viewer};
    std::vector<std::string> allowed_tables;
};

namespace auth {

inline constexpr std::string_view kMasterUsername = "tdb";
inline constexpr std::string_view kUsersTableName = "__tinydb_users";
inline constexpr std::string_view kStatsTableName = "__tinydb_stats";
inline constexpr std::string_view kInternalTablePrefix = "__tinydb_";

[[nodiscard]] std::string to_lower_ascii(std::string_view text);
[[nodiscard]] bool is_internal_table(std::string_view table_name);

[[nodiscard]] std::string_view role_to_string(UserRole role) noexcept;
[[nodiscard]] std::optional<UserRole> parse_user_role(std::string_view role_str);

[[nodiscard]] std::filesystem::path resolve_auth_dir();
[[nodiscard]] std::filesystem::path master_auth_path();
[[nodiscard]] bool master_user_exists();
[[nodiscard]] Result<void> create_master_user(std::string_view password);
[[nodiscard]] Result<bool> verify_master_user(std::string_view username,
                                              std::string_view password);
[[nodiscard]] Result<void> upsert_parent_user(std::string_view username,
                                              std::string_view password, UserRole role);
[[nodiscard]] Result<std::optional<AuthPrincipal>> authenticate_parent_user(
    std::string_view username, std::string_view password);

[[nodiscard]] Result<void> authorize_statement(const AuthPrincipal& principal,
                                               const query::Statement& stmt);
[[nodiscard]] Result<void> authorize_explain(const AuthPrincipal& principal,
                                             const query::Statement& stmt);

[[nodiscard]] std::string serialize_allowed_tables(const std::vector<std::string>& tables);
[[nodiscard]] std::vector<std::string> parse_allowed_tables(std::string_view encoded);

} // namespace auth

} // namespace tinydb
