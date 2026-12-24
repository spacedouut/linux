#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Keep names NUL-separated all the way from git to the check scripts.
set -euo pipefail
docs=false ci=false kernel=false tools=false
while IFS= read -r -d '' path; do
	case "$path" in
	CLAUDE.md|*.md|*.markdown|*.MD|Documentation/*|LICENSES/*|README|MAINTAINERS|COPYING)
		docs=true ;;
	.github/*) ci=true ;;
	tools/testing/overpressure/monterey/fan-sim.c|tools/testing/overpressure/monterey/display/mock-dsi.c|\
	tools/testing/overpressure/*.config) kernel=true ;;
	tools/testing/overpressure/*|tools/include/*) tools=true ;;
	include/uapi/*|arch/arm64/include/uapi/*) kernel=true; tools=true ;;
	*) kernel=true ;;
	esac
done
printf 'docs=%s\nci=%s\nkernel=%s\ntools=%s\n' "$docs" "$ci" "$kernel" "$tools"
