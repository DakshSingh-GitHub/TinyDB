package io.tinydb.server;

import io.tinydb.protocol.DataType;
import io.tinydb.protocol.ProtocolException;
import io.tinydb.protocol.ProtocolMessage;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Minimal zero-dependency JSON parser for the schema payload emitted by {@code tinydb_schema_json}.
 */
final class SchemaJsonParser {

    private final String src;
    private int pos;

    private SchemaJsonParser(String src) {
        this.src = src == null ? "{}" : src;
    }

    static ProtocolMessage.SchemaInfoResponse parse(
            String json, String activePath, boolean isTemporary, long sizeBytes) {
        try {
            Object rootObj = new SchemaJsonParser(json).parseValue();
            if (!(rootObj instanceof Map<?, ?> root)) {
                return empty(activePath, isTemporary, sizeBytes);
            }

            List<ProtocolMessage.TableSchema> tables = new ArrayList<>();
            if (root.get("tables") instanceof List<?> rawTables) {
                for (Object tObj : rawTables) {
                    if (!(tObj instanceof Map<?, ?> tMap)) {
                        continue;
                    }
                    String tName = asString(tMap.get("name"));
                    List<ProtocolMessage.ColumnSchema> cols = new ArrayList<>();
                    if (tMap.get("columns") instanceof List<?> rawCols) {
                        for (Object cObj : rawCols) {
                            if (!(cObj instanceof Map<?, ?> cMap)) {
                                continue;
                            }
                            String cName = asString(cMap.get("name"));
                            DataType type = toDataType(asInt(cMap.get("typeTag")));
                            boolean nullable = asBool(cMap.get("nullable"));
                            boolean primaryKey = asBool(cMap.get("primaryKey"));
                            boolean indexed = asBool(cMap.get("indexed"));
                            cols.add(new ProtocolMessage.ColumnSchema(cName, type, nullable, primaryKey, indexed));
                        }
                    }
                    tables.add(new ProtocolMessage.TableSchema(tName, cols));
                }
            }

            List<ProtocolMessage.IndexSchema> indexes = new ArrayList<>();
            if (root.get("indexes") instanceof List<?> rawIndexes) {
                for (Object iObj : rawIndexes) {
                    if (!(iObj instanceof Map<?, ?> iMap)) {
                        continue;
                    }
                    String name = asString(iMap.get("name"));
                    String tableName = asString(iMap.get("tableName"));
                    String columnName = asString(iMap.get("columnName"));
                    DataType keyType = toDataType(asInt(iMap.get("keyTypeTag")));
                    boolean unique = asBool(iMap.get("unique"));
                    indexes.add(new ProtocolMessage.IndexSchema(name, tableName, columnName, keyType, unique));
                }
            }

            List<ProtocolMessage.ViewSchema> views = new ArrayList<>();
            if (root.get("views") instanceof List<?> rawViews) {
                for (Object vObj : rawViews) {
                    if (!(vObj instanceof Map<?, ?> vMap)) {
                        continue;
                    }
                    views.add(new ProtocolMessage.ViewSchema(
                            asString(vMap.get("name")),
                            asString(vMap.get("definition"))
                    ));
                }
            }

            return new ProtocolMessage.SchemaInfoResponse(
                    activePath, isTemporary, sizeBytes, tables, indexes, views);
        } catch (RuntimeException e) {
            return empty(activePath, isTemporary, sizeBytes);
        }
    }

    private static ProtocolMessage.SchemaInfoResponse empty(
            String activePath, boolean isTemporary, long sizeBytes) {
        return new ProtocolMessage.SchemaInfoResponse(
                activePath, isTemporary, sizeBytes, List.of(), List.of(), List.of());
    }

    private static DataType toDataType(int tag) {
        try {
            return DataType.fromTag((byte) tag);
        } catch (ProtocolException e) {
            return DataType.NULL;
        }
    }

    private static String asString(Object o) {
        return o instanceof String s ? s : "";
    }

    private static int asInt(Object o) {
        return o instanceof Number n ? n.intValue() : 0;
    }

    private static boolean asBool(Object o) {
        return o instanceof Boolean b && b;
    }

    private Object parseValue() {
        skipWs();
        if (pos >= src.length()) {
            return null;
        }
        char c = src.charAt(pos);
        return switch (c) {
            case '{' -> parseObject();
            case '[' -> parseArray();
            case '"' -> parseString();
            case 't' -> {
                pos += 4;
                yield Boolean.TRUE;
            }
            case 'f' -> {
                pos += 5;
                yield Boolean.FALSE;
            }
            case 'n' -> {
                pos += 4;
                yield null;
            }
            default -> parseNumber();
        };
    }

    private Map<String, Object> parseObject() {
        Map<String, Object> map = new LinkedHashMap<>();
        pos++; // '{'
        skipWs();
        if (pos < src.length() && src.charAt(pos) == '}') {
            pos++;
            return map;
        }
        while (pos < src.length()) {
            skipWs();
            String key = parseString();
            skipWs();
            if (pos < src.length() && src.charAt(pos) == ':') {
                pos++;
            }
            Object val = parseValue();
            map.put(key, val);
            skipWs();
            if (pos < src.length() && src.charAt(pos) == ',') {
                pos++;
            } else {
                if (pos < src.length() && src.charAt(pos) == '}') {
                    pos++;
                }
                break;
            }
        }
        return map;
    }

    private List<Object> parseArray() {
        List<Object> list = new ArrayList<>();
        pos++; // '['
        skipWs();
        if (pos < src.length() && src.charAt(pos) == ']') {
            pos++;
            return list;
        }
        while (pos < src.length()) {
            list.add(parseValue());
            skipWs();
            if (pos < src.length() && src.charAt(pos) == ',') {
                pos++;
            } else {
                if (pos < src.length() && src.charAt(pos) == ']') {
                    pos++;
                }
                break;
            }
        }
        return list;
    }

    private String parseString() {
        pos++; // '"'
        StringBuilder sb = new StringBuilder();
        while (pos < src.length()) {
            char c = src.charAt(pos++);
            if (c == '"') {
                break;
            }
            if (c == '\\' && pos < src.length()) {
                char esc = src.charAt(pos++);
                switch (esc) {
                    case '"', '\\', '/' -> sb.append(esc);
                    case 'b' -> sb.append('\b');
                    case 'f' -> sb.append('\f');
                    case 'n' -> sb.append('\n');
                    case 'r' -> sb.append('\r');
                    case 't' -> sb.append('\t');
                    case 'u' -> {
                        if (pos + 4 <= src.length()) {
                            int code = Integer.parseInt(src.substring(pos, pos + 4), 16);
                            sb.append((char) code);
                            pos += 4;
                        }
                    }
                    default -> sb.append(esc);
                }
            } else {
                sb.append(c);
            }
        }
        return sb.toString();
    }

    private Number parseNumber() {
        int start = pos;
        while (pos < src.length()) {
            char c = src.charAt(pos);
            if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E') {
                pos++;
            } else {
                break;
            }
        }
        String token = src.substring(start, pos);
        if (token.indexOf('.') >= 0 || token.indexOf('e') >= 0 || token.indexOf('E') >= 0) {
            return Double.parseDouble(token);
        }
        return Long.parseLong(token);
    }

    private void skipWs() {
        while (pos < src.length()) {
            char c = src.charAt(pos);
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                pos++;
            } else {
                break;
            }
        }
    }
}
