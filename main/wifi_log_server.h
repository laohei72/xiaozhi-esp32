#pragma once

namespace WifiLogServer {
// Starts or renews the on-demand TCP log mirror on port 2323.
bool Start();
// Requests shutdown and waits briefly for the worker to close every socket.
bool Stop();
// Runtime status for MCP diagnostics.
bool IsRunning();
bool IsStopping();
int GetSocketCount();
}  // namespace WifiLogServer
