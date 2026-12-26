#pragma once

#include <cstddef>
#include <string_view>
#include <vector>

#include "tinydb/common/status.hpp"
#include "tinydb/query/ast.hpp"
#include "tinydb/query/lexer.hpp"

namespace tinydb::query {

class Parser {
public:
    static constexpr std::size_t MAX_EXPR_DEPTH = 256;
    static constexpr std::size_t MAX_EXPR_NODES = 1024;

    explicit Parser(std::vector<Token> tokens, std::string_view raw_sql = {}) noexcept
        : tokens_(std::move(tokens)), raw_sql_(raw_sql)
    {}

    [[nodiscard]] static Result<std::vector<Statement>> parse_sql(std::string_view sql);
    [[nodiscard]] static Result<Statement> parse_single(std::string_view sql);
    [[nodiscard]] static Result<std::pair<Statement, uint32_t>> parse_prepared(std::string_view sql);

    [[nodiscard]] Result<std::vector<Statement>> parse_all();
    [[nodiscard]] uint32_t param_count() const noexcept { return max_param_index_; }

private:
    [[nodiscard]] const Token& peek(std::size_t ahead = 0) const noexcept;
    const Token& advance() noexcept;
    [[nodiscard]] bool check(TokenType type) const noexcept;
    bool match(TokenType type) noexcept;
    [[nodiscard]] Result<Token> expect(TokenType type, std::string_view expected_desc);

    [[nodiscard]] Result<Statement> parse_statement();
    [[nodiscard]] Result<Statement> parse_create();
    [[nodiscard]] Result<Statement> parse_create_table();
    [[nodiscard]] Result<Statement> parse_create_index(bool unique, bool is_fulltext = false);
    [[nodiscard]] Result<Statement> parse_create_view(bool or_replace);
    [[nodiscard]] Result<Statement> parse_create_trigger();
    [[nodiscard]] Result<Statement> parse_drop();
    [[nodiscard]] Result<Statement> parse_alter();
    [[nodiscard]] Result<std::vector<SelectItem>> parse_returning_clause();
    [[nodiscard]] Result<Statement> parse_insert();
    [[nodiscard]] Result<Statement> parse_select();
    [[nodiscard]] Result<SelectStmt> parse_select_stmt();
    [[nodiscard]] Result<SelectStmt> parse_select_core();
    [[nodiscard]] Result<TableRef> parse_table_ref();
    [[nodiscard]] Result<Statement> parse_with();
    [[nodiscard]] Result<Statement> parse_update();
    [[nodiscard]] Result<Statement> parse_delete();

    [[nodiscard]] Result<DataType> parse_data_type();
    [[nodiscard]] Result<transaction::IsolationLevel> parse_isolation_level();
    [[nodiscard]] Result<std::string> parse_identifier(std::string_view role);

    // Expression parsing (lowest to highest precedence)
    [[nodiscard]] Result<ExprPtr> parse_expr();
    [[nodiscard]] Result<ExprPtr> parse_or();
    [[nodiscard]] Result<ExprPtr> parse_and();
    [[nodiscard]] Result<ExprPtr> parse_not();
    [[nodiscard]] Result<ExprPtr> parse_comparison();
    [[nodiscard]] Result<ExprPtr> parse_additive();
    [[nodiscard]] Result<ExprPtr> parse_multiplicative();
    [[nodiscard]] Result<ExprPtr> parse_unary();
    [[nodiscard]] Result<ExprPtr> parse_primary();

    std::vector<Token> tokens_;
    std::string_view raw_sql_{};
    std::size_t pos_{0};
    std::size_t expr_depth_{0};
    uint32_t next_qmark_param_{0};
    uint32_t max_param_index_{0};
};

} // namespace tinydb::query
