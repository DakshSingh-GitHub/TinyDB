package io.tinydb.nativebridge;

import java.util.List;
import java.util.Objects;

/**
 * Immutable query execution result materialized from a native tinydb_result_t.
 */
public record QueryResponse(
        boolean ok,
        int errorCode,
        String message,
        List<String> columns,
        List<List<CellValue>> rows,
        long affectedRows,
        boolean usedIndex,
        double elapsedMs
) {
    public QueryResponse {
        message = Objects.requireNonNullElse(message, "");
        columns = List.copyOf(columns);
        rows = rows.stream().map(List::copyOf).toList();
    }

    public boolean hasResultSet() {
        return ok && !columns.isEmpty();
    }
}
