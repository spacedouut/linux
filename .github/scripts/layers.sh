#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Each active layer feeds exactly one branch. Token-created PRs need their
# own check on the source commit, which the Layers job runs in place.
set -euo pipefail
from=${1:?usage: layers.sh FROM}
repo=${GITHUB_REPOSITORY:?}
into=$(awk -v from="$from" '$1 == from {print $2}' .github/layers)
[[ -n $into && $into != *$'\n'* ]] || exit 1
compare=$(gh api "repos/$repo/compare/$into...$from" --jq .ahead_by)
if [[ $compare == 0 ]]; then
	echo "$into already has every commit of $from."
	exit 0
fi
pr=$(gh pr list --repo "$repo" --head "$from" --base "$into" --state open \
	--json number,isCrossRepository,author --jq '.[] | select(.isCrossRepository == false) | [.number,.author.login] | @tsv')
if [[ -z $pr ]]; then
	url=$(gh pr create --repo "$repo" --head "$from" --base "$into" --title "$from into $into" \
		--body "Bring $compare commits into $into. Merge with a merge commit once ci passes.")
	number=${url##*/}
else
	read -r number author <<< "$pr"
	if [[ $author != 'app/github-actions' && $author != 'github-actions[bot]' ]]; then
		echo "PR #$number already uses the normal pull request workflow."
		exit 0
	fi
fi
[[ $number =~ ^[0-9]+$ ]]
head=$(gh api "repos/$repo/branches/$from" --jq .commit.sha)
echo "Checking $from at $head in $into on PR #$number"
gh api "repos/$repo/statuses/$head" --silent -f state=pending -f context=ci \
	-f target_url="$GITHUB_SERVER_URL/$repo/actions/runs/$GITHUB_RUN_ID"
printf 'pr=%s\nhead=%s\n' "$number" "$head" >> "$GITHUB_OUTPUT"
