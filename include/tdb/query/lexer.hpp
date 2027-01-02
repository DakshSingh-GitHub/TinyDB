#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "tdb/common/status.hpp"

namespace tdb::query {

enum class TokenType : uint8_t {
    // Keywords
    KW_SELECT,
    KW_FROM,
    KW_WHERE,
    KW_INSERT,
    KW_INTO,
    KW_VALUES,
    KW_UPDATE,
    KW_SET,
    KW_DELETE,
    KW_CREATE,
    KW_DROP,
    KW_TABLE,
    KW_INDEX,
    KW_UNIQUE,
    KW_ON,
    KW_PRIMARY,
    KW_KEY,
    KW_NOT,
    KW_NULL,
    KW_AND,
    KW_OR,
    KW_IS,
    KW_AS,
    KW_ORDER,
    KW_BY,
    KW_ASC,
    KW_DESC,
    KW_LIMIT,
    KW_OFFSET,
    KW_DISTINCT,
    KW_GROUP,
    KW_HAVING,
    KW_JOIN,
    KW_INNER,
    KW_LEFT,
    KW_RIGHT,
    KW_OUTER,
    KW_CROSS,
    KW_LIKE,
    KW_ILIKE,
    KW_IN,
    KW_BETWEEN,
    KW_CASE,
    KW_WHEN,
    KW_THEN,
    KW_ELSE,
    KW_END,
    KW_CAST,
    KW_WITH,
    KW_ALTER,
    KW_ADD,
    KW_COLUMN,
    KW_RENAME,
    KW_DEFAULT,
    KW_CHECK,
    KW_FOREIGN,
    KW_REFERENCES,
    KW_CASCADE,
    KW_RESTRICT,
    KW_CONFLICT,
    KW_DO,
    KW_NOTHING,
    KW_RETURNING,
    KW_CONSTRAINT,
    KW_BEGIN,
    KW_COMMIT,
    KW_ROLLBACK,
    KW_TRANSACTION,
    KW_SAVEPOINT,
    KW_RELEASE,
    KW_TO,
    KW_PREPARE,
    KW_PREPARED,
    KW_VACUUM,
    KW_ANALYZE,
    KW_BACKUP,
    KW_ISOLATION,
    KW_LEVEL,
    KW_READ,
    KW_COMMITTED,
    KW_REPEATABLE,
    KW_SERIALIZABLE,
    KW_IF,
    KW_EXISTS,
    KW_UNION,
    KW_INTERSECT,
    KW_EXCEPT,
    KW_ALL,
    KW_VIEW,
    KW_REPLACE,
    KW_OVER,
    KW_PARTITION,
    KW_TRUE,
    KW_FALSE,
    KW_INT,
    KW_SERIAL,
    KW_AUTO_INCREMENT,
    KW_DOUBLE,
    KW_VARCHAR,
    KW_BOOL,
    KW_BLOB,
    KW_TIMESTAMP,
    KW_DATE,
    KW_JSON,
    KW_NUMERIC,
    KW_UUID,
    KW_TRIGGER,
    KW_BEFORE,
    KW_AFTER,
    KW_FOR,
    KW_EACH,
    KW_ROW,
    KW_FULLTEXT,

    // Identifiers & Literals
    IDENTIFIER,
    INT_LITERAL,
    DOUBLE_LITERAL,
    STRING_LITERAL,
    BLOB_LITERAL,

    // Operators
    EQ,
    NEQ,
    LT,
    LTE,
    GT,
    GTE,
    PLUS,
    MINUS,
    STAR,
    SLASH,
    PERCENT,
    CONCAT,

    // Punctuation
    LPAREN,
    RPAREN,
    COMMA,
    SEMICOLON,
    DOT,
    PARAM_QMARK,
    PARAM_DOLLAR,

    END_OF_FILE,
};

struct Token {
    TokenType type{TokenType::END_OF_FILE};
    std::string text;
    std::size_t line{1};
    std::size_t column{1};
    std::size_t start_offset{0};
    std::size_t end_offset{0};
};

class Lexer {
public:
    explicit Lexer(std::string_view input) noexcept : input_(input) {}

    [[nodiscard]] Result<std::vector<Token>> tokenize();

private:
    [[nodiscard]] char peek(std::size_t ahead = 0) const noexcept;
    char advance() noexcept;
    [[nodiscard]] Result<void> skip_whitespace_and_comments();

    std::string_view input_;
    std::size_t pos_{0};
    std::size_t line_{1};
    std::size_t col_{1};
};

} // namespace tdb::query
