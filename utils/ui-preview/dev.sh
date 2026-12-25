#!/bin/bash
# Edit-and-look loop: build, serve, and rebuild + restart whenever a source changes.
# The browser page reloads itself when the preview restarts.
#
#   utils/ui-preview/dev.sh settings
#   utils/ui-preview/dev.sh desktop-shell --size 1080x2400 --dpi 420 -- --mode mobile
set -u
APP=${1:-settings}; shift || true
DIR=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$DIR/../.." && pwd)
OUT=${OUT:-$(cd "$TOP/.." && pwd)/out/ui-preview}
STAMP=$(mktemp)
PID=

stop(){ [ -n "$PID" ] && kill "$PID" 2>/dev/null && wait "$PID" 2>/dev/null; PID=; }
trap 'stop; rm -f "$STAMP"; exit 0' INT TERM

build_and_start(){
	stop
	echo "== building (every app, so the shell can open them)"
	make -C "$DIR" -k -j"$(nproc)" all >/tmp/ui-preview-build.log 2>&1
	if [ -x "$OUT/preview-$APP" ] && ! grep -q "preview-$APP\] " /tmp/ui-preview-build.log; then
		grep -qE 'error|undefined' /tmp/ui-preview-build.log &&
			echo "== some apps did not build (see /tmp/ui-preview-build.log); $APP did"
		"$OUT/preview-$APP" "$@" &
		PID=$!
	else
		grep -E 'error|undefined' /tmp/ui-preview-build.log | head -20
		echo "== build failed; fix and save to retry (full log: /tmp/ui-preview-build.log)"
	fi
	touch "$STAMP"
}

build_and_start "$@"
echo "== open http://127.0.0.1:8765/  (Ctrl-C to stop)"
while sleep 1; do
	if [ -n "$(find "$TOP/user" "$TOP/include" "$TOP/libs/lvgl/src" "$DIR" \
		\( -name '*.c' -o -name '*.h' -o -name '*.css' -o -name '*.desktop' \) \
		-newer "$STAMP" -print -quit 2>/dev/null)" ]; then
		build_and_start "$@"
	elif [ -n "$PID" ] && ! kill -0 "$PID" 2>/dev/null; then
		echo "== $APP exited; save a file to restart"
		PID=
	fi
done
