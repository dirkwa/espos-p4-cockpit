// SPDX-License-Identifier: Apache-2.0
//
// Sailing instruments: wind, compass, heel, performance and rudder. Each
// owns a fixed family of Signal K paths, like the anchor widget, and draws
// itself in one draw callback, so the dial needs no lv_scale or canvas and
// renders the same on the panel and in the WASM build.
#pragma once

#include <string>

#include "widget_factory.h"

namespace jlp {

lv_obj_t* build_wind(BuildCtx& ctx, JsonObjectConst spec, std::string* err);
lv_obj_t* build_compass(BuildCtx& ctx, JsonObjectConst spec, std::string* err);
lv_obj_t* build_heel(BuildCtx& ctx, JsonObjectConst spec, std::string* err);
lv_obj_t* build_performance(BuildCtx& ctx, JsonObjectConst spec,
                            std::string* err);
lv_obj_t* build_rudder(BuildCtx& ctx, JsonObjectConst spec, std::string* err);

}  // namespace jlp
