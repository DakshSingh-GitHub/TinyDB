import net from 'node:net';

export const MAGIC = 0x54;
export const VERSION = 0x01;
export const HEADER_SIZE = 7;
export const MAX_PAYLOAD_LENGTH = 16 * 1024 * 1024;

export const OpCode = {
  PING: 0x01,
  QUERY: 0x02,
  CHECKPOINT: 0x03,
  CLOSE: 0x04,
  PONG: 0x81,
  RESULT_SET: 0x82,
  UPDATE_OK: 0x83,
  ERROR: 0xff,
} as const;

export const DataTypeTag = {
  NULL: 0,
  INT64: 1,
  DOUBLE: 2,
  VARCHAR: 3,
  BOOL: 4,
} as const;

export type WireColumnType = 'INT64' | 'DOUBLE' | 'VARCHAR' | 'BOOL' | 'NULL';

export interface WireCell {
  type: WireColumnType;
  value: string | number | boolean | null;
}

export interface QueryResult {
  ok: boolean;
  type: 'RESULT_SET' | 'UPDATE_OK' | 'PONG' | 'ERROR';
  columns: string[];
  columnTypes: WireColumnType[];
  rows: WireCell[][];
  affectedRows: number;
  message: string;
  errorCode?: number;
  usedIndex: boolean;
  elapsedMs: number;
  frameBytesOut: number;
  frameBytesIn: number;
  requestHeaderHex: string;
  responseHeaderHex: string;
}

export interface HealthResult {
  connected: boolean;
  host: string;
  port: number;
  latencyMs?: number;
  reason?: string;
  requestHeaderHex?: string;
  responseHeaderHex?: string;
}

export interface StressResult {
  concurrency: number;
  mode: 'ping' | 'select';
  succeeded: number;
  failed: number;
  totalMs: number;
  qps: number;
  minMs: number;
  avgMs: number;
  p95Ms: number;
  maxMs: number;
  latenciesMs: number[];
  sampleErrors: string[];
}

interface RawFrame {
  opCode: number;
  payload: Buffer;
  headerHex: string;
  totalBytes: number;
}

function toHex(buf: Buffer): string {
  return Array.from(buf)
    .map((b) => b.toString(16).padStart(2, '0').toUpperCase())
    .join(' ');
}

export function encodeFrame(opCode: number, payload: Buffer = Buffer.alloc(0)): {
  frame: Buffer;
  headerHex: string;
} {
  if (payload.length > MAX_PAYLOAD_LENGTH) {
    throw new Error(`Payload length ${payload.length} exceeds max ${MAX_PAYLOAD_LENGTH}`);
  }
  const header = Buffer.allocUnsafe(HEADER_SIZE);
  header[0] = MAGIC;
  header[1] = VERSION;
  header[2] = opCode & 0xff;
  header.writeInt32BE(payload.length, 3);
  const frame = payload.length > 0 ? Buffer.concat([header, payload]) : header;
  return { frame, headerHex: toHex(header) };
}

function readInt64BE(buf: Buffer, offset: number): number | string {
  const big = buf.readBigInt64BE(offset);
  if (big >= BigInt(Number.MIN_SAFE_INTEGER) && big <= BigInt(Number.MAX_SAFE_INTEGER)) {
    return Number(big);
  }
  return big.toString();
}

function readPrefixedString(buf: Buffer, state: { offset: number }): string {
  if (state.offset + 4 > buf.length) {
    throw new Error('Truncated string length in TinyDB wire payload');
  }
  const len = buf.readInt32BE(state.offset);
  state.offset += 4;
  if (len < 0 || state.offset + len > buf.length) {
    throw new Error(`Invalid string length ${len} in TinyDB wire payload`);
  }
  const str = buf.toString('utf8', state.offset, state.offset + len);
  state.offset += len;
  return str;
}

function decodeResultSet(
  payload: Buffer,
  frameBytesOut: number,
  frameBytesIn: number,
  requestHeaderHex: string,
  responseHeaderHex: string,
): QueryResult {
  const state = { offset: 0 };
  if (payload.length < 1 + 8 + 4 + 4) {
    throw new Error('Truncated RESULT_SET payload');
  }

  const usedIndex = payload[state.offset] !== 0;
  state.offset += 1;

  const elapsedMs = payload.readDoubleBE(state.offset);
  state.offset += 8;

  const numCols = payload.readInt32BE(state.offset);
  state.offset += 4;
  if (numCols < 0) {
    throw new Error(`Negative numCols: ${numCols}`);
  }

  const columns: string[] = [];
  for (let c = 0; c < numCols; c++) {
    columns.push(readPrefixedString(payload, state));
  }

  if (state.offset + 4 > payload.length) {
    throw new Error('Truncated numRows in RESULT_SET');
  }
  const numRows = payload.readInt32BE(state.offset);
  state.offset += 4;
  if (numRows < 0) {
    throw new Error(`Negative numRows: ${numRows}`);
  }

  const columnTypes: WireColumnType[] = new Array(numCols).fill('NULL');
  const rows: WireCell[][] = [];

  for (let r = 0; r < numRows; r++) {
    const row: WireCell[] = [];
    for (let c = 0; c < numCols; c++) {
      if (state.offset >= payload.length) {
        throw new Error('Truncated cell tag in RESULT_SET');
      }
      const tag = payload[state.offset++];
      switch (tag) {
        case DataTypeTag.NULL:
          row.push({ type: 'NULL', value: null });
          break;
        case DataTypeTag.INT64: {
          if (state.offset + 8 > payload.length) throw new Error('Truncated INT64 cell');
          const val = readInt64BE(payload, state.offset);
          state.offset += 8;
          if (columnTypes[c] === 'NULL') columnTypes[c] = 'INT64';
          row.push({ type: 'INT64', value: val });
          break;
        }
        case DataTypeTag.DOUBLE: {
          if (state.offset + 8 > payload.length) throw new Error('Truncated DOUBLE cell');
          const val = payload.readDoubleBE(state.offset);
          state.offset += 8;
          if (columnTypes[c] === 'NULL') columnTypes[c] = 'DOUBLE';
          row.push({ type: 'DOUBLE', value: val });
          break;
        }
        case DataTypeTag.VARCHAR: {
          const val = readPrefixedString(payload, state);
          if (columnTypes[c] === 'NULL') columnTypes[c] = 'VARCHAR';
          row.push({ type: 'VARCHAR', value: val });
          break;
        }
        case DataTypeTag.BOOL: {
          if (state.offset + 1 > payload.length) throw new Error('Truncated BOOL cell');
          const val = payload[state.offset++] !== 0;
          if (columnTypes[c] === 'NULL') columnTypes[c] = 'BOOL';
          row.push({ type: 'BOOL', value: val });
          break;
        }
        default:
          throw new Error(`Unknown DataType tag: ${tag}`);
      }
    }
    rows.push(row);
  }

  return {
    ok: true,
    type: 'RESULT_SET',
    columns,
    columnTypes,
    rows,
    affectedRows: rows.length,
    message: `${rows.length} row(s) returned`,
    usedIndex,
    elapsedMs,
    frameBytesOut,
    frameBytesIn,
    requestHeaderHex,
    responseHeaderHex,
  };
}

function decodeUpdateOk(
  payload: Buffer,
  frameBytesOut: number,
  frameBytesIn: number,
  requestHeaderHex: string,
  responseHeaderHex: string,
): QueryResult {
  if (payload.length < 20) {
    throw new Error('Truncated UPDATE_OK payload');
  }
  const affectedRaw = readInt64BE(payload, 0);
  const affectedRows = typeof affectedRaw === 'number' ? affectedRaw : Number(affectedRaw);
  const elapsedMs = payload.readDoubleBE(8);
  const state = { offset: 16 };
  const message = readPrefixedString(payload, state);

  return {
    ok: true,
    type: 'UPDATE_OK',
    columns: [],
    columnTypes: [],
    rows: [],
    affectedRows,
    message,
    usedIndex: false,
    elapsedMs,
    frameBytesOut,
    frameBytesIn,
    requestHeaderHex,
    responseHeaderHex,
  };
}

function decodeError(
  payload: Buffer,
  frameBytesOut: number,
  frameBytesIn: number,
  requestHeaderHex: string,
  responseHeaderHex: string,
): QueryResult {
  if (payload.length < 8) {
    throw new Error('Truncated ERROR payload');
  }
  const errorCode = payload.readInt32BE(0);
  const state = { offset: 4 };
  const message = readPrefixedString(payload, state);

  return {
    ok: false,
    type: 'ERROR',
    columns: [],
    columnTypes: [],
    rows: [],
    affectedRows: 0,
    errorCode,
    message,
    usedIndex: false,
    elapsedMs: 0,
    frameBytesOut,
    frameBytesIn,
    requestHeaderHex,
    responseHeaderHex,
  };
}

class TinyDBSocketClient {
  readonly host: string;
  readonly port: number;
  private socket: net.Socket | null = null;
  private rxBuffer: Buffer = Buffer.alloc(0);
  private pendingWaiter: {
    resolve: (frame: RawFrame) => void;
    reject: (err: Error) => void;
  } | null = null;
  private queue: Promise<unknown> = Promise.resolve();
  lastUsedAt = Date.now();

  constructor(host: string, port: number) {
    this.host = host;
    this.port = port;
  }

  isConnected(): boolean {
    return this.socket !== null && !this.socket.destroyed && this.socket.writable;
  }

  async connect(connectTimeoutMs = 2000): Promise<void> {
    if (this.isConnected()) return;

    await new Promise<void>((resolve, reject) => {
      const sock = new net.Socket();
      let settled = false;

      const timer = setTimeout(() => {
        if (!settled) {
          settled = true;
          sock.destroy();
          reject(new Error(`ETIMEDOUT ${this.host}:${this.port} (${connectTimeoutMs}ms)`));
        }
      }, connectTimeoutMs);

      sock.once('connect', () => {
        if (!settled) {
          settled = true;
          clearTimeout(timer);
          sock.setNoDelay(true);
          this.socket = sock;
          this.rxBuffer = Buffer.alloc(0);
          this.attachListeners(sock);
          resolve();
        }
      });

      sock.once('error', (err) => {
        if (!settled) {
          settled = true;
          clearTimeout(timer);
          sock.destroy();
          reject(err);
        }
      });

      sock.connect(this.port, this.host);
    });
  }

  private attachListeners(sock: net.Socket): void {
    sock.on('data', (chunk: Buffer) => {
      this.rxBuffer = this.rxBuffer.length > 0 ? Buffer.concat([this.rxBuffer, chunk]) : chunk;
      this.tryDispatchFrame();
    });

    sock.on('error', (err) => {
      if (this.pendingWaiter) {
        const w = this.pendingWaiter;
        this.pendingWaiter = null;
        w.reject(err);
      }
    });

    sock.on('close', () => {
      this.socket = null;
      if (this.pendingWaiter) {
        const w = this.pendingWaiter;
        this.pendingWaiter = null;
        w.reject(new Error('TinyDB TCP socket closed unexpectedly'));
      }
    });
  }

  private tryDispatchFrame(): void {
    if (!this.pendingWaiter) return;
    if (this.rxBuffer.length < HEADER_SIZE) return;

    const magic = this.rxBuffer[0];
    const version = this.rxBuffer[1];
    if (magic !== MAGIC) {
      const w = this.pendingWaiter;
      this.pendingWaiter = null;
      this.destroy();
      w.reject(new Error(`Invalid wire magic byte: 0x${magic.toString(16)}`));
      return;
    }
    if (version !== VERSION) {
      const w = this.pendingWaiter;
      this.pendingWaiter = null;
      this.destroy();
      w.reject(new Error(`Unsupported wire protocol version: ${version}`));
      return;
    }

    const opCode = this.rxBuffer[2];
    const payloadLength = this.rxBuffer.readInt32BE(3);
    if (payloadLength < 0 || payloadLength > MAX_PAYLOAD_LENGTH) {
      const w = this.pendingWaiter;
      this.pendingWaiter = null;
      this.destroy();
      w.reject(new Error(`Invalid frame payload length: ${payloadLength}`));
      return;
    }

    const totalBytes = HEADER_SIZE + payloadLength;
    if (this.rxBuffer.length < totalBytes) return;

    const headerHex = toHex(this.rxBuffer.subarray(0, HEADER_SIZE));
    const payload = Buffer.from(this.rxBuffer.subarray(HEADER_SIZE, totalBytes));
    this.rxBuffer = this.rxBuffer.subarray(totalBytes);

    const w = this.pendingWaiter;
    this.pendingWaiter = null;
    w.resolve({ opCode, payload, headerHex, totalBytes });
  }

  async sendAndReceive(
    opCode: number,
    payload: Buffer = Buffer.alloc(0),
    ioTimeoutMs = 15000,
  ): Promise<{ raw: RawFrame; frameBytesOut: number; requestHeaderHex: string }> {
    const run = async () => {
      this.lastUsedAt = Date.now();
      if (!this.isConnected()) {
        await this.connect(2000);
      }
      const sock = this.socket!;
      const { frame, headerHex } = encodeFrame(opCode, payload);

      const raw = await new Promise<RawFrame>((resolve, reject) => {
        const timer = setTimeout(() => {
          if (this.pendingWaiter) {
            this.pendingWaiter = null;
            this.destroy();
            reject(new Error(`Wire response timeout after ${ioTimeoutMs}ms`));
          }
        }, ioTimeoutMs);

        this.pendingWaiter = {
          resolve: (f) => {
            clearTimeout(timer);
            resolve(f);
          },
          reject: (e) => {
            clearTimeout(timer);
            reject(e);
          },
        };

        sock.write(frame, (err) => {
          if (err && this.pendingWaiter) {
            clearTimeout(timer);
            this.pendingWaiter = null;
            reject(err);
          }
        });

        this.tryDispatchFrame();
      });

      this.lastUsedAt = Date.now();
      return { raw, frameBytesOut: frame.length, requestHeaderHex: headerHex };
    };

    const next = this.queue.then(run, run);
    this.queue = next.catch(() => {});
    return next;
  }

  async closeGracefully(): Promise<void> {
    if (this.isConnected() && this.socket) {
      try {
        const { frame } = encodeFrame(OpCode.CLOSE);
        this.socket.write(frame);
      } catch {
        // ignore write errors on close
      }
    }
    this.destroy();
  }

  destroy(): void {
    if (this.socket) {
      this.socket.removeAllListeners();
      this.socket.destroy();
      this.socket = null;
    }
    this.rxBuffer = Buffer.alloc(0);
  }
}

// Persist session map across Next.js HMR reloads
const globalForTinyDB = globalThis as unknown as {
  __tinydbSessions?: Map<string, TinyDBSocketClient>;
  __tinydbCleanupStarted?: boolean;
};

const sessions: Map<string, TinyDBSocketClient> =
  globalForTinyDB.__tinydbSessions ?? new Map<string, TinyDBSocketClient>();
globalForTinyDB.__tinydbSessions = sessions;

const IDLE_TTL_MS = 10 * 60 * 1000;

if (!globalForTinyDB.__tinydbCleanupStarted) {
  globalForTinyDB.__tinydbCleanupStarted = true;
  const interval = setInterval(() => {
    const now = Date.now();
    for (const [key, client] of sessions.entries()) {
      if (now - client.lastUsedAt > IDLE_TTL_MS || !client.isConnected()) {
        client.destroy();
        sessions.delete(key);
      }
    }
  }, 60_000);
  interval.unref();
}

function sessionKey(host: string, port: number, sessionId: string): string {
  return `${host}:${port}::${sessionId}`;
}

export function resolveTarget(headers: Headers): { host: string; port: number } {
  const rawHost = headers.get('x-tinydb-host')?.trim();
  const rawPort = headers.get('x-tinydb-port')?.trim();

  const host = rawHost && rawHost.length > 0 ? rawHost : process.env.TINYDB_HOST || '127.0.0.1';
  const parsedPort = rawPort ? Number.parseInt(rawPort, 10) : Number.parseInt(process.env.TINYDB_PORT || '9090', 10);
  const port = Number.isFinite(parsedPort) && parsedPort >= 1 && parsedPort <= 65535 ? parsedPort : 9090;

  return { host, port };
}

export async function pingTarget(host: string, port: number, timeoutMs = 1500): Promise<HealthResult> {
  const client = new TinyDBSocketClient(host, port);
  const start = performance.now();
  try {
    await client.connect(timeoutMs);
    const { raw, requestHeaderHex } = await client.sendAndReceive(OpCode.PING, Buffer.alloc(0), timeoutMs);
    const latencyMs = Number((performance.now() - start).toFixed(2));
    await client.closeGracefully();

    if (raw.opCode !== OpCode.PONG) {
      return {
        connected: false,
        host,
        port,
        reason: `Unexpected opcode 0x${raw.opCode.toString(16)} (expected PONG 0x81)`,
      };
    }

    return {
      connected: true,
      host,
      port,
      latencyMs,
      requestHeaderHex,
      responseHeaderHex: raw.headerHex,
    };
  } catch (err) {
    client.destroy();
    const message = err instanceof Error ? err.message : String(err);
    return {
      connected: false,
      host,
      port,
      reason: message,
    };
  }
}

export async function executeQuery(
  host: string,
  port: number,
  sessionId: string,
  sql: string,
): Promise<QueryResult> {
  const key = sessionKey(host, port, sessionId);
  let client = sessions.get(key);
  if (!client || !client.isConnected()) {
    client?.destroy();
    client = new TinyDBSocketClient(host, port);
    await client.connect(2000);
    sessions.set(key, client);
  }

  const payload = Buffer.from(sql, 'utf8');
  let response: { raw: RawFrame; frameBytesOut: number; requestHeaderHex: string };
  try {
    response = await client.sendAndReceive(OpCode.QUERY, payload);
  } catch (err) {
    // Drop broken socket so next call reconnects cleanly
    client.destroy();
    sessions.delete(key);
    throw err;
  }

  const { raw, frameBytesOut, requestHeaderHex } = response;
  const frameBytesIn = raw.totalBytes;

  switch (raw.opCode) {
    case OpCode.RESULT_SET:
      return decodeResultSet(raw.payload, frameBytesOut, frameBytesIn, requestHeaderHex, raw.headerHex);
    case OpCode.UPDATE_OK:
      return decodeUpdateOk(raw.payload, frameBytesOut, frameBytesIn, requestHeaderHex, raw.headerHex);
    case OpCode.ERROR:
      return decodeError(raw.payload, frameBytesOut, frameBytesIn, requestHeaderHex, raw.headerHex);
    default:
      throw new Error(`Unexpected response opcode 0x${raw.opCode.toString(16)}`);
  }
}

export async function sendCheckpoint(host: string, port: number): Promise<QueryResult> {
  const client = new TinyDBSocketClient(host, port);
  try {
    await client.connect(2000);
    const { raw, frameBytesOut, requestHeaderHex } = await client.sendAndReceive(OpCode.CHECKPOINT);
    await client.closeGracefully();

    if (raw.opCode === OpCode.UPDATE_OK) {
      return decodeUpdateOk(raw.payload, frameBytesOut, raw.totalBytes, requestHeaderHex, raw.headerHex);
    }
    if (raw.opCode === OpCode.ERROR) {
      return decodeError(raw.payload, frameBytesOut, raw.totalBytes, requestHeaderHex, raw.headerHex);
    }
    throw new Error(`Unexpected CHECKPOINT response opcode 0x${raw.opCode.toString(16)}`);
  } catch (err) {
    client.destroy();
    throw err;
  }
}

export async function resetSession(host: string, port: number, sessionId: string): Promise<{
  ok: boolean;
  sessionId: string;
  message: string;
}> {
  const key = sessionKey(host, port, sessionId);
  const existing = sessions.get(key);
  if (existing) {
    await existing.closeGracefully();
    sessions.delete(key);
  }

  const fresh = new TinyDBSocketClient(host, port);
  await fresh.connect(2000);
  await fresh.sendAndReceive(OpCode.PING, Buffer.alloc(0), 2000);
  sessions.set(key, fresh);

  return {
    ok: true,
    sessionId,
    message: `Session "${sessionId}" reconnected on ${host}:${port} (server rolled back any uncommitted transaction).`,
  };
}

export async function runStressTest(
  host: string,
  port: number,
  concurrency: number,
  mode: 'ping' | 'select',
  sql = 'SELECT 1;',
): Promise<StressResult> {
  const clamped = Math.max(1, Math.min(200, Math.floor(concurrency)));
  const latenciesMs: number[] = [];
  const sampleErrors: string[] = [];
  let succeeded = 0;
  let failed = 0;

  const overallStart = performance.now();

  await Promise.all(
    Array.from({ length: clamped }, async () => {
      const client = new TinyDBSocketClient(host, port);
      const t0 = performance.now();
      try {
        await client.connect(3000);
        if (mode === 'ping') {
          const { raw } = await client.sendAndReceive(OpCode.PING, Buffer.alloc(0), 5000);
          if (raw.opCode !== OpCode.PONG) {
            throw new Error(`Expected PONG, got 0x${raw.opCode.toString(16)}`);
          }
        } else {
          const { raw } = await client.sendAndReceive(OpCode.QUERY, Buffer.from(sql, 'utf8'), 5000);
          if (raw.opCode === OpCode.ERROR) {
            const errRes = decodeError(raw.payload, 0, 0, '', '');
            throw new Error(errRes.message);
          }
        }
        await client.closeGracefully();
        latenciesMs.push(Number((performance.now() - t0).toFixed(2)));
        succeeded++;
      } catch (err) {
        client.destroy();
        failed++;
        if (sampleErrors.length < 5) {
          sampleErrors.push(err instanceof Error ? err.message : String(err));
        }
      }
    }),
  );

  const totalMs = Number((performance.now() - overallStart).toFixed(2));
  const sorted = [...latenciesMs].sort((a, b) => a - b);
  const minMs = sorted.length > 0 ? sorted[0] : 0;
  const maxMs = sorted.length > 0 ? sorted[sorted.length - 1] : 0;
  const avgMs =
    sorted.length > 0
      ? Number((sorted.reduce((acc, v) => acc + v, 0) / sorted.length).toFixed(2))
      : 0;
  const p95Index = sorted.length > 0 ? Math.min(sorted.length - 1, Math.floor(sorted.length * 0.95)) : 0;
  const p95Ms = sorted.length > 0 ? sorted[p95Index] : 0;
  const qps = totalMs > 0 ? Number(((succeeded / totalMs) * 1000).toFixed(1)) : 0;

  return {
    concurrency: clamped,
    mode,
    succeeded,
    failed,
    totalMs,
    qps,
    minMs,
    avgMs,
    p95Ms,
    maxMs,
    latenciesMs,
    sampleErrors,
  };
}
