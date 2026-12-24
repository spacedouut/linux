#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Run cheap, hardware-free checks for changed Monterey test tools.
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$root"
monterey=tools/testing/overpressure/monterey
packages=false
if [[ ${1:-} == --packages ]]; then
	packages=true
	shift
fi

host_cc=${CC:-cc}
aarch64_cc=${AARCH64_CC:-${CROSS_COMPILE:-aarch64-linux-gnu-}gcc}
shell_files=()
python_files=()
c_sources=()
dt_sources=()
run_ipd=false
run_calibration=false
run_vulkan=false

add_unique() {
	local array_name=$1 value=$2 item
	local -n array=$array_name
	for item in "${array[@]}"; do
		[[ $item == "$value" ]] && return 0
	done
	array+=("$value")
}

add_c() {
	if [[ -f $1 ]]; then add_unique c_sources "$1"; fi
}

add_all_userspace_c() {
	local source
	for source in \
		"$monterey/check-speed.c" "$monterey/return-to-fastboot.c" \
		"$monterey/display/cycle-panels.c" "$monterey/display/gpu-eyes.c" \
		"$monterey/display/motion-view.c" "$monterey/display/scanout.c" \
		"$monterey/display/show-eyes.c" "$monterey/quad-stream.c" \
		"$monterey/still.c" "$monterey/test-audio.c" "$monterey/test-exposure.c" \
		"$monterey/vulkan/draw.c" "$monterey/vulkan/show.c"; do
		add_c "$source"
	done
}

is_shell_script() {
	local path=$1 first_line=
	[[ -f $path ]] || return 1
	[[ $path == *.sh ]] && return 0
	IFS= read -r first_line < "$path" || true
	[[ $first_line == '#!'*sh* ]]
}

for changed in "$@"; do
	path=$changed
	case $path in
	"$root"/*) path=${path#"$root"/} ;;
	./*) path=${path#./} ;;
	esac
	[[ $path == -- ]] && continue

	if [[ $path == "$monterey/"* ]]; then
		case $path in
		*.c)
			add_c "$path"
			;;
		*.py)
			[[ -f $path ]] && add_unique python_files "$path"
			if [[ $path == "$monterey/fetch-camera-libs.py" ||
			      $path == "$monterey/test-camera-calibration.py" ]]; then
				[[ -f $monterey/test-camera-calibration.py ]] && run_calibration=true
			fi
			;;
		*.dtso)
			[[ -f $path ]] && add_unique dt_sources "$path"
			;;
		*)
			if is_shell_script "$path"; then
				add_unique shell_files "$path"
			fi
			;;
		esac

		case $path in
		"$monterey/vulkan/"*.c|"$monterey/vulkan/"*.vert|"$monterey/vulkan/"*.frag|"$monterey/vulkan/Makefile")
			[[ -f $monterey/vulkan/Makefile ]] && run_vulkan=true
			;;
		"$monterey/test-ipd.sh"|"$monterey/check-ipd.sh")
			[[ -f $monterey/test-ipd.sh ]] && run_ipd=true ;;
		"$monterey/display/panel-kms.h")
			add_c "$monterey/display/cycle-panels.c"
			add_c "$monterey/display/gpu-eyes.c"
			add_c "$monterey/vulkan/show.c"
			;;
		"$monterey/display/pattern.h")
			add_c "$monterey/display/cycle-panels.c"
			add_c "$monterey/display/scanout.c"
			add_c "$monterey/display/show-eyes.c"
			;;
		"$monterey/display/boot-display.h")
			add_c "$monterey/display/motion-view.c"
			add_c "$monterey/display/show-eyes.c"
			;;
		esac
	fi

	case $path in
	include/uapi/linux/monterey-camera.h)
		add_c "$monterey/quad-stream.c"
		add_c "$monterey/still.c"
		;;
	include/uapi/*|arch/arm64/include/uapi/*|tools/include/*)
		add_all_userspace_c
		;;
	esac
done

# Resolve packages from the selected tests so shell and Python edits do not
# trigger apt or pull graphics libraries onto the runner.
if $packages; then
	deps=()
	if $run_vulkan; then deps+=(libvulkan-dev glslang-tools mesa-vulkan-drivers pkg-config); fi
	if ((${#dt_sources[@]})); then deps+=(device-tree-compiler); fi
	for source in "${c_sources[@]}"; do
		if grep -q '^#include <nolibc.h>' "$source"; then
			add_unique deps gcc-aarch64-linux-gnu
			add_unique deps libc6-dev-arm64-cross
		fi
		if [[ $source == "$monterey/display/gpu-eyes.c" ]]; then
			deps+=(libdrm-dev libegl-dev libgles-dev libgbm-dev libgl1-mesa-dri pkg-config)
		fi
	done
	if ((${#deps[@]})); then printf '%s\n' "${deps[@]}"; fi
	exit 0
fi

build=$(mktemp -d)
trap 'rm -rf -- "$build"' EXIT
mkdir "$build/tmp"
if $run_ipd; then
	ln -s "$root/$monterey/check-ipd.sh" "$build/check-ipd"
	PATH="$build:$PATH" sh "$monterey/test-ipd.sh"
fi

if ((${#shell_files[@]})); then
	for path in "${shell_files[@]}"; do
		first_line=$(sed -n '1p' "$path")
		if [[ $first_line == *bash* ]]; then
			echo "bash -n $path"
			bash -n "$path"
		else
			echo "sh -n $path"
			sh -n "$path"
		fi
	done
	if command -v shellcheck >/dev/null 2>&1; then
		shellcheck "${shell_files[@]}"
	else
		echo "ShellCheck skipped (optional package: shellcheck)."
	fi
fi

if ((${#python_files[@]})); then
	command -v python3 >/dev/null 2>&1 || {
		echo "python3 is required for changed Monterey Python tools." >&2
		exit 1
	}
	PYTHONPYCACHEPREFIX="$build/pycache" python3 -m py_compile "${python_files[@]}"
fi
if $run_calibration; then
	echo "Running Monterey camera calibration unit tests."
	PYTHONPYCACHEPREFIX="$build/pycache" python3 "$monterey/test-camera-calibration.py"
fi

for source in "${c_sources[@]}"; do
	name=${source#"$monterey"/}
	name=${name//\//_}
	name=${name%.c}
	output=$build/$name
	case $source in
	"$monterey/display/mock-dsi.c"|"$monterey/fan-sim.c")
		echo "Skipping kernel module $source (requires a configured full kernel build tree)."
		;;
	"$monterey/vulkan/draw.c")
		# The Vulkan Makefile builds and runs this source in host-selftest below.
		;;
	"$monterey/check-speed.c"|"$monterey/return-to-fastboot.c"|\
	"$monterey/display/cycle-panels.c"|"$monterey/display/scanout.c"|\
	"$monterey/display/show-eyes.c"|"$monterey/vulkan/show.c")
		command -v "$aarch64_cc" >/dev/null 2>&1 || {
			echo "$aarch64_cc is required to compile changed freestanding Monterey tools (Ubuntu package: gcc-aarch64-linux-gnu)." >&2
			exit 1
		}
		echo "Building ARM64 $source"
		TMPDIR="$build/tmp" "$aarch64_cc" -Os -static -nostdlib -no-pie -s \
			-Wall -Werror -fno-asynchronous-unwind-tables -fno-stack-protector \
			-I"$root/tools/include/nolibc" -I"$root/arch/arm64/include/uapi" \
			-idirafter "$root/include/uapi" \
			"$source" -o "$output"
		;;
	"$monterey/display/gpu-eyes.c")
		command -v pkg-config >/dev/null 2>&1 || {
			echo "pkg-config and EGL, GLESv2, GBM and libdrm development packages are required for gpu-eyes.c." >&2
			exit 1
		}
		pkg-config --exists egl glesv2 gbm libdrm || {
			echo "Install libegl1-mesa-dev libgles2-mesa-dev libgbm-dev and libdrm-dev to check gpu-eyes.c." >&2
			exit 1
		}
		read -r -a gpu_cflags <<< "$(pkg-config --cflags egl glesv2 gbm libdrm)"
		read -r -a gpu_libs <<< "$(pkg-config --libs egl glesv2 gbm libdrm)"
		echo "Building and simulating $source with Mesa software rendering"
		TMPDIR="$build/tmp" "$host_cc" -O2 -Wall -Wextra -std=gnu11 \
			"${gpu_cflags[@]}" "$source" "${gpu_libs[@]}" -o "$output"
		LIBGL_ALWAYS_SOFTWARE=1 "$output" --simulate
		;;
	"$monterey/display/motion-view.c")
		echo "Building and running $source --simulate"
		TMPDIR="$build/tmp" "$host_cc" -O2 -Wall -Wextra -std=gnu11 \
			"$source" -lm -o "$output"
		"$output" --simulate
		;;
	"$monterey/test-audio.c")
		TMPDIR="$build/tmp" "$host_cc" -O2 -Wall -Wextra -std=gnu11 \
			"$source" -lm -o "$output"
		;;
	*)
		TMPDIR="$build/tmp" "$host_cc" -O2 -Wall -Wextra -std=gnu11 \
			-I"$root/tools/include" -I"$root/include/uapi" \
			"$source" -lm -o "$output"
		;;
	esac
done

if ((${#dt_sources[@]})); then
	command -v dtc >/dev/null 2>&1 || {
		echo "dtc is required for changed Monterey overlays (Ubuntu package: device-tree-compiler)." >&2
		exit 1
	}
	for source in "${dt_sources[@]}"; do
		name=${source#"$monterey"/}
		name=${name//\//_}
		echo "Compiling $source"
		cpp -nostdinc -I"$root/include" -undef -D__DTS__ -x assembler-with-cpp "$source" |
			dtc -@ -I dts -O dtb -o "$build/${name%.dtso}.dtbo" -
	done
fi

if $run_vulkan; then
	command -v make >/dev/null 2>&1 || { echo "make is required for the Vulkan selftest." >&2; exit 1; }
	command -v glslangValidator >/dev/null 2>&1 || {
		echo "glslangValidator is required for the Vulkan selftest (Ubuntu package: glslang-tools)." >&2
		exit 1
	}
	pkg-config --exists vulkan || {
		echo "Vulkan headers and loader are required (Ubuntu package: libvulkan-dev)." >&2
		exit 1
	}
	icd=${VULKAN_LAVAPIPE_ICD:-}
	if [[ -z $icd ]]; then
		for candidate in /usr/share/vulkan/icd.d/lvp_icd*.json /etc/vulkan/icd.d/lvp_icd*.json; do
			if [[ -f $candidate ]]; then
				icd=$candidate
				break
			fi
		done
	fi
	[[ -n $icd && -f $icd ]] || {
		echo "Mesa lavapipe ICD is required for Vulkan host-selftest (Ubuntu package: mesa-vulkan-drivers)." >&2
		exit 1
	}
	echo "Running Vulkan host-selftest with $icd"
	env -u VK_ICD_FILENAMES VK_DRIVER_FILES="$icd" \
		make -C "$monterey/vulkan" OUT_DIR="$build/vulkan" host-selftest
fi
