// SPDX-License-Identifier: Apache-2.0
#pragma once

namespace jlp::chart {

// Starts the panel's chart tile and AIS target fetchers (chart_source.h's
// implementation). Call once at boot; they idle until a `chart` widget asks.
void start();

}  // namespace jlp::chart
