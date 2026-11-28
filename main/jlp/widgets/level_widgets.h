// SPDX-License-Identifier: Apache-2.0
//
// Level and status widgets: tank, battery, lamp and trend. Kept out of
// widget_factory.cpp so they can change without touching the older kinds;
// build_widget() dispatches here.
#pragma once

#include <string>

#include "widget_factory.h"

namespace jlp {

lv_obj_t* build_tank(BuildCtx& ctx, JsonObjectConst spec, std::string* err);
lv_obj_t* build_battery(BuildCtx& ctx, JsonObjectConst spec, std::string* err);
lv_obj_t* build_lamp(BuildCtx& ctx, JsonObjectConst spec, std::string* err);
lv_obj_t* build_trend(BuildCtx& ctx, JsonObjectConst spec, std::string* err);

}  // namespace jlp
