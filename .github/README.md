# Quest 1 kernel

This fork of [overpressure/linux](https://github.com/overpressure/linux) targets the Meta Quest 1 on
Valve's Steam Frame kernel. The default branch is `monterey/7.2`. The port starts from Overpressure
common commit `6843a162df60`. Older experiments are preserved under `archive/monterey-20261226/`.

## Build the Quest 1 SteamOS snapshot

This branch, `integration/quest1-steamos-7.2`, collects the Samsung PVT B port in one checkout.
The [original kernel snapshot](https://github.com/spacedouut/linux/commit/1139f6c689feb4f74a7f6279698c130412f9668a)
contains the sources from the first 7.2 handoff. The branch also includes the follow-up changes below.

On Ubuntu, run these commands in a fresh directory. No headset, calibration log or firmware is needed
to compile the kernel.

```bash
sudo apt-get install build-essential git gcc-aarch64-linux-gnu binutils-aarch64-linux-gnu bc bison flex libelf-dev libssl-dev perl python3
git clone --depth 1 --branch integration/quest1-steamos-7.2 https://github.com/spacedouut/linux.git
cd linux
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- LOCALVERSION=${LOCALVERSION-}
export KBUILD_BUILD_USER=${KBUILD_BUILD_USER:-monterey} KBUILD_BUILD_HOST=${KBUILD_BUILD_HOST:-builder}
export KBUILD_BUILD_VERSION=${KBUILD_BUILD_VERSION:-1}
export KBUILD_BUILD_TIMESTAMP=${KBUILD_BUILD_TIMESTAMP:-2026-12-27T06:45:00Z}
make monterey_defconfig
make -j4 Image.gz modules qcom/msm8998-oculus-monterey-pvt-b-sdc-steamos.dtb
```

The kernel is in `arch/arm64/boot/Image.gz` and the DTB is under `arch/arm64/boot/dts/qcom/`.
Ashmem is built in. Remove any explicit load of `monterey-ashmem.ko` from a new ramdisk.
Firmware, the boot ramdisk and the installed OS remain separate. Use the matching kernel and DTB.
The SteamOS DTB requests `a540_zap.mdt`, `venus.mdt`, `mba.mbn` and `modem.mdt` from the flat
firmware directory populated by Nicolas’ `device/holo-android-blobs.sh`. Stage the files and their
segments before starting the consumers.

### Bluetooth on the existing installation

On 7.2 the serdev driver owns the UART, regulators and power pulses. The 4.4 service's `btattach`
command requires a separate tty owner and cannot run unchanged. The Monterey build helper's
`kernel/pack-bluetooth` supplies a release-specific systemd override. For manual integration, keep
the following sequence in `quest1-bluetooth.service` after the firmware and persist mounts and before
BlueZ. Keep both modules out of early autoload paths.

1. Make `/run/fw/qca` point to `.` for the flat WCN3990 firmware. Load `drivers/bluetooth/btqca.ko`.
2. Read this headset's `/mnt/vendor/persist/bluetooth/.bt_nv.bin`. Verify the nine-byte record
   starts with `01 01 06`. Write the remaining six bytes as 12 hex digits in file order to
   `/sys/module/btqca/parameters/nvm_bdaddr`.
3. Load `drivers/bluetooth/hci_uart.ko`. Check the public address with `btmgmt info` in reverse
   byte order. Leave 4.4's startup and shutdown commands in place for boots of that kernel.

### Board behavior

The SteamOS DTB uses the bootloader's existing 1 MiB ramoops area. Save any previous crash
logs before the first boot. USB uses the SuperSpeed PHY and Type-C orientation switch. The
connector remains a device and power sink. There is no automatic VBUS source grant.

The governor starts as `schedutil`. Nicolas’ `device/holo-perf.sh` can select `interactive`
and tune each cluster through its policy directory. Clusters using scheduler load share the
tick-rounded `timer_rate` window. Cooling uses the fan trips and hysteresis
from the device tree. A cool standby request can keep the fan off across incidental wakes.

This is a development build. Runtime GPU voltage calibration needs hardware verification.
Earlier SteamVR sessions reported GPU translation faults and Wi-Fi DMA faults remain unresolved.
Charging stays under firmware control and analog playback remains gated.

## Branches

| Branch | Scope |
| --- | --- |
| `valve/7.2` | Valve's own history, advanced only by the import workflow |
| `common/7.2` | Cross-SoC fixes and repository CI |
| `msm8998/7.2` | Snapdragon 835 support shared by boards |
| `monterey/7.2` | Quest 1 hardware, kernel configuration and tests |

[Layers](layers) follows the rows in order. The SM8250, Phoenix and Hollywood branches are upstream
references outside the fork's automation. See [AGENTS.md](../AGENTS.md) for choosing a target.
Open a pull request into the appropriate layer and merge it with a merge commit after `ci` passes.

## Workflows

| Workflow | When | What |
| --- | --- | --- |
| [Valve](workflows/valve.yml) | Paused on this fork | moves `valve/7.2` forward to Valve's newest commit ([scripts/valve.sh](scripts/valve.sh)) and starts Layers for it; a rewritten Valve branch fails the run. A schedule runs only from the default branch's copy |
| [Layers](workflows/layers.yml) | pushes to common or MSM8998, and by hand | opens a pull request from the branch into every layer built on it that lacks its commits, unless one is open, and starts one Build for them ([scripts/layers.sh](scripts/layers.sh)) |
| [Build](workflows/build.yml) | pull requests, pushes to a headset's branch, tags, and the Layers workflow's runs for its pull requests | builds each headset's kernel; for a pull request into a layer without a headset, every headset's branch built on it with the pull request merged in; lints the scripts and workflows; releases tags. Its `ci` job is the required check |

Until [the device repository](https://github.com/spacedouut/monterey) supplies a kernel recipe,
Build checks scripts, workflows and documentation only. A green check does not establish that the
kernel compiles or boots. Include local build evidence with port changes.

## Tags and releases

| Tag | What |
| --- | --- |
| `<headset>/7.2-N` | a headset's release, `N` counting up from 1 (`phoenix/7.2-1`) |
| `valve/7.2-<hash>` | the commit of Valve's `linux-valve` that one of Valve's source packages for the Steam Frame was built from |

To release a headset's kernel:

1. An annotated tag on the headset's branch, its message the title and what changed:
   `git tag -a phoenix/7.2-N origin/phoenix/7.2`, then push it.
2. CI releases the kernel the push build of the tag's commit made, without building again; a commit without a
   successful push build is built once in the tag's run. The release holds `Image.gz`, the device tree, `config`,
   `version`, `build.json` (the commit, the kernel's banner, the tooling's commits, the build image) and
   `SHA256SUMS`. The kernel's configuration (Valve's) signs modules with a key each build generates, so two builds
   of a commit never give the same `Image.gz`: a release is one build, and a rebuild of it differs in that key.
   The notes name the tooling's commits, the change list since the headset's previous tag and Valve's commit. The
   newest release, of whichever headset, is marked the latest.
3. The headset's repository pins the tag, its commit and the files' hashes (phoenix's
   [kernel.json](https://github.com/overpressure/phoenix/blob/main/kernel.json)) and checks the
   files against them.

A release is an exact pin, not a channel: there are no preview or beta kernels here. Before a headset pins a new
tag, its own release checklist verifies it on the hardware (phoenix's
[docs/develop/releasing.md](https://github.com/overpressure/phoenix/blob/main/docs/develop/releasing.md#release-checklist)).

## The layers' pull requests

Layers opens its pull requests with the workflow's own token, and a pull request opened with it starts no workflow.
So Layers starts their Build itself: one run with `head` set to the branch that moves up, on that branch, or on its
one layer for `valve/7.2`, whose tree has no workflows. It builds every headset's branch built on it with `head`
merged in, and sets the status `ci` on `head`'s commit, the check its pull requests wait for. All of a branch's
pull requests (for example, `msm8998/7.2` into `monterey/7.2`) have that commit as their head and share
its status, so one run judges them all; a run per pull request would let the quickest one's verdict stand for the
others. Its own gate job is named `verdict for <head>`, so that the run's own check never stands for the status.

Each content is built once. A check of a change is keyed by the kernel's sources (the tree without `.github/`, so a
change to the CI alone builds nothing new), so the layers' pull requests find the build of the pull request that
brought the change and take seconds; a tag takes the push build of its commit. One change costs one build in its
pull request and one through a warm ccache on the push after its merge; its headset's tag costs none. A check build compiles through ccache, whose objects the cache of its
branch, its base or the default branch carries over, so it recompiles only what the change touches. GitHub keeps a
run's cache for its own branch, and only the default branch's reaches every pull request: so a push to a headset's
branch compiles through ccache instead of taking the pull request's build, and keeps that cache current. A change to
the kernel's configuration, even to its order, touches every file, so it compiles everything anyway.
