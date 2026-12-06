package io.tinydb.jdbc;

import java.sql.Connection;
import java.sql.Driver;
import java.sql.DriverManager;
import java.sql.DriverPropertyInfo;
import java.sql.SQLException;
import java.sql.SQLFeatureNotSupportedException;
import java.util.Properties;
import java.util.logging.Logger;

/**
 * JDBC {@link Driver} for TinyDB-Net supporting URLs of the form {@code jdbc:tinydb://<host>[:<port>]}.
 */
public final class TinyDBDriver implements Driver {

    public static final String URL_PREFIX = "jdbc:tinydb://";
    public static final int DEFAULT_PORT = 9090;
    public static final int MAJOR_VERSION = 0;
    public static final int MINOR_VERSION = 1;

    static {
        try {
            DriverManager.registerDriver(new TinyDBDriver());
        } catch (SQLException e) {
            throw new ExceptionInInitializerError(e);
        }
    }

    public TinyDBDriver() {
    }

    @Override
    public Connection connect(String url, Properties info) throws SQLException {
        if (!acceptsURL(url)) {
            return null;
        }
        Endpoint endpoint = parseUrl(url);
        int connectTimeoutMs = parseTimeoutMillis(info, "connectTimeout", 10_000);
        int socketTimeoutMs = parseTimeoutMillis(info, "socketTimeout", 30_000);
        return TinyDBConnection.open(endpoint.host(), endpoint.port(), connectTimeoutMs, socketTimeoutMs);
    }

    @Override
    public boolean acceptsURL(String url) throws SQLException {
        if (url == null || !url.startsWith(URL_PREFIX)) {
            return false;
        }
        try {
            parseUrl(url);
            return true;
        } catch (SQLException e) {
            return false;
        }
    }

    @Override
    public DriverPropertyInfo[] getPropertyInfo(String url, Properties info) {
        return new DriverPropertyInfo[0];
    }

    @Override
    public int getMajorVersion() {
        return MAJOR_VERSION;
    }

    @Override
    public int getMinorVersion() {
        return MINOR_VERSION;
    }

    @Override
    public boolean jdbcCompliant() {
        return false;
    }

    @Override
    public Logger getParentLogger() throws SQLFeatureNotSupportedException {
        throw new SQLFeatureNotSupportedException("java.util.logging is not used by TinyDBDriver");
    }

    record Endpoint(String host, int port) {
    }

    static Endpoint parseUrl(String url) throws SQLException {
        if (url == null || !url.startsWith(URL_PREFIX)) {
            throw new SQLException("Invalid TinyDB JDBC URL: " + url, "08001");
        }
        String authority = url.substring(URL_PREFIX.length());
        int slashIdx = authority.indexOf('/');
        if (slashIdx >= 0) {
            authority = authority.substring(0, slashIdx);
        }
        int queryIdx = authority.indexOf('?');
        if (queryIdx >= 0) {
            authority = authority.substring(0, queryIdx);
        }
        if (authority.isEmpty()) {
            throw new SQLException("Missing host in TinyDB JDBC URL: " + url, "08001");
        }

        String host;
        int port = DEFAULT_PORT;

        if (authority.startsWith("[")) {
            int closeBracket = authority.indexOf(']');
            if (closeBracket < 0) {
                throw new SQLException("Malformed IPv6 host in TinyDB JDBC URL: " + url, "08001");
            }
            host = authority.substring(1, closeBracket);
            String remainder = authority.substring(closeBracket + 1);
            if (!remainder.isEmpty()) {
                if (!remainder.startsWith(":")) {
                    throw new SQLException("Invalid port separator in TinyDB JDBC URL: " + url, "08001");
                }
                port = parsePort(remainder.substring(1), url);
            }
        } else {
            int colonIdx = authority.lastIndexOf(':');
            if (colonIdx >= 0) {
                host = authority.substring(0, colonIdx);
                port = parsePort(authority.substring(colonIdx + 1), url);
            } else {
                host = authority;
            }
        }

        if (host.isBlank()) {
            throw new SQLException("Blank host in TinyDB JDBC URL: " + url, "08001");
        }
        return new Endpoint(host, port);
    }

    private static int parsePort(String portStr, String url) throws SQLException {
        try {
            int port = Integer.parseInt(portStr);
            if (port <= 0 || port > 65535) {
                throw new SQLException("Port out of range in TinyDB JDBC URL: " + url, "08001");
            }
            return port;
        } catch (NumberFormatException e) {
            throw new SQLException("Invalid port in TinyDB JDBC URL: " + url, "08001", e);
        }
    }

    private static int parseTimeoutMillis(Properties info, String key, int defaultValue) throws SQLException {
        if (info == null) {
            return defaultValue;
        }
        String raw = info.getProperty(key);
        if (raw == null || raw.isBlank()) {
            return defaultValue;
        }
        try {
            int val = Integer.parseInt(raw.trim());
            if (val < 0) {
                throw new SQLException(key + " must be >= 0", "08001");
            }
            return val;
        } catch (NumberFormatException e) {
            throw new SQLException("Invalid integer for " + key + ": " + raw, "08001", e);
        }
    }
}
