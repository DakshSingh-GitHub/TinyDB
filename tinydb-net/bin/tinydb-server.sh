#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUNDLE_JAR="${SCRIPT_DIR}/../tinydb-server.jar"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
TARGET_JAR="${REPO_ROOT}/tinydb-net/tinydb-server/target/tinydb-server-0.1.0-SNAPSHOT.jar"

if [[ -f "${BUNDLE_JAR}" ]]; then
  JAR_PATH="${BUNDLE_JAR}"
elif [[ -f "${TARGET_JAR}" ]]; then
  JAR_PATH="${TARGET_JAR}"
else
  echo "Server JAR not found. Run ./install.sh from the repository root first." >&2
  exit 1
fi

exec java --enable-native-access=ALL-UNNAMED -jar "${JAR_PATH}" "$@"
