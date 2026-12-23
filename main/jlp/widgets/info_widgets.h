// SPDX-License-Identifier: Apache-2.0
//
// Small instruments and controls: position, clock, horizon, select, timer
// and alert. Ideas from DisplaySK's widget set (OpenFairWind/DisplaySK,
// Apache-2.0); the code is this player's own.
#pragma once

#include <string>
#include <utility>
#include <vector>

#include "../subject_registry.h"
#include "widget_factory.h"

namespace jlp {

// Builds one of the kinds above.
lv_obj_t* build_info_widget(BuildCtx& ctx, JsonObjectConst spec,
                            std::string* err);

// Appends the registry keys and subject kinds a widget of `type` with these
// options binds. False when `type` is none of these kinds.
bool info_widget_paths(const char* type, JsonObjectConst spec,
                       std::vector<std::pair<std::string, SubjectKind>>* out);

}  // namespace jlp
