# AGENTS.md

This fork ports Valve's Steam Frame kernel to the Meta Quest 1. The default is `monterey/7.2`.
The [layer map](.github/layers) routes changes from `valve/7.2` through `common/7.2` and
`msm8998/7.2` to `monterey/7.2`. Leave the XR2 reference branches and `archive/*` alone.

## Choose the target before editing

- **Quest 1 → `monterey/7.2`.** Put board wiring, power limits, panels, SyncBoss, device configuration
  and device tests here. Keep board differences in DT where possible.
- **Snapdragon 835 → `msm8998/7.2`.** Use this for shared MSM8998/APQ8998 support that another
  headset could use without Oculus hardware. Examples include SoC clocks, DSP domains and Adreno 540
  support. Keep board policy out of this layer. Leave it empty until a shared change is needed.
- **Cross-SoC → `common/7.2`.** Avoid changes here unless explicitly instructed. For a genuine shared
  fix or repository-wide CI change, explain which other targets need it and propose it separately.
  A shared file path alone does not justify a common change.
- **Valve → `valve/7.2`.** Only the import workflow advances this branch.

Base each topic on its intended target and open its pull request against that same layer. Split mixed
changes by responsibility. Merge the shared prerequisite first and let Layers carry it up before landing
the dependent board change. Never merge the board branch back into a parent or cherry-pick it across layers.

The project's rules for issues, documents, code and changes:
[conventions](https://github.com/overpressure/overpressure/blob/main/docs/develop/conventions.md).

## Setup and commands

The tree is large: clone one branch, without blobs, and check out only what you need
(`git clone --filter=blob:none --single-branch --branch <layer>/7.2 https://github.com/spacedouut/linux`).
Until [Monterey](https://github.com/spacedouut/monterey) provides a build recipe, CI runs lint only.
Record the actual local build and test results in each PR. The Phoenix command below illustrates how
a kernel is built with overpressure's tooling in its build container, by the headset's `kernel.json`, from a
checkout of overpressure with the headset in `devices/<codename>/` and this tree in `out/linux`, as
[the Build workflow](.github/workflows/build.yml) does:

```sh
uv run python -m overpressure container run -- \
    bash overpressure/build/build-kernel.sh devices/phoenix out/linux /var/tmp/kernel out/kernel
shellcheck .github/scripts/*.sh                  # the CI's scripts (CI also runs actionlint on the workflows)
python OVERPRESSURE/scripts/check-docs.py --repo . --agents   # AGENTS.md's links and CLAUDE.md; OVERPRESSURE: a checkout of it
```

A headset's own kernel tests are `tools/testing/overpressure/<headset>/run.sh` on its branch. The PICO 4's changes
and how they are tested on the headset: phoenix's
[kernel.md](https://github.com/overpressure/phoenix/blob/main/docs/internals/kernel.md#changes-to-valves-tree).

## Layout

- `.github/layers`: each branch and the branch it takes its changes from.
- `.github/workflows/`: `valve.yml` (imports paused on this fork), `layers.yml` (opens
  the merge pull requests up the layers), `build.yml` (builds each headset's kernel, lints, releases tags; its `ci`
  is the required check). `.github/scripts/`: their shell scripts.
- Everything else is the kernel ([branches](.github/README.md#branches), [workflows](.github/README.md#workflows)).

## Hard rules

- **Never rebase or force-push** a layer branch, and never move or delete a tag. A change lands on the lowest layer
  it belongs to and moves up by pull request, merged with a merge commit; a conflict is resolved in the pull
  request that meets it. `valve/7.2` only moves forward, by the Valve workflow.
- **Kernel code follows the kernel's own process:** GPL-2.0-only with SPDX identifiers, the kernel's coding style
  and commit subjects (`subsystem: driver - summary`), and its rules for AI assistants
  (`Documentation/process/coding-assistants.rst`: an agent never adds a `Signed-off-by`). CI and documents take
  conventional commit titles (`ci:`, `docs:`).
- **Valve's `.gitignore` ignores dotfiles:** add `.github/` files with `git add -f`. On Windows a checkout shows
  the kernel's case-colliding files as modified: stage only your files by name, never `commit -a`.
- **A kernel reaches a headset only through a tag** that the headset's repository pins after its release checklist
  on the hardware; hardware tests need the recoverable path the headset's `AGENTS.md` defines.

## Changes

Use a merge commit after `ci` passes. The Layers workflow opens follow-up pull requests to the next
layer. Review and merge each separately. When contributing back to Overpressure, follow its
[review rules](https://github.com/overpressure/.github/blob/main/GOVERNANCE.md#reviews).
See [tags and releases](.github/README.md#tags-and-releases) for release requirements.
