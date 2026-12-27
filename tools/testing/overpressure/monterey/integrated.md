# Quest A integrated SteamOS regression tests

Use the resolved kernel configuration and the exact PVT B Samsung DTB being
packed. Build the matching Meta 4.4 reference DTB as in [README.md](README.md).
The host needs Python 3.11 or newer with pylibfdt, bubblewrap and static BusyBox.
From the Linux tree in Bash, set `KBUILD_OUTPUT`, `META_DTB` and `MONTEREY`
(the Quest device repository), then run

```bash
t=tools/testing/overpressure/monterey
args=(--fragment arch/arm64/configs/monterey-integrated.config
      --config "$KBUILD_OUTPUT/.config" --reference "$META_DTB"
      --dtb "$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom/msm8998-oculus-monterey-pvt-b-sdc-steamos.dtb")
python3 "$t/check-integrated.py" "${args[@]}"
python3 "$t/test-integrated.py" "${args[@]}"
"$t/check-handoff.sh" "$MONTEREY/ramdisk"
```

The default is USB2. Add `--usb3` to both Python invocations only for the
optional Type-C tree with the corresponding `check-cooling.py --usb3` support.
The checks reuse the display, audio, radio, SyncBoss and cooling tests. They
also compare active GPIO, default mux, BAM, IOMMU, primary SoC register base
and firmware memory claims by provider. The panel and amplifier startup
states, shared rails and single 257 MHz GPU vote are specific to this profile.
The test does not establish per-unit voltage provenance or optical safety.

The mutation suite operates in memory and temporary directories. The handoff
test runs the device repository's storage, gadget and prepare scripts inside
a disposable filesystem with simulated block operations, configfs and mounts.
It expects a unique userdata label and the legacy layout. The RAM overlay must
mask updates and leave USB recovery independent of network management.
Run the device repository's ramdisk QEMU test separately for actual mounts and
PID 1 handoff.

## Private firmware inputs

Keep the staging directory and any trusted per-unit SHA-256 inventory private.
Use `sha256sum` format with paths relative to the staging directory. Store the
manifest outside that directory. Omit `--manifest` for a structural check only.

For wear detection stage the same unit's four factory files at the firmware
root. Keep `PROX_PS_CAL_VERSION`, `PROX_PS_CANC`, `PROX_PS_THDL` and
`PROX_PS_THDH` byte-for-byte and include them in the inventory. The checker
accepts an omitted set for isolated tests and rejects incomplete sets or
values the SyncBoss driver cannot use. A valid set alone cannot prove that
the MCU received the calibration or detected a wear transition.

```bash
python3 "$t/check-firmware.py" "$firmware" --early --manifest "$early_manifest"
python3 "$t/check-firmware.py" "$firmware" --wireless "$wireless" --manifest "$early_manifest"
```

Both commands check the CM7104, ADSP, GPU, ath10k metadata and signed regulatory
database inputs. The second also checks the staged radio scripts and AArch64
UART module header. The wireless staging tool checks kernel release and tool
digests. Radio calibration and firmware must come from this headset after
handoff. For the complete tree, run `check-firmware.py /run/monterey/firmware`
after wireless startup, optionally with a separate full manifest. This adds
the modem, WLAN board and QCA Bluetooth files. The MDT checks cover split
ELF32 program headers, segment lengths and carveout bounds. Only the hardware
can prove successful signed firmware authentication and operation.

## Installed session

On a supervised boot with USB connected, run `python3 check-steamos.py` as
root and `python3 check-steamos.py --session` as the SteamOS session account.
These read-only diagnostics check the live system, USB state, ALSA mixer
lookups, battery reporting, device access and clock interfaces. The target is
the original ABI, so gaps such as a changed ALSA driver name or missing EQ
controls are reported even if an overlay works around them. Confirm a fresh
serial shell, DHCP lease, GPU submission, audio streaming and presentation
separately. The host fixtures cannot prove those operations.

Reference contracts come from Quest1-SteamOS `bc10346afe36`,
`tools/build-boot.sh`, `initrd/{init,rootsel.sh}`, `device/holo-*.sh`,
`device/q1-steamos-manager.py` and `src/monado/src/xrt/compositor/main/comp_window_mdp*.c`.
The board reference is Meta `6929f734ce0e`,
`arch/arm64/boot/dts/oculus/vs1-pvt-b-sdc.dts`.

## A540 render submission probe

Build `render-access.c` for ARM64 with the Android r28c NDK. Point
`META` at the Quest 4.4 checkout (6929f734ce0e) for both UAPI headers.

```bash
headers=$(mktemp -d)
cp "$META"/include/uapi/linux/{ion,msm_kgsl}.h "$headers/"
"$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang" \
    -static -O2 -s -Wall -Wextra -Werror -I"$headers" \
    tools/testing/overpressure/monterey/render-access.c -o "$headers/render-access"
```

Use an isolated RAM boot with the panels off and a working return timer.
The root harness takes `RENDER_GID MEMBER_UID OTHER_UID` and checks the
0660 node modes, a nonmember, and a member with no capabilities. The
default build must reject KGSL submission. For a controlled test build
with `CONFIG_DRM_MSM_A540_KGSL_RENDER=y`, append `--submit` to those
arguments. Alternatively run `render-access --member-submit` under
the installed session account with its normal supplementary groups.
This mode rejects root and retained capabilities and checks that
native MSM submission and inherited KGSL descriptors remain restricted.

The probe submits eight alternating writes from two private KGSL opens
using the same GPU virtual address. It checks both buffers, fence status
and retired timestamps after each write. Each queue must reject a dependency
on its own next timestamp and accept its previous one. The ordinary queue
must reject CPU waits and fence exports before submission. The queue with
user-generated timestamps must allow an early export and leave the fence
unsignaled until submission. The probe pauses halfway to allow autosuspend.
Check the kernel log for GPU faults and recovery. A pass demonstrates
these operations for a trusted client. It does not establish protection
against arbitrary indirect buffers or prove Vulkan presentation.
