// SPDX-License-Identifier: Apache-2.0
#include "features.h"

#include <atomic>

namespace jlp {

namespace {
std::atomic<bool> s_n2k_started{false};
}

void set_n2k_started(bool started) { s_n2k_started.store(started); }
bool n2k_started() { return s_n2k_started.load(); }

}  // namespace jlp
