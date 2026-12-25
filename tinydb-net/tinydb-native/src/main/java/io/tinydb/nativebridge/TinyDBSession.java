package io.tinydb.nativebridge;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.nio.charset.StandardCharsets;
import java.util.Objects;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.locks.ReentrantLock;

/**
 * Independent, thread-safe MVCC session bound to a {@link TinyDBEngine}.
 *
 * <p>Each session owns its own fair {@link ReentrantLock}, allowing multiple sessions to execute
 * concurrently in parallel across virtual threads without serializing behind a global engine lock.
 * Closing a session automatically aborts any uncommitted transaction.
 */
public final class TinyDBSession implements AutoCloseable {

    private final NativeBindings bindings;
    private final ReentrantLock lock = new ReentrantLock(true);
    private final AtomicBoolean closed = new AtomicBoolean(false);
    private MemorySegment sessionHandle;

    TinyDBSession(NativeBindings bindings, MemorySegment sessionHandle) {
        this.bindings = Objects.requireNonNull(bindings, "bindings must not be null");
        this.sessionHandle = Objects.requireNonNull(sessionHandle, "sessionHandle must not be null");
    }

    private static void requireNoNul(String value, String fieldName) {
        if (value.indexOf('\0') >= 0) {
            throw new IllegalArgumentException(fieldName + " must not contain NUL characters");
        }
    }

    public QueryResponse execute(String sql) {
        Objects.requireNonNull(sql, "sql must not be null");
        requireNoNul(sql, "sql");
        ensureOpenFastPath();

        lock.lock();
        try {
            ensureOpenLocked();
            try (Arena callArena = Arena.ofConfined()) {
                MemorySegment sqlSeg = callArena.allocateFrom(sql, StandardCharsets.UTF_8);
                MemorySegment resultPtr = bindings.sessionExec(sessionHandle, sqlSeg);
                if (resultPtr.equals(MemorySegment.NULL)) {
                    throw new TinyDBNativeException(2, "Native session returned NULL result (out of memory)");
                }
                try {
                    return TinyDBEngine.materializeResult(resultPtr);
                } finally {
                    bindings.freeResult(resultPtr);
                }
            }
        } finally {
            lock.unlock();
        }
    }

    public boolean inTransaction() {
        ensureOpenFastPath();

        lock.lock();
        try {
            ensureOpenLocked();
            return bindings.sessionInTransaction(sessionHandle);
        } finally {
            lock.unlock();
        }
    }

    public void upsertUser(String username, String password, String role, String allowedTablesCsv) {
        Objects.requireNonNull(username, "username must not be null");
        Objects.requireNonNull(password, "password must not be null");
        Objects.requireNonNull(role, "role must not be null");
        ensureOpenFastPath();

        lock.lock();
        try {
            ensureOpenLocked();
            try (Arena callArena = Arena.ofConfined()) {
                MemorySegment userSeg = callArena.allocateFrom(username, StandardCharsets.UTF_8);
                MemorySegment passSeg = callArena.allocateFrom(password, StandardCharsets.UTF_8);
                MemorySegment roleSeg = callArena.allocateFrom(role, StandardCharsets.UTF_8);
                MemorySegment tablesSeg = (allowedTablesCsv == null || allowedTablesCsv.isBlank())
                        ? MemorySegment.NULL
                        : callArena.allocateFrom(allowedTablesCsv, StandardCharsets.UTF_8);
                MemorySegment outErr = callArena.allocate(ValueLayout.ADDRESS);
                outErr.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);

                int rc = bindings.sessionUpsertUser(sessionHandle, userSeg, passSeg, roleSeg, tablesSeg, outErr);
                MemorySegment errPtr = outErr.get(ValueLayout.ADDRESS, 0);
                try {
                    if (rc != 0) {
                        String errMsg = errPtr.equals(MemorySegment.NULL)
                                ? "Failed to create database user (status=" + rc + ")"
                                : NativeBindings.readCString(errPtr);
                        throw new TinyDBNativeException(rc - 1, errMsg);
                    }
                } finally {
                    bindings.freeString(errPtr);
                }
            }
        } finally {
            lock.unlock();
        }
    }

    public String authenticate(String username, String password) {
        Objects.requireNonNull(username, "username must not be null");
        Objects.requireNonNull(password, "password must not be null");
        ensureOpenFastPath();

        lock.lock();
        try {
            ensureOpenLocked();
            try (Arena callArena = Arena.ofConfined()) {
                MemorySegment userSeg = callArena.allocateFrom(username, StandardCharsets.UTF_8);
                MemorySegment passSeg = callArena.allocateFrom(password, StandardCharsets.UTF_8);
                MemorySegment outRole = callArena.allocate(ValueLayout.ADDRESS);
                MemorySegment outErr = callArena.allocate(ValueLayout.ADDRESS);
                outRole.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);
                outErr.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);

                int rc = bindings.sessionAuthenticate(sessionHandle, userSeg, passSeg, outRole, outErr);
                MemorySegment rolePtr = outRole.get(ValueLayout.ADDRESS, 0);
                MemorySegment errPtr = outErr.get(ValueLayout.ADDRESS, 0);
                try {
                    if (rc != 0) {
                        String errMsg = errPtr.equals(MemorySegment.NULL)
                                ? "Invalid database username or password (status=" + rc + ")"
                                : NativeBindings.readCString(errPtr);
                        throw new TinyDBNativeException(rc - 1, errMsg);
                    }
                    return rolePtr.equals(MemorySegment.NULL) ? "viewer" : NativeBindings.readCString(rolePtr);
                } finally {
                    bindings.freeString(rolePtr);
                    bindings.freeString(errPtr);
                }
            }
        } finally {
            lock.unlock();
        }
    }

    public void setParentPrincipal(String username, String role) {
        Objects.requireNonNull(username, "username must not be null");
        Objects.requireNonNull(role, "role must not be null");
        ensureOpenFastPath();

        lock.lock();
        try {
            ensureOpenLocked();
            try (Arena callArena = Arena.ofConfined()) {
                MemorySegment userSeg = callArena.allocateFrom(username, StandardCharsets.UTF_8);
                MemorySegment roleSeg = callArena.allocateFrom(role, StandardCharsets.UTF_8);
                MemorySegment outErr = callArena.allocate(ValueLayout.ADDRESS);
                outErr.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);

                int rc = bindings.sessionSetParentPrincipal(sessionHandle, userSeg, roleSeg, outErr);
                MemorySegment errPtr = outErr.get(ValueLayout.ADDRESS, 0);
                try {
                    if (rc != 0) {
                        String errMsg = errPtr.equals(MemorySegment.NULL)
                                ? "Failed to set parent principal (status=" + rc + ")"
                                : NativeBindings.readCString(errPtr);
                        throw new TinyDBNativeException(rc - 1, errMsg);
                    }
                } finally {
                    bindings.freeString(errPtr);
                }
            }
        } finally {
            lock.unlock();
        }
    }

    public String listUsersJson() {
        ensureOpenFastPath();

        lock.lock();
        try {
            ensureOpenLocked();
            try (Arena callArena = Arena.ofConfined()) {
                MemorySegment outJson = callArena.allocate(ValueLayout.ADDRESS);
                MemorySegment outErr = callArena.allocate(ValueLayout.ADDRESS);
                outJson.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);
                outErr.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);

                int rc = bindings.sessionListUsersJson(sessionHandle, outJson, outErr);
                MemorySegment jsonPtr = outJson.get(ValueLayout.ADDRESS, 0);
                MemorySegment errPtr = outErr.get(ValueLayout.ADDRESS, 0);
                try {
                    if (rc != 0) {
                        String errMsg = errPtr.equals(MemorySegment.NULL)
                                ? "Failed to list database users (status=" + rc + ")"
                                : NativeBindings.readCString(errPtr);
                        throw new TinyDBNativeException(rc - 1, errMsg);
                    }
                    return jsonPtr.equals(MemorySegment.NULL) ? "[]" : NativeBindings.readCString(jsonPtr);
                } finally {
                    bindings.freeString(jsonPtr);
                    bindings.freeString(errPtr);
                }
            }
        } finally {
            lock.unlock();
        }
    }

    public boolean isClosed() {
        return closed.get();
    }

    @Override
    public void close() {
        lock.lock();
        try {
            if (closed.compareAndSet(false, true)) {
                MemorySegment h = this.sessionHandle;
                this.sessionHandle = MemorySegment.NULL;
                bindings.sessionClose(h);
            }
        } finally {
            lock.unlock();
        }
    }

    private void ensureOpenFastPath() {
        if (closed.get()) {
            throw new IllegalStateException("TinyDBSession is closed");
        }
    }

    private void ensureOpenLocked() {
        if (closed.get() || sessionHandle == null || sessionHandle.equals(MemorySegment.NULL)) {
            throw new IllegalStateException("TinyDBSession is closed");
        }
    }
}
