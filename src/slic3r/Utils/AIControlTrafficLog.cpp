#include "AIControlTrafficLog.hpp"

#include <chrono>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>

namespace Slic3r {
namespace {

constexpr std::size_t kMaxMessages = 100;
constexpr std::size_t kMaxMessageChars = 8000;

struct TrafficEntry
{
    std::string time;
    std::string channel;
    std::string direction;
    std::string message;
};

std::mutex g_mutex;
std::deque<TrafficEntry> g_messages;

std::string now_stamp()
{
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

std::string clip_message(std::string message)
{
    if (message.size() > kMaxMessageChars)
        message = message.substr(0, kMaxMessageChars) + "...";
    return message;
}

} // namespace

void ai_control_log_traffic(const std::string& channel, const std::string& direction, const std::string& message)
{
    TrafficEntry entry;
    entry.time = now_stamp();
    entry.channel = channel;
    entry.direction = direction;
    entry.message = clip_message(message);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_messages.push_back(std::move(entry));
    while (g_messages.size() > kMaxMessages)
        g_messages.pop_front();
}

nlohmann::json ai_control_traffic_log_json()
{
    nlohmann::json messages = nlohmann::json::array();
    std::lock_guard<std::mutex> lock(g_mutex);
    for (const TrafficEntry& entry : g_messages) {
        messages.push_back({
            {"time", entry.time},
            {"channel", entry.channel},
            {"direction", entry.direction},
            {"message", entry.message},
        });
    }
    return nlohmann::json{{"ok", true}, {"count", messages.size()}, {"messages", messages}};
}

}
