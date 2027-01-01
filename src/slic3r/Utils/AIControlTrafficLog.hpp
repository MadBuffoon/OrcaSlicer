#pragma once

#include <nlohmann/json.hpp>

#include <string>

namespace Slic3r {

// Records recent wx-bridge and gateway messages for GET /v1/debug/gateway_log.
void ai_control_log_traffic(const std::string& channel, const std::string& direction, const std::string& message);
nlohmann::json ai_control_traffic_log_json();

}
