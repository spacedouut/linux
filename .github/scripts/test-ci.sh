#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Exercise routing without network calls, build dependencies or a headset.
set -euo pipefail
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
scripts=.github/scripts
for script in changes routes check-kernel check-tools layers tested-tree; do
	test -x "$scripts/$script.sh" || { echo "Missing executable: $script.sh" >&2; exit 1; }
done

route() {
	local expected=$1 actual
	shift
	actual=$(printf '%s\0' "$@" | "$scripts/routes.sh" | sed -n 's/=true$//p' | paste -sd ' ')
	if [[ $actual != "$expected" ]]; then
		echo "Expected '$expected' for $*, got '$actual'" >&2
		exit 1
	fi
}
route docs Documentation/arm64/qcom/monterey/README.md .github/README.md
route ci .github/scripts/changes.sh .github/workflows/build.yml .github/actions/check/action.yml
route kernel drivers/gpu/drm/msm/msm_drv.c arch/arm64/boot/dts/qcom/msm8998.dtsi
route kernel tools/testing/overpressure/monterey/fan-sim.c tools/testing/overpressure/monterey/display/mock-dsi.c
route kernel tools/testing/overpressure/monterey/display/mock-syncboss.c
route tools tools/testing/overpressure/monterey/test-ipd.sh
route 'kernel tools' include/uapi/linux/input.h
route 'docs ci kernel tools' 'docs/space here.md' .github/layers sound/soc/qcom/foo.c tools/testing/overpressure/monterey/display/gpu-eyes.c

# A PR update's "before" is the old source tip. Only a push should use it.
(
	export RUNNER_TEMP="$scratch/events"
	mkdir "$RUNNER_TEMP"
	ln -s "$PWD/.github" "$RUNNER_TEMP/.github"
	cd "$RUNNER_TEMP"
	git init -q -b target
	git config user.name 'CI test'
	git config user.email 'ci@example.invalid'
	git commit -qm initial --allow-empty
	before=$(git rev-parse HEAD)
	echo existing > board.md
	git add board.md
	git commit -qm board
	echo new > driver.c
	git add driver.c
	git commit -qm driver
	GITHUB_OUTPUT=/dev/null GITHUB_EVENT_NAME=pull_request .github/scripts/changes.sh "$before" > /dev/null
	printf 'driver.c\0' | cmp - paths
	GITHUB_OUTPUT=/dev/null GITHUB_EVENT_NAME=push .github/scripts/changes.sh "$before" > /dev/null
	printf 'board.md\0driver.c\0' | cmp - paths
)

# A board variant can include another board which includes a common .dtsi.
# Exercise real dependency discovery with a Makefile that records its targets.
(
	checker=$PWD/$scripts/check-kernel.sh
	cd "$scratch"
	dts=arch/arm64/boot/dts/qcom
	mkdir -p "$dts" drivers/clock
	touch "$dts/shared.dtsi" "$dts/msm8998-other.dts"
	echo '#include "shared.dtsi"' > "$dts/msm8998-base.dts"
	echo '#include "msm8998-base.dts"' > "$dts/msm8998-variant.dts"
	echo '#include "clock.h"' > drivers/clock/clock.c
	printf '%%:\n\t@echo "$@" >> built\n' > Makefile
	ln -s "$(command -v gcc)" test-gcc
	MAKEFLAGS=-r CROSS_COMPILE="$scratch/test-" "$checker" "$dts/shared.dtsi" drivers/clock/clock.h
	diff -u <(printf '%s\n' defconfig drivers/clock/clock.o qcom/msm8998-{base,variant}.dtb) <(LC_ALL=C sort built)
)

# A sparse doc checkout can link to files and directories outside the cone.
(
	checker=$PWD/$scripts/check-docs.py
	cd "$scratch"
	command git init -q
	mkdir -p docs src
	echo '# Setup' > docs/setup.md
	touch src/driver.c
	command git add -f docs/setup.md src/driver.c
	rm src/driver.c
	rmdir src
	echo '[driver](../src/driver.c) [sources](../src/) [setup](setup.md#setup)' > docs/page.md
	python3 "$checker" docs/page.md
	echo '[missing](../src/not-here.c)' >> docs/page.md
	if python3 "$checker" docs/page.md > log 2>&1; then exit 1; fi
	grep -q 'missing link target' log
)

export GITHUB_OUTPUT="$scratch/outputs" GITHUB_REPOSITORY=test/linux GITHUB_REPOSITORY_ID=42
export GITHUB_SERVER_URL=https://github.com GITHUB_RUN_ID=1
gh() {
	case "$*" in
	"api repos/test/linux/compare/$INTO...$FROM "*) echo 1 ;;
	"pr list --repo test/linux --head $FROM --base $INTO "*) echo "$OPEN" ;;
	"pr create --repo test/linux --head $FROM --base $INTO "*) echo https://github.com/test/linux/pull/11 ;;
	"api repos/test/linux/branches/$FROM "*) echo abc ;;
	"api repos/test/linux/statuses/abc "*) ;;
	"api repos/test/linux/actions/artifacts?name=checked-tree")
		echo '{"artifacts":[{"expired":false,"workflow_run":{"id":3,"head_repository_id":42,"head_sha":"head"}}]}' ;;
	"api repos/test/linux/actions/runs/3") echo "$RUN" ;;
	*) echo "Unexpected gh call: $*" >&2; return 1 ;;
	esac
}
export -f gh
export FROM INTO OPEN
diff -u <(printf '%s\n' 'valve/7.2 common/7.2' 'common/7.2 msm8998/7.2' 'msm8998/7.2 monterey/7.2') \
	<(awk 'NF && !/^#/ {print $1, $2}' .github/layers)
while read -r FROM INTO; do
	for OPEN in '' '11 app/github-actions' '11 person'; do
		: > "$GITHUB_OUTPUT"
		"$scripts/layers.sh" "$FROM"
		if [[ $OPEN == '11 person' ]]; then
			test ! -s "$GITHUB_OUTPUT"
		else
			grep -qx 'pr=11' "$GITHUB_OUTPUT"
			grep -qx 'head=abc' "$GITHUB_OUTPUT"
		fi
	done
done < <(grep -v '^#' .github/layers)

git() {
	case "$*" in
	'rev-parse HEAD^{tree}') echo tree ;;
	'rev-parse --verify -q HEAD^2') echo head ;;
	*) return 1 ;;
	esac
}
export -f git
export RUN='{"conclusion":"success","event":"pull_request","path":".github/workflows/build.yml"}'
"$scripts/tested-tree.sh"
grep -qx tested=true "$GITHUB_OUTPUT"
for RUN in "${RUN/success/failure}" "${RUN/build.yml/other.yml}" "${RUN/pull_request/push}"; do
	: > "$GITHUB_OUTPUT"
	"$scripts/tested-tree.sh"
	test ! -s "$GITHUB_OUTPUT"
done
