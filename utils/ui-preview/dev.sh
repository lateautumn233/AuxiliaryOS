#!/bin/bash
# Edit-and-look loop: build, serve, and rebuild + restart whenever a source changes.
# The browser page reloads itself when the preview restarts.
#
#   utils/ui-preview/dev.sh settings
#   utils/ui-preview/dev.sh desktop-shell --size 1080x2400 --dpi 420 -- --mode mobile
#
# It listens on every interface (0.0.0.0), so another machine can open the page;
# LOCAL=1 keeps it to loopback. There is no login: anyone who reaches the port
# can drive the apps, the Terminal app included, which runs a shell on this host.
set -u
APP=${1:-settings}; shift || true
DIR=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$DIR/../.." && pwd)
OUT=${OUT:-$(cd "$TOP/.." && pwd)/out/ui-preview}
STAMP=$(mktemp)
PID=
if [ "${LOCAL:-0}" = 1 ]; then export PREVIEW_BIND_ALL=0; else export PREVIEW_BIND_ALL=1; fi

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
if [ "$PREVIEW_BIND_ALL" = 1 ]; then
	echo "== open http://$(hostname -I 2>/dev/null | awk '{print $1}'):8765/ from another machine, or http://127.0.0.1:8765/ here"
	echo "== listening on 0.0.0.0 without a login: anyone on the network can drive the apps (LOCAL=1 for loopback only)"
else
	echo "== open http://127.0.0.1:8765/"
fi
echo "== Ctrl-C to stop"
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
