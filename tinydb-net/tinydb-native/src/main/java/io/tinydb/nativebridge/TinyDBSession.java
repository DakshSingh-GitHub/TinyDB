package io.tinydb.nativebridge;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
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

    public QueryResponse execute(String sql) {
        Objects.requireNonNull(sql, "sql must not be null");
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
