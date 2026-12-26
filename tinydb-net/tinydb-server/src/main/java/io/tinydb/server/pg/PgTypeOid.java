package io.tinydb.server.pg;

import io.tinydb.nativebridge.CellValue;

import java.nio.charset.StandardCharsets;
import java.time.Instant;
import java.time.LocalDate;
import java.time.ZoneOffset;
import java.time.format.DateTimeFormatter;
import java.util.HexFormat;

/**
 * PostgreSQL Wire Protocol v3 type OIDs and text-format encoding for TinyDB {@link CellValue}s.
 */
public final class PgTypeOid {

    public static final int BOOL = 16;
    public static final int BYTEA = 17;
    public static final int INT8 = 20;
    public static final int TEXT = 25;
    public static final int JSON = 114;
    public static final int FLOAT8 = 701;
    public static final int DATE = 1082;
    public static final int TIMESTAMP = 1114;
    public static final int NUMERIC = 1700;
    public static final int UUID = 2950;

    private static final DateTimeFormatter TS_FMT =
            DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm:ss").withZone(ZoneOffset.UTC);

    private PgTypeOid() {
    }

    public static int oidFor(CellValue val) {
        if (val instanceof CellValue.IntVal) return INT8;
        if (val instanceof CellValue.DoubleVal) return FLOAT8;
        if (val instanceof CellValue.StringVal) return TEXT;
        if (val instanceof CellValue.BoolVal) return BOOL;
        if (val instanceof CellValue.BlobVal) return BYTEA;
        if (val instanceof CellValue.TimestampVal) return TIMESTAMP;
        if (val instanceof CellValue.DateVal) return DATE;
        if (val instanceof CellValue.JsonVal) return JSON;
        if (val instanceof CellValue.NumericVal) return NUMERIC;
        if (val instanceof CellValue.UuidVal) return UUID;
        return TEXT;
    }

    public static int typeSizeForOid(int oid) {
        return switch (oid) {
            case BOOL -> 1;
            case DATE -> 4;
            case INT8, FLOAT8, TIMESTAMP -> 8;
            default -> -1;
        };
    }

    public static byte[] toTextBytes(CellValue val) {
        if (val == null || val instanceof CellValue.NullVal) {
            return null;
        }
        String text;
        if (val instanceof CellValue.IntVal iv) {
            text = Long.toString(iv.value());
        } else if (val instanceof CellValue.DoubleVal dv) {
            text = Double.toString(dv.value());
        } else if (val instanceof CellValue.StringVal sv) {
            text = sv.value();
        } else if (val instanceof CellValue.BoolVal bv) {
            text = bv.value() ? "t" : "f";
        } else if (val instanceof CellValue.BlobVal bl) {
            text = "\\x" + HexFormat.of().formatHex(bl.value());
        } else if (val instanceof CellValue.TimestampVal ts) {
            long secs = Math.floorDiv(ts.microsSinceEpoch(), 1_000_000L);
            long micros = Math.floorMod(ts.microsSinceEpoch(), 1_000_000L);
            String base = TS_FMT.format(Instant.ofEpochSecond(secs));
            if (micros == 0L) {
                text = base;
            } else {
                String frac = String.format("%06d", micros).replaceAll("0+$", "");
                text = base + "." + frac;
            }
        } else if (val instanceof CellValue.DateVal dt) {
            text = LocalDate.ofEpochDay(dt.daysSinceEpoch()).toString();
        } else if (val instanceof CellValue.JsonVal jv) {
            text = jv.value();
        } else if (val instanceof CellValue.NumericVal nv) {
            text = nv.value();
        } else if (val instanceof CellValue.UuidVal uv) {
            text = uv.value();
        } else {
            text = "";
        }
        return text.getBytes(StandardCharsets.UTF_8);
    }

    public static CellValue decodeParam(byte[] bytes, short formatCode, int paramOid) {
        if (bytes == null) {
            return CellValue.NullVal.INSTANCE;
        }
        if (formatCode == 1) {
            // Binary format for common fixed-width PG types.
            if (paramOid == INT8 && bytes.length == 8) {
                return new CellValue.IntVal(readLongBE(bytes));
            }
            if (paramOid == 23 /* INT4 */ && bytes.length == 4) {
                return new CellValue.IntVal(readIntBE(bytes));
            }
            if (paramOid == 21 /* INT2 */ && bytes.length == 2) {
                return new CellValue.IntVal(((bytes[0] & 0xFF) << 8) | (bytes[1] & 0xFF));
            }
            if (paramOid == FLOAT8 && bytes.length == 8) {
                return new CellValue.DoubleVal(Double.longBitsToDouble(readLongBE(bytes)));
            }
            if (paramOid == BOOL && bytes.length == 1) {
                return new CellValue.BoolVal(bytes[0] != 0);
            }
            if (paramOid == BYTEA) {
                return new CellValue.BlobVal(bytes);
            }
        }

        String text = new String(bytes, StandardCharsets.UTF_8);
        return switch (paramOid) {
            case INT8, 23 /* INT4 */, 21 /* INT2 */ -> {
                try {
                    yield new CellValue.IntVal(Long.parseLong(text.trim()));
                } catch (NumberFormatException e) {
                    yield new CellValue.StringVal(text);
                }
            }
            case FLOAT8, 700 /* FLOAT4 */ -> {
                try {
                    yield new CellValue.DoubleVal(Double.parseDouble(text.trim()));
                } catch (NumberFormatException e) {
                    yield new CellValue.StringVal(text);
                }
            }
            case BOOL -> new CellValue.BoolVal(
                    "t".equalsIgnoreCase(text) || "true".equalsIgnoreCase(text) || "1".equals(text));
            case BYTEA -> {
                if (text.startsWith("\\x") || text.startsWith("\\X")) {
                    yield new CellValue.BlobVal(HexFormat.of().parseHex(text.substring(2)));
                }
                yield new CellValue.BlobVal(bytes);
            }
            case JSON -> new CellValue.JsonVal(text);
            case NUMERIC -> new CellValue.NumericVal(text.trim());
            case UUID -> new CellValue.UuidVal(text.trim());
            case DATE -> {
                try {
                    yield new CellValue.DateVal((int) LocalDate.parse(text.trim()).toEpochDay());
                } catch (RuntimeException e) {
                    yield new CellValue.StringVal(text);
                }
            }
            case TIMESTAMP -> {
                try {
                    Instant inst = text.contains("T")
                            ? Instant.parse(text.endsWith("Z") ? text : text + "Z")
                            : Instant.parse(text.trim().replace(' ', 'T') + "Z");
                    long micros = inst.getEpochSecond() * 1_000_000L + inst.getNano() / 1_000L;
                    yield new CellValue.TimestampVal(micros);
                } catch (RuntimeException e) {
                    yield new CellValue.StringVal(text);
                }
            }
            default -> new CellValue.StringVal(text);
        };
    }

    private static int readIntBE(byte[] b) {
        return ((b[0] & 0xFF) << 24)
                | ((b[1] & 0xFF) << 16)
                | ((b[2] & 0xFF) << 8)
                | (b[3] & 0xFF);
    }

    private static long readLongBE(byte[] b) {
        return ((long) (b[0] & 0xFF) << 56)
                | ((long) (b[1] & 0xFF) << 48)
                | ((long) (b[2] & 0xFF) << 40)
                | ((long) (b[3] & 0xFF) << 32)
                | ((long) (b[4] & 0xFF) << 24)
                | ((long) (b[5] & 0xFF) << 16)
                | ((long) (b[6] & 0xFF) << 8)
                | ((long) (b[7] & 0xFF));
    }
}
