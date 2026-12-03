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
| `sm8250/7.2` | the Snapdragon XR2's (SM8250) blocks |
| `phoenix/7.2` | the PICO 4 ([overpressure/phoenix](https://github.com/overpressure/phoenix)): its drivers, device tree, `arch/arm64/configs/pico4.config` and driver tests; the default branch |
| `hollywood/7.2` | the Meta Quest 2 ([overpressure/hollywood](https://github.com/overpressure/hollywood)): its drivers, device tree and configuration, on `sm8250/7.2`; built once overpressure/hollywood has its `kernel/build-tree.sh`, until then its pushes and pull requests build nothing and pass |

[`.github/layers`](layers) lists each branch and the branch it takes its changes from. A headset's branch is named
after its repository, `overpressure/<headset>`, whose `kernel/build-tree.sh` builds it; the PICO 4's layers are
described in [phoenix's docs/internals/kernel.md](https://github.com/overpressure/phoenix/blob/main/docs/internals/kernel.md#changes-to-valves-tree).

A change lands on the lowest layer it belongs to and moves up by pull request, merged with a merge commit; nothing is
rebased or force-pushed. A conflict is resolved in the pull request that meets it. Rulesets let the layers change only
by such pull requests with a passing `ci` check, `valve/7.2` only move forward, and tags never move.

## Workflows

| Workflow | When | What |
| --- | --- | --- |
| [Valve](workflows/valve.yml) | Mondays 05:23 UTC, and by hand | moves `valve/7.2` forward to Valve's newest commit ([scripts/valve.sh](scripts/valve.sh)) and starts Layers for it; a rewritten Valve branch fails the run. A schedule runs only from the default branch's copy |
| [Layers](workflows/layers.yml) | a push to a layer, and by hand | opens a pull request from the branch into every layer built on it that lacks its commits, unless one is open, and starts one Build for them ([scripts/layers.sh](scripts/layers.sh)) |
| [Build](workflows/build.yml) | pull requests, pushes to a headset's branch, tags, and the Layers workflow's runs for its pull requests | builds each headset's kernel; for a pull request into a layer without a headset, every headset's branch built on it with the pull request merged in; lints the scripts and workflows; releases tags. Its `ci` job is the required check |

Each week, after the Valve workflow: review and merge its pull request into `common/7.2`, then the pull requests that
follow up the layers, each once its `ci` passes.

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
pull requests (`sm8250/7.2` into `phoenix/7.2` and into `hollywood/7.2`) have that commit as their head and share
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
