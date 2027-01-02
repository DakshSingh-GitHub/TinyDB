import type {
  ColumnSchema,
  DbFileEntry,
  IndexSchema,
  SchemaInfo,
  TableSchema,
  ViewSchema,
  WireCell,
  WireDataType,
} from "./types";

export const WIRE_MAGIC = 0x54;
export const WIRE_VERSION = 0x01;
export const WIRE_HEADER_SIZE = 7;
export const MAX_PAYLOAD_LENGTH = 16 * 1024 * 1024; // 16 MiB

export const OpCode = {
  // Requests
  PING: 0x01,
  QUERY: 0x02,
  CHECKPOINT: 0x03,
  CLOSE: 0x04,
  AUTH: 0x05,
  LIST_FOLDER: 0x06,
  OPEN_DB: 0x07,
  SAVE_AS: 0x08,
  SCHEMA_INFO: 0x09,
  DB_USER_UPSERT: 0x0a,
  DB_USER_SWITCH: 0x0b,
  DB_USER_LIST: 0x0c,
  PARENT_USER_CREATE: 0x0d,
  PREPARE_STMT: 0x0e,
  EXEC_PREPARED: 0x0f,
  CLOSE_STMT: 0x10,
  QUERY_STREAM: 0x11,
  FETCH_BATCH: 0x12,
  CLOSE_CURSOR: 0x13,
  SESSION_SET_SCOPE: 0x14,

  // Responses
  PONG: 0x81,
  RESULT_SET: 0x82,
  UPDATE_OK: 0x83,
  AUTH_OK: 0x84,
  FOLDER_LIST: 0x85,
  DB_OPENED: 0x86,
  SCHEMA_INFO_RESPONSE: 0x87,
  DB_USERS_RESPONSE: 0x88,
  STMT_PREPARED: 0x89,
  STMT_CLOSED: 0x8a,
  STREAM_OPENED: 0x8b,
  BATCH_DATA: 0x8c,
  CURSOR_CLOSED: 0x8d,
  SCOPE_SET: 0x8e,
  ERROR: 0xff,
} as const;

export type WireResponse =
  | { type: "PONG" }
  | {
      type: "RESULT_SET";
      columns: string[];
      rows: WireCell[][];
      usedIndex: boolean;
      elapsedMs: number;
    }
  | {
      type: "UPDATE_OK";
      affectedRows: number;
      message: string;
      elapsedMs: number;
    }
  | { type: "AUTH_OK"; role: string }
  | {
      type: "FOLDER_LIST";
      resolvedFolder: string;
      files: DbFileEntry[];
    }
  | {
      type: "DB_OPENED";
      activePath: string;
      isTemporary: boolean;
    }
  | {
      type: "SCHEMA_INFO";
      schema: SchemaInfo;
    }
  | {
      type: "DB_USERS";
      usersJson: string;
    }
  | {
      type: "STMT_PREPARED";
      stmtId: number;
      paramCount: number;
    }
  | {
      type: "STMT_CLOSED";
    }
  | {
      type: "STREAM_OPENED";
      cursorId: number;
      usedIndex: boolean;
      elapsedMs: number;
      hasMore: boolean;
      columns: string[];
      rows: WireCell[][];
    }
  | {
      type: "BATCH_DATA";
      hasMore: boolean;
      rows: WireCell[][];
    }
  | {
      type: "CURSOR_CLOSED";
    }
  | {
      type: "SCOPE_SET";
      username: string;
      role: string;
    }
  | {
      type: "ERROR";
      errorCode: number;
      message: string;
    };

export class WireProtocolError extends Error {
  constructor(message: string) {
    super(message);
    this.name = "WireProtocolError";
  }
}

export function encodeFrame(opCode: number, payload: Buffer = Buffer.alloc(0)): Buffer {
  if (payload.length > MAX_PAYLOAD_LENGTH) {
    throw new WireProtocolError(
      `Payload length ${payload.length} exceeds maximum ${MAX_PAYLOAD_LENGTH}`
    );
  }
  const frame = Buffer.allocUnsafe(WIRE_HEADER_SIZE + payload.length);
  frame[0] = WIRE_MAGIC;
  frame[1] = WIRE_VERSION;
  frame[2] = opCode & 0xff;
  frame.writeInt32BE(payload.length, 3);
  if (payload.length > 0) {
    payload.copy(frame, WIRE_HEADER_SIZE);
  }
  return frame;
}

function encodeString(value: string): Buffer {
  const bytes = Buffer.from(value, "utf8");
  const out = Buffer.allocUnsafe(4 + bytes.length);
  out.writeInt32BE(bytes.length, 0);
  bytes.copy(out, 4);
  return out;
}

export function buildPingFrame(): Buffer {
  return encodeFrame(OpCode.PING);
}

export function buildQueryFrame(sql: string): Buffer {
  return encodeFrame(OpCode.QUERY, Buffer.from(sql, "utf8"));
}

export function buildCheckpointFrame(): Buffer {
  return encodeFrame(OpCode.CHECKPOINT);
}

export function buildCloseFrame(): Buffer {
  return encodeFrame(OpCode.CLOSE);
}

export function buildAuthFrame(username: string, password: string): Buffer {
  return encodeFrame(OpCode.AUTH, Buffer.concat([encodeString(username), encodeString(password)]));
}

export function buildListFolderFrame(folderPath: string): Buffer {
  return encodeFrame(OpCode.LIST_FOLDER, encodeString(folderPath));
}

export function buildOpenDbFrame(dbPath: string, createIfMissing: boolean): Buffer {
  const pathBuf = encodeString(dbPath);
  const flagBuf = Buffer.from([createIfMissing ? 1 : 0]);
  return encodeFrame(OpCode.OPEN_DB, Buffer.concat([pathBuf, flagBuf]));
}

export function buildSaveAsFrame(targetDbPath: string): Buffer {
  return encodeFrame(OpCode.SAVE_AS, encodeString(targetDbPath));
}

export function buildSchemaInfoFrame(): Buffer {
  return encodeFrame(OpCode.SCHEMA_INFO);
}

export function buildDbUserUpsertFrame(
  username: string,
  password: string,
  role: string,
  allowedTablesCsv = ""
): Buffer {
  return encodeFrame(
    OpCode.DB_USER_UPSERT,
    Buffer.concat([
      encodeString(username),
      encodeString(password),
      encodeString(role),
      encodeString(allowedTablesCsv),
    ])
  );
}

export function buildDbUserSwitchFrame(
  username: string,
  password: string,
  resetToParent = false,
  parentRole = ""
): Buffer {
  return encodeFrame(
    OpCode.DB_USER_SWITCH,
    Buffer.concat([
      encodeString(username),
      encodeString(password),
      Buffer.from([resetToParent ? 1 : 0]),
      encodeString(parentRole),
    ])
  );
}

export function buildDbUserListFrame(): Buffer {
  return encodeFrame(OpCode.DB_USER_LIST);
}

export function buildSessionSetScopeFrame(
  username: string,
  role: string,
  allowedTablesCsv = ""
): Buffer {
  return encodeFrame(
    OpCode.SESSION_SET_SCOPE,
    Buffer.concat([
      encodeString(username),
      encodeString(role),
      encodeString(allowedTablesCsv),
    ])
  );
}

export function buildParentUserCreateFrame(
  username: string,
  password: string,
  role: string
): Buffer {
  return encodeFrame(
    OpCode.PARENT_USER_CREATE,
    Buffer.concat([encodeString(username), encodeString(password), encodeString(role)])
  );
}

export function buildPrepareStmtFrame(sql: string): Buffer {
  return encodeFrame(OpCode.PREPARE_STMT, encodeString(sql));
}

export type ExecParamValue =
  | string
  | number
  | boolean
  | null
  | { type: WireDataType; value: string | number | boolean | null };

function encodeExecParam(param: ExecParamValue): Buffer {
  if (param === null || param === undefined) {
    return Buffer.from([0]); // NULL
  }
  if (typeof param === "object" && "type" in param) {
    const { type, value } = param;
    if (value === null || type === "NULL") {
      return Buffer.from([0]);
    }
    switch (type) {
      case "INT64": {
        const buf = Buffer.allocUnsafe(9);
        buf[0] = 1;
        buf.writeBigInt64BE(BigInt(value), 1);
        return buf;
      }
      case "DOUBLE": {
        const buf = Buffer.allocUnsafe(9);
        buf[0] = 2;
        buf.writeDoubleBE(Number(value), 1);
        return buf;
      }
      case "VARCHAR": {
        return Buffer.concat([Buffer.from([3]), encodeString(String(value))]);
      }
      case "BOOL": {
        return Buffer.from([4, value ? 1 : 0]);
      }
      case "BLOB": {
        const raw = String(value);
        const hex = raw.startsWith("0x") || raw.startsWith("0X") ? raw.slice(2) : raw;
        const bytes = Buffer.from(hex, "hex");
        const lenBuf = Buffer.allocUnsafe(5);
        lenBuf[0] = 5;
        lenBuf.writeInt32BE(bytes.length, 1);
        return Buffer.concat([lenBuf, bytes]);
      }
      case "TIMESTAMP": {
        const buf = Buffer.allocUnsafe(9);
        buf[0] = 6;
        const micros =
          typeof value === "number"
            ? BigInt(Math.trunc(value))
            : /^-?\d+$/.test(String(value))
              ? BigInt(String(value))
              : BigInt(Date.parse(String(value))) * 1000n;
        buf.writeBigInt64BE(micros, 1);
        return buf;
      }
      case "DATE": {
        const buf = Buffer.allocUnsafe(5);
        buf[0] = 7;
        const days =
          typeof value === "number"
            ? Math.trunc(value)
            : Math.floor(Date.parse(String(value)) / 86_400_000);
        buf.writeInt32BE(days, 1);
        return buf;
      }
      case "JSON": {
        return Buffer.concat([Buffer.from([8]), encodeString(String(value))]);
      }
      case "NUMERIC": {
        return Buffer.concat([Buffer.from([9]), encodeString(String(value))]);
      }
      case "UUID": {
        const hex = String(value).replace(/-/g, "");
        const bytes = Buffer.from(hex, "hex");
        if (bytes.length !== 16) {
          throw new WireProtocolError(`Invalid UUID parameter: ${String(value)}`);
        }
        const header = Buffer.allocUnsafe(5);
        header[0] = 10;
        header.writeInt32BE(16, 1);
        return Buffer.concat([header, bytes]);
      }
    }
  }
  if (typeof param === "boolean") {
    return Buffer.from([4, param ? 1 : 0]);
  }
  if (typeof param === "number") {
    if (Number.isInteger(param) && Number.isSafeInteger(param)) {
      const buf = Buffer.allocUnsafe(9);
      buf[0] = 1;
      buf.writeBigInt64BE(BigInt(param), 1);
      return buf;
    }
    const buf = Buffer.allocUnsafe(9);
    buf[0] = 2;
    buf.writeDoubleBE(param, 1);
    return buf;
  }
  return Buffer.concat([Buffer.from([3]), encodeString(String(param))]);
}

export function buildExecPreparedFrame(
  stmtId: bigint | number,
  params: ExecParamValue[]
): Buffer {
  const header = Buffer.allocUnsafe(12);
  header.writeBigInt64BE(BigInt(stmtId), 0);
  header.writeInt32BE(params.length, 8);
  const encodedParams = params.map(encodeExecParam);
  return encodeFrame(OpCode.EXEC_PREPARED, Buffer.concat([header, ...encodedParams]));
}

export function buildCloseStmtFrame(stmtId: bigint | number): Buffer {
  const buf = Buffer.allocUnsafe(8);
  buf.writeBigInt64BE(BigInt(stmtId), 0);
  return encodeFrame(OpCode.CLOSE_STMT, buf);
}

export function buildQueryStreamFrame(sql: string, batchSize = 1000): Buffer {
  const sqlBuf = encodeString(sql);
  const sizeBuf = Buffer.allocUnsafe(4);
  sizeBuf.writeInt32BE(batchSize, 0);
  return encodeFrame(OpCode.QUERY_STREAM, Buffer.concat([sqlBuf, sizeBuf]));
}

export function buildFetchBatchFrame(cursorId: bigint | number, batchSize = 1000): Buffer {
  const buf = Buffer.allocUnsafe(12);
  buf.writeBigInt64BE(BigInt(cursorId), 0);
  buf.writeInt32BE(batchSize, 8);
  return encodeFrame(OpCode.FETCH_BATCH, buf);
}

export function buildCloseCursorFrame(cursorId: bigint | number): Buffer {
  const buf = Buffer.allocUnsafe(8);
  buf.writeBigInt64BE(BigInt(cursorId), 0);
  return encodeFrame(OpCode.CLOSE_CURSOR, buf);
}

class PayloadReader {
  private offset = 0;

  constructor(private readonly buf: Buffer) {}

  get remaining(): number {
    return this.buf.length - this.offset;
  }

  readByte(): number {
    if (this.remaining < 1) {
      throw new WireProtocolError("Truncated payload reading uint8");
    }
    const v = this.buf[this.offset];
    this.offset += 1;
    return v;
  }

  readInt32(): number {
    if (this.remaining < 4) {
      throw new WireProtocolError("Truncated payload reading int32");
    }
    const v = this.buf.readInt32BE(this.offset);
    this.offset += 4;
    return v;
  }

  readNonNegativeInt32(field: string): number {
    const v = this.readInt32();
    if (v < 0) {
      throw new WireProtocolError(`Negative ${field}: ${v}`);
    }
    return v;
  }

  readBigInt64(): bigint {
    if (this.remaining < 8) {
      throw new WireProtocolError("Truncated payload reading int64");
    }
    const v = this.buf.readBigInt64BE(this.offset);
    this.offset += 8;
    return v;
  }

  readInt64Number(): number {
    return Number(this.readBigInt64());
  }

  readDouble(): number {
    if (this.remaining < 8) {
      throw new WireProtocolError("Truncated payload reading float64");
    }
    const v = this.buf.readDoubleBE(this.offset);
    this.offset += 8;
    return v;
  }

  readString(): string {
    const len = this.readNonNegativeInt32("string length");
    if (len > this.remaining) {
      throw new WireProtocolError(
        `String length ${len} exceeds remaining payload bytes ${this.remaining}`
      );
    }
    if (len === 0) {
      return "";
    }
    const s = this.buf.toString("utf8", this.offset, this.offset + len);
    this.offset += len;
    return s;
  }

  readBytes(len: number): Buffer {
    if (len < 0 || len > this.remaining) {
      throw new WireProtocolError(
        `Byte length ${len} exceeds remaining payload bytes ${this.remaining}`
      );
    }
    const slice = this.buf.subarray(this.offset, this.offset + len);
    this.offset += len;
    return slice;
  }

  ensureConsumed(opName: string): void {
    if (this.remaining !== 0) {
      throw new WireProtocolError(`${opName} has ${this.remaining} trailing unread bytes`);
    }
  }
}

function tagToDataType(tag: number): WireDataType {
  switch (tag) {
    case 0:
      return "NULL";
    case 1:
      return "INT64";
    case 2:
      return "DOUBLE";
    case 3:
      return "VARCHAR";
    case 4:
      return "BOOL";
    case 5:
      return "BLOB";
    case 6:
      return "TIMESTAMP";
    case 7:
      return "DATE";
    case 8:
      return "JSON";
    case 9:
      return "NUMERIC";
    case 10:
      return "UUID";
    default:
      throw new WireProtocolError(`Unknown DataType tag: ${tag}`);
  }
}

function readWireCell(reader: PayloadReader): WireCell {
  const type = tagToDataType(reader.readByte());
  switch (type) {
    case "NULL":
      return { type: "NULL", value: null };
    case "INT64": {
      const bi = reader.readBigInt64();
      const val =
        bi >= BigInt(Number.MIN_SAFE_INTEGER) && bi <= BigInt(Number.MAX_SAFE_INTEGER)
          ? Number(bi)
          : bi.toString();
      return { type: "INT64", value: val };
    }
    case "DOUBLE":
      return { type: "DOUBLE", value: reader.readDouble() };
    case "VARCHAR":
      return { type: "VARCHAR", value: reader.readString() };
    case "BOOL":
      return { type: "BOOL", value: reader.readByte() !== 0 };
    case "BLOB": {
      const len = reader.readNonNegativeInt32("blob length");
      const bytes = reader.readBytes(len);
      return { type: "BLOB", value: `0x${bytes.toString("hex")}` };
    }
    case "TIMESTAMP": {
      const micros = reader.readBigInt64();
      const ms = Number(micros / 1000n);
      const iso = Number.isFinite(ms) ? new Date(ms).toISOString() : micros.toString();
      return { type: "TIMESTAMP", value: iso };
    }
    case "DATE": {
      const days = reader.readInt32();
      const d = new Date(days * 86_400_000);
      const isoDate = Number.isFinite(d.getTime()) ? d.toISOString().slice(0, 10) : String(days);
      return { type: "DATE", value: isoDate };
    }
    case "JSON":
      return { type: "JSON", value: reader.readString() };
    case "NUMERIC":
      return { type: "NUMERIC", value: reader.readString() };
    case "UUID": {
      const len = reader.readNonNegativeInt32("uuid length");
      const bytes = reader.readBytes(len);
      const hex = bytes.toString("hex");
      const formatted =
        hex.length === 32
          ? `${hex.slice(0, 8)}-${hex.slice(8, 12)}-${hex.slice(12, 16)}-${hex.slice(16, 20)}-${hex.slice(20)}`
          : hex;
      return { type: "UUID", value: formatted };
    }
  }
}

export function decodeResponseFrame(opCode: number, payload: Buffer): WireResponse {
  const reader = new PayloadReader(payload);

  switch (opCode) {
    case OpCode.PONG: {
      reader.ensureConsumed("PONG");
      return { type: "PONG" };
    }
    case OpCode.RESULT_SET: {
      const usedIndex = reader.readByte() !== 0;
      const elapsedMs = reader.readDouble();
      const numCols = reader.readNonNegativeInt32("numCols");
      const columns: string[] = [];
      for (let c = 0; c < numCols; c++) {
        columns.push(reader.readString());
      }
      const numRows = reader.readNonNegativeInt32("numRows");
      const rows: WireCell[][] = [];
      for (let r = 0; r < numRows; r++) {
        const row: WireCell[] = [];
        for (let c = 0; c < numCols; c++) {
          row.push(readWireCell(reader));
        }
        rows.push(row);
      }
      reader.ensureConsumed("RESULT_SET");
      return { type: "RESULT_SET", columns, rows, usedIndex, elapsedMs };
    }
    case OpCode.UPDATE_OK: {
      const affectedRows = reader.readInt64Number();
      const elapsedMs = reader.readDouble();
      const message = reader.readString();
      reader.ensureConsumed("UPDATE_OK");
      return { type: "UPDATE_OK", affectedRows, message, elapsedMs };
    }
    case OpCode.AUTH_OK: {
      const role = reader.readString();
      reader.ensureConsumed("AUTH_OK");
      return { type: "AUTH_OK", role };
    }
    case OpCode.FOLDER_LIST: {
      const resolvedFolder = reader.readString();
      const count = reader.readNonNegativeInt32("fileCount");
      const files: DbFileEntry[] = [];
      for (let i = 0; i < count; i++) {
        files.push({
          name: reader.readString(),
          fullPath: reader.readString(),
          sizeBytes: reader.readInt64Number(),
          lastModifiedMs: reader.readInt64Number(),
        });
      }
      reader.ensureConsumed("FOLDER_LIST");
      return { type: "FOLDER_LIST", resolvedFolder, files };
    }
    case OpCode.DB_OPENED: {
      const activePath = reader.readString();
      const isTemporary = reader.readByte() !== 0;
      reader.ensureConsumed("DB_OPENED");
      return { type: "DB_OPENED", activePath, isTemporary };
    }
    case OpCode.SCHEMA_INFO_RESPONSE: {
      const activePath = reader.readString();
      const isTemporary = reader.readByte() !== 0;
      const sizeBytes = reader.readInt64Number();

      const tableCount = reader.readNonNegativeInt32("tableCount");
      const tables: TableSchema[] = [];
      for (let t = 0; t < tableCount; t++) {
        const name = reader.readString();
        const colCount = reader.readNonNegativeInt32("colCount");
        const columns: ColumnSchema[] = [];
        for (let c = 0; c < colCount; c++) {
          columns.push({
            name: reader.readString(),
            type: tagToDataType(reader.readByte()),
            nullable: reader.readByte() !== 0,
            primaryKey: reader.readByte() !== 0,
            indexed: reader.readByte() !== 0,
          });
        }
        tables.push({ name, columns });
      }

      const indexCount = reader.readNonNegativeInt32("indexCount");
      const indexes: IndexSchema[] = [];
      for (let i = 0; i < indexCount; i++) {
        indexes.push({
          name: reader.readString(),
          tableName: reader.readString(),
          columnName: reader.readString(),
          keyType: tagToDataType(reader.readByte()),
          unique: reader.readByte() !== 0,
        });
      }

      const viewCount = reader.readNonNegativeInt32("viewCount");
      const views: ViewSchema[] = [];
      for (let v = 0; v < viewCount; v++) {
        views.push({
          name: reader.readString(),
          definition: reader.readString(),
        });
      }

      reader.ensureConsumed("SCHEMA_INFO_RESPONSE");
      return {
        type: "SCHEMA_INFO",
        schema: { activePath, isTemporary, sizeBytes, tables, indexes, views },
      };
    }
    case OpCode.DB_USERS_RESPONSE: {
      const usersJson = reader.readString();
      reader.ensureConsumed("DB_USERS_RESPONSE");
      return { type: "DB_USERS", usersJson };
    }
    case OpCode.STMT_PREPARED: {
      const stmtId = reader.readInt64Number();
      const paramCount = reader.readNonNegativeInt32("paramCount");
      reader.ensureConsumed("STMT_PREPARED");
      return { type: "STMT_PREPARED", stmtId, paramCount };
    }
    case OpCode.STMT_CLOSED: {
      reader.ensureConsumed("STMT_CLOSED");
      return { type: "STMT_CLOSED" };
    }
    case OpCode.STREAM_OPENED: {
      const cursorId = reader.readInt64Number();
      const usedIndex = reader.readByte() !== 0;
      const elapsedMs = reader.readDouble();
      const hasMore = reader.readByte() !== 0;
      const colCount = reader.readNonNegativeInt32("numCols");
      const columns: string[] = [];
      for (let c = 0; c < colCount; c++) {
        columns.push(reader.readString());
      }
      const rowCount = reader.readNonNegativeInt32("numRows");
      const rows: WireCell[][] = [];
      for (let r = 0; r < rowCount; r++) {
        const row: WireCell[] = [];
        for (let c = 0; c < colCount; c++) {
          row.push(readWireCell(reader));
        }
        rows.push(row);
      }
      reader.ensureConsumed("STREAM_OPENED");
      return { type: "STREAM_OPENED", cursorId, usedIndex, elapsedMs, hasMore, columns, rows };
    }
    case OpCode.BATCH_DATA: {
      throw new WireProtocolError("Use decodeBatchDataFrame(payload, numCols) for BATCH_DATA");
    }
    case OpCode.CURSOR_CLOSED: {
      reader.ensureConsumed("CURSOR_CLOSED");
      return { type: "CURSOR_CLOSED" };
    }
    case OpCode.SCOPE_SET: {
      const username = reader.readString();
      const role = reader.readString();
      reader.ensureConsumed("SCOPE_SET");
      return { type: "SCOPE_SET", username, role };
    }
    case OpCode.ERROR: {
      const errorCode = reader.readInt32();
      const message = reader.readString();
      reader.ensureConsumed("ERROR");
      return { type: "ERROR", errorCode, message };
    }
    default:
      throw new WireProtocolError(`Unexpected response OpCode: 0x${opCode.toString(16)}`);
  }
}

export function decodeBatchDataFrame(
  payload: Buffer,
  numCols: number
): { type: "BATCH_DATA"; hasMore: boolean; rows: WireCell[][] } {
  const reader = new PayloadReader(payload);
  const hasMore = reader.readByte() !== 0;
  const rowCount = reader.readNonNegativeInt32("numRows");
  const rows: WireCell[][] = [];
  for (let r = 0; r < rowCount; r++) {
    const row: WireCell[] = [];
    for (let c = 0; c < numCols; c++) {
      row.push(readWireCell(reader));
    }
    rows.push(row);
  }
  reader.ensureConsumed("BATCH_DATA");
  return { type: "BATCH_DATA", hasMore, rows };
}
