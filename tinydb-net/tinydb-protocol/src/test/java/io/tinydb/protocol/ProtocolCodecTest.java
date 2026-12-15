package io.tinydb.protocol;

import org.junit.jupiter.api.Test;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.EOFException;
import java.nio.ByteBuffer;
import java.util.List;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

class ProtocolCodecTest {

    @Test
    void roundTripAllRequestAndResponseMessages() throws Exception {
        List<ProtocolMessage.Request> requests = List.of(
                ProtocolMessage.PingRequest.INSTANCE,
                new ProtocolMessage.QueryRequest("SELECT * FROM users WHERE name = '日本語'"),
                ProtocolMessage.CheckpointRequest.INSTANCE,
                ProtocolMessage.CloseRequest.INSTANCE,
                new ProtocolMessage.AuthRequest("tdb", "secret123"),
                new ProtocolMessage.ListFolderRequest("/tmp/dbs"),
                new ProtocolMessage.OpenDbRequest("/tmp/dbs/app.db", true),
                new ProtocolMessage.SaveAsRequest("/tmp/dbs/saved.db"),
                ProtocolMessage.SchemaInfoRequest.INSTANCE
        );

        for (ProtocolMessage.Request req : requests) {
            Frame encoded = ProtocolCodec.encode(req);
            Frame wire = roundTripFrame(encoded);
            assertEquals(req, ProtocolCodec.decodeRequest(wire));
        }

        ProtocolMessage.ResultSetResponse rs = new ProtocolMessage.ResultSetResponse(
                List.of("id", "score", "name", "active", "empty"),
                List.of(
                        List.of(
                                new WireValue.IntValue(-9223372036854775807L),
                                new WireValue.DoubleValue(3.141592653589793),
                                new WireValue.StringValue("hello-世界"),
                                new WireValue.BoolValue(true),
                                new WireValue.StringValue("")
                        ),
                        List.of(
                                new WireValue.IntValue(42L),
                                WireValue.NullValue.INSTANCE,
                                WireValue.NullValue.INSTANCE,
                                new WireValue.BoolValue(false),
                                WireValue.NullValue.INSTANCE
                        )
                ),
                true,
                1.25
        );

        List<ProtocolMessage.Response> responses = List.of(
                ProtocolMessage.PongResponse.INSTANCE,
                rs,
                new ProtocolMessage.UpdateOkResponse(7L, "Inserted 7 row(s)", 0.42),
                new ProtocolMessage.AuthOkResponse("parent_superuser"),
                new ProtocolMessage.FolderListResponse(
                        "/tmp/dbs",
                        List.of(new ProtocolMessage.DbFileEntry("app.db", "/tmp/dbs/app.db", 4096L, 1700000000000L))
                ),
                new ProtocolMessage.DbOpenedResponse("/tmp/dbs/app.db", false),
                new ProtocolMessage.SchemaInfoResponse(
                        "/tmp/dbs/app.db",
                        true,
                        8192L,
                        List.of(new ProtocolMessage.TableSchema(
                                "users",
                                List.of(
                                        new ProtocolMessage.ColumnSchema("id", DataType.INT64, false, true, true),
                                        new ProtocolMessage.ColumnSchema("name", DataType.VARCHAR, true, false, false)
                                )
                        )),
                        List.of(new ProtocolMessage.IndexSchema("idx_users_id", "users", "id", DataType.INT64, true)),
                        List.of(new ProtocolMessage.ViewSchema("active_users", "SELECT * FROM users"))
                ),
                new ProtocolMessage.ErrorResponse(ErrorCodes.DUPLICATE_KEY, "Duplicate key on pk")
        );

        for (ProtocolMessage.Response resp : responses) {
            Frame encoded = ProtocolCodec.encode(resp);
            Frame wire = roundTripFrame(encoded);
            assertEquals(resp, ProtocolCodec.decodeResponse(wire));
        }
    }

    @Test
    void rejectsInvalidMagicByte() {
        byte[] header = new byte[]{0x00, FrameCodec.VERSION, OpCode.PING, 0, 0, 0, 0};
        ProtocolException ex = assertThrows(ProtocolException.class,
                () -> FrameCodec.readFrame(new ByteArrayInputStream(header)));
        assertTrue(ex.getMessage().contains("magic"));
    }

    @Test
    void rejectsUnsupportedProtocolVersion() {
        byte[] header = new byte[]{FrameCodec.MAGIC, 0x02, OpCode.PING, 0, 0, 0, 0};
        ProtocolException ex = assertThrows(ProtocolException.class,
                () -> FrameCodec.readFrame(new ByteArrayInputStream(header)));
        assertTrue(ex.getMessage().contains("version"));
    }

    @Test
    void rejectsNegativePayloadLengthWithoutOom() {
        for (int badLength : new int[]{-1, -1024, Integer.MIN_VALUE}) {
            byte[] header = buildHeader(OpCode.QUERY, badLength);
            ProtocolException ex = assertThrows(ProtocolException.class,
                    () -> FrameCodec.readFrame(new ByteArrayInputStream(header)));
            assertTrue(ex.getMessage().contains("Negative"));
        }
    }

    @Test
    void rejectsPayloadExceeding16MiBWithoutOom() {
        for (int oversized : new int[]{FrameCodec.MAX_PAYLOAD_LENGTH + 1, Integer.MAX_VALUE}) {
            byte[] header = buildHeader(OpCode.QUERY, oversized);
            ProtocolException ex = assertThrows(ProtocolException.class,
                    () -> FrameCodec.readFrame(new ByteArrayInputStream(header)));
            assertTrue(ex.getMessage().contains("exceeds maximum"));
        }
    }

    @Test
    void handlesTruncatedHeaderTruncatedPayloadAndCleanEof() throws Exception {
        // Clean EOF at frame boundary
        assertNull(FrameCodec.readFrameOrEof(new ByteArrayInputStream(new byte[0])));
        assertThrows(EOFException.class, () -> FrameCodec.readFrame(new ByteArrayInputStream(new byte[0])));

        // Truncated 3-byte header
        byte[] shortHeader = new byte[]{FrameCodec.MAGIC, FrameCodec.VERSION, OpCode.QUERY};
        assertThrows(EOFException.class, () -> FrameCodec.readFrame(new ByteArrayInputStream(shortHeader)));

        // Declared 64-byte payload, only 8 bytes present
        ByteArrayOutputStream baos = new ByteArrayOutputStream();
        baos.write(buildHeader(OpCode.QUERY, 64));
        baos.write(new byte[8]);
        assertThrows(EOFException.class, () -> FrameCodec.readFrame(new ByteArrayInputStream(baos.toByteArray())));
    }

    private static Frame roundTripFrame(Frame frame) throws Exception {
        ByteArrayOutputStream baos = new ByteArrayOutputStream();
        FrameCodec.writeFrame(baos, frame);
        return FrameCodec.readFrame(new ByteArrayInputStream(baos.toByteArray()));
    }

    private static byte[] buildHeader(byte opCode, int payloadLength) {
        ByteBuffer buf = ByteBuffer.allocate(FrameCodec.HEADER_SIZE);
        buf.put(FrameCodec.MAGIC);
        buf.put(FrameCodec.VERSION);
        buf.put(opCode);
        buf.putInt(payloadLength);
        return buf.array();
    }
}
