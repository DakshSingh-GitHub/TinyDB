package io.tinydb.protocol;

/**
 * Request and response OpCode bytes for the TinyDB binary wire protocol.
 */
public final class OpCode {

    // Requests
    public static final byte PING = 0x01;
    public static final byte QUERY = 0x02;
    public static final byte CHECKPOINT = 0x03;
    public static final byte CLOSE = 0x04;

    // Responses
    public static final byte PONG = (byte) 0x81;
    public static final byte RESULT_SET = (byte) 0x82;
    public static final byte UPDATE_OK = (byte) 0x83;
    public static final byte ERROR = (byte) 0xFF;

    private OpCode() {
    }
}
