// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

#include "sdkconfig.h"

namespace jlp {

// Stack of the tasks that fetch from the server (jlp_api, jlp_api_now,
// jlp_maptile, jlp_ais). jlp_ais overflowed 6 KB on the S3 during an HTTPS
// fetch. The P4 runs these at 6 KB, and there a larger stack costs internal
// RAM, whose largest free block is what runs short (sdkconfig.defaults).
#if CONFIG_IDF_TARGET_ESP32S3
constexpr uint32_t kWorkerStack = 10240;
#else
constexpr uint32_t kWorkerStack = 6144;
#endif

}  // namespace jlp
