package io.tinydb.jdbc;

import java.net.URLDecoder;
import java.nio.charset.StandardCharsets;
import java.sql.Connection;
import java.sql.Driver;
import java.sql.DriverManager;
import java.sql.DriverPropertyInfo;
import java.sql.SQLException;
import java.sql.SQLFeatureNotSupportedException;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.Properties;
import java.util.logging.Logger;

/**
 * JDBC {@link Driver} for TinyDB-Net supporting URLs of the form
 * {@code jdbc:tinydb://<host>[:<port>][/<dbPath>][?key1=val1&key2=val2]}.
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
        ConnectionParams params = parseConnectionParams(url, info);
        return TinyDBConnection.open(params);
    }

    @Override
    public boolean acceptsURL(String url) throws SQLException {
        if (url == null || !url.startsWith(URL_PREFIX)) {
            return false;
        }
        try {
            parseConnectionParams(url, null);
            return true;
        } catch (SQLException e) {
            return false;
        }
    }

    @Override
    public DriverPropertyInfo[] getPropertyInfo(String url, Properties info) {
        Map<String, String> parsed = new LinkedHashMap<>();
        if (url != null && url.startsWith(URL_PREFIX)) {
            int qIdx = url.indexOf('?', URL_PREFIX.length());
            if (qIdx >= 0) {
                parseQueryString(url.substring(qIdx + 1), parsed);
            }
        }
        if (info != null) {
            for (String key : info.stringPropertyNames()) {
                parsed.put(key, info.getProperty(key));
            }
        }
        return new DriverPropertyInfo[]{
                propInfo("user", parsed.get("user"), false, "Database or server username"),
                propInfo("password", parsed.get("password"), false, "User password"),
                propInfo("connectTimeout", parsed.getOrDefault("connectTimeout", "10000"), false,
                        "TCP connect timeout in milliseconds"),
                propInfo("socketTimeout", parsed.getOrDefault("socketTimeout", "30000"), false,
                        "Socket read timeout in milliseconds"),
                propInfo("fetchSize", parsed.getOrDefault("fetchSize", "0"), false,
                        "Default streaming fetch size (0 disables streaming)"),
                propInfo("ssl", parsed.getOrDefault("ssl", "false"), false,
                        "Enable TLS 1.3 transport encryption"),
                propInfo("sslTrustStore", parsed.get("sslTrustStore"), false,
                        "Optional truststore path for TLS"),
                propInfo("sslTrustStorePassword", parsed.get("sslTrustStorePassword"), false,
                        "Optional truststore password for TLS"),
                propInfo("createIfMissing", parsed.getOrDefault("createIfMissing", "true"), false,
                        "Create database file if missing on OPEN_DB")
        };
    }

    private static DriverPropertyInfo propInfo(String name, String value, boolean required, String desc) {
        DriverPropertyInfo p = new DriverPropertyInfo(name, value);
        p.required = required;
        p.description = desc;
        return p;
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

    record ConnectionParams(
            String host,
            int port,
            String dbPath,
            String user,
            String password,
            int connectTimeoutMs,
            int socketTimeoutMs,
            int defaultFetchSize,
            boolean ssl,
            String sslTrustStore,
            String sslTrustStorePassword,
            boolean createIfMissing
    ) {
        ConnectionParams(String host, int port, String dbPath, String user, String password,
                         int connectTimeoutMs, int socketTimeoutMs, int defaultFetchSize,
                         boolean ssl, String sslTrustStore, String sslTrustStorePassword) {
            this(host, port, dbPath, user, password, connectTimeoutMs, socketTimeoutMs,
                    defaultFetchSize, ssl, sslTrustStore, sslTrustStorePassword, true);
        }
    }

    static Endpoint parseUrl(String url) throws SQLException {
        ConnectionParams cp = parseConnectionParams(url, null);
        return new Endpoint(cp.host(), cp.port());
    }

    static ConnectionParams parseConnectionParams(String url, Properties info) throws SQLException {
        if (url == null || !url.startsWith(URL_PREFIX)) {
            throw new SQLException("Invalid TinyDB JDBC URL: " + url, "08001");
        }
        String rest = url.substring(URL_PREFIX.length());

        String queryPart = null;
        int queryIdx = rest.indexOf('?');
        if (queryIdx >= 0) {
            queryPart = rest.substring(queryIdx + 1);
            rest = rest.substring(0, queryIdx);
        }

        String authority;
        String dbPath = null;
        int slashIdx = rest.indexOf('/');
        if (slashIdx >= 0) {
            authority = rest.substring(0, slashIdx);
            String rawPath = rest.substring(slashIdx + 1);
            if (!rawPath.isBlank()) {
                dbPath = URLDecoder.decode(rawPath, StandardCharsets.UTF_8);
            }
        } else {
            authority = rest;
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

        Map<String, String> props = new LinkedHashMap<>();
        if (queryPart != null && !queryPart.isEmpty()) {
            parseQueryString(queryPart, props);
        }
        // Properties info overrides URL query parameters when both supply the same key.
        if (info != null) {
            for (String key : info.stringPropertyNames()) {
                props.put(key, info.getProperty(key));
            }
        }

        String user = emptyToNull(props.get("user"));
        String password = props.get("password");
        int connectTimeoutMs = parseIntProp(props, "connectTimeout", 10_000, 0);
        int socketTimeoutMs = parseIntProp(props, "socketTimeout", 30_000, 0);
        int defaultFetchSize = parseIntProp(props, "fetchSize", 0, 0);
        boolean ssl = parseBoolProp(props, "ssl", false);
        String sslTrustStore = emptyToNull(props.get("sslTrustStore"));
        String sslTrustStorePassword = props.get("sslTrustStorePassword");
        boolean createIfMissing = parseBoolProp(props, "createIfMissing", true);

        return new ConnectionParams(
                host,
                port,
                dbPath,
                user,
                password,
                connectTimeoutMs,
                socketTimeoutMs,
                defaultFetchSize,
                ssl,
                sslTrustStore,
                sslTrustStorePassword,
                createIfMissing
        );
    }

    private static void parseQueryString(String query, Map<String, String> out) {
        if (query == null || query.isEmpty()) {
            return;
        }
        String[] pairs = query.split("&");
        for (String pair : pairs) {
            if (pair.isEmpty()) {
                continue;
            }
            int eq = pair.indexOf('=');
            if (eq >= 0) {
                String k = URLDecoder.decode(pair.substring(0, eq), StandardCharsets.UTF_8);
                String v = URLDecoder.decode(pair.substring(eq + 1), StandardCharsets.UTF_8);
                out.put(k, v);
            } else {
                String k = URLDecoder.decode(pair, StandardCharsets.UTF_8);
                out.put(k, "true");
            }
        }
    }

    private static String emptyToNull(String s) {
        return (s == null || s.isBlank()) ? null : s;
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

    private static int parseIntProp(Map<String, String> props, String key, int defaultValue, int min)
            throws SQLException {
        String raw = props.get(key);
        if (raw == null || raw.isBlank()) {
            return defaultValue;
        }
        try {
            int val = Integer.parseInt(raw.trim());
            if (val < min) {
                throw new SQLException(key + " must be >= " + min, "08001");
            }
            return val;
        } catch (NumberFormatException e) {
            throw new SQLException("Invalid integer for " + key + ": " + raw, "08001", e);
        }
    }

    private static boolean parseBoolProp(Map<String, String> props, String key, boolean defaultValue) {
        String raw = props.get(key);
        if (raw == null || raw.isBlank()) {
            return defaultValue;
        }
        return Boolean.parseBoolean(raw.trim());
    }
}
