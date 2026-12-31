# Releasing msga

Releases are built, tested and published by GitHub Actions on the public repo,
`punarinta/make-slack-great-again`. The workflow is `.github/workflows/release.yml`.
Nothing runs on `master`. The private dev repo has no CI.

## The flow

1. Sync the mirror (`scripts/sync-to-public.sh`) and
   commit to the mirror's `master` as usual.
   - **The PEOS package's port** (private repo, before the merge below): in a clone of
     `peos-research/msga`, `scripts/sync-to-peos-package.sh --push <clone>`. It copies the port
     (`src/port/peos`, the port headers, the manifest with the release's version) into the
     package and pushes `msga N.0.0 port` to its `master`; the version is the one the release
     will get (the last release's + 1; `--version N` to name it). Until the core of the same
     version arrives (the `peos-publish` job, step 3) the OS refuses to build the package, as
     its `CONTRACT.md` 4 says. See "The PEOS package" below.
2. On GitHub, open a pull request from `master` into `release`. **Its description becomes the
   release notes.**
   - The PR runs the full pipeline without publishing:
     - Linux static (musl) with tests and an X11 smoke launch
     - Windows (clang + mingw-w64) with a Wine smoke launch
     - FreeBSD and OpenBSD (cross-built)
     - macOS arm64 with tests and the DMG, built on macOS 26; the same build and tests run
       on macOS 15 as a check for older systems
     - macOS x86_64 (Intel Macs) with tests and its own DMG, built on `macos-15-intel`.
       GitHub keeps that runner "until August 2027" (actions/runner-images#13045); after
       that the Intel build has to be cross-compiled on an arm64 runner
     - a Flatpak build and lint
     - the FlatPark package unpacking the new Linux binary (`packaging/flatpark/stage.sh`)
     - the PEOS package's C++ core (`scripts/make-peos-prebuilt.sh`, job `peos`), kept as the
       artifact `prebuilt-peos`
     - the Multibackend build (`-DMSGA_MULTIBACKEND=ON`, adds Mattermost) for Linux,
       Windows and macOS arm64 (not for Intel Macs): the same scripts with `--multi`, tests
       included, as `-multi` assets (`msga-linux-x86_64-multi`,
       `msga-windows-x86_64-multi.exe`, `msga-macos-arm64-multi.dmg`). It ships as
       msga.app downloads only: no cask, Flatpak or FlatPark package. Its updater asks for
       the `-multi` assets, so each build stays its own kind
   - A red check means don't merge. Fix it on `master` and sync again; the PR re-runs by itself.
3. Merge the PR (a merge commit). If nothing landed on `master` since the PR's checks, the
   release is the exact code the PR tested: its binaries are published at once, no builds run
   again. Otherwise the builds run on `release` first. Either way, it then publishes:
   - a GitHub Release tagged with the date (`2026-11-18`; a second one that day is
     `2026-11-18-2`), with all binaries and their `.manifest` files
   - the Homebrew cask in `punarinta/homebrew-msga`, rendered from `packaging/homebrew/msga.rb.in`
   - msga's own Flatpak repository, signed, at `https://msga.app/flatpak/` (job `flatpak-site`,
     a GitHub Pages site at `flatpak.msga.app` that nginx proxies). Users install with
     `flatpak install --user https://msga.app/flatpak/com.nisdos.msga.flatpakref`, then
     `flatpak update` follows the releases.
   - FlatPark (job `flatpark`, `.github/workflows/flatpark.yml`): the listing PR until it's merged,
     then a release notice each time. See below
   - the PEOS package's core: `prebuilt/` pushed to `peos-research/msga`'s `master` as
     `msga N.0.0 core (make-slack-great-again <sha>)` (job `peos-publish`)

**Without a pull request** (git access only): push a merge commit of `master` to `release`, the
release notes in its message after the title line. The builds and tests run there first, and it
publishes only when all of them pass.

Debug symbols (`.debug`, `.dSYM`) are kept as workflow artifacts named `symbols-<os>-<tag>`
(`symbols-macos-x86_64-<tag>` for the Intel Mac build; `symbols-<os>-multi-<tag>` for the
Multibackend builds) for 90 days. They're never release assets. Read the Linux and Windows ones
with `llvm-addr2line` (the commands are in the release scripts): binutils' `addr2line` finds the
functions but not the lines in these link-time optimised builds.

## msga.app downloads

`website/msga.app.conf` forwards `msga.app/download/*` to the newest release:
- binaries get a 302 redirect
- manifests are relayed, because the site's script needs a CORS header that GitHub doesn't send

So the URLs used by the site, the in-app updater and old installs never change, and a release
needs no site deploy. `website/deploy.sh` is only for changes to the site's own content.

## Secrets and variables

Set these in the mirror under Settings → Secrets and variables → Actions:

| Name | Kind | What | Without it |
|---|---|---|---|
| `HOMEBREW_TAP_TOKEN` | secret | fine-grained PAT: `punarinta/homebrew-msga` only, Contents read/write | cask not updated (warning) |
| `FLATPAK_SIGNING_KEY` | secret | the armored secret GPG key that signs the Flatpak repository | repository not published (warning) |
| `FLATPARK_TOKEN` | secret | classic PAT of `punarinta`, scope `public_repo`: forks `flatpark/flatpark`, opens the listing PR | checks run, no PR (warning); unused once listed |
| `PEOS_PACKAGE_DEPLOY_KEY` | secret | the private half of a deploy key of `peos-research/msga` with write access (that repository alone) | `prebuilt/` built and kept as an artifact, not pushed (warning) |

No app keys are involved. Builds carry no Slack or GIPHY credentials; users add their own.

## Trying it without publishing

Actions → Release → **Run workflow** on any branch:
- **build**: the PR checks only. Nothing is published.
- **draft**: also creates a **draft** release. Drafts are invisible to the public and have no tag
  until published, so `latest` and msga.app are untouched. The cask goes to the tap's `ci-test`
  branch, which `brew` never reads. The Flatpak repository isn't published. The PEOS core goes to
  `peos-research/msga`'s `ci-test` branch, which the OS never reads. Delete the draft and the
  `ci-test` branches afterwards.

## Adding the Intel Mac to a published release

**Run workflow**, mode **backfill**, builds the macOS x86_64 DMG from the latest release's tag, as
that release's version, on `macos-15-intel` with the full tests. It then adds the DMG and its
manifest to that release and renders the cask for both Macs. Nothing else in the release changes,
and an asset that's already there is never replaced: on a release that has the DMG, the run only
checks it and renders the cask again.
The tag predates the Intel entry in the updater's asset map, so `src/app/update/updater.cpp` and its
test come from the run's own commit; the job fails if they differ from the tag in more than
x86_64 lines. `tests/net/server.py` comes from there too (its test certificate, fixed for the Intel
image's OpenSSL 1.1.1); test files never ship. The mode exists for release 48, published before
the Intel build; every release since builds the Intel DMG itself.

## Cost

Standard GitHub-hosted runners are free for public repos, macOS included.

## The Flatpak repository

msga publishes its own Flatpak repository instead of going through Flathub, whose policy wants a
hand-written manifest and no AI-assisted packaging. `packaging/flatpak/publish-repo.sh` turns the
CI's Flatpak build into the site: the app on the `stable` branch, commits and summary signed with
`FLATPAK_SIGNING_KEY`, static deltas, `com.nisdos.msga.flatpakref` and `msga.flatpakrepo`. The
runtime comes from Flathub (`RuntimeRepo`).

**Run workflow**, mode **flatpak**, republishes it from the latest release tag without a new
release (e.g. after changing the key or the site).

The signing key never changes in normal use: users' remotes carry its public part, so a new key
means everyone re-adds the repository. Keep the backup of its secret part safe.

## FlatPark

[FlatPark](https://flatpark.org) is a community Flatpak remote. Unlike Flathub it accepts AI-assisted
apps and packaging. It doesn't build msga. Its package names the release's `msga-linux-x86_64` by URL,
sha256 and size, and Flatpak downloads that file from GitHub on the user's machine. The binary runs
unmodified. Inside any Flatpak it turns off its own updater and launcher entry and uses the app id
`com.nisdos.msga` (`identity::flatpak()`). It is the same id as our own repository, so both share
`~/.var/app/com.nisdos.msga`.

The package lives in `packaging/flatpark/`. `stage.sh [--pin <tag>] <dir>` lays it out as FlatPark's
`registry/com.nisdos.msga/`, with the desktop entry from `packaging/flatpak/` and the icon from
`gfx/`. It grants no host access by default, as FlatPark requires. Claude Code and the Chrome sign-in
are a `flatpak override` away, and the metainfo gives the command.

All of it runs in `.github/workflows/flatpark.yml`, after every published release (or **Run
workflow** on it, with a tag or the latest release):

- **Not listed yet:**
  1. Stage the package, pinned to the release.
  2. Check it with FlatPark's own scripts in its CI image (`ghcr.io/flatpark/ci:build`): descriptor
     audit, `build-app.sh`, `check-apply-extra.sh` against the real download.
  3. Install it and start msga in the sandbox on Xvfb (`smoke.sh`: window class `com.nisdos.msga`, no
     launcher written). The screenshot is in the `flatpark-submission` artifact.
  4. `submit.sh` opens the listing PR from `punarinta`'s fork, branch `add/com.nisdos.msga`, body
     `pr-body.md.in`. The PR is marked developer-approved, with its row in FlatPark's
     upstream-approvals table citing the PR itself. A later release re-pins the open PR.
- **Listed** (`registry/com.nisdos.msga` on FlatPark's main): FlatPark re-pins every release by
  itself. `flatpark/publish-action` tells it at once instead of at its next twice-daily check.

FlatPark's reviewers may comment on the PR. Answer there; any change to the package goes into
`packaging/flatpark/`, and the next run (or Run workflow) pushes it to the PR.

## Versions

Nobody types a version. Each run takes the last release's version (from its `.manifest`) and adds
one; every build writes that into `version.cmake` before compiling, the Flatpak's metainfo gets a
matching `<release>`, and once the release is out the publish job commits the number to `master`
(`version N`). `sync-to-public.sh` doesn't copy `version.cmake`, so the dev repo's value never
overwrites it; there it only names local builds. The **flatpak** mode rebuilds the last release
under its own version.

## The PEOS package

msga reaches PEOS (personal-os) as the package `peos-research/msga` (private), which the OS
installs and updates from git and builds itself. The OS compiles C only, so the package is two
halves, published apart (its `CONTRACT.md`):

- **The port** (`msga/`, `package`): the PEOS port's C, from the private repo, by hand at each
  release: `scripts/sync-to-peos-package.sh` (step 1 above).
- **The core** (`prebuilt/`): msga's C++ core, compiled outside the OS by the job `peos`:
  `scripts/make-peos-prebuilt.sh prebuilt` builds it with clang 21 for `x86_64-unknown-none-elf`
  (`src/plat/cmake/peos-core.cmake`, `MSGA_PORT_IMPL=none`, MinSizeRel) against the PEOS C
  library ABI snapshot (`src/plat/peos-c-abi`) and nothing else of the SDK; merges the
  executable's libraries into `libmsga-core.a` with `main.cpp`'s object beside it; adds libc++,
  libc++abi and compiler-rt's builtins built against the same snapshot
  (`scripts/build-peos-runtime.sh`, cached by the CI); writes `version`, `c-abi` and
  `BUILDINFO`; and runs the symbol audit (`scripts/port-symbol-audit.sh` against
  `scripts/port-allow-peos.txt`). The job `peos-publish` pushes it with `PEOS_PACKAGE_DEPLOY_KEY`.
  The same script runs locally (`build-peos-core/`, `build-peos-core-sysroot/`).

The OS checks that both halves are one version and that the core was compiled for its SDK's C
library ABI, and refuses the build otherwise (never a mixed one). A PEOS failure doesn't hold back
the release; the package then waits for a core.

**Rebuilding the core alone.** **Run workflow**, mode **peos**: the core again from the latest
release's tag, its version unchanged, with this commit's PEOS build files (the snapshot, the
allowlist, the scripts), pushed to the package's `master`. For a C ABI change in personal-os or a
fix of the job. Mode **peos-draft** does the same but pushes to the package's `ci-test` branch,
which the OS never reads: the safe test of the PEOS jobs.

**A new C library ABI** (personal-os raised `c-abi N` or changed a listed header):
`scripts/peos-c-abi.sh refresh <personal-os>/build/esp/sdk` copies the SDK's `lib/c-abi` and the
headers it lists into the snapshot and checks their sums (`scripts/peos-c-abi.sh check` checks
it alone). If the SDK exports changed too, `scripts/port-allow-peos.sh <sdk>` writes the allowlist
again. Sync, then run mode **peos**. The runtime's cache key has the `c-abi` line, so the runtime
is rebuilt.
