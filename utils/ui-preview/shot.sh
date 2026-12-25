#!/bin/bash
# Headless check: start a preview, click a sequence of points, save a PNG after each.
#   shot.sh APP [X,Y ...] [-- preview options]
# PNGs: /tmp/uip-APP-0.png (start), /tmp/uip-APP-1.png (after the first click), ...
# Runs on its own port (PORT, default 8799) and stops only what it started,
# so a dev.sh session on 8765 is left alone.
APP=${1:-settings}; shift
CLICKS=()
while [ $# -gt 0 ] && [ "$1" != "--" ]; do CLICKS+=("$1"); shift; done
[ "${1:-}" = "--" ] && shift
PORT=${PORT:-8799}
BIN=${OUT:-$HOME/Project/winufs/out/ui-preview}/preview-$APP
DIR=$(cd "$(dirname "$0")" && pwd)
URL=http://127.0.0.1:$PORT
"$BIN" --port "$PORT" "$@" >/tmp/uip-run.log 2>&1 &
PID=$!
sleep ${WAIT:-3}
{
	python3 "$DIR/snapshot.py" "$URL" /tmp/uip-$APP-0.png
	n=1
	for point in "${CLICKS[@]}"; do
		X=${point%,*}; Y=${point#*,}
		for t in m d u; do curl -s -m 2 "$URL/ev?t=$t&x=$X&y=$Y"; done
		sleep ${STEP:-2}
		python3 "$DIR/snapshot.py" "$URL" /tmp/uip-$APP-$n.png
		n=$((n+1))
	done
	kill -0 $PID 2>/dev/null && echo alive || echo "exited"
} >/tmp/uip-shot.log 2>&1
# Apps it launched get SIGTERM when it goes (PR_SET_PDEATHSIG).
kill $PID 2>/dev/null
wait $PID 2>/dev/null
echo shot-done
