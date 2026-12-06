package io.tinydb.nativebridge;

import java.util.Objects;

/**
 * Immutable tagged cell value materialized from a native tinydb_cell_t.
 */
public sealed interface CellValue permits CellValue.NullVal, CellValue.IntVal,
        CellValue.DoubleVal, CellValue.StringVal, CellValue.BoolVal {

    int TYPE_NULL = 0;
    int TYPE_INT64 = 1;
    int TYPE_DOUBLE = 2;
    int TYPE_VARCHAR = 3;
    int TYPE_BOOL = 4;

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
}
