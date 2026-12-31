### Unreleased

Breaking changes:

* [Plugin]
  * Bumped the plug-in `API_VERSION` to `9`. The plug-ins, including the C plug-ins, and the C++ programs which embed the runtime should be rebuilt.
* [CAPI]
  * The executor and the VM retain the function and exception references in the results of the synchronous calls. The hosts which count their releases should release them too.
  * The plain getters of the tables and globals return a null reference for an exception reference. Use the getters with the suffix `Retained` instead.
  * `WasmEdge_VMDeleteRegisteredModule()` deletes only the modules registered by the same VM.
* [Runtime]
  * The first registration of a host module in a store or a VM freezes its exports. The later additions fail with `WrongVMWorkflow`.

Features:

* [Runtime]
  * Kept a module instance alive while its importers, its asynchronous executions, or its calls by name use it, and after its references left it.

Known issues:

* [Runtime]
  * A released module instance whose function or tag references left it stays in memory until the process exits, and its finalizer does not run. A later version will collect it.

### 0.20.0-alpha.1 (2026-12-29)

Breaking changes:

* [Version]
  * Bumped the AOT binary version from `4` to `5`. The artifacts compiled by the older versions should be recompiled. (#5815)
  * Bumped the plug-in `API_VERSION` from `6` to `7`. The plug-ins built for the older versions, including the C plug-ins, should be rebuilt. (#5815)
* [WASI]
  * The WASI functions and the plug-ins use the memory exported as `memory` instead of the memory index 0. The modules which pass pointers to them should export it. (#5735)
* [Plugin]
  * The `wasi_crypto` plug-in requires the shared OpenSSL 3.5 of the host, which the release packages embed no more. (#5722)

Features:

* [Runtime]
  * Stored the references as the offsets into a process-wide reference heap with a canonical type table, so that a stale or forged reference traps. (#5815)
* [AOT]
  * Added the native AOT linker, selected by the `--enable-native-linker` CLI option, or used always with the `WASMEDGE_USE_LLD` CMake option turned `OFF`. (#5213)
  * Generated the native debug info from the DWARF of the WASM modules for gdb and lldb, enabled by the `--debug-info` CLI option or the `WasmEdge_ConfigureCompilerSetDebugInfo()` API. (#5817)
* [Plugin]
  * Added `CallingFrame::getExportedMemory()` (#5735), and supported the `wasmedge_tensorflowlite` plug-in on arm64 Android (#5745).

Fixed issues:

* [Loader]
  * Required the data count section for `array.new_data` and `array.init_data` (#5914), rejected the oversized label count of `br_table` instead of crashing (#5638), and fell back to the interpreter for a universal WASM without a code section (#5884).
* [Component Model]
  * Corrected the errors of the alias sort mismatches (#5863), the outer aliases of the resource types across the component types (#5916), and the `i64` context of `thread.new-indirect` (#5864).
* [Executor]
  * Fixed the crashes from the invocations nested in the host functions (#5894), and after the traps of the compiled code on macOS arm64 in the Go programs (#5882).
  * Corrected the function names in the stack traces of the compiled code (#5885), and the coredumps on the big-endian hosts (#5886).
* [AOT]
  * Reported the failed links of lld (#5213, #5923), and corrected the generated IR before LLVM 15 (#5213).
  * Kept the constants of the 16-bit stores in a register on x86-64, which were slow in the loops on some CPUs. (#5908)
* [CAPI]
  * Returned NULL from `WasmEdge_ValueGetExternRef()` for an external reference without a host object. (#5895)
* [WASI]
  * Corrected `path_open` with only the truncate flag on Windows (#5862), and initialized WASI before the start function in the `run` subcommand (#5907).
* [Plugin]
  * Fixed the crash of the `wasi_logging` modules created by the threads at the same time. (#5894)
* [Misc]
  * Corrected the `operator!=` of `expected` (#5830), and the builds with Xcode (#5871) and with GCC 13 without LTO (#5888).

Tests:

* Updated the spec test suite to the 2026/12/28 version. (#5916)
* Added the debugger tests of gdb and lldb (#5817), and ran the compiled modules of `MixCallTest` and `APIAOTNestedVMTest` in the AOT mode (#5902).

Refactored:

* [AST]
  * Flattened the instructions of an expression into one buffer, which reduced the memory of a loaded module by 42% to 56%. (#5638)

Misc:

* [Documentation]
  * Updated the supported versions in `SECURITY.md`. (#5853)
* [Chore]
  * Removed the `wasmedge_opencvmini` plug-in temporarily. (#5744)

CI:

* [Runner]
  * Added the jobs of the native linker (#5213), the chunk mode of the reference heap (#5815), and the packaged `wasi_crypto` plug-in (#5722).
  * Updated the CMake of the Ubuntu 20.04 jobs (#5845), and moved the OpenVINO builds to manylinux_2_28 (#5846, #5865).
* [dependabot]
  * ci(dependabot): bump github/codeql-action from 4.39.6 to 4.39.7 (#5891)
  * ci(dependabot): bump step-security/harden-runner from 2.24.0 to 2.24.1 (#5893)
  * ci(dependabot): bump cachix/install-nix-action from 32.1.0 to 32.1.1 (#5892)

Thank all the contributors who made this release possible!

hydai, Ratnesh Jhavar, Santosh, saqlainnn, Shen-Ta Hsieh(BestSteve), Tanmay Bagadia, Wang-Yang Li, Yi-Ying He

If you want to build from source, please use WasmEdge-0.20.0-alpha.1-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.19.0 (2026-12-18)

Breaking changes:

* [Version]
  * Bumped the AOT binary version from `3` to `4`. The artifacts compiled by the older versions should be recompiled. (#5679)
  * Bumped the plug-in `API_VERSION` from `5` to `6`. The plug-ins built for the older versions, including the C plug-ins, should be rebuilt. (#5679)
* [CAPI]
  * Regrouped the error codes, with some of them renamed or removed, which changed most of the values of the `WasmEdge_ErrCode` enumeration. The applications should be rebuilt with the new headers. (#5404, #5583, #5710)
  * Added `WasmEdge_Proposal_WideArithmetic` before `WasmEdge_Proposal_Component`, whose value changed, and moved the SIMD and the atomic instructions by 4 entries in the cost table of `WasmEdge_StatisticsSetCostTable()`. (#5375)
  * Defined `uint128_t` and `int128_t` on 64-bit Windows as the structs with an alignment of 16 for every compiler, which changed the size of `WasmEdge_Value` from 24 to 32 bytes for MSVC, and the return of `WasmEdge_ValueGetV128()` for Clang. The hosts on Windows should be rebuilt with the new headers. (#5721)
* [Plugin]
  * The plug-ins open the files of the guest only through the WASI filesystem of the calling module. The paths given to the `wasi_logging`, `wasmedge_zlib`, `wasmedge_opencvmini`, `wasmedge_ocr`, and WASI-NN plug-ins are resolved within the preopened directories, and nothing is opened for a module without WASI. (#5582)
  * Rebuilt the `wasmedge_stablediffusion` plug-in around the sessions and the JSON requests, which replaced the guest ABI. Please refer to `plugins/wasmedge_stablediffusion/ABI.md`. (#5672)
* [macOS]
  * Stopped releasing the packages of WasmEdge and the plug-ins for macOS x86_64, of which `0.18.2-rc.2` and `0.19.0-alpha.1` are the last releases. The installers reject the later versions on Intel macOS, and the users there should build WasmEdge from source. (#5811)

Features:

* [Component Model]
  * Supported the component model with the new component runtime and executor, following the latest specification, and passed all the component model spec tests. The `wasmedge` CLI runs, validates, and instantiates the components with the `--enable-component` option. (#5404, #5547, #5583, #5733)
* [WAT]
  * Added the experimental loader of the WebAssembly text format for the runtime and the AOT compiler, enabled by the `WasmEdge_ConfigureSetEnableWAT()` API or the `--enable-wat` CLI option, and built by default with the `WASMEDGE_BUILD_WAT` CMake option. (#4708)
* [Wide Arithmetic]
  * Supported the wide-arithmetic proposal in the interpreter, AOT, and JIT modes, enabled by `WasmEdge_Proposal_WideArithmetic` or the `--enable-wide-arithmetic` CLI option. (#5375, #5399, #5429, #5513, #5550)
* [Runtime]
  * Added the table size limit, which is 10000000 elements by default and configured by the `WasmEdge_ConfigureSetMaxTableSize()` API or the `--table-size-limit` CLI option, and rejected the modules with more than 100 memories or 100 tables. (#5584)
  * Added the `WasmEdge_MemoryInstanceCreateWithPageLimit()`, `WasmEdge_TableInstanceCreateWithSizeLimit()`, and `WasmEdge_TableInstanceCreateWithInitAndSizeLimit()` APIs to limit the instances created by the host. (#5584)
  * Recorded the tables, the references, and the dropped segments in the coredumps, and restored a coredump into the live module instances through the new `VM::snapshot()` and `VM::restore()`. (#5448)
* [Tools]
  * Added the `--log-level` option into the `compile` subcommand and `wasmedgec`. (#5409)
* [WASI-NN]
  * Upgraded the GGML backend to llama.cpp v1.1.1 (#5597, #5808), the Piper backend to libpiper v1.8.0 (#5447), the Whisper backend to whisper.cpp v1.9.6 (#5752), the MLX backend to MLX 0.32.5 (#5757, #5769), and the ChatTTS backend to ChatTTS 0.2.5 (#5723).
  * Built the GGML backend without the instruction sets of the build host by default, so that it runs on the x86 CPUs without AVX. The `WASMEDGE_PLUGIN_WASI_NN_GGML_LLAMA_NATIVE` CMake option, which is `OFF` by default now, optimizes it for the build host. (#5808)
* [Plugin]
  * Added the `Host::FileSystem` interface and `CallingFrame::getFileSystem()` for the plug-ins to open the files of the guest within its WASI rights. (#5582)
  * The `wasi_crypto` plug-in supports the managed keys with the in-memory secrets manager, the HKDF state cloning, and the key pairs built from the public and secret keys of ECDSA, RSA, EdDSA (#4985), and ML-KEM (#5483).
  * Replaced the mock modules of the official plug-ins, which every VM registered, with the stand-in host functions of the executor: a function imported from an official plug-in which is not installed reports the plug-in and traps when called. (#5405)

Fixed issues:

* [Loader]
  * Rejected the malformed encodings of the types and the table limits (#5588, #5589, #5601, #5639), and checked the proposals of the instructions, the types, and the exports which they gate (#5533, #5637).
  * Kept the table index of the legacy element segments in the loader and the element type of the `funcref` element segments in the serializer (#5660), and corrected the AOT sections on the loading failures, the repeated sections, and the malformed macOS unwind records (#5615, #5678).
* [Validator]
  * Corrected the operand types in the unreachable code (#5428, #5654), the type check of the locals with a zero count (#5581), and the local initialization states after a reset (#5659).
  * Checked the proposals of the mutable global exports and the constant expressions (#5637), and reported the invalid super types and the non-defaultable types by their own errors (#5710).
  * Validated the core types of a component in linear time, and kept the identity of an aliased core sub type, which rejected valid components and accepted invalid ones. (#5732)
* [Executor]
  * Reworked the type matching of the imports, the references, and the invocation arguments along the subtyping rules of the specification. (#5383, #5654)
  * Reported the allocation failures of the memories, the tables, and the arrays by the new `AllocationFailed` error instead of terminating the process, and bounded the growth of the 64-bit memories. (#5577, #5584)
  * Corrected the atomicity of `memory.atomic.wait` (#5612), the ordering of `atomic.fence` (#5670), the NaN results of the rounding, `min`, and `max` instructions, and the SIMD lane order on the big-endian targets (#5410).
  * Kept the compiled functions written into an imported table valid after a failed instantiation (#5600), reported the name conflicts of the registered modules (#5614), and logged the table64 indices of the traps without truncation (#5449).
  * Corrected the `likely` and `unlikely` hints, which never reached the branches, and trimmed the dispatch loop, which made the interpreter 12% to 24% faster (#5400), and corrected the hints which contradicted the measured branch results (#5838).
* [AOT]
  * Lowered `return_call` to the imported functions as the native tail calls (#5437), and returned the multiple results of a compiled function through a buffer of the caller, without which LLVM aborted on the tail calls with more results than the return registers hold (#5440).
  * Corrected the address operand of the atomic stores (#5593) and the out-of-bounds traps of the atomic read-modify-write instructions (#5543).
  * Ran the code compiled with the instruction counting or the gas measuring when the statistics are disabled, which trapped on its first call (#5779), and skipped the external symbols such as `fmaxf` in the universal wasm output, which replaced the address of the function 0 or the type 0 (#5834).
  * Detected the stable memory allocator on x86-64 Linux, without which the compiled code reloaded the memory base before each access (#5765), and exchanged the stop token of the interruptible code only when it is set, instead of at every loop iteration (#5772).
* [VM]
  * Compiled the registered modules and the modules of `runWasmFile` in the JIT mode (#5608), and kept the stage and the tag types valid for the module which the VM holds (#5621, #5661).
* [CAPI]
  * Checked the value types, the reference types, the tag types, and the enumeration values given to the APIs instead of aborting or misreading them. (#5539, #5546, #5591, #5654, #5661, #5703)
  * Applied the dependencies between the proposals in `WasmEdge_ConfigureAddProposal()` and `WasmEdge_ConfigureRemoveProposal()`. (#5637)
  * Checked the inputs of the WASM C API (#5561, #5676, #5680), and corrected its value copies, function references, module exports, import resolving, and tag exports of the instances (#5496, #5578, #5695, #5712, #5739).
* [WASI]
  * Corrected the symbolic link handling of `path_rename`, `path_create_directory`, `path_remove_directory`, and `path_link` (#5517), and the dot-prefixed names in the guest paths (#5668).
  * Corrected the path resolution with the empty symbolic link targets, and with the trailing slashes after the symbolic links, `.`, `..`, and the paths of `path_rename`, failed the exclusive creation on a symbolic link, and followed up to 40 symbolic links in a path. (#5759, #5778)
  * Corrected the blocking, the stale registrations, the subscription errors, and the readable byte counts of `poll_oneoff`. (#5566, #5580, #5626)
  * Accepted the `guest::host[::readonly]` form of the preopened directories for the paths with colons, such as the Windows drive paths, rejected the unknown preopen modes (#5628), and kept the preopen order of the command line (#5582).
  * Corrected the stat cached after a failed `fstat` (#5623), and, on Windows, the offset after an append write (#5576) and the reads at the end of a file, which could fail instead of returning 0 bytes (#5843).
* [WASI-NN]
  * Loaded the `preload:` models only when the host registered them (#5582), kept the GGML contexts valid after the failed computations and the model reloads (#5624), failed the Piper model loading instead of terminating the process (#5447), and reported the model loading failures of the ChatTTS backend (#5723).
  * Corrected the attention masks, the padding, the rotating KV cache, and the embedding type of the Gemma3 models in the MLX backend. (#5784)
* [Plugin]
  * Corrected the plug-in search paths on Windows and under the custom install prefixes, and locked the plug-in registration. (#5587, #5616, #5665, #5675)
  * Corrected the signature verification (#5610), the checks of the OpenSSL results (#5622), the array outputs (#5451), and the secret cleansing (#5327) of the `wasi_crypto` plug-in.
  * Hardened the input checks and the resource handling of the `wasmedge_ffmpeg` (#4904), `wasm_bpf` (#5627), `wasmedge_tensorflow`, `wasmedge_tensorflowlite` (#5618), and `wasmedge_ocr` (#5562) plug-ins.
* [Tools]
  * Applied the options given before a subcommand, the `--disable-*` options given with `--enable-all`, and the default values of the options absent from the command line, and corrected the range checks of the numeric options and the function arguments. (#5409, #5637, #5687, #5835)
  * Corrected the hang of the help message, the name section reading of the `parse` subcommand, the repeated warning of the component model, and the exit code of `proc_exit` in the reactor mode. (#5409, #5684, #5708)
* [Installer]
  * Checked that the release package exists before uninstalling the previous installation in `install.py` and `install_v2.sh`, which left no installation when the package is missing. (#5811)
  * Ordered the pre-releases before their release in the version comparison of `install.py`, which selected the wrong packages and plug-ins for some versions (#5816), and corrected its invalid escape sequence warnings (#5648).
* [Misc]
  * Packed `libLLVMDTLTO.a` into the static library on LLVM 22 or later (#5633), corrected the builds with GCC 11 (#5645), with spdlog 1.5 (#5836), with Clang 22 and 23 on Windows (#5642), and of the MLX backend with a packaged fmt (#5736), and replaced the deprecated GCC detection in CMake (#5658).
  * Corrected the `uint128` shifts by 128 bits or more and its `numeric_limits`. (#5474)

Tests:

* Updated the spec test suite to the 2026/12/02 version, and ran the core spec tests directly from the `.wast` sources and the component model spec tests through all the phases. (#4708, #5404, #5547, #5583, #5639, #5710)
* Added the fuzzer target of the WAT loader (#4708), the WASI path resolution tests (#5531), the failure path tests of the Piper backend (#5548), and the tests of the uncovered option types, C API functions, and error paths (#5405).
* Split the WASI-NN tests into the per-backend files (#5565), and skipped the `compile` subcommand tests in the builds without LLVM (#5462).
* Reorganized the tests into one directory and one `wasmedge<Area>Tests` target per area with the `unit`, `spec`, and `plugin` ctest labels, unified the names and the wasm binaries of the tests, merged the tests of the same subject, and shared the execution contexts of the spec test runners (#5405), and repaired the module text above the wasm binaries of the tests, which did not assemble to them (#5841).

Refactored:

* [Executor]
  * Implemented the SIMD instructions of the interpreter once with `cxx26::simd`, a C++17 subset of the C++26 `std::simd` (#5410, #5554, #5671, #5788, #5839), and moved the matching of the runtime objects against the types into `Runtime::Matcher` (#5654).
* [Loader]
  * Shared the UTF-8 validation, the block closing, and the tag type linking with the WAT loader (#4708), and aligned the flags of `loadHeapType()` and `loadLimit()` with the other loaders (#5630).
* [Component Model]
  * Separated the component pipeline from the `VM` class into the new `ComponentVM` class, which left the `VM` class and the `WasmEdge_VM` C API with the core modules only. (#5583)
  * Aligned the component validator with the structure of the core validator, and moved the component value model into its own headers. (#5404)
* [Tools]
  * Deduplicated the option handling and the pipelines of the CLI tools. (#5409)
* [Plugin]
  * Replaced the WASI file streams with the `Host::FileSystem` interface (#5582), and moved `ResourceTable` from the WASI-NN plug-in to `Plugin::ResourceTable` (#5672).
* [Common]
  * Removed the hex string helpers. (#5488)

Misc:

* [Dependencies]
  * Upgraded GoogleTest to v1.18.0 (#5605), the vendored BLAKE3 to 1.8.7 (#5606), simdjson to v5.2.0 (#5607), the CodeCoverage CMake module (#5656), the bundled libbpf of the `wasm_bpf` plug-in to v1.8.0 (#5751), and wasi-sdk to 34 in the `embed_cxx` example (#5604).
* [Documentation]
  * Removed the AI assistance disclosure requirement (#5516) and the LlamaEdge references in the READMEs (#5720), added `--run-mode=aot` into the AOT example (#5530), corrected the broken links in `GOVERNANCE.md` and the `wasmedge-sys` README (#5643), and took the security reports only through the GitHub security advisories (#5755).
* [Chore]
  * Removed the retired Docker image recipes, the legacy installer script, and the outdated OpenVINO and OpenHarmony build scripts. (#5709)
  * Removed the `wasi_http` and `wasi_poll` plug-ins, which could not be built. (#5753)
  * Removed the Docker image definitions and the dependency installation scripts under `utils`, which the `WasmEdge/devcontainer` repository maintains now. (#5825)

CI:

* [Runner]
  * Added the checks of the build without the WAT loader (#4708), the linking of the Debian static library (#5633), and the loading of the packaged `wasmedge_stablediffusion` plug-in (#5672).
  * Ran the WASI test suite again, which skipped all its tests, and built it for the `wasm32-wasip1` target (#5576, #5657), and scoped the WASI-NN jobs to the changed backends (#5565).
  * Updated the Windows runners to LLVM 23.1.6 (#5642), pinned CMake 4.4.5 in the Ubuntu 20.04 test jobs (#5602), and shortened the Docker image builds (#5549, #5553).
  * Fell back to the plain compiler when sccache fails to start (#5509), skipped the Codecov upload on the Dependabot runs (#5508), grouped the `github/codeql-action` updates (#5510), and corrected the downloads of the apt.llvm.org key and the ONNX Runtime (#5447, #5549, #5677).
  * Ran the Linux jobs in the `ghcr.io/wasmedge/devcontainer` images pinned by digest (#5781), built the static and the manylinux packages with the definitions of the pinned `WasmEdge/devcontainer` commit, removed the `docker` workflow, since that repository publishes the images now (#5825), and built the Debian static packages on the runners of their own architectures instead of cross-building the aarch64 one (#5842).
  * Published the OSSF Scorecard results, pinned the container base images, the Python and commitlint dependencies, and the uninstall script fetched by `install_v2.sh`, restricted the token permissions of the workflows, and extended Dependabot to the docker, pip, and npm ecosystems. (#4160)
  * Removed the macOS x86_64 jobs (#5811), installed only the dependencies which each macOS plug-in job needs (#5807), selected the builds by the changed files of the pull requests, and set the time limits of the build and the installer jobs (#5814).
  * Excluded the exception branches and the fetched dependencies from the coverage report (#5760), closed the new issues without a template label (#5693), and corrected the fmt linking of the macOS plug-in builds (#5743), the system BLAKE3 check on Debian testing (#5770), and the apt sources of the riscv64 jobs (#5780).
* [dependabot]
  * ci(dependabot): bump github/codeql-action from 4.39.0 to 4.39.6 (#5504, #5506, #5570, #5662, #5713, #5827)
  * ci(dependabot): bump step-security/harden-runner from 2.22.1 to 2.24.0 (#5507, #5525, #5571, #5663, #5763)
  * ci(dependabot): bump cachix/install-nix-action from 31.11.2 to 32.1.0 (#5511, #5629, #5664, #5714)
  * ci(dependabot): bump actions/setup-python from 7.0.0 to 7.1.0 (#5505)
  * ci(dependabot): bump crazy-max/ghaction-chocolatey from 4.1.0 to 4.2.0 (#5785)
  * ci(dependabot): bump black from 26.10.1 to 26.12.0 in /.github/requirements (#5786)
  * ci(dependabot): bump docker/login-action from 4.6.0 to 4.8.0 in the docker group (#5503, #5569)

Thank all the contributors who made this release possible!

Abhiraj Singh, Adarsh Kumar, ama2in9, Aman Maurya, ANEEK DAS, Anish Mehta, Arin Ahuja, Byte Naut, Divyanshu, Ebel Thomas Seiko, Elvand-Lie, Fayez Bast, grorge, hydai, Manikesh, Naren Sirigere, Nikhil Singh, ottawa-dan, Panda, Parth Dagia, Roshan Pradhan, Shen-Ta Hsieh(BestSteve), SHIGRAF SALIK, SHIVA SHARMA, shubham kumar, Somay kousis, Sourav Rajvi, StavanRKhobare, Toka Nani, Tuhin Mondal, Utkarsh Sharma, Wang-Yang Li, yash., Yi Huang, Yi-Ying He

If you want to build from source, please use WasmEdge-0.19.0-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.18.2 (2026-12-16)

Fixed issues:

* [Loader]
  * Left the AOT section empty when its loading fails or is repeated (#5615), and stopped the walk of the macOS unwind section at a record which does not fit (#5678).
* [Validator]
  * Checked the type of the locals with a zero count. (#5581)
* [Executor]
  * Bounded the growth of the 64-bit memories within the region which the allocator reserves. (#5584)
  * Reported the allocation failures of the tables and the arrays by the new `AllocationFailed` error instead of terminating the process. (#5577)
  * Kept the compiled functions written into an imported table valid after a failed instantiation. (#5600)
  * Made the compare and the enqueue of `memory.atomic.wait` atomic against `memory.atomic.notify`. (#5612)
* [AOT]
  * Popped the address operand of the atomic store instructions. (#5593)
  * Ran the code compiled with the instruction counting or the gas measuring when the statistics are disabled, which trapped on its first call. (#5779)
* [VM]
  * Kept the tag types valid in the module copied by the VM, which dangled after the caller released its module. (#5661)
* [CAPI]
  * Returned `NULL` from `WasmEdge_TagTypeGetFunctionType()` for a tag without a defined type. (#5661)
  * Checked the null and the unsupported inputs (#5561), and corrected `wasm_val_vec_copy()` (#5496), the re-exported imports in `wasm_module_exports()` (#5695), the function imports that follow a host function of the same module name in `wasm_instance_new()` (#5712), and the empty result of `wasm_instance_exports()` for the modules which export a tag (#5739) in the WASM C API.
* [WASI]
  * Corrected `poll_oneoff` blocking on a failed subscription, its stale `epoll` registrations, and its overwritten subscription errors. (#5626)
  * Accepted the `guest::host[::readonly]` form of the preopened directories for the paths with colons, such as the Windows drive paths, and rejected the unknown preopen modes instead of binding them read-write. (#5628)
* [WASI-NN]
  * Loaded a model from a `preload:` path only when the host registered it, and wrote the models given as bytes into the unique temporary files. (#5582)
  * Failed the model loading of the Piper backend instead of exiting the process when espeak-ng finds no data, and released the synthesizer when the model loading throws. (#5447)
* [Plugin]
  * Opened the file of a logging context in the `wasi_logging` plug-in through the WASI filesystem of the calling module, which resolves the path within the preopened directories, and printed the message to stdout when the module has no writable preopened directory for it. (#5582)
  * Skipped the empty entries of `WASMEDGE_PLUGIN_PATH` and separated it by `;` on Windows (#5587), searched the plug-in install directory under the custom prefixes (#5665) and on Windows (#5675), and locked the registry in the plug-in registration (#5616).
* [Installer]
  * Checked that the release package exists before uninstalling the previous installation in `install.py` and `install_v2.sh`, which left no installation when the package is missing. (#5811)
* [Build]
  * Packed `libLLVMDTLTO.a` into the static library on LLVM 22 or later, without which the applications failed to link against it. (#5633)
  * Turned off the new Clang 22 and 23 warnings that fail the Windows build, and stopped adding the source C API headers to the include path. (#5642)
  * Built the MLX backend against the fmt package that spdlog uses, instead of the fmt which MLX fetches, without which the plug-in failed to link on macOS with a packaged fmt. (#5736)

Misc:

* [macOS]
  * Stopped releasing the packages of WasmEdge and the plug-ins for macOS x86_64, of which `0.18.2-rc.2` and `0.19.0-alpha.1` are the last releases. The installers reject the later versions on Intel macOS, and the users there should build WasmEdge from source. (#5811)
* [Dependencies]
  * Upgraded libpiper of the Piper backend to v1.8.0, which the plug-in build images carry. (#5447)
  * Downloaded ONNX Runtime 1.22.0 of the Piper backend from NuGet with a pinned checksum, as its GitHub release archives are no longer available, and dropped the unused ONNX Runtime 1.14.1 from the plug-in build images. (#5447, #5677)

CI:

* [Runner]
  * Started the sccache server up front with a fallback to the plain compiler (#5509), and built the WASI test suite for the `wasm32-wasip1` target (#5657).
  * Updated the Windows runners to LLVM 23.1.6, which the STL of Visual Studio 18.12 needs (#5642), pinned CMake 4.4.5 in the Ubuntu 20.04 test jobs (#5602), and ran the Windows tests with ctest 4.5.1 (#5642) to avoid the slow ctest 4.5.0.
  * Added the linking check of the Debian static library. (#5633)
  * Unlinked the Homebrew fmt in the macOS plug-in builds, so that the plug-ins link the fmt fetched with WasmEdge statically instead of depending on the Homebrew fmt library. (#5743)
  * Installed `libtbb-dev` in the Debian testing job, which the CMake package of the system BLAKE3 needs. (#5770)
  * Removed the macOS x86_64 jobs (#5811), and installed only the dependencies which each macOS plug-in job needs (#5807).
* [dependabot]
  * ci(dependabot): bump github/codeql-action from 4.39.0 to 4.39.6 (#5504, #5506, #5570, #5662, #5713, #5827)
  * ci(dependabot): bump step-security/harden-runner from 2.22.1 to 2.24.0 (#5507, #5525, #5571, #5663, #5763)
  * ci(dependabot): bump cachix/install-nix-action from 31.11.2 to 32.1.0 (#5511, #5629, #5664, #5714)
  * ci(dependabot): bump actions/setup-python from 7.0.0 to 7.1.0 (#5505)
  * ci(dependabot): bump crazy-max/ghaction-chocolatey from 4.1.0 to 4.2.0 (#5785)
  * ci(dependabot): bump docker/login-action from 4.6.0 to 4.8.0 in the docker group (#5503, #5569)

Thank all the contributors who made this release possible!

ama2in9, Ebel Thomas Seiko, Fayez Bast, hydai, Shen-Ta Hsieh(BestSteve), SHIVA SHARMA, Tuhin Mondal, Yi Huang, Yi-Ying He

If you want to build from source, please use WasmEdge-0.18.2-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.18.1 (2026-10-23)

Fixed issues:

* [Validator]
  * Bounded the `array.new_fixed` operand check by the value stack height instead of the count immediate, so a huge count fails the validation without allocating gigabytes. (#5472)
* [CAPI]
  * Restored the backward-compatible `WasmEdge_ModuleInstanceAdd*` symbols for the applications linked against 0.17.x, by binding the shims to the `WASMEDGE_0.16` version node and building them without LTO. (#5443)
* [AOT]
  * Supported building and running the LLVM backend with LLVM 9 to 23, and corrected the alias value types, the null reference defaults, and the `i8x16.shuffle` mask on all LLVM versions. (#5426)
* [Tools]
  * Fixed the `uint32_t` overflow in the name section bounds checks, which hung `wasmedge parse` on the malformed name sections. (#5446)
* [WASI-NN]
  * Hardened the Piper backend: validated the JSON input, the synthesis option ranges, and the model paths, caught the `libpiper` exceptions and the streaming errors, bounded the audio size, and kept the last audio chunk. (#4903)

Misc:

* [Documentation]
  * Updated the roadmap for Q4/2026 (#5401), and nominated Wang-Yang Li as a WasmEdge maintainer (#5388).

CI:

* [Runner]
  * Checked that the changed C API symbols keep their compat aliases, and ran the symbol check on the manylinux builds. (#5443)
* [dependabot]
  * ci(dependabot): bump github/codeql-action from 4.38.2 to 4.39.0 (#5433, #5434, #5457, #5458)
  * ci(dependabot): bump step-security/harden-runner from 2.21.1 to 2.22.1 (#5432)
  * ci(dependabot): bump cachix/install-nix-action from 31.11.1 to 31.11.2 (#5456)
  * ci(dependabot): bump vedantmgoyal9/winget-releaser from a8fff44 to b7370d4 (#5435)
  * ci(dependabot): bump the upload-and-download-artifact group with 2 updates (#5431)
  * ci(dependabot): bump docker/bake-action from 7.4.0 to 7.5.0 in the docker group (#5455)

Thank all the contributors who made this release possible!

Anshika Jain, hydai, Shen-Ta Hsieh(BestSteve), Yi-Ying He

If you want to build from source, please use WasmEdge-0.18.1-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.18.0 (2026-10-05)

Breaking changes:

* [CAPI]
  * The `WasmEdge_ModuleInstanceAddFunction()`, `WasmEdge_ModuleInstanceAddTable()`, `WasmEdge_ModuleInstanceAddMemory()`, and `WasmEdge_ModuleInstanceAddGlobal()` APIs return `WasmEdge_Result` instead of `void`.
    * They fail with the `WrongVMWorkflow` error after the module instance is first used in execution, and do __NOT__ take the ownership of the added instance on failure.
  * The `libwasmedge` shared library exports the versioned symbols with the backward-compatible shims, so that the applications linked against the previous versions keep working. (#4951)
  * Deprecated the `WasmEdge_VMForceDeleteRegisteredModule()` API in favor of `WasmEdge_VMDeleteRegisteredModule()`, and moved `WasmEdge_ModuleInstanceInitWasmEdgeProcess()` into `wasmedge_deprecated.h`.
* [AOT]
  * Bumped the AOT binary version from `2` to `3`. The artifacts compiled by the older versions should be recompiled.
* [Runtime]
  * The execution traps with the new `CallStackExhausted` error when the call stack exceeds the limit, which defaults to 8 MiB in the interpreter and 512 KiB in the AOT and JIT modes. (#5040)
* [Plugin]
  * Removed the `wasmedge_process` plug-in (#5295), deprecated the `wasmedge-llmc` plug-in (#4964), and disabled `gzdopen` in the `wasmedge_zlib` plug-in.
  * The `wasmedge_opencvmini` plug-in requires OpenCV 5, and drops the `imshow` and `waitkey` exports. (#5280)
* [Tools]
  * Removed the `--enable-tail-call`, `--enable-extended-const`, `--enable-function-reference`, `--enable-gc`, `--enable-multi-memory`, `--enable-relaxed-simd`, and `--enable-exception-handling` options, since the WASM 3.0 standard includes these proposals.
* [Installer]
  * Dropped the support of installing WasmEdge `0.12.x` and the older versions. (#5165)
* [Build]
  * Deprecated the `WASMEDGE_USE_CXX11_ABI` CMake option, since WasmEdge is always built with the cxx11 ABI now.

Features:

* [WASM C API]
  * Implemented the WebAssembly C API proposal (`wasm.h`) in `libwasmedge`, providing the C (`wasm_*`) and the C++ (`wasm::`) APIs in parallel with the existing `WasmEdge_*` C API.
* [Exception Handling]
  * Supported the exception-handling proposal in the AOT, JIT, and lazy JIT modes. (#5168)
* [Lazy JIT]
  * Added the lazy JIT mode, which compiles each function on its first call, selected by the `--run-mode lazyjit` CLI option.
* [Stack Size Limit]
  * Limited the call stack size to trap the deep recursion instead of crashing, configured by the `WasmEdge_ConfigureSetMaxStackSize()` API or the `--stack-size-limit` CLI option. (#5040)
* [Component Model]
  * Completed the loading and the validation of the component model MVP and the async features, following the latest specification. (#4863, #4878, #4915, #4967, #4987, #4990, #5014, #5068, #5132, #5276, #5376)
  * Implemented the synchronous canonical ABI of `canon lift` and `canon lower`. (#4893)
  * Supported exporting and aliasing the core tags and the components on instantiation. (#5122, #5137)
* [Runtime]
  * Finalized the module instances after their first use in execution, which removes the getter locks from the hot path. (#5052)
  * Added the module dependency tree, so that unregistering a module destroys it only when no other module depends on it.
* [Tools]
  * Added the `parse`, `validate`, and `instantiate` subcommands into the `wasmedge` CLI. (#4957)
* [Installer]
  * Added the `--no-modify-shell-profile` flag to skip modifying the shell login profiles. (#4956)
* [Build]
  * Used the system blake3 library when it is available. (#5339)
* [WASI-NN]
  * Upgraded the GGML backend to llama.cpp v0.5.0, and added the `load-mode` metadata. (#5188, #5356, #5395)
* [Plugin]
  * The `wasi_crypto` plug-in supports the managed EdDSA keypair generation (#4776), the EdDSA and ECDSA public key verification (#4927, #4932), and the ML-KEM key encapsulation with OpenSSL 3.5 or later (#5167).
  * The `wasmedge_zlib` plug-in resolves the `gzopen` paths through the WASI preopens.
* [Misc]
  * Enabled the `-Wshadow` and `-Wshadow-field` warnings, and added the component model fuzzer targets for OSS-Fuzz. (#5044, #5090)

Performance:

* [AOT]
  * Inlined `memory.size`, `table.size`, `table.get`, `table.set`, and the `call_indirect` dispatch into the compiled code. (#4613)
  * Lowered the SIMD min, max, and abs operations onto the LLVM intrinsics (#4847), and `v128.store` onto a single vector store (#5329).
* [Executor]
  * Force-inlined the interpreter instruction dispatch. (#5051)
* [Validator]
  * Memoized the subtype depth computation of the GC type validation. (#5058)

Fixed issues:

* [Loader]
  * Bounded the recursion depth of the nested components, and checked the size bound before allocating the read buffer. (#5325)
  * Rejected the reserved flags of `br_on_cast` and `br_on_cast_fail`, the out-of-bounds symbol offsets of the AOT custom sections, and the non-regular file paths. (#5255, #5264)
  * Loaded the native shared-library WASM only in the AOT run mode (#5292), and initialized the memory lane immediate of the instructions.
* [Serializer]
  * Corrected the encodings of `table.copy`, `memory.init`, `memory.copy`, `v128.const`, and `i8x16.shuffle` (#4983), the non-final GC subtypes (#5001), the memory64 limits (#5178), the passive element segments (#5269), and the tag exports (#4965).
* [Validator]
  * Rejected the non-funcref tables and references in `call_indirect` and `call_ref` (#4920), the subtypes of the forward-declared supertypes (#5087), and `ref.func` on the undeclared imported functions (#5314).
  * Reported the subtypes with multiple supertypes by the new `MultipleSuperTypes` error (#5374), and checked the whole recursive type group before matching the subtypes (#5389).
* [Executor]
  * Erased the exception payload on `catch_all` (#5202), and dropped the stale `try_table` handlers at branch time (#5252).
  * Corrected the `return_call` into the host functions (#5286), and `ref.test` and `ref.cast` on the null locals of the abstract reference types (#5347).
  * Corrected the alignment, the bounds check, and the operand widths of `memory.atomic.notify` and `memory.atomic.wait`. (#5304, #5318)
  * Attributed the recorded stack frames and the cross-module traps to their own modules.
* [AOT]
  * Ran the compiled cross-module calls with the module context of the callee.
  * Bound-checked the memory64 accesses (#5282, #5294, #5304), widened the `call_indirect` table index for table64, and applied the memmove semantics to the same-memory `memory.copy` (#5010).
  * Kept the temporary values of the runtime calls in the entry block, which used to overflow the native stack in loops. (#5379)
  * Corrected the tail calls of the mismatched prototypes, the AArch64 NEON intrinsic names, and the lazy JIT state lifetime.
  * Failed the compilation on the LLVM module verification errors, and mapped the `Os` and `Oz` levels to `O2` with the size attributes on LLVM 23. (#5328)
* [Runtime]
  * Corrected the module lookup after unregistering a module (#4905), and cleared the named components in `StoreManager::reset()` (#4897).
  * Corrected the data races and the deep recursion during the store teardown.
* [Component Model]
  * Trapped on the out-of-bounds and the invalid UTF-8 string lifting, and checked the `realloc` result of the string lowering. (#4883, #4893, #4991)
  * Grew the component index space on the exports to match the validator. (#5256, #5276)
* [CAPI]
  * Corrected `WasmEdge_FunctionInstanceGetData()` for the function instances not created by the C API (#5313), and `WasmEdge_ExportTypeGetTagType()` for the re-exported imported tags (#5309).
  * Corrected the `wasm::Module` member functions and the documentation of the WASM C API.
* [WASI]
  * Rejected the symlink targets outside the preopened root (#4938), and enforced the read-only preopen rights (#5340).
  * Trapped on the misaligned guest pointers (#5089, #5229, #5263, #5301, #5316), and validated the output buffer bounds of `sock_getaddrinfo` (#5344).
  * Corrected the IPv6 address size of the Windows `connect` (#4860), `F_SETFL` on the accepted sockets (#4670), the `addrlen` of the `AF_UNIX` sockets (#5124), and the error codes of the Windows sockets and `getaddrinfo` (#5373, #5392).
  * Corrected `poll_oneoff` with no subscribed events on Linux (#5364), and its timeouts and `select` errors on Windows (#5365).
  * Split the `fcntl` calls to prevent the FORTIFY crash on Android. (#4807)
* [WASI-NN]
  * Prevented the shell injection through the whisper audio input (#4902) and the load-by-name races of the MLX backend.
  * Bounds-checked the `get_output` buffers, and sized the RPC output by the guest buffer instead of a hardcoded size. (#5031)
  * Validated the `load_by_name` extents, the MLX tensor fields (#4949), and the RPC `set_input` tensor data (#4942).
  * Corrected the lifetime of the graphs and the contexts across the backends.
  * Validated the metadata of the GGML and BitNet backends, rolled back the whole metadata on a rejected option, and applied the options which were ignored before. (#4916, #5356)
  * Rejected the prompts which the tokenizer cannot decode instead of terminating the process. (#4916)
  * Pinned the OpenVINO CPU inference precision to f32. (#5348)
* [Plugin]
  * Hardened the guest input handling of the `wasmedge_zlib`, `wasmedge_opencvmini` (#4923), `wasmedge_image` (#4914, #5177), and `wasi_logging` (#5008) plug-ins.
  * Kept the `wasi_logging` default logger alive across the module instances, and made the plug-in loading robust against the repeated libraries, the duplicate descriptors, and the concurrent accesses.
* [Common]
  * Avoided the undefined behaviors in the `DenseEnumMap` iterator (#5004), the rapidhash tail read (#5225), and `clz()` (#5240).
  * Restored the build against fmt 6 to 12.2 and the older spdlog, and corrected the `uint128` formatting and subtraction. (#4936)
  * Corrected the strings in `enum.inc` (#5241), and added the missing `sv` suffix to the format strings (#5055, #5098, #5372).
* [Tools]
  * Registered the `--run-mode` CLI option with a warning on the unknown values, rejected the empty `instantiate` input, and corrected the coredump generation. (#5284)
  * Corrected the extra newline and the indentation of the options in the help message. (#5398)
  * Rejected the negative values of the `--memory-page-limit` option, which wrapped around to the maximum limit. (#5363)
* [Installer]
  * Corrected the `uninstall.sh` crash on the duplicate environment entries in the shell profiles. (#5345)
* [Misc]
  * Made the sources compile as C++20 (#5338), kept the pinned and the system fmt from mixing (#5270), and corrected the missing includes and the shadowed identifiers.
  * Added the missing `PropComponent` in the driver fuzzer (#5035), and corrected the bug report issue template (#5047).

Tests:

* Updated the spec test suite to the 2026/09/22 version. (#5279, #5276, #5374)
* Enabled the `assert_exhaustion` spec tests (#5040), and the loading and validation of all the component model spec tests (#4967, #4981, #4987, #5276).
* Added the tests of the WASM C API, the new driver subcommands, the lazy JIT mode (#5093), the cross-module AOT calls, the module dependency tree, and the component canonical ABI (#4893).
* Rebuilt the serializer test suite (#5006, #5223, #5285), and covered the ULEB32 decoding of the miscellaneous opcodes (#5350).
* Added the unit tests of the common utilities (#5029) and the spdlog logging API (#4874).
* Pinned the WASI-NN graph lifetime behaviors, and added the FFmpeg (#5233) and opencvmini plug-in tests.
* Removed the concrete types from the plug-in tests to keep the host function bindings observable. (#4910, #4913, #4940)
* Corrected the test builds (#4922, #5277), the random abort of the WASI-NN BitNet test (#4916), and the memory leak in `APICoreTest.ModuleDeletion` (#5359).
* Cleaned up the stale test registrations and the misspelled test suite names. (#5396)
* Shrank the CI test models, and downloaded them through a retrying helper.

Refactored:

* [AOT]
  * Split the compiled execution context into the per-module `ModuleContext` and the per-executor `ExecutorContext`, and resolved the module fields against the executing module.
  * Split `lib/llvm/compiler.cpp` into the focused compilation units (#5101), and moved the lazy JIT orchestration into a dedicated engine.
* [Executor]
  * Made the recorded stack traces module-qualified, and extracted the SIMD superinstruction primitives into a header. (#4802)
* [VM]
  * Deduplicated the WASM unit dispatch and the module container cleanup.
* [Runtime]
  * Added the `RefLifetime` primitive for the reference-counted runtime instances, and handled the overlapping copies of `setBytes()` and `setRefs()` with memmove. (#5111)
* [Serializer]
  * Removed the proposal guards from the serializer, and filled the encoding gaps which they used to hide.
* [Component Model]
  * Simplified the component loader and validator. (#5326, #5332)
* [WASI-NN]
  * Redesigned the graph and context lifetime around a shared-ownership `ResourceTable`, and split the dependency setup into the per-backend CMake modules. (#5141)
* [Misc]
  * Moved the fmt compatibility macros into a dedicated header, and removed the legacy proposal enabling flags from the driver. (#5261)

Misc:

* [Dependencies]
  * Upgraded fmt to 12.1.0, spdlog to v1.17.0, googletest to v1.17.0, simdjson to v4.6.4 (#5131), stb_image (#5175), TensorFlow to TF-2.21.0-CC, and libtorch to 2.12.1 (#5166).
  * Pinned the `FetchContent` dependencies to the commit hashes, and included the third-party headers as the system headers. (#5145)
* [Documentation]
  * Updated the roadmap for Q3/2026 (#5099), the security policy (#5320), `AGENTS.md` (#5354), and the owner list (#5138).
  * Documented the WASI-NN lifetime design, the CI workflows (#5027), and the AI assistance disclosure (#5013, #5025).
  * Merged the 0.15.1 and 0.16.4 changelogs (#4502, #4970), synchronized the translated READMEs, and corrected the stale links and comments (#4664, #4929, #5053, #5200, #5211, #5266).
* [Chore]
  * Updated the copyright to The WasmEdge Authors, the contact emails, and the issue and pull request templates (#4911, #5050, #5102, #5159, #5184), and applied the clang-format 20 and 22 results.

CI:

* [Cache]
  * Cached the compilation with sccache, and the LLVM, Android NDK, CMake, and model downloads.
  * Saved the heavy caches only on `master`, and deleted the caches of the closed pull requests.
* [Runner]
  * Added the macOS arm64 static library build (#4948), the fuzzer build (#5036), the wasm-c-api symbol check, and the issue assignment command (#5244, #5253).
  * Enabled the CI for the backward supporting branches (#4976, #4980), and gated the extension and WASI-NN jobs on the path filters per backend (#5104, #5141, #5147).
  * Skipped the macOS test step of the release builds (#5353), upgraded the Debian static build to Bookworm (#5333), and covered the system blake3 in the Debian Testing job (#5339).
  * Pinned the clang-format linter to version 22, moved the IWYU scan to IWYU 0.26 with LLVM 22 (#5335), and bumped lineguard to 0.2.0 (#5336).
  * Corrected the RISC-V64 cross-compilation, the macOS lld installation, the Fedora Rawhide packages, the ChatTTS installation, the libtorch download, and the clang-format version selection. (#4892, #5069, #5114, #5119, #5134)
  * Ignored the gcov negative-hit errors (#5062), limited the Codecov uploads to the filtered report (#5394), trimmed the obsolete apt packages (#4646), corrected the Homebrew tap trust of `wasmedge/llvm` (#5079), relaxed the commitlint footer length to a warning (#5163), and disabled the automatic triage of s390x and OpenWrt (#5107).
* [dependabot]
  * ci(dependabot): bump github/codeql-action from 4.35.4 to 4.38.2 (#4889, #4924, #4944, #5127, #5130, #5155, #5156, #5190, #5193, #5219, #5220, #5249, #5251, #5273, #5274, #5289, #5291, #5307, #5308, #5321, #5322, #5351, #5352, #5367, #5369, #5384, #5385)
  * ci(dependabot): bump step-security/harden-runner from 2.19.1 to 2.21.1 (#4890, #4899, #5157, #5275, #5290, #5334)
  * ci(dependabot): bump cachix/install-nix-action from 31.10.6 to 31.11.1 (#5158, #5191, #5288)
  * ci(dependabot): bump actions/cache from 5.0.5 to 6.1.0 (#5083, #5084, #5085)
  * ci(dependabot): bump actions/checkout from 6.0.2 to 7.0.1 (#4925, #5042, #5218)
  * ci(dependabot): bump actions/labeler from 6.1.0 to 7.0.0 (#5154, #5221)
  * ci(dependabot): bump actions/setup-python from 6.2.0 to 7.0.0 (#5082, #5192)
  * ci(dependabot): bump codecov/codecov-action from 6.0.0 to 7.1.1 (#4888, #4943, #5370)
  * ci(dependabot): bump dorny/paths-filter from 4.0.1 to 4.0.3 (#5129, #5272)
  * ci(dependabot): bump mozilla-actions/sccache-action to 0.0.11 (#5128, #5250)
  * ci(dependabot): bump docker/login-action from 4.4.0 to 4.6.0 (#5217, #5247)
  * ci(dependabot): bump docker/setup-buildx-action from 4.2.0 to 4.3.0 (#5306)
  * ci(dependabot): bump crazy-max/ghaction-chocolatey from 4.0.0 to 4.1.0 (#5081)
  * ci(dependabot): bump vedantmgoyal9/winget-releaser from 7bd472b to a8fff44 (#5248, #5368)
  * ci(dependabot): bump the docker group with 3 updates (#4898, #5126, #5366)

Thank all the contributors who made this release possible!

Aaron Chen, Abdelrahman Emad, Abhijit Das, ADITYA SWAROOP, aizu-m, Ankit Kumar Tiwari, Anusha Murthy, Arthur Chan, Byte-Naut, David laid, Divyansh Khatri, dm4, Drona Raj Gyawali, Faisal Mehmood, Gauarv Chaudhary, Han-Wen Tsao, Harsh, Harsh-6291, Harshita Yadav, hydai, Lia, Manar Elhabbal, Matt Hargett, Mohit Agarwal, nGimotty, Nico Braun, Panda, Parth Dagia, Pramila Kumari, Pranjal Kole, Prerak Tanwar, Priyanshu Bharti, ravindra-RKB, Shen-Ta Hsieh(BestSteve), SHIGRAF SALIK, SHIVA SHARMA, Shivam Kumar, shivansh023023, sleepingeight, SohamBalwant, Sriram-B-Srivatsa, Suhrid Marwah, Taanvi Khevaria, uda18, utsav, Vishal Malyan, Wang-Yang Li, William-Mou, Yan-Hao Wang, Yashika, Yi, Yi Liu, Yi-Ying He

If you want to build from source, please use WasmEdge-0.18.0-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.17.2 (2026-10-02)

Features:

* [CMake]
  * Used the system blake3 library when it is available, and fell back to the vendored copy otherwise. (#5339)
    * Set `-DCMAKE_DISABLE_FIND_PACKAGE_blake3=ON` to force the vendored copy.
* [WASI-NN]
  * Upgraded the llama.cpp dependency of the GGML backend to v0.4.1. (#5188, #5356)
    * Added the `load-mode` metadata (`auto`, `none`, `mmap`, `mlock`, `mmap+mlock`, or `dio`), and mapped the legacy `use-mmap` and `use-mlock` metadata onto it.

Fixed issues:

* [Loader]
  * Loaded the native shared-library WASM only in the AOT run mode. (#5292)
  * Bound-checked the symbol offsets of the AOT custom sections. (#5255)
  * Checked the size bound before allocating the read buffer, so that a crafted length no longer allocates gigabytes before the loading fails. (#5325)
* [Validator]
  * Checked the declarations of every member of a recursive type before matching the sub types against their super types, which overflowed the stack on the cyclic super types. (#5389)
* [Executor]
  * Erased the exception payload on `catch_all` and `catch_all_ref` in the interpreter. (#5202)
  * Dropped the stale `try_table` handlers at branch time, which caused an out-of-bounds write. (#5252)
  * Corrected the `return_call` continuation of the tail calls into the host functions. (#5286)
  * Typed the null values of the abstract reference type locals with the bottom type, which corrected `ref.test` and `ref.cast` on them against the nullable concrete types. (#5347)
  * Trapped with the new `CallStackExhausted` error (`0x041B`) when the interpreter stack exceeds 8 MiB, instead of growing until the process runs out of memory. (#5377)
* [AOT]
  * Bound-checked the memory64 loads and stores. (#5282)
* [LLVM]
  * Mapped the `Os` and `Oz` optimization levels to `O2` with the size attributes on LLVM 23, whose default pass pipeline no longer supports them. (#5328)
  * Kept the temporary values of the runtime calls in the entry block, so that the GC instructions, the `call_indirect` and `call_ref` fallbacks, and the `i8x16.swizzle` fallback in a loop no longer exhaust the native stack in the AOT and JIT modes. (#5379)
* [Component Model]
  * Grew the component index space on the exports to match the validator. (#5256)
* [WASI]
  * Copied the whole IPv6 address in `sock_connect` on Windows, which copied only the first 4 bytes. (#4860)
  * Enforced the read-only preopen rights, and attenuated the rights of the child descriptors to the ones that their parent can pass on. (#5340)
  * Validated the guest output buffer bounds of `sock_getaddrinfo` before writing the resolver results. (#5344)
  * Skipped `epoll_wait` in `poll_oneoff` on Linux when no event is subscribed. (#5364)
  * Corrected the `poll_oneoff` timeouts and the `select` error handling on Windows. (#5365)
  * Mapped the Windows socket and `getaddrinfo` errors to the matching WASI error codes, so that the refused, reset, and timed-out connections are no longer reported as `ENOSYS`, and read a zero `SO_ERROR` as success. (#5373, #5392)
* [WASI-NN]
  * Validated the metadata of the GGML and BitNet backends, and rejected the values which overflow the fixed-size buffers or make llama.cpp throw or abort, such as `tensor-split`, `batch-size`, `ubatch-size`, `n-cpu-moe`, `cache-type-k`, `cache-type-v`, `pooling-type`, `mirostat`, `threads`, and `threads-batch`. (#4916, #5356)
  * Applied the metadata atomically in the GGML and BitNet backends, so that a rejected option rolls back the whole metadata object. (#4916, #5356)
  * Applied the `embd-normalize` metadata in the GGML and BitNet backends, and the load-time `threads-batch` metadata in the GGML backend, which had no effect before. (#4916, #5356)
  * Rebuilt the MoE tensor overrides of the GGML backend on every metadata pass, so that the later `cpu-moe` and `n-cpu-moe` changes take effect. (#5356)
  * Preserved the other load-mode flag when only one of the legacy `use-mmap` and `use-mlock` metadata is updated in the GGML backend. (#5188)
  * Rejected the prompts which the tokenizer cannot decode with `InvalidArgument` in the GGML and BitNet backends, instead of terminating the process. (#4916)
  * Replaced the hardcoded output size of the RPC `get_output` and `get_output_single` with the guest buffer size, which is bounded to 16 MiB. (#5031)
  * Pinned the OpenVINO CPU inference precision to f32, so that the results no longer depend on the host CPU. (#5348)
* [Plugin]
  * Required OpenCV 5 for the `wasmedge_opencvmini` plug-in, and limited its CI and release builds to macOS arm64. (#5280)
* [Common]
  * Corrected the display strings and the comments in `enum.inc`. (#5241)
* [Misc]
  * Added the missing `PropComponent` in the driver fuzzer. (#5035)
  * Made the sources compile as C++20. (#5338)

CI:

* Moved the IWYU scan to LLVM 22 with IWYU 0.26. (#5335)
* Bumped lineguard to 0.2.0, and corrected its ignore patterns. (#5336)
* Upgraded the Debian static build to Bookworm. (#5333)
* Covered the system blake3 path in the Debian Testing job. (#5339)
* Gated the macOS test step on the matrix `tests` flag, so that the release builds without the tests no longer run `ctest`. (#5353)
* [dependabot]
  * ci(dependabot): bump github/codeql-action from 4.36.2 to 4.38.2 (#5127, #5130, #5155, #5156, #5190, #5193, #5219, #5220, #5249, #5251, #5273, #5274, #5289, #5291, #5307, #5308, #5321, #5322, #5351, #5352, #5367, #5369, #5384, #5385)
  * ci(dependabot): bump step-security/harden-runner from 2.19.4 to 2.21.1 (#5157, #5275, #5290, #5334)
  * ci(dependabot): bump cachix/install-nix-action from 31.10.6 to 31.11.1 (#5158, #5191, #5288)
  * ci(dependabot): bump dorny/paths-filter from 4.0.1 to 4.0.3 (#5129, #5272)
  * ci(dependabot): bump actions/labeler from 6.1.0 to 7.0.0 (#5154, #5221)
  * ci(dependabot): bump docker/login-action from 4.4.0 to 4.6.0 (#5217, #5247)
  * ci(dependabot): bump docker/setup-buildx-action from 4.2.0 to 4.3.0 (#5306)
  * ci(dependabot): bump actions/checkout from 7.0.0 to 7.0.1 (#5218)
  * ci(dependabot): bump actions/setup-python from 6.3.0 to 7.0.0 (#5192)
  * ci(dependabot): bump codecov/codecov-action from 7.0.0 to 7.1.1 (#5370)
  * ci(dependabot): bump vedantmgoyal9/winget-releaser from 7bd472b to a8fff44 (#5248, #5368)
  * ci(dependabot): bump the docker group with 3 updates (#5126, #5366)

Thank all the contributors who made this release possible!

Abdelrahman Emad, Anusha Murthy, Arthur Chan, Lia, Manar Elhabbal, Shen-Ta Hsieh(BestSteve), Yi-Ying He, hydai

If you want to build from source, please use WasmEdge-0.17.2-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.17.1 (2026-07-03)

Features:

* [CAPI]
  * feat(api): version C ABI symbols for the 0.16 -> 0.17 limit change (#4951)

Fixed issues:

* [Validator]
  * fix: reject non-funcref tables/refs in call_indirect and call_ref (#4920)
* [WASI]
  * fix(wasi): reject symlink targets that resolve outside the preopen root (#4938)
* [WASI-Logging]
  * fix(plugin/wasi-logging): keep the default logger alive across instances
* [Common]
  * fix(common): build against fmt 8 and spdlog without callback_sink
  * fix(common): extend formatter compat to fmt 6 and spdlog 1.5
  * fix(common): build against fmt 12.2 where uint128_fallback was renamed
  * fix(common): honor format specs and preserve Char fill width in fmt<8 uint128 formatter fallback
  * fix(common): guard `__has_include` probes and include `<utility>` for std::move

Refactored:

* [Common]
  * refactor(common): move WASMEDGE_FMT_CONST to a dedicated fmt compat header
  * refactor(common): unify ErrInfo fmt formatters on the FmtCtx template pattern

CI:

* feat(ci): add static-lib build workflow for macOS arm64 (#4948)
* fix(ci): brew trust for wasmedge/llvm (#5079)
* ci: ignore gcov negative-hit parse errors in coverage build (#5062)
* ci: add fuzzer build to Ubuntu CI matrix (#5036)
* ci: remove unused packages in fedora rawhide (#5069)
* ci(linter): bump clang-format from 20 to 22
* [dependabot]
  * ci(dependabot): bump codecov/codecov-action from 6.0.1 to 7.0.0 (#4943)
  * ci(dependabot): bump github/codeql-action from 4.36.1 to 4.36.2 (#4944)
  * ci(dependabot): bump step-security/harden-runner from 2.19.1 to 2.19.4 (#4890, #4899)
  * ci(dependabot): bump actions/checkout from 6.0.2 to 7.0.0 (#4925, #5042)
  * ci(dependabot): bump the docker group with 3 updates (#4898)
  * ci(dependabot): bump actions/cache from 5.0.5 to 6.1.0 (#5083, #5084, #5085)
  * ci(dependabot): bump actions/setup-python from 6.2.0 to 6.3.0 (#5082)
  * ci(dependabot): bump crazy-max/ghaction-chocolatey from 4.0.0 to 4.1.0 (#5081)

Misc:

* style: reformat int128.h and winapi.h with clang-format-22

Thank all the contributors who made this release possible!

Shen-Ta Hsieh(BestSteve), Yi-Ying He, dm4, hydai

If you want to build from source, please use WasmEdge-0.17.1-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.17.0 (2026-05-18)

Features:

* [Version]: Bump the version of the WasmEdge shared library.
  * Due to the breaking change of API, bump the `SOVERSION` to `0.1.1`.
  * Due to the breaking change of API, bump the plug-in `API_VERSION` to `5`.
* [Memory64]
  * feat: support wasm memory64 proposal in interpreter and AOT/JIT
  * feat(api): introduce limit context to replace limit struct
* [CAPI]
  * feat(api): add registerModule with alias name across API layers
* [Component Model]
  * feat(loader): complete the loader implementation of canonical
  * feat(validator): implement ComponentName parsing and validation with full spec coverage
  * feat(component,validator): validate component value types, func types, and type imports
  * feat(component,validator): populate instance exports and support alias-export chains
  * feat(component,validator): export ascription sort-kind subtype check
  * feat(component,loader): align functype binary grammar with current spec
  * feat(component,loader): support i64 resource rep under memory64 proposal
  * feat(component,validator): validate declaration types in component model (#4797)
  * feat(component,validator): reject duplicate names on instance exprs (#4811)
  * feat(component,validator): validate canonical built-ins (#4842)
* [WASI-NN]
  * feat(wasi-nn,piper): update the WASI-NN Piper plugin due to upstream changes (#4443)
  * feat(wasi-nn,ggml): support HIP backend for llama.cpp (#4552)
  * feat(wasi-nn,ggml): upgrade llama.cpp version to b8757
  * feat(wasi-nn,ggml): redirect multi model log (#4801)
* [Tools]
  * feat(cli): add CLI option to control logging level (#4525)
  * feat(loader,vm): gate AOT/JIT behaviour on RunMode and tighten dlopen scope
* [Misc]
  * feat(hash): upgrade rapidhash to v3 Nano variant (#4734)
  * feat(android): remove gradle-wrapper.jar and bootstrap wrapper (#4505)
  * feat(android): move app from utils to examples (#4499)
  * feat(docker): add libpiper to plugin-deps image

Fixed issues:

* [CAPI]
  * fix(api): add noexcept to all C API functions
  * fix(api): add exception handlers at C API boundary
  * fix(api): guard WasmEdge_StringCopy against null Buf (#4686)
  * fix(api): typo and grammar error in WasmEdge C API docs (#4763)
  * fix(api): correct parameter order of VM RegisterModuleFromImportWithAlias
  * fix(api): handle null paths in C APIs (#4835)
* [Component Model]
  * fix(component): use ValVariant for argument types in ToolOnComponent (#4704, #4716)
  * fix(component,loader): missed set data in loading core deftype
  * fix(component,validator): enforce lowercase package name per spec PR #630
  * fix(component,validator): route core module externdesc and stop export double-count
  * fix(component): pass correct alignment to realloc in canonical lifting (#4730)
* [Validator]
  * fix(validator): wrong jump end offset of try_table
  * fix(validator): handle unreachable type in ref.test/ref.cast validation (#4669)
  * fix(validator): use matchType for active element segment reftype (#4814)
* [Loader]
  * fix(loader): handle try_table catch flag syntax (#4676)
  * fix(loader,component): support component inline export names and core tag sort in loader (#4745)
  * fix(loader): reject non-canonical multi-byte SLEB128 blocktype (#4817)
* [Executor]
  * fix(executor): move WaiterMap from Executor to MemoryInstance
  * fix(executor): preserve nullability for externalized refs in ref.test/ref.cast (#4679)
  * fix(executor): use memmove semantics for same-memory memory.copy (#4671)
  * fix(executor): preserve heap type when externalizing references (#4536)
  * fix(executor): synchronize HostFuncHandler callback invocation (#4508)
  * fix(executor): correct memory.init error log logic (#4582)
  * fix(executor): only memory address apply the uint64_t, the indices of memories still are uint32_t
  * fix(executor): ref type for uninit values in table (#4764)
  * fix(executor): normalize null ref types for locals and AOT (#4772)
  * fix(executor): prevent silent override of error code in registerModule() & registerComponent() (#4777)
  * fix(executor): reject insufficient argument count in component invoke
  * fix(executor): correct WASI socket v2 fallback matching (#4832)
  * fix(executor): preserve exnref payload across throw_ref
* [Runtime]
  * fix(runtime): use unique_lock in StoreManager::reset() to prevent data race (#4771)
* [AOT]
  * fix(llvm): serialize LLD linker invocations with mutex
  * fix(compiler): error on LLVM-22 (#4696)
  * fix(aot): align the NaN propagation order in {f32x4,f64x2}.max/min with the interpreter mode (#4522)
* [Tools]
  * fix(cli): handle invalid numeric arguments gracefully (#4602)
  * fix(tools): handle exported function not found case in reactor mode (#4647)
  * fix(tools): default logging level not passing (#4765)
  * fix(po): reject numeric option values with trailing garbage
  * fix(cli): reject insufficient arguments for invoked function
* [WASI]
  * fix(wasi): resolve 100% CPU usage on macOS due to clock mismatch (#4470)
  * fix(wasi): return ERRNO BADF error when try to sync a directory (#4572)
  * fix(wasi): refactor Poller context handling to use pointer instead of wrapper (#4509)
  * fix(wasi): initialize Filestat to silence MSVC C4701 warning (#4852)
* [WASI-NN]
  * fix(wasi-nn,bitnet): out-of-bounds array access in unload() function (#4531)
  * fix(wasi-nn): disable shallow clone for BitNet dependency (#4638)
  * fix(wasi-nn): install espeak-ng-data for Piper backend tests in CI (#4634)
* [Plugin]
  * fix(plugin,process): correct timeout unit conversion (#4678)
  * fix(plugin,ffmpeg): clamp guest-provided lengths when copying FFmpeg C strings (#4478)
  * fix(plugin,zlib): standardize missing memory instance handling (#4506)
  * fix(plugin,ffmpeg): remove duplicate directory creation check (#4484)
* [Docker]
  * fix(docker): build libpiper statically (#4565)
  * fix(docker): build libpiper statically in install script (#4535)
  * fix(docker): manually link espeak-ng and ucd static libs for Piper backend (#4622)
* [Examples]
  * fix(example): update PluginDescriptor in getstring example (#4798)
* [Misc]
  * fix(common): correct uint128 output for fmt on Windows
  * fix(common): remove invalid specialization for uint128 (#4796)
  * fix(misc): resolve warnings on Windows clang-cl
  * fix(typo): some typo in comments (#4810)

Tests:

* test(spec): add thread and wait command support in spec tests
* test: add C-API boundary test for empty strings
* test(spec): combine component model spec tests into core spec test infrastructure
* test: support component-model spec test
* test(spec): update spec test suite to 2026/03/01
* test: apply the spec tests for memory64 proposal
* test: add component model fuzz testing (#4657)
* test(component,validator): split component tests and add type validation tests
* test(component,validator): add regression tests for validator fixes
* test(component): enable func spec test and drop wrong-order entry
* fix(test): split poll socket tests to isolate flaky cycle 2 (#4747)
* fix(test): disable LTO in tensorflow plugin tests of manylinux (#4766)
* test(component): fix GCC -Wdangling-reference and gate Clang-only flags (#4813)
* test: cover RunMode behaviours and opt JIT/AOT spec tests into explicit modes
* test(executor): regression tests for exnref payload preservation

Refactored:

* refactor(loader): trick for deducing the instruction class size
* refactor(runtime): adjust the boundary printing logic for error logging
* refactor(installer): handle shell login config by OS and distro (#4453)
* refactor(WASI-Crypto): deduplicate factory functions and OpenSSL BIO helpers (#4545)
* refactor(validator): introduce typed index spaces and fix section validation
* refactor(api): introduce RunMode and the --run-mode CLI flag
* refactor(component): move AST::Component::Canonical enums to enums.inc (#4875)

Misc:

* docs: explain why ErrCode does not support parameterized messages (#4666)
* docs(roadmap): update roadmap for Q1/2026 (#4583)
* docs: add WasmEdge mentorship policy (#4519)
* docs: update CONTRIBUTING and PR template for the basic checks (#4538)
* chore(AI): provide AGENTS.md for the AI co-working toolchains (#4521)
* chore: add mentorship policy into the issue template (#4520)
* chore: add missing gitvote update from previous maintainer onboarding (#4493)
* docs: create technical review document for WasmEdge
* docs: update the technical-review.md for the latest changes
* docs(roadmap): update roadmap for Q2/2026 (#4800)
* chore: fix comment grammar sweep (#4850)

CI:

* [dependabot]
  * ci(dependabot): bump github/codeql-action from 4.31.9 to 4.35.4
  * ci(dependabot): bump codecov/codecov-action from 5.5.2 to 6.0.0 (#4750)
  * ci(dependabot): bump actions/cache from 5.0.1 to 5.0.5
  * ci(dependabot): bump cachix/install-nix-action from 31.9.0 to 31.10.6
  * ci(dependabot): bump vedantmgoyal9/winget-releaser (#4721)
  * ci(dependabot): bump dorny/paths-filter from 3.0.2 to 4.0.1 (#4718)
  * ci(dependabot): bump actions/download-artifact from 8.0.0 to 8.0.1 (#4717)
  * ci(dependabot): bump step-security/harden-runner from 2.14.0 to 2.19.1
  * ci(dependabot): bump the docker group with 3 updates (#4697)
  * ci(dependabot): bump docker/login-action from 3.6.0 to 4.1.0 in the docker group (#4760)
  * ci(dependabot): bump docker/bake-action from 7.0.0 to 7.1.0 in the docker group (#4780)
  * ci(dependabot): bump the upload-and-download-artifact group with 2 updates (#4689)
  * ci(dependabot): bump actions/upload-artifact from 7.0.0 to 7.0.1
  * ci(dependabot): bump crazy-max/ghaction-chocolatey from 3.4.0 to 4.0.0 (#4652)
  * ci(dependabot): bump actions/setup-python from 6.1.0 to 6.2.0 (#4555)
  * ci(dependabot): bump actions/checkout from 6.0.1 to 6.0.2 (#4556)
  * ci(dependabot): bump actions/github-script from 8.0.0 to 9.0.0 (#4783)
  * ci(dependabot): bump actions/labeler from 6.0.1 to 6.1.0 (#4869)
  * ci(dependabot): bump GuillaumeFalourd/setup-windows10-sdk-action from 2.4 to 2.5 (#4868)
* [Runner]
  * ci(riscv): enable RISC-V cross-compilation CI (#4542)
  * ci: guard reusable workflows and jobs to avoid empty matrix jobs (#4668)
  * ci: optimize s390x workflow with apt cache and Ninja (#4645)
  * ci: cache homebrew deps, lld (#4600)
  * ci(windows): cache LLVM and remove redundant CMake configure for WASI-NN GGML (#4580)
  * ci: fix Windows GGML performance by forcing Release build (#4578)
  * ci: bump lineguard to 0.1.7 (#4627)
  * ci: symbol exposure checking
  * ci: update labeler.yml for some new categories (#4584)
  * refactor(ci): optimize workflows (#4544)
  * fix(ci): cache lld pre-built on macOS workflow (#4753)
  * fix(ci): new content for wasi-testsuite (#4751)
  * fix(ci): update SOVERSION for openwrt build (#4792)
  * fix(ci): bump Fedora IWYU toolchain to llvm19 + IWYU 0.23 (#4827)
  * fix(ci): backward support for old tap in older brew LLVM version (#4845)

Thank all the contributors who made this release possible!

Abdelrahman Emad, alabulei1, Asish Kumar, Asmit Kumar Rai, Barry, Digo, Divyansh Khatri, Han-Wen Tsao, harukiki97, hydai, Kajal Jotwani, Karan Lokchandani, Khushi-Singh, LuaLighter, Lîm Tsú-thuàn, Meet Jain, Mrinal Chaturvedi, Parship Chowdhury, Piyush Kumar, Pranjal Kole, Samarth Jain, SANCHIT KUMAR, Sankalp Jha, Shen-Ta Hsieh(BestSteve), Siddhartha Mondal, Sourav Kumar, SriramB, Tushar Gupta, Vikas_pal8923, Vishal Malyan, Wang-Yang Li, Yi Liu, Yi-Ying He

If you want to build from source, please use WasmEdge-0.17.0-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.16.4 (2026-06-12)

This is the bug fix for the 0.16.x versions.

Fixed issues:

* fix: reject non-funcref tables/refs in call_indirect and call_ref (#4920)
* fix(wasi): reject symlink targets that resolve outside the preopen root (#4938)

CI:

* Bumped CI dependencies

Thank all the contributors who made this release possible!

Shen-Ta Hsieh(BestSteve), Yi-Ying He

If you want to build from source, please use WasmEdge-0.16.4-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.16.3 (2026-05-04)

This is the bug fix for the 0.16.x versions.

Fixed issues:

* fix(validator): use matchType for active element segment reftype (#4814)
* fix(loader): reject non-canonical multi-byte SLEB128 blocktype (#4817)

CI:

* fix(ci): bump Fedora IWYU toolchain to llvm19 + IWYU 0.23 (#4827)
* Bumped CI dependencies

Thank all the contributors who made this release possible!

harukiki97, hydai, Yi-Ying He

If you want to build from source, please use WasmEdge-0.16.3-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.16.2 (2026-04-14)

This is the hot fix for 0.16.x versions.

Fixed issues:

* fix: refactor Poller context handling to use pointer instead of wrapper (#4509)
* fix(validator): wrong jump end offset of try_table
* fix(api): guard WasmEdge_StringCopy against null Buf (#4686)
* fix(cli): handle invalid numeric arguments gracefully (#4602)
* fix(compiler): error on LLVM-22 (#4696)
* fix(executor): ref type for uninit values in table (#4764)
* fix(executor): normalize null ref types for locals and AOT (#4772)
* fix(test): disable LTO in tensorflow plugin tests of manylinux (#4766)
* fix(test): split poll socket tests to isolate flaky cycle 2 (#4747)

Tests:

* test: add C-API boundary test for empty strings

CI:

* fix(ci): fix riscv CI fail
* fix(ci): dependency installation on riscv (#4722)
* fix(ci): cache lld pre-built on macOS workflow (#4753)
* fix(ci): new content for wasi-testsuite (#4751)
* refactor(ci): optimize workflows (#4544)
* Bumped CI dependencies

Thank all the contributors who made this release possible!

Divyansh Khatri, Karan Lokchandani, Meet Jain, SANCHIT KUMAR, SriramB, Vishal Malyan, Wang-Yang Li, Yi-Ying He, hydai, piyush kumar

If you want to build from source, please use WasmEdge-0.16.2-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.16.1 (2026-01-06)

This is the hot fix for 0.16.x versions.

* fix(tools): revert the proposal disable options
* fix(tools): wrong option name for threads proposal
* test(example): update mandelbrot-set-in-threads example
* ci: use macos-15-intel as the ci runner, instead of macos-14-large (#4476)

Thank all the contributors who made this release possible!

Yi-Ying He, hydai

If you want to build from source, please use WasmEdge-0.16.1-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.16.0 (2025-12-31)

Features:

* [Installer]
  * feat(installer,v2): add version-aware manylinux support for 0.15.0+
  * feat(installer,v2): support WasmEdge 0.15.0 tarball structure
* [CAPI]
  * feat(api): allow redirect of stdin, stdout, and stderr in C SDK (#4207)
  * feat(api): refactor the api header file (#4409)
  * feat(api): new api for setting wasm standard in config
* [WASI]
  * feat(wasi): export wasi module to calling frame
  * feat(wasi): don't handle append flag ourself
* [WASI-NN]
  * feat(wasi-nn): bump llama.cpp b7090
  * feat(wasi-nn): bump wasi-nn plugin to 0.1.34
  * feat(wasi-nn): support gpt-oss (#4300)
  * feat(wasi-nn): remove llama_context_default_params, use default common_params value
  * feat(wasi-nn,bitnet): add BitNet backend support (#4253)
  * feat(wasi-nn,ggml): support MiniCPM-V4.5 (#4336)
  * feat(wasi-nn,MLX): support whisper for MLX backend (#4322)
  * feat(wasi-nn,ggml): adjust seed type (#4407)
  * feat(wasi-nn): provide WASMEDGE_FORCE_DOWNLOAD_SIMDJSON to avoid using system simdjson
  * fix(WASI-NN/MLX): change loadBytesFromFile ifstream
  * refactor(WASI-NN/GGML): parse metadata (#4370)
  * refactor(WASI-NN/GGML): refactor function structure (#4383)
* [Plugin]
  * feat(plugin): add WasmEdgeIOstream API (#4197)
  * feat(plugin): bump the dependencies of wasmedge-ffmpeg, ffmpeg to 7.1 (#4327)
* [AOT]
  * feat(aot): add support for llvm 21 (#4361)
* [Tools]
  * feat(tools): tool options for wasm 3.0

Fixed issues:

* [Installer]
  * fix(installer): v1: fix the incompatible issues for v0.15.0 (#4298)
  * fix(installer): unified the download link of the ggml plugin
* [ComponentModel]
  * fix(validator): correct core module handling (#4295)
  * refactor(runtime,executor): implement the import manager to correct the isolation if import scope in nested components
  * refactor(ast): move the component value type structure to common
  * refactor(ast): make the component function type better use
  * refactor(common): separate the wasm and component values
  * refactor(validator): refine the nested component entry
  * refactor(executor): simplify the component function execution
* [AOT]
  * fix(llvm): ignore contents of virtual sections
  * fix(llvm): fill correct null reference value
  * fix(compiler): report error for implemented instructions
  * fix(compiler): lost filtering out the exception handling instructions in aot (#4416)
* [Validator]
  * fix(common, validator): add the missing `noexn` heap type
  * fix(loader, validator): fix for some memory64 tests
  * fix(validator): lost getting top type of exnref (#4415)
  * fix(validator): refine the logic of validating subtype depth
* [Executor]
  * fix(executor): check iterator is valid before using
  * fix(runtime): refine the overflow detection when wrapping memory instance
* [Tools]
  * fix(tools): output funcref and externref (#4324)
  * fix(cli): print signed value instead of unsigned (#4417)
* [WASI]
  * fix: export initWithFds
  * fix: handle windows end of line
  * fix: added alignment checks in WASI host functions
* [WASI-NN]
  * fix(WASI-NN,ggml): fix compiler warning on windows
  * fix(WASI-NN,ggml): fixed embedding issue (#4350)
  * fix(WASI-NN): use binary mode for binary file
  * fix(WASI-NN,ggml): keep size_t for the type match on macOS (#4437)
  * fix(WASI-NN,ggml): moving the function definitions to prevent macos linker issue (#4463)

Tests:

* test: fix ubsan warnings (#4341)
* test: fix code to apply wasm 3.0 and new commands in spec tests
* test(wasi): added tests for WASI host function alignment validation
* test(component): ignore component validator tests until implementation ready

Misc:

* chore: nomination of HanWen Tsao as WasmEdge Maintainer (#4402)
* docs(roadmap): update roadmap for Q4/2025
* docs(README): fix broken introduction and blog links (#4452)
* feat: support WasmEdge on the s390x platform (#4251)
* feat: remove the legacy exception-handling proposal contents due to wasm 3.0 released
* feat(common): default turn on wasm 3.0

CI:

* [dependabot]
  * ci(dependabot): bump the upload-and-download-artifact group with 2 updates
  * ci(dependabot): bump step-security/harden-runner from 2.13.0 to 2.14.0
  * ci(dependabot): bump actions/setup-python from 5.6.0 to 6.1.0
  * ci(dependabot): bump actions/github-script from 7.0.1 to 8.0.0
  * ci(dependabot): bump actions/labeler from 5.0.0 to 6.0.1
  * ci(dependabot): bump codecov/codecov-action from 5.4.3 to 5.5.2
  * ci(dependabot): bump docker/bake-action from 6.8.0 to 6.10.0 in the docker group
  * ci(dependabot): bump docker/login-action from 3.4.0 to 3.6.0 in the docker group
  * ci(dependabot): bump docker/setup-buildx-action from 3.11.1 to 3.12.0 in the docker group
  * ci(dependabot): bump actions/checkout from 4.2.2 to 6.0.1
  * ci(dependabot): bump github/codeql-action from 3.29.3 to 4.31.9
  * ci(dependabot): bump actions/cache from 4.2.3 to 5.0.1
  * ci(dependabot): bump cachix/install-nix-action from 31.5.1 to 31.9.0
  * ci(dependabot): bump actions/download-artifact from 4.3.0 to 5.0.0 in the upload-and-download-artifact group
* [Runner]
  * ci(commitlint): set header-max-length to warning level due to Dependabot will create long commit header (#4314)
  * ci(commitlint): pinned the commitlint related packages
  * ci(brew): uninstall pre-installed cmake to avoid the conflict
  * ci(macos): don't install cmake due to the conflict inside macos runner image (#4363)
  * ci(macos): remove eval brew shellenv
  * ci(linter): use cargo install lineguard
  * ci(linter): pinned the codespell packages
  * ci(linter): remove trailing spaces and add missing newline at end of file
  * ci(installer): pinned the black==25.1.0
  * ci(WASI-NN/MLX): support cmake version
  * ci(runner): update macOS 13 runner to 14-large, due to deprecation
  * ci(runner): update python to 3.12 for wasi-testsuite
  * ci(runner): update adapter for wasi-testsuite
  * ci(runner): use windows-2025 instead of 2022 due to the EOL of win10
  * ci(runner): update winsdk version
  * ci(runner): use clang-cl for wasi-nn
  * ci(runner): update llvm-windows to 21.1.3
  * ci(runner): fix spdlog warnings
  * ci(runner): fix dependency for alpine-static and debian-static (#4460)
  * feat(docker): add standalone alpine-base image build pipeline (#4466)

Thank all the contributors who made this release possible!

Han-Wen Tsao, Karan Lokchandani, Khush Agrawal, Minimega12121, Sankalp Jha, Shen-Ta Hsieh(BestSteve), Vishruth Thimmaiah, Wang-Yang, Li, Yi, Yi-Ying He, cmd05, dm4, grorge, hydai

If you want to build from source, please use WasmEdge-0.16.0-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.15.1 (2026-01-08)

This is the hot fix for 0.15.x versions.

Fixed issues:

* feat(aot): add support for llvm 21
* [CVE-2025-69261] fix(runtime): overflow issue of getting memory over 32-bit offset

Thank all the contributors who made this release possible!

Shen-Ta Hsieh, Yi-Ying He

If you want to build from source, please use WasmEdge-0.15.1-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.15.0 (2025-08-04)

Features:

* [Compiler]
  * feat(compiler): gc proposal - support array instructions
  * feat(compiler): gc proposal - support br instructions
  * feat(compiler): gc proposal - support ref instructions
  * feat(compiler): gc proposal - support struct instructions
  * feat(compiler): support GC types in AOT compiler
  * refactor(compiler): refine the value load/store of allocated array
* [Component Model]
  * Update import name rule (spec changes)
  * Partial resource support
  * Support more WASM interface types
  * Validate instantiate imports and arguments (#4062)
  * Validate CoreInstance Section, Improve Context, add tests for nested components (#4077)
  * Add validation for sortidx (#4082)
  * refactor(ast,loader): unify the coding style of canonical in component model
  * refactor(ast): adjust the AST nodes for component model and add implementation comments
  * refactor(ast): rename the basic types of component model
  * refactor(loader,ast): adjust the AST nodes for component model (#4123)
  * refactor(loader): fix the error info and re-order the functions of component model loader
  * feat(component-model/validation): validate alias section (#4094)
* [Executor]
  * Save thread-local variables before executing the nested VM call (#3969)
  * Merge `prepare` and `SavedThreadLocal`
  * Re-order and lint the instructions. (#4040)
  * refactor(executor): move the packVal/unpackVal functions
  * refactor(executor): refine the logging codes
  * refactor(executor,compiler): reduce the redundant code between aot proxy and interpreter
  * fix(executor): add checks before dumpStackTrace (#4274)
  * refactor(runtime,executor): apply the new component AST structures in the instantiation phase
* [Runtime]
  * coredump: Implement WASM coredump feature when the trap occurs (#3860)
  * coredump: Fix type conversion issue (#3948)
  * feat(ast,runtime): apply some resource type and component hostfunc conversion
* [Installer]
  * v1: Show error message when it is triggered on Windows (#3925)
  * v1: Update the assets' URLs for the 0.13.5 and 0.14.0 ggmlbn (#3895)
  * v1: add plugin wasi\_nn-tensorflowlite for mac arm from 0.14.1 (#4122)
  * v2: Enhance the message for -c/--ggmlcuda (#3888)
  * v2: Provide a better output for the usage of the --version option (#3778)
  * v2: Update the assets' URLs for the 0.14.1 ggmlbn (#3891)
  * v2: Use 0.14.1 by default (#3848)
  * v2: Enhance the troubleshooting message (#3992)
* [LLVM] Support LLVM 19 (#3809)
* [Log]
  * Support all log levels in the API and add user callback support (#3789)
  * Allow unregistering the log callback function. (#3915)
* [Loader] Support more proposals in Serializer:
  * Add Exception Handling proposal (#3876)
  * Add tests for relaxed-SIMD instructions (#3800)
  * Add Function References Instructions and their tests (#3759)
  * Add GC proposal types and instructions with corresponding tests (#3821)
  * Add tests for Typed Function References proposal's types (#3748)
  * Add tests for composite and sub types (#3865)
  * Fix nested component load (#3938)
  * unify the coding style of EXPECTED\_TRY (#4136)
  * use error instead of info for error logging
* [Validator]
  * [Validator] Add detection of missing atomic instructions for memory alignment. (#3987)
  * [Validator] Non-imported global is valid in const expression validation with function-reference proposal.
  * [Validator] Fix the error code of call\_indirection instruction validation.
  * refactor(validator): re-design the validator structures and apply the new component model AST
  * refactor(ast,loader): re-design the ast structures in component model
* [Plugin] Image: Use `stb_image` to replace libpng and libjpeg.
  * Bump to f056911 (#4059)
  * chore(plugin): wasmedge-images: bump to stb\_image\_resize2 2.14 (#4141)
* [Plugin] Stable Diffusion:
  * Bump to dcf91 (#3950)
  * Add more tests (#3843)
  * Add option for enabling OpenMP (#3810)
  * Fix the build failure on macOS Metal
  * Fix reuse context segmentation fault (#3824)
  * Support clip\_g option
* [Plugin] New proposals: Implement wasi-poll poll-oneoff
* [Plugin] wasm\_bpf: Fix error of poisoned identifier
* [WASI-NN]
  * Add finalize\_execution\_context function  (#3917)
  * Bump plugin version to 0.1.20
  * Fix incorrect function dispatch. (#3979)
  * Refactor dependency CMake
  * Refactor the graph and context management mechanism for all backends.
  * Apply WASMEDGE\_WASI\_NN\_VERSION to the plugin's version (#4017)
  * Update tensor type index (#4069)
* [WASI-NN] Torch backend:
  * Update PyTorch version (#3818, #3901)
  * Support Torch AOTI
* [WASI-NN] llama.cpp backend:
  * Bump llama.cpp to b5896
  * Do not append SEP when getting embeddings
  * Fix accessing freed data after unload. (#3785)
  * Fix `fmt::format` error in embedding (#3779)
  * Fix reloading llama context
  * Reload llama context if embedding status changes
  * Support new vision models: Qwen2VL
  * Support new options: seed, split-mode, and warmup
  * Disable warmup by default to match previous behavior
  * Use the cached image embed instead to reduce costs (#3964)
  * Support text-to-speech
  * Add TTS speaker profile support (#4020)
  * Check the projection model before loading
  * use the new libmtmd for multimodal models (#4112)
  * clear the context before mtmd evaluation (#4143)
  * fix n\_ubatch assignment (#4163)
* [WASI-NN] whisper.cpp backend:
  * Fix the token timestamp option
  * Move the whisper.cpp linking out of the header.
  * Add more options: no-timestamp and audio-ctx (#3931)
  * Support Metal on macOS
  * Support CUDA on Linux
  * Fix the modified test file path
* [WASI-NN] mlx backend:
  * Support `mlx` backend for the WASI-NN plugin
  * support gemma3 for mlx plugin (#4085)
  * support quantized gemma3 model (#4099)
  * feat(WASI-NN/mlx): support tensor input (#4189)
* [WASI-NN] ChatTTS backend:
  * Fix GIL problem and do not call Py\_Finalize (#3940)
  * Update compute function to be compatible with v0.2.1
* [WASI-NN] piper backend:
  * Extend the json\_input functionality to allow setting various parameters at runtime (#3825)
  * Fix arguments for target linking and including in piper patch (#3798)
* [WASI-NN] openvino backend:
  * Update to 2025.0.0 (#4016)
  * Add openvino-genai support (#4034)
  * Add dependency installer for openvino-genai (#4032)
  * feat(wasi-nn/openvino): add device string retrieval and improve input tensor handling (#4199)
* [Debug] Add stack trace while an error occurred (#3967)
* [CAPI]
  * feat(c-api): add method to delete registered modules from VM (#4233)

Fixed issues:

* [Compiler] Use pointer to pointer of data of memory instance in execution context for passing into AOT mode. (#4052)
* [Loader] Fix the wrong default elem type.
* [Loader] Fix the error code and detection of malformed memory operation flags.
* [Loader] Fix the element segment format in wasm-1.0.
* [Loader] Sections in module should in ordered.
* [Loader] The multi-value checking should in validation phase.
* [LLVM] Check unsupported proposals in configure (#3981)
* [LLVM] Ignore C++17 deprecated warning in \<ciso646> header
* [LLVM] `LLVMX86_MMXTypeKind` moved in LLVM-20 (#4064)
* [LLVM] Correctness the bit cast of relaxed-simd instructions
* [WASI] win: Use `ReadFile/WriteFile` instead of `ReadFileEx/WriteFileEx` (#3870)
* [WASI-crypto] Fix: secretkey\_export on RSA with ENCODING\_PKCS8 (#3963)
* [VM] Support VM.getFunctionList for the component instance
* fix: add Python 3.9 setup for OpenWRT build dependencies (#4140)
* fix(executor): fix the copy of valtype in the ref\_test instructions
* fix(executor): pick the first nan value for min and max instructions
* fix(loader,validator,test): shared memory must-have-max case should be in validation phase.
* fix(validator): enforce subtyping depth limit during validation (#4134)
* fix(wasi\_nn): update input tensor shape and simplify model compilation (#4185)
* fix(CAPI): no longer include stdbool.h after C23 (#4225)
* fix(wasi-nn, ggml):  Empty generation returned if n\_predict is -1 or -2 (#4208)
* fix: the uninstaller can handle the .bash\_profile even if it is not a regular file. (#4261)
* ci(uninstaller): verify the symlink uninstallation (#4266)

Tests:

* [Component Model] Provide more CM tests for loading, validating, and executing phases
* [Plugin] wasmedge\_zlib: Fix `-Wformat-truncation` warning
* [Test] Fix the spec test tag to 0.15.0.
* [Test] Switch to the new spectest repo.
* test(spec): turn on the AOT/JIT tests for GC proposal
* feat(test): the trap cases should fit their wasm phase

Misc:

* [CMake] Set the minimum required version of CMake to 3.18
* [CMake] Link `libfmt` to the target in the static build (#3909)
* [CMake] Apply the WasmEdge component in the CPack. (#3690)
* [CMake] Add `zstd` for all platforms with LLVM 16+
* [CMake] Add option to disable cxx11-abi and turn off cxx11-abi on manylinux.
* [CMake] Link libfmt to the target in the static build (#3909)
* [CMake] Remove post-build copy for stable-diffusion
* [CMake] Enable Metal for stable-diffusion by default
* chore(cmake): false the shallow mode for stb\_image (#4153)
* chore(cmake): separate the version between wasi\_nn and wasi\_nn\_rpc
* chore(docker): bump the llvm from 12 to 18 on ubuntu 20.04
* docker(ubuntu): simplify image names for plugins (#4235)
* [Deps] Remove patch for fmt, add support for fmt version 9, fix #3782
* [Deps] Support fmt v11.1.2
* [Docs] Update supported version to 0.14.1 (#3913)
* [Docs] Update the GOVERNANCE, CONTRIBUTOR\_LADDER, and GOVERNANCE (#3927)
* [Docs] Rust 1.84 uses wasm32-wasip1 instead of wasm32-wasi (#3965)
* [Internal] Add fast string hash for speed
* [Misc] Add warning if the ABI may be incompatible
* [Misc] Use `string_view` literal suffix for spdlog functions
* [Misc] Add macro for returning `unexpected` error
* refactor(example): migrate zlib example to use WIT (#4124)
* feat(examples): wasi-cryptography-signature: add proper error handling (#4117)
* feat!: deprecate WasmEdge Java Binding (#4195)
* chore(lineguard): apply lineguard for all files (#4265)

CI:

* [CI] Add groups and prefixes for dependabot (#4007)
* [CI] Bump advanced-security/sbom-generator-action from 0.0.1 to 0.0.2 (#3970)
* [CI] Bump `clang-format` version from 15 to 18
* [CI] Bump docker/bake-action from 5 to 6 (#3971)
* [CI] Fix version for alpine static and debian static
* [CI] Windows: Disable progress bar when installing via choco
* [CI] Windows: Use the preinstalled CMake as a workaround
* [CI] Update for SD\_Metal being enabled by default
* [CI] Test WasmEdge (Core) on Ubuntu 20.04 (x86\_64) (#4050)
* [CI] dependabot: Bump uraimo/run-on-arch-action from 2 to 3 (#4042)
* [CI] dependabot: Bump cachix/install-nix-action from 30 to 31 (#4061)
* [CI] enable commitlint for all commits
* ci: add postfix to avoid naming conflicts when uploading the assets
* ci: reduce the name for a better log on workflows
* ci(IWYU): add patch to avoid fedora failure (#4146)
* ci(runner): use github hosted arm runner instead of ours
* ci(StepSecurity): apply the restrict token permissions (#4192)
* ci(StepSecurity): add step-security/harden-runner (#4190)
* ci(StepSecurity): apply pinned dependencies (#4187)
* ci(dependabot): bump github/codeql-action from 3.29.0 to 3.29.2 (#4250)
* ci: Add support for llvm19 on macos brew (#4013)
* ci: apply GITHUB TOKEN permission best practice
* ci: pinned to specific actions' SHA (#4229)
* ci(dependabot): bump actions/checkout from 3.6.0 to 4.2.2 (#4202)
* ci(dependabot): bump step-security/harden-runner from 2.12.1 to 2.12.2 (#4218)
* ci(dependabot): bump crazy-max/ghaction-chocolatey from 3.3.0 to 3.4.0 (#4200)
* ci(dependabot): bump cachix/install-nix-action from 31.4.0 to 31.4.1 (#4219)
* ci(commitlint): set body-max-line-length to warning level (#4222)
* ci(dependabot): bump docker/setup-buildx-action from 3.10.0 to 3.11.1 in the docker group (#4203)
* ci(sbom): migrate SBOM generation to REST API (#4196)
* [Linux] Deprecate all CI workflows related to the manylinux2014 image
* [nix] flake update and use LLVM 18 (#3839)
* [macOS] The minimum macOS version is set to macos-13
* [Misc] Fix build failure in Windows Server 2022 CI (#3899)
* feat: unified all installer CI workflows (#4201)
* ci(lineguard): add EOF newline check via lineguard to misc CI workflow (#4256)

Thank all the contributors who made this release possible!

0x名無し, abdelkoddous LHAJOUJI, alabulei1, dependabot[bot], Deveshi Dwivedi, dm4, Dmytrol, elhewaty, Fahd Ashour, fancebody, Gianpaolo Macario, grorge, Han-Wen Tsao, hydai, Jacob, junxiangMu, Karan Lokchandani, khongtrunght, kilavvy, LFsWang, Lîm Tsú-thuàn, Maxim Evtush, Michael Yuan, MileyFu, Oleg, omahs, operagxsasha, PeterD1524, Ruslan Tushov, Shen-Ta Hsieh, SHIGRAF SALIK, sridamul, Sridhar Sivakumar, StepSecurity Bot, Sylveon, Tenderyi, varunrmallya, vincent, Vladimir Cherkasov, Wang-Yang, Li, Yi, YiYing He

If you want to build from source, please use WasmEdge-0.15.0-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.14.1 (2024-09-16)

Features:

* Supported LLVM 17.0.6.
* Bumpped `spdlog` to `v1.13.0`.
* Bumpped `fmt` to `11.0.2`.
* Bumpped `simdjson` to `v3.10.0`.
* Bumpped `googletest` to `1.15.2`.
* [WASI-NN] ggml backend:
  * Bump llama.cpp to b3651.
  * Static link `libggml` and `libllama`.
  * Refined the CMake to support multiple backends of WASI-NN with ggml backend.
  * Supported compute single in RPC mode.
* [WASI-NN] Added support for whisper.cpp backend.
* [WASI-NN] Added support for piper backend.
* [WASI-NN] Added support for ChatTTS backend.
* [WASI-NN] Added support for Burn.rs backend.
  * Supported `squeezenet` and `whisper` models.
* [Plugin] Supported `wasmedge_stablediffusion` plug-in.
  * Enabled CUBLAS.
  * Enabled metal support on MacOS.
* [Plugin] Moved `wasi_logging` into built-in plug-in.
  * Instead of installing `wasi_logging` plug-in shared library, developers can find and get this plug-in after calling `WasmEdge_PluginLoadWithDefaultPaths()` API.
  * In the WasmEdge CLI tools, the built-in plug-ins will automatically be loaded.
* [Proposal] Initial support for instantiation phase of component model.
  * Due to the breaking change of API, bump the plug-in `API_VERSION` to `4`.
* [Proposal] Supported WASM Relaxed-SIMD proposal.
  * Added the `WasmEdge_Proposal_RelaxSIMD` for the configuration in WasmEdge C API.
  * Users can use the `--enable-relaxed-simd` to enable the proposal in `wasmedge` and `wasmedgec` tools.

Fixed issues:

* Fixed warnings on GCC-14.
* Fixed the `fmt` related header inclusion for error logging.
* Fixed WASI test error in Windows.
* Fixed version checking in source tarball.
* Fixed version detection issue when building from source.
* Fixed the visibility of internal symbols.
* [Loader] Fixed alignment checking in loading immediates for memory instructions.
* [Runtime] Fixed allocation issue when configured the limited memory page size.
* Used `fmt::format` instead of string stream in error logging.

Tests:

* Added WASI test suites on Windows.

Known issues:

* Universal WASM format failed on macOS platforms.
  * In the current status, the universal WASM format output of the AOT compiler with the `O1` or upper optimizations on MacOS platforms will cause a bus error during execution.
  * We are trying to fix this issue. For a working around, please use the `--optimize=0` to set the compiler optimization level to `O0` in `wasmedgec` CLI.

Thank all the contributors who made this release possible!

Biswapriyo Nath, Elmira, Faidon Liambotis, Fusaaaann, Han-Wen Tsao, Jun Zhang, Kefu Chai, Lîm Tsú-thuàn, Michael Morris, PeterD1524, Shen-Ta Hsieh, Shreyas Atre, Sylveon, Yi Huang, Yi-Ying He, alabulei1, dm4, grorge, hydai, junxiangMu, vincent

If you want to build from source, please use WasmEdge-0.14.1-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.14.0 (2024-05-22)

Breaking changes:

* [Version]: Bump the version of the WasmEdge shared library.
  * Due to the breaking change of API, bump the `SOVERSION` to `0.1.0`.
  * Due to the breaking change of API, bump the plug-in `API_VERSION` to `3`.
* [C API]: Changes for applying Typed Function References Proposal.
  * New `WasmEdge_ValType` structure for replacing `enum WasmEdge_ValType`.
    * Merge the `enum WasmEdge_ValType` and `enum WasmEdge_RefType` into the `enum WasmEdge_TypeCode`.
  * Refactored the error code. The error code number may different from previous versions.
    * Extend the error code to 2 bytes.
  * Updated the related APIs for using `enum WasmEdge_ValType` as parameters.
    * `WasmEdge_FunctionTypeCreate()`
    * `WasmEdge_FunctionTypeGetParameters()`
    * `WasmEdge_FunctionTypeGetReturns()`
    * `WasmEdge_TableTypeCreate()`
    * `WasmEdge_TableTypeGetRefType()`
    * `WasmEdge_GlobalTypeCreate()`
    * `WasmEdge_GlobalTypeGetValType()`
  * Removed `WasmEdge_ValueGenNullRef()` API.
  * Due to non-defaultable values after this proposal, the following APIs return the result instead of void.
    * `WasmEdge_GlobalInstanceSetValue()`
  * Introduced the `WasmEdge_Bytes` structure.
    * This structure is for packaging the `uint8_t` buffers. The old `FromBuffer` related APIs will be replaced by the corresponding APIs in the future versions.
    * `WasmEdge_CompilerCompileFromBytes()` API has the same function as `WasmEdge_CompilerCompileFromBuffer()` and will replace it in the future.
    * `WasmEdge_LoaderParseFromBytes()` API has the same function as `WasmEdge_LoaderParseFromBuffer()` and will replace it in the future.
    * `WasmEdge_VMRegisterModuleFromBytes()` API has the same function as `WasmEdge_VMRegisterModuleFromBuffer()` and will replace it in the future.
    * `WasmEdge_VMRunWasmFromBytes()` API has the same function as `WasmEdge_VMRunWasmFromBuffer()` and will replace it in the future.
    * `WasmEdge_VMAsyncRunWasmFromBytes()` API has the same function as `WasmEdge_VMAsyncRunWasmFromBuffer()` and will replace it in the future.
    * `WasmEdge_VMLoadWasmFromBytes()` API has the same function as `WasmEdge_VMLoadWasmFromBuffer()` and will replace it in the future.
  * New APIs for WASM Exception-Handling proposal.
    * Added the `WasmEdge_TagTypeContext` struct.
    * Added the `WasmEdge_TagInstanceContext` struct.
    * Added the `WasmEdge_TagTypeGetFunctionType()` API for retrieving the function type from a tag type.
    * Added the `WasmEdge_ImportTypeGetTagType()` API for retrieving the tag type from an import type.
    * Added the `WasmEdge_ExportTypeGetTagType()` API for retrieving the tag type from an export type.
    * Added the `WasmEdge_ModuleInstanceFindTag()` API for finding an exported tag instance from a module instance.
    * Added the `WasmEdge_ModuleInstanceListTagLength()` and `WasmEdge_ModuleInstanceListTag()` APIs for listing the exported tag instances of a module instance.
* Refactored the `OpCode` mechanism for speeding up and supporting WASM multi-bytes instruction OpCodes.

Features:

* Bumpped `spdlog` to `v1.13.0`.
* Bumpped `simdjson` to `v3.9.1`.
* [Proposal]: Apply new propoals.
  * Supported WASM Typed Function References proposal.
    * Added the `WasmEdge_Proposal_FunctionReferences` for the configuration in WasmEdge C API.
    * Users can use the `--enable-function-reference` to enable the proposal in `wasmedge` and `wasmedgec` tools.
  * Supported WASM GC proposal (interpreter only).
    * Added the `WasmEdge_Proposal_GC` for the configuration in WasmEdge C API.
    * Users can use the `--enable-gc` to enable the proposal in `wasmedge` and `wasmedgec` tools.
  * Supported WASM Exception-Handling proposal (interpreter only).
    * Added the `WasmEdge_Proposal_ExceptionHandling` for the configuration in WasmEdge C API.
    * Users can use the `--enable-exception-handling` to enable the proposal in `wasmedge` and `wasmedgec` tools.
    * This proposal supports old deprecated `try`, `catch`, and `catch_all` instructions, and will remove them in the future version.
  * Component Model proposal (experimental, loader phase only).
    * Added the `WasmEdge_Proposal_Component` for the configuration in WasmEdge C API.
    * Users can use the `--enable-component` to enable the proposal in `wasmedge` tool.
* [JIT]: Support LLVM JIT.
* [C API]: New C API for supporting the new proposals.
  * `WasmEdge_ValType` related APIs can help developers to generate or compare value types.
    * `WasmEdge_ValTypeGenI32()` (replacing `WasmEdge_ValType_I32`)
    * `WasmEdge_ValTypeGenI64()` (replacing `WasmEdge_ValType_I64`)
    * `WasmEdge_ValTypeGenF32()` (replacing `WasmEdge_ValType_F32`)
    * `WasmEdge_ValTypeGenF64()` (replacing `WasmEdge_ValType_F64`)
    * `WasmEdge_ValTypeGenV128()` (replacing `WasmEdge_ValType_V128`)
    * `WasmEdge_ValTypeGenFuncRef()` (replacing `WasmEdge_ValType_FuncRef`)
    * `WasmEdge_ValTypeGenExternRef()` (replacing `WasmEdge_ValType_ExternRef`)
    * `WasmEdge_ValTypeIsEqual()`
    * `WasmEdge_ValTypeIsI32()`
    * `WasmEdge_ValTypeIsI64()`
    * `WasmEdge_ValTypeIsF32()`
    * `WasmEdge_ValTypeIsF64()`
    * `WasmEdge_ValTypeIsV128()`
    * `WasmEdge_ValTypeIsFuncRef()`
    * `WasmEdge_ValTypeIsExternRef()`
    * `WasmEdge_ValTypeIsRef()`
    * `WasmEdge_ValTypeIsRefNull()`
  * `WasmEdge_Bytes` related APIs can help developers to control the buffers.
    * `WasmEdge_BytesCreate()`
    * `WasmEdge_BytesWrap()`
    * `WasmEdge_BytesDelete()`
  * `WasmEdge_TableInstanceCreateWithInit()` to create a table instance with non-defaultable elements with assigning the initial value.
* [Serializer]: Supported WASM module serialization (experimental).
  * This is the API-level feature. Developers can use the `WasmEdge_LoaderSerializeASTModule()` API to serialize a loaded WASM module into bytes.
* [Tools]: Print the plug-in versions when using the `--version` option.
* [Installer]: Enabled `ggml-blas` and `rustls` plugin supporting (#3032) (#3108).
* [WASI-NN] ggml backend:
  * Bump llama.cpp to b2963.
  * Support llama.cpp options:
    * `threads`: the thread number for inference.
    * `temp`: set temperature for inference.
    * `repeat-penalty`: set repeat penalty for inference.
    * `top-p`: set top-p for inference.
    * `grammar`: set grammar syntax for inference.
    * `main-gpu`: set the main GPU for inference.
    * `tensor-split`: set the tensor split for inference.
  * Add `enable-debug-log` option to show more debug information.
  * Default enable Metal on macOS.
  * Introduce `load_by_name_with_config()` to load model with metadata.
  * Introduce single token inference by `compute_single`, `get_output_single`, and `fini_single`
  * Introduce `unload()` function to release the model.
  * Add some llama errors to WASI-NN.
    * `EndOfSequence`: returned when encounter `<EOS>` token on single token inferece.
    * `ContextFull`: returned when the context is full.
    * `PromptTooLong`: returned when the input size is too large.
    * `ModelNotFound`: returned when the model is not found.
  * Support Llava and Gemma inference.
    * Add `mmproj` option to set the projection model.
    * Add `image` option to set the image.
  * Improve logging mechanism.
  * Show the version of `llama.cpp` in the metadata.
  * Support Phi-3-Mini model.
  * Support embedding generation.
  * Support Windows build.
* [Plugin] Initial support for `wasmedge_ffmpeg` plug-in.
* [Plugin] Updated `wasi-logging` plug-in for supporting logging into file.

Fixed issues:

* Fixed some API document in the API header.
* [Executor]: Minor fixes.
  * Fixed integer overflow on `memGrow` boundary check.
  * Refined the slice copy in table instances.
  * Cleaned the unused bits of WASM return values to avoid security issues.
* [WASI]: Minor fixes.
  * Fixed the function signature matching for WASI imports when backwarding supporting older version. (#3073)
  * Fixed large timestamp causing overflow (#3106).
  * Handle HUP only events.
  * Checking same file descriptor for `fd_renumber` (#3040).
  * Fixed `path_unlink_file` for trailing slash path.
  * Fixed `path_readlink` for not following symbolic link issue.
  * Fixed `path_open` for checking `O_TRUNC` rights.
  * Fixed `path_open` for removing path relative rights on file.
  * Fixed `fd_allocate` return error value.
  * Checking `path_symlink` for creating a symlink to an absolute path.
  * Checking `fd_prestat_dir_name` buffer size.
  * Checking `filestat_set_times` for invalid flags.
  * Checking validation of file descriptor in `socket_accept` (#3041).
* Fixed duplicated loading of the same plug-in.
* Fixed option toggle for `wasmedge_process` plug-in.
* Fixed the plug-in searching path on Windows.

Tests:

* Updated the WASM spec tests to the date 2024/02/17.
* Updated the spec tests for the Exception Handling proposal.
* Added the spec tests for the Typed Function Reference proposal.
* Added the spec tests for the GC proposal.

Known issues:

* Universal WASM format failed on macOS platforms.
  * In the current status, the universal WASM format output of the AOT compiler with the `O1` or upper optimizations on MacOS platforms will cause a bus error during execution.
  * We are trying to fix this issue. For a working around, please use the `--optimize=0` to set the compiler optimization level to `O0` in `wasmedgec` CLI.

Thank all the contributors who made this release possible!

Abhinandan Udupa, Akihiro Suda, Charlie chan, Dhruv Jain, Draco, Harry Chiang, Hrushikesh, Ikko Eltociear Ashimine, Khagan (Khan) Karimov, LFsWang, LO, CHIN-HAO, Little Willy, Lîm Tsú-thuàn, Meenu Yadav, Omkar Acharekar, Saiyam Pathak, Sarrah Bastawala, Shen-Ta Hsieh, Shreyas Atre, Sylveon, Yage Hu, Yi Huang, Yi-Ying He, alabulei1, am009, dm4, hetvishastri, hugo-syn, hydai, redismongo, richzw, tannal, vincent, zhumeme

If you want to build from source, please use WasmEdge-0.14.0-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.13.5 (2023-11-03)

Features:

* [Component] share loading entry for component and module (#2945)
  * Initial support for the component model proposal.
  * This PR allows WasmEdge to recognize the component and module format.
* [WASI-NN] ggml backend:
  * Provide options for enabling OpenBLAS, Metal, and cuBLAS.
  * Bump llama.cpp to b1383
  * Build thirdparty/ggml only when the ggml backend is enabled.
  * Enable the ggml plugin on the macOS platform.
  * Introduce `AUTO` detection. Wasm application will no longer need to specify the hardware spec (e.g., CPU or GPU). It will auto-detect by the runtime.
  * Unified the preload options with case-insensitive matching
  * Introduce `metadata` for setting the ggml options.
    * The following options are supported:
      * `enable-log`: `true` to enable logging. (default: `false`)
      * `stream-stdout`: `true` to print the inferred tokens in the streaming mode to standard output. (default: `false`)
      * `ctx-size`: Set the context size the same as the `--ctx-size` parameter in llama.cpp. (default: `512`)
      * `n-predict`: Set the number of tokens to predict, the same as the `--n-predict` parameter in llama.cpp. (default: `512`)
      * `n-gpu-layers`: Set the number of layers to store in VRAM, the same as the `--n-gpu-layers` parameter in llama.cpp. (default: `0`)
      * `reverse-prompt`: Set the token pattern at which you want to halt the generation. Similar to the `--reverse-prompt` parameter in llama.cpp. (default: `""`)
      * `batch-size`: Set the number of batch sizes for prompt processing, the same as the `--batch-size` parameter in llama.cpp. (default: `512`)
  * Notice: Because of the limitation of the WASI-NN proposal, there is no way to set the metadata during the loading process. The current workaround will re-load the model when `n_gpu_layers` is set to a non-zero value.
  * Installer: Support WASI-NN ggml plugin on both macOS Intel model (CPU only) and macOS Apple Silicon model. (#2882)
* [Java Bindings] provide platform-specific jni and jar for Java bindings (#2980)
* [C API]:
  * Provide getData API for FunctionInstance (#2937)
  * Add the API to set WASI-NN preloads. (#2827)
* [Plugin]:
  * [zlib]:
    * initial support of the zlib plugin (#2562)
    * With a simple building guide and basic working examples
* [MSVC] Support MSVC for building WasmEdge
* [AOT] Support LLVM 17

Fixed issues:

* [Installer]: Double quote the strings to prevent splitting in env file (#2994)
* [AOT]:
  * Validate AOT section header fields
  * Add invariant attribute for memory and global pointer
* [C API]:
  * Fix the wrong logic of getting types from exports.
* [Example] Fix get-string with the latest C++ internal getSpan API. Fixes #2887 (#2929)
* [CI] install llvm@16 to fix macOS build (#2878)

Misc:

* [Example] Update wit-bindgen version from 0.7.0 to 0.11.0 (#2770)

Thank all the contributors who made this release possible!

dm4, hydai, Lîm Tsú-thuàn, Meenu Yadav, michael1017, proohit, Saikat Dey, Shen-Ta Hsieh, Shreyas Atre, Wang Jikai, Wck-iipi, YiYing He

If you want to build from source, please use WasmEdge-0.13.5-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.13.4 (2023-09-05)

Features:

* [C API] Provide API for registering the Pre- and Post- host functions
  * Pre host function will be triggered before calling every host function
  * Post host function will be triggered after calling every host function
* [CI] Update llvm-windows from 13.0.3 to 16.0.6
  * WasmEdge supports multiple LLVM version, users can choose whatever they want.
  * This change is for CI.
* [CI] build alpine static libraries (#2699)
  * This provides pre-built static libraries using musl-libc on alpine.
* [Plugin] add wasmedge\_rustls\_plugin (#2762)
* [Plugin] implement opencvmini `rectangle` and `cvtColor` (#2705)
* [Test] Migrating spec test from RapidJSON to SIMDJSON (#2659)
* [WASI Socket] AF\_UNIX Support (#2216)
  * This is disable by default.
  * How to enable this feature:
    * CLI: Use `--allow-af-unix`.
    * C API: Use `WasmEdge\_ConfigureSetAllowAFUNIX`.
* [WASI-NN] Add ggml backend for llama (#2763)
  * Integrate llama.cpp as a new WASI-NN backend.
* [WASI-NN] Add load\_by\_name implementation into wasi-nn plugin (#2742)
  * Support named\_model feature.
* [WASI-NN] Added support for Tuple Type Output Tensors in Pytorch Backend (#2564)

Fixed issues:

* [AOT] Fix fallback case of `compileVectorExtAddPairwise`. (#2736)
* [AOT] Fix the neontbl1 codegen error on macOS (#2738)
* [Runtime] fix memory.init oob. issue #2743  (#2758)
* [Runtime] fix table.init oob. issue #2744 (#2756)
* [System] Remove "inline" from Fault::emitFault (#2695) (#2720)
* [Test] Use std::filesystem::u8path instead of a `const char*` Path (#2706)
* [Utils] Installer: Fix checking of shell paths (#2752)
* [Utils] Installer: Formatting and Better source message (#2721)
* [WASI] Avoid undefined function `FindHolderBase::reset`
* [WASI] itimerspec with 0 timeout will disarm timer, +1 to workaround (#2730)

Thank all the contributors that made this release possible!

Adithya Krishna, Divyanshu Gupta, Faidon Liambotis, Jorge Prendes, LFsWang, Lev Veyde, Lîm Tsú-thuàn, Sarrah Bastawala, Shen-Ta Hsieh, Shreyas Atre, Vedant R. Nimje, Yi-Ying He, alabulei1, am009, dm4, erxiaozhou, hydai, vincent, zzz

If you want to build from source, please use WasmEdge-0.13.4-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.13.3 (2023-07-25)

This is a bugfix release.

Features:

* [CMake] Add a flag to disable libtinfo (#2676)
* [Plugin] Implement OpenCV-mini (#2648)
* [CI] Build wasmedge on Nix (#2674)

Fixed issues:

* WASI Socket: Remove unused fds before closing them. (#2675), part of #2662

Known issues:

* Universal WASM format failed on macOS platforms.
  * In the current status, the universal WASM format output of the AOT compiler with the `O1` or upper optimizations on MacOS platforms will cause a bus error during execution.
  * We are trying to fix this issue. For a working around, please use the `--optimize=0` to set the compiler optimization level to `O0` in `wasmedgec` CLI.
* WasmEdge CLI failed on Windows 10 issue.
  * Please refer to [here for the workaround](https://github.com/WasmEdge/WasmEdge/issues/1559) if the `msvcp140.dll is missing` occurs.

Thank all the contributors that made this release possible!

Lîm Tsú-thuàn, Tricster, Tyler Rockwood

If you want to build from source, please use WasmEdge-0.13.3-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.13.2 (2023-07-21)

This is a bugfix release.

Features:

* Provide static library on `x86_64` and `aarch64` Linux (#2666)
* Provide `wasm_bpf` plugins in the release assets (#2610)
* WASI-NN: Updating install script for OpenVino 2023.0.0 version (#2636)
* Installer: Add new tags support for wasmedge-tensorflow (#2608)
* Fuss: Use own implement of `BoyerMooreHorspoolSearcher` (#2657)

Fixed issues:

* WASI Socket: Fix blocking when multiple requests have the same fds. (#2662)
* Utils: devtoolset-11 is not available on manylinux2014 aarch64, downgrade to devtoolset-10 (#2663)

Known issues:

* Universal WASM format failed on macOS platforms.
  * In the current status, the universal WASM format output of the AOT compiler with the `O1` or upper optimizations on MacOS platforms will cause a bus error during execution.
  * We are trying to fix this issue. For a working around, please use the `--optimize=0` to set the compiler optimization level to `O0` in `wasmedgec` CLI.
* WasmEdge CLI failed on Windows 10 issue.
  * Please refer to [here for the workaround](https://github.com/WasmEdge/WasmEdge/issues/1559) if the `msvcp140.dll is missing` occurs.

Thank all the contributors that made this release possible!

Divyanshu Gupta, Faidon Liambotis, hydai, Jorge Prendes, Officeyutong, Shen-Ta Hsieh, Shreyas Atre, Tricster, YiYing He

If you want to build from source, please use WasmEdge-0.13.2-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.13.1 (2023-07-06)

This is a bugfix release.

Fixed issues:

* Rollback the WasmEdge WASI Socket behavior of V1 functions.
  * Related functions: `getlocaladdr`, and `getpeeraddr`
  * Reason:
    * The address type should be INET4(0) and INET6(1).
    * This regrasion is introduced in [#2557](https://github.com/WasmEdge/WasmEdge/pull/2557).
    * However, the original values of the previous version (< 0.13.0): INET4(4) and INET6(6).
    * To avoid this incompatible behavior, we choose to keep the old behavior.

Known issues:

* Universal WASM format failed on macOS platforms.
  * In the current status, the universal WASM format output of the AOT compiler with the `O1` or upper optimizations on MacOS platforms will cause a bus error during execution.
  * We are trying to fix this issue. For a working around, please use the `--optimize=0` to set the compiler optimization level to `O0` in `wasmedgec` CLI.
* WasmEdge CLI failed on Windows 10 issue.
  * Please refer to [here for the workaround](https://github.com/WasmEdge/WasmEdge/issues/1559) if the `msvcp140.dll is missing` occurs.

Thank all the contributors that made this release possible!

If you want to build from source, please use WasmEdge-0.13.1-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.13.0 (2023-06-30)

Features:

* Updated the WasmEdge shared library.
  * Due to the breaking change of API, bump the `SOVERSION` to `0.0.3`.
* Unified the `wasmedge` CLI tool.
  * Supported the subcommand `run` and `compile` for the `wasmedge` CLI.
  * Users now can use the command `wasmedge run [ARGS]` to drive the original `wasmedge` tool.
  * Users now can use the command `wasmedge compile [ARGS]` to drive the original `wasmedgec` AOT compiler tool.
* Made WasmEdge on `armv7l` great again.
* Bumpped `spdlog` to `v1.11.0`.
  * Refactored the logs to use the `fmt` for formatting.
* Bumpped `blake3` to `1.3.3`.
* Added the CMake option `WASMEDGE_ENABLE_UB_SANITIZER` to enable the undefined behavior sanitizer.
* Deprecated the `wasmedge_httpsreq` plug-in.
* Migrated the WasmEdge extensions into plug-ins.
  * Migrated the [WasmEdge-image](https://github.com/second-state/WasmEdge-image) into the `wasmedge_image` plug-in.
  * Migrated the [WasmEdge-tensorflow](https://github.com/second-state/WasmEdge-tensorflow) into the `wasmedge_tensorflow` and `wasmedge_tensorflowlite` plug-ins.
  * Supported `manylinux2014_x86_64`, `manylinux2014_aarch64`, `darwin_x86_64`, and `darwin_arm64` platforms for the above plug-ins.
* Introduced the `wasi_logging` plug-in.
* Added GPU support for WASI-NN PyTorch backend.
* New APIs for containing data into module instances when in creation.
  * Added the `WasmEdge_ModuleInstanceCreateWithData()` API for creating a module instance with data and its finalizer callback function pointer.
  * Added the `WasmEdge_ModuleInstanceGetHostData()` API for accessing the host data set into the module instance.
* Supported the async invocation with executor.
  * Added the `WasmEdge_ExecutorAsyncInvoke()` API for invoking a WASM function asynchronously.
* Added helper functions for Windows CLI.
  * Added the `WasmEdge_Driver_ArgvCreate()` and `WasmEdge_Driver_ArgvDelete()` APIs to convert UTF-16 arguments to UTF-8.
  * Added the `WasmEdge_Driver_SetConsoleOutputCPtoUTF8()` API to set the output code page to UTF-8.
* Added the unified tool API.
  * Added the `WasmEdge_Driver_UniTool()` API to trigger the WasmEdge CLI tool with command line arguments.

Fixed issues:

* Fixed the WasmEdge C API static library linking command for `llvm-ar-14`.
* Fixed the undefined behavior issues in Loader and Validator.
* Fixed the WASI issues.
  * Denied the absolute path accessing.
  * Opened directories with `__WASI_OFLAGS_DIRECTORY` flag.
  * Don't use `O_PATH` unless flag is exactly `__WASI_OFLAGS_DIRECTORY`.
  * Removed seeking rights on directories.
  * Fixed checking wrong rights in `path_open`.
  * Allowed renumbering and closing preopened `fd`.
  * Disallowed accessing parent directory through `..`.
  * Don't write null pointer at end of args/envs pointer array.
  * Don't write first entry when buffer size is zero.
  * Removed unused VFS objects.
  * Fixed the `fd_readdir`.
  * Corrected the readonly inheriting right.
* Fixed plug-in issues.
  * Fixed the error enumeration in WASI-NN.
  * Fixed the error messages of tensor type in WASI-NN Tensorflow-Lite backend.
  * Handled the model data ownership in WASI-NN Tensorflow-Lite backend.
  * Returned error with the following cases in WASI-Crypto, because OpenSSL 3.0 didn't implement context duplication for `aes-gcm` and `chacha20`.

Refactor:

* Moved the Windows API definitions to `include/system/winapi.h`.
* Dropped the `boost` dependency.
  * Replaced the `boost` endian detection by the macros.
  * Used the `std::boyer_moore_horspool_searcher` instead.
* Refactored the functions for accessing slides on memory instances.
* Moved the `WasmEdge::VM::Async` class to the `include/common` for supporting async invocation in executor.
* Refactored the WASI host functions.
  * Removed duplicate codes on `poll_oneoff` with `edge-trigger` configuration.
  * Refactored Poller interface for reusing the same objects.
  * Supported absolute time flags for `poll_oneoff` on MacOS.
  * Used static vector to speedup CI.
  * Refactored the internal APIs of wasi-socket.
* Refactored the WASI-NN plug-in source.
  * Refined the WASI-NN dependency linking in CMake.
  * Separated the source files for different backends.

Documentations:

* Moved and published the WasmEdge document to <https://wasmedge.org/docs/>.
* Removed all WASM binary files in the source tree.

Tests:

* Updated the WASM spec tests to the date 2023/05/11.
* Added the plug-in unit tests and CI for Linux and MacOS platforms.
* Added new test cases of `cxx20::expected`.

Known issues:

* Universal WASM format failed on macOS platforms.
  * In the current status, the universal WASM format output of the AOT compiler with the `O1` or upper optimizations on MacOS platforms will cause a bus error during execution.
  * We are trying to fix this issue. For a working around, please use the `--optimize=0` to set the compiler optimization level to `O0` in `wasmedgec` CLI.
* WasmEdge CLI failed on Windows 10 issue.
  * Please refer to [here for the workaround](https://github.com/WasmEdge/WasmEdge/issues/1559) if the `msvcp140.dll is missing` occurs.

Thank all the contributors that made this release possible!

Adithya Krishna, Chris O'Hara, Edward Chen, Louis Tu, Lîm Tsú-thuàn, Maurizio Pillitu, Officeyutong, Shen-Ta Hsieh, Shreyas Atre, Tricster, Tyler Rockwood, Xin Liu, YiYing He, Yu Xingzi, alabulei1, hydai, michael1017, vincent, yanghaku

If you want to build from source, please use WasmEdge-0.13.0-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.12.1 (2023-05-12)

This is a hotfix release.

Fixed issues:

* WASI:
  * fix rights of pre-open fd cannot write and fix read-only flag parse (#2458)
* WASI Socket:
  * Workaround: reduce the address family size for the old API
  * fix sock opt & add BINDTODEVICE (#2454)
* MacOS
  * Use OpenSSL 3.0 on MacOS when building the plugins.
  * Update the visibility of plugin functions.
  * Fix AOT Error on MacOS; fix #2427
    * Change enumerate attributes value to zero
    * Change import helper function to private linkage to hide symbols
    * Detect OS version
  * Fix building with statically linked LLVM-15 on MacOS.
  * cmake: quote WASMEDGE_LLVM_LINK_LIBS_NAME variable in order to fix arm64-osx AOT build (#2443)
* Windows:
  * Fix missing msvcp140.dll issue (#2455)
  * Revert #2455 temporarily. Use `CMAKE_MSVC_RUNTIME_LIBRARY` instead of `MSVC_RUNTIME_LIBRARY`.
* Rust Binding:
  * Introduce `fiber-for-wasmedge` (#2468). The Rust binding relies on fiber for some features. Because the runwasi project supports both wasmtime and wasmedge, the wasmtime-fiber with different versions will make the compilation complex. To avoid this, we forked wasmtime-fiber as fiber-for-wasmedge.
  * Add a second phase mechanism to load plugins after the VM has already been built. (#2469)
* Documents:
  * Fix the naming of the AOT wasm file.
  * Add wasmedgec use cases for a slim container.
  * Add the Kwasm document.
  * Fix HostFunction with data example (#2441)

Known issues:

* Universal WASM format failed on macOS platforms.
  * In the current status, the universal WASM format output of the AOT compiler with the `O1` or upper optimizations on MacOS platforms will cause a bus error during execution.
  * We are trying to fix this issue. For a working around, please use the `--optimize=0` to set the compiler optimization level to `O0` in `wasmedgec` CLI.
* WasmEdge CLI failed on Windows 10 issue.
  * Please refer to [here for the workaround](https://github.com/WasmEdge/WasmEdge/issues/1559) if the `msvcp140.dll is missing` occurs.

Thank all the contributors that made this release possible!

Leonid Pospelov, Shen-Ta Hsieh, Tyler Rockwood, Xin Liu, YiYing He, dm4, hydai, vincent, yanghaku, zzz

If you want to build from source, please use WasmEdge-0.12.1-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.12.0 (2023-04-24)

Breaking changes:

* Updated the WasmEdge shared library.
  * Due to the breaking change of API, bump the `SOVERSION` to `0.0.2`.
* WasmEdge C API changes.
  * Removed the `WasmEdge_HostRegistration` members and the corresponding module creation APIs to standardize the plug-in module creation.
    * Please refer to the [documentation](https://wasmedge.org/book/en/sdk/c/0.11.2/upgrade_to_0.12.0.html) for how to upgrade.
    * Removed the `WasmEdge_HostRegistration_WasiNN` enum and the `WasmEdge_ModuleInstanceCreateWasiNN()` API.
    * Removed the `WasmEdge_HostRegistration_WasiCrypto_Common` enum and the `WasmEdge_ModuleInstanceCreateWasiCryptoCommon()` API.
    * Removed the `WasmEdge_HostRegistration_WasiCrypto_AsymmetricCommon` enum and the `WasmEdge_ModuleInstanceCreateWasiCryptoAsymmetricCommon()` API.
    * Removed the `WasmEdge_HostRegistration_WasiCrypto_Kx` enum and the `WasmEdge_ModuleInstanceCreateWasiCryptoKx()` API.
    * Removed the `WasmEdge_HostRegistration_WasiCrypto_Signatures` enum and the `WasmEdge_ModuleInstanceCreateWasiCryptoSignatures()` API.
    * Removed the `WasmEdge_HostRegistration_WasiCrypto_Symmetric` enum and the `WasmEdge_ModuleInstanceCreateWasiCryptoSymmetric()` API.
    * Removed the `WasmEdge_HostRegistration_WasmEdge_Process` enum and the `WasmEdge_ModuleInstanceCreateWasmEdgeProcess()` API.
* Changed the `WasmEdge_VMCleanup()` behavior.
  * After calling this API, the registered modules except the WASI and plug-ins will all be cleaned.
* Standaloned the `WasmEdge-Process` plug-in.
  * After this version, users should use the installer to install the `WasmEdge-Process` plug-in.

Features:

* Introduced the `Plugin` context and related APIs.
  * Added the `WasmEdge_PluginContext` struct.
  * Added the `WasmEdge_PluginLoadFromPath()` API for loading a plug-in from a specific path.
  * Added the `WasmEdge_PluginListPluginsLength()` and `WasmEdge_PluginListPlugins()` APIs for getting the loaded plug-in names.
  * Added the `WasmEdge_PluginFind()` API for retrieving a loaded plug-in by its name.
  * Added the `WasmEdge_PluginGetPluginName()` API for retrieving the plug-in name.
  * Added the `WasmEdge_PluginListModuleLength()` and `WasmEdge_PluginListModule()` APIs for listing the module names of a plug-in.
  * Added the `WasmEdge_PluginCreateModule()` API for creating the specific module instance in a plug-in by its name.
* Introduced the multiple WASI socket API implementation.
  * The `sock_accept()` is compatible with the WASI spec.
  * The V2 socket implementation is using a larger socket address data structures. With this, we can start to supporting `AF_UINX`
* Added the `VM` APIs.
  * Added the `WasmEdge_VMGetRegisteredModule()` API for retrieving a registered module by its name.
  * Added the `WasmEdge_VMListRegisteredModuleLength()` and `WasmEdge_VMListRegisteredModule()` APIs for listing the registered module names.
* Introduced the python version WasmEdge installer.
* Added the `wasm_bpf` plug-in.
* Enabled the read-only WASI filesystem.
  * Users can add the `--dir guest_path:host_path:readonly` option in WasmEdge CLI to assign the read-only configuration.
* Updated the ABI of the `wasi_ephemeral_sock`.
  * Added the output port of the `sock_recv_from`.
  * Updated the API of `sock_getlocaladdr`.
  * Unified the socket address size to 128-bit.
* Allowed the multiple VM instances.
* Supported using `libtool` to archive the WasmEdge static library.
* Supported LLVM 15.0.7.

Fixed issues:

* Fixed WASI issues.
  * Fixed the leaking information about the host STDIN, STDOUT, and STDERR after getting the `filestat`.
  * Fixed the lookup of symbolic link at `path_filestat_set_times`.
  * Fixed `open` for the wchar path issue on windows.
  * Fixed the rights of `path_open`.
* Fixed WASI-NN issues.
  * Fixed the definition of `wasi_nn::TensorType` to prevent from comparing with dirty data.
* Fixed WASI-Crypto issues.
  * Fixed the `keypair_generate` for rsa-pss.
  * Fixed the `keypair_import` read pem as pkcs8.
* Fixed WASI-Socket issues.
  * Fixed the buffer size of `sock_getpeeraddr`.
* Fixed the lost intrinsics table in AOT mode when using the WasmEdge C API.
* Fixed the registration failed of WasmEdge plug-in through the C API.
* Fixed the implementation in `threads` proposal.
  * Fixed the error in `atomic.notify` and `atomic.wait` instructions.
  * Fixed the decoding of `atomic.fence` instruction.
  * Corrected the error message of waiting on unshared memory.
* Handle canonical and arithmetical `NaN` in `runMaxOp()` and `runMinOp()`.

Refactor:

* Refactored the implementation of number loading in the file manager.
  * Supported `s33` and `sn` loading and decoding.
* Refactored the `WasmEdge::ValType`.
  * Removed the `WasmEdge::ValType::None`.
  * Used the flag in `WasmEdge::BlockType` for supporting the type index.
  * Removed the `WasmEdge::Validator::VType` and used the `WasmEdge::ValType` instead.

Known issues:

* Universal WASM format failed on MacOS platforms.
  * In current status, the universal WASM format output of the AOT compiler with the `O1` or upper optimizations on MacOS platforms will cause bus error when execution.
  * We are trying to fix this issue. For working around, please use the `--optimize=0` to set the compiler optimization level to `O0` in `wasmedgec` CLI.
* WasmEdge CLI failed on Windows 10 issue.
  * Please refer to [here for the workaround](https://github.com/WasmEdge/WasmEdge/issues/1559) if the `msvcp140.dll is missing` occurs.
* Plug-in linking on MacOS platforms.
  * The plug-in on MacOS platforms will cause symbol not found when dynamic linking.
  * We are trying to fix this issue. For working around, please implement the host modules instead of plug-ins.

Documentations:

* Fixed various typos.
* Updated the C API documents.
* Added the [WasmEdge installer guide](https://wasmedge.org/book/en/contribute/installer.html).
* Updated the [Android NDK example](https://wasmedge.org/book/en/contribute/build_from_src/android/ndk.html).
* Added the [static library linking guide](https://wasmedge.org/book/en/sdk/c/library.html#link-with-wasmedge-static-library).
* Added the [WasmEdge plug-in implementation guide](https://wasmedge.org/book/en/develop_plugin/c.html).

Tests:

* Updated the WASM spec tests to the date 2022/12/15.
* Added the plug-in unit tests on Linux platforms.

Thank all the contributors that made this release possible!

Abhinandan Udupa, Achille, Afshan Ahmed Khan, Daniel Golding, DarumaDocker, Draco, Harry Chiang, Justin Echternach, Kenvi Zhu, LFsWang, Leonid Pospelov, Lîm Tsú-thuàn, MediosZ, O3Ol, Officeyutong, Puelloc, Rafael Fernández López, Shen-Ta Hsieh, Shreyas Atre, Sylveon, Tatsuyuki Kobayashi, Vishv Salvi, Xin Liu, Xiongsheng Wang, YiYing He, alabulei1, dm4, hydai, jeongkyu, little-willy, michael1017, shun murakami, xxchan, 云微

If you want to build from source, please use WasmEdge-0.12.0-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.11.2 (2022-11-03)

Features:

* Added the new WasmEdge C API.
  * Added the `WasmEdge_ConfigureSetForceInterpreter()` API to set the force interpreter mode.
  * Added the `WasmEdge_ConfigureIsForceInterpreter()` API to check the force interpreter mode in configurations.
  * Added the `WasmEdge_LogOff()` API to turn off the logging.
  * Due to introducing the new APIs, bump the `SOVERSION` to `0.0.1`.
* Added the additional hint messages if import not found when in instantiation.
* Added the forcibly interpreter execution mode in WasmEdge CLI.
  * Users can use the `--force-interpreter` option in the `wasmedge` tool to forcibly execute WASM files (includes the AOT compiled WASM files) in interpreter mode.
* Supported WASI-NN plug-in with TensorFlow-Lite backend on Ubuntu 20.04 x86_64.
  * Users can refer to the [WASI-NN document](https://wasmedge.org/book/en/write_wasm/rust/wasinn.html) for the information.
  * For building with enabling WASI-NN with TensorFlow-Lite backend, please add the `-DWASMEDGE_PLUGIN_WASI_NN_BACKEND="TensorFlowLite"` in `cmake`.
* Bump the `fmt` format of logging to `9.0.0`.
* Added the new experimental edge-triggered epoll API `epollOneoff` in the WASI component.

Fixed issues:

* Detected the valid `_start` function of the WasmEdge CLI command mode.
  * For the invalid `_start` function, the WasmEdge CLI will execute that function in the reactor mode.
* Fixed the non-English WasmEdge CLI arguments error on Windows.
* Fixed the AOT compiler issues.
  * Fixed the operand of `frintn` on `arm64` platforms.
  * Corrected the `unreachable` status to record on every control stacks.
* Refined the Loader performance.
  * Capped the maximum local counts to 67108864 (2^26).
  * Rejected wrong data when loading the universal WASM.
  * Rejected the unreasonable long vector sizes.
* Fixed the lost `std` namespace in the `experimental::expected`.
* Fixed the repeatedly compilation of universal WASM format.
  * If users use the `wasmedgec` tool to compile the universal WASM file, the AOT compiled WASM data will be appended into the output.
  * In the cases of duplicated AOT compiled universal WASM file which has more than 1 section of AOT compiled WASM data, the WasmEdge runtime will use the latest appended one when execution.
* Hidden the local symbols of the WasmEdge shared library.
* Loaded the default plug-in path from the path related to the WasmEdge shared library.
  * This only fixed on the MacOS and Linux platforms now.
* Updated the minimum CMake required version on Android.

Known issues:

* Universal WASM format failed on MacOS platforms.
  * In current status, the universal WASM format output of the AOT compiler with the `O1` or upper optimizations on MacOS platforms will cause bus error when execution.
  * We are trying to fix this issue. For working around, please use the `--optimize=0` to set the compiler optimization level to `O0` in `wasmedgec` CLI.
* WasmEdge CLI failed on Windows 10 issue.
  * Please refer to [here for the workaround](https://github.com/WasmEdge/WasmEdge/issues/1559) if the `msvcp140.dll is missing` occurs.
* Plug-in linking on MacOS platforms.
  * The plug-in on MacOS platforms will cause symbol not found when dynamic linking.
  * We are trying to fix this issue. For working around, please implement the host modules instead of plug-ins.

Documentations:

* Updated the [WasmEdge-Go document](https://wasmedge.org/book/en/sdk/go/ref.html) to `v0.11.0`.

Tests:

* Added the WASI-NN TensorFlow-Lite backend unit test.
* Added the new C API unit tests.
* Applied more fuzz tests for WasmEdge CLI.

Thank all the contributors that made this release possible!

Abhinandan Udupa, Gustavo Ye, HangedFish, Harry Chiang, Hiroaki Nakamura, Kenvi Zhu, LFsWang, MediosZ, Shen-Ta Hsieh, Shreyas Atre, Xin Liu, YiYing He, abhinandanudupa, dm4, he11c, hydai, vincent, yyy1000, zhlhahaha

If you want to build from source, please use WasmEdge-0.11.2-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.11.1 (2022-10-03)

Features:

* Supported WASI-NN plug-in with PyTorch backend on Ubuntu 20.04 x86_64.
  * Users can refer to the [WASI-NN document](https://wasmedge.org/book/en/write_wasm/rust/wasinn.html) for the information.
  * For building with enabling WASI-NN with PyTorch backend, please add the `-DWASMEDGE_PLUGIN_WASI_NN_BACKEND="PyTorch"` in `cmake`.
* Updated the WASI-Crypto proposal and supported OpenSSL 3.0.
* Supported LLVM 15.
* Added the plug-in C API.
* Extended WasmEdge CLI.
  * Allow the optimization level assignment in `wasmedgec` tool.
  * Supported the `v128` value type printing in `wasmedge` tool.
* Released Ubuntu 20.04 version with statically linked LLVM.

Fixed issues:

* Fixed the `private` members into the `protected` in the module instance class.
* Fixed the type mismatch for IntrinsicsTable initialization statement in the AOT compiler.

Known issues:

* Universal WASM format failed on MacOS platforms.
  * In current status, the universal WASM format output of the AOT compiler with the `O1` or upper optimizations on MacOS platforms will cause bus error when execution.
  * We are trying to fix this issue. For working around, please use the `--optimize=0` to set the compiler optimization level to `O0` in `wasmedgec` CLI.
* WasmEdge CLI failed on Windows 10 issue.
  * Please refer to [here for the workaround](https://github.com/WasmEdge/WasmEdge/issues/1559) if the `msvcp140.dll is missing` occurs.
* Plug-in linking on MacOS platforms.
  * The plug-in on MacOS platforms will cause symbol not found when dynamic linking.
  * We are trying to fix this issue. For working around, please implement the host modules instead of plug-ins.

Documentations:

* Refactored the [WasmEdge book](https://wasmedge.org/book/en/).

Tests:

* Added the WASI-NN PyTorch backend unit test.
* Added fuzzing tests for WasmEdge CLI.

Thank all the contributors that made this release possible!

DarumaDocker, Faidon Liambotis, Gustavo Ye, LFsWang, MediosZ, Michael Yuan, Shen-Ta Hsieh, Tricster, Xin Liu, Yeongju Kang, YiYing He, Zhou Zhou, hydai, jeeeerrrpop, sonder-joker, vincent

If you want to build from source, please use WasmEdge-0.11.1-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.11.0 (2022-08-31)

Breaking changes:

* WasmEdge C API changes.
  * Refactored the host function definition to export the calling frame.
    * The first parameter of `WasmEdge_HostFunc_t` is replaced by `const WasmEdge_CallingFrameContext *`.
    * The first parameter of `WasmEdge_WrapFunc_t` is replaced by `const WasmEdge_CallingFrameContext *`.
  * Extended the content of `WasmEdge_Result`.
  * Added the const qualifier of some APIs.
    * Added the const qualifier of the first parameter of `WasmEdge_StoreFindModule()`.
    * Added the const qualifier of the first parameter of `WasmEdge_AsyncWait()`.
    * Added the const qualifier of the first parameter of `WasmEdge_AsyncWaitFor()`.
    * Added the const qualifier of the first parameter of `WasmEdge_AsyncGetReturnsLength()`.
    * Added the const qualifier of the first parameter of `WasmEdge_AsyncGet()`.
    * Added the const qualifier of the first parameter of `WasmEdge_VMGetFunctionType()`.
    * Added the const qualifier of the first parameter of `WasmEdge_VMGetFunctionTypeRegistered()`.
    * Added the const qualifier of the first parameter of `WasmEdge_VMGetFunctionListLength()`.
    * Added the const qualifier of the first parameter of `WasmEdge_VMGetFunctionList()`.
    * Added the const qualifier of the first parameter of `WasmEdge_VMGetImportModuleContext()`.
  * Renamed the plugin API.
    * Renamed `WasmEdge_Plugin_loadWithDefaultPluginPaths()` to `WasmEdge_PluginLoadWithDefaultPaths()`.
* Dropped the manylinux1 and manylinux2010 support. Please refer to the [deprecation notice](https://github.com/WasmEdge/WasmEdge/discussions/1780).
* Standardize the SONAME and SOVERSION for WasmEdge C API
  * The name of the library is changed to `libwasmedge.so`, `libwasmedge.dyld`, and `wasmedge.dll`.
  * Users should change the linker flag from `lwasmedge_c` to `lwasmedge`.
  * The initialized SONAME is set to `libwasmedge.so.0`.
  * The initialized SOVERSION is set to `libwasmedge.so.0.0.0`.

Features:

* Updated CMake options of WasmEdge project.
  * Added `WASMEDGE_LINK_LLVM_STATIC` option to link the LLVM statically into WasmEdge shared library or tools.
  * Removed the `WASMEDGE_BUILD_STATIC_TOOLS` option and replaced by the `WASMEDGE_LINK_TOOLS_STATIC` option.
  * For details, please refer to the [documentation](https://wasmedge.org/book/en/extend/build.html#building-options).
  * After this version, our releases on MacOS platforms will link the LLVM library statically to reduce the installation of LLVM from Homebrew for the users.
* Supported the user-defined error code for host functions.
  * The 24-bit size user-defined error code is supported (smaller than 16777216).
  * Developers can use the `WasmEdge_ResultGen()` API to generate the result and return.
* Exported the `CallingFrame` instead of the memory instance in host functions.
  * New `WasmEdge_CallingFrameContext` struct.
  * Developers can use `WasmEdge_CallingFrameGetModuleInstance()` API to get the module instance of current top frame in calling stack in host function body.
  * Developers can use `WasmEdge_CallingFrameGetMemoryInstance()` API to get the memory instance by index in host function body.
    * To quickly upgrade from the previous WasmEdge versions, developer can use the `WasmEdge_CallingFrameGetMemoryInstance(Context, 0)` to get the same memory instance of the previous host function definition.
  * Developers can use `WasmEdge_CallingFrameGetExecutor()` API to get the executor context in host function body.
* Extended the `WasmEdge_Result` struct to support user defined error codes of host functions.
  * Added `WasmEdge_ResultGen()` API to generate the `WasmEdge_Result` struct of user defined error code.
  * Added `WasmEdge_ResultGetCategory()` API to get the error code category.
* Added a new API for looking up the native handler from a given WASI mapped Fd/Handler.
  * Added `WasmEdge_ModuleInstanceWASIGetNativeHandler` to get the native handler.
* Added a new API for compiling a given WASM byte array.
  * Added `WasmEdge_CompilerCompileFromBuffer` to compile from buffer.
* Added `httpsreq` plugin on Linux platforms.

Fixed issues:

* Fixed the binary format loading.
  * Fixed the error of immediate loading of const instructions in debug mode.
  * Updated the `memarg` of memory instructions for the multiple memories proposal changes.
* Fixed the AOT issues.
  * Fixed the missed mask of shift operands.
  * Fixed the fallback case of vector instructions if the `SSE4.1` is not supported on the x86_64 platforms or the `NEON` is not supported on the aarch64 platforms.
  * Fixed the `sdk_version` of `lld` warning on MacOS with LLVM 14.
* Fixed the unexpected error message when execution.
  * Refined the terminated case to prevent from printing the unexpected error message.
* Refined the symbols of output WasmEdge shared libraries.
  * Removed the weak symbol of WasmEdge plugins.
  * Hide the `lld` symbols of WasmEdge shared library.
* Fixed the release packaging.
  * Fixed the lost of statically linking LLVM into WasmEdge shared library.
  * Fixed the lost of files when packaging on Windows.

Refactor:

* Reorganized the CI workflows to reuse the similar jobs.
* Refactored the enum related headers.
  * Separated the C and C++ enum definition headers.
  * Not to package the C++ related headers.
* Updated the WASI and plugin host functions for the API change.

Known issues:

* Universal WASM format failed on MacOS platforms.
  * In current status, the universal WASM format output of the AOT compiler with the `O1` or upper optimizations on MacOS platforms will cause bus error when execution.
  * We are trying to fix this issue. For working around, please use the shared library format output of the AOT mode, or set the compiler optimization level to `O0` in WasmEdge C API.
  * Developers can specify the extension name as `.dylib` on MacOS for the shared library format output when using `wasmedgec` tool.
* WasmEdge CLI failed on Windows 10 issue.
  * Please refer to [here for the workaround](https://github.com/WasmEdge/WasmEdge/issues/1559) if the `msvcp140.dll is missing` occurs.
* Plug-in linking on MacOS platforms.
  * The plug-in on MacOS platforms will cause symbol not found when dynamic linking.
  * We are trying to fix this issue. For working around, please implement the host modules instead of plug-ins.

Documentations:

* Updated the [WasmEdge build options documentation](https://wasmedge.org/book/en/extend/build.html#building-options).
* Updated the [WasmEdge C API documentation](https://wasmedge.org/book/en/embed/c/ref.html) for the breaking change.
  * For upgrading from `0.10.1` to `0.11.0`, please refer to [the document](https://wasmedge.org/book/en/embed/c/0.10.1/upgrade_to_0.11.0.html).
  * For the old API of `0.10.1`, please refer to [the document](https://wasmedge.org/book/en/embed/c/0.10.1/ref.html).

Tests:

* Updated the spec tests to the date `20220712`.
* Updated the test suite of the multiple memories proposal.
* Updated the plugin tests for the host function API breaking change.

Thank all the contributors that made this release possible!

Cheng-En Lee, Chih-Hsuan Yen, Galden, GreyBalloonYU, HeZean, Michael Yuan, Shen-Ta Hsieh, Xin Liu, Yi Huang, Yi-Ying He, Zhenghao Lu, Zhou Zhou, dm4, hydai

If you want to build from source, please use WasmEdge-0.11.0-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.10.1 (2022-07-28)

Features:

* Supported WASI-NN plug-in with OpenVINO backend on Ubuntu 20.04 x86_64.
  * Users can refer to the [standard extension status](https://wasmedge.org/book/en/intro/standard.html) for the information.
  * For building with enabling WASI-NN with OpenVINO backend, please add the `-DWASMEDGE_PLUGIN_WASI_NN_BACKEND="OpenVINO"` in `cmake`.
* Supported WASI-crypto plug-in on Ubuntu 20.04 x86_64, manylinux2014 x86_64, and manylinux2014 aarch64.
  * Users can refer to the [standard extension status](https://wasmedge.org/book/en/intro/standard.html) for the information.
  * For building with enabling WASI-crypto with OpenSSL 1.1, please add the `-DWASMEDGE_PLUGIN_WASI_CRYPTO=ON` in `cmake`.
* Added the static tool building option.
  * By default, WasmEdge tools will depend on the WasmEdge shared library.
  * Developers can add the `-DWASMEDGE_BUILD_STATIC_LIB=On` and `-DWASMEDGE_BUILD_STATIC_TOOLS=On` to build the stand-alone WasmEdge CLI tools.
* Exported the components of `WasmEdge_VMContext` in WasmEdge C API.
  * Added the `WasmEdge_VMGetLoaderContext` API for retrieving the `WasmEdge_LoaderContext` in VM.
  * Added the `WasmEdge_VMGetValidatorContext` API for retrieving the `WasmEdge_ValidatorContext` in VM.
  * Added the `WasmEdge_VMGetExecutorContext` API for retrieving the `WasmEdge_ExecutorContext` in VM.
* Added the API for CLI tools.
  * Developers can use the `WasmEdge_Driver_Compiler` API to trigger the WasmEdge AOT compiler tool.
  * Developers can use the `WasmEdge_Driver_Tool` API to trigger the WasmEdge runtime tool.
* Supported the WASM `threads` proposal.
  * Added the `WasmEdge_Proposal_Threads` for the configuration in WasmEdge C API.
  * Users can use the `--enable-threads` to enable the proposal in `wasmedge` and `wasmedgec` tools.
* Supported LLVM 14 on MacOS.
  * Used the new `macho` in lld on LLVM-14 envronment.
  * Bumpped IWYU to 0.18 to be compatible with LLVM 14 on MacOS.
* Bumpped the MacOS x86_64 build to MacOS 11.

Fixed issues:

* Fixed the universal WASM format failed on MacOS platforms.
  * Developers can specify the extension name as `.wasm` on MacOS as the universal WASM format output of the AOT compiler to enable the AOT mode.
* Fixed the WasmEdge C API static library on MacOS with LLVM 14.
  * The WasmEdge C API static library is in experimental and not guaranteed. The shared library is recommended.
* Reduced the branch miss when instantiating AOT-compiled WASM.

Refactor:

* Moved the code of WasmEdge CLI tools into `WasmEdge::Driver`.
* Moved the plugin tests into the `test/plugins` folder.

Known issues:

* WasmEdge CLI failed on Windows 10 issue.
  * Please refer to [here for the workaround](https://github.com/WasmEdge/WasmEdge/issues/1559) if the `msvcp140.dll is missing` occurs.
* Plug-in linking on MacOS platforms.
  * The plug-in on MacOS platforms will cause symbol not found when dynamic linking.
  * We are trying to fix this issue. For working around, please implement the host modules instead of plug-ins.

Documentations:

* Added the [documentation for WASI-NN supporting on WasmEdge](https://wasmedge.org/book/en/dev/rust/wasinn.html).

Tests:

* Added the spec tests for the `threads` proposal.
* Added the WASI-NN unit tests.

Thank all the contributors that made this release possible!

Abhinandan Udupa, Chris Ho, Faidon Liambotis, Frank Lin, Jianbai Ye, Kevin O'Neal, LFsWang, Lokesh Mandvekar, Michael Yuan, O3Ol, RichardAH, Shen-Ta Hsieh, Shreyas Atre, Sylveon, Tricster, William Wen, 罗泽轩, Xin Liu, Yi Huang, Yi-Ying He, Yixing Jia, Yukang, abhinandanudupa, alabulei1, dm4, eat4toast, eee4017, hydai, sonder-joker, spacewander, swartz-k, yale

If you want to build from source, please use WasmEdge-0.10.1-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.10.0 (2022-05-26)

Breaking changes:

* WasmEdge C API changes.
  * Merged the `WasmEdge_ImportObjectContext` into the `WasmEdge_ModuleInstanceContext`.
    * `WasmEdge_ImportObjectCreate()` is changed to `WasmEdge_ModuleInstanceCreate()`.
    * `WasmEdge_ImportObjectDelete()` is changed to `WasmEdge_ModuleInstanceDelete()`.
    * `WasmEdge_ImportObjectAddFunction()` is changed to `WasmEdge_ModuleInstanceAddFunction()`.
    * `WasmEdge_ImportObjectAddTable()` is changed to `WasmEdge_ModuleInstanceAddTable()`.
    * `WasmEdge_ImportObjectAddMemory()` is changed to `WasmEdge_ModuleInstanceAddMemory()`.
    * `WasmEdge_ImportObjectAddGlobal()` is changed to `WasmEdge_ModuleInstanceAddGlobal()`.
    * `WasmEdge_ImportObjectCreateWASI()` is changed to `WasmEdge_ModuleInstanceCreateWASI()`.
    * `WasmEdge_ImportObjectCreateWasmEdgeProcess()` is changed to `WasmEdge_ModuleInstanceCreateWasmEdgeProcess()`.
    * `WasmEdge_ImportObjectInitWASI()` is changed to `WasmEdge_ModuleInstanceInitWASI()`.
    * `WasmEdge_ImportObjectInitWasmEdgeProcess()` is changed to `WasmEdge_ModuleInstanceInitWasmEdgeProcess()`.
  * Used the pointer to `WasmEdge_FunctionInstanceContext` instead of the index in the `FuncRef` value type.
    * `WasmEdge_ValueGenFuncRef()` is changed to use the `const WasmEdge_FunctionInstanceContext *` as it's argument.
    * `WasmEdge_ValueGetFuncRef()` is changed to return the `const WasmEdge_FunctionInstanceContext *`.
  * Moved the functions of `WasmEdge_StoreContext` to the `WasmEdge_ModuleInstanceContext`.
    * `WasmEdge_StoreListFunctionLength()` and `WasmEdge_StoreListFunctionRegisteredLength()` is replaced by `WasmEdge_ModuleInstanceListFunctionLength()`.
    * `WasmEdge_StoreListTableLength()` and `WasmEdge_StoreListTableRegisteredLength()` is replaced by `WasmEdge_ModuleInstanceListTableLength()`.
    * `WasmEdge_StoreListMemoryLength()` and `WasmEdge_StoreListMemoryRegisteredLength()` is replaced by `WasmEdge_ModuleInstanceListMemoryLength()`.
    * `WasmEdge_StoreListGlobalLength()` and `WasmEdge_StoreListGlobalRegisteredLength()` is replaced by `WasmEdge_ModuleInstanceListGlobalLength()`.
    * `WasmEdge_StoreListFunction()` and `WasmEdge_StoreListFunctionRegistered()` is replaced by `WasmEdge_ModuleInstanceListFunction()`.
    * `WasmEdge_StoreListTable()` and `WasmEdge_StoreListTableRegistered()` is replaced by `WasmEdge_ModuleInstanceListTable()`.
    * `WasmEdge_StoreListMemory()` and `WasmEdge_StoreListMemoryRegistered()` is replaced by `WasmEdge_ModuleInstanceListMemory()`.
    * `WasmEdge_StoreListGlobal()` and `WasmEdge_StoreListGlobalRegistered()` is replaced by `WasmEdge_ModuleInstanceListGlobal()`.
    * `WasmEdge_StoreFindFunction()` and `WasmEdge_StoreFindFunctionRegistered()` is replaced by `WasmEdge_ModuleInstanceFindFunction()`.
    * `WasmEdge_StoreFindTable()` and `WasmEdge_StoreFindTableRegistered()` is replaced by `WasmEdge_ModuleInstanceFindTable()`.
    * `WasmEdge_StoreFindMemory()` and `WasmEdge_StoreFindMemoryRegistered()` is replaced by `WasmEdge_ModuleInstanceFindMemory()`.
    * `WasmEdge_StoreFindGlobal()` and `WasmEdge_StoreFindGlobalRegistered()` is replaced by `WasmEdge_ModuleInstanceFindGlobal()`.
  * Updated the `WasmEdge_VMContext` APIs.
    * Added the `WasmEdge_VMGetActiveModule()`.
    * `WasmEdge_VMGetImportModuleContext()` is changed to return the `WasmEdge_FunctionInstanceContext *`.
    * `WasmEdge_VMRegisterModuleFromImport()` is changed to use the `const WasmEdge_ModuleInstanceContext *` as it's argument.
  * For upgrading from `0.9.1` to `0.10.0`, please refer to [the document](https://wasmedge.org/book/en/embed/c/0.9.1/upgrade_to_0.10.0.html).

Features:

* Supported LLVM 14.
* Supported the WASM `tail-call` proposal.
  * Added the `WasmEdge_Proposal_TailCall` for the configuration in WasmEdge C API.
  * Users can use the `--enable-tail-call` to enable the proposal in `wasmedge` and `wasmedgec` tools.
* Supported the WASM `extended-const` proposal.
  * Added the `WasmEdge_Proposal_ExtendedConst` for the configuration in WasmEdge C API.
  * Users can use the `--enable-extended-const` to enable the proposal in `wasmedge` and `wasmedgec` tools.
* Supported thread-safe in `WasmEdge_VMContext`, `WasmEdge_ConfigureContext`, `WasmEdge_ModuleInstanceContext`, and `WasmEdge_StoreContext` APIs.
* Supported the gas limit in AOT mode.
* New supporting of the wasi-socket proposal.
  * Supported `send_to`.
  * Supported `resv_from`.
* Plugin support
  * Add loadable plugin support.
  * Move `wasmedge_process` to a loadable plugin.

Fixed issues:

* Fixed wasi-socket proposal issues.
  * Fixed wasi-socket on MacOS.
  * Fixed error when calling `poll_oneoff` with the same `fd` twice.
  * Fixed error when calling `fd_close` on socket.
  * Forged zero-terminated string for `::getaddrinfo`.
  * Checked the socket options enumeration for valid value.
* Fixed the statistics enable/disable routine.
* Fixed the output format by the file extension name detection on multiple platforms.

Known issues:

* Universal WASM format failed on MacOS platforms.
  * In current status, the universal WASM format output of the AOT compiler on MacOS platforms will cause bus error when execution.
  * We are trying to fix this issue. For working around, please use the shared library format output of the AOT mode.
  * Developers can specify the extension name as `.dylib` on MacOS, `.so` on Linux, and `.dll` on Windows for the shared library format output of the AOT compiler.

Refactor:

* Supported multi-thread execution.
  * Changed the `StackManager` in `Executor` as thread local to support the multi-thread.
  * Used atomic operations for cost measuring.
  * Supported multi-thread timer.
* Refactored the enumerations.
  * Replaced the `std::unordered_map` of the enumeration strings with `DenseMap` and `SpareMap`.
  * Merged the both C and C++ enumeration definitions into the `enum.inc` file.
  * Updated the `ErrCode` enumeration for the newest spec tests.
* Refactored the code architecture for supporting `tail-call` proposal.
  * Split the `call_indirect` execution routine in compiler into AOT and interpreter path.
  * Updated the pop frame mechanism in the `StackManager`.
  * Updated the enter function mechanism.
* Refined the file manager in `Loader`.
  * Supported the offset seeking in file and buffer.
  * Skipped the instructions parsing in AOT mode for better loading performance.
* Refined the branch mechanism in the `StackManager` for better performance in the interpreter mode.
  * Pre-calculated the stack offset for branch in the validation phase.
  * Removed the label stack in the `StackManager` and used the pre-calculated data for branch.
  * Removed the dummy frame mechanism in the `StackManager`.
* Supplied the pointer-based retrieving mechanism in the `StoreManager` and `ModuleInstance`.
  * Removed the address mechanism for instances in the `StoreManager`.
  * Added the unsafe getter functions for the instances.
* Refactored the `StoreManager`, `ModuleInstance`, and `Executor`.
  * Used the `ModuleInstance`-based resource management instead of `StoreManager`-based.
  * Moved the ownership of instances from the `StoreManager` into the `ModuleInstance`.
  * Merged the `ImportObject` into the `ModuleInstance`.
  * Invoking functions by `FunctionInstance` rather than the function name in `Executor`.

Documentations:

* Updated the [WasmEdge C API documentation](https://wasmedge.org/book/en/embed/c/ref.html) for the breaking change.
  * For upgrading from `0.9.1` to `0.10.0`, please refer to [the document](https://wasmedge.org/book/en/embed/c/0.9.1/upgrade_to_0.10.0.html).
  * For the old API of `0.9.1`, please refer to [the document](https://wasmedge.org/book/en/embed/c/0.9.1/ref.html).
* Updated the [WasmEdge GO documentation](https://wasmedge.org/book/en/embed/go/ref.html) for the breaking change.
  * For upgrading from `v0.9.2` to `v0.10.0`, please refer to [the document](https://wasmedge.org/book/en/embed/go/0.9.1/upgrade_to_0.10.0.html).
  * For the old API of `v0.9.2`, please refer to [the document](https://wasmedge.org/book/en/embed/go/0.9.1/ref.html).

Tests:

* Updated the spec tests to the date `20220504`.
* Added the spec tests for the `tail-call` proposal.
* Added the spec tests for the `extended-const` proposal.
* Added the mixed invocation tests between interpreter mode and AOT mode WASM functions.
* Added the thread-safe and multi-thread execution tests.
* Added wasi-socket tests for `poll_oneoff`, `send_to`, and `recv_from`.

Thank all the contributors that made this release possible!

朱亚光, Abhinandan Udupa, Ang Lee, Binbin Zhang, Chin Zhi Wei, DarumaDocker, Elon Cheng, FlyingOnion, Hanged Fish, Herschel Wang, JIAN ZHONG, JcJinChen, Jeremy, JessesChou, JieDing, Kodalien, Kunshuai Zhu, LFsWang, LaingKe, MediosZ, Michael Yuan, Nicholas Zhan, 华德禹, O3Ol, Rui Li, Shen-Ta Hsieh, Shreyas Atre, Sylveon, TheLightRunner, Vaniot, Vinson, 罗泽轩, Xin Liu, Yi Huang, YiYing He, YoungLH, abhinandanudupa, border1px, dm4, eat4toast, hydai, jerbmarx, luckyJ-nj, meoww-bot, mydreamer4134, situ2001, tpmccallum, treeplus, wangyuan249, yale, 王琦

If you want to build from source, please use WasmEdge-0.10.0-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.9.1 (2022-02-10)

Features:

* WASI
  * Added the `sock_getsockopt`, `sock_setsockopt`, `sock_getlocaladdr`, `sock_getpeeraddr`, and `sock_getaddrinfo` host functions for the WASI socket proposal.
* Supported the interruptible execution.
  * Added the `WasmEdge_Async` struct in WasmEdge C API for the asynchronous execution.
    * Added the `WasmEdge_AsyncWait` API for waiting an asynchronous execution.
    * Added the `WasmEdge_AsyncWaitFor` API for waiting an asynchronous execution with timeout.
    * Added the `WasmEdge_AsyncCancel` API for canceling an asynchronous execution.
    * Added the `WasmEdge_AsyncGetReturnsLength` API for waiting and getting the return value length of asynchronous execution.
    * Added the `WasmEdge_AsyncGet` API for waiting and getting the asynchronous execution results.
    * Added the `WasmEdge_AsyncDelete` API for destroying the `WasmEdge_Async` object.
  * Added the asynchronous mode execution APIs.
    * Added the `WasmEdge_VMAsyncRunWasmFromFile` API for executing WASM from a file asynchronously.
    * Added the `WasmEdge_VMAsyncRunWasmFromBuffer` API for executing WASM from a buffer asynchronously.
    * Added the `WasmEdge_VMAsyncRunWasmFromASTModule` API for executing WASM from an `WasmEdge_ASTModuleContext` asynchronously.
    * Added the `WasmEdge_VMAsyncExecute` API for invoking a WASM function asynchronously.
    * Added the `WasmEdge_VMAsyncExecuteRegistered` API for invoking a registered WASM function asynchronously.
  * Added the option for timeout settings of the AOT compiler.
    * Added the `WasmEdge_ConfigureCompilerSetInterruptible` API for setting the interruptibility of the AOT compiler.
    * Added the `WasmEdge_ConfigureCompilerIsInterruptible` API for getting the interruptibility of the AOT compiler.
* Supported the WASM `multi-memories` proposal.
  * Added the `WasmEdge_Proposal_MultiMemories` for the configuration in WasmEdge C API.
  * Users can use the `--enable-multi-memory` to enable the proposal in `wasmedge` and `wasmedgec` tools.
* Enabled the gas limitation of the `wasmedge` CLI.
  * Users can use the `--gas-limit` to assign the limitation of costs.
* Beautified and colorized the WasmEdge CLI help information.

Fixed issues:

* Fixed the memory leak in function instances.
* Reduced the memory usage of the instruction class.
* Fixed the return value of the `fread` and `fwrite` WASI functions on Windows.

Refactor:

* Used `assumingUnreachable` instead of `__builtin_unreachable` to help the compiler to generate better codes.
* Updated the order of the members in the proposal enumeration.
* Refactored the instruction class for reducing the memory usage.
  * Refactored the `WasmEdge::BlockType` into a struct.
  * Categorized the members of the instruction class into a union.

Documentations:

* Added the [build-on-Windows-10](docs/build_on_windows.md) documentation.
* Added the [Reference Book](https://wasmedge.org/book/en/).
* Updated the [Release process](ReleaseProcess.md).

Tests:

* Handled the tests for the 32-bit platforms.
* Added the spec tests for the `multi-memories` proposal.
* Added the test cases for `getaddrinfo` host function.
* Added the interruptible execution tests.
* Added the unit tests of async APIs.

Misc:

* Updated the `blake3` library to `1.2.0`.
* Added the copyright text.
* Fixed the coding style of the comments.
* Added the Windows installer release CI.
* Added the aarch64 Android support based on r23b.
* Added the Android example for WasmEdge C API.

Thank all the contributors that made this release possible!

2021, Antonio Yang, AvengerMoJo, Hanged Fish, Harinath Nampally, KernelErr, Michael Yuan, MileyFu, O3Ol, Saksham Sharma, Shen-Ta Hsieh(BestSteve), Shreyas Atre, SonOfMagic, Stephan Renatus, Sven Pfennig, Vaughn Dice, Xin Liu, Yi, Yi-Ying He, Yukang Chen, ZefengYu, ZhengX, alabulei1, alittlehorse, baiyutang, 董哲, hydai, javadoors, majinghe, meoww-bot, pasico, peterbi, villanel, wangshishuo, wangyuan249, wby, wolfishLamb, 王琦

If you want to build from source, please use WasmEdge-0.9.1-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.9.0 (2021-12-09)

Breaking changes:

* Turned on the `SIMD` proposal by default.
  * The `WasmEdge_ConfigureContext` will turn on the `SIMD` proposal automatically.
  * Users can use the `--disable-simd` to disable the `SIMD` proposal in `wasmedge` and `wasmedgec`.
* For better performance, the Statistics module is disabled by default.
  * To enable instruction counting, please use `--enable-instruction-count`.
  * To enable gas measuring, please use `--enable-gas-measuring`.
  * To enable time  measuring, please use `--enable-time-measuring`.
  * For the convenience, use `--enable-all-statistics` will enable all available statistics options.
* `wasmedgec` AOT compiler tool behavior changes.
  * For the output file name with extension `.so`, `wasmedgec` will output the AOT compiled WASM in shared library format.
  * For the output file name with extension `.wasm` or other cases, `wasmedgec` will output the WASM file with adding the AOT compiled binary in custom sections. `wasmedge` runtime will run in AOT mode when it executes the output WASM file.
* Modulized the API Headers.
  * Moved the API header into the `wasmedge` folder. Developers should include the `wasmedge/wasmedge.h` for using the WasmEdge shared library after installation.
  * Moved the enumeration definitions into `enum_errcode.h`, `enum_types.h`, and `enum_configure.h` in the `wasmedge` folder.
  * Added the `201402L` C++ standard checking if developer includes the headers with a C++ compiler.
* Adjusted the error code names.
  * Please refer to the [ErrCode enum](https://github.com/WasmEdge/WasmEdge/blob/master/include/common/enum_errcode.h) definition.
* Renamed the `Interpreter` into `Executor`.
  * Renamed the `Interpreter` namespace into `Executor`.
  * Moved the headers and sources in the `Interpreter` folder into `Executor` folder.
  * Renamed the `Interpreter` APIs and listed below.
* WasmEdge C API changes.
  * Updated the host function related APIs.
    * Deleted the data object column in the creation function of `ImportObject` context.
    * Merged the `HostFunctionContext` into `FunctionInstanceContext`.
      * Deleted the `WasmEdge_HostFunctionContext` object. Please use the `WasmEdge_FunctionInstanceContext` object instead.
      * Deleted the `WasmEdge_HostFunctionCreate` function. Please use the `WasmEdge_FunctionInstanceCreate` function instead.
      * Deleted the `WasmEdge_HostFunctionCreateBinding` function. Please use the `WasmEdge_FunctionInstanceCreateBinding` function instead.
      * Deleted the `WasmEdge_HostFunctionDelete` function. Please use the `WasmEdge_FunctionInstanceDelete` function instead.
      * Deleted the `WasmEdge_ImportObjectAddHostFunction` function. Please use the `WasmEdge_ImportObjectAddFunction` function instead.
    * Added the data object column in the creation function of `FunctionInstance` context.
    * Instead of the unified data object of the host functions in the same import object before, the data objects are independent in every host function now.
  * Added the WASM types contexts.
    * Added the `WasmEdge_TableTypeContext`, which is used for table instances creation.
    * Added the `WasmEdge_MemoryTypeContext`, which is used for memory instances creation.
    * Added the `WasmEdge_GlobalTypeContext`, which is used for global instances creation.
    * Added the member getter functions of the above contexts.
  * Updated the instances creation APIs.
    * Used `WasmEdge_TableTypeContext` for table instances creation.
      * Removed `WasmEdge_TableInstanceGetRefType` API.
      * Developers can use the `WasmEdge_TableInstanceGetTableType` API to get the table type instead.
    * Used `WasmEdge_MemoryTypeContext` for memory instances creation.
      * Added `WasmEdge_MemoryInstanceGetMemoryType` API.
    * Used `WasmEdge_GlobalTypeContext` for global instances creation.
      * Removed `WasmEdge_GlobalInstanceGetValType` and `WasmEdge_GlobalInstanceGetMutability` API.
      * Developers can use the `WasmEdge_GlobalInstanceGetGlobalType` API to get the global type instead.
  * Refactored for the objects' life cycle to reduce copying.
    * Developers should NOT destroy the `WasmEdge_FunctionTypeContext` objects returned from `WasmEdge_VMGetFunctionList`, `WasmEdge_VMGetFunctionType`, and `WasmEdge_VMGetFunctionTypeRegistered` functions.
    * Developers should NOT destroy the `WasmEdge_String` objects returned from `WasmEdge_StoreListFunction`, `WasmEdge_StoreListFunctionRegistered`, `WasmEdge_StoreListTable`, `WasmEdge_StoreListTableRegistered`, `WasmEdge_StoreListMemory`, `WasmEdge_StoreListMemoryRegistered`, `WasmEdge_StoreListGlobal`, `WasmEdge_StoreListGlobalRegistered`, `WasmEdge_StoreListModule`, and `WasmEdge_VMGetFunctionList` functions.
  * Renamed the `Interpreter` related APIs.
    * Replaced `WasmEdge_InterpreterContext` struct with `WasmEdge_ExecutorContext` struct.
    * Replaced `WasmEdge_InterpreterCreate` function with `WasmEdge_ExecutorCreate` function.
    * Replaced `WasmEdge_InterpreterInstantiate` function with `WasmEdge_ExecutorInstantiate` function.
    * Replaced `WasmEdge_InterpreterRegisterImport` function with `WasmEdge_ExecutorRegisterImport` function.
    * Replaced `WasmEdge_InterpreterRegisterModule` function with `WasmEdge_ExecutorRegisterModule` function.
    * Replaced `WasmEdge_InterpreterInvoke` function with `WasmEdge_ExecutorInvoke` function.
    * Replaced `WasmEdge_InterpreterInvokeRegistered` function with `WasmEdge_ExecutorInvokeRegistered` function.
    * Replaced `WasmEdge_InterpreterDelete` function with `WasmEdge_ExecutorDelete` function.
  * Refactored for statistics options
    * Renamed `WasmEdge_ConfigureCompilerSetInstructionCounting` to `WasmEdge_ConfigureStatisticsSetInstructionCounting`.
    * Renamed `WasmEdge_ConfigureCompilerSetCostMeasuring` to `WasmEdge_ConfigureStatisticsSetCostMeasuring`.
    * Renamed `WasmEdge_ConfigureCompilerSetTimeMeasuring` to `WasmEdge_ConfigureStatisticsSetTimeMeasuring`.
    * Renamed `WasmEdge_ConfigureCompilerGetInstructionCounting` to `WasmEdge_ConfigureStatisticsGetInstructionCounting`.
    * Renamed `WasmEdge_ConfigureCompilerGetCostMeasuring` to `WasmEdge_ConfigureStatisticsGetCostMeasuring`.
    * Renamed `WasmEdge_ConfigureCompilerGetTimeMeasuring` to `WasmEdge_ConfigureStatisticsGetTimeMeasuring`.
  * Simplified the WASI creation and initialization APIs.
    * Removed the `Dirs` and `DirLen` parameters in the `WasmEdge_ImportObjectCreateWASI`.
    * Removed the `Dirs` and `DirLen` parameters in the `WasmEdge_ImportObjectInitWASI`.

Features:

* Applied the old WebAssembly proposals options (All turned on by default).
  * Developers can use the `disable-import-export-mut-globals` to disable the Import/Export mutable globals proposal in `wasmedge` and `wasmedgec`.
  * Developers can use the `disable-non-trap-float-to-int` to disable the Non-trapping float-to-int conversions proposal in `wasmedge` and `wasmedgec`.
  * Developers can use the `disable-sign-extension-operators` to disable the Sign-extension operators proposal in `wasmedge` and `wasmedgec`.
  * Developers can use the `disable-multi-value` to disable the Multi-value proposal in `wasmedge` and `wasmedgec`.
* New WasmEdge C API for listing imports and exports from AST module contexts.
  * Developers can query the `ImportTypeContext` and `ExportTypeContext` from the `ASTModuleContext`.
  * New object `WasmEdge_ImportTypeContext`.
  * New object `WasmEdge_ExportTypeContext`.
  * New AST module context functions to query the import and export types.
    * `WasmEdge_ASTModuleListImportsLength` function can query the imports list length from an AST module context.
    * `WasmEdge_ASTModuleListExportsLength` function can query the exports list length from an AST module context.
    * `WasmEdge_ASTModuleListImports` function can list all import types of an AST module context.
    * `WasmEdge_ASTModuleListExports` function can list all export types of an AST module context.
  * New import type context functions to query data.
    * `WasmEdge_ImportTypeGetExternalType` function can get the external type of an import type context.
    * `WasmEdge_ImportTypeGetModuleName` function can get the import module name.
    * `WasmEdge_ImportTypeGetExternalName` function can get the import external name.
    * `WasmEdge_ImportTypeGetFunctionType` function can get the function type of an import type context.
    * `WasmEdge_ImportTypeGetTableType` function can get the table type of an import type context.
    * `WasmEdge_ImportTypeGetMemoryType` function can get the memory type of an import type context.
    * `WasmEdge_ImportTypeGetGlobalType` function can get the global type of an import type context.
  * New export type context functions to query data.
    * `WasmEdge_ExportTypeGetExternalType` function can get the external type of an export type context.
    * `WasmEdge_ExportTypeGetExternalName` function can get the export external name.
    * `WasmEdge_ExportTypeGetFunctionType` function can get the function type of an export type context.
    * `WasmEdge_ExportTypeGetTableType` function can get the table type of an export type context.
    * `WasmEdge_ExportTypeGetMemoryType` function can get the memory type of an export type context.
    * `WasmEdge_ExportTypeGetGlobalType` function can get the global type of an export type context.
  * For more details of the usages of imports and exports, please refer to the [C API documentation](https://github.com/WasmEdge/WasmEdge/blob/master/docs/c_api.md).
* Exported the WasmEdge C API for getting exit code from WASI.
  * `WasmEdge_ImportObjectWASIGetExitCode` function can get the exit code from WASI after execution.
* Exported the WasmEdge C API for AOT compiler related configurations.
  * `WasmEdge_ConfigureCompilerSetOutputFormat` function can set the AOT compiler output format.
  * `WasmEdge_ConfigureCompilerGetOutputFormat` function can get the AOT compiler output format.
  * `WasmEdge_ConfigureCompilerSetGenericBinary` function can set the option of AOT compiler generic binary output.
  * `WasmEdge_ConfigureCompilerIsGenericBinary` function can get the option of AOT compiler generic binary output.
* Provided install and uninstall script for installing/uninstalling  WasmEdge on linux(amd64 and aarch64) and macos(amd64 and arm64).
* Supported compiling WebAssembly into a new WebAssembly file with a packed binary section.
* Supported the automatically pre-open mapping with the path name in WASI.

Fixed issues:

* Refined the WasmEdge C API behaviors.
  * Handle the edge cases of `WasmEdge_String` creation.
* Fixed the instruction iteration exception in interpreter mode.
  * Forcely added the capacity of instruction vector to prevent from connection of instruction vectors in different function instances.
* Fixed the loader of AOT mode WASM.
  * Checked the file header instead of file name extension when loading from file.
  * Showed the error message when loading AOT compiled WASM from buffer. For AOT mode, please use the universal WASM binary.
  * Fixed the zero address used in AOT mode in load manager.
  * Fixed the loading failed for the AOT compiled WASM without intrinsics table.
* Fixed the `VM` creation issue.
  * Added the loss of intrinsics table setting when creating a VM instance.
* Fixed wasi-socket issues.
  * Support wasi-socket on MacOS.
  * Remove the port parameter from `sock_accept`.

Refactor:

* Refined headers inclusion in all files.
* Refactor the common headers.
  * Removed the unnecessary `genNullRef()`.
  * Merged the building environment-related definitions into `common`.
  * Merged the `common/values.h` into `common/types.h`.
  * Separated all enumeration definitions.
* Refactored the AST nodes.
  * Simplified the AST nodes definitions into header-only classes.
  * Moved the binary loading functions into `loader`.
  * Updated the `validator`, `executor`, `runtime`, `api`, and `vm` for the AST node changes.
* Refactored the runtime objects.
  * Used `AST::FunctionType`, `AST::TableType`, `AST::MemoryType`, and `AST::GlobalType` for instance creation and member handling.
  * Removed `Runtime::Instance::FType` and used `AST::FunctionType` instead.
  * Added routines to push function instances into import objects.
  * Removed the exported map getter in `StoreManager`. Used the getter from `ModuleInstance` instead.
  * Added the module name mapping in `StoreManager`.
* Refactored the VM class.
  * Returned the reference to function type instead of copying when getting the function list.
  * Returned the vector of return value and value type pair when execution.
* Updated the include path for rust binding due to the API headers refactoring.

Documentations:

* Updated the `wasmedge` commands in the [Run](https://github.com/WasmEdge/WasmEdge/blob/master/docs/run.md) and [SIMD documentation](https://github.com/WasmEdge/WasmEdge/blob/master/docs/simd.md)
* Updated the examples in the [C API documentation](https://github.com/WasmEdge/WasmEdge/blob/master/docs/c_api.md).
* Updated the examples in the [host function documentation](https://github.com/WasmEdge/WasmEdge/blob/master/docs/host_function.md).
* Updated the examples in the [external reference documentation](https://github.com/WasmEdge/WasmEdge/blob/master/docs/externref.md).

Bindings:

* Move rust crate from root path to `bindings/rust`.

Tests:

* Updated the core test suite to the newest WASM spec.
* Updated and fixed the value comparison in core tests.
* Added `ErrInfo` unit tests.
* Added instruction tests for turning on/off the old proposals.
* Moved and updated the `AST` unit tests into `loader`.
* Moved and updated the `Interpreter` tests into `Executor` folder.
* Added the unit tests for new APIs.
* Applied the WasmEdge C API in the `ExternRef` tests.

Misc:

* Enabled GitHub CodeSpaces
* Added `assuming` for `assert` checking to help compiler to generate better codes.

Thank all the contributors that made this release possible!

2021, actly, alabulei1, Alex, Antonio Yang, Ashutosh Sharma, Avinal Kumar, blackanger, Chojan Shang, dm4, eee4017, fossabot, hydai, Jayita Pramanik, Kenvi Zhu, luishsu, LuisHsu, MaazKhan711635, Michael Yuan, MileyFu, Nick Hynes, O3Ol, Peter Chang, robnanarivo, Shen-Ta Hsieh, Shreyas Atre, slidoooor, Sylveon, Timothy McCallum, Vikas S Shetty, vincent, Xin Liu, Yi Huang, yiying, YiYing He, Yona, Yukang, 牟展佑

If you want to build from source, please use WasmEdge-0.9.0-src.tar.gz instead of the zip or tarball provided by GitHub directly.

### 0.8.2 (2021-08-25)

Features:

* WASI:
  * Supported WASI on macOS(Intel & M1).
  * Supported WASI on Windows 10.
  * Supported WASI Socket functions on Linux.
* C API:
  * Supported 32-bit environment.
  * Added the static library target `libwasmedge_c.a` (`OFF` by default).
  * Added the `ErrCode` to C declarations.
  * Added the API about converting `WasmEdge_String` to C string.
  * Added the API to get data pointer from the `WasmEdge_MemoryInstanceContext`.
* AOT:
  * Added `--generic-binary` to generate generic binaries and disable using host features.
* Multi platforms:
  * Enabled Ubuntu 20.04 x86\_64 build.
  * Enabled Ubuntu 21.04 x86\_64 build.
  * Enabled manylinux2014 aarch64 build.
  * Enabled Ubuntu 21.04 arm32 build.
* Rust supports:
  * Added the `wasmedge-sys` and `wasmedge-rs` crates.
  * Added the wrapper types to rust.
* Removed binfmt support.

Fixed issues:

* Ensured every platform defines is defined.
* Disabled blake3 AVX512 support on old platforms.
* Avoided vector ternary operator in AOT, which is unsupported by clang on mac.
* The preopen should be `--dir guest_path:host_path`.
* Fixed usused variables error in API libraries when AOT build is disabled.
* Fixed the WASI function signature error.
  * `wasi_snapshot_preview1::path_read_link`
    * Fixed the signature error with the lost read size output.
    * Added the `Out` comments for parameters with receiving outputs.
  * `wasi_snapshot_preview1::path_filestat_set_times`
    * Corrected the time signature to the `u64`.

Misc:

* Changed all CMake global properties to target specified properties.
  * Added namespace to all cmake options.
* Added the CMake option `WASMEDGE_FORCE_DISABLE_LTO` to forcibly disable link time optimization (`OFF` by default).
  * WasmEdge project enables LTO by default in Release/RelWithDeb build. If you would like to disable the LTO forcibly, please turn on the `WASMEDGE_FORCE_DISABLE_LTO` option.
* Installed `dpkg-dev` in docker images to enable `dpkg-shlibdeps` when creating the deb release.

Refactor:

* Refactored the WASI VFS architecture.
* Simplified the memory indexing in validator.
* Renamed the file names in interpreter.
* Replaced the instances when registering host instances with existing names.

Documentations:

* Added the [Quick Start Javascript](https://github.com/WasmEdge/WasmEdge/blob/master/docs/run_javascript.md) document.
* Added the [Use Cases](https://github.com/WasmEdge/WasmEdge/blob/master/docs/use_cases.md) document.
* Fixed the wrong `printf` type in the C API document.

Tests:

* Added wasi-test for testing basic WASI interface
* Added C API unit tests.
  * Added the `WasmEdge_String` copy tests.
  * Added the `WasmEdge_MemoryInstanceContext` get data pointer tests.
* Removed unnecessary Wagon and Ethereum tests.

### 0.8.1 (2021-06-18)

Features:

* Exported new functions in C API to import the `wasmedge_process` module.
  * `WasmEdge_ImportObjectCreateWasmEdgeProcess()` can create and initialize the `wasmedge_process` import object.
  * `WasmEdge_ImportObjectInitWasmEdgeProcess()` can initialize the given `wasmedge_process` import object.
* Exported new AOT compiler configuration setting C APIs.
  * Users can set the options about AOT optimization level, dump IR, and instruction counting and cost measuring in execution after compilation to the AOT compiler through C APIs.
* Updated error codes according to the [newest test suite of WebAssembly](https://github.com/WebAssembly/spec/tree/master/test/core).
  * Applied the correct error message when trapping in the loading phase.
* Implemented the UTF-8 decoding in file manager.
* Implemented the basic name section parsing in custom sections.
* Added memory-mapped file helper, `MMap` for Linux.
  * Used `mmap` with `MAP_NORESERVE` for overcommited allocation.
  * Used `MMap` for file loading.
  * Merged `FileMgr` variants into one class.

Fixed issues:

* Applied the UTF-8 decoding.
  * Check the UTF-8 validation in custom sections, export sections, and import sections.
* Detected the redundant sections in modules.
  * Fixed this issue hence the sections rather than the custom section should be unique.
* Corrected the logging of data offset in the file while trap occurred in the loading phase.
  * Updated to the correct offset according to the refactored file manager.

Refactor:

* Updated manylinux\* dockerfiles.
  * Upgraded gcc to `11.1.0`.
  * Upgraded llvm to `11.1.0`.
  * Upgraded boost to `1.76`.
  * Moved environment variables to Dockerfile.
  * Used helper scripts to build.
* Moved the options of the AOT compiler into the `Configure` class.
* Refactor the file manager for supporting the `Unexpected end` loading malformed test cases.
  * Added the `setSectionSize` function to specify the reading boundary before the end of the file.
* Adjusted build scripts.
  * Set job pools for ninja generator.
  * Checked for newer compilers in `std::filesystem`.
  * Adjusted library dependency.

Documentations:

* Updated the [WasmEdge ecosystem](https://github.com/WasmEdge/WasmEdge/blob/master/docs/ecosystem.md) document.
  * Renamed the `SSVM` related projects into `WasmEdge`.

Tools:

* Updated the `wasmedgec` AOT compiler tool for API changes of the `Configure`.

Tests:

* Turn on the `assert_malformed` tests for WASM binary in spec tests.
  * Apply the interpreter tests.
  * Apply the AOT tests.
  * Apply the API tests.
* Updated the API unit tests for the new `Configure` APIs.
* Updated the AST and loader unit tests.
  * Added test cases of file manager to raise the coverage.
  * Added test cases of every AST node to raise the coverage.

### 0.8.0 (2021-05-13)

Breaking changes:

* Renamed this project to `WasmEdge` (formerly `ssvm`).
  * The tool `wasmedge` is the WebAssembly runtime (formerly `ssvm`).
  * The tool `wasmedgec` is the WebAssembly AOT compiler (formerly `ssvmc`).
* Renamed the CMake options.
  * Option `BUILD_AOT_RUNTIME` (formerly `SSVM_DISABLE_AOT_RUNTIME` and `OFF` by default), which is `ON` by default, is for enabling the compilation of the ahead-of-Time compiler.
* Turned on the `reference-types` and `bulk-memory-operations` proposals by default in tools.
  * Users can use the `disable-bulk-memory` to disable the `bulk-memory-operations` proposal in `wasmedge` and `wasmedgec`.
  * Users can use the `disable-reference-types` to disable the `reference-types` proposal in `wasmedge` and `wasmedgec`.

Features:

* Added `WasmEdge` C API and shared library.
  * Developers can include the `wasmedge.h` and link the `libwasmedge_c.so` for compiling and running `WASM`.
  * Add CMake option `BUILD_SHARED_LIB` to enable compiling the shared library (`ON` by default).
  * The APIs about the ahead-of-time compiler will always return failed if the CMake option `BUILD_AOT_RUNTIME` is set as `OFF`.
* Added `common/version.h`: define the package version from `cmake`.
* Updated `Configure`.
  * Turned on the `reference-types` and `bulk-memory-operations` proposals by default.
  * Supports memory page limitation for limiting the largest available pages in memory instances.
* Added a function in `Log` to enable the debug logging level.
* Added global options with subcommands into `PO`.
* Added an API into `StoreManager` to list the registered module names.
* Added an API into `TableInstance` to grow table with `ref.null`.
* Updated `SIMD` implementation with the newest [SIMD proposal](https://github.com/webassembly/simd).
* Supported `AOT` compile cache.
  * Added `blake3` hash calculator to calculate hash for caching files.
* Added an API into `VM` for loading `WASM` module from `AST::Module`.

Fixed issues:

* Adjusted and fixed cmake issues.
  * Used `CMAKE_CURRENT_SOURCE_DIR` in this project for supporting to be as a submodule.
  * Assigned a default version number (`0.0.0-unreleased`) when getting the version from git describe failed.
  * Fixed `boost` include variable names.
* Fixed `WASI` `poll_oneoff`.
  * Allow `SIGINT` and `SIGTERM` while waiting for the file descriptor and check `SIGTERM` after `epoll`.
* Rearranged variables for CPU feature detection in `AOT` compiler.
* Fixed `Validator` errors.
  * Fixed the error in `br_table` for pushing wrong types into validation stack.
  * Fixed the error in `global_set` for iterating illegal indices.
* Fixed `Interpreter` errors.
  * Fixed the failed case that not returned the errors except `ErrCode::ExecutionFailed` when invoking the host functions.
  * Not to return success when the `ErrCode::Terminated` occurs.
* Fixed the unmapping size in the destructor of `MemoryInstance`.

Refactor:

* Merged the `CostTable` class into `Statistics`.
  * Simplified the API for getting and setting cost table.
  * Initialized the costs for every instruction as `1` by default.
* Merged the `Proposal` and `HostRegistration` configurations into `Configure`.
  * Adjusted the `Proposal` order.
* Applied the copy of `Configure` in `Loader`, `Validator`, `Interpreter`, and `VM` instead of passing by reference.
* Refactored the functions in the `StoreManager`.
  * Updated the templates of functions to register instances.
  * Forwarded the parameters to reduce moving.
* Refactored and used the `std::variant` to save space in `FunctionInstance`.
* Applied function parameter type checking when invoking a wasm function in `Interpreter`.
* Set the module instantiation as the anonymous active module in `Interpreter`.
* Added the `const` quantifier in `get` and `load` data functions of `MemoryInstance`.

Documentations:

* Added [release process](https://github.com/WasmEdge/WasmEdge/blob/master/ReleaseProcess.md) document.
* Added [contributing](https://github.com/WasmEdge/WasmEdge/blob/master/docs/CONTRIBUTING.md) document.
* Added [code of conduct](https://github.com/WasmEdge/WasmEdge/blob/master/docs/code_of_conduct.md) document.
* Added [roadmap](https://github.com/WasmEdge/WasmEdge/blob/master/docs/roadmap.md) document.
* Updated [external references](https://github.com/WasmEdge/WasmEdge/blob/master/docs/externref.md) document for the VM API changes.
* Updated the [WasmEdge ecosystem](https://github.com/WasmEdge/WasmEdge/blob/master/docs/ecosystem.md) document.
* Added scripts to generate witx documents.
  * Cherry-pick `wasi_ephemeral_sock` APIs from `wasi_snapshot_preview1`.

Tools:

* `wasmedge`: WebAssembly runtime (formerly `ssvm`)
  * Turned on the `bulk-memory-operations` and `reference-types` proposals by default.
    * Users can use the `disable-bulk-memory` to disable the `bulk-memory-operations` proposal.
    * Users can use the `disable-reference-types` to disable the `reference-types` proposal.
  * Updated for the `vm` API changes.
  * Return the exit code in command mode in forced terminated occurs in `WASI`.
* `wasmedgec`: WebAssembly AOT compiler (formerly `ssvmc`)
  * Turned on the `bulk-memory-operations` and `reference-types` proposals by default.
    * Users can use the `disable-bulk-memory` to disable the `bulk-memory-operations` proposal when compiling.
    * Users can use the `disable-reference-types` to disable the `reference-types` proposal when compiling.

Tests:

* Added AOT cache tests.
* Added memory page size limit tests.
* Updated the WASM spec tests.
  * Updated [WasmEdge-unittest](https://github.com/second-state/WasmEdge-unittest) and check out the newest test suites.
    * Updated the `SIMD` test data.
    * For the `WasmEdge 0.8.0`, we use the `wasm-dev-0.8.0` tag for the core tests and the `SIMD` proposal tests.
  * Adjusted the code architecture for core testing.
    * Combined the duplicated functions into the `SpecTest` class.
    * Split out the `spectest` host function definitions for importing repeatedly.
* Added `WasmEdge` C API tests.
  * Added unit tests for APIs in the `WasmEdge` shared library.
  * Applied WASM core tests for the `WasmEdge` shared library in both using `Interpreter` APIs and `VM` APIs.

### 0.7.3 (2021-01-22)

Features:

* Updated the `easylogging++` to v9.97.0.
  * Disabled the file logging.
* Initial supported the `WASI` host functions for old system (CentOS 6).
  * Updated the `WASI` subscription insterface.
  * Used `pipe` for old `GLIBC`.
* Added supporting of subcommand in `PO`.
* Provided options to toggle white lists of `ssvm_process` in `ssvm` tool.
  * `--allow-command COMMAND` to add a command into white list in `ssvm_process` host functions.
  * `--allow-command-all` to allow all commands in `ssvm_process` host functions.
* Added the documentation of [SSVM ecosystem](https://github.com/second-state/SSVM/blob/master/docs/ecosystem.md).

Fixed issues:

* Fixed the loading issues in `file manager`.
  * Refined performance and added error handling in `readBytes`.
  * Fixed `LEB128` and `ULEB128` decoding and error codes.
* Fixed security issues of executing commands in `ssvm_process` host functions.
  * Managed a white list for command execution.

Refactor:

* Used vector of instance instead of `std::unique_ptr` in AST nodes.
* Merged all instruction node classes.
  * Added `OpCode::Else` instruction.
  * Serialized the instruction sequences. Move out the block body of `If`, `Block`, and `Loop` instructions.
* Applied the proposal configuration checking in the loader phase.
  * Moved the `OpCode` and value type validation of proposal configuration checking to loader phase.
  * Fixed the logging message.
  * Added helper functions to clean codes of logging.
* Refactored the validator for instruction serialization.
  * Removed the duplicated proposal configuration checking done at the loader phase.
  * Serialized the instruction iterating when validating.
* Refactored the `Label` in `stack manager`.
  * `Label` will record the `from` instruction iterator that causes entering this label.
  * Removed the `next` instruction getter in `stack manager`.
* Refactored the instruction iterating mechanism in `interpreter`.
  * Used the `program counter` to iterate and execute the instructions.
  * Merged all switch cases of `OpCode`.
* Moved out `AOT` related proxy codes and helper functions in `interpreter` to dependent files.

Tools:

* Added `binfmt` supporting for `WASM` interpreter.
  * Please use the tool `tools/ssvm/ssvm-static` with the same arguments as `ssvm`.
* Provided `manylinux*` support for legacy operatoring systems
  * `manylinux1` is based on CentOS 5.9
  * `manylinux2010` is based on CentOS 6
  * `manylinux2014` is based on CentOS 7

Tests:

* Updated file manager tests for `LEB128` and `ULEB128` decoding.
* Updated AST tests for refactored AST nodes.
* Updated instruction tests for refactored instruction nodes.
* Added `PO` tests.
* Added `ssvm_process` tests.

### 0.7.2 (2020-12-17)

Features:

* Added a cmake option to toggle the compilation of `ssvm` and `ssvmr` tools.
  * This option is `ON` in default.
  * `cmake -DBUILD_TOOLS=Off` to disable the compilation of `tools/ssvm` folder when building.
* Applied the [Fixed-width SIMD](https://github.com/webassembly/simd) proposal.
  * Please refer to the [SIMD document](https://github.com/second-state/SSVM/blob/master/docs/simd.md) for more details.
* Provided options to toggle proposals for the compiler and runtime.
  * `--enable-bulk-memory` to enable bulk-memory operations proposal.
  * `--enable-reference-types` to enable reference types proposal.
  * `--enable-simd` to enable SIMD proposal.
  * `--enable-all` to enable all supported proposals.
* Supported `roundeven` intrinsic in LLVM 11.

Fixed issues:

* Used `std::filesystem::path` for all paths.
* Interpreter
  * Fixed `call_indirect` table index checking in the validation phase.
  * Removed redundant `reinterpret_cast` in interpreter.
* AOT compiler
  * Forced unalignment in load and store instructions in AOT.
  * Not to report error in `terminated` case.
* WASI
  * Updated size of `linkcount` to `u64`.

Refactor:

* Added `uint128_t` into `SSVM::ValVariant`.
  * Added number type `v128`.
* Added `SSVM::RefVariant` for 64bit-width reference variant.
* Refactor AOT for better performance.
  * Added code attribute in AOT to speed up normal execution.
  * Rewrote element-wise boolean operators.
  * Used vector type in stack and function for better code generation.
  * Rewrite `trunc` instructions for readability.

Tools:

* Deprecated `ssvmr` tool, since the functionalities are the same as `ssvm` tool.
  * Please use the tool `tools/ssvm/ssvm` with the same arguments.
* Combined the tools folder. All tools in `tools/ssvm-aot` are moved into `tools/ssvm` now.

Tests:

* Added Wasi test cases.
  * Added test cases for `args` functions.
  * Added test cases for `environ` functions.
  * Added test cases for `clock` functions.
  * Added test cases for `proc_exit` and `random_get`.
* Updated test suites and categorized them into proposals.
  * Added SIMD proposal test suite.
  * [Official test suite](https://github.com/WebAssembly/testsuite)
  * [SSVM unit test in proposals](https://github.com/second-state/ssvm-unittest/tree/wasm-core)

### 0.7.1 (2020-11-06)

Features:

* Applied the [reference types and bulk memory operations](https://webassembly.github.io/reference-types/core/) proposal for AOT.
* Support LLVM 11.

Refactor:

* Refactor symbols in AOT.
  * Removed the symbols in instances.
  * Added intrinsics table for dynamic linking when running a compiled wasm.
* Merged the program counter into `stack manager`.
* Added back the `OpCode::End` instruction.
* Refactored the validator workflow of checking expressions.
* Used `std::bitset` for VM configuration.
* Used `std::array` for cost table storage.
* Combined `include/support` into `include/common`.
  * Merged `support/castng.h` into `common/types.h`.
  * Merged `Measurement` into `Statistics`.
  * Renamed `support/time.h` into `common/timer.h`. Used standard steady clock instead.
  * Renamed `common/ast.h` into `common/astdef.h`.
  * Moved `common/ast/` to `ast/`.
  * Removed the `SSVM::Support` namespace.

Tests:

* Applied new test suite of the reference types and bulk memory operation proposal for AOT.

### 0.7.0 (2020-10-16)

Features:

* Applied the [reference types and bulk memory operations](https://webassembly.github.io/reference-types/core/) proposal.
  * Added the definition of reference types.
    * Added helper functions for function index to `funcref` conversions.
    * Added helper functions for reference to `externref` conversions.
  * Added the following new instructions.
    * Reference instructions:
      * ref.null
      * ref.is_null
      * ref.func
    * Table instructions:
      * table.get
      * table.set
      * table.init
      * elem.drop
      * table.copy
      * table.grow
      * table.size
      * table.fill
    * Memory instructions:
      * memory.init
      * data.drop
      * memory.copy
      * memory.fill
    * Parametric instructions:
      * select t
  * Updated implementation of the following instructions.
    * call_indirect
    * select
  * Applied the new definition of `data count section`, `data segment`, and `element segment`.
  * Applied validation for `data segment` and `element segment`.
  * Added the `data instance` and `element instance`.
  * Applied the new instantiation flow.

Refactor:

* Completed the enumeration value checking in the loading phase.
* Updated the value type definition.
  * `ValType` is updated to include `NumType` and `RefType`.
  * `NumType` is updated to include `i32`, `i64`, `f32`, and `f64`.
  * `RefType` is updated to include `funcref` and `externref`, which replaced the `ElemType`.
* Updated error codes according to the test suite for the reference types proposal.
* Extended validation context for recording `datas`, `elements`, and `refs`.
* Updated runtime structures.
  * Fixed minimum pages definition in `memory instance`.
  * Applied new definitions of `table instance`.
  * Extended `module instance` for placing `data instance` and `element instance`.
  * Extended `store` for owning `data instance` and `element instance`.
* Updated template typename aliasing in `interpreter`.

Tests:

* Applied new test suite for the proposal.
  * [Official test suite](https://github.com/WebAssembly/reference-types/tree/master/test/core)
  * [SSVM unit test for reference types](https://github.com/second-state/ssvm-unittest/tree/wasm-ref-types)
* Supported `funcref` and `externref` types parameters in core tests.
* Added `externref` tests for testing object binding and samples.
  * Please see the [document](https://github.com/second-state/SSVM/blob/master/docs/externref.md) for detail.

### 0.6.9 (2020-10-16)

Features:

* Added gas and instruction count measurement in AOT.

### 0.6.8 (2020-10-05)

Features:

* Supported loop parameters in AOT.
* Added optimization level settings in the AOT compiler.

Refactor:

* Applied page based allocation in `memory instance`, instead of preserving 4G at once.

Fixed Issues:

* Fixed error marking stdin, stdout, and stderr file descriptor as pre-opened when initializing WASI environment.
* Fixed `ssvm_process` error handling when execution commands.
  * Print error message when command not found or permission denied.
  * Fixed casting of return codes.

Tests:

* Split the core test to helper class for supporting AOT core tests in the future.

### 0.6.7 (2020-09-09)

This is a bug-fix release for the ssvm_process component.

Fixed Issues:

* Handle the large size writing to pipe in `ssvm_process`.

### 0.6.6 (2020-09-02)

Features:

* Add option for dumping LLVM IR in `ssvmc`.
* Add `SSVM_Process` configuration.
  * VM with this option will import `ssvm_process` host modules.
  * `ssvm_process` host functions are SSVM extension for executing commands.
  * This host module is to support wasm compiled from rust with [`rust_process_interface_library` crate.](https://github.com/second-state/rust_process_interface_library).
* Turn on `SSVM_Process` configuration in both `ssvmr` and `ssvm`.

Refactor:

* Apply `mprotect` memory boundary checking in `memory instance`.

Fixed Issues:

* Prevent undefined behavior on shift operations in interpreter and file manager.

### 0.6.5 (2020-08-21)

Features:

* Support WebAssembly reactor mode in both `ssvmr` and `ssvm`.

Refactor:

* Use `vector` instead of `deque` in `Validator`.

Fixed Issues:

* Fixed cost table to support 2-byte instructions.
* Resolved warnings about signed and unsigned comparing.
* Fixed printing error about hex strings in error messages.
* Corrected memory boundary logging in error messages.
* Ignore `SIGINT` when `ssvm` is forced interrupted.

Tests:

* Add ssvm-aot tests.

Tools:

* Updated `ssvm` interpreter.
  * `ssvm` provides interpreter mode of executing wasm.
  * The usage of `ssvm` is the same as `ssvmr`.
  * Added `STATIC_BUILD` mode for linking std::filesystem statically.

### 0.6.4 (2020-07-30)

This is a bug-fix release for the warnings.

Fixed Issues:

* Resolved warnings with compilation flag `-Wall`.
* Add `-Wall` flag in CMakeFile.

Refactor:

* Refactored instruction classes for supporting 2-byte instructions.
* Refined corresponding switch cases in validator, interpreter, and AOT.

### 0.6.3 (2020-07-23)

This is a bug-fix release for the wasi component.

Fixed Issues:

* Change the fd number remap mechanism from static offset to dynamic map.

### 0.6.2 (2020-07-22)

Features:

* New target support:
  * Add aarch64 target support for both ssvm-interpreter and ssvm-aot tools.
* Wasm spec 1.1 support:
  * Implement `multi-value return` proposal.
  * Implement `signed extension` and `saturated convert` instructions.
    * i32.extend8_s
    * i32.extend16_s
    * i64.extend8_s
    * i64.extend16_s
    * i64.extend32_s
    * i32.trunc_sat_f32_s
    * i32.trunc_sat_f32_u
    * i32.trunc_sat_f64_s
    * i32.trunc_sat_f64_u
    * i64.trunc_sat_f32_s
    * i64.trunc_sat_f32_u
    * i64.trunc_sat_f64_s
    * i64.trunc_sat_f64_u
* Wasm spec test suites support:
  * Add [ssvm-unittest](https://github.com/second-state/ssvm-unittest) toolkit for integrating wasm spec test suites.
  * Enable `assert_invalid` tests
* Wasi support:
  * Enable environ variables support:
    * add `--env` option for environment variables.
    * allow developers to append more environment variables from a given env list, e.g. `PATH=/usr/bin`, `SHELL=ZSH`.
  * Enable preopens support:
    * add `--dir` option for preopens directories.
    * allow developers to append more preopens directories from a given dir list, e.g. `/sandbox:/real/path`, `/sandbox2:/real/path2`.
* New Statistics API:
  * With statistics class, developers can get the following information after each execution:
    * Total execution time in `us`. (= `Wasm instruction execution time` + `Host function execution time`)
    * Wasm instruction execution time in `us`.
    * Host function execution time in `us`. A host function can be a evmc function like `evmc::storage_get`, a wasi function like `random_get`, or any customized host function.
    * Instruction count. (Total executed instructions in the previous round.)
    * Total gas cost. (Execution cost by applying ethereum-flavored wasm cost table.)
    * Instruction per second.
* Validator:
  * Support Wasm 1.1 instructions validation.
  * Support blocktype check which is used in multi-value return proposal.
* Logging system:
  * Support 2-byte instructions.

Refactor:

* Remove redundant std::move in return statements.

Fixed Issues:

* Fix std::filesystem link issue in ssvm-aot tool.
* Fix `-Wreorder` warnings in errinfo.h
* Fix several implementation errors in wasi functions.

Tools:

* CI: Update base image from Ubuntu 18.04 to Ubuntu 20.04

### 0.6.1 (2020-06-24)

Features:

* Error Logging System
  * Add information structures to print information when an error occurs.
  * Apply error logging in every phase.

Refactor:

* Internal tuple span mechanism
  * Apply C++20 `span` features instead of `std::vector &`.
* Internal string passing mechanism
  * Apply C++17 `std::string_view` for passing strings.
* Move enumeration definitions
  * Add string mapping of types, instructions, and AST nodes.
  * Move enumerations to SSVM top scope.
* Memory instance passing in host functions
  * Pass pointer instead of reference of memory instance to allow `nullptr`.

Fixed Issues:

* Instantiation Phase
  * Fixed boundary checking bugs when initializing data sections.
* Function invocation
  * Add dummy frame when invoking function from VM.

### 0.6.0 (2020-06-08)

Features:

* Building System
  * Add CMake option `SSVM_DISABLE_AOT_RUNTIME` to disable building ahead of time compilation mode.
* Wasm AST
  * Add support of multiple partitions of sections in wasm module.
* AOT
  * Add SSVM-AOT tools.

Tools:

* SSVM-AOT
  * Enable to compile and run separately.
  * Enable to run compiled module and normal module with the interpreter.

Refactor:

* Internal tuple span mechanism
  * Apply C++20 `span` features in host functions.
* Internal error handling mechanism
  * Apply non-exception version of `expected`.
* Refine CMake files
  * Update file copying macro in `CMakeFile` to support recursively copying.
  * Refine include paths and dependencies in every static library.
  * Modularize static libraries to be included as submodules easier.
* Interpreter
  * Use function address in `Store` for invoking instead of the exported function name.
  * Support invocation of a host function.
* Host functions
  * Return `Expect` instead of `ErrCode` in host functions.
  * Return function return values in `Expect` class rather than in function parameter.
* New VM APIs
  * Add routine to invoke a function of registered and named module in `Store`.
  * Removed old `executor` and use `interpreter` instead.
  * Renamed `ExpVM` to `VM` and removed the old one.
  * Apply new `VM` to all tools.
* AOT
  * Integrated into new VM API and HostFunctions
  * Generate minimum machine code for `nearestint` instructions.

Fixed Issues:

* Loader
  * Add checking Wasm header and version when loading.
* Validation
  * Fix `export section` checking to support `""` function name.
  * Fix type transforming when function invocation and return.
* Runtime Data Structure
  * Fix the wrong table resizing when initialization in `table instance`.
* Interpreter
  * Instantiation
    * Fix instantiation steps of `data` and `element sections`.
    * Check `memory` and `table instances` boundary according to Wasm spec.
    * Not to replace data in `memory` and `table instances` until all checkings were done.
  * Engine
    * Fix wrong arity assignment in `loop` instruction.
    * Fix wrong answer issue in `trunc` and `clz` instructions.
    * Fix logic of `div` instruction in both integer and floating-point inputs.
    * Fix wrong handling of `NaN` operand in `min` and `max` instructions.
    * Add dummy frame before function invocation according to Wasm spec.
    * Add memory boundary checking when loading value in `memory` instructions.
* AOT
  * Fix wrong handling of the minimum operand in `mod` instructions.
  * Fix wrong handling of `NaN` operand in `min` and `max` instructions.

Tests:

* Remove `ssvm-evmc` tests.
* (Experimental) Add unit tests for C++ `span` feature.

Deprecated:

* SSVM-Proxy is removed.
* SSVM-EVMC is removed.
  * [SSVM-EVMC](https://github.com/second-state/ssvm-evmc) is separated from this project as an independent repository.

### 0.5.1 (2020-04-09)

SSVM 0.5.1 is a bug-fix release from 0.5.0.

* Issues:
  * Set correct reset timing of the interpreter.
  * Fix data copying in table instance in the instantiation phase.
  * Fix label popping in stack manager.

### 0.5.0 (2020-04-01)

Features:

* Ethereum environment interface
  * Implemented all EEI functions.
  * For more details, please refer to [Ewasm functions design document](docs/evm/design_document.md)
* Validation
  * Completed validations for wasm sections.
  * Completed checkings in const expressions.
* Runtime Wasm module registering
  * WASM modules can be registered into `Store` for importing.
  * Host modules, which may contain host functions and `global`s, can be registered into `Store`.
* (Experimental) New VM APIs
  * New VM is refactoring from legacy’s VM and provides a rapidly running process for WASM.
  * Export `Store` for external access.
* Node.js addon
  * Integrate SSVM with Node.js Addon API.
  * [SSVM Node.js addon](https://github.com/second-state/ssvm-napi) is separated from this project as an independent repository.

Refactor:

* Code structure layout
  * Create `common` namespace for cross-component data structures and type definitions.
  * Extract AST structures from ast to `common`.
  * Extract duplicate enumerations to `common`.
  * Collects all error code classes into `common`.
* Internal error handling mechanism
  * Apply C++ p0323r9 `expected` features
  * Add several helper functions for wrapping return values with error code.
* Wasm loader
  * Simplify workflow.
  * Take a wasm input and return an `AST` object directly.
* Wasm validator
  * Simplify workflow.
  * Take an `AST` object and return the results.
  * Rename `validator/vm` to `formchecker`.
* Refine runtime data structure
  * Extract `instance`s, `host function`s, `stack manager`, and `store manager` classes to `runtime` folder.
  * Extract `frame`, `label`, and `value` entry classes into `stack manager`.
  * Delete redundant checks in `stack manager`. All of these checks are verified in the validation stage.
  * Add `ImportObj` class for handling the host modules registration.
* Interpreter
  * Create `interpreter` namespace.
  * Extract `executor` class to `interpreter`.
  * Add instantiation methods for registering host modules.
* Host functions
  * Create `host` namespace.
  * Extract `EEI`, `Wasi-core`, and `ONNC` host functions to `host`.
  * Make host functions construction in host modules.
  * Extract `host environment`s from `environment manager` to respective `host module`s.
* Refactoring from legacy VM.
  * Simplify workflow. Provide two approaches for invoking a wasm function.
    * All-in-one way: Calling `runWasmFile` can instantiate and invoke a wasm function directly.
    * Step-by-step way: Calling `loadWasm`, `validate`, `instantiate`, `execute` sequentially can make developers control the workflow manually.
  * External access APIs
    * Access `export`ed wasm functions.
    * Export `Store`.
    * Export measurement data class including instruction counter, timer, and cost meter.
  * Provide registration API for wasm modules and host modules.
  * Extract `host environment`s of `EEI` and `Wasi-core` into respective `host module`s.
  * Apply experimental VM to `ssvm-proxy` and `ssvm-evmc` tools.

Tools:

* Remove unused ssvm-evm
  * `ssvm-evm` is replaced by `ssvm-evmc`.
* (Experimental) Add sub-project `ssvm-aot`
  * `ssvm-aot` provides ahead-of-time(AOT) compilation mechanism for general wasm applications.

Tests:

* Remove redundant `ssvm-evm` tests.
* (Experimental) Add integration tests for `ssvm-aot`.
* (Experimental) Add unit tests for C++ `expected` feature.
* Move `AST` tests to the test top folder.

Fixed issues:

* Ethereum Environment Interface
  * Fix function signatures.
  * Return `fail` instead of `revert` when the execution state is `out of gas`.
  * Handle memory edge case when loading and storing from memory instance.
  * Add missing check for evmc flags.
  * Set running code to evmc environment.
* Complete import matching when instantiation in the interpreter.
* Fix lost of validation when importing `global`s.

### 0.4.0 (2020-01-17)

Features:

* Ethereum environment interface implementation
  * Add EVMC library.
  * [Ewasm functions implemented](docs/evm/design_document.md)
  * Update gas costs of Ewasm functions.

Refactor:

* Host functions:
  * Use the template to generate wasm function type of host function body.
  * Move function module name and function name to host function class.

Tools:

* Sub-project EVM with evmc
  * SSVM-EVMC integrates EVMC and Ethereum Environment Interface(EEI).
  * SSVM-EVMC is a shared library for EVMC-compatible clients.

Tests:

* ERC20 contracts for SSVM-EVMC
  * Create an example VM for testing.
  * Test the following functionalities of ERC20 contracts:
    * Deploy ERC20 contract
    * Check balance
    * Check total supply
    * Transfer
    * Approve
    * Check allowance

### 0.3.2 (2020-01-09)

Fixed issues:

* Handle empty length of memory in `vm_snapshot`.
* Correct error message when execution failed in SSVM proxy mode.

### 0.3.1 (2020-01-07)

Fixed issues:

* Change the naming style of JSON format in SSVM proxy mode
  * Use snake case for the keys of JSON files instead
* Change the arguments and return value formats.
  * Add `argument_types` and `return_types` in input JSON format.
* Expand home directory path
  * Accept ~ in the file path

### 0.3.0 (2019-12-27)

Features:

* WebAssembly Validation
  * Implement the Wasm Validation mechanism. SSVM will validate wasm modules before execution.
* Snapshot and restore execution state
  * SSVM provides restore mechanism from the previous execution state.
  * SSVM provides a snapshot mechanism to dump the current execution state.
* [JSON interface Spec](docs/ssvm-proxy/design_document.md)
  * Initialize and set up SSVM via input JSON format.
  * Retrieve execution results via output JSON format.

Tools:

* Sub-project RPC service proxy mode
  * SSVM-PROXY is a component of [SSVMRPC service](https://github.com/second-state/SSVMRPC).
  * SSVM-PROXY can archive current execution states and serialize these data into output JSON format.
  * SSVM-PROXY can restore previous program states from input JSON format.

### 0.2.0 (2019-12-18)

Features:

* Native Cost Metering
  * SSVM provides CostTab for each instruction including Wasm, Wasi, Ewasm.
  * With this feature, users can set the cost limit for measuring the execution cost.
* Built-in performance timer
  * TimeRecord collects execution time for the performance analysis.
  * TimeRecord supports multiple timers.
  * SSVM also provides Wasi timer API for developers to customize TimeRecord.
* Multiple Virtual Machine Environment
  * Wasm mode: Support general Wasm program.
  * Wasi mode: In addition to Wasm mode, this mode contains basic Wasi functions like print.
  * QITC mode: In addition to Wasi mode, this mode is designed for ONNC runtime to execute AI models by leveraging Qualcomm Hexagon SDK.
  * Ewasm mode: In addition to Wasm mode, this mode is designed for Ethereum flavor WebAssembly.
* Start functions enhancement
  * Support start function assignment. This makes users invoke an exported function with a given function name.
  * Support start function arguments and return value. This makes users can insert arguments and retrieve result after execution.
* Simple statistics output
  * Dump total execution time and instruction per second for benchmarking.
  * Print used gas costs for Ewasm mode.
  * Print storage and return values.

Tools:

* Sub-project Qualcomm Innovate in Taiwan Challenge(a.k.a QITC) 2019
  * SSVM-QITC enables AI model execution by integrating [ONNC](https://github.com/ONNC/onnc) runtime and Qualcomm Hexagon SDK.
  * With this tool, users can run AI model inference within a WebAssembly Virtual Machine.
* Sub-project Ethereum
  * SSVM-EVM integrates the Ethereum Environment Interface(EEI) as a WebAssembly extension.
  * With this tool, users can run blockchain applications, which are compiled into Ewasm bytecodes.
* Sub-project General Wasi Support
  * SSVM tool provides basic Wasi functions support, such as print function.

### 0.1.0 (2019-11-29)

Features:

* Lexer: Support full wasm bytecode format
* AST: Be able to load a wasm module
* Instantiate: Support wasm module instantiation

Runtime:

* Support Wasi-core functions
* Support Ewasm functions

Test:

* Support ERC20 token contracts
