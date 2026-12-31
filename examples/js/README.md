# Examples for running JavaScript in WasmEdge

These examples showcase how to run JavaScript programs with the WasmEdge binary tools. WasmEdge provides [a lightweight sandbox](https://www.secondstate.io/articles/run-javascript-in-webassembly-with-wasmedge/) for running and managing JavaScript applications. More examples are available in [this Github repo](https://github.com/second-state/wasmedge-quickjs/).

## Get wasmedge_quickjs.wasm from the wasmedge-quickjs repo

The `wasmedge_quickjs.wasm` can be found on the [wasmedge-quickjs release page](https://github.com/second-state/wasmedge-quickjs/releases)

## Basic examples

The `wasmedge_quickjs.wasm` is a JavaScript interpreter compiled into WebAssembly. Below is a very simple JavaScript example in WasmEdge.

```bash
$ wasmedge --dir .:. wasmedge_quickjs.wasm hello.js 1 2 3
Hello 1 2 3
```

You can run an interactive JavaScript terminal (read-eval-print loop, or REPL) from the WasmEdge CLI. It needs the `modules` directory, so download `modules.zip` from the same release and unpack it in the current directory first.

```bash
$ unzip modules.zip
$ wasmedge --dir .:. wasmedge_quickjs.wasm repl.js
QuickJS - Type "\h" for help
qjs >
```

## Learn more

[Running JavaScript in WebAssembly with WasmEdge](https://www.secondstate.io/articles/run-javascript-in-webassembly-with-wasmedge/)

[The WasmEdge QuickJS runtime project](https://github.com/second-state/wasmedge-quickjs/)

* [Simple JavaScript examples](https://github.com/second-state/wasmedge-quickjs/tree/main/)
* [Embed JavaScript in Rust](https://github.com/second-state/wasmedge-quickjs/tree/embed_in_rust/)
* [Native host functions in JavaScript](https://github.com/second-state/wasmedge-quickjs/tree/host_func/)
