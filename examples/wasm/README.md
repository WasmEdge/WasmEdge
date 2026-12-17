# Examples with the WasmEdge binary tools

This folder contains the example WASM files which can be executed by the WasmEdge binary tools.

## Compile WAT to WASM

Most of the following examples are handwritten in WAT format. You can use [WABT tool](https://github.com/WebAssembly/wabt) to compile it to the WASM format.

```bash
wat2wasm add.wat # This will generate add.wasm
wat2wasm fibonacci.wat # This will generate fibonacci.wasm
wat2wasm factorial.wat # This will generate factorial.wasm
```

## Add two numbers

The `add.wat` is a handwritten WebAssembly script to add two given numbers. It is compiled into WebAssembly using the [WABT tool](https://github.com/WebAssembly/wabt). The following example computes the result of (1+2).

```bash
$ wasmedge --reactor add.wasm add 1 2
3
```

## Calculate Fibonacci Number

The `fibonacci.wat` is a handwritten WebAssembly script to compute the Fibonacci sequence. It is compiled into WebAssembly using the [WABT tool](https://github.com/WebAssembly/wabt). The following example computes the 8th Fibonacci number.

```bash
$ wasmedge --reactor fibonacci.wasm fib 8
34
```

## Calculate the N factorial

The `factorial.wat` is a handwritten WebAssembly script to compute factorial numbers. It is compiled into WebAssembly using the [WABT tool](https://github.com/WebAssembly/wabt). The following example computes `12!`

```bash
$ wasmedge --reactor factorial.wasm fac 12
479001600
```

## Hello World

The `hello.wasm` example is built from the Rust application in `examples/wasm/hello`.

### Build from source

[Install Rust with rustup](https://www.rust-lang.org/tools/install), then run these commands from the repository root:

```bash
cd examples/wasm/hello
rustup target add wasm32-wasip1
cargo build --offline --release --target=wasm32-wasip1
```

Run the following commands from the same directory:

```bash
# Run it in the interpreter mode
$ wasmedge target/wasm32-wasip1/release/hello.wasm WasmEdge 1 2 3
hello
WasmEdge
1
2
3

# Run it in the AOT mode
$ wasmedge compile --optimize=2 target/wasm32-wasip1/release/hello.wasm hello.aot.wasm
$ wasmedge --run-mode=aot hello.aot.wasm WasmEdge 1 2 3
hello
WasmEdge
1
2
3
```
