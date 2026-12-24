# Quest 1 Linux

**TL;DR:** Valve's Steam Frame kernel (`linux-valve` 7.2) with the
[overpressure](https://github.com/overpressure/overpressure) project's changes for other standalone VR headsets, one
branch per layer. Changes move up the layers by merge pull requests, never by rebase. A headset's release is an
annotated tag `<headset>/7.2-N`, released with the kernel CI built for its commit; the headset's repository pins that
tag by commit and file hashes.

## Branches

| Branch | What |
| --- | --- |
| `valve/7.2` | Valve's own history: imported from [upstream](https://github.com/overpressure/linux/tree/valve/7.2) on demand, moved only forward, untouched |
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

[Build](workflows/build.yml) runs one Ubuntu job called `ci` for pull requests into
Common, MSM8998 or Monterey. A new commit cancels the previous run for that pull request.
The job checks whitespace in the proposed merge and runs the relevant checks together.

| Changed files | Checks |
| --- | --- |
| Documentation | Local Markdown links and the link from CLAUDE.md to AGENTS.md |
| Device trees and bindings | Compile affected MSM8998 device trees |
| Kernel drivers | Cross-compile affected objects for ARM64, with ccache |
| Monterey test utilities | Build and run the applicable host tests |
| CI scripts and workflows | ShellCheck, actionlint and [routing tests](scripts/test-ci.sh) |

A push to Monterey looks for a successful check of the same Git tree and source commit.
If the merge changed any file, or the record expired or is unavailable, the job checks
the changes since the previous branch tip. Hardware tests stay local.

[Valve](workflows/valve.yml) is manual. Upstream follows Valve, and the workflow can
bring its `valve/7.2` branch into this fork with a fast-forward. No weekly job runs here.

[Full kernel](workflows/full.yml) runs by hand or on a Monterey release tag. Before the
Monterey repository has a release recipe, a manual run builds the RAM test kernel on
Monterey and uses the ARM64 default configuration on the lower layers. A release always
requires a recipe.

## The layers' pull requests

[Layers](workflows/layers.yml) opens a pull request into the next branch when Common
or MSM8998 advances. The Valve import starts Layers explicitly. For a bot-created
pull request the same job fetches the proposed merge, verifies its source commit and
runs the [same checks](actions/check/action.yml). It posts the result as `ci` on that
commit. Pull requests opened by a person use Build directly.

## Tags and releases

Push an annotated tag such as `monterey/7.2-1` on the tested Monterey branch.
The tag job builds once from that commit and publishes `Image.gz`, the device tree,
`config`, `version`, `build.json` and `SHA256SUMS`. The release notes record the
tooling commits and changes since the last release. Each build generates a module
signing key, so a rebuild can produce different bytes. After checking the release
on hardware, pin the tag, commit and file hashes in the headset repository.
