package io.tinydb.protocol;

import java.util.List;
import java.util.Objects;

/**
 * Strongly typed request and response messages for the TinyDB wire protocol.
 */
public sealed interface ProtocolMessage permits
        ProtocolMessage.Request, ProtocolMessage.Response {

    sealed interface Request extends ProtocolMessage permits
            PingRequest, QueryRequest, CheckpointRequest, CloseRequest {
    }

    sealed interface Response extends ProtocolMessage permits
            PongResponse, ResultSetResponse, UpdateOkResponse, ErrorResponse {
    }

    record PingRequest() implements Request {
        public static final PingRequest INSTANCE = new PingRequest();
    }

    record QueryRequest(String sql) implements Request {
        public QueryRequest {
            Objects.requireNonNull(sql, "sql must not be null");
        }
    }

    record CheckpointRequest() implements Request {
        public static final CheckpointRequest INSTANCE = new CheckpointRequest();
    }

    record CloseRequest() implements Request {
        public static final CloseRequest INSTANCE = new CloseRequest();
    }

    record PongResponse() implements Response {
        public static final PongResponse INSTANCE = new PongResponse();
    }

    record ResultSetResponse(
            List<String> columns,
            List<List<WireValue>> rows,
            boolean usedIndex,
            double elapsedMs
    ) implements Response {
        public ResultSetResponse {
            columns = List.copyOf(columns);
            rows = rows.stream().map(List::copyOf).toList();
        }
    }

    record UpdateOkResponse(
            long affectedRows,
            String message,
            double elapsedMs
    ) implements Response {
        public UpdateOkResponse {
            message = Objects.requireNonNullElse(message, "");
        }
    }

    record ErrorResponse(
            int errorCode,
            String message
    ) implements Response {
        public ErrorResponse {
            message = Objects.requireNonNullElse(message, "");
        }
    }
}
