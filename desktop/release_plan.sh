#!/bin/bash
# Where a build of the Companion is published: prints "tag=<release tag>" and "kind=firmware|own|none".
#   firmware: the push adds a firmware release (docs/releases/v*.md): the Companion goes into that release
#   own:      no firmware release, but a new version in desktop/package.json (the Companion's own features
#             or fixes): its own overlay-v<version> release. Also a pushed overlay-v* tag
#   none:     anything else (page changes): only the rolling "overlay-app" pre-release
# usage: release_plan.sh <ref> <commit before the push> <commit>
ref=$1; before=$2; sha=$3
ver() { git show "$1:desktop/package.json" 2>/dev/null | sed -n 's/^ *"version": *"\([^"]*\)".*/\1/p' | head -1; }
out() { echo "tag=$1"; echo "kind=$2"; exit 0; }
case "$ref" in
  refs/tags/overlay-v*) out "${ref#refs/tags/}" own ;;
  refs/heads/master) ;;
  *) out "" none ;;
esac
# started by hand: there is no "before" (an empty one would mean the index to git)
[ -n "$before" ] && git rev-parse -q --verify "$before^{commit}" >/dev/null 2>&1 || out "" none
fw=$(git diff --name-only --no-renames --diff-filter=A "$before" "$sha" -- 'docs/releases/v*.md' | sort -V | tail -1)
[ -n "$fw" ] && out "$(basename "$fw" .md)" firmware
new=$(ver "$sha")
[ -n "$new" ] && [ "$new" != "$(ver "$before")" ] && out "overlay-v$new" own
out "" none
