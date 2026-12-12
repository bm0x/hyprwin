#pragma once

#include <string>

namespace hw::ipc {

// Sends one request to the Hyprwin core over the named pipe and returns its
// response. Returns an empty string when the core is not running or the call
// fails. The call is synchronous and meant for low-frequency frontend use
// (bar, settings, tools).
std::string send(const std::string& request);

// True when a Hyprwin instance is listening on the pipe.
bool available();

}
