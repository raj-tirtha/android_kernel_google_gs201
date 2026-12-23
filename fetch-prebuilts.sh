#!/bin/sh
# Fetch the toolchains listed in prebuilts.txt at their exact revisions.
set -e
cd "$(dirname "$0")"
while read -r path name rev; do
	[ -d "$path/.git" ] && continue
	git init -q "$path"
	git -C "$path" fetch --depth=1 "https://android.googlesource.com/$name" "$rev"
	git -C "$path" checkout -q FETCH_HEAD
done < prebuilts.txt
