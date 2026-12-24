#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# A PR's merge commit and the resulting push have different hashes. Compare
# their entire trees, and only reuse a successful run from this repository.
set -euo pipefail
tree=$(git rev-parse 'HEAD^{tree}')
head=$(git rev-parse --verify -q HEAD^2) || exit 0
api="repos/$GITHUB_REPOSITORY/actions"
runs=$(gh api "$api/artifacts?name=checked-$tree" |
	jq -r --arg head "$head" --argjson repo "$GITHUB_REPOSITORY_ID" '
		.artifacts[] | select(.expired == false) | .workflow_run |
		select(.head_repository_id == $repo and .head_sha == $head) | .id') || exit 0
for id in $runs; do
	if gh api "$api/runs/$id" | jq -e '
		.conclusion == "success" and
		((.event == "pull_request" and .path == ".github/workflows/build.yml") or
		 (.event == "push" and .path == ".github/workflows/layers.yml" and .head_branch == "msm8998/7.2"))
	' >/dev/null; then
		echo "Run $id already passed for tree $tree"
		echo 'tested=true' >> "$GITHUB_OUTPUT"
		break
	fi
done
