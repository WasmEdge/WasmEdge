// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

// A library that a plug-in of the loader tests depends on. It exports an attach
// function, which is not the one of the plug-in.

#include <stdint.h>

#if defined(_WIN32)
#define DECOY_EXPORT __declspec(dllexport)
#else
#define DECOY_EXPORT __attribute__((visibility("default")))
#endif

static uint32_t Calls;

DECOY_EXPORT uint32_t wasmedge_plugin_runtime_attach_v1(const void *Envelope);
DECOY_EXPORT uint32_t getDecoyCalls(void);

DECOY_EXPORT uint32_t wasmedge_plugin_runtime_attach_v1(const void *Envelope) {
  (void)Envelope;
  ++Calls;
  return 0;
}

DECOY_EXPORT uint32_t getDecoyCalls(void) { return Calls; }
