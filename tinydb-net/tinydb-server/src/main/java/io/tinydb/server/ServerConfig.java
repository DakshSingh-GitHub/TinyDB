package io.tinydb.server;

import java.util.Objects;

/**
 * Configuration for {@link TinyDBServer}.
 */
public record ServerConfig(
        String host,
        int port,
        int maxConnections,
        int socketTimeoutMillis,
        long transactionTimeoutMillis
) {
    public static final String DEFAULT_HOST = "127.0.0.1";
    public static final int DEFAULT_PORT = 9090;
    public static final int DEFAULT_MAX_CONNECTIONS = 256;
    public static final int DEFAULT_SOCKET_TIMEOUT_MILLIS = 30_000;
    public static final long DEFAULT_TRANSACTION_TIMEOUT_MILLIS = 30_000L;

    public ServerConfig {
        Objects.requireNonNull(host, "host must not be null");
        if (host.isBlank()) {
            throw new IllegalArgumentException("host must not be blank");
        }
        if (port < 0 || port > 65535) {
            throw new IllegalArgumentException("port must be in 0..65535, got " + port);
        }
        if (maxConnections <= 0) {
            throw new IllegalArgumentException("maxConnections must be positive, got " + maxConnections);
        }
        if (socketTimeoutMillis < 0) {
            throw new IllegalArgumentException("socketTimeoutMillis must be >= 0, got " + socketTimeoutMillis);
        }
        if (transactionTimeoutMillis <= 0) {
            throw new IllegalArgumentException(
                    "transactionTimeoutMillis must be positive, got " + transactionTimeoutMillis);
        }
    }

    public static ServerConfig defaults() {
        return new ServerConfig(
                DEFAULT_HOST,
                DEFAULT_PORT,
                DEFAULT_MAX_CONNECTIONS,
                DEFAULT_SOCKET_TIMEOUT_MILLIS,
                DEFAULT_TRANSACTION_TIMEOUT_MILLIS
        );
    }

    public static ServerConfig onPort(int port) {
        return new ServerConfig(
                DEFAULT_HOST,
                port,
                DEFAULT_MAX_CONNECTIONS,
                DEFAULT_SOCKET_TIMEOUT_MILLIS,
                DEFAULT_TRANSACTION_TIMEOUT_MILLIS
        );
    }
}
