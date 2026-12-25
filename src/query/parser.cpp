#include "tinydb/query/parser.hpp"

#include <charconv>
#include <cstdlib>
#include <string>

namespace tinydb::query {

Result<std::vector<Statement>> Parser::parse_sql(std::string_view sql)
{
    Lexer lexer(sql);
    auto tokens = lexer.tokenize();
    if (!tokens) {
        return std::unexpected(tokens.error());
    }
    Parser parser(std::move(*tokens));
    return parser.parse_all();
}

Result<Statement> Parser::parse_single(std::string_view sql)
{
    auto stmts = parse_sql(sql);
    if (!stmts) {
        return std::unexpected(stmts.error());
    }
    if (stmts->empty()) {
        return make_error(ErrorCode::SyntaxError, "Empty SQL statement");
    }
    if (stmts->size() > 1) {
        return make_error(ErrorCode::SyntaxError, "Expected a single SQL statement");
    }
    return std::move(stmts->front());
}

const Token& Parser::peek(std::size_t ahead) const noexcept
{
    if (pos_ + ahead >= tokens_.size()) {
        return tokens_.back();
    }
    return tokens_[pos_ + ahead];
}

const Token& Parser::advance() noexcept
{
    const Token& tok = peek();
    if (pos_ + 1 < tokens_.size()) {
        ++pos_;
    }
    return tok;
}

bool Parser::check(TokenType type) const noexcept
{
    return peek().type == type;
}

bool Parser::match(TokenType type) noexcept
{
    if (check(type)) {
        advance();
        return true;
    }
    return false;
}

Result<Token> Parser::expect(TokenType type, std::string_view expected_desc)
{
    if (check(type)) {
        return advance();
    }
    const Token& tok = peek();
    return make_error(ErrorCode::SyntaxError,
                      "Expected " + std::string(expected_desc) + ", found '" +
                          (tok.text.empty() ? "EOF" : tok.text) + "' at line " +
                          std::to_string(tok.line) + ", col " + std::to_string(tok.column));
}

Result<std::string> Parser::parse_identifier(std::string_view role)
{
    auto tok = expect(TokenType::IDENTIFIER, role);
    if (!tok) {
        return std::unexpected(tok.error());
    }
    return tok->text;
}

Result<std::vector<Statement>> Parser::parse_all()
{
    std::vector<Statement> stmts;
    while (!check(TokenType::END_OF_FILE)) {
        while (match(TokenType::SEMICOLON)) {}
        if (check(TokenType::END_OF_FILE)) {
            break;
        }
        auto stmt = parse_statement();
        if (!stmt) {
            return std::unexpected(stmt.error());
        }
        stmts.push_back(std::move(*stmt));
        if (!check(TokenType::END_OF_FILE)) {
            if (auto semi = expect(TokenType::SEMICOLON, "';'"); !semi) {
                return std::unexpected(semi.error());
            }
        }
    }
    return stmts;
}

Result<Statement> Parser::parse_statement()
{
    switch (peek().type) {
    case TokenType::KW_CREATE:
        return parse_create();
    case TokenType::KW_DROP:
        return parse_drop_table();
    case TokenType::KW_INSERT:
        return parse_insert();
    case TokenType::KW_SELECT:
        return parse_select();
    case TokenType::KW_UPDATE:
        return parse_update();
    case TokenType::KW_DELETE:
        return parse_delete();
    case TokenType::KW_BEGIN: {
        advance();
        match(TokenType::KW_TRANSACTION);
        BeginStmt stmt{};
        if (match(TokenType::KW_ISOLATION)) {
            if (auto r = expect(TokenType::KW_LEVEL, "LEVEL"); !r) {
                return std::unexpected(r.error());
            }
            auto iso = parse_isolation_level();
            if (!iso) {
                return std::unexpected(iso.error());
            }
            stmt.isolation_level = *iso;
        }
        return Statement{stmt};
    }
    case TokenType::KW_COMMIT: {
        advance();
        if (match(TokenType::KW_PREPARED)) {
            auto gid = expect(TokenType::STRING_LITERAL, "prepared transaction GID string");
            if (!gid) {
                return std::unexpected(gid.error());
            }
            return Statement{CommitPreparedStmt{gid->text}};
        }
        match(TokenType::KW_TRANSACTION);
        return Statement{CommitStmt{}};
    }
    case TokenType::KW_ROLLBACK: {
        advance();
        if (match(TokenType::KW_PREPARED)) {
            auto gid = expect(TokenType::STRING_LITERAL, "prepared transaction GID string");
            if (!gid) {
                return std::unexpected(gid.error());
            }
            return Statement{RollbackPreparedStmt{gid->text}};
        }
        match(TokenType::KW_TRANSACTION);
        if (match(TokenType::KW_TO)) {
            match(TokenType::KW_SAVEPOINT);
            auto sp = parse_identifier("savepoint name");
            if (!sp) {
                return std::unexpected(sp.error());
            }
            return Statement{RollbackToSavepointStmt{std::move(*sp)}};
        }
        return Statement{RollbackStmt{}};
    }
    case TokenType::KW_SAVEPOINT: {
        advance();
        auto sp = parse_identifier("savepoint name");
        if (!sp) {
            return std::unexpected(sp.error());
        }
        return Statement{SavepointStmt{std::move(*sp)}};
    }
    case TokenType::KW_RELEASE: {
        advance();
        match(TokenType::KW_SAVEPOINT);
        auto sp = parse_identifier("savepoint name");
        if (!sp) {
            return std::unexpected(sp.error());
        }
        return Statement{ReleaseSavepointStmt{std::move(*sp)}};
    }
    case TokenType::KW_PREPARE: {
        advance();
        if (auto r = expect(TokenType::KW_TRANSACTION, "TRANSACTION"); !r) {
            return std::unexpected(r.error());
        }
        auto gid = expect(TokenType::STRING_LITERAL, "prepared transaction GID string");
        if (!gid) {
            return std::unexpected(gid.error());
        }
        return Statement{PrepareTransactionStmt{gid->text}};
    }
    case TokenType::KW_SET: {
        advance();
        if (auto r = expect(TokenType::KW_TRANSACTION, "TRANSACTION"); !r) {
            return std::unexpected(r.error());
        }
        if (auto r = expect(TokenType::KW_ISOLATION, "ISOLATION"); !r) {
            return std::unexpected(r.error());
        }
        if (auto r = expect(TokenType::KW_LEVEL, "LEVEL"); !r) {
            return std::unexpected(r.error());
        }
        auto iso = parse_isolation_level();
        if (!iso) {
            return std::unexpected(iso.error());
        }
        return Statement{SetIsolationLevelStmt{*iso}};
    }
    case TokenType::KW_VACUUM: {
        advance();
        VacuumStmt stmt{};
        if (check(TokenType::IDENTIFIER)) {
            auto tbl = parse_identifier("table name");
            if (!tbl) {
                return std::unexpected(tbl.error());
            }
            stmt.table_name = std::move(*tbl);
        }
        return Statement{std::move(stmt)};
    }
    default: {
        const Token& tok = peek();
        return make_error(ErrorCode::SyntaxError,
                          "Unexpected token '" + tok.text + "' at line " +
                              std::to_string(tok.line) + ", col " + std::to_string(tok.column));
    }
    }
}

Result<Statement> Parser::parse_create()
{
    advance(); // CREATE
    if (match(TokenType::KW_UNIQUE)) {
        if (auto r = expect(TokenType::KW_INDEX, "INDEX"); !r) {
            return std::unexpected(r.error());
        }
        return parse_create_index(true);
    }
    if (match(TokenType::KW_TABLE)) {
        return parse_create_table();
    }
    if (match(TokenType::KW_INDEX)) {
        return parse_create_index(false);
    }
    return make_error(ErrorCode::SyntaxError,
                      "Expected TABLE or INDEX after CREATE at line " +
                          std::to_string(peek().line));
}

Result<transaction::IsolationLevel> Parser::parse_isolation_level()
{
    if (match(TokenType::KW_READ)) {
        if (auto r = expect(TokenType::KW_COMMITTED, "COMMITTED"); !r) {
            return std::unexpected(r.error());
        }
        return transaction::IsolationLevel::READ_COMMITTED;
    }
    if (match(TokenType::KW_REPEATABLE)) {
        if (auto r = expect(TokenType::KW_READ, "READ"); !r) {
            return std::unexpected(r.error());
        }
        return transaction::IsolationLevel::REPEATABLE_READ;
    }
    if (match(TokenType::KW_SERIALIZABLE)) {
        return transaction::IsolationLevel::SERIALIZABLE;
    }
    return make_error(ErrorCode::SyntaxError,
                      "Expected isolation level (READ COMMITTED, REPEATABLE READ, or SERIALIZABLE)");
}

Result<DataType> Parser::parse_data_type()
{
    const Token& tok = peek();
    switch (tok.type) {
    case TokenType::KW_INT:
        advance();
        return DataType::INT64;
    case TokenType::KW_DOUBLE:
        advance();
        return DataType::DOUBLE;
    case TokenType::KW_VARCHAR:
        advance();
        // Optional length specification: VARCHAR(255)
        if (match(TokenType::LPAREN)) {
            if (auto len = expect(TokenType::INT_LITERAL, "VARCHAR length"); !len) {
                return std::unexpected(len.error());
            }
            if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) {
                return std::unexpected(rp.error());
            }
        }
        return DataType::VARCHAR;
    case TokenType::KW_BOOL:
        advance();
        return DataType::BOOL;
    default:
        return make_error(ErrorCode::SyntaxError,
                          "Expected data type (INT/INT64/DOUBLE/VARCHAR/BOOL), found '" +
                              tok.text + "' at line " + std::to_string(tok.line));
    }
}

Result<Statement> Parser::parse_create_table()
{
    CreateTableStmt stmt{};
    if (match(TokenType::KW_IF)) {
        if (auto r = expect(TokenType::KW_NOT, "NOT"); !r) return std::unexpected(r.error());
        if (auto r = expect(TokenType::KW_EXISTS, "EXISTS"); !r) return std::unexpected(r.error());
        stmt.if_not_exists = true;
    }

    auto tname = parse_identifier("table name");
    if (!tname) return std::unexpected(tname.error());
    stmt.table_name = std::move(*tname);

    if (auto lp = expect(TokenType::LPAREN, "'('"); !lp) return std::unexpected(lp.error());

    bool first = true;
    while (!check(TokenType::RPAREN) && !check(TokenType::END_OF_FILE)) {
        if (!first) {
            if (auto c = expect(TokenType::COMMA, "','"); !c) return std::unexpected(c.error());
        }
        first = false;

        auto cname = parse_identifier("column name");
        if (!cname) return std::unexpected(cname.error());
        auto ctype = parse_data_type();
        if (!ctype) return std::unexpected(ctype.error());

        ColumnDef col{};
        col.name = std::move(*cname);
        col.type = *ctype;
        col.nullable = true;
        col.primary_key = false;

        while (true) {
            if (match(TokenType::KW_PRIMARY)) {
                if (auto k = expect(TokenType::KW_KEY, "KEY"); !k) {
                    return std::unexpected(k.error());
                }
                col.primary_key = true;
                col.nullable = false;
            } else if (match(TokenType::KW_NOT)) {
                if (auto n = expect(TokenType::KW_NULL, "NULL"); !n) {
                    return std::unexpected(n.error());
                }
                col.nullable = false;
            } else if (match(TokenType::KW_NULL)) {
                if (col.primary_key) {
                    return make_error(ErrorCode::SyntaxError,
                                      "PRIMARY KEY column cannot be NULL");
                }
                col.nullable = true;
            } else {
                break;
            }
        }
        stmt.columns.push_back(std::move(col));
    }

    if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) return std::unexpected(rp.error());
    if (stmt.columns.empty()) {
        return make_error(ErrorCode::SyntaxError, "CREATE TABLE must define at least one column");
    }
    return Statement{std::move(stmt)};
}

Result<Statement> Parser::parse_create_index(bool unique)
{
    CreateIndexStmt stmt{};
    stmt.unique = unique;

    auto iname = parse_identifier("index name");
    if (!iname) return std::unexpected(iname.error());
    stmt.index_name = std::move(*iname);

    if (auto on = expect(TokenType::KW_ON, "ON"); !on) return std::unexpected(on.error());

    auto tname = parse_identifier("table name");
    if (!tname) return std::unexpected(tname.error());
    stmt.table_name = std::move(*tname);

    if (auto lp = expect(TokenType::LPAREN, "'('"); !lp) return std::unexpected(lp.error());
    auto cname = parse_identifier("column name");
    if (!cname) return std::unexpected(cname.error());
    stmt.column_name = std::move(*cname);
    if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) return std::unexpected(rp.error());

    return Statement{std::move(stmt)};
}

Result<Statement> Parser::parse_drop_table()
{
    advance(); // DROP
    if (auto t = expect(TokenType::KW_TABLE, "TABLE"); !t) return std::unexpected(t.error());
    DropTableStmt stmt{};
    if (match(TokenType::KW_IF)) {
        if (auto e = expect(TokenType::KW_EXISTS, "EXISTS"); !e) return std::unexpected(e.error());
        stmt.if_exists = true;
    }
    auto tname = parse_identifier("table name");
    if (!tname) return std::unexpected(tname.error());
    stmt.table_name = std::move(*tname);
    return Statement{std::move(stmt)};
}

Result<Statement> Parser::parse_insert()
{
    advance(); // INSERT
    if (auto into = expect(TokenType::KW_INTO, "INTO"); !into) return std::unexpected(into.error());

    InsertStmt stmt{};
    auto tname = parse_identifier("table name");
    if (!tname) return std::unexpected(tname.error());
    stmt.table_name = std::move(*tname);

    // Optional column list
    if (match(TokenType::LPAREN)) {
        bool first = true;
        while (!check(TokenType::RPAREN) && !check(TokenType::END_OF_FILE)) {
            if (!first) {
                if (auto c = expect(TokenType::COMMA, "','"); !c) return std::unexpected(c.error());
            }
            first = false;
            auto cname = parse_identifier("column name");
            if (!cname) return std::unexpected(cname.error());
            stmt.columns.push_back(std::move(*cname));
        }
        if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) return std::unexpected(rp.error());
    }

    if (auto vals = expect(TokenType::KW_VALUES, "VALUES"); !vals) {
        return std::unexpected(vals.error());
    }

    do {
        if (auto lp = expect(TokenType::LPAREN, "'('"); !lp) return std::unexpected(lp.error());
        std::vector<ExprPtr> row;
        bool first = true;
        while (!check(TokenType::RPAREN) && !check(TokenType::END_OF_FILE)) {
            if (!first) {
                if (auto c = expect(TokenType::COMMA, "','"); !c) return std::unexpected(c.error());
            }
            first = false;
            auto expr = parse_expr();
            if (!expr) return std::unexpected(expr.error());
            row.push_back(std::move(*expr));
        }
        if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) return std::unexpected(rp.error());
        stmt.rows.push_back(std::move(row));
    } while (match(TokenType::COMMA));

    return Statement{std::move(stmt)};
}

Result<Statement> Parser::parse_select()
{
    advance(); // SELECT
    SelectStmt stmt{};

    do {
        if (match(TokenType::STAR)) {
            stmt.select_list.push_back(SelectItem{true, nullptr, std::nullopt});
        } else {
            auto expr = parse_expr();
            if (!expr) return std::unexpected(expr.error());
            std::optional<std::string> alias;
            if (match(TokenType::KW_AS)) {
                auto a = parse_identifier("column alias");
                if (!a) return std::unexpected(a.error());
                alias = std::move(*a);
            } else if (check(TokenType::IDENTIFIER)) {
                alias = advance().text;
            }
            stmt.select_list.push_back(SelectItem{false, std::move(*expr), std::move(alias)});
        }
    } while (match(TokenType::COMMA));

    if (auto from = expect(TokenType::KW_FROM, "FROM"); !from) return std::unexpected(from.error());
    auto tname = parse_identifier("table name");
    if (!tname) return std::unexpected(tname.error());
    stmt.table_name = std::move(*tname);

    if (match(TokenType::KW_WHERE)) {
        auto where = parse_expr();
        if (!where) return std::unexpected(where.error());
        stmt.where_clause = std::move(*where);
    }

    if (match(TokenType::KW_ORDER)) {
        if (auto by = expect(TokenType::KW_BY, "BY"); !by) return std::unexpected(by.error());
        do {
            auto col = parse_identifier("ORDER BY column");
            if (!col) return std::unexpected(col.error());
            bool asc = true;
            if (match(TokenType::KW_ASC)) {
                asc = true;
            } else if (match(TokenType::KW_DESC)) {
                asc = false;
            }
            stmt.order_by.push_back(OrderByItem{std::move(*col), asc});
        } while (match(TokenType::COMMA));
    }

    if (match(TokenType::KW_LIMIT)) {
        auto lim = expect(TokenType::INT_LITERAL, "LIMIT integer");
        if (!lim) return std::unexpected(lim.error());
        uint64_t val = 0;
        const auto [ptr, ec] =
            std::from_chars(lim->text.data(), lim->text.data() + lim->text.size(), val);
        if (ec != std::errc{} || ptr != lim->text.data() + lim->text.size()) {
            return make_error(ErrorCode::SyntaxError, "Invalid LIMIT value: " + lim->text);
        }
        stmt.limit = val;
    }

    return Statement{std::move(stmt)};
}

Result<Statement> Parser::parse_update()
{
    advance(); // UPDATE
    UpdateStmt stmt{};

    auto tname = parse_identifier("table name");
    if (!tname) return std::unexpected(tname.error());
    stmt.table_name = std::move(*tname);

    if (auto set = expect(TokenType::KW_SET, "SET"); !set) return std::unexpected(set.error());

    do {
        auto cname = parse_identifier("column name");
        if (!cname) return std::unexpected(cname.error());
        if (auto eq = expect(TokenType::EQ, "'='"); !eq) return std::unexpected(eq.error());
        auto val = parse_expr();
        if (!val) return std::unexpected(val.error());
        stmt.assignments.push_back(Assignment{std::move(*cname), std::move(*val)});
    } while (match(TokenType::COMMA));

    if (match(TokenType::KW_WHERE)) {
        auto where = parse_expr();
        if (!where) return std::unexpected(where.error());
        stmt.where_clause = std::move(*where);
    }

    return Statement{std::move(stmt)};
}

Result<Statement> Parser::parse_delete()
{
    advance(); // DELETE
    if (auto from = expect(TokenType::KW_FROM, "FROM"); !from) return std::unexpected(from.error());

    DeleteStmt stmt{};
    auto tname = parse_identifier("table name");
    if (!tname) return std::unexpected(tname.error());
    stmt.table_name = std::move(*tname);

    if (match(TokenType::KW_WHERE)) {
        auto where = parse_expr();
        if (!where) return std::unexpected(where.error());
        stmt.where_clause = std::move(*where);
    }

    return Statement{std::move(stmt)};
}

// ---- Expression Parsing ----

namespace {

struct ExprDepthGuard {
    std::size_t& depth;
    explicit ExprDepthGuard(std::size_t& d) noexcept : depth(d) { ++depth; }
    ~ExprDepthGuard() { --depth; }
    ExprDepthGuard(const ExprDepthGuard&) = delete;
    ExprDepthGuard& operator=(const ExprDepthGuard&) = delete;
};

} // namespace

Result<ExprPtr> Parser::parse_expr()
{
    ExprDepthGuard guard(expr_depth_);
    if (expr_depth_ > MAX_EXPR_DEPTH) {
        return make_error(ErrorCode::SyntaxError,
                          "Expression nesting exceeds maximum recursion depth");
    }
    return parse_or();
}

Result<ExprPtr> Parser::parse_or()
{
    auto lhs = parse_and();
    if (!lhs) return lhs;
    std::size_t chain_len = 0;
    while (match(TokenType::KW_OR)) {
        if (++chain_len > MAX_EXPR_DEPTH) {
            return make_error(ErrorCode::SyntaxError,
                              "Expression chain exceeds maximum depth");
        }
        auto rhs = parse_and();
        if (!rhs) return rhs;
        lhs = std::make_unique<Expr>(
            Expr{BinaryExpr{BinaryOp::OR, std::move(*lhs), std::move(*rhs)}});
    }
    return lhs;
}

Result<ExprPtr> Parser::parse_and()
{
    auto lhs = parse_not();
    if (!lhs) return lhs;
    std::size_t chain_len = 0;
    while (match(TokenType::KW_AND)) {
        if (++chain_len > MAX_EXPR_DEPTH) {
            return make_error(ErrorCode::SyntaxError,
                              "Expression chain exceeds maximum depth");
        }
        auto rhs = parse_not();
        if (!rhs) return rhs;
        lhs = std::make_unique<Expr>(
            Expr{BinaryExpr{BinaryOp::AND, std::move(*lhs), std::move(*rhs)}});
    }
    return lhs;
}

Result<ExprPtr> Parser::parse_not()
{
    if (match(TokenType::KW_NOT)) {
        ExprDepthGuard guard(expr_depth_);
        if (expr_depth_ > MAX_EXPR_DEPTH) {
            return make_error(ErrorCode::SyntaxError,
                              "Expression nesting exceeds maximum recursion depth");
        }
        auto operand = parse_not();
        if (!operand) return operand;
        return std::make_unique<Expr>(Expr{UnaryExpr{UnaryOp::NOT, std::move(*operand)}});
    }
    return parse_comparison();
}

Result<ExprPtr> Parser::parse_comparison()
{
    auto lhs = parse_additive();
    if (!lhs) return lhs;

    if (match(TokenType::KW_IS)) {
        const bool is_not = match(TokenType::KW_NOT);
        if (auto n = expect(TokenType::KW_NULL, "NULL"); !n) return std::unexpected(n.error());
        return std::make_unique<Expr>(Expr{UnaryExpr{
            is_not ? UnaryOp::IS_NOT_NULL : UnaryOp::IS_NULL,
            std::move(*lhs),
        }});
    }

    std::optional<BinaryOp> op;
    switch (peek().type) {
    case TokenType::EQ:
        op = BinaryOp::EQ;
        break;
    case TokenType::NEQ:
        op = BinaryOp::NEQ;
        break;
    case TokenType::LT:
        op = BinaryOp::LT;
        break;
    case TokenType::LTE:
        op = BinaryOp::LTE;
        break;
    case TokenType::GT:
        op = BinaryOp::GT;
        break;
    case TokenType::GTE:
        op = BinaryOp::GTE;
        break;
    default:
        break;
    }

    if (op.has_value()) {
        advance();
        auto rhs = parse_additive();
        if (!rhs) return rhs;
        return std::make_unique<Expr>(
            Expr{BinaryExpr{*op, std::move(*lhs), std::move(*rhs)}});
    }
    return lhs;
}

Result<ExprPtr> Parser::parse_additive()
{
    auto lhs = parse_multiplicative();
    if (!lhs) return lhs;
    std::size_t chain_len = 0;
    while (check(TokenType::PLUS) || check(TokenType::MINUS)) {
        if (++chain_len > MAX_EXPR_DEPTH) {
            return make_error(ErrorCode::SyntaxError,
                              "Expression chain exceeds maximum depth");
        }
        const BinaryOp op = match(TokenType::PLUS) ? BinaryOp::ADD : (advance(), BinaryOp::SUB);
        auto rhs = parse_multiplicative();
        if (!rhs) return rhs;
        lhs = std::make_unique<Expr>(
            Expr{BinaryExpr{op, std::move(*lhs), std::move(*rhs)}});
    }
    return lhs;
}

Result<ExprPtr> Parser::parse_multiplicative()
{
    auto lhs = parse_unary();
    if (!lhs) return lhs;
    std::size_t chain_len = 0;
    while (check(TokenType::STAR) || check(TokenType::SLASH) || check(TokenType::PERCENT)) {
        if (++chain_len > MAX_EXPR_DEPTH) {
            return make_error(ErrorCode::SyntaxError,
                              "Expression chain exceeds maximum depth");
        }
        BinaryOp op = BinaryOp::MUL;
        if (match(TokenType::STAR)) {
            op = BinaryOp::MUL;
        } else if (match(TokenType::SLASH)) {
            op = BinaryOp::DIV;
        } else {
            advance();
            op = BinaryOp::MOD;
        }
        auto rhs = parse_unary();
        if (!rhs) return rhs;
        lhs = std::make_unique<Expr>(
            Expr{BinaryExpr{op, std::move(*lhs), std::move(*rhs)}});
    }
    return lhs;
}

Result<ExprPtr> Parser::parse_unary()
{
    if (match(TokenType::MINUS)) {
        // Special-case INT64_MIN (-9223372036854775808) which cannot be parsed as
        // a positive int64_t followed by unary negate.
        if (peek().type == TokenType::INT_LITERAL && peek().text == "9223372036854775808") {
            advance();
            return std::make_unique<Expr>(
                Expr{LiteralExpr{Value{std::numeric_limits<int64_t>::min()}}});
        }
        ExprDepthGuard guard(expr_depth_);
        if (expr_depth_ > MAX_EXPR_DEPTH) {
            return make_error(ErrorCode::SyntaxError,
                              "Expression nesting exceeds maximum recursion depth");
        }
        auto operand = parse_unary();
        if (!operand) return operand;
        return std::make_unique<Expr>(Expr{UnaryExpr{UnaryOp::NEGATE, std::move(*operand)}});
    }
    if (match(TokenType::PLUS)) {
        ExprDepthGuard guard(expr_depth_);
        if (expr_depth_ > MAX_EXPR_DEPTH) {
            return make_error(ErrorCode::SyntaxError,
                              "Expression nesting exceeds maximum recursion depth");
        }
        auto operand = parse_unary();
        if (!operand) return operand;
        return std::make_unique<Expr>(Expr{UnaryExpr{UnaryOp::PLUS, std::move(*operand)}});
    }
    return parse_primary();
}

Result<ExprPtr> Parser::parse_primary()
{
    const Token& tok = peek();
    switch (tok.type) {
    case TokenType::INT_LITERAL: {
        advance();
        int64_t val = 0;
        const auto [ptr, ec] =
            std::from_chars(tok.text.data(), tok.text.data() + tok.text.size(), val);
        if (ec != std::errc{} || ptr != tok.text.data() + tok.text.size()) {
            return make_error(ErrorCode::SyntaxError, "Invalid integer literal: " + tok.text);
        }
        return std::make_unique<Expr>(Expr{LiteralExpr{Value{val}}});
    }
    case TokenType::DOUBLE_LITERAL: {
        advance();
        char* end = nullptr;
        const double val = std::strtod(tok.text.c_str(), &end);
        if (end == tok.text.c_str()) {
            return make_error(ErrorCode::SyntaxError, "Invalid double literal: " + tok.text);
        }
        return std::make_unique<Expr>(Expr{LiteralExpr{Value{val}}});
    }
    case TokenType::STRING_LITERAL: {
        std::string s = advance().text;
        return std::make_unique<Expr>(Expr{LiteralExpr{Value{std::move(s)}}});
    }
    case TokenType::KW_TRUE:
        advance();
        return std::make_unique<Expr>(Expr{LiteralExpr{Value{true}}});
    case TokenType::KW_FALSE:
        advance();
        return std::make_unique<Expr>(Expr{LiteralExpr{Value{false}}});
    case TokenType::KW_NULL:
        advance();
        return std::make_unique<Expr>(Expr{LiteralExpr{Value{std::monostate{}}}});
    case TokenType::IDENTIFIER: {
        std::string first = advance().text;
        if (match(TokenType::DOT)) {
            auto second = parse_identifier("column name");
            if (!second) return std::unexpected(second.error());
            return std::make_unique<Expr>(Expr{ColumnRefExpr{std::move(first), std::move(*second)}});
        }
        return std::make_unique<Expr>(Expr{ColumnRefExpr{"", std::move(first)}});
    }
    case TokenType::LPAREN: {
        advance();
        auto inner = parse_expr();
        if (!inner) return inner;
        if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) {
            return std::unexpected(rp.error());
        }
        return inner;
    }
    default:
        return make_error(ErrorCode::SyntaxError,
                          "Expected expression, found '" +
                              (tok.text.empty() ? "EOF" : tok.text) + "' at line " +
                              std::to_string(tok.line) + ", col " + std::to_string(tok.column));
    }
}

} // namespace tinydb::query
