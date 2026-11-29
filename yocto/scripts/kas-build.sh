#!/usr/bin/env bash
# Wrapper around kas for the EdgeAgentRT image.
#
#   yocto/scripts/kas-build.sh [dev|release] [extra kas args...]
#   KAS_CMD=shell yocto/scripts/kas-build.sh dev        # bitbake shell
#   yocto/scripts/kas-build.sh dev --target llama-cpp   # single recipe
#
# Reuse download/sstate caches from an earlier Yocto build to avoid a cold build:
#   export DL_DIR=/path/to/old-build/downloads
#   export SSTATE_DIR=/path/to/old-build/sstate-cache
set -euo pipefail

REPO="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
export KAS_WORK_DIR="${KAS_WORK_DIR:-${REPO}/yocto/work}"
export DL_DIR="${DL_DIR:-${KAS_WORK_DIR}/downloads}"
export SSTATE_DIR="${SSTATE_DIR:-${KAS_WORK_DIR}/sstate-cache}"
mkdir -p "${KAS_WORK_DIR}"

profile="${1:-dev}"
[[ $# -gt 0 ]] && shift
case "${profile}" in
    dev)     config="yocto/kas/dev.yml" ;;
    release) config="yocto/kas/edgeagentrt.yml" ;;
    *) echo "usage: $0 [dev|release] [kas args...]" >&2; exit 2 ;;
esac

cd "${REPO}"
exec kas "${KAS_CMD:-build}" "$@" "${config}"
