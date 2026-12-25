#!/usr/bin/env bash
set -euo pipefail

export TINYDB_AUTH_DIR="${TINYDB_AUTH_DIR:-/data/.tinydb}"
export TINYDB_HOSTED="${TINYDB_HOSTED:-true}"
export TINYDB_HOST="${TINYDB_HOST:-127.0.0.1}"
export TINYDB_PORT="${TINYDB_PORT:-9090}"
export PORT="${PORT:-8080}"
export HOSTNAME="0.0.0.0"

mkdir -p /data "${TINYDB_AUTH_DIR}"

# Seed sample database if not already present in TINYDB_AUTH_DIR
if [[ ! -f "${TINYDB_AUTH_DIR}/sample.db" && -f /opt/tinydb/seed/sample.db ]]; then
  cp /opt/tinydb/seed/sample.db "${TINYDB_AUTH_DIR}/sample.db"
  if [[ -f /opt/tinydb/seed/sample.db.wal ]]; then
    cp /opt/tinydb/seed/sample.db.wal "${TINYDB_AUTH_DIR}/sample.db.wal"
  fi
fi

java --enable-native-access=ALL-UNNAMED \
  -jar /opt/tinydb/tinydb-server.jar \
  --db "${TINYDB_AUTH_DIR}/sample.db" \
  --lib /opt/tinydb/lib/libtinydb.so \
  --host 127.0.0.1 \
  --port "${TINYDB_PORT}" &
TINYDB_PID=$!

# Wait until TinyDB TCP server is accepting connections on 127.0.0.1:9090
node -e '
const net = require("node:net");
const port = Number(process.env.TINYDB_PORT || 9090);
const deadline = Date.now() + 20000;
function probe() {
  const s = net.createConnection({ host: "127.0.0.1", port });
  s.once("connect", () => { s.destroy(); process.exit(0); });
  s.once("error", () => {
    s.destroy();
    if (Date.now() > deadline) {
      console.error("Timed out waiting for TinyDBServer on 127.0.0.1:" + port);
      process.exit(1);
    }
    setTimeout(probe, 200);
  });
}
probe();
'

node /app/server.js &
NEXT_PID=$!

cleanup() {
  kill -TERM "${NEXT_PID}" "${TINYDB_PID}" 2>/dev/null || true
  wait "${NEXT_PID}" 2>/dev/null || true
  wait "${TINYDB_PID}" 2>/dev/null || true
}
trap cleanup SIGTERM SIGINT

wait -n "${TINYDB_PID}" "${NEXT_PID}"
EXIT_CODE=$?
cleanup
exit "${EXIT_CODE}"
