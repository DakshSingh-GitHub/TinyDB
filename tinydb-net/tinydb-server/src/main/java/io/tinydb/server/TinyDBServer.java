package io.tinydb.server;

import io.tinydb.nativebridge.TinyDBEngine;
import io.tinydb.protocol.ErrorCodes;
import io.tinydb.protocol.Frame;
import io.tinydb.protocol.FrameCodec;
import io.tinydb.protocol.ProtocolCodec;
import io.tinydb.protocol.ProtocolException;
import io.tinydb.protocol.ProtocolMessage;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.net.SocketException;
import java.nio.file.Path;
import java.util.Objects;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Semaphore;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Virtual-thread TCP server exposing a {@link TinyDBEngine} over the TinyDB binary wire protocol.
 */
public final class TinyDBServer implements AutoCloseable {

    private static final int BACKLOG = 128;

    private final ServerConfig config;
    private final TransactionCoordinator coordinator;
    private final ServerSocket serverSocket;
    private final ExecutorService sessionExecutor;
    private final Semaphore connectionLimiter;
    private final Set<Socket> activeSockets = ConcurrentHashMap.newKeySet();
    private final AtomicLong sessionIds = new AtomicLong(1L);
    private final AtomicBoolean started = new AtomicBoolean(false);
    private final AtomicBoolean closed = new AtomicBoolean(false);
    private volatile Thread acceptThread;

    private TinyDBServer(ServerConfig config, TinyDBEngine engine) throws IOException {
        this.config = Objects.requireNonNull(config, "config must not be null");
        Objects.requireNonNull(engine, "engine must not be null");

        this.coordinator = new TransactionCoordinator(engine, config.transactionTimeoutMillis());
        this.connectionLimiter = new Semaphore(config.maxConnections(), true);
        this.sessionExecutor = Executors.newVirtualThreadPerTaskExecutor();
        try {
            InetAddress bindAddr = InetAddress.getByName(config.host());
            this.serverSocket = new ServerSocket(config.port(), BACKLOG, bindAddr);
        } catch (IOException | RuntimeException e) {
            this.sessionExecutor.close();
            this.coordinator.shutdown();
            throw e;
        }
    }

    public static TinyDBServer open(Path dbPath, ServerConfig config) throws IOException {
        Objects.requireNonNull(dbPath, "dbPath must not be null");
        TinyDBEngine engine = TinyDBEngine.open(dbPath);
        return new TinyDBServer(config, engine);
    }

    public static TinyDBServer open(Path dbPath, Path libraryPath, ServerConfig config) throws IOException {
        Objects.requireNonNull(dbPath, "dbPath must not be null");
        Objects.requireNonNull(libraryPath, "libraryPath must not be null");
        TinyDBEngine engine = TinyDBEngine.open(dbPath, libraryPath);
        return new TinyDBServer(config, engine);
    }

    public void start() {
        if (closed.get()) {
            throw new IllegalStateException("TinyDBServer is closed");
        }
        if (started.compareAndSet(false, true)) {
            this.acceptThread = Thread.ofVirtual()
                    .name("tinydb-accept-" + port())
                    .start(this::acceptLoop);
        }
    }

    public String host() {
        return config.host();
    }

    public int port() {
        return serverSocket.getLocalPort();
    }

    public boolean isRunning() {
        return started.get() && !closed.get();
    }

    public int activeConnections() {
        return activeSockets.size();
    }

    private void acceptLoop() {
        while (!closed.get()) {
            Socket socket;
            try {
                socket = serverSocket.accept();
            } catch (SocketException e) {
                if (closed.get()) {
                    return;
                }
                continue;
            } catch (IOException e) {
                if (closed.get()) {
                    return;
                }
                continue;
            }

            if (!connectionLimiter.tryAcquire()) {
                rejectOverloadedClient(socket);
                continue;
            }

            if (closed.get()) {
                connectionLimiter.release();
                closeQuietly(socket);
                return;
            }

            long sessionId = sessionIds.getAndIncrement();
            activeSockets.add(socket);
            try {
                sessionExecutor.execute(() -> handleClient(sessionId, socket));
            } catch (RuntimeException e) {
                activeSockets.remove(socket);
                connectionLimiter.release();
                closeQuietly(socket);
            }
        }
    }

    private void handleClient(long sessionId, Socket socket) {
        try {
            socket.setTcpNoDelay(true);
            if (config.socketTimeoutMillis() > 0) {
                socket.setSoTimeout(config.socketTimeoutMillis());
            }

            InputStream in = new BufferedInputStream(socket.getInputStream(), 8192);
            OutputStream out = new BufferedOutputStream(socket.getOutputStream(), 8192);

            while (!closed.get()) {
                Frame frame;
                try {
                    frame = FrameCodec.readFrameOrEof(in);
                } catch (ProtocolException e) {
                    sendBestEffortError(out, ErrorCodes.INVALID_ARGUMENT, e.getMessage());
                    break;
                }
                if (frame == null) {
                    break;
                }

                ProtocolMessage.Request request;
                try {
                    request = ProtocolCodec.decodeRequest(frame);
                } catch (ProtocolException e) {
                    sendBestEffortError(out, ErrorCodes.INVALID_ARGUMENT, e.getMessage());
                    break;
                }

                if (request instanceof ProtocolMessage.CloseRequest) {
                    coordinator.releaseSession(sessionId);
                    sendResponse(out, new ProtocolMessage.UpdateOkResponse(0L, "Session closed", 0.0));
                    break;
                }

                ProtocolMessage.Response response = switch (request) {
                    case ProtocolMessage.PingRequest _ -> ProtocolMessage.PongResponse.INSTANCE;
                    case ProtocolMessage.QueryRequest q -> coordinator.execute(sessionId, q.sql());
                    case ProtocolMessage.CheckpointRequest _ -> coordinator.checkpoint(sessionId);
                    case ProtocolMessage.CloseRequest _ ->
                            new ProtocolMessage.UpdateOkResponse(0L, "Session closed", 0.0);
                };

                sendResponse(out, response);
            }
        } catch (IOException ignored) {
            // Normal disconnect, socket timeout, or abrupt client close.
        } finally {
            coordinator.releaseSession(sessionId);
            activeSockets.remove(socket);
            closeQuietly(socket);
            connectionLimiter.release();
        }
    }

    private static void sendResponse(OutputStream out, ProtocolMessage.Response response) throws IOException {
        Frame responseFrame = ProtocolCodec.encode(response);
        FrameCodec.writeFrame(out, responseFrame);
    }

    private static void sendBestEffortError(OutputStream out, int code, String message) {
        try {
            Frame errFrame = ProtocolCodec.encode(new ProtocolMessage.ErrorResponse(code, message));
            FrameCodec.writeFrame(out, errFrame);
        } catch (IOException ignored) {
            // Connection may already be broken.
        }
    }

    private static void rejectOverloadedClient(Socket socket) {
        try (socket) {
            socket.setSoTimeout(1_000);
            sendBestEffortError(
                    socket.getOutputStream(),
                    ErrorCodes.IO_ERROR,
                    "Maximum concurrent connections exceeded");
        } catch (IOException ignored) {
            // Best-effort rejection.
        }
    }

    private static void closeQuietly(Socket socket) {
        try {
            socket.close();
        } catch (IOException ignored) {
            // Ignore close errors.
        }
    }

    @Override
    public void close() {
        if (!closed.compareAndSet(false, true)) {
            return;
        }

        try {
            serverSocket.close();
        } catch (IOException ignored) {
            // Stop accepting new sockets.
        }

        for (Socket socket : activeSockets) {
            closeQuietly(socket);
        }

        Thread acceptor = this.acceptThread;
        if (acceptor != null) {
            try {
                acceptor.join(2_000L);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }

        sessionExecutor.shutdownNow();
        try {
            sessionExecutor.awaitTermination(5, TimeUnit.SECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }

        coordinator.shutdown();
    }
}
