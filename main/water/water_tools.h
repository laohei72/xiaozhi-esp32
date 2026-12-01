#ifndef WATER_TOOLS_H_
#define WATER_TOOLS_H_

class WaterPurifierClient;

/**
 * Registers the live-status and explicitly authorized voice-control MCP tools.
 * The client owns its background WebSocket worker and outlives the MCP callbacks.
 */
void RegisterWaterTools(WaterPurifierClient& client);

#endif  // WATER_TOOLS_H_
