#pragma once

namespace WifiLogServer {
// Starts a bounded TCP mirror of ESP-IDF log output on port 2323.
// Call only after the network interface is ready.
bool Install();
bool Start();
}  // namespace WifiLogServer
