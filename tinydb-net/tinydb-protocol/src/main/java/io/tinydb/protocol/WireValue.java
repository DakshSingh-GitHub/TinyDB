package io.tinydb.protocol;

import java.util.Arrays;
import java.util.Objects;

/**
 * Immutable typed cell value transmitted over the TinyDB binary wire protocol.
 */
public sealed interface WireValue permits WireValue.NullValue, WireValue.IntValue,
        WireValue.DoubleValue, WireValue.StringValue, WireValue.BoolValue,
        WireValue.BlobValue, WireValue.TimestampValue, WireValue.DateValue, WireValue.JsonValue,
        WireValue.NumericValue, WireValue.UuidValue {

    DataType type();

    record NullValue() implements WireValue {
        public static final NullValue INSTANCE = new NullValue();

        @Override
        public DataType type() {
            return DataType.NULL;
        }
    }

    record IntValue(long value) implements WireValue {
        @Override
        public DataType type() {
            return DataType.INT64;
        }
    }

    record DoubleValue(double value) implements WireValue {
        @Override
        public DataType type() {
            return DataType.DOUBLE;
        }
    }

    record StringValue(String value) implements WireValue {
        public StringValue {
            Objects.requireNonNull(value, "value must not be null");
        }

        @Override
        public DataType type() {
            return DataType.VARCHAR;
        }
    }

    record BoolValue(boolean value) implements WireValue {
        @Override
        public DataType type() {
            return DataType.BOOL;
        }
    }

    record BlobValue(byte[] value) implements WireValue {
        public BlobValue {
            Objects.requireNonNull(value, "value must not be null");
            value = value.clone();
        }

        @Override
        public byte[] value() {
            return value.clone();
        }

        @Override
        public DataType type() {
            return DataType.BLOB;
        }

        @Override
        public boolean equals(Object o) {
            return (o instanceof BlobValue other) && Arrays.equals(this.value, other.value);
        }

        @Override
        public int hashCode() {
            return Arrays.hashCode(this.value);
        }
    }

    record TimestampValue(long microsSinceEpoch) implements WireValue {
        @Override
        public DataType type() {
            return DataType.TIMESTAMP;
        }
    }

    record DateValue(int daysSinceEpoch) implements WireValue {
        @Override
        public DataType type() {
            return DataType.DATE;
        }
    }

    record JsonValue(String value) implements WireValue {
        public JsonValue {
            Objects.requireNonNull(value, "value must not be null");
        }

        @Override
        public DataType type() {
            return DataType.JSON;
        }
    }

    record NumericValue(String value) implements WireValue {
        public NumericValue {
            Objects.requireNonNull(value, "value must not be null");
        }

        @Override
        public DataType type() {
            return DataType.NUMERIC;
        }
    }

    record UuidValue(String value) implements WireValue {
        public UuidValue {
            Objects.requireNonNull(value, "value must not be null");
        }

        @Override
        public DataType type() {
            return DataType.UUID;
        }
    }
}
