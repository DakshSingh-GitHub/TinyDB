#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PREFIX="${TINYDB_PREFIX:-${REPO_ROOT}/dist}"
BIN_DIR="${TINYDB_BIN_DIR:-${HOME}/.local/bin}"
BUILD_DIR="${REPO_ROOT}/build"
PURGE_AUTH=0
ASSUME_YES=0

usage() {
    cat <<EOF
TinyDB + TinyDB-Net Uninstaller

Usage:
  ./uninst.sh [options]

Options:
  --prefix <dir>   Install directory to remove (default: ./dist)
  --bin-dir <dir>  Symlink directory to clean (default: ~/.local/bin)
  --purge-auth     Also remove master auth directory (\$TINYDB_AUTH_DIR or ~/.tinydb)
  --yes, -y        Skip confirmation prompt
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
        --purge-auth)
            PURGE_AUTH=1
            shift
            ;;
        --yes|-y)
            ASSUME_YES=1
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

AUTH_DIR="${TINYDB_AUTH_DIR:-${HOME}/.tinydb}"
PLIST_PATH="${HOME}/Library/LaunchAgents/io.tinydb.server.plist"
SYSTEMD_UNIT="${HOME}/.config/systemd/user/tinydb-server.service"
PID_FILE="${AUTH_DIR}/tinydb-server.pid"

echo "The following TinyDB installation artifacts will be removed:"
echo "  - Running TinyDBServer background service (if active)"
echo "  - ${PREFIX}"
echo "  - ${BIN_DIR}/tinydb (if linked)"
echo "  - ${BIN_DIR}/tinydb-server (if linked)"
for sys_bin in "/opt/homebrew/bin" "/usr/local/bin"; do
    if [[ "${BIN_DIR}" != "${sys_bin}" && ( -L "${sys_bin}/tinydb" || -L "${sys_bin}/tinydb-server" ) ]]; then
        echo "  - ${sys_bin}/tinydb{,-server} (if linked)"
    fi
done
echo "  - ${BUILD_DIR}"
echo "  - ${REPO_ROOT}/tinydb-net/*/target"
if [[ "${PURGE_AUTH}" -eq 1 ]]; then
    echo "  - ${AUTH_DIR} (master auth)"
fi

if [[ "${ASSUME_YES}" -ne 1 ]]; then
    printf "Proceed with uninstall? (y/n): "
    read -r answer
    case "${answer}" in
        y|Y|yes|YES) ;;
        *)
            echo "Uninstall cancelled."
            exit 0
            ;;
    esac
fi

if [[ -f "${PLIST_PATH}" ]]; then
    if command -v launchctl >/dev/null 2>&1; then
        launchctl bootout "gui/$(id -u)/io.tinydb.server" >/dev/null 2>&1 || true
    fi
    rm -f "${PLIST_PATH}"
    echo "Stopped and removed LaunchAgent ${PLIST_PATH}"
fi

if [[ -f "${SYSTEMD_UNIT}" ]]; then
    if command -v systemctl >/dev/null 2>&1; then
        systemctl --user disable --now tinydb-server.service >/dev/null 2>&1 || true
    fi
    rm -f "${SYSTEMD_UNIT}"
    if command -v systemctl >/dev/null 2>&1; then
        systemctl --user daemon-reload >/dev/null 2>&1 || true
    fi
    echo "Stopped and removed systemd user service ${SYSTEMD_UNIT}"
fi

if [[ -f "${PID_FILE}" ]]; then
    OLD_PID="$(cat "${PID_FILE}" 2>/dev/null || true)"
    if [[ -n "${OLD_PID}" && "${OLD_PID}" =~ ^[0-9]+$ ]] && kill -0 "${OLD_PID}" 2>/dev/null; then
        kill "${OLD_PID}" 2>/dev/null || true
        echo "Stopped TinyDBServer (PID ${OLD_PID})"
    fi
    rm -f "${PID_FILE}"
fi

if [[ -d "${PREFIX}" ]]; then
    rm -rf "${PREFIX}"
    echo "Removed ${PREFIX}"
fi

for cmd in tinydb tinydb-server; do
    if [[ -L "${BIN_DIR}/${cmd}" ]]; then
        rm -f "${BIN_DIR}/${cmd}"
        echo "Removed symlink ${BIN_DIR}/${cmd}"
    fi
    for sys_bin in "/opt/homebrew/bin" "/usr/local/bin"; do
        if [[ "${BIN_DIR}" != "${sys_bin}" && -L "${sys_bin}/${cmd}" && -w "${sys_bin}" ]]; then
            rm -f "${sys_bin}/${cmd}"
            echo "Removed symlink ${sys_bin}/${cmd}"
        fi
    done
done

if [[ -d "${BUILD_DIR}" ]]; then
    rm -rf "${BUILD_DIR}"
    echo "Removed ${BUILD_DIR}"
fi

if command -v mvn >/dev/null 2>&1 && [[ -f "${REPO_ROOT}/tinydb-net/pom.xml" ]]; then
    mvn -B -q -f "${REPO_ROOT}/tinydb-net/pom.xml" clean || true
else
    rm -rf "${REPO_ROOT}"/tinydb-net/*/target "${REPO_ROOT}/tinydb-net/target"
fi
echo "Cleaned tinydb-net Maven build outputs"

if [[ "${PURGE_AUTH}" -eq 1 && -d "${AUTH_DIR}" ]]; then
    rm -rf "${AUTH_DIR}"
    echo "Removed ${AUTH_DIR}"
fi

echo "TinyDB uninstall complete."
