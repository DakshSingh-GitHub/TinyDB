package io.tinydb.nativebridge;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.Objects;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.locks.ReentrantLock;

/**
 * Thread-safe, virtual-thread-friendly AutoCloseable wrapper around the native TinyDB engine.
 *
 * <p>All native FFM downcalls and {@link #close()} are serialized by a fair Java
 * {@link ReentrantLock} before crossing into native code, preventing carrier thread pinning
 * on the internal C++ mutex and preventing use-after-free during concurrent close.
 */
public final class TinyDBEngine implements AutoCloseable {

    private final NativeBindings bindings;
    private final ReentrantLock lock = new ReentrantLock(true);
    private final AtomicBoolean closed = new AtomicBoolean(false);
    private MemorySegment handle;

    private TinyDBEngine(NativeBindings bindings, MemorySegment handle) {
        this.bindings = bindings;
        this.handle = handle;
    }

    public static TinyDBEngine open(Path dbPath) {
        return open(dbPath, NativeBindings.resolveDefaultLibraryPath(), null);
    }

    public static TinyDBEngine open(Path dbPath, String encryptionKey) {
        return open(dbPath, NativeBindings.resolveDefaultLibraryPath(), encryptionKey);
    }

    public static TinyDBEngine open(Path dbPath, Path libraryPath) {
        return open(dbPath, libraryPath, null);
    }

    public static TinyDBEngine open(Path dbPath, Path libraryPath, String encryptionKey) {
        Objects.requireNonNull(dbPath, "dbPath must not be null");
        Objects.requireNonNull(libraryPath, "libraryPath must not be null");

        NativeBindings bindings = NativeBindings.load(libraryPath);
        try (Arena callArena = Arena.ofConfined()) {
            MemorySegment pathSeg = callArena.allocateFrom(
                    dbPath.toAbsolutePath().normalize().toString(), StandardCharsets.UTF_8);
            MemorySegment outHandle = callArena.allocate(ValueLayout.ADDRESS);
            MemorySegment outErr = callArena.allocate(ValueLayout.ADDRESS);
            outHandle.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);
            outErr.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);

            int rc;
            if (encryptionKey != null && !encryptionKey.isEmpty()) {
                MemorySegment keySeg = callArena.allocateFrom(encryptionKey, StandardCharsets.UTF_8);
                rc = bindings.openEncrypted(pathSeg, keySeg, outHandle, outErr);
            } else {
                rc = bindings.open(pathSeg, outHandle, outErr);
            }
            MemorySegment errPtr = outErr.get(ValueLayout.ADDRESS, 0);
            try {
                if (rc != 0) {
                    String errMsg = errPtr.equals(MemorySegment.NULL)
                            ? "Failed to open TinyDB database (status=" + rc + ")"
                            : NativeBindings.readCString(errPtr);
                    throw new TinyDBNativeException(rc - 1, errMsg);
                }
            } finally {
                bindings.freeString(errPtr);
            }

            MemorySegment nativeHandle = outHandle.get(ValueLayout.ADDRESS, 0);
            if (nativeHandle.equals(MemorySegment.NULL)) {
                throw new TinyDBNativeException(-1, "tinydb_open returned NULL handle");
            }
            return new TinyDBEngine(bindings, nativeHandle);
        }
    }

    public int abiVersion() {
        return bindings.abiVersion();
    }

    /**
     * Opens an independent MVCC session on this engine.
     * Each session has its own lock and can execute concurrently with other sessions.
     */
    public TinyDBSession openSession() {
        ensureOpenFastPath();

        lock.lock();
        try {
            ensureOpenLocked();
            try (Arena callArena = Arena.ofConfined()) {
                MemorySegment outSession = callArena.allocate(ValueLayout.ADDRESS);
                MemorySegment outErr = callArena.allocate(ValueLayout.ADDRESS);
                outSession.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);
                outErr.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);

                int rc = bindings.sessionOpen(handle, outSession, outErr);
                MemorySegment errPtr = outErr.get(ValueLayout.ADDRESS, 0);
                try {
                    if (rc != 0) {
                        String errMsg = errPtr.equals(MemorySegment.NULL)
                                ? "Failed to open TinyDB session (status=" + rc + ")"
                                : NativeBindings.readCString(errPtr);
                        throw new TinyDBNativeException(rc - 1, errMsg);
                    }
                } finally {
                    bindings.freeString(errPtr);
                }

                MemorySegment sessionHandle = outSession.get(ValueLayout.ADDRESS, 0);
                if (sessionHandle.equals(MemorySegment.NULL)) {
                    throw new TinyDBNativeException(-1, "tinydb_session_open returned NULL handle");
                }
                return new TinyDBSession(bindings, sessionHandle);
            }
        } finally {
            lock.unlock();
        }
    }

    public QueryResponse execute(String sql) {
        Objects.requireNonNull(sql, "sql must not be null");
        ensureOpenFastPath();

        lock.lock();
        try {
            ensureOpenLocked();
            try (Arena callArena = Arena.ofConfined()) {
                MemorySegment sqlSeg = callArena.allocateFrom(sql, StandardCharsets.UTF_8);
                MemorySegment resultPtr = bindings.exec(handle, sqlSeg);
                if (resultPtr.equals(MemorySegment.NULL)) {
                    throw new TinyDBNativeException(2, "Native engine returned NULL result (out of memory)");
                }
                try {
                    return materializeResult(resultPtr);
                } finally {
                    bindings.freeResult(resultPtr);
                }
            }
        } finally {
            lock.unlock();
        }
    }

    public void checkpoint() {
        ensureOpenFastPath();

        lock.lock();
        try {
            ensureOpenLocked();
            try (Arena callArena = Arena.ofConfined()) {
                MemorySegment outErr = callArena.allocate(ValueLayout.ADDRESS);
                outErr.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);

                int rc = bindings.checkpoint(handle, outErr);
                MemorySegment errPtr = outErr.get(ValueLayout.ADDRESS, 0);
                try {
                    if (rc != 0) {
                        String errMsg = errPtr.equals(MemorySegment.NULL)
                                ? "Checkpoint failed (status=" + rc + ")"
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

    public boolean inTransaction() {
        ensureOpenFastPath();

        lock.lock();
        try {
            ensureOpenLocked();
            return bindings.inTransaction(handle);
        } finally {
            lock.unlock();
        }
    }

    /**
     * Returns the catalog schema serialized as JSON (tables, columns, indexes, views).
     */
    public String schemaJson() {
        ensureOpenFastPath();
        if (!bindings.hasSchemaJson()) {
            return "{\"tables\":[],\"indexes\":[],\"views\":[]}";
        }

        lock.lock();
        try {
            ensureOpenLocked();
            try (Arena callArena = Arena.ofConfined()) {
                MemorySegment outJson = callArena.allocate(ValueLayout.ADDRESS);
                MemorySegment outErr = callArena.allocate(ValueLayout.ADDRESS);
                outJson.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);
                outErr.set(ValueLayout.ADDRESS, 0, MemorySegment.NULL);

                int rc = bindings.schemaJson(handle, outJson, outErr);
                MemorySegment jsonPtr = outJson.get(ValueLayout.ADDRESS, 0);
                MemorySegment errPtr = outErr.get(ValueLayout.ADDRESS, 0);
                try {
                    if (rc != 0) {
                        String errMsg = errPtr.equals(MemorySegment.NULL)
                                ? "Schema inspection failed (status=" + rc + ")"
                                : NativeBindings.readCString(errPtr);
                        throw new TinyDBNativeException(rc - 1, errMsg);
                    }
                    return jsonPtr.equals(MemorySegment.NULL)
                            ? "{\"tables\":[],\"indexes\":[],\"views\":[]}"
                            : NativeBindings.readCString(jsonPtr);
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
                MemorySegment h = this.handle;
                this.handle = MemorySegment.NULL;
                bindings.close(h);
            }
        } finally {
            lock.unlock();
        }
    }

    private void ensureOpenFastPath() {
        if (closed.get()) {
            throw new IllegalStateException("TinyDBEngine is closed");
        }
    }

    private void ensureOpenLocked() {
        if (closed.get() || handle == null || handle.equals(MemorySegment.NULL)) {
            throw new IllegalStateException("TinyDBEngine is closed");
        }
    }

    static QueryResponse materializeResult(MemorySegment resultPtr) {
        MemorySegment resSeg = NativeBindings.reinterpret(resultPtr, NativeBindings.RESULT_LAYOUT.byteSize());

        boolean ok = ((int) NativeBindings.RESULT_OK.get(resSeg, 0L)) != 0;
        int errorCode = (int) NativeBindings.RESULT_ERROR_CODE.get(resSeg, 0L);
        String message = NativeBindings.readCString((MemorySegment) NativeBindings.RESULT_MESSAGE.get(resSeg, 0L));
        long affectedRows = (long) NativeBindings.RESULT_AFFECTED_ROWS.get(resSeg, 0L);
        double elapsedMs = (double) NativeBindings.RESULT_ELAPSED_MS.get(resSeg, 0L);
        boolean usedIndex = ((byte) NativeBindings.RESULT_USED_INDEX.get(resSeg, 0L)) != 0;

        long numColsLong = (long) NativeBindings.RESULT_NUM_COLS.get(resSeg, 0L);
        long numRowsLong = (long) NativeBindings.RESULT_NUM_ROWS.get(resSeg, 0L);
        if (numColsLong < 0 || numColsLong > Integer.MAX_VALUE
                || numRowsLong < 0 || numRowsLong > Integer.MAX_VALUE) {
            throw new IllegalStateException(
                    "Invalid native result dimensions: rows=" + numRowsLong + ", cols=" + numColsLong);
        }
        int numCols = (int) numColsLong;
        int numRows = (int) numRowsLong;

        List<String> columns = List.of();
        if (numCols > 0) {
            MemorySegment colsPtr = (MemorySegment) NativeBindings.RESULT_COLUMNS.get(resSeg, 0L);
            if (colsPtr.equals(MemorySegment.NULL)) {
                throw new IllegalStateException("Native result has num_cols=" + numCols + " but NULL columns");
            }
            MemorySegment colsSeg = NativeBindings.reinterpret(
                    colsPtr, Math.multiplyExact(numColsLong, ValueLayout.ADDRESS.byteSize()));
            List<String> colList = new ArrayList<>(numCols);
            for (int c = 0; c < numCols; c++) {
                MemorySegment namePtr = colsSeg.getAtIndex(ValueLayout.ADDRESS, c);
                colList.add(NativeBindings.readCString(namePtr));
            }
            columns = colList;
        }

        List<List<CellValue>> rows = List.of();
        if (numRows > 0 && numCols > 0) {
            MemorySegment cellsPtr = (MemorySegment) NativeBindings.RESULT_CELLS.get(resSeg, 0L);
            if (cellsPtr.equals(MemorySegment.NULL)) {
                throw new IllegalStateException("Native result has rows but NULL cells");
            }
            long totalCells = Math.multiplyExact(numRowsLong, numColsLong);
            long cellSize = NativeBindings.CELL_LAYOUT.byteSize();
            MemorySegment cellsSeg = NativeBindings.reinterpret(
                    cellsPtr, Math.multiplyExact(totalCells, cellSize));

            List<List<CellValue>> rowList = new ArrayList<>(numRows);
            for (int r = 0; r < numRows; r++) {
                List<CellValue> row = new ArrayList<>(numCols);
                long rowBase = Math.multiplyExact((long) r, numColsLong);
                for (int c = 0; c < numCols; c++) {
                    long cellOffset = Math.multiplyExact(rowBase + c, cellSize);
                    row.add(readCell(cellsSeg, cellOffset));
                }
                rowList.add(row);
            }
            rows = rowList;
        }

        return new QueryResponse(ok, errorCode, message, columns, rows, affectedRows, usedIndex, elapsedMs);
    }

    private static CellValue readCell(MemorySegment cellsSeg, long offset) {
        int type = Byte.toUnsignedInt((byte) NativeBindings.CELL_TYPE.get(cellsSeg, offset));
        return switch (type) {
            case CellValue.TYPE_NULL -> CellValue.NullVal.INSTANCE;
            case CellValue.TYPE_INT64 -> new CellValue.IntVal(
                    (long) NativeBindings.CELL_INT_VAL.get(cellsSeg, offset));
            case CellValue.TYPE_DOUBLE -> new CellValue.DoubleVal(
                    (double) NativeBindings.CELL_DOUBLE_VAL.get(cellsSeg, offset));
            case CellValue.TYPE_VARCHAR -> {
                MemorySegment strPtr = (MemorySegment) NativeBindings.CELL_STR_VAL.get(cellsSeg, offset);
                long strLen = (long) NativeBindings.CELL_STR_LEN.get(cellsSeg, offset);
                yield new CellValue.StringVal(NativeBindings.readSizedUtf8String(strPtr, strLen));
            }
            case CellValue.TYPE_BOOL -> new CellValue.BoolVal(
                    ((byte) NativeBindings.CELL_BOOL_VAL.get(cellsSeg, offset)) != 0);
            case CellValue.TYPE_BLOB -> {
                MemorySegment strPtr = (MemorySegment) NativeBindings.CELL_STR_VAL.get(cellsSeg, offset);
                long strLen = (long) NativeBindings.CELL_STR_LEN.get(cellsSeg, offset);
                yield new CellValue.BlobVal(NativeBindings.readSizedBytes(strPtr, strLen));
            }
            case CellValue.TYPE_TIMESTAMP -> new CellValue.TimestampVal(
                    (long) NativeBindings.CELL_INT_VAL.get(cellsSeg, offset));
            case CellValue.TYPE_DATE -> new CellValue.DateVal(
                    (int) (long) NativeBindings.CELL_INT_VAL.get(cellsSeg, offset));
            case CellValue.TYPE_JSON -> {
                MemorySegment strPtr = (MemorySegment) NativeBindings.CELL_STR_VAL.get(cellsSeg, offset);
                long strLen = (long) NativeBindings.CELL_STR_LEN.get(cellsSeg, offset);
                yield new CellValue.JsonVal(NativeBindings.readSizedUtf8String(strPtr, strLen));
            }
            case CellValue.TYPE_NUMERIC -> {
                MemorySegment strPtr = (MemorySegment) NativeBindings.CELL_STR_VAL.get(cellsSeg, offset);
                long strLen = (long) NativeBindings.CELL_STR_LEN.get(cellsSeg, offset);
                yield new CellValue.NumericVal(NativeBindings.readSizedUtf8String(strPtr, strLen));
            }
            case CellValue.TYPE_UUID -> {
                MemorySegment strPtr = (MemorySegment) NativeBindings.CELL_STR_VAL.get(cellsSeg, offset);
                long strLen = (long) NativeBindings.CELL_STR_LEN.get(cellsSeg, offset);
                yield new CellValue.UuidVal(NativeBindings.readSizedUtf8String(strPtr, strLen));
            }
            default -> throw new IllegalStateException("Unknown native cell DataType tag: " + type);
        };
    }
}
