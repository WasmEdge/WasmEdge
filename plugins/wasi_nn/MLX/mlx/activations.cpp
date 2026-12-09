// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "mlx/activations.h"

#include <mlx/ops.h>

#include <cmath>

namespace WasmEdge::Host::WASINN::MLX {
namespace mlx::core {

mx::array gelu(const mx::array &X) {
  // auto Result = X * (1 + mx::erf(X / std::sqrt(2))) / 2;
  auto Result = X *
                (mx::array({1}, X.dtype()) +
                 mx::erf(X / mx::array({std::sqrt(2)}, X.dtype()))) /
                mx::array({2}, X.dtype());
  return Result;
}

mx::array silu(const mx::array &X) { return X * mx::sigmoid(X); }

mx::array geluApprox(const mx::array &X) {
  return mx::array({0.5}, X.dtype()) * X *
         (mx::array({1}, X.dtype()) +
          mx::tanh(mx::array({std::sqrt(2.0 / M_PI)}, X.dtype()) *
                   (X + mx::array({0.044715}, X.dtype()) *
                            mx::power(X, mx::array({3}, X.dtype())))));
}
} // namespace mlx::core
} // namespace WasmEdge::Host::WASINN::MLX
