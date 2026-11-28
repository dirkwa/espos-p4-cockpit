// SPDX-License-Identifier: Apache-2.0
//
// Sailing instruments: wind, compass, heel, performance and rudder. Each
// owns a fixed family of Signal K paths, like the anchor widget, and draws
// itself in one draw callback, so the dial needs no lv_scale or canvas and
// renders the same on the panel and in the WASM build.
#pragma once

#include <string>
#include <vector>

#include "widget_factory.h"

namespace jlp {

// Builds a `wind`, `compass`, `heel`, `performance` or `rudder` widget.
lv_obj_t* build_sail_widget(BuildCtx& ctx, JsonObjectConst spec,
                            std::string* err);

// Appends the registry keys a sailing widget of `type` with these options
// binds, all float subjects. False when `type` is no sailing widget.
bool sail_widget_paths(const char* type, JsonObjectConst spec,
                       std::vector<std::string>* out);

}  // namespace jlp
