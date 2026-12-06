package io.tinydb.protocol;

import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.Objects;

/**
 * Framing encoder and decoder for the 7-byte TinyDB wire header:
 * [Magic (1B: 0x54)][Version (1B: 0x01)][OpCode (1B)][PayloadLength (4B BE int32)][Payload (N B)].
 */
public final class FrameCodec {

    public static final byte MAGIC = 0x54;
    public static final byte VERSION = 0x01;
    public static final int HEADER_SIZE = 7;
    public static final int MAX_PAYLOAD_LENGTH = 16 * 1024 * 1024; // 16 MiB

    private FrameCodec() {
    }

    public static void writeFrame(OutputStream out, Frame frame) throws IOException {
        Objects.requireNonNull(out, "out must not be null");
        Objects.requireNonNull(frame, "frame must not be null");

        byte[] payload = frame.payloadUnsafe();
        if (payload.length > MAX_PAYLOAD_LENGTH) {
            throw new ProtocolException(
                    "Payload length " + payload.length + " exceeds max " + MAX_PAYLOAD_LENGTH);
        }

        byte[] header = new byte[HEADER_SIZE];
        header[0] = MAGIC;
        header[1] = VERSION;
        header[2] = frame.opCode();
        int len = payload.length;
        header[3] = (byte) (len >>> 24);
        header[4] = (byte) (len >>> 16);
        header[5] = (byte) (len >>> 8);
        header[6] = (byte) len;

        out.write(header);
        if (len > 0) {
            out.write(payload);
        }
        out.flush();
    }

    /**
     * Reads a single frame, throwing {@link EOFException} if the stream ends before a complete frame.
     */
    public static Frame readFrame(InputStream in) throws IOException {
        Frame frame = readFrameOrEof(in);
        if (frame == null) {
            throw new EOFException("Unexpected EOF while reading frame header");
        }
        return frame;
    }

    /**
     * Reads the next frame, returning {@code null} only on a clean EOF at a frame boundary.
     * Any partial header or truncated payload throws {@link EOFException}.
     * Invalid magic, unsupported version, negative length, or length exceeding
     * {@link #MAX_PAYLOAD_LENGTH} throws {@link ProtocolException} before allocating a payload buffer.
     */
    public static Frame readFrameOrEof(InputStream in) throws IOException {
        Objects.requireNonNull(in, "in must not be null");

        byte[] header = new byte[HEADER_SIZE];
        int first = in.read();
        if (first < 0) {
            return null;
        }
        header[0] = (byte) first;
        readFully(in, header, 1, HEADER_SIZE - 1);

        if (header[0] != MAGIC) {
            throw new ProtocolException(
                    "Invalid protocol magic byte: 0x" + Integer.toHexString(Byte.toUnsignedInt(header[0])));
        }
        if (header[1] != VERSION) {
            throw new ProtocolException(
                    "Unsupported protocol version: " + Byte.toUnsignedInt(header[1]));
        }

        byte opCode = header[2];
        int payloadLength = ((header[3] & 0xFF) << 24)
                | ((header[4] & 0xFF) << 16)
                | ((header[5] & 0xFF) << 8)
                | (header[6] & 0xFF);

        if (payloadLength < 0) {
            throw new ProtocolException("Negative payload length: " + payloadLength);
        }
        if (payloadLength > MAX_PAYLOAD_LENGTH) {
            throw new ProtocolException(
                    "Payload length " + payloadLength + " exceeds maximum allowed " + MAX_PAYLOAD_LENGTH);
        }

        if (payloadLength == 0) {
            return new Frame(opCode, new byte[0]);
        }

        byte[] payload = new byte[payloadLength];
        readFully(in, payload, 0, payloadLength);
        return new Frame(opCode, payload);
    }

    private static void readFully(InputStream in, byte[] buf, int off, int len) throws IOException {
        int remaining = len;
        int pos = off;
        while (remaining > 0) {
            int n = in.read(buf, pos, remaining);
            if (n < 0) {
                throw new EOFException("Truncated frame: expected " + len + " bytes, got " + (pos - off));
            }
            pos += n;
            remaining -= n;
        }
    }
}
