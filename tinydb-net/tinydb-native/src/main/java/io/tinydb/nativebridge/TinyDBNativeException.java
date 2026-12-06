package io.tinydb.nativebridge;

/**
 * Runtime exception raised when native TinyDB operations fail at the FFM boundary.
 */
public final class TinyDBNativeException extends RuntimeException {
    private static final long serialVersionUID = 1L;

    private final int errorCode;

    public TinyDBNativeException(int errorCode, String message) {
        super(message);
        this.errorCode = errorCode;
    }

    public TinyDBNativeException(String message, Throwable cause) {
        super(message, cause);
        this.errorCode = -1;
    }

    public int errorCode() {
        return errorCode;
    }
}
