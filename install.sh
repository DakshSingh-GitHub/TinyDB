#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PREFIX="${TINYDB_PREFIX:-${REPO_ROOT}/dist}"
BIN_DIR="${TINYDB_BIN_DIR:-${HOME}/.local/bin}"
BUILD_DIR="${REPO_ROOT}/build"
SERVER_HOST="${TINYDB_HOST:-127.0.0.1}"
SERVER_PORT="${TINYDB_PORT:-9090}"
SERVER_DB="${TINYDB_DB:-${HOME}/.tinydb/tinydb.db}"
START_SERVER=1
RUN_TESTS=0

usage() {
    cat <<EOF
TinyDB + TinyDB-Net Installer

Usage:
  ./install.sh [options]

Options:
  --prefix <dir>   Install directory (default: ./dist)
  --bin-dir <dir>  Symlink directory (default: ~/.local/bin)
  --host <host>    TinyDBServer bind host (default: 0.0.0.0)
  --port <port>    TinyDBServer listen port (default: 9090)
  --db <path>      TinyDBServer database file (default: ~/.tinydb/tinydb.db)
  --no-start       Install without starting TinyDBServer in the background
  --with-tests     Run CTest and Maven test suites after building
  --help, -h       Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --prefix)
            if [[ $# -lt 2 ]]; then
                echo "Error: --prefix requires a directory path" >&2
                exit 1
            fi
            PREFIX="$2"
            shift 2
            ;;
        --bin-dir)
            if [[ $# -lt 2 ]]; then
                echo "Error: --bin-dir requires a directory path" >&2
                exit 1
            fi
            BIN_DIR="$2"
            shift 2
            ;;
        --host)
            if [[ $# -lt 2 ]]; then
                echo "Error: --host requires a hostname or IP" >&2
                exit 1
            fi
            SERVER_HOST="$2"
            shift 2
            ;;
        --port)
            if [[ $# -lt 2 ]]; then
                echo "Error: --port requires a port number" >&2
                exit 1
            fi
            SERVER_PORT="$2"
            shift 2
            ;;
        --db)
            if [[ $# -lt 2 ]]; then
                echo "Error: --db requires a file path" >&2
                exit 1
            fi
            SERVER_DB="$2"
            shift 2
            ;;
        --no-start)
            START_SERVER=0
            shift
            ;;
        --with-tests)
            RUN_TESTS=1
            shift
            ;;
        --help|-h)
            usage
            exit 0
            ;;
        *)
            echo "Error: Unknown option '$1'" >&2
            usage
            exit 1
            ;;
    esac
done

require_cmd() {
    local cmd="$1"
    local hint="$2"
    if ! command -v "${cmd}" >/dev/null 2>&1; then
        echo "Error: '${cmd}' is required but was not found. ${hint}" >&2
        exit 1
    fi
}

echo "==> Checking prerequisites..."
require_cmd cmake "Install CMake 3.24+."
require_cmd java "Install Java 25+ (JDK)."
require_cmd mvn "Install Apache Maven 3.9+."

if ! command -v c++ >/dev/null 2>&1 && ! command -v g++ >/dev/null 2>&1 && ! command -v clang++ >/dev/null 2>&1; then
    echo "Error: A C++23 compiler (c++, g++, or clang++) is required." >&2
    exit 1
fi

JAVA_VER="$(java -version 2>&1 | head -n 1 | sed -E 's/.*"([0-9]+).*/\1/' || true)"
if [[ -z "${JAVA_VER}" || ! "${JAVA_VER}" =~ ^[0-9]+$ || "${JAVA_VER}" -lt 25 ]]; then
    echo "Error: Java 25 or newer is required (detected: ${JAVA_VER:-unknown})." >&2
    exit 1
fi
JAVA_BIN="$(command -v java)"

CPU_COUNT=4
if command -v nproc >/dev/null 2>&1; then
    CPU_COUNT="$(nproc)"
elif command -v sysctl >/dev/null 2>&1; then
    CPU_COUNT="$(sysctl -n hw.ncpu 2>/dev/null || echo 4)"
fi

CMAKE_GENERATOR_ARGS=()
if command -v ninja >/dev/null 2>&1; then
    CMAKE_GENERATOR_ARGS=(-G Ninja)
fi

TESTING_FLAG="OFF"
if [[ "${RUN_TESTS}" -eq 1 ]]; then
    TESTING_FLAG="ON"
fi

echo "==> Building TinyDB native engine and CLI..."
cmake -S "${REPO_ROOT}" -B "${BUILD_DIR}" \
    ${CMAKE_GENERATOR_ARGS[@]+"${CMAKE_GENERATOR_ARGS[@]}"} \
    -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TESTING="${TESTING_FLAG}" \
    -DTINYDB_BUILD_BENCHMARKS=OFF \
    -DTINYDB_BUILD_EXAMPLES=OFF

if [[ "${RUN_TESTS}" -eq 1 ]]; then
    cmake --build "${BUILD_DIR}" -j "${CPU_COUNT}"
    echo "==> Running C++ tests..."
    ctest --test-dir "${BUILD_DIR}" --output-on-failure
else
    cmake --build "${BUILD_DIR}" --target tinydb_shared tinydb -j "${CPU_COUNT}"
fi

OS_NAME="$(uname -s)"
case "${OS_NAME}" in
    Darwin) LIB_NAME="libtinydb.dylib" ;;
    Linux)  LIB_NAME="libtinydb.so" ;;
    *)      LIB_NAME="libtinydb.so" ;;
esac

LIB_PATH="${BUILD_DIR}/${LIB_NAME}"
if [[ ! -f "${LIB_PATH}" ]]; then
    echo "Error: Expected native library not found at ${LIB_PATH}" >&2
    exit 1
fi

echo "==> Building tinydb-net Java service..."
if [[ "${RUN_TESTS}" -eq 1 ]]; then
    mvn -B -f "${REPO_ROOT}/tinydb-net/pom.xml" package
else
    mvn -B -f "${REPO_ROOT}/tinydb-net/pom.xml" -DskipTests package
fi

SERVER_JAR="${REPO_ROOT}/tinydb-net/tinydb-server/target/tinydb-server-0.1.0-SNAPSHOT.jar"
JDBC_JAR="${REPO_ROOT}/tinydb-net/tinydb-jdbc/target/tinydb-jdbc-0.1.0-SNAPSHOT.jar"
if [[ ! -f "${SERVER_JAR}" ]]; then
    echo "Error: Shaded server JAR not found at ${SERVER_JAR}" >&2
    exit 1
fi

mkdir -p "${PREFIX}"
PREFIX="$(cd "${PREFIX}" && pwd)"

echo "==> Installing standalone distribution to ${PREFIX}..."
cmake --install "${BUILD_DIR}" --prefix "${PREFIX}" >/dev/null
mkdir -p "${PREFIX}/bin" "${PREFIX}/lib"
cp "${LIB_PATH}" "${PREFIX}/lib/${LIB_NAME}"
if [[ ! -f "${PREFIX}/bin/tinydb" ]]; then
    echo "Error: Expected tinydb binary not found at ${PREFIX}/bin/tinydb" >&2
    exit 1
fi
chmod +x "${PREFIX}/bin/tinydb"
cp "${SERVER_JAR}" "${PREFIX}/tinydb-server.jar"
if [[ -f "${JDBC_JAR}" ]]; then
    cp "${JDBC_JAR}" "${PREFIX}/tinydb-jdbc.jar"
fi

cat > "${PREFIX}/bin/tinydb-server" <<EOF
#!/usr/bin/env bash
set -euo pipefail

SOURCE="\${BASH_SOURCE[0]}"
while [[ -L "\${SOURCE}" ]]; do
    DIR="\$(cd -P "\$(dirname "\${SOURCE}")" && pwd)"
    SOURCE="\$(readlink "\${SOURCE}")"
    [[ "\${SOURCE}" != /* ]] && SOURCE="\${DIR}/\${SOURCE}"
done
BIN_DIR="\$(cd -P "\$(dirname "\${SOURCE}")" && pwd)"
DIST_DIR="\$(cd "\${BIN_DIR}/.." && pwd)"

JAVA_CMD="\${TINYDB_JAVA:-}"
if [[ -z "\${JAVA_CMD}" ]]; then
    if [[ -x "${JAVA_BIN}" ]]; then
        JAVA_CMD="${JAVA_BIN}"
    else
        JAVA_CMD="java"
    fi
fi

exec "\${JAVA_CMD}" --enable-native-access=ALL-UNNAMED -jar "\${DIST_DIR}/tinydb-server.jar" "\$@"
EOF
chmod +x "${PREFIX}/bin/tinydb-server"

LINKED_PATHS=()
link_commands() {
    local target_dir="$1"
    ln -sf "${PREFIX}/bin/tinydb" "${target_dir}/tinydb"
    ln -sf "${PREFIX}/bin/tinydb-server" "${target_dir}/tinydb-server"
    LINKED_PATHS+=("${target_dir}/tinydb" "${target_dir}/tinydb-server")
}

mkdir -p "${BIN_DIR}"
BIN_DIR="$(cd "${BIN_DIR}" && pwd)"
link_commands "${BIN_DIR}"

for sys_bin in "/opt/homebrew/bin" "/usr/local/bin"; do
    if [[ -d "${sys_bin}" && -w "${sys_bin}" && "${BIN_DIR}" != "${sys_bin}" ]]; then
        link_commands "${sys_bin}"
    fi
done

hash -r 2>/dev/null || true

PATH_HINT=""
RESOLVED_TINYDB="$(command -v tinydb 2>/dev/null || true)"
if [[ -z "${RESOLVED_TINYDB}" ]]; then
    SHELL_RC=""
    case "${SHELL:-}" in
        */zsh)
            SHELL_RC="${HOME}/.zshrc"
            ;;
        */bash)
            if [[ "${OS_NAME}" == "Darwin" ]]; then
                SHELL_RC="${HOME}/.bash_profile"
            else
                SHELL_RC="${HOME}/.bashrc"
            fi
            ;;
        *)
            if [[ -f "${HOME}/.zshrc" ]]; then
                SHELL_RC="${HOME}/.zshrc"
            elif [[ "${OS_NAME}" == "Darwin" && -f "${HOME}/.bash_profile" ]]; then
                SHELL_RC="${HOME}/.bash_profile"
            elif [[ -f "${HOME}/.bashrc" ]]; then
                SHELL_RC="${HOME}/.bashrc"
            fi
            ;;
    esac
    if [[ -n "${SHELL_RC}" ]]; then
        ALREADY_IN_RC=0
        if [[ -f "${SHELL_RC}" ]]; then
            if grep -v '^[[:space:]]*#' "${SHELL_RC}" 2>/dev/null | grep -Fq "${BIN_DIR}"; then
                ALREADY_IN_RC=1
            elif [[ "${BIN_DIR}" == "${HOME}/.local/bin" ]] && grep -v '^[[:space:]]*#' "${SHELL_RC}" 2>/dev/null | grep -Fq '$HOME/.local/bin'; then
                ALREADY_IN_RC=1
            fi
        fi
        if [[ "${ALREADY_IN_RC}" -eq 0 ]]; then
            {
                echo ""
                echo "# Added by TinyDB installer"
                echo "export PATH=\"${BIN_DIR}:\$PATH\""
            } >> "${SHELL_RC}"
            PATH_HINT="Added ${BIN_DIR} to PATH in ${SHELL_RC}.
Run 'source ${SHELL_RC}' (or open a new terminal) before running 'tinydb'.
"
        else
            PATH_HINT="${BIN_DIR} is configured in ${SHELL_RC}, but not in your current shell PATH.
Run 'source ${SHELL_RC}' (or open a new terminal) before running 'tinydb'.
"
        fi
    else
        PATH_HINT="Note: ${BIN_DIR} is not in your PATH. Add this to your shell profile:
  export PATH=\"${BIN_DIR}:\$PATH\"
"
    fi
fi

SERVER_STATUS_MSG=""
is_port_listening() {
    local host="$1"
    local port="$2"
    if [[ "${host}" == "0.0.0.0" || "${host}" == "::" ]]; then
        host="127.0.0.1"
    fi
    if command -v nc >/dev/null 2>&1; then
        nc -z "${host}" "${port}" >/dev/null 2>&1
    else
        (echo >/dev/tcp/"${host}"/"${port}") >/dev/null 2>&1
    fi
}

if [[ "${START_SERVER}" -eq 1 ]]; then
    STATE_DIR="${TINYDB_AUTH_DIR:-${HOME}/.tinydb}"
    LOG_FILE="${STATE_DIR}/tinydb-server.log"
    PID_FILE="${STATE_DIR}/tinydb-server.pid"
    mkdir -p "${STATE_DIR}" "$(dirname "${SERVER_DB}")"
    SERVER_DB="$(cd "$(dirname "${SERVER_DB}")" && pwd)/$(basename "${SERVER_DB}")"

    echo "==> Starting TinyDBServer on ${SERVER_HOST}:${SERVER_PORT}..."

    if [[ -f "${PID_FILE}" ]]; then
        OLD_PID="$(cat "${PID_FILE}" 2>/dev/null || true)"
        if [[ -n "${OLD_PID}" && "${OLD_PID}" =~ ^[0-9]+$ ]] && kill -0 "${OLD_PID}" 2>/dev/null; then
            kill "${OLD_PID}" 2>/dev/null || true
            sleep 0.3
        fi
        rm -f "${PID_FILE}"
    fi

    SERVICE_MODE="background"
    if [[ "${OS_NAME}" == "Darwin" ]] && command -v launchctl >/dev/null 2>&1 && launchctl print "gui/$(id -u)" >/dev/null 2>&1; then
        PLIST_DIR="${HOME}/Library/LaunchAgents"
        PLIST_PATH="${PLIST_DIR}/io.tinydb.server.plist"
        mkdir -p "${PLIST_DIR}"
        launchctl bootout "gui/$(id -u)/io.tinydb.server" >/dev/null 2>&1 || true
        cat > "${PLIST_PATH}" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>io.tinydb.server</string>
    <key>ProgramArguments</key>
    <array>
        <string>${PREFIX}/bin/tinydb-server</string>
        <string>--db</string>
        <string>${SERVER_DB}</string>
        <string>--host</string>
        <string>${SERVER_HOST}</string>
        <string>--port</string>
        <string>${SERVER_PORT}</string>
    </array>
    <key>RunAtLoad</key>
    <true/>
    <key>KeepAlive</key>
    <true/>
    <key>StandardOutPath</key>
    <string>${LOG_FILE}</string>
    <key>StandardErrorPath</key>
    <string>${LOG_FILE}</string>
</dict>
</plist>
EOF
        if launchctl bootstrap "gui/$(id -u)" "${PLIST_PATH}" >/dev/null 2>&1; then
            launchctl kickstart -k "gui/$(id -u)/io.tinydb.server" >/dev/null 2>&1 || true
            SERVICE_MODE="launchd (${PLIST_PATH})"
        else
            nohup "${PREFIX}/bin/tinydb-server" --db "${SERVER_DB}" --host "${SERVER_HOST}" --port "${SERVER_PORT}" >> "${LOG_FILE}" 2>&1 </dev/null &
            echo $! > "${PID_FILE}"
        fi
    elif [[ "${OS_NAME}" == "Linux" ]] && command -v systemctl >/dev/null 2>&1 && systemctl --user show-environment >/dev/null 2>&1; then
        UNIT_DIR="${HOME}/.config/systemd/user"
        UNIT_PATH="${UNIT_DIR}/tinydb-server.service"
        mkdir -p "${UNIT_DIR}"
        cat > "${UNIT_PATH}" <<EOF
[Unit]
Description=TinyDB TCP Server
After=network.target

[Service]
ExecStart=${PREFIX}/bin/tinydb-server --db ${SERVER_DB} --host ${SERVER_HOST} --port ${SERVER_PORT}
Restart=on-failure
StandardOutput=append:${LOG_FILE}
StandardError=append:${LOG_FILE}

[Install]
WantedBy=default.target
EOF
        systemctl --user daemon-reload
        systemctl --user enable --now tinydb-server.service >/dev/null 2>&1 || true
        systemctl --user restart tinydb-server.service
        SERVICE_MODE="systemd --user (${UNIT_PATH})"
    else
        nohup "${PREFIX}/bin/tinydb-server" --db "${SERVER_DB}" --host "${SERVER_HOST}" --port "${SERVER_PORT}" >> "${LOG_FILE}" 2>&1 </dev/null &
        echo $! > "${PID_FILE}"
    fi

    SERVER_READY=0
    for _ in $(seq 1 20); do
        if is_port_listening "${SERVER_HOST}" "${SERVER_PORT}"; then
            SERVER_READY=1
            break
        fi
        sleep 0.25
    done

    if [[ "${SERVER_READY}" -eq 1 ]]; then
        SERVER_STATUS_MSG="TinyDBServer status:
  Running on ${SERVER_HOST}:${SERVER_PORT} (db=${SERVER_DB})
  Managed by: ${SERVICE_MODE}
  Logs: ${LOG_FILE}
"
    else
        echo "Warning: TinyDBServer did not become reachable on port ${SERVER_PORT} within 5s." >&2
        if [[ -f "${LOG_FILE}" ]]; then
            echo "--- Last log lines (${LOG_FILE}) ---" >&2
            tail -n 20 "${LOG_FILE}" >&2 || true
        fi
        SERVER_STATUS_MSG="TinyDBServer status:
  Failed to confirm listener on port ${SERVER_PORT}. Check logs at ${LOG_FILE}.
"
    fi
fi

LINKED_SUMMARY=""
for linked_path in "${LINKED_PATHS[@]}"; do
    LINKED_SUMMARY="${LINKED_SUMMARY}  ${linked_path}
"
done

cat <<EOF

Installation complete!

Installed files in ${PREFIX}:
  ${PREFIX}/tinydb-server.jar
  ${PREFIX}/lib/${LIB_NAME}
  ${PREFIX}/bin/tinydb-server
  ${PREFIX}/bin/tinydb
Linked commands:
${LINKED_SUMMARY}
${SERVER_STATUS_MSG}${PATH_HINT}Start the TinyDB TCP server manually:
  tinydb-server --db mydb.db --host 0.0.0.0 --port 9090

Start the TinyDB CLI:
  tinydb --db mydb.db
EOF
