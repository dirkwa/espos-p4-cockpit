// SPDX-License-Identifier: Apache-2.0
//
// The `chart` widget: a nautical chart around the own vessel, drawn from
// tiles the signalk-espos-charts plugin renders, with the boat, its course
// vector and the AIS targets around it on top.
#pragma once

#include <string>
#include <vector>

#include "widget_factory.h"

namespace jlp {

lv_obj_t* build_chart_widget(BuildCtx& ctx, JsonObjectConst spec,
                             std::string* err);

// Appends the registry keys a `chart` widget binds, all float subjects.
// False when `type` is not `chart`.
bool chart_widget_paths(const char* type, JsonObjectConst spec,
                        std::vector<std::string>* out);

}  // namespace jlp
