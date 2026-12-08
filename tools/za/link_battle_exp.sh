#!/bin/bash
set -euo pipefail
ROLE_RAW=${1:?usage: link_battle_exp.sh <HOST|CLIENT> <PID>}
PID=${2:?usage: link_battle_exp.sh <HOST|CLIENT> <PID>}
ROLE=$(echo "$ROLE_RAW" | tr '[:lower:]' '[:upper:]')
if [ "$ROLE" != "HOST" ] && [ "$ROLE" != "CLIENT" ]; then
    echo "error: role must be HOST or CLIENT (got '$ROLE_RAW')" >&2
    exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXP="${BEXP_DIR:-/var/tmp/pokev-bcat-exp}"
MOD="${BEXP_MOD_OVERRIDE:-$EXP/data/extracted/lasgame.so}"
NM_FILE="${BEXP_NM_OVERRIDE:-$EXP/capture/lasgame.nm}"
TS=$(date +%Y%m%d-%H%M%S)
LOG="${BEXP_LOG_OVERRIDE:-$EXP/capture/link_battle_${ROLE}-${TS}-pid${PID}.log}"
ERR_LOG="${LOG%.log}.gdb.err"
if [ -z "${BEXP_LOG_OVERRIDE:-}" ]; then
    ln -sfn "$LOG" "$EXP/capture/link_battle_${ROLE}.latest.log"
fi
if ! kill -0 "$PID" 2>/dev/null; then
    echo "attach_failed=true role=$ROLE pid=$PID" > "$LOG"
    echo "CAPTURE END" >> "$LOG"
    exit 2
fi
DEVINO=$(stat -L -c '%d:%i' "$MOD")
: > "$LOG"
: > "$ERR_LOG"

GDB_PID=""
forward_sig() {
    if [ -n "$GDB_PID" ] && kill -0 "$GDB_PID" 2>/dev/null; then
        kill -INT "$GDB_PID" 2>/dev/null || true
    fi
}
trap forward_sig INT TERM

set +e
BEXP_ROLE="$ROLE" BEXP_LOG="$LOG" BEXP_NM="$NM_FILE" BEXP_DEVINO="$DEVINO" BEXP_PID="$PID" \
  BEXP_MOD_SUFFIX="${BEXP_MOD_SUFFIX:-/lasgame.so}" \
  BEXP_CATCH_REGEX="${BEXP_CATCH_REGEX:-lasgame}" \
  gdb -q -batch -p "$PID" \
  -ex 'set pagination off' -ex 'set confirm off' -ex 'set debuginfod enabled off' \
  -ex 'handle all nostop noprint pass' -ex 'handle SIGINT stop print nopass' \
  -x "$SCRIPT_DIR/link_battle_exp.py" -ex 'python runloop()' -ex 'python log("CAPTURE END")' \
  >/dev/null 2>"$ERR_LOG" &
GDB_PID=$!
RC=0
while kill -0 "$GDB_PID" 2>/dev/null; do
    wait "$GDB_PID"
    RC=$?
done
wait "$GDB_PID" 2>/dev/null && RC=$? || true
set -e
if [ "$RC" -ne 0 ]; then
    echo "gdb_exit_code=$RC" >> "$LOG"
    grep -q '^CAPTURE END$' "$LOG" 2>/dev/null || echo "CAPTURE END" >> "$LOG"
    exit "$RC"
fi
if [ ! -s "$ERR_LOG" ]; then
    rm -f "$ERR_LOG"
fi
