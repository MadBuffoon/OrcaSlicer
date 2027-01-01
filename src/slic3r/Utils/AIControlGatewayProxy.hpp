#pragma once

#include <cstdint>
#include <string>

namespace Slic3r {

// When Snapmaker_Orca.conf has debug_gateway_proxy=1, Device pages load through
// a local proxy that records the page's gateway WebSocket frames.
bool ai_control_gateway_proxy_enabled();
std::uint16_t ai_control_gateway_proxy_ensure(std::uint16_t gateway_port);
std::string ai_control_gateway_proxy_rewrite(const std::string& url, std::uint16_t gateway_port);
bool ai_control_gateway_proxy_matches(const std::string& url);
void ai_control_gateway_proxy_stop();

}
