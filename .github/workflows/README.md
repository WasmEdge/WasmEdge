# CI Workflows

This document helps contributors understand the CI workflows.
For any pull request, it answers two questions:

- **Which checks will run on my change?** See
  [Which checks run for your change](#which-checks-run-for-your-change).
- **What do I do when a check fails?** See
  [Interpreting failures](#interpreting-failures).

> This page is derived from the workflow definitions under `.github/workflows/`.
> If you change a workflow's triggers or behavior, please update this page in the
> same pull request.

## Table of contents

- [How CI is triggered](#how-ci-is-triggered)
- [Which checks run for your change](#which-checks-run-for-your-change)
- [Workflow reference](#workflow-reference)
- [Interpreting failures](#interpreting-failures)
- [External checks](#external-checks)
- [Build and Release](#build-and-release)
- [Workflow for `build.yml`](#workflow-for-buildyml)
- [Calling Structure for Reusable Workflows](#calling-structure-for-reusable-workflows)

## How CI is triggered

Most workflows are **path-filtered**: they run only when a pull request changes
files matching their configured paths, and only against certain base branches
(commonly `master`, `proposal/**`, and release branches such as `1.2.x`). A few
checks have no path filter and therefore run on **every** pull request.

This has three practical consequences:

- **A check you do not see was not triggered.** If a workflow is absent from your
  PR's checks, your change did not match its path filter — there is nothing to fix.
- **When a check is triggered, it is expected to pass.** WasmEdge does not treat
  triggered checks as optional; see [Interpreting failures](#interpreting-failures)
  for the few documented exceptions.
- **Builds run behind a lint gate.** `Core`, `Extensions`, `CodeQL`, and the
  `riscv64`, `s390x`, and `OpenWrt` builds first run a shared clang-format check
  (`reusable-call-linter.yml`); their build and analysis jobs start only after it
  passes.

### Selecting builds within a run

On pull requests, [ci-builds.mjs](../scripts/ci-builds.mjs) checks the full
diff against the merge base. It narrows the following cases only. A mixed
change outside these lists, an unavailable diff, or a push keeps the usual
workflow filters. Release builds keep their full platform selection.

- **Core** runs the corresponding platforms when only
  `reusable-build-on-*.yml` files change. Each selected workflow keeps all
  its configurations. The source tarball job is skipped. Changes to this
  README or the independent `wasi-testsuite.yml` can accompany these edits.
- **Extensions** runs the affected OS matrices for edits confined to
  `reusable-build-extensions-on-linux.yml` and
  `reusable-build-extensions-on-macos.yml`. Editing
  `check_plugin_package.sh` selects all Stable Diffusion packages, including
  CUDA. These changes can be combined with each other and this README.
  The separate Windows and RPC jobs do not use these files.
- **Installers** runs only the Black check when the changes are confined
  to the Black requirements (`black.in` and `black.txt`).

Run `node --test .github/scripts/test_ci_builds.mjs` from the repository root
to check the selection rules. The Misc linters workflow runs them on every PR.
Changes to `ci-builds.mjs` itself trigger Core, Extensions and Installers.

The following filters also apply outside these cases.

- **`Extensions`** path-filters both its plugin builds and its WASI-NN jobs.
  The `filter` job uses `dorny/paths-filter` once and shares the matching
  filter names with `build_plugins`. The rules live in
  [`.github/extensions.paths-filter.yml`](../extensions.paths-filter.yml). For
  example, editing only `plugins/wasi_nn/**` builds the `wasi_nn` plugin but not
  `wasmedge_ffmpeg`.
  Per-backend WASI-NN files map to exact-name filters — e.g.
  `cmake/wasi_nn/ggml.cmake`, `plugins/wasi_nn/GGML/**`, and
  `test/plugins/wasi_nn/WasiNNGGMLTest.cpp` match only the `wasi_nn-ggml`
  filter, so a single-backend change rebuilds only that backend's matrix
  entries, while the shared WASI-NN files (`cmake/WASINNDeps.cmake`, the
  `wasinn*` sources that dispatch to every backend, and the shared test
  files) still rebuild every WASI-NN backend; `cmake/TensorflowDeps.cmake`
  maps to `wasi_nn-tensorflowlite`, `wasmedge_tensorflow`, and
  `wasmedge_tensorflowlite`.
  Outside the CI-only cases above, the `all` filter matches `.github/**`,
  the root `CMakeLists.txt`, `plugins/CMakeLists.txt` and
  `test/plugins/CMakeLists.txt`. It selects **all** plugins, as do releases. The
  `test_wasi_nn_ggml_rpc` and `build_windows_wasi_nn` jobs run only when the
  `all`, `wasi_nn`, `wasi_nn-ggml`, or `shared_cmake` (`cmake/Helper.cmake`)
  filters match;
  `test_wasi_nn_ggml_rpc` also runs when the `wasi_nn_rpc` filter matches —
  the RPC server sources and their CMake wiring, whose authoritative list is
  the `wasi_nn_rpc` entry in
  [`.github/extensions.paths-filter.yml`](../extensions.paths-filter.yml).
  Both RPC compilers build only `wasi_nn_rpcserver` and
  `wasmedgeWasiNNTests` and their dependencies, then run both RPC tests.
- **`docker`** builds only the image set affected by the change on pull requests,
  and all images on `push` or `schedule`. The manylinux plugins images build on
  the published base image unless the base image inputs or the workflow change.

### Time limits

Core and Extensions allow 60 minutes per build and 90 minutes on macOS.
Stable Diffusion has a 120-minute limit on both platforms. Each Homebrew
install step has a 60-minute limit. Installer tests have 30 minutes.
The shared clang-format check, Misc linters, Black, build preparation,
source archive, release creation and SBOM jobs have 10 minutes each.
These limits also apply to reusable jobs in releases.

### Extensions path-filter design

[`.github/extensions.paths-filter.yml`](../extensions.paths-filter.yml) scopes
the `Extensions` workflow to the plugins a change actually affects:

- Each plugin's filter key lists the paths that plugin consumes: its
  `plugins/<name>/**` and `test/plugins/<name>/**` trees, plus shared files it
  provably uses — `thirdparty/wasi_crypto/**` is in the `wasi_crypto` key
  because the plugin's sources include `thirdparty/wasi_crypto/api.hpp`, and
  `cmake/TensorflowDeps.cmake` is in the `wasi_nn-tensorflowlite`,
  `wasmedge_tensorflow`, and `wasmedge_tensorflowlite` keys because their
  CMake files include it. A path enters a key only when the plugin consumes
  it directly.
- WASI-NN is split by backend. The `wasi_nn` key holds the files every
  backend build consumes: `cmake/WASINNDeps.cmake`, the plugin's
  `CMakeLists.txt`, the `wasinn*` dispatch sources, the sources of backends
  without a matrix entry, `wasinn_tempfile.h` (the backend-agnostic
  `WasiNNTest.cpp` test uses `TempModelFile`), and the shared test files
  (`CMakeLists.txt`, `helper.*`, and `WasiNNTest.cpp`). Each exact-name `wasi_nn-<backend>` key holds that
  backend's `cmake/wasi_nn/<backend>.cmake` module, its
  `plugins/wasi_nn/wasinn_<backend>.*` sources (plus `GGML/**`, `MLX/**`,
  `bitnet.patch`, and the log headers they include), and its
  `test/plugins/wasi_nn/WasiNN<Backend>Test.cpp` test file, which the test
  CMake adds only when that backend is enabled. A new backend file must be
  added to its key, or no job builds it. `wasinnenv.h` includes every
  `wasinn_<backend>.h`, so each backend build also compiles the other
  backends' headers and `#else` stubs; a backend-only change compiles its
  own header on its own platforms only and leaves its stubs to the other
  backends' jobs.
- The `all` key holds the files that affect every plugin (`.github/**`, the
  root `CMakeLists.txt`, `plugins/CMakeLists.txt`,
  `test/plugins/CMakeLists.txt`); matching it builds all plugins.
- General-purpose paths — core `lib/`, `include/`, and the rest of `cmake/`,
  `thirdparty/`, and `tools/` — are deliberately not listed: they are covered
  by `Core` and the other core-engine workflows instead.
- The workflow's `on.paths` triggers match the filter entries, so a triggered
  run always selects at least one job.

## Which checks run for your change

Find the area you changed; the workflows listed there are the ones that run. Path
filters overlap, so one change can appear in more than one area — the
[Workflow reference](#workflow-reference) table is authoritative for exact triggers.

### Any change (runs on every pull request)

| Workflow | What it does | If it fails |
| -------- | ------------ | ----------- |
| **Commit Lint** (`commitlint.yml`) | Validates every commit message **and** the PR title against [Conventional Commits](https://www.conventionalcommits.org/en/v1.0.0/). | Reword the offending commits to a valid `<type>: <description>` and force-push; if the **PR title** is the problem, edit the title in the GitHub UI (no push needed). |
| **Misc linters** (`misc-linters.yml`) | Runs the build selection tests, `codespell` and `lineguard`. | Check the selection rules, spelling or line formatting reported by the failing step. |
| **Pull Request Labeler** (`labeler.yml`) | Auto-labels the PR based on the changed paths. | No action needed — this is automation. |
| **DCO** (external GitHub App) | Verifies every commit has a `Signed-off-by` line. | Sign off your commits with `git commit -s`, then force-push. |

### Core engine

Triggered by changes under `include/`, `lib/`, `tools/`, `test/` (but **not**
`test/plugins/`), `cmake/`, `thirdparty/`, or to `CMakeLists.txt`. Workflows in this
group watch slightly different subsets — for example, `IWYU checker` does not watch
`cmake/`, `CodeQL` matches C/C++ source globs rather than whole directories, and
`Nix` does not watch `test/` — so consult the
[Workflow reference](#workflow-reference) for each one's exact paths.

A few paths in this group also trigger **Extensions**: the root
`CMakeLists.txt`, `cmake/Helper.cmake`, `cmake/TensorflowDeps.cmake`,
`cmake/WASINNDeps.cmake`, `cmake/wasi_nn/`, `thirdparty/wasi_crypto/`, and
the WASI-NN RPC sources (the `wasi_nn_rpc` filter paths, including their
`tools/` CMake wiring) are in
`build-extensions.yml`'s path filter; see
[Extensions path-filter design](#extensions-path-filter-design).

| Workflow | What it does | If it fails |
| -------- | ------------ | ----------- |
| **Core** (`build.yml`) | The main build: clang-format gate, then build and unit tests across macOS, manylinux, Ubuntu (gcc/clang x Debug/Release), Windows (+MSVC), Android, Fedora, Debian, and Alpine (static). Its Ubuntu matrix also includes single-environment coverage and fuzzer-build checks; coverage uploads the **CodeCov** report. | Fix the build or unit-test failure on the reported platform. |
| **Extensions** (`build-extensions.yml`) | Also triggered by the shared paths above (root `CMakeLists.txt`, `cmake/Helper.cmake`, `cmake/TensorflowDeps.cmake`, `cmake/WASINNDeps.cmake`, `cmake/wasi_nn/`, `thirdparty/wasi_crypto/`, and the WASI-NN RPC sources); plugin matrix scope still follows the Extensions path filter. | Investigate like any triggered check; for failures clearly unrelated to your shared change, follow [Interpreting failures](#interpreting-failures). |
| **CodeQL** (`codeql-analysis.yml`) | Security analysis of C/C++ sources (excludes `docs/`, `.github/`, `utils/`); also runs weekly. | Address the flagged security finding. |
| **IWYU checker** (`IWYU_scan.yml`) | Include-what-you-use scan on Fedora and macOS; reports header suggestions as logs/artifacts. | Review the log and tidy includes where applicable. |
| **Static Code Analysis** (`static-code-analysis.yml`) | Meta **Infer** analysis; uploads a report artifact. | Review the report for genuine defects (e.g. null dereferences). |
| **riscv64** (`build_for_riscv.yml`) | Emulated build and test on riscv64. | Fix the architecture-specific failure. |
| **Nix** (`build_for_nix.yml`) | `nix build` and `nix flake check` (also triggered by `flake.nix` / `flake.lock`). | Fix the Nix build or flake check. |

The s390x (`build_for_s390x.yml`) and OpenWrt (`build_for_openwrt.yml`) workflows
are manual-only (`workflow_dispatch`) and do not run on pushes or pull requests.

### Plugins

Triggered by changes under `plugins/` or `test/plugins/`.

| Workflow | What it does | If it fails |
| -------- | ------------ | ----------- |
| **Extensions** (`build-extensions.yml`) | Runs a path-filtered plugin build matrix for changed plugins; the WASI-NN GGML RPC and Windows WASI-NN jobs run only when the `all`, `shared_cmake`, `wasi_nn`, `wasi_nn-ggml`, or (RPC job only) `wasi_nn_rpc` filters match. | Fix failures in changed plugin builds and in WASI-NN jobs when related to your change; for flaky or upstream failures, see [Interpreting failures](#interpreting-failures). |
| **IWYU checker**, **Static Code Analysis**, **CodeQL** | Also triggered by plugin sources (see the Core engine table above). | As above. |

Plugin-only changes do **not** trigger `Core`, `riscv64`, or `Nix`.
The macOS extension build installs `ffmpeg@7` only for the FFmpeg plugin, which
is built only on ARM. It installs `opencv@5` and unlinks Homebrew `fmt` only for
the OpenCVMini plugin. It does not explicitly install Rust.

### WASI host implementation

Triggered by changes under `lib/host/wasi/`, `include/host/wasi/`, or
`thirdparty/wasi/`.

| Workflow | What it does | If it fails |
| -------- | ------------ | ----------- |
| **Test Wasi Testsuite** (`wasi-testsuite.yml`) | Builds on Ubuntu, macOS, and Windows, then runs the official [WebAssembly wasi-testsuite](https://github.com/WebAssembly/wasi-testsuite) (assemblyscript / c / rust). | Fix the WASI host-function regression. |

These paths are part of the core engine, so the **Core engine** checks above run
as well.

### Installer scripts

Triggered by changes to `utils/install.sh`, `utils/install_v2.sh`,
`utils/install.py`, or `utils/uninstall.sh`.

| Workflow | What it does | If it fails |
| -------- | ------------ | ----------- |
| **Installers** (`test-installers.yml`) | Runs a `black` format check on `install.py`, plus functional tests of the install and uninstall scripts across several Linux distributions and operating systems. | Fix the script; run `black` on `utils/install.py`. |

### Docker assets

Triggered by changes under `utils/docker/`, `utils/ffmpeg/`,
`utils/wasi-crypto/`, or `utils/wasi-nn/`.

Changes to `utils/docker/*static*` also trigger **Core** because those static
image files are included in `build.yml`'s path filter.

| Workflow | What it does | If it fails |
| -------- | ------------ | ----------- |
| **docker** (`docker.yml`) | Builds the base / CI container images affected by the change (all images on `push` or `schedule`); the scheduled run fires on days 1, 8, 15, 22, and 29 of each month (roughly weekly). | Fix the Dockerfile or bake configuration. |
| **Core** (`build.yml`) | Also runs for `utils/docker/*static*` changes because those files affect static build images. | Fix any core build or test failure caused by the static image change. |

### Release automation

These are not triggered by normal pull requests.

| Workflow | Trigger | Purpose |
| -------- | ------- | ------- |
| **release** (`release.yml`) | Tag push `X.Y.Z*` or manual dispatch | Creates the GitHub release, source tarball, and release builds. |
| **Submit WasmEdge MSI package to the Windows Package Manager Community Repository** (`winget-submit.yml`) | A published release or manual dispatch | Submits the MSI to the Windows Package Manager. |

## Workflow reference

This table is the authoritative summary of each contributor-facing workflow. The
displayed name matches what appears in a PR's checks list. Internal `reusable-*.yml`
workflows are called by the entries below and are not listed here; see
[Calling Structure for Reusable Workflows](#calling-structure-for-reusable-workflows).

| Name | File | Triggers (events, branches, paths) | Notes |
| ---- | ---- | ---------------------------------- | ----- |
| Core | `build.yml` | `push` (`master`, `X.Y.x`), `pull_request` (`master`, `proposal/**`, `X.Y.x`); paths: core build workflows, `ci-builds.mjs`, `include/`, `lib/`, `test/` (not `test/plugins/`), `utils/docker/*static*`, `thirdparty/`, `tools/`, `cmake/`, `CMakeLists.txt` | clang-format gate, then cross-platform build/test; Ubuntu matrix includes coverage upload and fuzzer build |
| Extensions | `build-extensions.yml` | same events/branches as Core; paths: extension build workflows + config, `ci-builds.mjs`, the plug-in packaging check script `.github/scripts/check_plugin_package.sh`, WASI-NN RPC sources (the `wasi_nn_rpc` filter paths), `plugins/`, `test/plugins/`, `thirdparty/wasi_crypto/`, `cmake/Helper.cmake`, `cmake/TensorflowDeps.cmake`, `cmake/WASINNDeps.cmake`, `cmake/wasi_nn/`, `CMakeLists.txt` | clang-format gate; path-filters the plugin build matrix and the WASI-NN GGML RPC + Windows WASI-NN jobs |
| Commit Lint | `commitlint.yml` | `pull_request` (opened/synchronize/reopened/edited); no path filter | validates commit messages + PR title |
| Misc linters | `misc-linters.yml` | `push`, `pull_request`; no path filter | Build selection tests, codespell and lineguard |
| Requirements sync | `requirements-sync.yml` | `workflow_dispatch`, `pull_request`; paths: `.github/requirements/` | recompiles each `*.in` file with `uv pip compile` and fails when its `*.txt` file differs |
| CodeQL | `codeql-analysis.yml` | `push` (`master`), `pull_request` (`master`, `proposal/**`), weekly `schedule`; paths: C/C++ source globs, excluding `docs/`, `.github/`, `utils/` | clang-format gate, then CodeQL analysis |
| Scorecards supply-chain security | `scorecard.yml` | `push` (`master`), weekly `schedule`, `branch_protection_rule` | OpenSSF Scorecard analysis; uploads the SARIF to code scanning and publishes the score that the README badge shows |
| IWYU checker | `IWYU_scan.yml` | `push` (`master`), `pull_request` (`master`, `proposal/**`); paths: `include/`, `lib/`, `plugins/`, `test/`, `thirdparty/`, `tools/`, `CMakeLists.txt` | IWYU build scan on Fedora + macOS |
| Static Code Analysis | `static-code-analysis.yml` | `workflow_dispatch`, `push` (`master`), `pull_request` (`master`, `proposal/**`); paths: `include/`, `lib/`, `plugins/`, `test/`, `thirdparty/`, `tools/`, `cmake/`, `CMakeLists.txt` | Meta Infer; uploads report artifact |
| Test Wasi Testsuite | `wasi-testsuite.yml` | `push` (`master`), `pull_request` (`master`); paths: workflow, `.github/requirements/wasi-testsuite.txt`, `lib/host/wasi/`, `include/host/wasi/`, `thirdparty/wasi/` | runs the WebAssembly wasi-testsuite |
| Installers | `test-installers.yml` | `push` (`master`), `pull_request` (`master`); paths: workflow, `ci-builds.mjs`, `.github/requirements/black.txt`, `utils/install.sh`, `utils/install_v2.sh`, `utils/install.py`, `utils/uninstall.sh` | black check + installer/uninstaller tests |
| docker | `docker.yml` | `push` (`master`), `pull_request`, periodic `schedule` (days 1/8/15/22/29 of each month); paths: workflow, `utils/docker/`, `utils/ffmpeg/`, `utils/wasi-crypto/`, `utils/wasi-nn/` | builds the affected base/CI images |
| Docker pin check | `docker-pin-check.yml` | weekly `schedule`, `workflow_dispatch` | resolves every `@sha256` base-image pin in `utils/docker/` and `.devcontainer/`; fails on dead or unmapped pins and tracks moved or stale pins in one `docker-pin-check` issue |
| Build and Test WasmEdge on riscv64 arch | `build_for_riscv.yml` | `push` (`master`), `pull_request` (`master`, `proposal/**`); paths: core engine paths (not `test/plugins/`) | emulated build/test |
| Build and Test WasmEdge on s390x arch | `build_for_s390x.yml` | `workflow_dispatch` only | emulated build/test; run manually from the Actions tab |
| Test WasmEdge on OpenWrt | `build_for_openwrt.yml` | `workflow_dispatch` only | build/test on OpenWrt; run manually from the Actions tab |
| Build WasmEdge on Nix | `build_for_nix.yml` | `push` (`master`), `pull_request` (`master`, `proposal/**`); paths: workflow, `flake.nix`, `flake.lock`, `include/`, `lib/`, `thirdparty/`, `tools/`, `cmake/`, `CMakeLists.txt` | `nix build` + `nix flake check` |
| Pull Request Labeler | `labeler.yml` | `pull_request_target` (opened/synchronize/reopened/closed); no path filter | auto-labels by path; runs in base-repo context |
| Cleanup PR caches | `cleanup-pr-caches.yml` | `pull_request_target` (closed); no path filter | deletes the closed PR's Actions caches to free the repository cache quota; runs in base-repo context |
| Assign issue contributors | `assign-issue.yml` | `issue_comment` (created comments starting with `/assign` on issues) | lets maintainers, committers, and reviewers listed in `docs/OWNER.md` use `/assign @username`; allows one assignee per issue and one assigned open issue per contributor, except that the users listed in `docs/OWNER.md` may hold several open issues; comments from users outside the allowlist are ignored without a reply |
| Flag unlabeled issues | `flag-unlabeled-issues.yml` | `issues` (opened) | comments with the issue template requirements and closes new issues that have no label, regardless of the author |
| Issue workflow checks | `issue-workflow-checks.yml` | `push` (`master`), `pull_request` (both with paths: the `assign-issue.yml` and `flag-unlabeled-issues.yml` workflows, their scripts and tests, and this workflow), `workflow_dispatch` | runs the issue automation tests with `node --test` and lints those workflows with `actionlint` |
| release | `release.yml` | `workflow_dispatch`, `push` tags `X.Y.Z*` | creates release, tarball, release builds |
| Submit WasmEdge MSI package to the Windows Package Manager Community Repository | `winget-submit.yml` | `workflow_dispatch`, `release` (released) | submits the MSI to the Windows Package Manager |

## Interpreting failures

1. **Find the failing check** in the PR's checks section and open its logs via
   "Details". Expand the failing step to see the compiler error or test failure.
2. **Reproduce locally** where possible:
   - Build / test failures: build WasmEdge locally, ideally with the same compiler.
   - Formatting: run the clang-format script or `lineguard`; run `black` for
     `utils/install.py`.
   - Commit Lint: use `git commit --amend` or an interactive rebase to fix messages,
     then `git push --force`.
3. **Recognize failures that are not caused by your change:**
   - **Unrelated plugin matrix entries.** When your change is confined to one
     plugin's own files, `Extensions`'s plugin build matrix includes only that
     plugin. [Changes to build workflows](#selecting-builds-within-a-run)
     can select every plugin for one OS. Shared files such as
     `plugins/CMakeLists.txt` and release builds select every plugin.
     WASI-NN GGML RPC and Windows WASI-NN run when the `all`, `shared_cmake`,
     `wasi_nn` or `wasi_nn-ggml` filters match your change. The `wasi_nn_rpc`
     filter also selects the RPC job.
   - **Upstream breakage.** A job already failing on `master` because of an upstream
     issue (for example, a broken Fedora Rawhide package) cannot be fixed from a
     contributor PR until upstream is fixed.
   - **Flaky or infrastructure failures.** If a failure looks unrelated to your
     diff, re-run the job or ask a maintainer rather than force-pushing noise.
4. **Ask for help.** If you cannot determine the cause, comment on your PR and a
   maintainer will help.

## External checks

Some required checks are not `.yml` workflows in this directory:

| Check | Where it comes from | Contributor expectation |
| ----- | ------------------- | ----------------------- |
| **DCO** | The DCO GitHub App | Every commit must carry a valid `Signed-off-by` line (`git commit -s`). |
| **CodeCov** | The Ubuntu coverage job in `Core` uploads only `build/codecov.xml`, with automatic report discovery disabled (`reusable-build-on-ubuntu.yml`); the Codecov GitHub App reports the result. Dependabot runs skip the upload because they cannot read `CODECOV_TOKEN` and Codecov rejects tokenless uploads from branches in this repository | Maintain or improve coverage; large unexplained drops may be flagged. |

## Build and Release

Linux jobs run in images from GHCR, published by
[WasmEdge/devcontainer](https://github.com/WasmEdge/devcontainer). The workflows pin each image by
digest: the matrix `docker_tag` holds `<image>:<tag>@sha256:<digest>`, prefixed with
`ghcr.io/wasmedge/devcontainer/`. The images below omit the digest. Ubuntu images default to Clang,
so GCC jobs set `CC=gcc` and `CXX=g++`.

### WasmEdge (core)

| OS | Arch | toolchain | image | test | release |
| -- | ---- | --------- | ----- | ---- | ------- |
| MacOS 15 (darwin 24) | x86_64 | clang || o | o |
| MacOS 15 (darwin 24) | arm64 | clang || o | o |
| manylinux_2_28 | x86_64 | gcc | `ghcr.io/wasmedge/devcontainer/manylinux_2_28:latest` | o | o |
| manylinux_2_28 | aarch64 | gcc | `ghcr.io/wasmedge/devcontainer/manylinux_2_28:latest-arm` | o | o |
| Ubuntu 24.04 | x86_64 | clang | `ghcr.io/wasmedge/devcontainer/ubuntu-24.04:latest` | o ||
| Ubuntu 24.04 | x86_64 | gcc | `ghcr.io/wasmedge/devcontainer/ubuntu-24.04:latest` | o ||
| Ubuntu 24.04 | x86_64 | clang | `ghcr.io/wasmedge/devcontainer/ubuntu-24.04:latest` | fuzzer build ||
| Ubuntu 24.04 | x86_64 | gcc | `ghcr.io/wasmedge/devcontainer/ubuntu-24.04:latest` | coverage ||
| Ubuntu 20.04 | x86_64 | clang | `ghcr.io/wasmedge/devcontainer/ubuntu-20.04:latest` | o | o |
| Ubuntu 20.04 | aarch64 | clang | `ghcr.io/wasmedge/devcontainer/ubuntu-20.04:latest-arm` | o | o |

### WasmEdge plugins

| OS | Arch | toolchain | image | test | release |
| -- | ---- | --------- | ----- | ---- | ------- |
| MacOS 15 (darwin 24) | x86_64 | clang || o | o |
| MacOS 15 (darwin 24) | arm64 | clang || o | o |
| manylinux_2_28 | x86_64 | gcc | `ghcr.io/wasmedge/devcontainer/manylinux_2_28:latest-plugins` | o | o |
| manylinux_2_28 | aarch64 | gcc | `ghcr.io/wasmedge/devcontainer/manylinux_2_28:latest-plugins-arm` | o | o |
| Ubuntu 24.04 | x86_64 | clang | `ghcr.io/wasmedge/devcontainer/ubuntu-24.04:latest-plugins` | o ||
| Ubuntu 24.04 | x86_64 | gcc | `ghcr.io/wasmedge/devcontainer/ubuntu-24.04:latest-plugins` | o ||
| Ubuntu 20.04 | x86_64 | clang | `ghcr.io/wasmedge/devcontainer/ubuntu-20.04:latest-plugins` | o | o |
| Ubuntu 20.04 | x86_64 | gcc | `ghcr.io/wasmedge/devcontainer/ubuntu-20.04:latest-cuda11` | - | - |
| Ubuntu 20.04 | x86_64 | gcc | `ghcr.io/wasmedge/devcontainer/ubuntu-20.04:latest-cuda12` | - | - |

Linux plugin builds enable tests and model caching only when the matrix
entry specifies a `testBin` and the run is a non-release build.
Stable Diffusion CUDA 11 and 12 build and package the plugin with
`WASMEDGE_BUILD_TESTS=OFF`. They skip model downloads and use
`check_plugin_package.sh --no-load` to inspect the package. CPU and macOS
Stable Diffusion builds keep their tests.

## Workflow for `build.yml`

```mermaid
flowchart LR
    %% _ is the starting point of everything
    _(( ))-->lint(lint)
    lint-->|pass|build(build)
    lint-->|fail|reject(unable to merge)
    build-.->source(create source tarball)
    build-.->oss("build on selected platforms")
```

## Calling Structure for Reusable Workflows

```mermaid
flowchart LR
    subgraph "build-extensions.yml"
        b_("build-extensions.yml")-->|reusable-call-linter.yml|l0(("lint pass"))
        l0-->b_ext("reusable-build-extensions.yml")
        b_ext-->b_ext_m("reusable-build-extensions-on-macos.yml")
        b_ext-->b_ext_l("reusable-build-extensions-on-linux.yml")
    end
    b("build.yml")-->|reusable-call-linter.yml|l1(("lint pass"))
    l1-->oss("<ul>
      <li>reusable-build-on-alpine-static.yml</li>
      <li>reusable-build-on-android.yml</li>
      <li>reusable-build-on-debian-static.yml</li>
      <li>reusable-build-on-macos.yml</li>
      <li>reusable-build-on-manylinux.yml</li>
      <li>reusable-build-on-ubuntu.yml</li>
      <li>reusable-build-on-windows.yml</li>
      <li>reusable-build-on-windows-msvc.yml</li>
    </ul>")
    subgraph "release.yml"
        rel("release.yml")-->|reusable-call-linter.yml|l2(("lint pass"))
        l2-->oss
        l2-->b_ext
        l2-->src
    end
    l1-->oss_extra("<ul>
      <li>reusable-build-on-debian.yml</li>
      <li>reusable-build-on-fedora.yml</li>
    </ul>")
    l1-->src("reusable-create-source-tarball.yml")
    subgraph "Lint-gated inline builds"
        cq("codeql-analysis.yml")-->|reusable-call-linter.yml|l3(("lint pass"))
        ri("build_for_riscv.yml")-->|reusable-call-linter.yml|l3
        sx("build_for_s390x.yml")-->|reusable-call-linter.yml|l3
        ow("build_for_openwrt.yml")-->|reusable-call-linter.yml|l3
        l3-->inline("in-workflow build and analysis")
    end
    classDef nostroke stroke:none;
    class l0,l1,l2,l3 nostroke
    classDef relcls stroke:olive;
    class rel,oss,src,b_ext relcls
    classDef bcls stroke:orange;
    class b,oss_extra bcls
```
