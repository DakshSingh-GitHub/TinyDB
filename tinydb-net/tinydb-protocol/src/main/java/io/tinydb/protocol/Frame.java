package io.tinydb.protocol;

import java.util.Arrays;
import java.util.Objects;

/**
 * Raw binary wire frame consisting of an OpCode and payload bytes.
 */
public record Frame(byte opCode, byte[] payload) {

    public Frame {
        Objects.requireNonNull(payload, "payload must not be null");
        payload = payload.clone();
    }

    @Override
    public byte[] payload() {
        return payload.clone();
    }

    byte[] payloadUnsafe() {
        return payload;
    }

    @Override
    public boolean equals(Object o) {
        if (this == o) {
            return true;
        }
        if (!(o instanceof Frame other)) {
            return false;
        }
        return opCode == other.opCode && Arrays.equals(payload, other.payload);
    }

    @Override
    public int hashCode() {
        return 31 * Byte.hashCode(opCode) + Arrays.hashCode(payload);
    }

    @Override
    public String toString() {
        return "Frame[opCode=0x" + Integer.toHexString(Byte.toUnsignedInt(opCode))
                + ", payloadLength=" + payload.length + "]";
    }
}
