# overpressure/linux

**TL;DR:** Valve's Steam Frame kernel (`linux-valve` 7.2) with the
[overpressure](https://github.com/overpressure/overpressure) project's changes for other standalone VR headsets, one
branch per layer. Changes move up the layers by merge pull requests, never by rebase. A headset's release is an
annotated tag `<headset>/7.2-N`, released with the kernel CI built for its commit; the headset's repository pins that
tag by commit and file hashes.

## Branches

| Branch | What |
| --- | --- |
| `valve/7.2` | Valve's own history: the public `sm8650-7.2` branch through the [evlaV mirror](https://github.com/evlaV/deckard-linux-no-oopsies), moved only forward, untouched |
| `common/7.2` | fixes any headset on Valve's tree can meet, and this repository's CI (`.github/`) |
| `msm8998/7.2` | Snapdragon 835 (MSM8998 and APQ8998) support shared across headsets |
| `monterey/7.2` | Meta Quest 1 board support on `msm8998/7.2`, the default branch of this fork |

[The layer list](layers) routes changes from Valve through Common and MSM8998 to Monterey.
This fork keeps `sm8250/7.2`, `phoenix/7.2` and `hollywood/7.2` as references.
[Upstream](https://github.com/overpressure/linux) maintains those branches.
They retain their own workflow files, so a direct push to one can still start its old workflows.

A change lands on the lowest layer it belongs to and moves up by pull request, merged with a merge commit; nothing is
rebased or force-pushed. A conflict is resolved in the pull request that meets it. Rulesets let the layers change only
by such pull requests with a passing `ci` check, `valve/7.2` only move forward, and tags never move.

## Workflows

| Workflow | When | What |
| --- | --- | --- |
| [Valve](workflows/valve.yml) | Mondays 05:23 UTC, and by hand | moves `valve/7.2` forward to Valve's newest commit ([scripts/valve.sh](scripts/valve.sh)) and starts Layers for it; a rewritten Valve branch fails the run. A schedule runs only from the default branch's copy |
| [Layers](workflows/layers.yml) | Pushes to `common/7.2` and `msm8998/7.2`, or a manual or Valve request | Opens a pull request into the next branch and starts its [build](scripts/layers.sh). Monterey is the last branch. |
| [Build](workflows/build.yml) | Pull requests into Common, MSM8998 and Monterey, Monterey pushes and release tags, or manual runs | Checks the change, reports the required `ci` result and handles releases. |

Each week, after the Valve workflow: review and merge its pull request into `common/7.2`, then the pull requests that
follow up the layers, each once its `ci` passes.

During Quest 1 bring-up a fork may have the Monterey template and no headset build recipe yet.
In that case Build compiles the MSM8998 device trees on the common, MSM8998 and Monterey branches.
This checks the hardware descriptions only. The normal kernel build takes over when the recipe lands.

## Tags and releases

| Tag | What |
| --- | --- |
| `<headset>/7.2-N` | this fork releases Monterey tags such as `monterey/7.2-1` |
| `valve/7.2-<hash>` | the commit of Valve's `linux-valve` that one of Valve's source packages for the Steam Frame was built from |

To release a headset's kernel:

1. An annotated tag on the headset's branch, its message the title and what changed:
   `git tag -a monterey/7.2-N origin/monterey/7.2`, then push it.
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

[Layers](scripts/layers.sh) opens a pull request with the workflow token and starts Build
for the source branch. For example, when `msm8998/7.2` moves, Layers opens a pull request
into `monterey/7.2`. Build reports `ci` on the source commit. The job in the dispatched run
is called `verdict for <head>` so it cannot stand in for the status on the pull request.

Each content is built once. A check of a change is keyed by the kernel's sources (the tree without `.github/`, so a
change to the CI alone builds nothing new), so the layers' pull requests find the build of the pull request that
brought the change and take seconds; a tag takes the push build of its commit. One change costs one build in its
pull request and one through a warm ccache on the push after its merge; its headset's tag costs none. A check build compiles through ccache, whose objects the cache of its
branch, its base or the default branch carries over, so it recompiles only what the change touches. GitHub keeps a
run's cache for its own branch, and only the default branch's reaches every pull request: so a push to a headset's
branch compiles through ccache instead of taking the pull request's build, and keeps that cache current. A change to
the kernel's configuration, even to its order, touches every file, so it compiles everything anyway.
