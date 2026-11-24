// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "helper.h"

#include "common/types.h"
#include "runtime/callingframe.h"
#include "runtime/instance/module.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WASINN {

#ifdef WASMEDGE_PLUGIN_WASI_NN_BACKEND_CHATTTS
TEST(WasiNNChatTTSTest, Backend) {
  // Create the wasi_nn module instance.
  auto NNMod = createModule();
  ASSERT_TRUE(NNMod);

  // Create the calling frame with memory instance.
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(60000)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  // Load the files.
  std::string Prompt = "This is test prompt.";
  std::vector<uint8_t> TensorData(Prompt.begin(), Prompt.end());
  std::string config =
      "{\"prompt\":\"[oral_2][laugh_0][break_6]\",\"spk_emb\":\"random\","
      "\"temperature\":0.5,\"top_k\":0,\"top_p\":0.9}";
  std::vector<uint8_t> ConfigData(config.begin(), config.end());

  std::vector<uint32_t> TensorDim{1};
  uint32_t BuilderPtr = UINT32_C(0);
  uint32_t LoadEntryPtr = UINT32_C(0);
  uint32_t SetInputEntryPtr = UINT32_C(0);
  uint32_t OutBoundPtr = UINT32_C(61000) * UINT32_C(65536);
  uint32_t StorePtr = UINT32_C(65536);

  // Return value.
  std::array<WasmEdge::ValVariant, 1> Errno = {UINT32_C(0)};

  // Get the function "load".
  auto *FuncInst = NNMod->findFuncExports("load");
  EXPECT_NE(FuncInst, nullptr);
  EXPECT_TRUE(FuncInst->isHostFunction());
  auto &HostFuncLoad = FuncInst->getHostFunc();
  // Get the function "init_execution_context".
  FuncInst = NNMod->findFuncExports("init_execution_context");
  EXPECT_NE(FuncInst, nullptr);
  EXPECT_TRUE(FuncInst->isHostFunction());
  auto &HostFuncInit = FuncInst->getHostFunc();
  // Get the function "set_input".
  FuncInst = NNMod->findFuncExports("set_input");
  EXPECT_NE(FuncInst, nullptr);
  EXPECT_TRUE(FuncInst->isHostFunction());
  auto &HostFuncSetInput = FuncInst->getHostFunc();
  // Get the function "get_output".
  FuncInst = NNMod->findFuncExports("get_output");
  EXPECT_NE(FuncInst, nullptr);
  EXPECT_TRUE(FuncInst->isHostFunction());
  auto &HostFuncGetOutput = FuncInst->getHostFunc();
  // Get the function "compute".
  FuncInst = NNMod->findFuncExports("compute");
  EXPECT_NE(FuncInst, nullptr);
  EXPECT_TRUE(FuncInst->isHostFunction());
  auto &HostFuncCompute = FuncInst->getHostFunc();
  // Get the function "unload".
  FuncInst = NNMod->findFuncExports("unload");
  EXPECT_NE(FuncInst, nullptr);
  EXPECT_TRUE(FuncInst->isHostFunction());
  auto &HostFuncUnload = FuncInst->getHostFunc();

  // ChatTTS WASI-NN load tests.
  // Test: load -- graph id ptr out of bounds.
  {
    EXPECT_TRUE(HostFuncLoad.run(CallFrame,
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     LoadEntryPtr, UINT32_C(1),
                                     static_cast<uint32_t>(Backend::ChatTTS),
                                     UINT32_C(0), OutBoundPtr},
                                 Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }

  // Test: load -- graph builder ptr out of bounds.
  {
    EXPECT_TRUE(HostFuncLoad.run(CallFrame,
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     OutBoundPtr, UINT32_C(1),
                                     static_cast<uint32_t>(Backend::ChatTTS),
                                     UINT32_C(0), BuilderPtr},
                                 Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }

  // Test: load -- load successfully.
  BuilderPtr = LoadEntryPtr;
  {
    EXPECT_TRUE(HostFuncLoad.run(CallFrame,
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     LoadEntryPtr, UINT32_C(1),
                                     static_cast<uint32_t>(Backend::ChatTTS),
                                     UINT32_C(0), BuilderPtr},
                                 Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), static_cast<uint32_t>(ErrNo::Success));
    EXPECT_EQ(*MemInst.getPointer<uint32_t *>(BuilderPtr), 0);
    BuilderPtr += 4;
  }
  // ChatTTS WASI-NN init_execution_context tests.
  // Test: init_execution_context -- graph id invalid.
  {
    EXPECT_TRUE(HostFuncInit.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{UINT32_C(2), BuilderPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }

  // Test: init_execution_context -- initialize the second context.
  {
    EXPECT_TRUE(HostFuncInit.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), BuilderPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), static_cast<uint32_t>(ErrNo::Success));
    EXPECT_EQ(*MemInst.getPointer<uint32_t *>(BuilderPtr), 0);
    BuilderPtr += 4;
  }

  // ChatTTS WASI-NN set_input tests.
  SetInputEntryPtr = BuilderPtr;
  writeFatPointer(MemInst, StorePtr, TensorDim.size(), BuilderPtr);
  writeUInt32(MemInst, static_cast<uint32_t>(TensorType::U8), BuilderPtr);
  writeFatPointer(MemInst, StorePtr + TensorDim.size() * 4, TensorData.size(),
                  BuilderPtr);
  writeBinaries<uint32_t>(MemInst, TensorDim, StorePtr);
  writeBinaries<uint8_t>(MemInst, TensorData, StorePtr + TensorDim.size() * 4);

  // Test: set_input -- context id exceeds.
  {
    EXPECT_TRUE(
        HostFuncSetInput.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(3), UINT32_C(0), SetInputEntryPtr},
                             Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }
  // Test: set_input -- set input successfully.
  {
    EXPECT_TRUE(
        HostFuncSetInput.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(0), UINT32_C(0), SetInputEntryPtr},
                             Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), static_cast<uint32_t>(ErrNo::Success));
  }
  StorePtr += (TensorDim.size() * 4 + TensorData.size());

  // ChatTTS WASI-NN compute tests.
  // Test: compute -- context id exceeds.
  {
    EXPECT_TRUE(HostFuncCompute.run(
        CallFrame, std::initializer_list<WasmEdge::ValVariant>{UINT32_C(3)},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }
  // Test: compute -- compute successfully.
  {
    EXPECT_TRUE(HostFuncCompute.run(
        CallFrame, std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0)},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), static_cast<uint32_t>(ErrNo::Success));
  }

  // Test: setInput -- set metadata successfully.
  SetInputEntryPtr = BuilderPtr;
  writeFatPointer(MemInst, StorePtr, TensorDim.size(), BuilderPtr);
  writeUInt32(MemInst, static_cast<uint32_t>(TensorType::U8), BuilderPtr);
  writeFatPointer(MemInst, StorePtr + TensorDim.size() * 4, ConfigData.size(),
                  BuilderPtr);
  writeBinaries<uint32_t>(MemInst, TensorDim, StorePtr);
  writeBinaries<uint8_t>(MemInst, ConfigData, StorePtr + TensorDim.size() * 4);
  {
    EXPECT_TRUE(
        HostFuncSetInput.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(0), UINT32_C(1), SetInputEntryPtr},
                             Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), static_cast<uint32_t>(ErrNo::Success));
  }
  StorePtr += (TensorDim.size() * 4 + ConfigData.size());

  // Test: compute -- compute successfully.
  {
    EXPECT_TRUE(HostFuncCompute.run(
        CallFrame, std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0)},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), static_cast<uint32_t>(ErrNo::Success));
  }

  // ChatTTS WASI-NN get_output tests.
  // Test: get_output -- output bytes ptr out of bounds.
  {
    EXPECT_TRUE(HostFuncGetOutput.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            UINT32_C(0), UINT32_C(0), StorePtr, 65532, OutBoundPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }

  // Test: get_output -- output buffer ptr out of bounds.
  {
    EXPECT_TRUE(HostFuncGetOutput.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            UINT32_C(0), UINT32_C(0), OutBoundPtr, 65532, BuilderPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }
  // Test: get_output -- a zero-size probe reports the required size through
  // TooLarge, then a correctly sized buffer succeeds.
  {
    EXPECT_TRUE(HostFuncGetOutput.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(0),
                                                    StorePtr, 0, BuilderPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), static_cast<uint32_t>(ErrNo::TooLarge));
    // Should output more than 50 bytes.
    const uint32_t BytesNeeded = *MemInst.getPointer<uint32_t *>(BuilderPtr);
    EXPECT_GE(BytesNeeded, 50);
    EXPECT_TRUE(HostFuncGetOutput.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            UINT32_C(0), UINT32_C(0), StorePtr, BytesNeeded, BuilderPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), static_cast<uint32_t>(ErrNo::Success));
    EXPECT_EQ(*MemInst.getPointer<uint32_t *>(BuilderPtr), BytesNeeded);
  }

  // ChatTTS WASI-NN unload tests.
  // Test: unload -- unload successfully.
  {
    EXPECT_TRUE(HostFuncUnload.run(
        CallFrame, std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0)},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), static_cast<uint32_t>(ErrNo::Success));
  }
}

namespace {
// A stand-in for the ChatTTS Python module. infer returns the text and the
// parameters it received, so its output shows the state of a context.
constexpr const char *FakeChatTTSModule = R"(
import sys, types

class _Params:
    def __init__(self, **kwargs):
        if kwargs.get("prompt") == "exit":
            raise SystemExit(3)
        if kwargs.get("top_P", 0.0) > 1.0:
            raise ValueError("top_P")
        self.kwargs = kwargs

    def __repr__(self):
        return repr(sorted(self.kwargs.items()))

class Chat:
    RefineTextParams = type("RefineTextParams", (_Params,), {})
    InferCodeParams = type("InferCodeParams", (_Params,), {})
    exit_on_infer_lookup = False

    def load(self):
        return True

    def sample_random_speaker(self):
        return "speaker"

    @property
    def infer(self):
        if Chat.exit_on_infer_lookup:
            raise SystemExit(4)
        return self._infer

    def _infer(self, text, params_refine_text=None, params_infer_code=None):
        result = repr((text, params_refine_text, params_infer_code))
        return [memoryview(result.encode())]

_wasmedge_saved_chattts = sys.modules.pop("ChatTTS", None)
_fake = types.ModuleType("ChatTTS")
_fake.Chat = Chat
sys.modules["ChatTTS"] = _fake
)";

constexpr const char *RestoreChatTTSModule = R"(
import sys
sys.modules.pop("ChatTTS", None)
if _wasmedge_saved_chattts is not None:
    sys.modules["ChatTTS"] = _wasmedge_saved_chattts
)";

void runPython(const char *Code) {
  if (!Py_IsInitialized()) {
    Py_Initialize();
    PyEval_SaveThread();
  }
  const PyGILState_STATE State = PyGILState_Ensure();
  EXPECT_EQ(PyRun_SimpleString(Code), 0);
  PyGILState_Release(State);
}
} // namespace

TEST(WasiNNChatTTSTest, BackendContextState) {
  // Test the state of an execution context.
  //
  //   1.  A SystemExit from Python fails only the compute that raised it.
  //   2.  Metadata applies all at once, and a failed update changes nothing.
  //   3.  The metadata of one context does not reach another context.

  auto NNMod = createModule();
  ASSERT_TRUE(NNMod);
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto &MemInst = *Mod.findMemoryExports("memory");
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);
  auto Run = [&](std::string_view Name,
                 std::initializer_list<WasmEdge::ValVariant> Args) {
    return runHostFunc(*NNMod, CallFrame, Name, Args);
  };
  runPython(FakeChatTTSModule);

  // Memory layout: result ids at 0, a graph builder at 16, a tensor descriptor
  // at 32, the dimensions at 64, the data at 68, and the output at 1024.
  const uint32_t ResultPtr = 0;
  const uint32_t BuilderPtr = 16;
  const uint32_t TensorPtr = 32;
  const uint32_t DimPtr = 64;
  const uint32_t OutputPtr = 1024;
  uint32_t Ptr = BuilderPtr;
  writeFatPointer(MemInst, OutputPtr, 0, Ptr);
  ASSERT_EQ(Run("load", {BuilderPtr, UINT32_C(1),
                         static_cast<uint32_t>(Backend::ChatTTS), UINT32_C(0),
                         ResultPtr}),
            ErrNo::Success);
  const uint32_t GraphId = *MemInst.getPointer<uint32_t *>(ResultPtr);
  auto InitContext = [&]() {
    EXPECT_EQ(Run("init_execution_context", {GraphId, ResultPtr}),
              ErrNo::Success);
    return *MemInst.getPointer<uint32_t *>(ResultPtr);
  };
  auto SetInput = [&](uint32_t ContextId, uint32_t Index,
                      std::string_view Data) {
    writeBinaries<uint32_t>(MemInst, std::vector<uint32_t>{1}, DimPtr);
    writeBinaries<uint8_t>(
        MemInst, std::vector<uint8_t>(Data.begin(), Data.end()), DimPtr + 4);
    uint32_t DescPtr = TensorPtr;
    writeTensorDescriptor(MemInst, DimPtr, 1, TensorType::U8,
                          static_cast<uint32_t>(Data.size()), DescPtr);
    return Run("set_input", {ContextId, Index, TensorPtr});
  };
  auto Output = [&](uint32_t ContextId) {
    EXPECT_EQ(Run("compute", {ContextId}), ErrNo::Success);
    EXPECT_EQ(Run("get_output", {ContextId, UINT32_C(0), OutputPtr,
                                 UINT32_C(1024), ResultPtr}),
              ErrNo::Success);
    return std::string(MemInst.getPointer<const char *>(OutputPtr),
                       *MemInst.getPointer<uint32_t *>(ResultPtr));
  };

  // 1. A SystemExit from Python fails only the compute that raised it.
  const uint32_t Context = InitContext();
  EXPECT_EQ(SetInput(Context, 0, "hello"), ErrNo::Success);
  EXPECT_EQ(Output(Context), "('hello', None, None)");
  runPython("sys.modules['ChatTTS'].Chat.exit_on_infer_lookup = True");
  EXPECT_EQ(Run("compute", {Context}), ErrNo::RuntimeError);
  runPython("sys.modules['ChatTTS'].Chat.exit_on_infer_lookup = False");
  EXPECT_EQ(Output(Context), "('hello', None, None)");

  // 2. Metadata applies all at once, and a failed update changes nothing.
  const std::string Applied =
      "('hello', [('prompt', 'a')], [('temperature', 0.5)])";
  EXPECT_EQ(SetInput(Context, 1, R"({"prompt":"a","temperature":0.5})"),
            ErrNo::Success);
  EXPECT_EQ(Output(Context), Applied);
  EXPECT_EQ(SetInput(Context, 1, R"({"prompt":"exit"})"), ErrNo::RuntimeError);
  EXPECT_EQ(SetInput(Context, 1, R"({"prompt":"b","top_P":2.0})"),
            ErrNo::RuntimeError);
  EXPECT_EQ(SetInput(Context, 1, R"({"prompt":"b","top_P":"x"})"),
            ErrNo::InvalidArgument);
  EXPECT_EQ(SetInput(Context, 1, R"(["prompt"])"), ErrNo::InvalidArgument);
  EXPECT_EQ(Output(Context), Applied);

  // 3. The metadata of one context does not reach another context.
  const uint32_t Sibling = InitContext();
  EXPECT_EQ(SetInput(Sibling, 0, "hello"), ErrNo::Success);
  EXPECT_EQ(Output(Sibling), "('hello', None, None)");

  runPython(RestoreChatTTSModule);
}
#endif // WASMEDGE_PLUGIN_WASI_NN_BACKEND_CHATTTS

} // namespace WASINN
} // namespace Host
} // namespace WasmEdge
