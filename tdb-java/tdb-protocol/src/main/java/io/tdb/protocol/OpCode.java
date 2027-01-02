package io.tdb.protocol;

/**
 * Request and response OpCode bytes for the TDB binary wire protocol.
 */
public final class OpCode {

    // Requests
    public static final byte PING = 0x01;
    public static final byte QUERY = 0x02;
    public static final byte CHECKPOINT = 0x03;
    public static final byte CLOSE = 0x04;
    public static final byte AUTH = 0x05;
    public static final byte LIST_FOLDER = 0x06;
    public static final byte OPEN_DB = 0x07;
    public static final byte SAVE_AS = 0x08;
    public static final byte SCHEMA_INFO = 0x09;
    public static final byte DB_USER_UPSERT = 0x0A;
    public static final byte DB_USER_SWITCH = 0x0B;
    public static final byte DB_USER_LIST = 0x0C;
    public static final byte PARENT_USER_CREATE = 0x0D;
    public static final byte PREPARE_STMT = 0x0E;
    public static final byte EXEC_PREPARED = 0x0F;
    public static final byte CLOSE_STMT = 0x10;
    public static final byte QUERY_STREAM = 0x11;
    public static final byte FETCH_BATCH = 0x12;
    public static final byte CLOSE_CURSOR = 0x13;
    public static final byte SESSION_SET_SCOPE = 0x14;

    // Responses
    public static final byte PONG = (byte) 0x81;
    public static final byte RESULT_SET = (byte) 0x82;
    public static final byte UPDATE_OK = (byte) 0x83;
    public static final byte AUTH_OK = (byte) 0x84;
    public static final byte FOLDER_LIST = (byte) 0x85;
    public static final byte DB_OPENED = (byte) 0x86;
    public static final byte SCHEMA_INFO_RESPONSE = (byte) 0x87;
    public static final byte DB_USERS_RESPONSE = (byte) 0x88;
    public static final byte STMT_PREPARED = (byte) 0x89;
    public static final byte STMT_CLOSED = (byte) 0x8A;
    public static final byte STREAM_OPENED = (byte) 0x8B;
    public static final byte BATCH_DATA = (byte) 0x8C;
    public static final byte CURSOR_CLOSED = (byte) 0x8D;
    public static final byte SCOPE_SET = (byte) 0x8E;
    public static final byte ERROR = (byte) 0xFF;

    private OpCode() {
    }
}
