#include "tdb/query/parser.hpp"

#include <charconv>
#include <cstdlib>
#include <string>

namespace tdb::query {

Result<std::vector<Statement>> Parser::parse_sql(std::string_view sql)
{
    Lexer lexer(sql);
    auto tokens = lexer.tokenize();
    if (!tokens) {
        return std::unexpected(tokens.error());
    }
    Parser parser(std::move(*tokens), sql);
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

Result<std::pair<Statement, uint32_t>> Parser::parse_prepared(std::string_view sql)
{
    Lexer lexer(sql);
    auto tokens = lexer.tokenize();
    if (!tokens) {
        return std::unexpected(tokens.error());
    }
    Parser parser(std::move(*tokens), sql);
    auto stmts = parser.parse_all();
    if (!stmts) {
        return std::unexpected(stmts.error());
    }
    if (stmts->empty()) {
        return make_error(ErrorCode::SyntaxError, "Empty SQL statement");
    }
    if (stmts->size() > 1) {
        return make_error(ErrorCode::SyntaxError,
                          "Prepared statement must contain exactly one SQL statement");
    }
    return std::make_pair(std::move(stmts->front()), parser.param_count());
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
    if (check(TokenType::KW_REPLACE) || check(TokenType::KW_PARTITION)) {
        return advance().text;
    }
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
        return parse_drop();
    case TokenType::KW_ALTER:
        return parse_alter();
    case TokenType::KW_INSERT:
        return parse_insert();
    case TokenType::KW_SELECT:
        return parse_select();
    case TokenType::KW_WITH:
        return parse_with();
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
        if (check(TokenType::IDENTIFIER) && pos_ < tokens_.size() &&
            to_lower_ascii(tokens_[pos_].text) == "full") {
            advance();
            stmt.full = true;
        }
        if (check(TokenType::IDENTIFIER)) {
            auto tbl = parse_identifier("table name");
            if (!tbl) {
                return std::unexpected(tbl.error());
            }
            stmt.table_name = std::move(*tbl);
        }
        return Statement{std::move(stmt)};
    }
    case TokenType::KW_ANALYZE: {
        advance();
        AnalyzeStmt stmt{};
        if (check(TokenType::IDENTIFIER)) {
            auto tbl = parse_identifier("table name");
            if (!tbl) {
                return std::unexpected(tbl.error());
            }
            stmt.table_name = std::move(*tbl);
        }
        return Statement{std::move(stmt)};
    }
    case TokenType::KW_BACKUP: {
        advance();
        if (auto to = expect(TokenType::KW_TO, "TO"); !to) {
            return std::unexpected(to.error());
        }
        if (!check(TokenType::STRING_LITERAL)) {
            return make_error(ErrorCode::SyntaxError,
                              "Expected destination file path string after BACKUP TO");
        }
        BackupStmt stmt{};
        stmt.dest_path = advance().text;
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
    if (match(TokenType::KW_OR)) {
        if (auto r = expect(TokenType::KW_REPLACE, "REPLACE"); !r) {
            return std::unexpected(r.error());
        }
        if (auto v = expect(TokenType::KW_VIEW, "VIEW"); !v) {
            return std::unexpected(v.error());
        }
        return parse_create_view(true);
    }
    if (match(TokenType::KW_VIEW)) {
        return parse_create_view(false);
    }
    if (match(TokenType::KW_TRIGGER)) {
        return parse_create_trigger();
    }
    if (match(TokenType::KW_FULLTEXT)) {
        if (auto r = expect(TokenType::KW_INDEX, "INDEX"); !r) {
            return std::unexpected(r.error());
        }
        return parse_create_index(false, true);
    }
    if (match(TokenType::KW_UNIQUE)) {
        if (auto r = expect(TokenType::KW_INDEX, "INDEX"); !r) {
            return std::unexpected(r.error());
        }
        return parse_create_index(true, false);
    }
    if (match(TokenType::KW_TABLE)) {
        return parse_create_table();
    }
    if (match(TokenType::KW_INDEX)) {
        return parse_create_index(false, false);
    }
    return make_error(ErrorCode::SyntaxError,
                      "Expected TABLE, INDEX, VIEW, or TRIGGER after CREATE at line " +
                          std::to_string(peek().line));
}

Result<Statement> Parser::parse_create_trigger()
{
    CreateTriggerStmt stmt{};
    auto name = parse_identifier("trigger name");
    if (!name) return std::unexpected(name.error());
    stmt.trigger_name = std::move(*name);

    if (match(TokenType::KW_BEFORE)) {
        stmt.timing = TriggerTiming::BEFORE;
    } else if (match(TokenType::KW_AFTER)) {
        stmt.timing = TriggerTiming::AFTER;
    } else {
        return make_error(ErrorCode::SyntaxError, "Expected BEFORE or AFTER in CREATE TRIGGER");
    }

    if (match(TokenType::KW_INSERT)) {
        stmt.event = TriggerEvent::INSERT;
    } else if (match(TokenType::KW_UPDATE)) {
        stmt.event = TriggerEvent::UPDATE;
    } else if (match(TokenType::KW_DELETE)) {
        stmt.event = TriggerEvent::DELETE;
    } else {
        return make_error(ErrorCode::SyntaxError,
                          "Expected INSERT, UPDATE, or DELETE in CREATE TRIGGER");
    }

    if (auto on = expect(TokenType::KW_ON, "ON"); !on) return std::unexpected(on.error());
    auto tname = parse_identifier("table name");
    if (!tname) return std::unexpected(tname.error());
    stmt.table_name = std::move(*tname);

    if (auto f = expect(TokenType::KW_FOR, "FOR"); !f) return std::unexpected(f.error());
    if (auto e = expect(TokenType::KW_EACH, "EACH"); !e) return std::unexpected(e.error());
    if (auto rw = expect(TokenType::KW_ROW, "ROW"); !rw) return std::unexpected(rw.error());
    if (auto bg = expect(TokenType::KW_BEGIN, "BEGIN"); !bg) return std::unexpected(bg.error());

    const std::size_t body_start = peek().start_offset;
    std::size_t body_end = body_start;
    int depth = 1;
    while (!check(TokenType::END_OF_FILE) && depth > 0) {
        if (check(TokenType::KW_CASE) || check(TokenType::KW_BEGIN)) {
            ++depth;
            body_end = advance().end_offset;
        } else if (check(TokenType::KW_END)) {
            --depth;
            if (depth == 0) {
                advance(); // consume closing END
                break;
            }
            body_end = advance().end_offset;
        } else {
            body_end = advance().end_offset;
        }
    }
    if (depth != 0) {
        return make_error(ErrorCode::SyntaxError, "Unterminated BEGIN...END in CREATE TRIGGER");
    }
    if (!raw_sql_.empty() && body_start <= body_end && body_end <= raw_sql_.size()) {
        stmt.body_sql = std::string(raw_sql_.substr(body_start, body_end - body_start));
    }
    return Statement{std::move(stmt)};
}

Result<Statement> Parser::parse_create_view(bool or_replace)
{
    CreateViewStmt stmt{};
    stmt.or_replace = or_replace;
    if (match(TokenType::KW_IF)) {
        if (auto n = expect(TokenType::KW_NOT, "NOT"); !n) return std::unexpected(n.error());
        if (auto e = expect(TokenType::KW_EXISTS, "EXISTS"); !e) return std::unexpected(e.error());
        stmt.if_not_exists = true;
    }
    auto vname = parse_identifier("view name");
    if (!vname) return std::unexpected(vname.error());
    stmt.view_name = std::move(*vname);

    if (auto as_tok = expect(TokenType::KW_AS, "AS"); !as_tok) {
        return std::unexpected(as_tok.error());
    }

    const std::size_t sql_start = peek().start_offset;
    if (check(TokenType::KW_WITH)) {
        auto ws = parse_with();
        if (!ws) return std::unexpected(ws.error());
    } else {
        auto sel = parse_select_stmt();
        if (!sel) return std::unexpected(sel.error());
    }
    const std::size_t sql_end = (pos_ > 0) ? tokens_[pos_ - 1].end_offset : sql_start;
    if (!raw_sql_.empty() && sql_start <= sql_end && sql_end <= raw_sql_.size()) {
        stmt.select_sql = std::string(raw_sql_.substr(sql_start, sql_end - sql_start));
    }
    return Statement{std::move(stmt)};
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
    case TokenType::KW_BLOB:
        advance();
        return DataType::BLOB;
    case TokenType::KW_TIMESTAMP:
        advance();
        return DataType::TIMESTAMP;
    case TokenType::KW_DATE:
        advance();
        return DataType::DATE;
    case TokenType::KW_JSON:
        advance();
        return DataType::JSON;
    case TokenType::KW_NUMERIC:
        advance();
        if (match(TokenType::LPAREN)) {
            if (auto p = expect(TokenType::INT_LITERAL, "NUMERIC precision"); !p) {
                return std::unexpected(p.error());
            }
            if (match(TokenType::COMMA)) {
                if (auto s = expect(TokenType::INT_LITERAL, "NUMERIC scale"); !s) {
                    return std::unexpected(s.error());
                }
            }
            if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) {
                return std::unexpected(rp.error());
            }
        }
        return DataType::NUMERIC;
    case TokenType::KW_UUID:
        advance();
        return DataType::UUID;
    default:
        return make_error(
            ErrorCode::SyntaxError,
            "Expected data type (INT/DOUBLE/VARCHAR/BOOL/BLOB/TIMESTAMP/DATE/JSON/NUMERIC/UUID), found '" +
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

    auto parse_check_raw = [&]() -> Result<std::string> {
        if (auto lp = expect(TokenType::LPAREN, "'('"); !lp) return std::unexpected(lp.error());
        std::string raw;
        int depth = 1;
        while (!check(TokenType::END_OF_FILE) && depth > 0) {
            const Token& t = advance();
            if (t.type == TokenType::LPAREN) {
                ++depth;
            } else if (t.type == TokenType::RPAREN) {
                --depth;
                if (depth == 0) break;
            }
            if (!raw.empty()) raw.push_back(' ');
            if (t.type == TokenType::STRING_LITERAL) {
                raw.push_back('\'');
                for (char c : t.text) {
                    if (c == '\'') raw += "''";
                    else raw.push_back(c);
                }
                raw.push_back('\'');
            } else if (t.type == TokenType::BLOB_LITERAL) {
                raw += "X'" + t.text + "'";
            } else {
                raw += t.text;
            }
        }
        if (depth != 0) {
            return make_error(ErrorCode::SyntaxError, "Unterminated CHECK constraint");
        }
        return raw;
    };

    auto parse_default_value = [&]() -> Result<Value> {
        auto expr = parse_unary();
        if (!expr) return std::unexpected(expr.error());
        if (const auto* lit = std::get_if<LiteralExpr>(&(*expr)->node)) {
            return lit->value;
        }
        if (const auto* un = std::get_if<UnaryExpr>(&(*expr)->node)) {
            if (const auto* lit = std::get_if<LiteralExpr>(&un->operand->node)) {
                if (un->op == UnaryOp::NEGATE) {
                    if (const auto* iv = std::get_if<int64_t>(&lit->value)) return Value{-*iv};
                    if (const auto* dv = std::get_if<double>(&lit->value)) return Value{-*dv};
                } else if (un->op == UnaryOp::PLUS) {
                    return lit->value;
                }
            }
        }
        return make_error(ErrorCode::SyntaxError, "DEFAULT value must be a constant literal");
    };

    bool first = true;
    while (!check(TokenType::RPAREN) && !check(TokenType::END_OF_FILE)) {
        if (!first) {
            if (auto c = expect(TokenType::COMMA, "','"); !c) return std::unexpected(c.error());
        }
        first = false;

        // Optional table-level CONSTRAINT <name>
        if (match(TokenType::KW_CONSTRAINT)) {
            auto con_name = parse_identifier("constraint name");
            if (!con_name) return std::unexpected(con_name.error());
        }

        // Table-level PRIMARY KEY (col1, col2, ...)
        if (match(TokenType::KW_PRIMARY)) {
            if (auto k = expect(TokenType::KW_KEY, "KEY"); !k) return std::unexpected(k.error());
            if (auto lp = expect(TokenType::LPAREN, "'('"); !lp) return std::unexpected(lp.error());
            do {
                auto cn = parse_identifier("PRIMARY KEY column");
                if (!cn) return std::unexpected(cn.error());
                stmt.primary_key_columns.push_back(std::move(*cn));
            } while (match(TokenType::COMMA));
            if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) return std::unexpected(rp.error());
            continue;
        }

        // Table-level CHECK (...)
        if (match(TokenType::KW_CHECK)) {
            auto chk = parse_check_raw();
            if (!chk) return std::unexpected(chk.error());
            stmt.check_constraints.push_back(std::move(*chk));
            continue;
        }

        // Table-level FOREIGN KEY (c1, ...) REFERENCES ref_table (r1, ...) [ON DELETE CASCADE|RESTRICT]
        if (match(TokenType::KW_FOREIGN)) {
            if (auto k = expect(TokenType::KW_KEY, "KEY"); !k) return std::unexpected(k.error());
            if (auto lp = expect(TokenType::LPAREN, "'('"); !lp) return std::unexpected(lp.error());
            ForeignKeyDef fk{};
            do {
                auto cn = parse_identifier("FOREIGN KEY column");
                if (!cn) return std::unexpected(cn.error());
                fk.columns.push_back(std::move(*cn));
            } while (match(TokenType::COMMA));
            if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) return std::unexpected(rp.error());
            if (auto ref = expect(TokenType::KW_REFERENCES, "REFERENCES"); !ref) {
                return std::unexpected(ref.error());
            }
            auto rt = parse_identifier("referenced table");
            if (!rt) return std::unexpected(rt.error());
            fk.ref_table = std::move(*rt);
            if (match(TokenType::LPAREN)) {
                do {
                    auto rc = parse_identifier("referenced column");
                    if (!rc) return std::unexpected(rc.error());
                    fk.ref_columns.push_back(std::move(*rc));
                } while (match(TokenType::COMMA));
                if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) {
                    return std::unexpected(rp.error());
                }
            }
            if (match(TokenType::KW_ON)) {
                if (auto del = expect(TokenType::KW_DELETE, "DELETE"); !del) {
                    return std::unexpected(del.error());
                }
                if (match(TokenType::KW_CASCADE)) {
                    fk.on_delete_cascade = true;
                } else if (match(TokenType::KW_RESTRICT)) {
                    fk.on_delete_cascade = false;
                } else {
                    return make_error(ErrorCode::SyntaxError,
                                      "Expected CASCADE or RESTRICT after ON DELETE");
                }
            }
            stmt.foreign_keys.push_back(std::move(fk));
            continue;
        }

        auto cname = parse_identifier("column name");
        if (!cname) return std::unexpected(cname.error());
        bool is_serial = false;
        DataType col_type = DataType::INT64;
        if (match(TokenType::KW_SERIAL)) {
            is_serial = true;
            col_type = DataType::INT64;
        } else {
            auto ctype = parse_data_type();
            if (!ctype) return std::unexpected(ctype.error());
            col_type = *ctype;
        }

        ColumnDef col{};
        col.name = std::move(*cname);
        col.type = col_type;
        col.nullable = !is_serial;
        col.primary_key = false;
        col.auto_increment = is_serial;

        while (true) {
            if (match(TokenType::KW_PRIMARY)) {
                if (auto k = expect(TokenType::KW_KEY, "KEY"); !k) {
                    return std::unexpected(k.error());
                }
                col.primary_key = true;
                col.nullable = false;
            } else if (match(TokenType::KW_AUTO_INCREMENT)) {
                if (col.type != DataType::INT64) {
                    return make_error(ErrorCode::SyntaxError,
                                      "AUTO_INCREMENT requires an INT/BIGINT column");
                }
                col.auto_increment = true;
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
            } else if (match(TokenType::KW_DEFAULT)) {
                auto dv = parse_default_value();
                if (!dv) return std::unexpected(dv.error());
                col.default_value = std::move(*dv);
            } else if (match(TokenType::KW_CHECK)) {
                auto chk = parse_check_raw();
                if (!chk) return std::unexpected(chk.error());
                stmt.check_constraints.push_back(std::move(*chk));
            } else if (match(TokenType::KW_REFERENCES)) {
                ForeignKeyDef fk{};
                fk.columns.push_back(col.name);
                auto rt = parse_identifier("referenced table");
                if (!rt) return std::unexpected(rt.error());
                fk.ref_table = std::move(*rt);
                if (match(TokenType::LPAREN)) {
                    auto rc = parse_identifier("referenced column");
                    if (!rc) return std::unexpected(rc.error());
                    fk.ref_columns.push_back(std::move(*rc));
                    if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) {
                        return std::unexpected(rp.error());
                    }
                }
                if (match(TokenType::KW_ON)) {
                    if (auto del = expect(TokenType::KW_DELETE, "DELETE"); !del) {
                        return std::unexpected(del.error());
                    }
                    if (match(TokenType::KW_CASCADE)) {
                        fk.on_delete_cascade = true;
                    } else if (match(TokenType::KW_RESTRICT)) {
                        fk.on_delete_cascade = false;
                    } else {
                        return make_error(ErrorCode::SyntaxError,
                                          "Expected CASCADE or RESTRICT after ON DELETE");
                    }
                }
                stmt.foreign_keys.push_back(std::move(fk));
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

Result<Statement> Parser::parse_create_index(bool unique, bool is_fulltext)
{
    CreateIndexStmt stmt{};
    stmt.unique = unique;
    stmt.is_fulltext = is_fulltext;

    auto iname = parse_identifier("index name");
    if (!iname) return std::unexpected(iname.error());
    stmt.index_name = std::move(*iname);

    if (auto on = expect(TokenType::KW_ON, "ON"); !on) return std::unexpected(on.error());

    auto tname = parse_identifier("table name");
    if (!tname) return std::unexpected(tname.error());
    stmt.table_name = std::move(*tname);

    if (auto lp = expect(TokenType::LPAREN, "'('"); !lp) return std::unexpected(lp.error());
    do {
        auto cname = parse_identifier("column name");
        if (!cname) return std::unexpected(cname.error());
        stmt.column_names.push_back(std::move(*cname));
    } while (match(TokenType::COMMA));
    if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) return std::unexpected(rp.error());
    stmt.column_name = stmt.column_names.front();

    return Statement{std::move(stmt)};
}

Result<Statement> Parser::parse_drop()
{
    advance(); // DROP
    if (match(TokenType::KW_TRIGGER)) {
        DropTriggerStmt stmt{};
        if (match(TokenType::KW_IF)) {
            if (auto e = expect(TokenType::KW_EXISTS, "EXISTS"); !e) {
                return std::unexpected(e.error());
            }
            stmt.if_exists = true;
        }
        auto tname = parse_identifier("trigger name");
        if (!tname) return std::unexpected(tname.error());
        stmt.trigger_name = std::move(*tname);
        return Statement{std::move(stmt)};
    }
    if (match(TokenType::KW_VIEW)) {
        DropViewStmt stmt{};
        if (match(TokenType::KW_IF)) {
            if (auto e = expect(TokenType::KW_EXISTS, "EXISTS"); !e) {
                return std::unexpected(e.error());
            }
            stmt.if_exists = true;
        }
        auto vname = parse_identifier("view name");
        if (!vname) return std::unexpected(vname.error());
        stmt.view_name = std::move(*vname);
        return Statement{std::move(stmt)};
    }
    if (match(TokenType::KW_INDEX)) {
        DropIndexStmt stmt{};
        if (match(TokenType::KW_IF)) {
            if (auto e = expect(TokenType::KW_EXISTS, "EXISTS"); !e) {
                return std::unexpected(e.error());
            }
            stmt.if_exists = true;
        }
        auto iname = parse_identifier("index name");
        if (!iname) return std::unexpected(iname.error());
        stmt.index_name = std::move(*iname);
        return Statement{std::move(stmt)};
    }
    if (auto t = expect(TokenType::KW_TABLE, "TABLE, INDEX, or VIEW"); !t) {
        return std::unexpected(t.error());
    }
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

Result<Statement> Parser::parse_alter()
{
    advance(); // ALTER
    if (auto t = expect(TokenType::KW_TABLE, "TABLE"); !t) return std::unexpected(t.error());
    AlterTableStmt stmt{};
    auto tname = parse_identifier("table name");
    if (!tname) return std::unexpected(tname.error());
    stmt.table_name = std::move(*tname);

    if (match(TokenType::KW_ADD)) {
        match(TokenType::KW_COLUMN);
        stmt.action = AlterTableStmt::Action::ADD_COLUMN;
        auto cname = parse_identifier("column name");
        if (!cname) return std::unexpected(cname.error());
        auto ctype = parse_data_type();
        if (!ctype) return std::unexpected(ctype.error());
        stmt.new_column.name = std::move(*cname);
        stmt.new_column.type = *ctype;
        stmt.new_column.nullable = true;
        while (true) {
            if (match(TokenType::KW_NOT)) {
                if (auto n = expect(TokenType::KW_NULL, "NULL"); !n) {
                    return std::unexpected(n.error());
                }
                stmt.new_column.nullable = false;
            } else if (match(TokenType::KW_NULL)) {
                stmt.new_column.nullable = true;
            } else if (match(TokenType::KW_DEFAULT)) {
                auto expr = parse_unary();
                if (!expr) return std::unexpected(expr.error());
                if (const auto* lit = std::get_if<LiteralExpr>(&(*expr)->node)) {
                    stmt.new_column.default_value = lit->value;
                } else if (const auto* un = std::get_if<UnaryExpr>(&(*expr)->node)) {
                    if (const auto* lit2 = std::get_if<LiteralExpr>(&un->operand->node);
                        lit2 != nullptr && un->op == UnaryOp::NEGATE) {
                        if (const auto* iv = std::get_if<int64_t>(&lit2->value)) {
                            stmt.new_column.default_value = Value{-*iv};
                        } else if (const auto* dv = std::get_if<double>(&lit2->value)) {
                            stmt.new_column.default_value = Value{-*dv};
                        }
                    }
                }
                if (!stmt.new_column.default_value.has_value()) {
                    return make_error(ErrorCode::SyntaxError,
                                      "DEFAULT value must be a constant literal");
                }
            } else {
                break;
            }
        }
        return Statement{std::move(stmt)};
    }

    if (match(TokenType::KW_DROP)) {
        match(TokenType::KW_COLUMN);
        stmt.action = AlterTableStmt::Action::DROP_COLUMN;
        auto cname = parse_identifier("column name");
        if (!cname) return std::unexpected(cname.error());
        stmt.column_name = std::move(*cname);
        return Statement{std::move(stmt)};
    }

    if (match(TokenType::KW_RENAME)) {
        if (match(TokenType::KW_TO)) {
            stmt.action = AlterTableStmt::Action::RENAME_TABLE;
            auto nt = parse_identifier("new table name");
            if (!nt) return std::unexpected(nt.error());
            stmt.new_name = std::move(*nt);
            return Statement{std::move(stmt)};
        }
        match(TokenType::KW_COLUMN);
        stmt.action = AlterTableStmt::Action::RENAME_COLUMN;
        auto old_col = parse_identifier("old column name");
        if (!old_col) return std::unexpected(old_col.error());
        if (auto to = expect(TokenType::KW_TO, "TO"); !to) return std::unexpected(to.error());
        auto new_col = parse_identifier("new column name");
        if (!new_col) return std::unexpected(new_col.error());
        stmt.column_name = std::move(*old_col);
        stmt.new_name = std::move(*new_col);
        return Statement{std::move(stmt)};
    }

    return make_error(ErrorCode::SyntaxError,
                      "Expected ADD, DROP, or RENAME after ALTER TABLE");
}

Result<std::vector<SelectItem>> Parser::parse_returning_clause()
{
    std::vector<SelectItem> items;
    do {
        if (match(TokenType::STAR)) {
            items.push_back(SelectItem{true, nullptr, std::nullopt, ""});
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
            items.push_back(SelectItem{false, std::move(*expr), std::move(alias), ""});
        }
    } while (match(TokenType::COMMA));
    return items;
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

    // Optional ON CONFLICT [(col1, ...)] DO NOTHING | DO UPDATE SET ...
    if (match(TokenType::KW_ON)) {
        if (auto cf = expect(TokenType::KW_CONFLICT, "CONFLICT"); !cf) {
            return std::unexpected(cf.error());
        }
        if (match(TokenType::LPAREN)) {
            do {
                auto cn = parse_identifier("conflict column");
                if (!cn) return std::unexpected(cn.error());
                stmt.on_conflict.conflict_columns.push_back(std::move(*cn));
            } while (match(TokenType::COMMA));
            if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) return std::unexpected(rp.error());
        }
        if (auto d = expect(TokenType::KW_DO, "DO"); !d) return std::unexpected(d.error());
        if (match(TokenType::KW_NOTHING)) {
            stmt.on_conflict.action = OnConflictClause::Action::DO_NOTHING;
        } else if (match(TokenType::KW_UPDATE)) {
            if (auto s = expect(TokenType::KW_SET, "SET"); !s) return std::unexpected(s.error());
            stmt.on_conflict.action = OnConflictClause::Action::DO_UPDATE;
            do {
                auto cname = parse_identifier("column name");
                if (!cname) return std::unexpected(cname.error());
                if (auto eq = expect(TokenType::EQ, "'='"); !eq) return std::unexpected(eq.error());
                auto val = parse_expr();
                if (!val) return std::unexpected(val.error());
                stmt.on_conflict.update_assignments.push_back(
                    Assignment{std::move(*cname), std::move(*val)});
            } while (match(TokenType::COMMA));
        } else {
            return make_error(ErrorCode::SyntaxError, "Expected NOTHING or UPDATE after DO");
        }
    }

    if (match(TokenType::KW_RETURNING)) {
        auto ret = parse_returning_clause();
        if (!ret) return std::unexpected(ret.error());
        stmt.returning = std::move(*ret);
    }

    return Statement{std::move(stmt)};
}

Result<Statement> Parser::parse_with()
{
    advance(); // WITH
    std::vector<CteDef> ctes;
    do {
        auto name = parse_identifier("CTE name");
        if (!name) return std::unexpected(name.error());
        if (auto as_tok = expect(TokenType::KW_AS, "AS"); !as_tok) {
            return std::unexpected(as_tok.error());
        }
        if (auto lp = expect(TokenType::LPAREN, "'('"); !lp) {
            return std::unexpected(lp.error());
        }
        auto sub = parse_select_stmt();
        if (!sub) return std::unexpected(sub.error());
        if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) {
            return std::unexpected(rp.error());
        }
        ctes.push_back(CteDef{std::move(*name), std::make_unique<SelectStmt>(std::move(*sub))});
    } while (match(TokenType::COMMA));

    auto main_select = parse_select_stmt();
    if (!main_select) return std::unexpected(main_select.error());
    main_select->ctes = std::move(ctes);
    return Statement{std::move(*main_select)};
}

Result<TableRef> Parser::parse_table_ref()
{
    TableRef ref{};
    if (match(TokenType::LPAREN)) {
        auto sub = parse_select_stmt();
        if (!sub) return std::unexpected(sub.error());
        if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) {
            return std::unexpected(rp.error());
        }
        ref.subquery = std::make_unique<SelectStmt>(std::move(*sub));
        if (match(TokenType::KW_AS)) {
            auto a = parse_identifier("subquery alias");
            if (!a) return std::unexpected(a.error());
            ref.alias = std::move(*a);
        } else if (check(TokenType::IDENTIFIER)) {
            ref.alias = advance().text;
        }
        return ref;
    }

    auto tname = parse_identifier("table name");
    if (!tname) return std::unexpected(tname.error());
    ref.table_name = std::move(*tname);
    if (match(TokenType::KW_AS)) {
        auto a = parse_identifier("table alias");
        if (!a) return std::unexpected(a.error());
        ref.alias = std::move(*a);
    } else if (check(TokenType::IDENTIFIER)) {
        ref.alias = advance().text;
    }
    return ref;
}

Result<Statement> Parser::parse_select()
{
    auto sel = parse_select_stmt();
    if (!sel) return std::unexpected(sel.error());
    return Statement{std::move(*sel)};
}

Result<SelectStmt> Parser::parse_select_stmt()
{
    auto base = parse_select_core();
    if (!base) return std::unexpected(base.error());
    SelectStmt stmt = std::move(*base);

    while (true) {
        std::optional<SetOpKind> op;
        if (match(TokenType::KW_UNION)) {
            op = match(TokenType::KW_ALL) ? SetOpKind::UNION_ALL : SetOpKind::UNION;
        } else if (match(TokenType::KW_INTERSECT)) {
            op = match(TokenType::KW_ALL) ? SetOpKind::INTERSECT_ALL : SetOpKind::INTERSECT;
        } else if (match(TokenType::KW_EXCEPT)) {
            op = match(TokenType::KW_ALL) ? SetOpKind::EXCEPT_ALL : SetOpKind::EXCEPT;
        } else {
            break;
        }
        auto rhs = parse_select_core();
        if (!rhs) return std::unexpected(rhs.error());
        stmt.set_ops.push_back(SetOpClause{*op, std::make_unique<SelectStmt>(std::move(*rhs))});
    }

    if (match(TokenType::KW_ORDER)) {
        if (auto by = expect(TokenType::KW_BY, "BY"); !by) return std::unexpected(by.error());
        do {
            auto expr = parse_expr();
            if (!expr) return std::unexpected(expr.error());
            bool asc = true;
            if (match(TokenType::KW_ASC)) {
                asc = true;
            } else if (match(TokenType::KW_DESC)) {
                asc = false;
            }
            std::string col_name;
            if (const auto* cr = std::get_if<ColumnRefExpr>(&(*expr)->node)) {
                col_name = cr->table_name.empty() ? cr->column_name
                                                  : (cr->table_name + "." + cr->column_name);
            }
            stmt.order_by.push_back(OrderByItem{std::move(col_name), asc, std::move(*expr)});
        } while (match(TokenType::COMMA));
    }

    // Parse optional LIMIT and OFFSET in either order.
    for (int i = 0; i < 2; ++i) {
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
        } else if (match(TokenType::KW_OFFSET)) {
            auto off = expect(TokenType::INT_LITERAL, "OFFSET integer");
            if (!off) return std::unexpected(off.error());
            uint64_t val = 0;
            const auto [ptr, ec] =
                std::from_chars(off->text.data(), off->text.data() + off->text.size(), val);
            if (ec != std::errc{} || ptr != off->text.data() + off->text.size()) {
                return make_error(ErrorCode::SyntaxError, "Invalid OFFSET value: " + off->text);
            }
            stmt.offset = val;
        } else {
            break;
        }
    }

    return stmt;
}

Result<SelectStmt> Parser::parse_select_core()
{
    if (auto sel_tok = expect(TokenType::KW_SELECT, "SELECT"); !sel_tok) {
        return std::unexpected(sel_tok.error());
    }
    SelectStmt stmt{};
    if (match(TokenType::KW_DISTINCT)) {
        stmt.distinct = true;
    }

    do {
        if (match(TokenType::STAR)) {
            stmt.select_list.push_back(SelectItem{true, nullptr, std::nullopt, ""});
        } else if (check(TokenType::IDENTIFIER) && peek(1).type == TokenType::DOT &&
                   peek(2).type == TokenType::STAR) {
            std::string tbl = advance().text;
            advance(); // '.'
            advance(); // '*'
            stmt.select_list.push_back(SelectItem{true, nullptr, std::nullopt, std::move(tbl)});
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
            stmt.select_list.push_back(SelectItem{false, std::move(*expr), std::move(alias), ""});
        }
    } while (match(TokenType::COMMA));

    if (match(TokenType::KW_FROM)) {
        auto first_ref = parse_table_ref();
        if (!first_ref) return std::unexpected(first_ref.error());
        if (first_ref->subquery == nullptr) {
            stmt.table_name = first_ref->table_name;
        }
        stmt.from_table = std::move(*first_ref);

        // Parse zero or more JOINs (including comma cross-joins)
        while (true) {
            if (match(TokenType::COMMA)) {
                auto right = parse_table_ref();
                if (!right) return std::unexpected(right.error());
                stmt.joins.push_back(JoinClause{JoinType::CROSS, std::move(*right), nullptr});
                continue;
            }
            std::optional<JoinType> jtype;
            if (match(TokenType::KW_CROSS)) {
                if (auto j = expect(TokenType::KW_JOIN, "JOIN"); !j) {
                    return std::unexpected(j.error());
                }
                jtype = JoinType::CROSS;
            } else if (match(TokenType::KW_INNER)) {
                if (auto j = expect(TokenType::KW_JOIN, "JOIN"); !j) {
                    return std::unexpected(j.error());
                }
                jtype = JoinType::INNER;
            } else if (match(TokenType::KW_LEFT)) {
                match(TokenType::KW_OUTER);
                if (auto j = expect(TokenType::KW_JOIN, "JOIN"); !j) {
                    return std::unexpected(j.error());
                }
                jtype = JoinType::LEFT;
            } else if (match(TokenType::KW_RIGHT)) {
                match(TokenType::KW_OUTER);
                if (auto j = expect(TokenType::KW_JOIN, "JOIN"); !j) {
                    return std::unexpected(j.error());
                }
                jtype = JoinType::RIGHT;
            } else if (match(TokenType::KW_JOIN)) {
                jtype = JoinType::INNER;
            } else {
                break;
            }

            auto right = parse_table_ref();
            if (!right) return std::unexpected(right.error());
            ExprPtr on_cond;
            if (*jtype != JoinType::CROSS) {
                if (auto on_tok = expect(TokenType::KW_ON, "ON"); !on_tok) {
                    return std::unexpected(on_tok.error());
                }
                auto cond = parse_expr();
                if (!cond) return std::unexpected(cond.error());
                on_cond = std::move(*cond);
            }
            stmt.joins.push_back(JoinClause{*jtype, std::move(*right), std::move(on_cond)});
        }
    }

    if (match(TokenType::KW_WHERE)) {
        auto where = parse_expr();
        if (!where) return std::unexpected(where.error());
        stmt.where_clause = std::move(*where);
    }

    if (match(TokenType::KW_GROUP)) {
        if (auto by = expect(TokenType::KW_BY, "BY"); !by) return std::unexpected(by.error());
        do {
            auto gexpr = parse_expr();
            if (!gexpr) return std::unexpected(gexpr.error());
            stmt.group_by.push_back(std::move(*gexpr));
        } while (match(TokenType::COMMA));
    }

    if (match(TokenType::KW_HAVING)) {
        auto hav = parse_expr();
        if (!hav) return std::unexpected(hav.error());
        stmt.having_clause = std::move(*hav);
    }

    return stmt;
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

    if (match(TokenType::KW_RETURNING)) {
        auto ret = parse_returning_clause();
        if (!ret) return std::unexpected(ret.error());
        stmt.returning = std::move(*ret);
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

    if (match(TokenType::KW_RETURNING)) {
        auto ret = parse_returning_clause();
        if (!ret) return std::unexpected(ret.error());
        stmt.returning = std::move(*ret);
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

    // Handle [NOT] IN (...), [NOT] BETWEEN low AND high, [NOT] LIKE/ILIKE pattern
    const bool negated_pred =
        check(TokenType::KW_NOT) &&
        (peek(1).type == TokenType::KW_IN || peek(1).type == TokenType::KW_BETWEEN ||
         peek(1).type == TokenType::KW_LIKE || peek(1).type == TokenType::KW_ILIKE);
    if (negated_pred) {
        advance(); // NOT
    }

    if (match(TokenType::KW_IN)) {
        if (auto lp = expect(TokenType::LPAREN, "'('"); !lp) return std::unexpected(lp.error());
        if (check(TokenType::KW_SELECT) || check(TokenType::KW_WITH)) {
            std::unique_ptr<SelectStmt> sub;
            if (check(TokenType::KW_WITH)) {
                auto ws = parse_with();
                if (!ws) return std::unexpected(ws.error());
                sub = std::make_unique<SelectStmt>(std::get<SelectStmt>(std::move(*ws)));
            } else {
                auto ss = parse_select_stmt();
                if (!ss) return std::unexpected(ss.error());
                sub = std::make_unique<SelectStmt>(std::move(*ss));
            }
            if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) return std::unexpected(rp.error());
            return std::make_unique<Expr>(
                Expr{InSubqueryExpr{std::move(*lhs), std::move(sub), negated_pred}});
        }
        std::vector<ExprPtr> list;
        if (!check(TokenType::RPAREN)) {
            do {
                auto item = parse_expr();
                if (!item) return item;
                list.push_back(std::move(*item));
            } while (match(TokenType::COMMA));
        }
        if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) return std::unexpected(rp.error());
        return std::make_unique<Expr>(
            Expr{InListExpr{std::move(*lhs), std::move(list), negated_pred}});
    }

    if (match(TokenType::KW_BETWEEN)) {
        auto low = parse_additive();
        if (!low) return low;
        if (auto a = expect(TokenType::KW_AND, "AND"); !a) return std::unexpected(a.error());
        auto high = parse_additive();
        if (!high) return high;
        return std::make_unique<Expr>(
            Expr{BetweenExpr{std::move(*lhs), std::move(*low), std::move(*high), negated_pred}});
    }

    if (match(TokenType::KW_LIKE)) {
        auto rhs = parse_additive();
        if (!rhs) return rhs;
        return std::make_unique<Expr>(Expr{BinaryExpr{
            negated_pred ? BinaryOp::NOT_LIKE : BinaryOp::LIKE, std::move(*lhs), std::move(*rhs)}});
    }

    if (match(TokenType::KW_ILIKE)) {
        auto rhs = parse_additive();
        if (!rhs) return rhs;
        return std::make_unique<Expr>(
            Expr{BinaryExpr{negated_pred ? BinaryOp::NOT_ILIKE : BinaryOp::ILIKE, std::move(*lhs),
                            std::move(*rhs)}});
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
    while (check(TokenType::PLUS) || check(TokenType::MINUS) || check(TokenType::CONCAT)) {
        if (++chain_len > MAX_EXPR_DEPTH) {
            return make_error(ErrorCode::SyntaxError,
                              "Expression chain exceeds maximum depth");
        }
        BinaryOp op = BinaryOp::ADD;
        if (match(TokenType::PLUS)) {
            op = BinaryOp::ADD;
        } else if (match(TokenType::MINUS)) {
            op = BinaryOp::SUB;
        } else {
            advance();
            op = BinaryOp::CONCAT;
        }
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
    case TokenType::BLOB_LITERAL: {
        std::string hex = advance().text;
        auto blob = parse_hex_blob(hex);
        if (!blob.has_value()) {
            return make_error(ErrorCode::SyntaxError,
                              "Invalid hex blob literal X'" + hex + "'");
        }
        return std::make_unique<Expr>(Expr{LiteralExpr{Value{std::move(*blob)}}});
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
    case TokenType::PARAM_QMARK: {
        advance();
        const uint32_t idx = next_qmark_param_++;
        if (idx + 1 > max_param_index_) {
            max_param_index_ = idx + 1;
        }
        return std::make_unique<Expr>(Expr{ParamExpr{idx}});
    }
    case TokenType::PARAM_DOLLAR: {
        std::string num = advance().text;
        uint32_t one_based = 0;
        const auto [ptr, ec] =
            std::from_chars(num.data(), num.data() + num.size(), one_based);
        if (ec != std::errc{} || ptr != num.data() + num.size() || one_based == 0) {
            return make_error(ErrorCode::SyntaxError,
                              "Invalid parameter index '$" + num + "' (must be >= 1)");
        }
        if (one_based > max_param_index_) {
            max_param_index_ = one_based;
        }
        return std::make_unique<Expr>(Expr{ParamExpr{one_based - 1}});
    }
    case TokenType::KW_CAST: {
        advance(); // CAST
        if (auto lp = expect(TokenType::LPAREN, "'('"); !lp) return std::unexpected(lp.error());
        auto inner = parse_expr();
        if (!inner) return inner;
        if (auto as_tok = expect(TokenType::KW_AS, "AS"); !as_tok) {
            return std::unexpected(as_tok.error());
        }
        int32_t target_scale = -1;
        DataType target = DataType::VARCHAR;
        if (match(TokenType::KW_NUMERIC)) {
            target = DataType::NUMERIC;
            if (match(TokenType::LPAREN)) {
                auto p = expect(TokenType::INT_LITERAL, "NUMERIC precision");
                if (!p) return std::unexpected(p.error());
                if (match(TokenType::COMMA)) {
                    auto s = expect(TokenType::INT_LITERAL, "NUMERIC scale");
                    if (!s) return std::unexpected(s.error());
                    int32_t sc = 0;
                    const auto [ptr, ec] =
                        std::from_chars(s->text.data(), s->text.data() + s->text.size(), sc);
                    if (ec != std::errc{} || ptr != s->text.data() + s->text.size() || sc < 0 ||
                        sc > 38) {
                        return make_error(ErrorCode::SyntaxError,
                                          "Invalid NUMERIC scale: " + s->text);
                    }
                    target_scale = sc;
                }
                if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) {
                    return std::unexpected(rp.error());
                }
            }
        } else {
            auto t = parse_data_type();
            if (!t) return std::unexpected(t.error());
            target = *t;
        }
        if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) return std::unexpected(rp.error());
        return std::make_unique<Expr>(Expr{CastExpr{std::move(*inner), target, target_scale}});
    }
    case TokenType::KW_CASE: {
        advance(); // CASE
        CaseExpr ce{};
        if (!check(TokenType::KW_WHEN)) {
            auto op = parse_expr();
            if (!op) return op;
            ce.operand = std::move(*op);
        }
        while (match(TokenType::KW_WHEN)) {
            auto w = parse_expr();
            if (!w) return w;
            if (auto t = expect(TokenType::KW_THEN, "THEN"); !t) {
                return std::unexpected(t.error());
            }
            auto th = parse_expr();
            if (!th) return th;
            ce.branches.push_back(CaseWhenBranch{std::move(*w), std::move(*th)});
        }
        if (ce.branches.empty()) {
            return make_error(ErrorCode::SyntaxError,
                              "CASE expression requires at least one WHEN branch");
        }
        if (match(TokenType::KW_ELSE)) {
            auto el = parse_expr();
            if (!el) return el;
            ce.else_expr = std::move(*el);
        }
        if (auto end_tok = expect(TokenType::KW_END, "END"); !end_tok) {
            return std::unexpected(end_tok.error());
        }
        return std::make_unique<Expr>(Expr{std::move(ce)});
    }
    case TokenType::KW_EXISTS: {
        advance(); // EXISTS
        if (auto lp = expect(TokenType::LPAREN, "'('"); !lp) return std::unexpected(lp.error());
        std::unique_ptr<SelectStmt> sub;
        if (check(TokenType::KW_WITH)) {
            auto ws = parse_with();
            if (!ws) return std::unexpected(ws.error());
            sub = std::make_unique<SelectStmt>(std::get<SelectStmt>(std::move(*ws)));
        } else {
            auto ss = parse_select_stmt();
            if (!ss) return std::unexpected(ss.error());
            sub = std::make_unique<SelectStmt>(std::move(*ss));
        }
        if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) return std::unexpected(rp.error());
        return std::make_unique<Expr>(Expr{ExistsExpr{std::move(sub), false}});
    }
    case TokenType::KW_LEFT:
    case TokenType::KW_RIGHT:
    case TokenType::KW_REPLACE:
    case TokenType::IDENTIFIER: {
        std::string first = advance().text;
        if (match(TokenType::LPAREN)) {
            FunctionCallExpr fn{};
            fn.name = to_lower_ascii(first);
            if (!check(TokenType::RPAREN)) {
                if (match(TokenType::STAR)) {
                    fn.is_star = true;
                } else {
                    if (match(TokenType::KW_DISTINCT)) {
                        fn.distinct = true;
                    }
                    do {
                        auto arg = parse_expr();
                        if (!arg) return arg;
                        fn.args.push_back(std::move(*arg));
                    } while (match(TokenType::COMMA));
                }
            }
            if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) {
                return std::unexpected(rp.error());
            }
            if (match(TokenType::KW_OVER)) {
                if (auto lp = expect(TokenType::LPAREN, "'('"); !lp) {
                    return std::unexpected(lp.error());
                }
                WindowSpec ws{};
                if (match(TokenType::KW_PARTITION)) {
                    if (auto by = expect(TokenType::KW_BY, "BY"); !by) {
                        return std::unexpected(by.error());
                    }
                    do {
                        auto pexpr = parse_expr();
                        if (!pexpr) return pexpr;
                        ws.partition_by.push_back(std::move(*pexpr));
                    } while (match(TokenType::COMMA));
                }
                if (match(TokenType::KW_ORDER)) {
                    if (auto by = expect(TokenType::KW_BY, "BY"); !by) {
                        return std::unexpected(by.error());
                    }
                    do {
                        auto oexpr = parse_expr();
                        if (!oexpr) return oexpr;
                        bool asc = true;
                        if (match(TokenType::KW_ASC)) {
                            asc = true;
                        } else if (match(TokenType::KW_DESC)) {
                            asc = false;
                        }
                        std::string col_name;
                        if (const auto* cr = std::get_if<ColumnRefExpr>(&(*oexpr)->node)) {
                            col_name = cr->table_name.empty()
                                           ? cr->column_name
                                           : (cr->table_name + "." + cr->column_name);
                        }
                        ws.order_by.push_back(
                            OrderByItem{std::move(col_name), asc, std::move(*oexpr)});
                    } while (match(TokenType::COMMA));
                }
                if (auto rp2 = expect(TokenType::RPAREN, "')'"); !rp2) {
                    return std::unexpected(rp2.error());
                }
                fn.window_spec = std::move(ws);
            }
            return std::make_unique<Expr>(Expr{std::move(fn)});
        }
        if (match(TokenType::DOT)) {
            auto second = parse_identifier("column name");
            if (!second) return std::unexpected(second.error());
            return std::make_unique<Expr>(
                Expr{ColumnRefExpr{std::move(first), std::move(*second)}});
        }
        return std::make_unique<Expr>(Expr{ColumnRefExpr{"", std::move(first)}});
    }
    case TokenType::LPAREN: {
        advance();
        if (check(TokenType::KW_SELECT) || check(TokenType::KW_WITH)) {
            std::unique_ptr<SelectStmt> sub;
            if (check(TokenType::KW_WITH)) {
                auto ws = parse_with();
                if (!ws) return std::unexpected(ws.error());
                sub = std::make_unique<SelectStmt>(std::get<SelectStmt>(std::move(*ws)));
            } else {
                auto ss = parse_select_stmt();
                if (!ss) return std::unexpected(ss.error());
                sub = std::make_unique<SelectStmt>(std::move(*ss));
            }
            if (auto rp = expect(TokenType::RPAREN, "')'"); !rp) {
                return std::unexpected(rp.error());
            }
            return std::make_unique<Expr>(Expr{SubqueryExpr{std::move(sub)}});
        }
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

} // namespace tdb::query
