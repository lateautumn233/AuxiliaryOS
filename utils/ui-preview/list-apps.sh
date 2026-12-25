#!/bin/bash
# List every app with a desktop entry, the file holding its entry point and the entry's name.
cd "$(dirname "$0")/../.." || exit 1
for desktop in user/*/*.desktop; do
	dir=$(dirname "$desktop"); app=$(basename "$dir")
	exec=$(sed -n 's/^Exec=//p' "$desktop" | head -1)
	file=$(grep -lE '^int (main|[a-z_]+_main)\(int' "$dir"/*.c 2>/dev/null | head -1)
	entry=$(grep -hoE '^int (main|[a-z_]+_main)\(int' "$dir"/*.c 2>/dev/null | head -1 | sed -E 's/^int ([a-z_]+)\(.*/\1/')
	printf '%-18s %-28s %-36s %s\n' "$app" "$exec" "${file:-?}" "${entry:-?}"
done
