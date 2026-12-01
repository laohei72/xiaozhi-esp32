#ifndef WATER_TOOLS_H_
#define WATER_TOOLS_H_

class WaterPurifierClient;

/**
 * Registers the read-only water purifier MCP tool.
 * The client owns its background WebSocket worker and outlives the MCP callback.
 */
void RegisterWaterTools(WaterPurifierClient& client);

#endif  // WATER_TOOLS_H_
