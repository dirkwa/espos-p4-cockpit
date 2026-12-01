// SPDX-License-Identifier: Apache-2.0
//
// Helm widgets: the autopilot remote and the heading tape. Both own a
// fixed family of Signal K paths, like the sailing instruments.
#pragma once

#include <string>
#include <utility>
#include <vector>

#include "../subject_registry.h"
#include "widget_factory.h"

namespace jlp {

// Builds an `autopilot` or `heading_tape` widget.
lv_obj_t* build_helm_widget(BuildCtx& ctx, JsonObjectConst spec,
                            std::string* err);

// Appends the registry keys and subject kinds a helm widget of `type` with
// these options binds. False when `type` is no helm widget.
bool helm_widget_paths(const char* type, JsonObjectConst spec,
                       std::vector<std::pair<std::string, SubjectKind>>* out);

}  // namespace jlp
