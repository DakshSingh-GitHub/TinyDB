package io.tinydb.protocol;

/**
 * Error code constants matching tinydb::ErrorCode and tinydb/c_api.h.
 */
public final class ErrorCodes {

    public static final int IO_ERROR = 0;
    public static final int CORRUPT_PAGE = 1;
    public static final int OUT_OF_MEMORY = 2;
    public static final int KEY_NOT_FOUND = 3;
    public static final int DUPLICATE_KEY = 4;
    public static final int SYNTAX_ERROR = 5;
    public static final int SEMANTIC_ERROR = 6;
    public static final int CONSTRAINT_VIOLATION = 7;
    public static final int TX_ABORTED = 8;
    public static final int DEADLOCK = 9;
    public static final int SERIALIZATION_FAILURE = 10;
    public static final int INVALID_ARGUMENT = 11;
    public static final int PERMISSION_DENIED = 12;

    private ErrorCodes() {
    }
}
