// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <string>
#include <vector>

namespace jlp {

// The screen shown, as Signal K paths of this panel, so a rule, Node-RED
// or a phone can put the helm on the anchor page as POST /screen does:
//   displays.<hostname>.screen   the id shown; a PUT of an id shows it
//   displays.<hostname>.screens  the ids of the layout, in tab order
// <hostname> is the espOS hostname, as in <hostname>.local.

// Registers the PUT handler. Once, after espos_start(), on any task.
void screen_path_start();

// Publishes both paths: after every page change and swap, and on every
// stream connect so the server routes PUTs to this connection. UI TASK.
void screen_path_publish();

// Whether the ids fit one Signal K value. A list that does not is published
// as null, as no list is truer than an old one, and the push says so.
bool screen_list_fits(const std::vector<std::string>& ids);

}  // namespace jlp
