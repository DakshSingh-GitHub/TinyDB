#include "tdb/query/lexer.hpp"

#include <cctype>
#include <unordered_map>

namespace tdb::query {

namespace {

TokenType lookup_keyword(const std::string& upper)
{
    static const std::unordered_map<std::string, TokenType> kKeywords = {
        {"SELECT", TokenType::KW_SELECT},
        {"FROM", TokenType::KW_FROM},
        {"WHERE", TokenType::KW_WHERE},
        {"INSERT", TokenType::KW_INSERT},
        {"INTO", TokenType::KW_INTO},
        {"VALUES", TokenType::KW_VALUES},
        {"UPDATE", TokenType::KW_UPDATE},
        {"SET", TokenType::KW_SET},
        {"DELETE", TokenType::KW_DELETE},
        {"CREATE", TokenType::KW_CREATE},
        {"DROP", TokenType::KW_DROP},
        {"TABLE", TokenType::KW_TABLE},
        {"INDEX", TokenType::KW_INDEX},
        {"UNIQUE", TokenType::KW_UNIQUE},
        {"ON", TokenType::KW_ON},
        {"PRIMARY", TokenType::KW_PRIMARY},
        {"KEY", TokenType::KW_KEY},
        {"NOT", TokenType::KW_NOT},
        {"NULL", TokenType::KW_NULL},
        {"AND", TokenType::KW_AND},
        {"OR", TokenType::KW_OR},
        {"IS", TokenType::KW_IS},
        {"AS", TokenType::KW_AS},
        {"ORDER", TokenType::KW_ORDER},
        {"BY", TokenType::KW_BY},
        {"ASC", TokenType::KW_ASC},
        {"DESC", TokenType::KW_DESC},
        {"LIMIT", TokenType::KW_LIMIT},
        {"OFFSET", TokenType::KW_OFFSET},
        {"DISTINCT", TokenType::KW_DISTINCT},
        {"GROUP", TokenType::KW_GROUP},
        {"HAVING", TokenType::KW_HAVING},
        {"JOIN", TokenType::KW_JOIN},
        {"INNER", TokenType::KW_INNER},
        {"LEFT", TokenType::KW_LEFT},
        {"RIGHT", TokenType::KW_RIGHT},
        {"OUTER", TokenType::KW_OUTER},
        {"CROSS", TokenType::KW_CROSS},
        {"LIKE", TokenType::KW_LIKE},
        {"ILIKE", TokenType::KW_ILIKE},
        {"IN", TokenType::KW_IN},
        {"BETWEEN", TokenType::KW_BETWEEN},
        {"CASE", TokenType::KW_CASE},
        {"WHEN", TokenType::KW_WHEN},
        {"THEN", TokenType::KW_THEN},
        {"ELSE", TokenType::KW_ELSE},
        {"END", TokenType::KW_END},
        {"CAST", TokenType::KW_CAST},
        {"WITH", TokenType::KW_WITH},
        {"ALTER", TokenType::KW_ALTER},
        {"ADD", TokenType::KW_ADD},
        {"COLUMN", TokenType::KW_COLUMN},
        {"RENAME", TokenType::KW_RENAME},
        {"DEFAULT", TokenType::KW_DEFAULT},
        {"CHECK", TokenType::KW_CHECK},
        {"FOREIGN", TokenType::KW_FOREIGN},
        {"REFERENCES", TokenType::KW_REFERENCES},
        {"CASCADE", TokenType::KW_CASCADE},
        {"RESTRICT", TokenType::KW_RESTRICT},
        {"CONFLICT", TokenType::KW_CONFLICT},
        {"DO", TokenType::KW_DO},
        {"NOTHING", TokenType::KW_NOTHING},
        {"RETURNING", TokenType::KW_RETURNING},
        {"CONSTRAINT", TokenType::KW_CONSTRAINT},
        {"BEGIN", TokenType::KW_BEGIN},
        {"COMMIT", TokenType::KW_COMMIT},
        {"ROLLBACK", TokenType::KW_ROLLBACK},
        {"TRANSACTION", TokenType::KW_TRANSACTION},
        {"SAVEPOINT", TokenType::KW_SAVEPOINT},
        {"RELEASE", TokenType::KW_RELEASE},
        {"TO", TokenType::KW_TO},
        {"PREPARE", TokenType::KW_PREPARE},
        {"PREPARED", TokenType::KW_PREPARED},
        {"VACUUM", TokenType::KW_VACUUM},
        {"ANALYZE", TokenType::KW_ANALYZE},
        {"BACKUP", TokenType::KW_BACKUP},
        {"ISOLATION", TokenType::KW_ISOLATION},
        {"LEVEL", TokenType::KW_LEVEL},
        {"READ", TokenType::KW_READ},
        {"COMMITTED", TokenType::KW_COMMITTED},
        {"REPEATABLE", TokenType::KW_REPEATABLE},
        {"SERIALIZABLE", TokenType::KW_SERIALIZABLE},
        {"IF", TokenType::KW_IF},
        {"EXISTS", TokenType::KW_EXISTS},
        {"UNION", TokenType::KW_UNION},
        {"INTERSECT", TokenType::KW_INTERSECT},
        {"EXCEPT", TokenType::KW_EXCEPT},
        {"ALL", TokenType::KW_ALL},
        {"VIEW", TokenType::KW_VIEW},
        {"REPLACE", TokenType::KW_REPLACE},
        {"OVER", TokenType::KW_OVER},
        {"PARTITION", TokenType::KW_PARTITION},
        {"TRUE", TokenType::KW_TRUE},
        {"FALSE", TokenType::KW_FALSE},
        {"INT", TokenType::KW_INT},
        {"INTEGER", TokenType::KW_INT},
        {"BIGINT", TokenType::KW_INT},
        {"INT64", TokenType::KW_INT},
        {"SERIAL", TokenType::KW_SERIAL},
        {"BIGSERIAL", TokenType::KW_SERIAL},
        {"AUTO_INCREMENT", TokenType::KW_AUTO_INCREMENT},
        {"AUTOINCREMENT", TokenType::KW_AUTO_INCREMENT},
        {"DOUBLE", TokenType::KW_DOUBLE},
        {"FLOAT", TokenType::KW_DOUBLE},
        {"REAL", TokenType::KW_DOUBLE},
        {"VARCHAR", TokenType::KW_VARCHAR},
        {"TEXT", TokenType::KW_VARCHAR},
        {"STRING", TokenType::KW_VARCHAR},
        {"CHAR", TokenType::KW_VARCHAR},
        {"BOOL", TokenType::KW_BOOL},
        {"BOOLEAN", TokenType::KW_BOOL},
        {"BLOB", TokenType::KW_BLOB},
        {"BYTEA", TokenType::KW_BLOB},
        {"BINARY", TokenType::KW_BLOB},
        {"VARBINARY", TokenType::KW_BLOB},
        {"TIMESTAMP", TokenType::KW_TIMESTAMP},
        {"DATETIME", TokenType::KW_TIMESTAMP},
        {"DATE", TokenType::KW_DATE},
        {"JSON", TokenType::KW_JSON},
        {"JSONB", TokenType::KW_JSON},
        {"NUMERIC", TokenType::KW_NUMERIC},
        {"DECIMAL", TokenType::KW_NUMERIC},
        {"UUID", TokenType::KW_UUID},
        {"TRIGGER", TokenType::KW_TRIGGER},
        {"BEFORE", TokenType::KW_BEFORE},
        {"AFTER", TokenType::KW_AFTER},
        {"FOR", TokenType::KW_FOR},
        {"EACH", TokenType::KW_EACH},
        {"ROW", TokenType::KW_ROW},
        {"FULLTEXT", TokenType::KW_FULLTEXT},
    };
    auto it = kKeywords.find(upper);
    return it != kKeywords.end() ? it->second : TokenType::IDENTIFIER;
}

} // namespace

char Lexer::peek(std::size_t ahead) const noexcept
{
    if (pos_ + ahead >= input_.size()) {
        return '\0';
    }
    return input_[pos_ + ahead];
}

char Lexer::advance() noexcept
{
    if (pos_ >= input_.size()) {
        return '\0';
    }
    const char c = input_[pos_++];
    if (c == '\n') {
        ++line_;
        col_ = 1;
    } else {
        ++col_;
    }
    return c;
}

Result<void> Lexer::skip_whitespace_and_comments()
{
    while (pos_ < input_.size()) {
        const char c = peek();
        if (std::isspace(static_cast<unsigned char>(c)) != 0) {
            advance();
            continue;
        }
        // SQL single-line comment: -- ...
        if (c == '-' && peek(1) == '-') {
            while (pos_ < input_.size() && peek() != '\n') {
                advance();
            }
            continue;
        }
        // C-style block comment: /* ... */
        if (c == '/' && peek(1) == '*') {
            const std::size_t start_line = line_;
            advance();
            advance();
            bool closed = false;
            while (pos_ < input_.size()) {
                if (peek() == '*' && peek(1) == '/') {
                    advance();
                    advance();
                    closed = true;
                    break;
                }
                advance();
            }
            if (!closed) {
                return make_error(ErrorCode::SyntaxError,
                                  "Unterminated block comment starting at line " +
                                      std::to_string(start_line));
            }
            continue;
        }
        break;
    }
    return {};
}

Result<std::vector<Token>> Lexer::tokenize()
{
    std::vector<Token> tokens;
    while (true) {
        if (auto skip_res = skip_whitespace_and_comments(); !skip_res) {
            return std::unexpected(skip_res.error());
        }
        const std::size_t tok_line = line_;
        const std::size_t tok_col = col_;
        const std::size_t tok_start = pos_;

        if (pos_ >= input_.size()) {
            tokens.push_back(Token{TokenType::END_OF_FILE, "", tok_line, tok_col, tok_start, pos_});
            break;
        }

        const char c = peek();

        // Hex blob literal: X'deadbeef' or x'deadbeef'
        if ((c == 'X' || c == 'x') && peek(1) == '\'') {
            advance(); // X
            advance(); // '
            std::string hex;
            bool closed = false;
            while (pos_ < input_.size()) {
                const char ch = advance();
                if (ch == '\'') {
                    closed = true;
                    break;
                }
                hex.push_back(ch);
            }
            if (!closed) {
                return make_error(ErrorCode::SyntaxError,
                                  "Unterminated hex blob literal at line " +
                                      std::to_string(tok_line) + ", col " +
                                      std::to_string(tok_col));
            }
            tokens.push_back(
                Token{TokenType::BLOB_LITERAL, std::move(hex), tok_line, tok_col, tok_start, pos_});
            continue;
        }

        // String literal: '...' with '' escape
        if (c == '\'') {
            advance();
            std::string literal;
            bool closed = false;
            while (pos_ < input_.size()) {
                const char ch = advance();
                if (ch == '\'') {
                    if (peek() == '\'') {
                        advance();
                        literal.push_back('\'');
                    } else {
                        closed = true;
                        break;
                    }
                } else {
                    literal.push_back(ch);
                }
            }
            if (!closed) {
                return make_error(ErrorCode::SyntaxError,
                                  "Unterminated string literal at line " +
                                      std::to_string(tok_line) + ", col " +
                                      std::to_string(tok_col));
            }
            tokens.push_back(Token{TokenType::STRING_LITERAL, std::move(literal), tok_line, tok_col,
                                   tok_start, pos_});
            continue;
        }

        // Quoted identifier: "..." with "" escape
        if (c == '"') {
            advance();
            std::string ident;
            bool closed = false;
            while (pos_ < input_.size()) {
                const char ch = advance();
                if (ch == '"') {
                    if (peek() == '"') {
                        advance();
                        ident.push_back('"');
                    } else {
                        closed = true;
                        break;
                    }
                } else {
                    ident.push_back(ch);
                }
            }
            if (!closed) {
                return make_error(ErrorCode::SyntaxError,
                                  "Unterminated quoted identifier at line " +
                                      std::to_string(tok_line));
            }
            tokens.push_back(
                Token{TokenType::IDENTIFIER, std::move(ident), tok_line, tok_col, tok_start, pos_});
            continue;
        }

        // Number literal (supports optional decimal and scientific notation)
        if (std::isdigit(static_cast<unsigned char>(c)) != 0) {
            std::string num;
            bool is_double = false;
            while (std::isdigit(static_cast<unsigned char>(peek())) != 0) {
                num.push_back(advance());
            }
            if (peek() == '.' && std::isdigit(static_cast<unsigned char>(peek(1))) != 0) {
                is_double = true;
                num.push_back(advance());
                while (std::isdigit(static_cast<unsigned char>(peek())) != 0) {
                    num.push_back(advance());
                }
            }
            if ((peek() == 'e' || peek() == 'E')) {
                const char next1 = peek(1);
                const bool has_exp_digits =
                    std::isdigit(static_cast<unsigned char>(next1)) != 0 ||
                    ((next1 == '+' || next1 == '-') &&
                     std::isdigit(static_cast<unsigned char>(peek(2))) != 0);
                if (has_exp_digits) {
                    is_double = true;
                    num.push_back(advance());
                    if (peek() == '+' || peek() == '-') {
                        num.push_back(advance());
                    }
                    while (std::isdigit(static_cast<unsigned char>(peek())) != 0) {
                        num.push_back(advance());
                    }
                }
            }
            tokens.push_back(Token{
                is_double ? TokenType::DOUBLE_LITERAL : TokenType::INT_LITERAL,
                std::move(num),
                tok_line,
                tok_col,
                tok_start,
                pos_,
            });
            continue;
        }

        // Identifier or keyword
        if (std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_') {
            std::string raw;
            std::string upper;
            while (std::isalnum(static_cast<unsigned char>(peek())) != 0 || peek() == '_') {
                const char ch = advance();
                raw.push_back(ch);
                upper.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
            }
            const TokenType tt = lookup_keyword(upper);
            tokens.push_back(Token{tt, std::move(raw), tok_line, tok_col, tok_start, pos_});
            continue;
        }

        // Multi-character operators
        if (c == '!' && peek(1) == '=') {
            advance();
            advance();
            tokens.push_back(Token{TokenType::NEQ, "!=", tok_line, tok_col, tok_start, pos_});
            continue;
        }
        if (c == '<' && peek(1) == '>') {
            advance();
            advance();
            tokens.push_back(Token{TokenType::NEQ, "<>", tok_line, tok_col, tok_start, pos_});
            continue;
        }
        if (c == '<' && peek(1) == '=') {
            advance();
            advance();
            tokens.push_back(Token{TokenType::LTE, "<=", tok_line, tok_col, tok_start, pos_});
            continue;
        }
        if (c == '>' && peek(1) == '=') {
            advance();
            advance();
            tokens.push_back(Token{TokenType::GTE, ">=", tok_line, tok_col, tok_start, pos_});
            continue;
        }
        if (c == '|' && peek(1) == '|') {
            advance();
            advance();
            tokens.push_back(Token{TokenType::CONCAT, "||", tok_line, tok_col, tok_start, pos_});
            continue;
        }

        // Positional parameter: $1, $2, ...
        if (c == '$' && std::isdigit(static_cast<unsigned char>(peek(1))) != 0) {
            advance(); // '$'
            std::string num;
            while (std::isdigit(static_cast<unsigned char>(peek())) != 0) {
                num.push_back(advance());
            }
            tokens.push_back(
                Token{TokenType::PARAM_DOLLAR, std::move(num), tok_line, tok_col, tok_start, pos_});
            continue;
        }

        // Single-character operators and punctuation
        advance();
        auto emit_single = [&](TokenType tt, std::string txt) {
            tokens.push_back(Token{tt, std::move(txt), tok_line, tok_col, tok_start, pos_});
        };
        switch (c) {
        case '=':
            emit_single(TokenType::EQ, "=");
            break;
        case '<':
            emit_single(TokenType::LT, "<");
            break;
        case '>':
            emit_single(TokenType::GT, ">");
            break;
        case '+':
            emit_single(TokenType::PLUS, "+");
            break;
        case '-':
            emit_single(TokenType::MINUS, "-");
            break;
        case '*':
            emit_single(TokenType::STAR, "*");
            break;
        case '/':
            emit_single(TokenType::SLASH, "/");
            break;
        case '%':
            emit_single(TokenType::PERCENT, "%");
            break;
        case '(':
            emit_single(TokenType::LPAREN, "(");
            break;
        case ')':
            emit_single(TokenType::RPAREN, ")");
            break;
        case ',':
            emit_single(TokenType::COMMA, ",");
            break;
        case ';':
            emit_single(TokenType::SEMICOLON, ";");
            break;
        case '.':
            emit_single(TokenType::DOT, ".");
            break;
        case '?':
            emit_single(TokenType::PARAM_QMARK, "?");
            break;
        default:
            return make_error(ErrorCode::SyntaxError,
                              std::string("Unexpected character '") + c + "' at line " +
                                  std::to_string(tok_line) + ", col " +
                                  std::to_string(tok_col));
        }
    }
    return tokens;
}

} // namespace tdb::query
