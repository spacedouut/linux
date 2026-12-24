#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Run from the kernel root. Keep generated files out of the source tree.
set -euo pipefail
export ARCH=arm64 CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
command -v "${CROSS_COMPILE}gcc" >/dev/null || { echo "missing ${CROSS_COMPILE}gcc" >&2; exit 1; }
# ccache sees the output directory in compiler paths. Use the same name
# across isolated runner jobs, and a private directory for local checks.
if [[ -n ${RUNNER_TEMP:-} ]]; then
	build=$RUNNER_TEMP/arm64-check
	mkdir -- "$build"
else
	build=$(mktemp -d)
fi
trap 'rm -rf -- "$build"' EXIT
export KBUILD_OUTPUT=$build
declare -A targets=()
dts=arch/arm64/boot/dts
tools=tools/testing/overpressure/monterey
modules=()
trees=false
all_trees=false
prepare=false

# Direct users of private headers and the public Quest driver interfaces.
users() {
	local include=$1
	shift
	grep -rlF --include='*.c' -- "$include" "$@" >> "$build/users" || [[ $? == 1 ]]
}

for path in "$@"; do
	case "$path" in
	"$dts"/*Makefile) trees=true; all_trees=true ;;
	"$dts"/*|include/dt-bindings/*) trees=true ;;
	tools/testing/overpressure/*.config|arch/arm64/configs/*|*/Kconfig*|Kconfig*|Makefile) prepare=true ;;
	"$tools"/fan-sim.c|"$tools"/display/mock-dsi.c)
		if [[ -f $path ]]; then modules+=("$path"); prepare=true; fi ;;
	tools/*|Documentation/*|.github/*|scripts/*|arch/arm/*|arch/x86/*) ;;
	*.c|*.S)
		if [[ -f $path ]]; then targets["${path%.*}.o"]=1; else prepare=true; fi ;;
	drivers/*/*.h|sound/*/*.h) users "\"${path##*/}\"" "${path%/*}" ;;
	include/*.h)
		header=${path#include/}
		users "<${header#uapi/}>" drivers sound ;;
	drivers/*/Makefile|sound/*/Makefile) targets["${path%Makefile}"]=1 ;;
	esac
done
if [[ -s $build/users ]]; then
	while IFS= read -r src; do targets["${src%.c}.o"]=1; done < "$build/users"
fi

if $trees; then
	# A board file can include another .dts, not just a .dtsi. Ask the
	# preprocessor for the full chain, including shared binding headers.
	printf '%s\n' "$@" > "$build/changed"
	for src in "$dts"/qcom/msm8998-*.dts; do
		gcc -M -nostdinc -Iinclude -Iscripts/dtc/include-prefixes -undef -D__DTS__ \
			-x assembler-with-cpp "$src" | tr ' ' '\n' > "$build/deps"
		if $all_trees || grep -Fxqf "$build/changed" "$build/deps"; then
			name=${src#"$dts"/}
			targets["${name%.dts}.dtb"]=1
		fi
	done
	# A deleted source must also disappear from the board list.
	for path in "$@"; do
		if [[ $path == "$dts"/qcom/msm8998-*.dts && ! -f $path ]]; then
			name=${path##*/}
			if grep -Fq "${name%.dts}.dtb" "$dts/qcom/Makefile"; then
				echo "$path is missing but still listed in the Makefile" >&2
				exit 1
			fi
		fi
	done
fi

if ((${#targets[@]} == 0)); then
	if ! $prepare && $trees; then echo 'No MSM8998 tree uses these files'; exit 0; fi
	targets[prepare]=1
fi
# Restrict target names before passing them to make.
for target in "${!targets[@]}"; do
	[[ $target =~ ^[a-zA-Z0-9_][a-zA-Z0-9_./+-]*$ ]] || exit 1
done
printf 'Checking %s\n' "${!targets[@]}"
make -s defconfig
if [[ -f arch/arm64/configs/monterey.config ]]; then
	fragments=(arch/arm64/configs/monterey.config "$tools"/*.config)
	scripts/kconfig/merge_config.sh -m -O "$build" "$build/.config" "${fragments[@]}" > "$build/merge.log"
	make -s olddefconfig
fi
args=()
if command -v ccache >/dev/null; then args+=("CC=ccache ${CROSS_COMPILE}gcc"); fi
make -s -j"$(nproc)" "${args[@]}" "${!targets[@]}"

# The hardware simulators are external modules. Compile the objects without
# linking a complete kernel or booting the emulator.
if ((${#modules[@]})); then
	make -s -j"$(nproc)" "${args[@]}" modules_prepare
	mkdir "$build/sim"
	for source in "${modules[@]}"; do
		cp "$source" "$build/sim/"
		name=${source##*/}
		echo "obj-m += ${name%.c}.o" >> "$build/sim/Kbuild"
	done
	for source in "${modules[@]}"; do
		name=${source##*/}
		make -s "${args[@]}" M="$build/sim" "${name%.c}.o"
	done
fi
