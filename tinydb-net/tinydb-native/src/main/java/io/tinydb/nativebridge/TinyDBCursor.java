package io.tinydb.nativebridge;

import java.lang.foreign.MemorySegment;
import java.util.Objects;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.locks.ReentrantLock;

/**
 * Pull-based streaming cursor returned by {@link TinyDBSession#openCursor(String)}.
 */
public final class TinyDBCursor implements AutoCloseable {

    public record CursorBatch(QueryResponse response, boolean hasMore) {
    }

    private final NativeBindings bindings;
    private final ReentrantLock lock = new ReentrantLock(true);
    private final AtomicBoolean closed = new AtomicBoolean(false);
    private MemorySegment cursorHandle;

    TinyDBCursor(NativeBindings bindings, MemorySegment cursorHandle) {
        this.bindings = Objects.requireNonNull(bindings, "bindings must not be null");
        this.cursorHandle = Objects.requireNonNull(cursorHandle, "cursorHandle must not be null");
    }

    public CursorBatch fetch(int maxRows) {
        if (closed.get()) {
            throw new IllegalStateException("TinyDBCursor is closed");
        }
        int effMax = maxRows <= 0 ? 1000 : maxRows;
        lock.lock();
        try {
            if (closed.get() || cursorHandle.equals(MemorySegment.NULL)) {
                throw new IllegalStateException("TinyDBCursor is closed");
            }
            try (java.lang.foreign.Arena arena = java.lang.foreign.Arena.ofConfined()) {
                MemorySegment outHasMore = arena.allocate(java.lang.foreign.ValueLayout.JAVA_BYTE);
                outHasMore.set(java.lang.foreign.ValueLayout.JAVA_BYTE, 0, (byte) 0);
                MemorySegment resultPtr = bindings.cursorFetch(cursorHandle, effMax, outHasMore);
                if (resultPtr.equals(MemorySegment.NULL)) {
                    throw new TinyDBNativeException(2, "Native cursor returned NULL result (out of memory)");
                }
                boolean hasMore = outHasMore.get(java.lang.foreign.ValueLayout.JAVA_BYTE, 0) != 0;
                try {
                    QueryResponse qr = TinyDBEngine.materializeResult(resultPtr);
                    return new CursorBatch(qr, hasMore);
                } finally {
                    bindings.freeResult(resultPtr);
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
        if (!closed.compareAndSet(false, true)) {
            return;
        }
        lock.lock();
        try {
            if (!cursorHandle.equals(MemorySegment.NULL)) {
                bindings.cursorClose(cursorHandle);
                cursorHandle = MemorySegment.NULL;
            }
        } finally {
            lock.unlock();
        }
    }
}
