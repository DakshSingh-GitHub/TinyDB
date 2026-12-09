#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
JAR_PATH="${REPO_ROOT}/tinydb-net/tinydb-server/target/tinydb-server-0.1.0-SNAPSHOT.jar"

if [[ ! -f "${JAR_PATH}" ]]; then
  echo "Server JAR not found at ${JAR_PATH}. Run: mvn -f tinydb-net/pom.xml package" >&2
  exit 1
fi

exec java --enable-native-access=ALL-UNNAMED -jar "${JAR_PATH}" "$@"
