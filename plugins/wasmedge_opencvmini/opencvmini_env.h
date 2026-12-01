// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "plugin/plugin.h"
#include "plugin/resource_table.h"

#include <cstdint>
#include <memory>
#include <opencv2/core/mat.hpp>
#include <utility>

namespace WasmEdge {
namespace Host {

class WasmEdgeOpenCVMiniEnvironment {
public:
  WasmEdgeOpenCVMiniEnvironment() noexcept;

  Expect<cv::Mat> getMat(uint32_t MatKey) const {
    if (auto Mat = MatPool.get(MatKey)) {
      return *Mat;
    }
    return Unexpect(ErrCode::Value::HostFuncError);
  }

  Expect<uint32_t> insertMat(cv::Mat Img) {
    if (auto MatKey =
            MatPool.insert(std::make_shared<cv::Mat>(std::move(Img)))) {
      return *MatKey;
    }
    return Unexpect(ErrCode::Value::HostFuncError);
  }

  Expect<void> releaseMat(uint32_t MatKey) {
    if (MatPool.remove(MatKey) == nullptr) {
      return Unexpect(ErrCode::Value::HostFuncError);
    }
    return {};
  }

private:
  Plugin::ResourceTable<cv::Mat> MatPool;
};

} // namespace Host
} // namespace WasmEdge
