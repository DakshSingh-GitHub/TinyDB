package io.tinydb.server;

import java.nio.file.Files;
import java.nio.file.Path;
import java.util.concurrent.CountDownLatch;

/**
 * Command-line entrypoint for running {@link TinyDBServer}.
 *
 * <p>Usage: {@code --db <path> [--host <host>] [--port <port>] [--lib <path>]
 * [--max-connections <n>] [--socket-timeout-ms <ms>] [--txn-timeout-ms <ms>]}
 */
public final class ServerMain {

    private ServerMain() {
    }

    public static void main(String[] args) throws Exception {
        Path dbPath = null;
        Path libPath = null;
        String host = ServerConfig.DEFAULT_HOST;
        int port = ServerConfig.DEFAULT_PORT;
        int maxConnections = ServerConfig.DEFAULT_MAX_CONNECTIONS;
        int socketTimeoutMs = ServerConfig.DEFAULT_SOCKET_TIMEOUT_MILLIS;
        long txnTimeoutMs = ServerConfig.DEFAULT_TRANSACTION_TIMEOUT_MILLIS;

        for (int i = 0; i < args.length; i++) {
            String arg = args[i];
            switch (arg) {
                case "--db" -> dbPath = Path.of(requireValue(args, ++i, "--db"));
                case "--host" -> host = requireValue(args, ++i, "--host");
                case "--port" -> port = Integer.parseInt(requireValue(args, ++i, "--port"));
                case "--lib" -> libPath = Path.of(requireValue(args, ++i, "--lib"));
                case "--max-connections" ->
                        maxConnections = Integer.parseInt(requireValue(args, ++i, "--max-connections"));
                case "--socket-timeout-ms" ->
                        socketTimeoutMs = Integer.parseInt(requireValue(args, ++i, "--socket-timeout-ms"));
                case "--txn-timeout-ms" ->
                        txnTimeoutMs = Long.parseLong(requireValue(args, ++i, "--txn-timeout-ms"));
                case "--help", "-h" -> {
                    printUsage();
                    return;
                }
                default -> throw new IllegalArgumentException("Unknown argument: " + arg);
            }
        }

        if (dbPath == null) {
            Path defaultDir = MasterAuthStore.resolveAuthDir();
            Files.createDirectories(defaultDir);
            dbPath = defaultDir.resolve("default.db");
        }

        ServerConfig config = new ServerConfig(host, port, maxConnections, socketTimeoutMs, txnTimeoutMs);
        TinyDBServer server = (libPath != null)
                ? TinyDBServer.open(dbPath, libPath, config)
                : TinyDBServer.open(dbPath, config);

        CountDownLatch shutdownLatch = new CountDownLatch(1);
        Runtime.getRuntime().addShutdownHook(new Thread(() -> {
            server.close();
            shutdownLatch.countDown();
        }, "tinydb-shutdown"));

        server.start();
        System.out.println("TinyDBServer listening on " + server.host() + ":" + server.port()
                + " (db=" + dbPath.toAbsolutePath().normalize() + ")");
        shutdownLatch.await();
    }

    private static String requireValue(String[] args, int index, String flag) {
        if (index >= args.length) {
            throw new IllegalArgumentException("Missing value for " + flag);
        }
        return args[index];
    }

    private static void printUsage() {
        System.out.println(
                "Usage: ServerMain --db <path> [--host <host>] [--port <port>] [--lib <path>] "
                        + "[--max-connections <n>] [--socket-timeout-ms <ms>] [--txn-timeout-ms <ms>]");
    }
}
