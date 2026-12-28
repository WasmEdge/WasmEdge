// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

// llvm/Support/JSON.h, which this header includes, assigns an int64_t to an
// unsigned int. MSVC reports that as warning C4244, an error with /WX.
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4244)
#endif
#include <llvm/Object/ELFObjectFile.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif
