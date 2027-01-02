// SPDX-License-Identifier: Apache-2.0
#pragma once

namespace jlp {

// Whether the NMEA 2000 gateway was started at boot. cockpit.n2k is read
// once, so the settings menu compares the switch against this to offer a
// restart. Set by app_main before the menu is built.
void set_n2k_started(bool started);
bool n2k_started();

}  // namespace jlp
