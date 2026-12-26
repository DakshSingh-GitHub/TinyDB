package io.tinydb.nativebridge;

import java.util.Arrays;
import java.util.Objects;

/**
 * Immutable tagged cell value materialized from a native tinydb_cell_t.
 */
public sealed interface CellValue permits CellValue.NullVal, CellValue.IntVal,
        CellValue.DoubleVal, CellValue.StringVal, CellValue.BoolVal,
        CellValue.BlobVal, CellValue.TimestampVal, CellValue.DateVal, CellValue.JsonVal,
        CellValue.NumericVal, CellValue.UuidVal {

    int TYPE_NULL = 0;
    int TYPE_INT64 = 1;
    int TYPE_DOUBLE = 2;
    int TYPE_VARCHAR = 3;
    int TYPE_BOOL = 4;
    int TYPE_BLOB = 5;
    int TYPE_TIMESTAMP = 6;
    int TYPE_DATE = 7;
    int TYPE_JSON = 8;
    int TYPE_NUMERIC = 9;
    int TYPE_UUID = 10;

    record NullVal() implements CellValue {
        public static final NullVal INSTANCE = new NullVal();
    }

    record IntVal(long value) implements CellValue {
    }

    record DoubleVal(double value) implements CellValue {
    }

    record StringVal(String value) implements CellValue {
        public StringVal {
            Objects.requireNonNull(value, "value must not be null");
        }
    }

    record BoolVal(boolean value) implements CellValue {
    }

    record BlobVal(byte[] value) implements CellValue {
        public BlobVal {
            Objects.requireNonNull(value, "value must not be null");
            value = value.clone();
        }

        @Override
        public byte[] value() {
            return value.clone();
        }

        @Override
        public boolean equals(Object o) {
            return (o instanceof BlobVal other) && Arrays.equals(this.value, other.value);
        }

        @Override
        public int hashCode() {
            return Arrays.hashCode(this.value);
        }
    }

    record TimestampVal(long microsSinceEpoch) implements CellValue {
    }

    record DateVal(int daysSinceEpoch) implements CellValue {
    }

    record JsonVal(String value) implements CellValue {
        public JsonVal {
            Objects.requireNonNull(value, "value must not be null");
        }
    }

    record NumericVal(String value) implements CellValue {
        public NumericVal {
            Objects.requireNonNull(value, "value must not be null");
        }
    }

    record UuidVal(String value) implements CellValue {
        public UuidVal {
            Objects.requireNonNull(value, "value must not be null");
        }
    }
}
