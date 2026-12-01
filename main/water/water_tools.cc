#include "water_tools.h"

#include <string>

#include <cJSON.h>

#include "cjson_utils.h"
#include "mcp_server.h"
#include "water_purifier_client.h"

void RegisterWaterTools(WaterPurifierClient& client) {
    McpServer::GetInstance().AddTool(
        "self.water.get_status",
        "Read the live status of the household water purifier. Use this tool whenever the user "
        "asks about the purifier, its tank, operating state, water usage, production, booster pump, "
        "or filter status. The result is a recent device snapshot. If the tool reports that the "
        "device is unavailable or the snapshot is stale, tell the user that live data could not be "
        "read; never substitute remembered or cached values. Do not invent units or meanings for "
        "fields. The tds field is not a real water-quality measurement because the purifier's "
        "TDS sensor is not connected; treat its zero value as unavailable. When answering in Chinese, "
        "speak decimal percentages using the Chinese word 点 rather than a decimal punctuation mark. "
        "For example, tank_p=20.4 must be spoken as 百分之二十点四, not as 二十 followed by 百分之四. "
        "Keep the exact numeric value; do not round it or split its integer and fractional parts.",
        PropertyList(),
        [&client](const PropertyList&) -> ToolResult {
            std::string status_json;
            if (!client.GetLatestStatus(status_json)) {
                return std::unexpected(
                    "The water purifier is not connected or no fresh status snapshot is available. "
                    "Do not answer with old values; tell the user live purifier data is unavailable.");
            }

            CJsonUniquePtr root(cJSON_Parse(status_json.c_str()));
            if (root == nullptr || !cJSON_IsObject(root.get())) {
                return std::unexpected("The water purifier returned an invalid status snapshot.");
            }
            return root.release();
        });
}
