// SPDX-License-Identifier: Apache-2.0
#pragma once

namespace jlp {

// Whether the NMEA 2000 gateway was started at boot. cockpit.n2k is read
// once, so the settings menu compares the switch against this to offer a
// restart. Set by app_main before the menu is built.
void set_n2k_started(bool started);
bool n2k_started();

// Whether espos_start() brought the BLE gateway up. Read once on the main
// task: the gateway's status call takes a lock the Bluetooth task holds while
// it pushes advertisements, and the menu must not wait on it.
void set_ble_started(bool started);
bool ble_started();

}  // namespace jlp
