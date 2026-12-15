export type SqlTokenKind =
  | "comment"
  | "string"
  | "quoted"
  | "keyword"
  | "type"
  | "number"
  | "operator"
  | "plain";

export interface SqlToken {
  kind: SqlTokenKind;
  text: string;
}

export const SQL_KEYWORDS = [
  "SELECT",
  "FROM",
  "WHERE",
  "INSERT",
  "INTO",
  "VALUES",
  "UPDATE",
  "SET",
  "DELETE",
  "CREATE",
  "DROP",
  "ALTER",
  "TABLE",
  "INDEX",
  "VIEW",
  "ON",
  "PRIMARY",
  "KEY",
  "NOT",
  "NULL",
  "UNIQUE",
  "AS",
  "AND",
  "OR",
  "IN",
  "IS",
  "LIKE",
  "BETWEEN",
  "ORDER",
  "BY",
  "ASC",
  "DESC",
  "LIMIT",
  "OFFSET",
  "JOIN",
  "INNER",
  "LEFT",
  "RIGHT",
  "OUTER",
  "CROSS",
  "GROUP",
  "HAVING",
  "DISTINCT",
  "COUNT",
  "SUM",
  "AVG",
  "MIN",
  "MAX",
  "BEGIN",
  "COMMIT",
  "ROLLBACK",
  "TRANSACTION",
  "ISOLATION",
  "LEVEL",
  "SERIALIZABLE",
  "READ",
  "COMMITTED",
  "EXPLAIN",
  "IF",
  "EXISTS",
  "DEFAULT",
  "TRUE",
  "FALSE",
  "SHOW",
  "TABLES",
  "USER",
  "PASSWORD",
  "ROLE",
] as const;

export const SQL_TYPES = [
  "INT",
  "INTEGER",
  "INT64",
  "BIGINT",
  "SMALLINT",
  "DOUBLE",
  "FLOAT",
  "REAL",
  "DECIMAL",
  "NUMERIC",
  "VARCHAR",
  "TEXT",
  "CHAR",
  "BOOL",
  "BOOLEAN",
] as const;

const KEYWORDS = new Set<string>(SQL_KEYWORDS);
const TYPES = new Set<string>(SQL_TYPES);

export function tokenizeSql(sql: string): SqlToken[] {
  const tokens: SqlToken[] = [];
  let i = 0;
  const len = sql.length;

  while (i < len) {
    const ch = sql[i];
    const next = i + 1 < len ? sql[i + 1] : "";

    // Line comment: -- ...
    if (ch === "-" && next === "-") {
      const start = i;
      i += 2;
      while (i < len && sql[i] !== "\n") {
        i++;
      }
      tokens.push({ kind: "comment", text: sql.slice(start, i) });
      continue;
    }

    // Block comment: /* ... */
    if (ch === "/" && next === "*") {
      const start = i;
      i += 2;
      while (i < len && !(sql[i] === "*" && sql[i + 1] === "/")) {
        i++;
      }
      if (i < len) i += 2;
      tokens.push({ kind: "comment", text: sql.slice(start, i) });
      continue;
    }

    // Single-quoted string
    if (ch === "'") {
      const start = i;
      i++;
      while (i < len) {
        if (sql[i] === "'") {
          if (sql[i + 1] === "'") {
            i += 2;
          } else {
            i++;
            break;
          }
        } else {
          i++;
        }
      }
      tokens.push({ kind: "string", text: sql.slice(start, i) });
      continue;
    }

    // Double-quoted identifier
    if (ch === '"') {
      const start = i;
      i++;
      while (i < len) {
        if (sql[i] === '"') {
          if (sql[i + 1] === '"') {
            i += 2;
          } else {
            i++;
            break;
          }
        } else {
          i++;
        }
      }
      tokens.push({ kind: "quoted", text: sql.slice(start, i) });
      continue;
    }

    // Numbers
    if (ch >= "0" && ch <= "9") {
      const start = i;
      i++;
      while (i < len && ((sql[i] >= "0" && sql[i] <= "9") || sql[i] === ".")) {
        i++;
      }
      tokens.push({ kind: "number", text: sql.slice(start, i) });
      continue;
    }

    // Identifiers / Keywords / Types
    if ((ch >= "a" && ch <= "z") || (ch >= "A" && ch <= "Z") || ch === "_") {
      const start = i;
      i++;
      while (
        i < len &&
        ((sql[i] >= "a" && sql[i] <= "z") ||
          (sql[i] >= "A" && sql[i] <= "Z") ||
          (sql[i] >= "0" && sql[i] <= "9") ||
          sql[i] === "_")
      ) {
        i++;
      }
      const word = sql.slice(start, i);
      const upper = word.toUpperCase();
      if (KEYWORDS.has(upper)) {
        tokens.push({ kind: "keyword", text: word });
      } else if (TYPES.has(upper)) {
        tokens.push({ kind: "type", text: word });
      } else {
        tokens.push({ kind: "plain", text: word });
      }
      continue;
    }

    // Operators & punctuation
    if ("=<>!+-*/;,().".includes(ch)) {
      tokens.push({ kind: "operator", text: ch });
      i++;
      continue;
    }

    // Whitespace & other characters (group contiguous for fewer DOM nodes)
    const start = i;
    i++;
    while (
      i < len &&
      !(
        (sql[i] === "-" && sql[i + 1] === "-") ||
        (sql[i] === "/" && sql[i + 1] === "*") ||
        sql[i] === "'" ||
        sql[i] === '"' ||
        (sql[i] >= "0" && sql[i] <= "9") ||
        (sql[i] >= "a" && sql[i] <= "z") ||
        (sql[i] >= "A" && sql[i] <= "Z") ||
        sql[i] === "_" ||
        "=<>!+-*/;,().".includes(sql[i])
      )
    ) {
      i++;
    }
    tokens.push({ kind: "plain", text: sql.slice(start, i) });
  }

  return tokens;
}
