package io.tinydb.server;

import io.tinydb.nativebridge.CellValue;
import io.tinydb.nativebridge.QueryResponse;
import io.tinydb.nativebridge.TinyDBEngine;
import io.tinydb.nativebridge.TinyDBNativeException;
import io.tinydb.protocol.ErrorCodes;
import io.tinydb.protocol.ProtocolMessage;
import io.tinydb.protocol.WireValue;

import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Objects;
import java.util.Set;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.locks.Condition;
import java.util.concurrent.locks.ReentrantLock;

/**
 * Coordinates concurrent client sessions against a single {@link TinyDBEngine} instance.
 *
 * <p>Because {@code tinydb::Database} maintains a single {@code active_txn_} pointer on its
 * default execution path, this coordinator grants an exclusive fair transaction lease to any
 * session that enters an explicit transaction ({@code BEGIN}). Other sessions block cleanly
 * on a virtual-thread-friendly {@link Condition} until the owner commits, rolls back,
 * disconnects, or exceeds the configured transaction lease timeout.
 */
final class TransactionCoordinator {

    private static final long NO_OWNER = -1L;

    private final TinyDBEngine engine;
    private final long transactionTimeoutNanos;
    private final ReentrantLock lock = new ReentrantLock(true);
    private final Condition leaseReleased = lock.newCondition();
    private final Set<Long> evictedSessions = new HashSet<>();

    private long ownerSessionId = NO_OWNER;
    private long leaseDeadlineNanos = 0L;
    private boolean closed = false;

    TransactionCoordinator(TinyDBEngine engine, long transactionTimeoutMillis) {
        this.engine = Objects.requireNonNull(engine, "engine must not be null");
        this.transactionTimeoutNanos = TimeUnit.MILLISECONDS.toNanos(transactionTimeoutMillis);
    }

    ProtocolMessage.Response execute(long sessionId, String sql) {
        try {
            lock.lockInterruptibly();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return new ProtocolMessage.ErrorResponse(ErrorCodes.TX_ABORTED, "Session interrupted");
        }

        try {
            if (closed) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "Server is shutting down");
            }

            if (evictedSessions.remove(sessionId)) {
                return new ProtocolMessage.ErrorResponse(
                        ErrorCodes.TX_ABORTED,
                        "Transaction was rolled back due to lease timeout");
            }

            if (!awaitLeaseAvailability(sessionId)) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "Server is shutting down");
            }

            if (ownerSessionId == sessionId && isLeaseExpired()) {
                rollbackActiveTransactionLocked();
                ownerSessionId = NO_OWNER;
                leaseReleased.signalAll();
                return new ProtocolMessage.ErrorResponse(
                        ErrorCodes.TX_ABORTED,
                        "Transaction aborted due to lease timeout");
            }

            QueryResponse response = engine.execute(sql);
            boolean inTxn = engine.inTransaction();

            if (inTxn) {
                if (ownerSessionId != sessionId) {
                    ownerSessionId = sessionId;
                    leaseDeadlineNanos = System.nanoTime() + transactionTimeoutNanos;
                }
            } else if (ownerSessionId == sessionId) {
                ownerSessionId = NO_OWNER;
                leaseReleased.signalAll();
            }

            return toWireResponse(response);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return new ProtocolMessage.ErrorResponse(ErrorCodes.TX_ABORTED, "Session interrupted");
        } catch (TinyDBNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR,
                    e.getMessage());
        } catch (IllegalStateException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, e.getMessage());
        } finally {
            lock.unlock();
        }
    }

    ProtocolMessage.Response checkpoint(long sessionId) {
        try {
            lock.lockInterruptibly();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return new ProtocolMessage.ErrorResponse(ErrorCodes.TX_ABORTED, "Session interrupted");
        }

        try {
            if (closed) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "Server is shutting down");
            }
            if (!awaitLeaseAvailability(sessionId)) {
                return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, "Server is shutting down");
            }
            long start = System.nanoTime();
            engine.checkpoint();
            double elapsedMs = (System.nanoTime() - start) / 1_000_000.0;
            return new ProtocolMessage.UpdateOkResponse(0L, "Checkpoint complete", elapsedMs);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return new ProtocolMessage.ErrorResponse(ErrorCodes.TX_ABORTED, "Session interrupted");
        } catch (TinyDBNativeException e) {
            return new ProtocolMessage.ErrorResponse(
                    e.errorCode() >= 0 ? e.errorCode() : ErrorCodes.IO_ERROR,
                    e.getMessage());
        } catch (IllegalStateException e) {
            return new ProtocolMessage.ErrorResponse(ErrorCodes.IO_ERROR, e.getMessage());
        } finally {
            lock.unlock();
        }
    }

    /**
     * Releases any transaction lease held by a disconnecting session, automatically rolling back
     * uncommitted changes so waiting sessions are never deadlocked.
     */
    void releaseSession(long sessionId) {
        lock.lock();
        try {
            evictedSessions.remove(sessionId);
            if (!closed && ownerSessionId == sessionId) {
                rollbackActiveTransactionLocked();
                ownerSessionId = NO_OWNER;
                leaseReleased.signalAll();
            }
        } finally {
            lock.unlock();
        }
    }

    /**
     * Shuts down the coordinator: wakes waiting sessions, rolls back any active transaction,
     * checkpoints the database, and closes the underlying native engine.
     */
    void shutdown() {
        lock.lock();
        try {
            if (closed) {
                return;
            }
            closed = true;
            leaseReleased.signalAll();

            if (!engine.isClosed()) {
                try {
                    if (engine.inTransaction()) {
                        engine.execute("ROLLBACK;");
                    }
                } catch (RuntimeException ignored) {
                    // Best-effort rollback on shutdown.
                }
                ownerSessionId = NO_OWNER;

                try {
                    engine.checkpoint();
                } catch (RuntimeException ignored) {
                    // Best-effort checkpoint on shutdown.
                }

                engine.close();
            }
        } finally {
            lock.unlock();
        }
    }

    private boolean awaitLeaseAvailability(long sessionId) throws InterruptedException {
        while (!closed && ownerSessionId != NO_OWNER && ownerSessionId != sessionId) {
            long remainingNanos = leaseDeadlineNanos - System.nanoTime();
            if (remainingNanos <= 0L) {
                long expiredOwner = ownerSessionId;
                rollbackActiveTransactionLocked();
                ownerSessionId = NO_OWNER;
                evictedSessions.add(expiredOwner);
                leaseReleased.signalAll();
                break;
            }
            leaseReleased.awaitNanos(remainingNanos);
        }
        return !closed;
    }

    private boolean isLeaseExpired() {
        return System.nanoTime() - leaseDeadlineNanos >= 0L;
    }

    private void rollbackActiveTransactionLocked() {
        if (!engine.isClosed() && engine.inTransaction()) {
            try {
                engine.execute("ROLLBACK;");
            } catch (RuntimeException ignored) {
                // Ensure lease release proceeds even if rollback reports an error.
            }
        }
    }

    private static ProtocolMessage.Response toWireResponse(QueryResponse qr) {
        if (!qr.ok()) {
            return new ProtocolMessage.ErrorResponse(qr.errorCode(), qr.message());
        }
        if (qr.hasResultSet()) {
            List<List<WireValue>> wireRows = new ArrayList<>(qr.rows().size());
            for (List<CellValue> row : qr.rows()) {
                List<WireValue> wireRow = new ArrayList<>(row.size());
                for (CellValue cell : row) {
                    wireRow.add(toWireValue(cell));
                }
                wireRows.add(wireRow);
            }
            return new ProtocolMessage.ResultSetResponse(
                    qr.columns(), wireRows, qr.usedIndex(), qr.elapsedMs());
        }
        return new ProtocolMessage.UpdateOkResponse(
                qr.affectedRows(), qr.message(), qr.elapsedMs());
    }

    private static WireValue toWireValue(CellValue cell) {
        return switch (cell) {
            case CellValue.NullVal _ -> WireValue.NullValue.INSTANCE;
            case CellValue.IntVal iv -> new WireValue.IntValue(iv.value());
            case CellValue.DoubleVal dv -> new WireValue.DoubleValue(dv.value());
            case CellValue.StringVal sv -> new WireValue.StringValue(sv.value());
            case CellValue.BoolVal bv -> new WireValue.BoolValue(bv.value());
        };
    }
}
