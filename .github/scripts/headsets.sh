#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Which headsets' kernels a run builds (.github/workflows/build.yml):
#
#   headsets.sh [--self] REF
#
# REF is a branch or tag of this repository. When its first part names a headset (a repository
# <owner>/<headset> with kernel.json, or an older one with kernel/build-tree.sh), that headset is built from
# the run's own commit; a headset's branch whose repository has neither yet builds nothing (an empty list).
# Otherwise REF is a layer: every headset's branch built on it (.github/layers, followed upward) is
# built with the run's commit merged in. --self refuses a layer: a push builds only a headset's own
# branch or tag. Prints a JSON list of {device, branch, merge, recipe}, recipe being the commit of the
# headset repository's default branch, so that every build of the run uses the same.
set -euo pipefail
self=false
if [ "${1:-}" = --self ]; then
	self=true
	shift
fi
ref=${1:?usage: headsets.sh [--self] REF}
owner=${GITHUB_REPOSITORY_OWNER:-spacedouut}
layers=$(cd "$(dirname "$0")/.." && pwd)/layers

# Only leaf branches have device repositories. Verify the recipe at the exact
# commit we will build. A failed API request must not silently skip the build.
is_layer() {
	awk -v branch="$1" '$1 == branch { found=1 } END { exit !found }' "$layers"
}
recipe() {
	local repo="repos/$owner/$1" sha
	sha=$(gh api "$repo/commits/HEAD" --jq .sha) || return 1
	gh api "$repo/git/trees/$sha?recursive=1" | jq -r --arg sha "$sha" '
		if .truncated then error("incomplete device tree listing")
		elif any(.tree[]; .path == "kernel.json" or .path == "kernel/build-tree.sh") then $sha
		else empty end'
}
entry() {
	jq -cn --arg device "$1" --arg branch "$2" --argjson merge "$3" --arg recipe "$4" '$ARGS.named'
}

if ! is_layer "$ref"; then
	sha=$(recipe "${ref%%/*}")
	if [ -n "$sha" ]; then
		entry "${ref%%/*}" "$ref" false "$sha" | jq -cs .
	elif [ "${GITHUB_REF_TYPE:-}" = tag ]; then
		echo "$ref: cannot release without a kernel recipe" >&2
		exit 1
	else
		echo "$ref: no kernel recipe yet, running lint only" >&2
		echo '[]'
	fi
	exit 0
fi
if $self; then
	echo "$ref is a layer without a headset: a push to it builds nothing (build.yml's push branches leave it out)" >&2
	exit 1
fi
# Up from the layer, each branch once.
queue=("$ref")
seen=" $ref "
found=()
while [ ${#queue[@]} -gt 0 ]; do
	from=${queue[0]}
	queue=("${queue[@]:1}")
	while read -r source into; do
		[ "$source" = "$from" ] || continue
		case $seen in *" $into "*) continue ;; esac
		seen="$seen$into "
		queue+=("$into")
		is_layer "$into" && continue
		sha=$(recipe "${into%%/*}")
		[ -z "$sha" ] || found+=("$(entry "${into%%/*}" "$into" true "$sha")")
	done < <(grep -v '^#' "$layers")
done
if [ ${#found[@]} -eq 0 ]; then
	echo "$ref: no downstream kernel recipe yet, running lint only" >&2
	echo '[]'
	exit 0
fi
printf '%s\n' "${found[@]}" | jq -cs .
