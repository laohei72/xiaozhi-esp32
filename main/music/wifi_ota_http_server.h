#pragma once

namespace WifiOtaHttpServer {

// Starts the local browser-based firmware upload service on TCP port 8081.
bool Start();
void Stop();

}  // namespace WifiOtaHttpServer
