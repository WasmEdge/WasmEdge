// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#if defined(WASMEDGE_BUILD_FUZZING) && defined(WASMEDGE_BUILD_WAT)
#include "driver/fuzzWAT.h"
#include "common/configure.h"
#include "common/spdlog.h"
#include "loader/serialize.h"
#include "validator/validator.h"
#include "wat/parser.h"

#include <ios>
#include <string_view>

namespace WasmEdge {
namespace Driver {

int FuzzWAT(const uint8_t *Data, size_t Size) noexcept {
  std::ios::sync_with_stdio(false);
  spdlog::set_level(spdlog::level::critical);

  // The default Configure holds the WASM 3.0 proposals. The fuzzer adds the
  // Threads proposal, which is off by default, so that the atomic
  // instructions get to the converter. The converter always accepts the
  // annotations.
  Configure Conf;
  Conf.addProposal(Proposal::Threads);

  std::string_view Source(reinterpret_cast<const char *>(Data), Size);

  auto ParseRes = WAT::Parser(Conf).parseModule(Source);
  if (!ParseRes) {
    return 0;
  }

  Validator::Validator ValidatorEngine(Conf);
  if (auto Res = ValidatorEngine.validate(*ParseRes); !Res) {
    return 0;
  }

  Loader::Serializer Serializer;
  static_cast<void>(Serializer.serializeModule(*ParseRes));

  return 0;
}

} // namespace Driver
} // namespace WasmEdge
#endif
