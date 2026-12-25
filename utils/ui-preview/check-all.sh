#!/bin/bash
# Screenshot every built app on a desktop output and on the Warsaw phone panel.
# PNGs and run logs in /tmp/uip-check/; one line per app in /tmp/uip-check/summary.txt.
DIR=$(cd "$(dirname "$0")" && pwd)
OUT=${OUT:-$HOME/Project/winufs/out/ui-preview}
export OUT
CHECK=${CHECK:-/tmp/uip-check}
mkdir -p "$CHECK"
: >"$CHECK/summary.txt"
PHONE=(--size 1280x2772 --dpi 447 --cutout 605,0,70,152 --corner-radius 158)
for bin in "$OUT"/preview-*; do
	app=${bin##*/preview-}
	[ "$app" = desktop-shell ] && continue
	for config in ${CONFIGS:-desk phone}; do
		if [ $config = phone ]; then args=("${PHONE[@]}"); else args=(); fi
		WAIT=${WAIT:-3} bash "$DIR/shot.sh" "$app" -- "${args[@]}" >/dev/null
		state=$(tail -1 /tmp/uip-shot.log)
		[ -f /tmp/uip-$app-0.png ] && mv /tmp/uip-$app-0.png "$CHECK/$app-$config.png" || state="no-frame"
		cp /tmp/uip-run.log "$CHECK/$app-$config.log"
		echo "$app $config $state" >>"$CHECK/summary.txt"
	done
done
echo check-done
