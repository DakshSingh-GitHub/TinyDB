package io.tdb.nativebridge;

import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemoryLayout;
import java.lang.foreign.MemoryLayout.PathElement;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.StructLayout;
import java.lang.foreign.SymbolLookup;
import java.lang.foreign.ValueLayout;
import java.lang.invoke.MethodHandle;
import java.lang.invoke.VarHandle;
import java.net.URISyntaxException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.CodeSource;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Objects;
import java.util.concurrent.ConcurrentHashMap;

/**
 * Foreign Function and Memory (FFM) bindings for libtdb.
 */
final class NativeBindings {

    static final int EXPECTED_ABI_VERSION = 5;

    static final StructLayout CELL_LAYOUT = MemoryLayout.structLayout(
            ValueLayout.JAVA_LONG.withName("int_val"),
            ValueLayout.JAVA_DOUBLE.withName("double_val"),
            ValueLayout.ADDRESS.withName("str_val"),
            ValueLayout.JAVA_LONG.withName("str_len"),
            ValueLayout.JAVA_BYTE.withName("type"),
            ValueLayout.JAVA_BYTE.withName("bool_val"),
            MemoryLayout.paddingLayout(6)
    );

    static final StructLayout RESULT_LAYOUT = MemoryLayout.structLayout(
            ValueLayout.ADDRESS.withName("message"),
            ValueLayout.ADDRESS.withName("columns"),
            ValueLayout.ADDRESS.withName("cells"),
            ValueLayout.JAVA_LONG.withName("affected_rows"),
            ValueLayout.JAVA_DOUBLE.withName("elapsed_ms"),
            ValueLayout.JAVA_LONG.withName("num_cols"),
            ValueLayout.JAVA_LONG.withName("num_rows"),
            ValueLayout.JAVA_INT.withName("ok"),
            ValueLayout.JAVA_INT.withName("error_code"),
            ValueLayout.JAVA_BYTE.withName("used_index"),
            MemoryLayout.paddingLayout(7)
    );

    static final VarHandle CELL_INT_VAL = CELL_LAYOUT.varHandle(PathElement.groupElement("int_val"));
    static final VarHandle CELL_DOUBLE_VAL = CELL_LAYOUT.varHandle(PathElement.groupElement("double_val"));
    static final VarHandle CELL_STR_VAL = CELL_LAYOUT.varHandle(PathElement.groupElement("str_val"));
    static final VarHandle CELL_STR_LEN = CELL_LAYOUT.varHandle(PathElement.groupElement("str_len"));
    static final VarHandle CELL_TYPE = CELL_LAYOUT.varHandle(PathElement.groupElement("type"));
    static final VarHandle CELL_BOOL_VAL = CELL_LAYOUT.varHandle(PathElement.groupElement("bool_val"));

    static final VarHandle RESULT_MESSAGE = RESULT_LAYOUT.varHandle(PathElement.groupElement("message"));
    static final VarHandle RESULT_COLUMNS = RESULT_LAYOUT.varHandle(PathElement.groupElement("columns"));
    static final VarHandle RESULT_CELLS = RESULT_LAYOUT.varHandle(PathElement.groupElement("cells"));
    static final VarHandle RESULT_AFFECTED_ROWS = RESULT_LAYOUT.varHandle(PathElement.groupElement("affected_rows"));
    static final VarHandle RESULT_ELAPSED_MS = RESULT_LAYOUT.varHandle(PathElement.groupElement("elapsed_ms"));
    static final VarHandle RESULT_NUM_COLS = RESULT_LAYOUT.varHandle(PathElement.groupElement("num_cols"));
    static final VarHandle RESULT_NUM_ROWS = RESULT_LAYOUT.varHandle(PathElement.groupElement("num_rows"));
    static final VarHandle RESULT_OK = RESULT_LAYOUT.varHandle(PathElement.groupElement("ok"));
    static final VarHandle RESULT_ERROR_CODE = RESULT_LAYOUT.varHandle(PathElement.groupElement("error_code"));
    static final VarHandle RESULT_USED_INDEX = RESULT_LAYOUT.varHandle(PathElement.groupElement("used_index"));

    static {
        if (CELL_LAYOUT.byteSize() != 40L) {
            throw new ExceptionInInitializerError("Unexpected CELL_LAYOUT size: " + CELL_LAYOUT.byteSize());
        }
        if (RESULT_LAYOUT.byteSize() != 72L) {
            throw new ExceptionInInitializerError("Unexpected RESULT_LAYOUT size: " + RESULT_LAYOUT.byteSize());
        }
    }

    private static final Map<Path, NativeBindings> CACHE = new ConcurrentHashMap<>();

    private final MethodHandle abiVersionHandle;
    private final MethodHandle openHandle;
    private final MethodHandle openEncryptedHandle;
    private final MethodHandle execHandle;
    private final MethodHandle checkpointHandle;
    private final MethodHandle inTransactionHandle;
    private final MethodHandle freeResultHandle;
    private final MethodHandle freeStringHandle;
    private final MethodHandle closeHandle;
    private final MethodHandle sessionOpenHandle;
    private final MethodHandle sessionExecHandle;
    private final MethodHandle sessionInTransactionHandle;
    private final MethodHandle sessionCloseHandle;
    private final MethodHandle schemaJsonHandle;
    private final MethodHandle sessionUpsertUserHandle;
    private final MethodHandle sessionAuthenticateHandle;
    private final MethodHandle sessionSetParentPrincipalHandle;
    private final MethodHandle sessionSetScopedPrincipalHandle;
    private final MethodHandle sessionListUsersJsonHandle;
    private final MethodHandle sessionPrepareHandle;
    private final MethodHandle sessionExecPreparedHandle;
    private final MethodHandle sessionClosePreparedHandle;
    private final MethodHandle cursorOpenHandle;
    private final MethodHandle cursorOpenPreparedHandle;
    private final MethodHandle cursorFetchHandle;
    private final MethodHandle cursorCloseHandle;

    @SuppressWarnings("restricted")
    private NativeBindings(Path libraryPath) {
        Linker linker = Linker.nativeLinker();
        SymbolLookup lookup = SymbolLookup.libraryLookup(libraryPath, Arena.global());

        this.abiVersionHandle = downcall(linker, lookup, "tdb_abi_version",
                FunctionDescriptor.of(ValueLayout.JAVA_INT));
        this.openHandle = downcall(linker, lookup, "tdb_open",
                FunctionDescriptor.of(ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS));
        this.openEncryptedHandle = lookup.find("tdb_open_encrypted")
                .map(sym -> linker.downcallHandle(sym, FunctionDescriptor.of(
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS)))
                .orElse(null);
        this.execHandle = downcall(linker, lookup, "tdb_exec",
                FunctionDescriptor.of(ValueLayout.ADDRESS,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS));
        this.checkpointHandle = downcall(linker, lookup, "tdb_checkpoint",
                FunctionDescriptor.of(ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS));
        this.inTransactionHandle = downcall(linker, lookup, "tdb_in_transaction",
                FunctionDescriptor.of(ValueLayout.JAVA_BYTE, ValueLayout.ADDRESS));
        this.freeResultHandle = downcall(linker, lookup, "tdb_free_result",
                FunctionDescriptor.ofVoid(ValueLayout.ADDRESS));
        this.freeStringHandle = downcall(linker, lookup, "tdb_free_string",
                FunctionDescriptor.ofVoid(ValueLayout.ADDRESS));
        this.closeHandle = downcall(linker, lookup, "tdb_close",
                FunctionDescriptor.ofVoid(ValueLayout.ADDRESS));
        this.sessionOpenHandle = downcall(linker, lookup, "tdb_session_open",
                FunctionDescriptor.of(ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS));
        this.sessionExecHandle = downcall(linker, lookup, "tdb_session_exec",
                FunctionDescriptor.of(ValueLayout.ADDRESS,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS));
        this.sessionInTransactionHandle = downcall(linker, lookup, "tdb_session_in_transaction",
                FunctionDescriptor.of(ValueLayout.JAVA_BYTE, ValueLayout.ADDRESS));
        this.sessionCloseHandle = downcall(linker, lookup, "tdb_session_close",
                FunctionDescriptor.ofVoid(ValueLayout.ADDRESS));
        this.schemaJsonHandle = lookup.find("tdb_schema_json")
                .map(sym -> linker.downcallHandle(sym, FunctionDescriptor.of(
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS)))
                .orElse(null);
        this.sessionUpsertUserHandle = lookup.find("tdb_session_upsert_user")
                .map(sym -> linker.downcallHandle(sym, FunctionDescriptor.of(
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS)))
                .orElse(null);
        this.sessionAuthenticateHandle = lookup.find("tdb_session_authenticate")
                .map(sym -> linker.downcallHandle(sym, FunctionDescriptor.of(
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS)))
                .orElse(null);
        this.sessionSetParentPrincipalHandle = lookup.find("tdb_session_set_parent_principal")
                .map(sym -> linker.downcallHandle(sym, FunctionDescriptor.of(
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS,
                        ValueLayout.ADDRESS)))
                .orElse(null);
        this.sessionSetScopedPrincipalHandle = lookup.find("tdb_session_set_scoped_principal")
                .map(sym -> linker.downcallHandle(sym, FunctionDescriptor.of(
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS)))
                .orElse(null);
        this.sessionListUsersJsonHandle = lookup.find("tdb_session_list_users_json")
                .map(sym -> linker.downcallHandle(sym, FunctionDescriptor.of(
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS)))
                .orElse(null);
        this.sessionPrepareHandle = lookup.find("tdb_session_prepare")
                .map(sym -> linker.downcallHandle(sym, FunctionDescriptor.of(
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS)))
                .orElse(null);
        this.sessionExecPreparedHandle = lookup.find("tdb_session_exec_prepared")
                .map(sym -> linker.downcallHandle(sym, FunctionDescriptor.of(
                        ValueLayout.ADDRESS,
                        ValueLayout.ADDRESS, ValueLayout.JAVA_LONG, ValueLayout.ADDRESS,
                        ValueLayout.JAVA_LONG)))
                .orElse(null);
        this.sessionClosePreparedHandle = lookup.find("tdb_session_close_prepared")
                .map(sym -> linker.downcallHandle(sym, FunctionDescriptor.of(
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS, ValueLayout.JAVA_LONG, ValueLayout.ADDRESS)))
                .orElse(null);
        this.cursorOpenHandle = lookup.find("tdb_cursor_open")
                .map(sym -> linker.downcallHandle(sym, FunctionDescriptor.of(
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS,
                        ValueLayout.ADDRESS)))
                .orElse(null);
        this.cursorOpenPreparedHandle = lookup.find("tdb_cursor_open_prepared")
                .map(sym -> linker.downcallHandle(sym, FunctionDescriptor.of(
                        ValueLayout.JAVA_INT,
                        ValueLayout.ADDRESS, ValueLayout.JAVA_LONG, ValueLayout.ADDRESS,
                        ValueLayout.JAVA_LONG, ValueLayout.ADDRESS, ValueLayout.ADDRESS)))
                .orElse(null);
        this.cursorFetchHandle = lookup.find("tdb_cursor_fetch")
                .map(sym -> linker.downcallHandle(sym, FunctionDescriptor.of(
                        ValueLayout.ADDRESS,
                        ValueLayout.ADDRESS, ValueLayout.JAVA_INT, ValueLayout.ADDRESS)))
                .orElse(null);
        this.cursorCloseHandle = lookup.find("tdb_cursor_close")
                .map(sym -> linker.downcallHandle(sym, FunctionDescriptor.ofVoid(ValueLayout.ADDRESS)))
                .orElse(null);

        int abiVersion = abiVersion();
        if (abiVersion != EXPECTED_ABI_VERSION) {
            throw new IllegalStateException(
                    "TDB ABI version mismatch: expected " + EXPECTED_ABI_VERSION + ", got " + abiVersion);
        }
    }

    @SuppressWarnings("restricted")
    private static MethodHandle downcall(Linker linker, SymbolLookup lookup, String name,
                                         FunctionDescriptor descriptor) {
        MemorySegment symbol = lookup.find(name)
                .orElseThrow(() -> new UnsatisfiedLinkError("Missing TDB C ABI symbol: " + name));
        return linker.downcallHandle(symbol, descriptor);
    }

    static NativeBindings load(Path libraryPath) {
        Objects.requireNonNull(libraryPath, "libraryPath must not be null");
        Path normalized = libraryPath.toAbsolutePath().normalize();
        if (!Files.isRegularFile(normalized)) {
            throw new IllegalArgumentException("TDB shared library not found: " + normalized);
        }
        return CACHE.computeIfAbsent(normalized, NativeBindings::new);
    }

    static Path resolveDefaultLibraryPath() {
        String prop = System.getProperty("tdb.lib.path");
        if (prop != null && !prop.isBlank()) {
            return Path.of(prop).toAbsolutePath().normalize();
        }
        String env = System.getenv("TDB_LIB_PATH");
        if (env != null && !env.isBlank()) {
            return Path.of(env).toAbsolutePath().normalize();
        }

        String libName = sharedLibraryFileName();

        CodeSource codeSource = NativeBindings.class.getProtectionDomain().getCodeSource();
        if (codeSource != null && codeSource.getLocation() != null) {
            try {
                Path location = Path.of(codeSource.getLocation().toURI()).toAbsolutePath().normalize();
                Path baseDir = Files.isDirectory(location) ? location : location.getParent();
                if (baseDir != null) {
                    for (String rel : List.of(libName, "lib/" + libName)) {
                        Path candidate = baseDir.resolve(rel);
                        if (Files.isRegularFile(candidate)) {
                            return candidate;
                        }
                    }
                }
            } catch (URISyntaxException | IllegalArgumentException ignored) {
                // Fall through to working directory search.
            }
        }

        List<String> candidateRelPaths = List.of(
                libName,
                "lib/" + libName,
                "build/release/" + libName,
                "build/dev/" + libName,
                "cmake-build-debug/" + libName,
                "build/" + libName
        );

        Path dir = Path.of("").toAbsolutePath().normalize();
        for (int depth = 0; depth < 5 && dir != null; depth++) {
            for (String rel : candidateRelPaths) {
                Path candidate = dir.resolve(rel);
                if (Files.isRegularFile(candidate)) {
                    return candidate;
                }
            }
            dir = dir.getParent();
        }

        throw new IllegalStateException(
                "Could not locate " + libName + ". Set -Dtdb.lib.path or TDB_LIB_PATH.");
    }

    private static String sharedLibraryFileName() {
        String os = System.getProperty("os.name", "").toLowerCase(Locale.ROOT);
        if (os.contains("mac")) {
            return "libtdb.dylib";
        }
        if (os.contains("win")) {
            return "tdb.dll";
        }
        return "libtdb.so";
    }

    int abiVersion() {
        try {
            return (int) abiVersionHandle.invokeExact();
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_abi_version", t);
        }
    }

    int open(MemorySegment dbPath, MemorySegment outHandle, MemorySegment outErr) {
        try {
            return (int) openHandle.invokeExact(dbPath, outHandle, outErr);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_open", t);
        }
    }

    int openEncrypted(MemorySegment dbPath, MemorySegment encKey, MemorySegment outHandle, MemorySegment outErr) {
        if (openEncryptedHandle == null) {
            throw new TdbNativeException(-1, "Loaded libtdb does not export tdb_open_encrypted");
        }
        try {
            return (int) openEncryptedHandle.invokeExact(dbPath, encKey, outHandle, outErr);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_open_encrypted", t);
        }
    }

    MemorySegment exec(MemorySegment handle, MemorySegment sql) {
        try {
            return (MemorySegment) execHandle.invokeExact(handle, sql);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_exec", t);
        }
    }

    int checkpoint(MemorySegment handle, MemorySegment outErr) {
        try {
            return (int) checkpointHandle.invokeExact(handle, outErr);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_checkpoint", t);
        }
    }

    boolean inTransaction(MemorySegment handle) {
        try {
            byte b = (byte) inTransactionHandle.invokeExact(handle);
            return b != 0;
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_in_transaction", t);
        }
    }

    void freeResult(MemorySegment resultPtr) {
        if (resultPtr == null || resultPtr.equals(MemorySegment.NULL)) {
            return;
        }
        try {
            freeResultHandle.invokeExact(resultPtr);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_free_result", t);
        }
    }

    void freeString(MemorySegment strPtr) {
        if (strPtr == null || strPtr.equals(MemorySegment.NULL)) {
            return;
        }
        try {
            freeStringHandle.invokeExact(strPtr);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_free_string", t);
        }
    }

    void close(MemorySegment handle) {
        if (handle == null || handle.equals(MemorySegment.NULL)) {
            return;
        }
        try {
            closeHandle.invokeExact(handle);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_close", t);
        }
    }

    int sessionOpen(MemorySegment handle, MemorySegment outSession, MemorySegment outErr) {
        try {
            return (int) sessionOpenHandle.invokeExact(handle, outSession, outErr);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_session_open", t);
        }
    }

    MemorySegment sessionExec(MemorySegment session, MemorySegment sql) {
        try {
            return (MemorySegment) sessionExecHandle.invokeExact(session, sql);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_session_exec", t);
        }
    }

    boolean sessionInTransaction(MemorySegment session) {
        try {
            byte b = (byte) sessionInTransactionHandle.invokeExact(session);
            return b != 0;
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_session_in_transaction", t);
        }
    }

    void sessionClose(MemorySegment session) {
        if (session == null || session.equals(MemorySegment.NULL)) {
            return;
        }
        try {
            sessionCloseHandle.invokeExact(session);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_session_close", t);
        }
    }

    boolean hasSchemaJson() {
        return schemaJsonHandle != null;
    }

    int schemaJson(MemorySegment handle, MemorySegment outJson, MemorySegment outErr) {
        if (schemaJsonHandle == null) {
            throw new UnsupportedOperationException("tdb_schema_json symbol not available");
        }
        try {
            return (int) schemaJsonHandle.invokeExact(handle, outJson, outErr);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_schema_json", t);
        }
    }

    int sessionUpsertUser(MemorySegment session, MemorySegment username, MemorySegment password,
                          MemorySegment role, MemorySegment allowedTablesCsv, MemorySegment outErr) {
        if (sessionUpsertUserHandle == null) {
            throw new UnsupportedOperationException("tdb_session_upsert_user symbol not available");
        }
        try {
            return (int) sessionUpsertUserHandle.invokeExact(
                    session, username, password, role, allowedTablesCsv, outErr);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_session_upsert_user", t);
        }
    }

    int sessionAuthenticate(MemorySegment session, MemorySegment username, MemorySegment password,
                            MemorySegment outRole, MemorySegment outErr) {
        if (sessionAuthenticateHandle == null) {
            throw new UnsupportedOperationException("tdb_session_authenticate symbol not available");
        }
        try {
            return (int) sessionAuthenticateHandle.invokeExact(
                    session, username, password, outRole, outErr);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_session_authenticate", t);
        }
    }

    int sessionSetParentPrincipal(MemorySegment session, MemorySegment username, MemorySegment role,
                                  MemorySegment outErr) {
        if (sessionSetParentPrincipalHandle == null) {
            throw new UnsupportedOperationException("tdb_session_set_parent_principal symbol not available");
        }
        try {
            return (int) sessionSetParentPrincipalHandle.invokeExact(
                    session, username, role, outErr);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_session_set_parent_principal", t);
        }
    }

    int sessionSetScopedPrincipal(MemorySegment session, MemorySegment username, MemorySegment role,
                                  MemorySegment allowedTablesCsv, MemorySegment outErr) {
        if (sessionSetScopedPrincipalHandle == null) {
            throw new UnsupportedOperationException("tdb_session_set_scoped_principal symbol not available");
        }
        try {
            return (int) sessionSetScopedPrincipalHandle.invokeExact(
                    session, username, role, allowedTablesCsv, outErr);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_session_set_scoped_principal", t);
        }
    }

    int sessionListUsersJson(MemorySegment session, MemorySegment outJson, MemorySegment outErr) {
        if (sessionListUsersJsonHandle == null) {
            throw new UnsupportedOperationException("tdb_session_list_users_json symbol not available");
        }
        try {
            return (int) sessionListUsersJsonHandle.invokeExact(session, outJson, outErr);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_session_list_users_json", t);
        }
    }

    int sessionPrepare(MemorySegment session, MemorySegment sql, MemorySegment outStmtId,
                       MemorySegment outParamCount, MemorySegment outErr) {
        if (sessionPrepareHandle == null) {
            throw new UnsupportedOperationException("tdb_session_prepare symbol not available");
        }
        try {
            return (int) sessionPrepareHandle.invokeExact(session, sql, outStmtId, outParamCount, outErr);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_session_prepare", t);
        }
    }

    MemorySegment sessionExecPrepared(MemorySegment session, long stmtId, MemorySegment params, long numParams) {
        if (sessionExecPreparedHandle == null) {
            throw new UnsupportedOperationException("tdb_session_exec_prepared symbol not available");
        }
        try {
            return (MemorySegment) sessionExecPreparedHandle.invokeExact(session, stmtId, params, numParams);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_session_exec_prepared", t);
        }
    }

    int sessionClosePrepared(MemorySegment session, long stmtId, MemorySegment outErr) {
        if (sessionClosePreparedHandle == null) {
            throw new UnsupportedOperationException("tdb_session_close_prepared symbol not available");
        }
        try {
            return (int) sessionClosePreparedHandle.invokeExact(session, stmtId, outErr);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_session_close_prepared", t);
        }
    }

    int cursorOpen(MemorySegment session, MemorySegment sql, MemorySegment outCursor, MemorySegment outErr) {
        if (cursorOpenHandle == null) {
            throw new UnsupportedOperationException("tdb_cursor_open symbol not available");
        }
        try {
            return (int) cursorOpenHandle.invokeExact(session, sql, outCursor, outErr);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_cursor_open", t);
        }
    }

    int cursorOpenPrepared(MemorySegment session, long stmtId, MemorySegment params, long numParams,
                           MemorySegment outCursor, MemorySegment outErr) {
        if (cursorOpenPreparedHandle == null) {
            throw new UnsupportedOperationException("tdb_cursor_open_prepared symbol not available");
        }
        try {
            return (int) cursorOpenPreparedHandle.invokeExact(
                    session, stmtId, params, numParams, outCursor, outErr);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_cursor_open_prepared", t);
        }
    }

    MemorySegment cursorFetch(MemorySegment cursor, int maxRows, MemorySegment outHasMore) {
        if (cursorFetchHandle == null) {
            throw new UnsupportedOperationException("tdb_cursor_fetch symbol not available");
        }
        try {
            return (MemorySegment) cursorFetchHandle.invokeExact(cursor, maxRows, outHasMore);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_cursor_fetch", t);
        }
    }

    void cursorClose(MemorySegment cursor) {
        if (cursorCloseHandle == null) {
            throw new UnsupportedOperationException("tdb_cursor_close symbol not available");
        }
        try {
            cursorCloseHandle.invokeExact(cursor);
        } catch (Throwable t) {
            throw new TdbNativeException("Failed to invoke tdb_cursor_close", t);
        }
    }

    @SuppressWarnings("restricted")
    static MemorySegment reinterpret(MemorySegment address, long byteSize) {
        return address.reinterpret(byteSize);
    }

    @SuppressWarnings("restricted")
    static String readCString(MemorySegment address) {
        if (address == null || address.equals(MemorySegment.NULL)) {
            return "";
        }
        return address.reinterpret(Long.MAX_VALUE).getString(0, StandardCharsets.UTF_8);
    }

    @SuppressWarnings("restricted")
    static String readSizedUtf8String(MemorySegment address, long byteLen) {
        if (byteLen == 0L) {
            return "";
        }
        if (address == null || address.equals(MemorySegment.NULL)) {
            return "";
        }
        if (byteLen < 0L || byteLen > Integer.MAX_VALUE) {
            throw new IllegalStateException("Invalid native string length: " + byteLen);
        }
        byte[] bytes = address.reinterpret(byteLen).toArray(ValueLayout.JAVA_BYTE);
        return new String(bytes, StandardCharsets.UTF_8);
    }

    @SuppressWarnings("restricted")
    static byte[] readSizedBytes(MemorySegment address, long byteLen) {
        if (byteLen == 0L || address == null || address.equals(MemorySegment.NULL)) {
            return new byte[0];
        }
        if (byteLen < 0L || byteLen > Integer.MAX_VALUE) {
            throw new IllegalStateException("Invalid native blob length: " + byteLen);
        }
        return address.reinterpret(byteLen).toArray(ValueLayout.JAVA_BYTE);
    }
}
