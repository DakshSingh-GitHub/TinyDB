package io.tinydb.protocol;

import java.util.Objects;

/**
 * Immutable typed cell value transmitted over the TinyDB binary wire protocol.
 */
public sealed interface WireValue permits WireValue.NullValue, WireValue.IntValue,
        WireValue.DoubleValue, WireValue.StringValue, WireValue.BoolValue {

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
}
