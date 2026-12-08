export const DEFAULT_HOST = '127.0.0.1';
export const DEFAULT_PORT = 9090;
const STORAGE_KEY = 'tinydb-studio:target';

export interface TargetConfig {
  host: string;
  port: number;
}

export function parseTargetString(input: string): TargetConfig | null {
  const trimmed = input.trim();
  if (!trimmed) return null;

  const lastColon = trimmed.lastIndexOf(':');
  if (lastColon === -1) {
    return { host: trimmed, port: DEFAULT_PORT };
  }

  const host = trimmed.slice(0, lastColon).trim();
  const portStr = trimmed.slice(lastColon + 1).trim();
  const port = Number.parseInt(portStr, 10);
  if (!host || !Number.isFinite(port) || port < 1 || port > 65535) {
    return null;
  }
  return { host, port };
}

export function loadSavedTarget(): TargetConfig {
  if (typeof window === 'undefined') {
    return { host: DEFAULT_HOST, port: DEFAULT_PORT };
  }
  try {
    const raw = window.localStorage.getItem(STORAGE_KEY);
    if (!raw) return { host: DEFAULT_HOST, port: DEFAULT_PORT };
    const parsed = JSON.parse(raw) as Partial<TargetConfig>;
    if (
      typeof parsed.host === 'string' &&
      parsed.host.trim().length > 0 &&
      typeof parsed.port === 'number' &&
      parsed.port >= 1 &&
      parsed.port <= 65535
    ) {
      return { host: parsed.host.trim(), port: parsed.port };
    }
  } catch {
    // ignore corrupted localStorage
  }
  return { host: DEFAULT_HOST, port: DEFAULT_PORT };
}

export function saveTarget(host: string, port: number): void {
  if (typeof window === 'undefined') return;
  try {
    window.localStorage.setItem(STORAGE_KEY, JSON.stringify({ host, port }));
  } catch {
    // ignore storage quota errors
  }
}

export function targetHeaders(host: string, port: number): Record<string, string> {
  return {
    'x-tinydb-host': host,
    'x-tinydb-port': String(port),
  };
}

export interface SqlPreset {
  id: string;
  label: string;
  tag: string;
  sql: string;
}

export const SQL_PRESETS: SqlPreset[] = [
  {
    id: 'quickstart-books',
    label: 'Quickstart Books',
    tag: 'DDL + DML',
    sql: `CREATE TABLE IF NOT EXISTS books (
    id INT PRIMARY KEY,
    title VARCHAR(100) NOT NULL,
    pages INT,
    rating DOUBLE,
    in_print BOOL
);

INSERT INTO books VALUES
    (1, 'Designing Data-Intensive Apps', 616, 4.9, true),
    (2, 'Database Internals', 376, 4.8, true),
    (3, 'Architecture of a Database System', 120, 4.6, false);

SELECT id, title, pages, rating, in_print FROM books ORDER BY id ASC;`,
  },
  {
    id: 'mvcc-rollback',
    label: 'MVCC Rollback Demo',
    tag: 'TXN',
    sql: `BEGIN;
INSERT INTO books VALUES (99, 'Uncommitted Draft', 42, 3.1, false);
SELECT id, title FROM books WHERE id = 99;
ROLLBACK;
SELECT id, title FROM books ORDER BY id ASC;`,
  },
  {
    id: 'index-range-scan',
    label: 'Index Range Scan',
    tag: 'B+TREE',
    sql: `CREATE TABLE IF NOT EXISTS products (
    id INT PRIMARY KEY,
    name VARCHAR(64) NOT NULL,
    category VARCHAR(32),
    price DOUBLE NOT NULL,
    in_stock BOOL
);

CREATE INDEX idx_products_price ON products (price);

INSERT INTO products VALUES
    (1, 'Mechanical Keyboard', 'Peripherals', 129.99, true),
    (2, '4K Monitor', 'Displays', 399.50, true),
    (3, 'USB-C Hub', 'Accessories', 45.00, true),
    (4, 'NVMe SSD 2TB', 'Storage', 159.00, false),
    (5, 'Ergonomic Mouse', 'Peripherals', 79.95, true);

SELECT id, name, price
FROM products
WHERE price >= 50.0 AND price <= 200.0
ORDER BY price ASC;`,
  },
  {
    id: 'savepoint-demo',
    label: '2PC / Savepoint',
    tag: 'SAVEPOINT',
    sql: `BEGIN;
INSERT INTO books VALUES (10, 'Transactional Storage', 280, 4.7, true);
SAVEPOINT sp_alpha;
INSERT INTO books VALUES (11, 'Ephemeral Row', 10, 1.0, false);
ROLLBACK TO SAVEPOINT sp_alpha;
COMMIT;
SELECT id, title FROM books WHERE id >= 10 ORDER BY id ASC;`,
  },
  {
    id: 'explain-plan',
    label: 'Explain Plan',
    tag: 'PLANNER',
    sql: `EXPLAIN SELECT id, name, price FROM products WHERE price >= 50.0 AND price <= 200.0;`,
  },
];

/**
 * Splits a SQL script into individual statements, stripping line comments (-- ...).
 */
export function splitSqlStatements(script: string): string[] {
  const statements: string[] = [];
  let current = '';
  let inSingleQuote = false;
  let i = 0;

  while (i < script.length) {
    const ch = script[i];
    const next = script[i + 1];

    if (!inSingleQuote && ch === '-' && next === '-') {
      while (i < script.length && script[i] !== '\n') {
        i++;
      }
      continue;
    }

    if (ch === "'") {
      inSingleQuote = !inSingleQuote;
      current += ch;
      i++;
      continue;
    }

    if (!inSingleQuote && ch === ';') {
      const trimmed = current.trim();
      if (trimmed.length > 0) {
        statements.push(trimmed + ';');
      }
      current = '';
      i++;
      continue;
    }

    current += ch;
    i++;
  }

  const tail = current.trim();
  if (tail.length > 0) {
    statements.push(tail.endsWith(';') ? tail : tail + ';');
  }

  return statements;
}
