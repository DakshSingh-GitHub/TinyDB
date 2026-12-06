package io.tinydb.protocol;

import java.io.IOException;

/**
 * Checked exception raised when a wire frame violates protocol framing or payload rules.
 */
public final class ProtocolException extends IOException {
    private static final long serialVersionUID = 1L;

    public ProtocolException(String message) {
        super(message);
    }

    public ProtocolException(String message, Throwable cause) {
        super(message, cause);
    }
}
