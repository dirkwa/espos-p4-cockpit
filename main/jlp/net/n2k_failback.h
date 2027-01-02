// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <string>

// The panel carries on when its Signal K server is gone: with the NMEA 2000
// gateway on (cockpit.n2k), it is a node on the bus of its own, and once the
// stream has been lost long enough for the readings to be dropped it reads
// tanks, engines, batteries and switch states from the bus and switches
// itself, the way espOS's espos_n2k names and sends them (espos/docs/n2k.md,
// "Signal K values without a server", "Switching without a server"). The
// server's return ends it. The two sources are never mixed: while the stream
// is up nothing from the bus reaches the screen.

namespace espos_n2k {
class TwaiReceiver;
class TwaiTransmitter;
class CandumpTcpServer;
}  // namespace espos_n2k

namespace jlp::n2k_failback {

// Starts the node on the bus. Once, at boot, after the receiver and the
// transmitter are started and espos_start() has run. The candump server's
// clients may no longer send as the panel's own address.
void start(espos_n2k::TwaiReceiver* rx, espos_n2k::TwaiTransmitter* tx,
           espos_n2k::CandumpTcpServer* candump);

// UI task. On when the stream has been lost for good (forget_readings), off
// when it is back. Does nothing when start() did not run.
void set_active(bool active);
bool active();

// UI task, from the put_* helpers: while active, sends a switch state PUT
// onto the bus instead. True when `path` is a switch bank channel the panel
// handled that way (sent, or dropped with a log line because no device on
// the bus reports that bank), false to leave the PUT to Signal K.
bool put(const std::string& path, double value);

}  // namespace jlp::n2k_failback
