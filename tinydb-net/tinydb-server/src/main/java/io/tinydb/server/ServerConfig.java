package io.tinydb.server;

import java.nio.file.Path;
import java.util.Objects;

/**
 * Configuration for {@link TinyDBServer}.
 */
public record ServerConfig(
        String host,
        int port,
        int maxConnections,
        int socketTimeoutMillis,
        long transactionTimeoutMillis,
        int pgPort,
        Path tlsCertPath,
        Path tlsKeyPath,
        boolean requireTls,
        String encryptionKey
) {
    public static final String DEFAULT_HOST = "127.0.0.1";
    public static final int DEFAULT_PORT = 9090;
    public static final int DEFAULT_MAX_CONNECTIONS = 256;
    public static final int DEFAULT_SOCKET_TIMEOUT_MILLIS = 30_000;
    public static final long DEFAULT_TRANSACTION_TIMEOUT_MILLIS = 30_000L;
    public static final int DEFAULT_PG_PORT = 0;

    public ServerConfig(String host, int port, int maxConnections,
                        int socketTimeoutMillis, long transactionTimeoutMillis) {
        this(host, port, maxConnections, socketTimeoutMillis, transactionTimeoutMillis,
                DEFAULT_PG_PORT, null, null, false, null);
    }

    public ServerConfig(String host, int port, int maxConnections,
                        int socketTimeoutMillis, long transactionTimeoutMillis, int pgPort) {
        this(host, port, maxConnections, socketTimeoutMillis, transactionTimeoutMillis,
                pgPort, null, null, false, null);
    }

    public ServerConfig(String host, int port, int maxConnections,
                        int socketTimeoutMillis, long transactionTimeoutMillis, int pgPort,
                        Path tlsCertPath, Path tlsKeyPath, boolean requireTls) {
        this(host, port, maxConnections, socketTimeoutMillis, transactionTimeoutMillis,
                pgPort, tlsCertPath, tlsKeyPath, requireTls, null);
    }

    public ServerConfig {
        Objects.requireNonNull(host, "host must not be null");
        if (host.isBlank()) {
            throw new IllegalArgumentException("host must not be blank");
        }
        if (port < 0 || port > 65535) {
            throw new IllegalArgumentException("port must be in 0..65535, got " + port);
        }
        if (pgPort < 0 || pgPort > 65535) {
            throw new IllegalArgumentException("pgPort must be in 0..65535, got " + pgPort);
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
        if (requireTls && (tlsCertPath == null || tlsKeyPath == null)) {
            throw new IllegalArgumentException(
                    "--require-tls requires both --tls-cert and --tls-key");
        }
        if ((tlsCertPath == null) != (tlsKeyPath == null)) {
            throw new IllegalArgumentException(
                    "Both --tls-cert and --tls-key must be specified together");
        }
    }

    public boolean tlsEnabled() {
        return tlsCertPath != null && tlsKeyPath != null;
    }

    public static ServerConfig defaults() {
        return new ServerConfig(
                DEFAULT_HOST,
                DEFAULT_PORT,
                DEFAULT_MAX_CONNECTIONS,
                DEFAULT_SOCKET_TIMEOUT_MILLIS,
                DEFAULT_TRANSACTION_TIMEOUT_MILLIS,
                DEFAULT_PG_PORT,
                null,
                null,
                false,
                null
        );
    }

    public static ServerConfig onPort(int port) {
        return new ServerConfig(
                DEFAULT_HOST,
                port,
                DEFAULT_MAX_CONNECTIONS,
                DEFAULT_SOCKET_TIMEOUT_MILLIS,
                DEFAULT_TRANSACTION_TIMEOUT_MILLIS,
                DEFAULT_PG_PORT,
                null,
                null,
                false,
                null
        );
    }
}
