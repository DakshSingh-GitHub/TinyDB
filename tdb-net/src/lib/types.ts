export type WireDataType =
  | "NULL"
  | "INT64"
  | "DOUBLE"
  | "VARCHAR"
  | "BOOL"
  | "BLOB"
  | "TIMESTAMP"
  | "DATE"
  | "JSON"
  | "NUMERIC"
  | "UUID";

export interface WireCell {
  type: WireDataType;
  value: string | number | boolean | null;
}

export interface DbFileEntry {
  name: string;
  fullPath: string;
  sizeBytes: number;
  lastModifiedMs: number;
}

export interface ColumnSchema {
  name: string;
  type: WireDataType;
  nullable: boolean;
  primaryKey: boolean;
  indexed: boolean;
}

export interface TableSchema {
  name: string;
  columns: ColumnSchema[];
}

export interface IndexSchema {
  name: string;
  tableName: string;
  columnName: string;
  keyType: WireDataType;
  unique: boolean;
}

export interface ViewSchema {
  name: string;
  definition: string;
}

export interface SchemaInfo {
  activePath: string;
  isTemporary: boolean;
  sizeBytes: number;
  tables: TableSchema[];
  indexes: IndexSchema[];
  views: ViewSchema[];
}

export interface QueryResultPayload {
  kind: "result_set" | "update_ok" | "error";
  sql?: string;
  columns?: string[];
  rows?: WireCell[][];
  usedIndex?: boolean;
  affectedRows?: number;
  message?: string;
  errorCode?: number;
  elapsedMs: number;
  wireBytes?: number;
}

export interface WireEventLog {
  id: string;
  timestamp: string;
  op: string;
  target: string;
  status: "OK" | "ERROR";
  elapsedMs: number;
  detail: string;
}
