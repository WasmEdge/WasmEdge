## Project Overview

WasmEdge is a C++17 WebAssembly runtime. It loads, validates, and executes
core `.wasm` modules, with experimental Component Model support wired through
the loader, validator, executor, component VM, and `--enable-component`, and
an experimental WAT text format loader behind `--enable-wat`.

Key directories:

| Path | Purpose |
|------|---------|
| `include/` | Public headers, mostly mirroring `lib/` plus header-only runtime/AST APIs |
| `lib/` | Core runtime implementations: loader, validator, executor, VM, C API, plugins |
| `plugins/` | Optional external host-function and component plugins |
| `test/` | Google Test suites, spec tests, component tests, and plugin tests |
| `tools/` | CLI binaries (`wasmedge`, `wasmedgec`) and fuzz/RPC tools |
| `examples/` | Sample C API, C++ embedding, plugin, JS, Wasm, and Android usage |

Entry points: `include/vm/vm.h` (runtime), `include/vm/component_vm.h` (component runtime), `include/plugin/plugin.h` (plugin API).

### Core Runtime (`include/` + `lib/`)

The `include/` and `lib/` directories mostly mirror each other, but
`include/` also carries public AST/runtime/component headers and `lib/` has
implementation-only areas such as `lib/wasi_nn_rpc/`.

| Module | Purpose |
|--------|---------|
| `loader/` | Parses core modules and components into ASTs, and serializes or prints a module AST |
| `wat/` | Experimental WAT text format parser (`.wat` text into a module AST) |
| `wast/` | WAST script parser and JSON writer (`.wast` scripts into their commands or the JSON form; built with the WAT parser) and script runner |
| `validator/` | Validates core modules and in-progress Component Model support |
| `executor/` | Interprets instructions and handles instantiation/invocation paths for core modules and components |
| `vm/` | Orchestrates the full pipeline (load → validate → instantiate → execute): `VM` for core modules, `ComponentVM` for components |
| `aot/` + `llvm/` | AOT/JIT compilation via LLVM |
| `ast/` | AST node definitions for Wasm modules and components |
| `common/` | Shared types: `ErrCode`, `Expected<T>`, `Span`, configuration enums |
| `host/` | WASI host function implementations |
| `api/` | C API surface (`include/api/wasmedge/wasmedge.h`) and the WebAssembly C API (`thirdparty/wasm/wasm.h`) |
| `runtime/` | Runtime instances (module, component, function, memory, table, global) |
| `plugin/` | Plugin loading infrastructure and built-in `wasi_logging` plugin |
| `system/` | OS abstraction (mmap, signals) |
| `driver/` | CLI drivers for `wasmedge`, `wasmedgec`, fuzz tools, and WASI-NN RPC server |
| `po/` | Program options parsing |
| `experimental/` | Backports of newer C++ standard library facilities (`expected`, `span`, `bit`, `scope`, `simd`) |
| `wasi_nn_rpc/` | WASI-NN RPC support implementation |

## Prerequisites

- CMake 3.18+
- C++17 compiler (GCC 11+, Clang 13+, or MSVC 19.29+)
- Optional: LLVM development packages for AOT/JIT when
  `WASMEDGE_USE_LLVM=ON`, plus LLD development packages when
  `WASMEDGE_USE_LLD=ON`; use the version configured by the relevant CI or
  Docker image for the target platform.

## Code Style

- C++17 standard
- Follow LLVM coding style (enforced via `.clang-format` and `.clang-tidy`)
- 2-space indentation, no tabs; UTF-8 encoding; LF line endings
- CamelCase for classes, functions, variables, and parameters
- All files must end with a newline and have no trailing whitespace; run `lineguard` to check
- Do not add inline comments explaining the change; the commit message serves that purpose
- Use the `sv` suffix for string literals in spdlog calls (e.g., `spdlog::info("message"sv)`);
  the codebase applies it consistently, and a missing suffix is treated as a bug to fix

### Header File Format

```cpp
#pragma once

// ... includes ...

namespace WasmEdge {
namespace SubModule {
// ...
} // namespace SubModule
} // namespace WasmEdge
```

### Error Handling

- Use `Expect<T>` (alias for `Expected<T, ErrCode>`) for fallible return types
- Return errors with `Unexpect(ErrCode)` or `Unexpect(ErrCode::Value::...)`
- Propagate errors with the `EXPECTED_TRY(expr)` macro (returns early on failure)

## Building

```bash
cmake -S . -B build -DWASMEDGE_BUILD_TESTS=ON
cmake --build build -j$(nproc)
```

On macOS, replace `$(nproc)` with `$(sysctl -n hw.logicalcpu)`.

Configuring with `WASMEDGE_BUILD_TESTS=ON` clones the spec test suite and
copies it under `test/spec/testSuites` in the build tree, plus GoogleTest and
simdjson when no system copy is found; the WASI-NN, Stable Diffusion,
wasm-bpf, and FFmpeg plugin tests download their fixtures too. Set
`FETCHCONTENT_SOURCE_DIR_WASMEDGE_UNIT_TEST` to an existing
`build/_deps/wasmedge_unit_test-src` to skip the clone across build trees;
each tree still keeps its own copy.

### Core CMake Options

| Option | Default | Purpose |
|--------|---------|---------|
| `WASMEDGE_BUILD_TESTS` | OFF | Enable unit tests |
| `WASMEDGE_BUILD_COVERAGE` | OFF | Generate coverage report; requires tests |
| `WASMEDGE_BUILD_TOOLS` | ON | Build CLI tools |
| `WASMEDGE_BUILD_FUZZING` | OFF | Build fuzz tools; mutually exclusive with tests and normal tools |
| `WASMEDGE_BUILD_PLUGINS` | ON | Build enabled plugins |
| `WASMEDGE_BUILD_EXAMPLE` | OFF | Build `examples/plugin/get-string` |
| `WASMEDGE_BUILD_WASI_NN_RPC` | OFF | Build WASI-NN RPC support/server; requires shared library |
| `WASMEDGE_USE_LLVM` | ON | LLVM-based AOT/JIT compilation |
| `WASMEDGE_BUILD_WAT` | ON | Build the experimental WAT text format loader and the WAST script parser; they use or fetch the tree-sitter runtime |
| `WASMEDGE_BUILD_SHARED_LIB` | ON | Build shared library |
| `WASMEDGE_BUILD_STATIC_LIB` | OFF | Build static library |
| `WASMEDGE_USE_CXX11_ABI` | — | Deprecated; warns and has no effect (the cxx11 ABI is always used) |
| `WASMEDGE_FORCE_DISABLE_LTO` | OFF | Disable link-time optimization in release-style builds |
| `WASMEDGE_USE_LLD` | ON | Link AOT output with lld by default; `--enable-native-linker` selects the native linker; OFF always uses the native linker |
| `WASMEDGE_LINK_LLVM_STATIC` | OFF | Link LLVM statically |
| `WASMEDGE_LINK_TOOLS_STATIC` | OFF | Link tools statically; forces static library and static LLVM |
| `WASMEDGE_ENABLE_UB_SANITIZER` | OFF | Enable undefined behavior sanitizer |
| `WASMEDGE_DISABLE_LIBTINFO` | OFF | Disable linking against `libtinfo` when linking LLVM |

### Plugin CMake Flags

External plugin switches live in the root `CMakeLists.txt`. Most are boolean
`WASMEDGE_PLUGIN_<NAME>` options and default to OFF:

`WASI_CRYPTO`, `WASM_BPF`, `FFMPEG`, `IMAGE`, `OCR`, `STABLEDIFFUSION`,
`TENSORFLOW`, `TENSORFLOWLITE`, `ZLIB`

Current special cases:

- `WASMEDGE_PLUGIN_WASI_LOGGING` defaults to ON, but the external plugin option
  is currently a placeholder; `wasi_logging` is registered as a built-in plugin
  from `lib/plugin/wasi_logging/`.
- `WASMEDGE_PLUGIN_WASI_NN_BACKEND` is a string/list cache variable, not a
  boolean option. Current backend values used by CI include `GGML`, `OpenVINO`,
  `OpenVINOGenAI`, `Piper`, `PyTorch`, `TensorFlowLite`, `Whisper`, `MLX`,
  `ChatTTS`, and `BitNet`.
- WASI-NN has backend tuning options such as
  `WASMEDGE_PLUGIN_WASI_NN_GGML_LLAMA_NATIVE`,
  `WASMEDGE_PLUGIN_WASI_NN_GGML_LLAMA_BLAS`,
  `WASMEDGE_PLUGIN_WASI_NN_GGML_LLAMA_CUBLAS`,
  `WASMEDGE_PLUGIN_WASI_NN_GGML_LLAMA_METAL`,
  `WASMEDGE_PLUGIN_WASI_NN_GGML_LLAMA_HIP`,
  `WASMEDGE_PLUGIN_WASI_NN_WHISPER_METAL`,
  `WASMEDGE_PLUGIN_WASI_NN_WHISPER_CUDA`,
  `WASMEDGE_PLUGIN_WASI_NN_BITNET_ARM_TL1`, and
  `WASMEDGE_PLUGIN_WASI_NN_BITNET_X86_TL2`.
- Stable Diffusion has `WASMEDGE_PLUGIN_STABLEDIFFUSION_CUDA`,
  `WASMEDGE_PLUGIN_STABLEDIFFUSION_METAL`, and
  `WASMEDGE_PLUGIN_STABLEDIFFUSION_OPENMP`.
- `wasm_bpf` also has
  `WASMEDGE_PLUGIN_WASM_BPF_BUILD_LIBBPF_WITH_PKG_CONF`.
- `WASMEDGE_FORCE_DOWNLOAD_SIMDJSON` controls the simdjson dependency for
  WASI-NN.
- `WASMEDGE_PLUGIN_LLMC`, `WASMEDGE_PLUGIN_OPENCVMINI`,
  `WASMEDGE_PLUGIN_PROCESS`, `WASMEDGE_PLUGIN_WASI_HTTP`, and
  `WASMEDGE_PLUGIN_WASI_POLL` are kept as deprecated compatibility options and
  are described as removed in the root `CMakeLists.txt`.

Build with a specific plugin enabled:

```bash
cmake -S . -B build -DWASMEDGE_PLUGIN_IMAGE=ON -DWASMEDGE_BUILD_TESTS=ON
cmake --build build -j$(nproc)
```

Build WASI-NN with a backend:

```bash
cmake -S . -B build -DWASMEDGE_PLUGIN_WASI_NN_BACKEND=GGML -DWASMEDGE_BUILD_TESTS=ON
cmake --build build -j$(nproc)
```

## Build Artifacts

After building, key paths are:

- Binary: `build/tools/wasmedge/wasmedge`
- AOT compiler: `build/tools/wasmedge/wasmedgec` when `WASMEDGE_USE_LLVM=ON`
- WASI-NN RPC server: `build/tools/wasmedge/wasi_nn_rpcserver` when
  `WASMEDGE_BUILD_WASI_NN_RPC=ON`
- Fuzz tools: `build/tools/fuzz/wasmedge-fuzztool`, `wasmedge-fuzzpo`, and
  `wasmedge-fuzzcomponent` when `WASMEDGE_BUILD_FUZZING=ON`, plus
  `wasmedge-fuzzwat` when `WASMEDGE_BUILD_WAT=ON` as well
- Libraries: `build/lib/api/`
- External plugins: `build/plugins/<plugin-dir>/`
- Built-in `wasi_logging`: `build/lib/plugin/wasi_logging/`

To run with plugins:

```bash
WASMEDGE_PLUGIN_PATH=build/plugins ./build/tools/wasmedge/wasmedge <wasm-file>
```

`WASMEDGE_PLUGIN_PATH` can point at `build/plugins` or a plugin-specific
subdirectory; the loader recursively scans plugin directories.

## Testing

Tests use the Google Test framework. Build one test target by the name it is
registered with in the `test/` CMake files:

```bash
cmake --build build --target wasmedgeLoaderTests
```

Run tests by the name registered with `add_test`, with the freshly built
library first on the loader path, as CI does (`LD_LIBRARY_PATH` on Linux,
`DYLD_LIBRARY_PATH` on macOS):

```bash
export LD_LIBRARY_PATH=$(pwd)/build/lib/api:$LD_LIBRARY_PATH
(cd build && ctest --no-tests=error -R '^wasmedgeLoaderTests$')
```

Without `--no-tests=error`, `ctest` exits 0 when a pattern matches no test;
without the export, an installed libwasmedge earlier on the loader path
shadows the one just built.

Test files are located in `test/`, with a structure mirroring `lib/`:

| Directory | Target | Covers |
|-----------|--------|--------|
| `common/` | `wasmedgeCommonTests` | Shared types and utilities |
| `loader/` | `wasmedgeLoaderTests` | Binary loader and serializer, one source per AST section, and the text printer |
| `validator/` | `wasmedgeValidatorTests` | Validator regression tests |
| `executor/` | `wasmedgeExecutorTests` | Executor regression tests, interruption, coredump |
| `runtime/` | `wasmedgeRuntimeTests` | Runtime instances |
| `vm/` | `wasmedgeVMTests` | VM workflow and threads |
| `component/` | `wasmedgeComponentTests` | Component loader, validator, canonical ABI, and host functions |
| `wat/` | `wasmedgeWatTests` | WAT loader; needs `WASMEDGE_BUILD_WAT` |
| `llvm/` | `wasmedgeLLVMTests`, `wasmedgeAOTTests` | AOT/JIT regression tests and the AOT cache; needs `WASMEDGE_USE_LLVM` |
| `api/` | `wasmedgeAPITests`, `wasmedgeAPIWasmCTests`, `wasmedgeAPIAOTTests` | C API and WebAssembly C API; needs `WASMEDGE_BUILD_SHARED_LIB` |
| `driver/` | `wasmedgeDriverTests` | CLI drivers; needs `WASMEDGE_BUILD_SHARED_LIB` |
| `host/wasi/` | `wasmedgeHostWasiTests` | WASI host functions |
| `po/` | `wasmedgePOTests` | Program options parsing |
| `spec/` | `wasmedgeSpec<Mode>Tests` | Spec test runners, one target per execution mode |
| `plugins/<plugin>/` | `wasmedge<Plugin>Tests` | Plugin tests; `plugins/unittest/` covers the plugin API |

### Test Case Guidelines

- **Avoid adding new test targets**: Do not casually register a new test executable (`wasmedge_add_executable` + `add_test`) for new cases. Prefer adding `TEST(...)` cases to an existing test target whose scope matches (e.g. add loader/serializer cases to `test/loader`), so the suite stays consolidated and CI does not gain extra binaries to build and run.
- Only create a new test target when the work introduces a genuinely new component or test category with no suitable existing home; when you do, justify it and register it in the directory's `CMakeLists.txt` following the surrounding pattern.
- **Naming**: test files are `<Topic>Test.cpp` with one suite per file named after the file (`TEST(ExpressionTest, LoadExpression)` in `ExpressionTest.cpp`). Test names are PascalCase without underscores and under 40 characters: the function, section, or construct under test, or a subject and its behavior without articles (`DoubleRemoveIsRejected`).
- **Wasm binaries**: declare the byte array as a `std::array` inside the test that uses it (at file scope only when several tests share it), with the module text as a `//` comment right above it and the bytes as one plain list, as in `test/validator/ValidatorRegressionTest.cpp`.
- **Grouping**: put the cases of one function, section, or construct in one `TEST()` named after it. Start the test with a `// Test <subject>.` comment and a numbered list of the cases, as the loader tests do, and start each case with a one-line comment, in a block of its own when it declares variables. In the regression tests, the tests of the module parts come first, in module order, then one test per instruction category.
- **Comments**: apart from the module text and the numbered list of cases at the top of a test, keep each comment to one or two lines.

## Plugin System

Plugins add host functions that Wasm modules or components can call. See
`plugins/wasmedge_image/` for a simple external module plugin example, and
`lib/plugin/wasi_logging/` for the current built-in plugin.

### File Structure

A typical module-based plugin uses prefixed files like `image_base.h`, or plain
names like `base.h` in smaller plugins:

- `*_base.h` / `base.h` — CRTP host function base class
- `*_env.h` / `env.h` and `*_env.cpp` / `env.cpp` — environment state + plugin descriptor
- `*_func.h` / `func.h` and `*_func.cpp` / `func.cpp` — host function implementations
- `*_module.h` / `module.h` and `*_module.cpp` / `module.cpp` — module or component instance that registers host functions
- `CMakeLists.txt` — build configuration

### Key Patterns

- **CRTP host function base**: Each plugin defines a `Func<T>` class inheriting `Runtime::HostFunction<T>` that holds a reference to the plugin's environment. See `plugins/wasmedge_image/image_base.h`.
- **Plugin descriptor**: A `PluginDescriptor` struct in `env.cpp` declares the plugin name, version, and module factory. The plugin must call `EXPORT_GET_DESCRIPTOR(Descriptor)`. See `plugins/wasmedge_image/image_env.cpp`.
- **Module registration**: The module constructor calls `addHostFunc(...)` for each exported function. See `plugins/wasmedge_image/image_module.cpp`.

### Component-Based Plugins

A plugin can use the Component Model API instead:

- Base class: `Runtime::Component::HostFunction<T>` (instead of `Runtime::HostFunction<T>`)
- Module: `Runtime::Instance::ComponentInstance` (instead of `ModuleInstance`)
- Descriptor uses `ComponentCount` / `ComponentDescriptions` (instead of `ModuleCount` / `ModuleDescriptions`)

No in-tree plugin uses it now. See `test/component/ComponentHostFunctionTest.cpp`
for the host functions, and the `PluginComponentLifetime` test in
`test/component/ComponentRegressionTest.cpp` for the descriptor.

### Plugin CMake Pattern

```cmake
wasmedge_add_library(wasmedgePluginMyPlugin SHARED
  env.cpp func.cpp module.cpp
)
target_compile_options(wasmedgePluginMyPlugin PUBLIC -DWASMEDGE_PLUGIN)
target_include_directories(wasmedgePluginMyPlugin
  PUBLIC
  $<TARGET_PROPERTY:wasmedgePlugin,INCLUDE_DIRECTORIES>
  ${CMAKE_CURRENT_SOURCE_DIR}
)

if(WASMEDGE_LINK_PLUGINS_STATIC)
  target_link_libraries(wasmedgePluginMyPlugin PRIVATE wasmedgeCAPI)
else()
  target_link_libraries(wasmedgePluginMyPlugin PRIVATE wasmedge_shared)
endif()
```

## Adding New Files

- Source files: Add them to the appropriate `CMakeLists.txt` in the directory
- Test files: Add them to `test/` with the corresponding CMake registration
- Header files: Place them in `include/` with the matching namespace structure
- New external plugins require an option in the root `CMakeLists.txt` and a
  conditional entry in `plugins/CMakeLists.txt`
- Built-in plugins under `lib/plugin/` also need `lib/plugin/CMakeLists.txt`
  updates

After adding files, verify the build works.

## Git Commits

Use the Conventional Commits format with DCO sign-off:

```text
<type>: <description>

Signed-off-by: Your Name <email@example.com>
```

Types: `feat`, `fix`, `docs`, `style`, `refactor`, `perf`, `test`, `chore`, `ci`

Rules:

- Header: 100 characters maximum
- Each logical change gets its own commit
- Sign-off required: `git commit -s`
- Use `commitlint` for validation

### Commit Authorship

- Do not modify the git user configuration; preserve the original author
- Do not add the AI agent itself as a `Co-Authored-By:` trailer (human
  co-author trailers stay)

## Issues

- Follow an issue template in `.github/ISSUE_TEMPLATE/`: fill in its fields
  and set its `labels`. An issue without a label violates this rule
- Use the API or `gh issue create` only if the authenticated account has push
  access to this repository, and follow the template fields and labels.
  GitHub silently drops API labels for accounts without push access.
  Without push access, do not create the issue; give the user the drafted
  content and
  `https://github.com/WasmEdge/WasmEdge/issues/new/choose` instead
- Issue forms include `s-triage`. When a new issue has no label,
  `flag-unlabeled-issues.yml` comments with the issue template requirements
  and closes it, regardless of the author

## CI Checks

The following checks run on relevant pushes and pull requests; several workflows
have path filters:

| Check | Workflow | Purpose |
|-------|----------|---------|
| commitlint | `commitlint.yml` | Validates PR commit messages and PR title |
| clang-format | `reusable-call-linter.yml` | Enforces C++ code style when invoked by other workflows |
| lineguard | `misc-linters.yml` | Trailing whitespace, final newline |
| codespell | `misc-linters.yml` | Catches common typos |
| CodeQL | `codeql-analysis.yml` | Security analysis |
| IWYU | `IWYU_scan.yml` | Include-what-you-use |
| Infer | `static-code-analysis.yml` | Static code analysis |
| Symbol exposure | `reusable-build-on-*.yml` | `check_symbols.sh` compares the exported C API symbols with `whitelist.symbols` |

Build workflows: `build.yml` (Core), `build-extensions.yml` (Extensions), plus
targeted platform, installer, release, Docker, and WASI testsuite workflows.

## Definition of Done

Run these from the repository root before handing a change off; they need no
approval:

- `cmake --build build` (incremental; CI builds everything before testing),
  then the affected tests as described under Testing, with
  `--no-tests=error` so a pattern that matches no test fails instead of
  passing silently
- `bash .github/scripts/clang-format.sh "$(which clang-format)"` (the script
  needs a path, not a command name) with the version pinned in
  `reusable-call-linter.yml` (currently 22, available via
  `pip install 'clang-format==22.*'`); diagnostics in files you did not touch
  mean a version mismatch, not something to reformat
- `git ls-files --cached --others --exclude-standard | lineguard --config .lineguardrc --stdin`,
  which also covers new files not yet added while skipping the ignored
  `build/` (`-r .` scans it and fails once the tree is configured)
- The codespell command below, which mirrors `misc-linters.yml` and skips
  `thirdparty/`, `package-lock.json` and the changelog thank-you lists on
  purpose; use the version pinned in `.github/requirements/codespell.txt`
  (currently 2.4.3), since older releases lack `--ignore-multiline-regex`
  and the `2>/dev/null` hides that error
- `npx commitlint --from <base> --to HEAD --verbose` with the packages
  `commitlint.yml` installs, where `<base>` is the fetched PR target such as
  `origin/master` or `origin/0.18.x`; CI lints only the PR commits, and a
  stale local `master` or another target branch adds unrelated commits to
  the range. The commit carries `Signed-off-by:`
- When exported C API symbols change: update
  `.github/scripts/whitelist.symbols` and run
  `bash .github/scripts/check_symbols.sh` (see
  `.github/scripts/SYMBOL_CHECKING.md`)
- When `utils/install.py` changes: `black --check utils/install.py` with the
  version `test-installers.yml` pins

```bash
git ls-files | grep -v '^thirdparty' | grep -v '/thirdparty/' | grep -v '/dist/' \
  | grep -v 'package-lock.json' \
  | xargs codespell --ignore-words .github/workflows/ignore_words \
      --ignore-multiline-regex 'Thank all the contributors who made this release possible!\n\n[^\n]*\n' 2>/dev/null
```

Keep the ctest output: the PR description must include local test evidence
(see `docs/CONTRIBUTING.md`). The full suite is slow; prefer the affected
targets.

Keep the change to what the task asks for. Report pre-existing bugs or
unrelated improvements in your summary instead of fixing them in the same
change. Add tests to the existing target that covers the behavior (see Test
Case Guidelines for when a new target is justified), sized like the
neighboring tests.

## Common Pitfalls

- **Style configs are read-only**: Do not modify `.clang-format`, `.clang-tidy`, or `.lineguardrc`.
- **Platform restrictions**: Some plugins only build on certain operating systems. Check `plugins/CMakeLists.txt` for guards (e.g., `wasm_bpf` is Linux-only).
