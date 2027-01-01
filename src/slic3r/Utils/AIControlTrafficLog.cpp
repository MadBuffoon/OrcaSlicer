#include "AIControlTrafficLog.hpp"

#include <chrono>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>

namespace Slic3r {
namespace {

constexpr std::size_t kMaxMessages = 200;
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

std::string sanitize_utf8(const std::string& input)
{
    std::string out;
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size();) {
        const unsigned char c = static_cast<unsigned char>(input[i]);
        std::size_t need = 1;
        if (c < 0x80)
            need = 1;
        else if ((c & 0xE0) == 0xC0)
            need = 2;
        else if ((c & 0xF0) == 0xE0)
            need = 3;
        else if ((c & 0xF8) == 0xF0)
            need = 4;
        else {
            out.push_back('?');
            ++i;
            continue;
        }
        if (i + need > input.size()) {
            out.push_back('?');
            break;
        }
        bool ok = true;
        for (std::size_t j = 1; j < need; ++j) {
            const unsigned char cc = static_cast<unsigned char>(input[i + j]);
            if ((cc & 0xC0) != 0x80)
                ok = false;
        }
        if (!ok) {
            out.push_back('?');
            ++i;
            continue;
        }
        out.append(input, i, need);
        i += need;
    }
    return out;
}

std::string clip_message(std::string message)
{
    message = sanitize_utf8(message);
    if (message.size() > kMaxMessageChars)
        message = message.substr(0, kMaxMessageChars) + "...";
    return message;
}

void add_rpc_fields(nlohmann::json& row, const std::string& message)
{
    const auto parsed = nlohmann::json::parse(message, nullptr, false);
    if (!parsed.is_object())
        return;
    if (parsed.contains("id") && (parsed["id"].is_number() || parsed["id"].is_string()))
        row["id"] = parsed["id"];
    if (parsed.contains("method") && parsed["method"].is_string())
        row["method"] = parsed["method"];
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
        nlohmann::json row = {
            {"time", entry.time},
            {"channel", entry.channel},
            {"direction", entry.direction},
            {"message", entry.message},
        };
        add_rpc_fields(row, entry.message);
        messages.push_back(std::move(row));
    }
    return nlohmann::json{{"ok", true}, {"count", messages.size()}, {"messages", messages}};
}

}
