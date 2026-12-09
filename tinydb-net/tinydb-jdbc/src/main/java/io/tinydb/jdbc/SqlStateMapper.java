package io.tinydb.jdbc;

import io.tinydb.protocol.ErrorCodes;
import io.tinydb.protocol.ProtocolMessage;

import java.sql.SQLException;

/**
 * Maps TinyDB wire {@link ErrorCodes} to standard SQLState codes and {@link SQLException}.
 */
final class SqlStateMapper {

    private SqlStateMapper() {
    }

    static String toSqlState(int errorCode) {
        return switch (errorCode) {
            case ErrorCodes.IO_ERROR -> "08006";
            case ErrorCodes.CORRUPT_PAGE -> "XX001";
            case ErrorCodes.OUT_OF_MEMORY -> "53200";
            case ErrorCodes.KEY_NOT_FOUND -> "02000";
            case ErrorCodes.DUPLICATE_KEY -> "23505";
            case ErrorCodes.SYNTAX_ERROR -> "42601";
            case ErrorCodes.SEMANTIC_ERROR -> "42000";
            case ErrorCodes.CONSTRAINT_VIOLATION -> "23000";
            case ErrorCodes.TX_ABORTED -> "40000";
            case ErrorCodes.DEADLOCK -> "40P01";
            case ErrorCodes.SERIALIZATION_FAILURE -> "40001";
            case ErrorCodes.INVALID_ARGUMENT -> "22023";
            case ErrorCodes.PERMISSION_DENIED -> "42501";
            default -> "HY000";
        };
    }

    static SQLException toSqlException(ProtocolMessage.ErrorResponse error) {
        String message = error.message().isEmpty()
                ? "TinyDB error (code=" + error.errorCode() + ")"
                : error.message();
        return new SQLException(message, toSqlState(error.errorCode()), error.errorCode());
    }
}
