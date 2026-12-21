#!/bin/sh
# Exercise the acknowledged helper with a missing target and ENOEXEC fallback.
set -eu
scratch=$(mktemp -d)
trap 'rm -f "$scratch/plain"; rmdir "$scratch"' EXIT
printf '%s\n' 'printf "shell fallback\n"' 'printf "fallback pid=%s\n" "$$" >&2' 'exit 23' > "$scratch/plain"
chmod 700 "$scratch/plain"
"$1" "$scratch/missing" "$scratch/plain"
