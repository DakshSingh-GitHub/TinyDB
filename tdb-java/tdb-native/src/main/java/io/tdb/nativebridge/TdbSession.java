package io.tdb.nativebridge;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.nio.charset.StandardCharsets;
import java.util.List;
import java.util.Objects;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.locks.ReentrantLock;

/**
 * Independent, thread-safe MVCC session bound to a {@link TdbEngine}.
 *
 * <p>Each session owns its own fair {@link ReentrantLock}, allowing multiple sessions to execute
 * concurrently in parallel across virtual threads without serializing behind a global engine lock.
 * Closing a session automatically aborts any uncommitted transaction.
 */
public final class TdbSession implements AutoCloseable {

    private final NativeBindings bindings;
    private final ReentrantLock lock = new ReentrantLock(true);
    private final AtomicBoolean closed = new AtomicBoolean(false);
    private MemorySegment sessionHandle;

    TdbSession(NativeBindings bindings, MemorySegment sessionHandle) {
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
                    throw new TdbNativeException(2, "Native session returned NULL result (out of memory)");
                }
                try {
                    return TdbEngine.materializeResult(resultPtr);
                } finally {
                    bindings.freeResult(resultPtr);
                }
            }
        } finally {
            lock.unlock();
        }
    }

    public record PreparedStatementInfo(long stmtId, int paramCount) {
    }

    public PreparedStatementInfo prepare(String sql) {
        Objects.requireNonNull(sql, "sql must not be null");
        requireNoNul(sql, "sql");
        ensureOpenFastPath();

        lock.lock();
        try {
            ensureOpenLocked();
            try (Arena callArena = Arena.ofConfined()) {
                MemorySegment sqlSeg = callArena.allocateFrom(sql, StandardCharsets.UTF_8);
                MemorySegment outStmtId = callArena.allocate(ValueLayout.JAVA_LONG);
                MemorySegment outParamCount = callArena.allocate(ValueLayout.JAVA_INT);
                MemorySegment outErr = callArena.allocate(ValueLayout.ADDRESS);
                outStmtId.set(ValueLayout.JAVA_LONG, 0, 0L);
                outParamCount.set(ValueLayout.JAVA_INT, 0, 0);
                outErr.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);

                int rc = bindings.sessionPrepare(sessionHandle, sqlSeg, outStmtId, outParamCount, outErr);
                MemorySegment errPtr = outErr.get(ValueLayout.ADDRESS, 0);
                try {
                    if (rc != 0) {
                        String errMsg = errPtr.equals(MemorySegment.NULL)
                                ? "Failed to prepare SQL statement (status=" + rc + ")"
                                : NativeBindings.readCString(errPtr);
                        throw new TdbNativeException(rc - 1, errMsg);
                    }
                    return new PreparedStatementInfo(
                            outStmtId.get(ValueLayout.JAVA_LONG, 0),
                            outParamCount.get(ValueLayout.JAVA_INT, 0));
                } finally {
                    bindings.freeString(errPtr);
                }
            }
        } finally {
            lock.unlock();
        }
    }

    public QueryResponse executePrepared(long stmtId, List<CellValue> params) {
        Objects.requireNonNull(params, "params must not be null");
        ensureOpenFastPath();

        lock.lock();
        try {
            ensureOpenLocked();
            try (Arena callArena = Arena.ofConfined()) {
                MemorySegment paramsSeg = MemorySegment.NULL;
                if (!params.isEmpty()) {
                    long cellSize = NativeBindings.CELL_LAYOUT.byteSize();
                    paramsSeg = callArena.allocate(Math.multiplyExact(cellSize, params.size()), 8);
                    for (int i = 0; i < params.size(); i++) {
                        writeCell(callArena, paramsSeg, Math.multiplyExact((long) i, cellSize), params.get(i));
                    }
                }
                MemorySegment resultPtr = bindings.sessionExecPrepared(sessionHandle, stmtId, paramsSeg, params.size());
                if (resultPtr.equals(MemorySegment.NULL)) {
                    throw new TdbNativeException(2, "Native session returned NULL result (out of memory)");
                }
                try {
                    return TdbEngine.materializeResult(resultPtr);
                } finally {
                    bindings.freeResult(resultPtr);
                }
            }
        } finally {
            lock.unlock();
        }
    }

    public void closePrepared(long stmtId) {
        ensureOpenFastPath();

        lock.lock();
        try {
            ensureOpenLocked();
            try (Arena callArena = Arena.ofConfined()) {
                MemorySegment outErr = callArena.allocate(ValueLayout.ADDRESS);
                outErr.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);
                int rc = bindings.sessionClosePrepared(sessionHandle, stmtId, outErr);
                MemorySegment errPtr = outErr.get(ValueLayout.ADDRESS, 0);
                try {
                    if (rc != 0) {
                        String errMsg = errPtr.equals(MemorySegment.NULL)
                                ? "Failed to close prepared statement (status=" + rc + ")"
                                : NativeBindings.readCString(errPtr);
                        throw new TdbNativeException(rc - 1, errMsg);
                    }
                } finally {
                    bindings.freeString(errPtr);
                }
            }
        } finally {
            lock.unlock();
        }
    }

    public TdbCursor openCursor(String sql) {
        Objects.requireNonNull(sql, "sql must not be null");
        requireNoNul(sql, "sql");
        ensureOpenFastPath();

        lock.lock();
        try {
            ensureOpenLocked();
            try (Arena callArena = Arena.ofConfined()) {
                MemorySegment sqlSeg = callArena.allocateFrom(sql, StandardCharsets.UTF_8);
                MemorySegment outCursor = callArena.allocate(ValueLayout.ADDRESS);
                MemorySegment outErr = callArena.allocate(ValueLayout.ADDRESS);
                outCursor.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);
                outErr.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);
                int rc = bindings.cursorOpen(sessionHandle, sqlSeg, outCursor, outErr);
                MemorySegment errPtr = outErr.get(ValueLayout.ADDRESS, 0);
                try {
                    if (rc != 0) {
                        String errMsg = errPtr.equals(MemorySegment.NULL)
                                ? "Failed to open cursor (status=" + rc + ")"
                                : NativeBindings.readCString(errPtr);
                        throw new TdbNativeException(rc - 1, errMsg);
                    }
                    MemorySegment cursorPtr = outCursor.get(ValueLayout.ADDRESS, 0);
                    return new TdbCursor(bindings, cursorPtr);
                } finally {
                    bindings.freeString(errPtr);
                }
            }
        } finally {
            lock.unlock();
        }
    }

    public TdbCursor openCursorPrepared(long stmtId, List<CellValue> params) {
        Objects.requireNonNull(params, "params must not be null");
        ensureOpenFastPath();

        lock.lock();
        try {
            ensureOpenLocked();
            try (Arena callArena = Arena.ofConfined()) {
                MemorySegment paramsSeg = MemorySegment.NULL;
                if (!params.isEmpty()) {
                    long cellSize = NativeBindings.CELL_LAYOUT.byteSize();
                    paramsSeg = callArena.allocate(Math.multiplyExact(cellSize, params.size()), 8);
                    for (int i = 0; i < params.size(); i++) {
                        writeCell(callArena, paramsSeg, Math.multiplyExact((long) i, cellSize), params.get(i));
                    }
                }
                MemorySegment outCursor = callArena.allocate(ValueLayout.ADDRESS);
                MemorySegment outErr = callArena.allocate(ValueLayout.ADDRESS);
                outCursor.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);
                outErr.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);
                int rc = bindings.cursorOpenPrepared(
                        sessionHandle, stmtId, paramsSeg, params.size(), outCursor, outErr);
                MemorySegment errPtr = outErr.get(ValueLayout.ADDRESS, 0);
                try {
                    if (rc != 0) {
                        String errMsg = errPtr.equals(MemorySegment.NULL)
                                ? "Failed to open prepared cursor (status=" + rc + ")"
                                : NativeBindings.readCString(errPtr);
                        throw new TdbNativeException(rc - 1, errMsg);
                    }
                    MemorySegment cursorPtr = outCursor.get(ValueLayout.ADDRESS, 0);
                    return new TdbCursor(bindings, cursorPtr);
                } finally {
                    bindings.freeString(errPtr);
                }
            }
        } finally {
            lock.unlock();
        }
    }

    private static void writeCell(Arena arena, MemorySegment cellsSeg, long offset, CellValue val) {
        switch (val) {
            case CellValue.NullVal _ -> NativeBindings.CELL_TYPE.set(cellsSeg, offset, (byte) CellValue.TYPE_NULL);
            case CellValue.IntVal iv -> {
                NativeBindings.CELL_TYPE.set(cellsSeg, offset, (byte) CellValue.TYPE_INT64);
                NativeBindings.CELL_INT_VAL.set(cellsSeg, offset, iv.value());
            }
            case CellValue.DoubleVal dv -> {
                NativeBindings.CELL_TYPE.set(cellsSeg, offset, (byte) CellValue.TYPE_DOUBLE);
                NativeBindings.CELL_DOUBLE_VAL.set(cellsSeg, offset, dv.value());
            }
            case CellValue.StringVal sv -> {
                byte[] utf8 = sv.value().getBytes(StandardCharsets.UTF_8);
                MemorySegment buf = arena.allocate(utf8.length + 1L, 1);
                if (utf8.length > 0) {
                    MemorySegment.copy(utf8, 0, buf, ValueLayout.JAVA_BYTE, 0, utf8.length);
                }
                buf.set(ValueLayout.JAVA_BYTE, utf8.length, (byte) 0);
                NativeBindings.CELL_TYPE.set(cellsSeg, offset, (byte) CellValue.TYPE_VARCHAR);
                NativeBindings.CELL_STR_VAL.set(cellsSeg, offset, buf);
                NativeBindings.CELL_STR_LEN.set(cellsSeg, offset, (long) utf8.length);
            }
            case CellValue.BoolVal bv -> {
                NativeBindings.CELL_TYPE.set(cellsSeg, offset, (byte) CellValue.TYPE_BOOL);
                NativeBindings.CELL_BOOL_VAL.set(cellsSeg, offset, (byte) (bv.value() ? 1 : 0));
            }
            case CellValue.BlobVal bl -> {
                byte[] raw = bl.value();
                MemorySegment buf = arena.allocate(raw.length + 1L, 1);
                if (raw.length > 0) {
                    MemorySegment.copy(raw, 0, buf, ValueLayout.JAVA_BYTE, 0, raw.length);
                }
                buf.set(ValueLayout.JAVA_BYTE, raw.length, (byte) 0);
                NativeBindings.CELL_TYPE.set(cellsSeg, offset, (byte) CellValue.TYPE_BLOB);
                NativeBindings.CELL_STR_VAL.set(cellsSeg, offset, buf);
                NativeBindings.CELL_STR_LEN.set(cellsSeg, offset, (long) raw.length);
            }
            case CellValue.TimestampVal ts -> {
                NativeBindings.CELL_TYPE.set(cellsSeg, offset, (byte) CellValue.TYPE_TIMESTAMP);
                NativeBindings.CELL_INT_VAL.set(cellsSeg, offset, ts.microsSinceEpoch());
            }
            case CellValue.DateVal dt -> {
                NativeBindings.CELL_TYPE.set(cellsSeg, offset, (byte) CellValue.TYPE_DATE);
                NativeBindings.CELL_INT_VAL.set(cellsSeg, offset, (long) dt.daysSinceEpoch());
            }
            case CellValue.JsonVal jv -> {
                byte[] utf8 = jv.value().getBytes(StandardCharsets.UTF_8);
                MemorySegment buf = arena.allocate(utf8.length + 1L, 1);
                if (utf8.length > 0) {
                    MemorySegment.copy(utf8, 0, buf, ValueLayout.JAVA_BYTE, 0, utf8.length);
                }
                buf.set(ValueLayout.JAVA_BYTE, utf8.length, (byte) 0);
                NativeBindings.CELL_TYPE.set(cellsSeg, offset, (byte) CellValue.TYPE_JSON);
                NativeBindings.CELL_STR_VAL.set(cellsSeg, offset, buf);
                NativeBindings.CELL_STR_LEN.set(cellsSeg, offset, (long) utf8.length);
            }
            case CellValue.NumericVal nv -> {
                byte[] utf8 = nv.value().getBytes(StandardCharsets.UTF_8);
                MemorySegment buf = arena.allocate(utf8.length + 1L, 1);
                if (utf8.length > 0) {
                    MemorySegment.copy(utf8, 0, buf, ValueLayout.JAVA_BYTE, 0, utf8.length);
                }
                buf.set(ValueLayout.JAVA_BYTE, utf8.length, (byte) 0);
                NativeBindings.CELL_TYPE.set(cellsSeg, offset, (byte) CellValue.TYPE_NUMERIC);
                NativeBindings.CELL_STR_VAL.set(cellsSeg, offset, buf);
                NativeBindings.CELL_STR_LEN.set(cellsSeg, offset, (long) utf8.length);
            }
            case CellValue.UuidVal uv -> {
                byte[] utf8 = uv.value().getBytes(StandardCharsets.UTF_8);
                MemorySegment buf = arena.allocate(utf8.length + 1L, 1);
                if (utf8.length > 0) {
                    MemorySegment.copy(utf8, 0, buf, ValueLayout.JAVA_BYTE, 0, utf8.length);
                }
                buf.set(ValueLayout.JAVA_BYTE, utf8.length, (byte) 0);
                NativeBindings.CELL_TYPE.set(cellsSeg, offset, (byte) CellValue.TYPE_UUID);
                NativeBindings.CELL_STR_VAL.set(cellsSeg, offset, buf);
                NativeBindings.CELL_STR_LEN.set(cellsSeg, offset, (long) utf8.length);
            }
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
                        throw new TdbNativeException(rc - 1, errMsg);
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
                        throw new TdbNativeException(rc - 1, errMsg);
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
                        throw new TdbNativeException(rc - 1, errMsg);
                    }
                } finally {
                    bindings.freeString(errPtr);
                }
            }
        } finally {
            lock.unlock();
        }
    }

    public void setScopedPrincipal(String username, String role, String allowedTablesCsv) {
        Objects.requireNonNull(username, "username must not be null");
        Objects.requireNonNull(role, "role must not be null");
        ensureOpenFastPath();

        lock.lock();
        try {
            ensureOpenLocked();
            try (Arena callArena = Arena.ofConfined()) {
                MemorySegment userSeg = callArena.allocateFrom(username, StandardCharsets.UTF_8);
                MemorySegment roleSeg = callArena.allocateFrom(role, StandardCharsets.UTF_8);
                MemorySegment tablesSeg = (allowedTablesCsv == null || allowedTablesCsv.isBlank())
                        ? MemorySegment.NULL
                        : callArena.allocateFrom(allowedTablesCsv, StandardCharsets.UTF_8);
                MemorySegment outErr = callArena.allocate(ValueLayout.ADDRESS);
                outErr.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);

                int rc = bindings.sessionSetScopedPrincipal(
                        sessionHandle, userSeg, roleSeg, tablesSeg, outErr);
                MemorySegment errPtr = outErr.get(ValueLayout.ADDRESS, 0);
                try {
                    if (rc != 0) {
                        String errMsg = errPtr.equals(MemorySegment.NULL)
                                ? "Failed to set scoped principal (status=" + rc + ")"
                                : NativeBindings.readCString(errPtr);
                        throw new TdbNativeException(rc - 1, errMsg);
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
                        throw new TdbNativeException(rc - 1, errMsg);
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
            throw new IllegalStateException("TdbSession is closed");
        }
    }

    private void ensureOpenLocked() {
        if (closed.get() || sessionHandle == null || sessionHandle.equals(MemorySegment.NULL)) {
            throw new IllegalStateException("TdbSession is closed");
        }
    }
}
