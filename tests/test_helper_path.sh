#!/bin/sh
# Keep both PATH searches independent of commands installed on the host.
set -eu
scratch=$(mktemp -d /tmp/neurodeck-path.XXXXXXXX)
first=$scratch/first
second=$scratch/second
cleanup() {
    rm -f "$first/denied" "$first/hit" "$second/hit"
    rmdir "$first" "$second" "$scratch"
}
trap cleanup EXIT
mkdir "$first" "$second"
# Both searches encounter EACCES first. Only hit has a later match.
: > "$first/denied"
: > "$first/hit"
chmod 600 "$first/denied" "$first/hit"
cat > "$second/hit" <<'SH'
#!/bin/sh
printf 'argc=%s arg=%s\n' "$#" "$1"
printf 'hit pid=%s\n' "$$" >&2
exit 29
SH
chmod 700 "$second/hit"
PATH="$first:$second" "$1" --path-fixture denied hit
