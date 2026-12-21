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

// With `history_s` in the spec, records the widget's reading for that many
// seconds and shows it as a trend in a window when `root` is tapped. Takes
// `label` and `display` from the spec. Does nothing without `history_s`.
void attach_history(BuildCtx& ctx, lv_obj_t* root, JsonObjectConst spec,
                    const char* path, lv_subject_t* sub);

}  // namespace jlp
