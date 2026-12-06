package io.tinydb.protocol;

/**
 * TinyDB wire data type tags matching tinydb::DataType.
 */
public enum DataType {
    NULL((byte) 0),
    INT64((byte) 1),
    DOUBLE((byte) 2),
    VARCHAR((byte) 3),
    BOOL((byte) 4);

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
            default -> throw new ProtocolException("Unknown wire DataType tag: " + Byte.toUnsignedInt(tag));
        };
    }
}
