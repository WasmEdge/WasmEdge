# WasmEdge WASI-Crypto example

This is an example for demonstrate how to use wasi-crypto plugin of WasmEdge in Rust which is adopted from wasi-crypto tests.

## Prerequisites

### Install Rust

Follow the instructions below to install rust and wasm32-wasip1 target.

```bash
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh
rustup target add wasm32-wasip1
```

### Install WasmEdge and WASI-crypto plugin

Note that if you install WasmEdge using install script, you need to download `wasi-crypto` plugin from [release page](https://github.com/WasmEdge/WasmEdge/releases/) and put it into `$HOME/.wasmedge/plugin/`.

Starting with the 0.19.0 release, the prebuilt plugin loads OpenSSL 3.5 or later
from the host. Install the package providing an OpenSSL 3.5 `libcrypto.so.3` on
Linux, such as the one in Debian 13, Ubuntu 26.04, or AlmaLinux 9, or run
`brew install openssl@3` on macOS (Apple Silicon only). With an older OpenSSL, such
as the 3.0 in Ubuntu 22.04, Ubuntu 24.04, and Debian 12, the plugin logs an error
and disables its modules. Restart processes using the plugin after updating OpenSSL
so they load the patched library.

Or you can build wasmedge from scratch with wasi-crypto plugin enabled. The build
requires the OpenSSL 3.5 development files; set `OPENSSL_ROOT_DIR` when they are not
the system default.

```bash
git clone https://github.com/WasmEdge/WasmEdge.git --depth 1
cd WasmEdge
mkdir build; cd build
cmake .. -DWASMEDGE_PLUGIN_WASI_CRYPTO=ON
make
# to tell wasmedge where to find wasi-crypto plugin.
export WASMEDGE_PLUGIN_PATH=$PWD/plugins/wasi_crypto
# compiled wasmedge is located in: ./tools/wasmedge/wasmedge
```

## Build the example

```bash
cargo b --target wasm32-wasip1
```

Then we get `target/wasm32-wasip1/debug/wasi-crypto-example.wasm`.

## Run the example

We can run this example with `wasmedge` like

```bash
wasmedge target/wasm32-wasip1/debug/wasi-crypto-example.wasm
```

This example should run successfully and print out the signatures as follows.

```bash
[src/main.rs:20] decode(encoded) = "9D92E9FDCA3DDF2E1DDCA1E3B7A79A250B6E4AFFCABF5F9FF4D960B152AB8300E9EB978BD3DA89C42BBFE5A2C2AEB0AF1DD178FB4BCD0833B587D118F59BBB4D"
[src/main.rs:21] decode(export_sig) = "9D92E9FDCA3DDF2E1DDCA1E3B7A79A250B6E4AFFCABF5F9FF4D960B152AB8300E9EB978BD3DA89C42BBFE5A2C2AEB0AF1DD178FB4BCD0833B587D118F59BBB4D"
```
