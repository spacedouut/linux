#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
# On a PR update, "before" is the old source tip. Compare the proposed
# merge with its first parent instead. Pushes need the previous branch tip.
base=${1:-HEAD^1}
if [[ ${GITHUB_EVENT_NAME:-} == pull_request || $base == 0000000000000000000000000000000000000000 ]]; then
	base=HEAD^1
elif ! git rev-parse --verify --quiet "$base^{commit}" >/dev/null; then
	git fetch --no-tags --filter=blob:none --depth=1 origin "$base"
fi
paths=$RUNNER_TEMP/paths
git diff --name-only --no-renames -z "$base" HEAD > "$paths"
.github/scripts/routes.sh < "$paths" | tee -a "$GITHUB_OUTPUT"
git rev-parse 'HEAD^{tree}' > "$RUNNER_TEMP/checked"
echo "tree=$(cat "$RUNNER_TEMP/checked")" >> "$GITHUB_OUTPUT"
git diff --check "$base" HEAD
