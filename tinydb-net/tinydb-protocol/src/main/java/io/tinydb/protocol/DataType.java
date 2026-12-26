package io.tinydb.protocol;

/**
 * TinyDB wire data type tags matching tinydb::DataType.
 */
public enum DataType {
    NULL((byte) 0),
    INT64((byte) 1),
    DOUBLE((byte) 2),
    VARCHAR((byte) 3),
    BOOL((byte) 4),
    BLOB((byte) 5),
    TIMESTAMP((byte) 6),
    DATE((byte) 7),
    JSON((byte) 8),
    NUMERIC((byte) 9),
    UUID((byte) 10);

    private final byte tag;

    DataType(byte tag) {
        this.tag = tag;
    }

    public byte tag() {
        return tag;
    }

    public static DataType fromTag(byte tag) throws ProtocolException {
        return switch (tag) {
            case 0 -> NULL;
            case 1 -> INT64;
            case 2 -> DOUBLE;
            case 3 -> VARCHAR;
            case 4 -> BOOL;
            case 5 -> BLOB;
            case 6 -> TIMESTAMP;
            case 7 -> DATE;
            case 8 -> JSON;
            case 9 -> NUMERIC;
            case 10 -> UUID;
            default -> throw new ProtocolException("Unknown wire DataType tag: " + Byte.toUnsignedInt(tag));
        };
    }
}
