// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/configure.h"
#include "common/errinfo.h"
#include "common/filesystem.h"
#include "experimental/span.hpp"
#include "loader/loader.h"
#include "runtime/instance/module.h"
#include "validator/validator.h"
#include "vm/vm.h"
#include "llvm/codegen.h"
#include "llvm/compiler.h"

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <array>
#include <iostream>
#include <string_view>
#include <vector>

namespace {

using namespace std::literals;

char Module1Path[] = "mixcallTestData/module1.wasm";
char Module1UniPath[] = "mixcallTestData/module1-uni.wasm";
char Module2Path[] = "mixcallTestData/module2.wasm";
char Module2UniPath[] = "mixcallTestData/module2-uni.wasm";

void HexToFile(cxx20::span<const uint8_t> Wasm, const char *Path) {
  std::ofstream TFile(WasmEdge::u8path(Path), std::ios_base::binary);
  TFile.write(reinterpret_cast<const char *>(Wasm.data()),
              static_cast<std::streamsize>(Wasm.size()));
  TFile.close();
}

class HostPrintI32 : public WasmEdge::Runtime::HostFunction<HostPrintI32> {
public:
  WasmEdge::Expect<void> body(const WasmEdge::Runtime::CallingFrame &,
                              uint32_t Val) {
    using namespace std::string_view_literals;
    fmt::print("-- Host Function: print I32 {}\n"sv, Val);
    return {};
  }
};

class HostPrintF64 : public WasmEdge::Runtime::HostFunction<HostPrintF64> {
public:
  WasmEdge::Expect<void> body(const WasmEdge::Runtime::CallingFrame &,
                              double Val) {
    using namespace std::string_view_literals;
    fmt::print("-- Host Function: print F64 {}\n"sv, Val);
    return {};
  }
};

class HostModule : public WasmEdge::Runtime::Instance::ModuleInstance {
public:
  HostModule() : ModuleInstance("host") {
    addHostFunc("host_printI32", std::make_unique<HostPrintI32>());
    addHostFunc("host_printF64", std::make_unique<HostPrintF64>());
  }
  ~HostModule() noexcept override = default;
};

bool compileModule(const WasmEdge::Configure &Conf, std::string_view InPath,
                   std::string_view OutPath) {
  WasmEdge::Loader::Loader Load(Conf);
  WasmEdge::Validator::Validator Valid(Conf);
  WasmEdge::LLVM::Compiler Compiler(Conf);
  WasmEdge::LLVM::CodeGen CodeGen(Conf);

  std::vector<WasmEdge::Byte> Data;
  std::unique_ptr<WasmEdge::AST::Module> Module;
  return Compiler.checkConfigure()
      .and_then([&]() noexcept { return Load.loadFile(InPath); })
      .and_then([&](auto Result) noexcept {
        Data = std::move(Result);
        return Load.parseModule(InPath);
      })
      .and_then([&](auto Result) noexcept {
        Module = std::move(Result);
        return Valid.validate(*Module);
      })
      .and_then([&]() noexcept {
        return Compiler.compile(*Module,
                                WasmEdge::LLVM::Compiler::Consumer::CodeGen);
      })
      .and_then([&](auto Result) noexcept {
        return CodeGen.codegen(Data, std::move(Result), OutPath);
      })
      .has_value();
}

// `module1` calls `module2` and the host module, with either the callee or the
// caller compiled into AOT mode and the other one interpreted.
TEST(MixCallTest, CallAcrossModes) {
  // (module
  //   (type $type0 (;0;) (func (param i32 i32)))
  //   (type $type1 (;1;) (func (param f64 f64)))
  //   (type $type2 (;2;) (func (param i32)))
  //   (type $type3 (;3;) (func (param f64)))
  //   (import "module" "impl_printAdd"
  //     (func $impl_printAdd (;0;) (type $type0)))
  //   (import "module" "impl_printDiv"
  //     (func $impl_printDiv (;1;) (type $type1)))
  //   (import "host" "host_printI32" (func $host_printI32 (;2;) (type $type2)))
  //   (import "host" "host_printF64" (func $host_printF64 (;3;) (type $type3)))
  //   (export "printAdd" (func 4))
  //   (export "printDiv" (func 5))
  //   (export "printI32" (func 6))
  //   (export "printF64" (func 7))
  //   (func (;4;) (type $type0) (param i32 i32)
  //     local.get 0
  //     local.get 1
  //     call $impl_printAdd
  //   )
  //   (func (;5;) (type $type1) (param f64 f64)
  //     local.get 0
  //     local.get 1
  //     call $impl_printDiv
  //   )
  //   (func (;6;) (type $type2) (param i32)
  //     local.get 0
  //     call $host_printI32
  //   )
  //   (func (;7;) (type $type3) (param f64)
  //     local.get 0
  //     call $host_printF64
  //   )
  // )
  std::array<WasmEdge::Byte, 354> Module1Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x13, 0x04, 0x60,
      0x02, 0x7f, 0x7f, 0x00, 0x60, 0x02, 0x7c, 0x7c, 0x00, 0x60, 0x01, 0x7f,
      0x00, 0x60, 0x01, 0x7c, 0x00, 0x02, 0x59, 0x04, 0x06, 0x6d, 0x6f, 0x64,
      0x75, 0x6c, 0x65, 0x0d, 0x69, 0x6d, 0x70, 0x6c, 0x5f, 0x70, 0x72, 0x69,
      0x6e, 0x74, 0x41, 0x64, 0x64, 0x00, 0x00, 0x06, 0x6d, 0x6f, 0x64, 0x75,
      0x6c, 0x65, 0x0d, 0x69, 0x6d, 0x70, 0x6c, 0x5f, 0x70, 0x72, 0x69, 0x6e,
      0x74, 0x44, 0x69, 0x76, 0x00, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x0d,
      0x68, 0x6f, 0x73, 0x74, 0x5f, 0x70, 0x72, 0x69, 0x6e, 0x74, 0x49, 0x33,
      0x32, 0x00, 0x02, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x0d, 0x68, 0x6f, 0x73,
      0x74, 0x5f, 0x70, 0x72, 0x69, 0x6e, 0x74, 0x46, 0x36, 0x34, 0x00, 0x03,
      0x03, 0x05, 0x04, 0x00, 0x01, 0x02, 0x03, 0x07, 0x2d, 0x04, 0x08, 0x70,
      0x72, 0x69, 0x6e, 0x74, 0x41, 0x64, 0x64, 0x00, 0x04, 0x08, 0x70, 0x72,
      0x69, 0x6e, 0x74, 0x44, 0x69, 0x76, 0x00, 0x05, 0x08, 0x70, 0x72, 0x69,
      0x6e, 0x74, 0x49, 0x33, 0x32, 0x00, 0x06, 0x08, 0x70, 0x72, 0x69, 0x6e,
      0x74, 0x46, 0x36, 0x34, 0x00, 0x07, 0x0a, 0x21, 0x04, 0x08, 0x00, 0x20,
      0x00, 0x20, 0x01, 0x10, 0x00, 0x0b, 0x08, 0x00, 0x20, 0x00, 0x20, 0x01,
      0x10, 0x01, 0x0b, 0x06, 0x00, 0x20, 0x00, 0x10, 0x02, 0x0b, 0x06, 0x00,
      0x20, 0x00, 0x10, 0x03, 0x0b, 0x00, 0x8e, 0x01, 0x04, 0x6e, 0x61, 0x6d,
      0x65, 0x01, 0x3d, 0x04, 0x00, 0x0d, 0x69, 0x6d, 0x70, 0x6c, 0x5f, 0x70,
      0x72, 0x69, 0x6e, 0x74, 0x41, 0x64, 0x64, 0x01, 0x0d, 0x69, 0x6d, 0x70,
      0x6c, 0x5f, 0x70, 0x72, 0x69, 0x6e, 0x74, 0x44, 0x69, 0x76, 0x02, 0x0d,
      0x68, 0x6f, 0x73, 0x74, 0x5f, 0x70, 0x72, 0x69, 0x6e, 0x74, 0x49, 0x33,
      0x32, 0x03, 0x0d, 0x68, 0x6f, 0x73, 0x74, 0x5f, 0x70, 0x72, 0x69, 0x6e,
      0x74, 0x46, 0x36, 0x34, 0x02, 0x29, 0x08, 0x00, 0x02, 0x00, 0x00, 0x01,
      0x00, 0x01, 0x02, 0x00, 0x00, 0x01, 0x00, 0x02, 0x01, 0x00, 0x00, 0x03,
      0x01, 0x00, 0x00, 0x04, 0x02, 0x00, 0x00, 0x01, 0x00, 0x05, 0x02, 0x00,
      0x00, 0x01, 0x00, 0x06, 0x01, 0x00, 0x00, 0x07, 0x01, 0x00, 0x00, 0x04,
      0x1d, 0x04, 0x00, 0x05, 0x74, 0x79, 0x70, 0x65, 0x30, 0x01, 0x05, 0x74,
      0x79, 0x70, 0x65, 0x31, 0x02, 0x05, 0x74, 0x79, 0x70, 0x65, 0x32, 0x03,
      0x05, 0x74, 0x79, 0x70, 0x65, 0x33};
  // (module
  //   (type $type0 (;0;) (func (param i32)))
  //   (type $type1 (;1;) (func (param f64)))
  //   (type (;2;) (func (param i32 i32)))
  //   (type (;3;) (func (param f64 f64)))
  //   (import "host" "host_printI32" (func $host_printI32 (;0;) (type $type0)))
  //   (import "host" "host_printF64" (func $host_printF64 (;1;) (type $type1)))
  //   (export "impl_printAdd" (func 2))
  //   (export "impl_printDiv" (func 3))
  //   (func (;2;) (type 2) (param i32 i32)
  //     local.get 0
  //     local.get 1
  //     i32.add
  //     call $host_printI32
  //   )
  //   (func (;3;) (type 3) (param f64 f64)
  //     local.get 0
  //     local.get 1
  //     f64.div
  //     call $host_printF64
  //   )
  // )
  std::array<WasmEdge::Byte, 217> Module2Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x13, 0x04, 0x60,
      0x01, 0x7f, 0x00, 0x60, 0x01, 0x7c, 0x00, 0x60, 0x02, 0x7f, 0x7f, 0x00,
      0x60, 0x02, 0x7c, 0x7c, 0x00, 0x02, 0x2b, 0x02, 0x04, 0x68, 0x6f, 0x73,
      0x74, 0x0d, 0x68, 0x6f, 0x73, 0x74, 0x5f, 0x70, 0x72, 0x69, 0x6e, 0x74,
      0x49, 0x33, 0x32, 0x00, 0x00, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x0d, 0x68,
      0x6f, 0x73, 0x74, 0x5f, 0x70, 0x72, 0x69, 0x6e, 0x74, 0x46, 0x36, 0x34,
      0x00, 0x01, 0x03, 0x03, 0x02, 0x02, 0x03, 0x07, 0x21, 0x02, 0x0d, 0x69,
      0x6d, 0x70, 0x6c, 0x5f, 0x70, 0x72, 0x69, 0x6e, 0x74, 0x41, 0x64, 0x64,
      0x00, 0x02, 0x0d, 0x69, 0x6d, 0x70, 0x6c, 0x5f, 0x70, 0x72, 0x69, 0x6e,
      0x74, 0x44, 0x69, 0x76, 0x00, 0x03, 0x0a, 0x15, 0x02, 0x09, 0x00, 0x20,
      0x00, 0x20, 0x01, 0x6a, 0x10, 0x00, 0x0b, 0x09, 0x00, 0x20, 0x00, 0x20,
      0x01, 0xa3, 0x10, 0x01, 0x0b, 0x00, 0x4e, 0x04, 0x6e, 0x61, 0x6d, 0x65,
      0x01, 0x1f, 0x02, 0x00, 0x0d, 0x68, 0x6f, 0x73, 0x74, 0x5f, 0x70, 0x72,
      0x69, 0x6e, 0x74, 0x49, 0x33, 0x32, 0x01, 0x0d, 0x68, 0x6f, 0x73, 0x74,
      0x5f, 0x70, 0x72, 0x69, 0x6e, 0x74, 0x46, 0x36, 0x34, 0x02, 0x15, 0x04,
      0x00, 0x01, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x02, 0x02, 0x00, 0x00,
      0x01, 0x00, 0x03, 0x02, 0x00, 0x00, 0x01, 0x00, 0x04, 0x0f, 0x02, 0x00,
      0x05, 0x74, 0x79, 0x70, 0x65, 0x30, 0x01, 0x05, 0x74, 0x79, 0x70, 0x65,
      0x31};
  HexToFile(Module1Wasm, Module1Path);
  HexToFile(Module2Wasm, Module2Path);
  for (const bool CompileCaller : {false, true}) {
    SCOPED_TRACE(CompileCaller ? "AOT calls interpreter"sv
                               : "interpreter calls AOT"sv);
    WasmEdge::Configure Conf;
    Conf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);
    HostModule HostMod;
    WasmEdge::VM::VM VM(Conf);
    std::vector<WasmEdge::ValVariant> FuncArgs;
    std::vector<WasmEdge::ValType> FuncArgTypes;

    const char *CallerPath = Module1Path;
    const char *CalleePath = Module2Path;
    if (CompileCaller) {
      EXPECT_TRUE(compileModule(Conf, Module1Path, Module1UniPath));
      CallerPath = Module1UniPath;
    } else {
      EXPECT_TRUE(compileModule(Conf, Module2Path, Module2UniPath));
      CalleePath = Module2UniPath;
    }

    // Register `module2` and the host module, then instantiate `module1`.
    EXPECT_TRUE(VM.registerModule(HostMod));
    EXPECT_TRUE(VM.registerModule("module", CalleePath));
    EXPECT_TRUE(VM.loadWasm(CallerPath));
    EXPECT_TRUE(VM.validate());
    EXPECT_TRUE(VM.instantiate());

    // Check that only the compiled module holds compiled functions.
    const auto *CalleeMod = VM.getStoreManager().findModule("module");
    const auto *CallerMod = VM.getActiveModule();
    ASSERT_NE(CalleeMod, nullptr);
    ASSERT_NE(CallerMod, nullptr);
    const auto *Callee = CalleeMod->findFuncExports("impl_printAdd");
    const auto *Caller = CallerMod->findFuncExports("printAdd");
    ASSERT_NE(Callee, nullptr);
    ASSERT_NE(Caller, nullptr);
    EXPECT_EQ(Callee->isCompiledFunction(), !CompileCaller);
    EXPECT_EQ(Caller->isCompiledFunction(), CompileCaller);

    // Run `printAdd`
    FuncArgs = {uint32_t(1234), uint32_t(5678)};
    FuncArgTypes = {WasmEdge::TypeCode::I32, WasmEdge::TypeCode::I32};
    auto Ret = VM.execute("printAdd", FuncArgs, FuncArgTypes);
    EXPECT_TRUE(Ret);
    EXPECT_EQ((*Ret).size(), 0);

    // Run `printDiv`
    FuncArgs = {double(9876.0), double(4321.0)};
    FuncArgTypes = {WasmEdge::TypeCode::F64, WasmEdge::TypeCode::F64};
    Ret = VM.execute("printDiv", FuncArgs, FuncArgTypes);
    EXPECT_TRUE(Ret);
    EXPECT_EQ((*Ret).size(), 0);

    // Run `printI32`
    FuncArgs = {uint32_t(87654321)};
    FuncArgTypes = {WasmEdge::TypeCode::I32};
    Ret = VM.execute("printI32", FuncArgs, FuncArgTypes);
    EXPECT_TRUE(Ret);
    EXPECT_EQ((*Ret).size(), 0);

    // Run `printF64`
    FuncArgs = {double(5566.1122)};
    FuncArgTypes = {WasmEdge::TypeCode::F64};
    Ret = VM.execute("printF64", FuncArgs, FuncArgTypes);
    EXPECT_TRUE(Ret);
    EXPECT_EQ((*Ret).size(), 0);
  }
}

} // namespace
