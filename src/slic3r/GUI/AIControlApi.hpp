#ifndef slic3r_GUI_AIControlApi_hpp_
#define slic3r_GUI_AIControlApi_hpp_

#include <string>

namespace Slic3r {
namespace GUI {

// Local-only HTTP control API so a same-PC client can drive the running slicer.
// Off by default. Bound to 127.0.0.1. Requires a token header on every request.
class AIControlApi
{
public:
    static constexpr int         kDefaultPort = 13640;
    static constexpr const char *kEnabledKey  = "ai_control_api_enabled";
    static constexpr const char *kPortKey     = "ai_control_api_port";
    static constexpr const char *kTokenKey    = "ai_control_api_token";
    static constexpr const char *kTokenHeader = "X-AI-Control-Token";

    static AIControlApi &instance();

    // Start or stop from the current AppConfig. Safe to call on the GUI thread.
    void apply_from_config();
    void stop();

    bool        is_running() const;
    int         port() const;
    std::string token() const;

    // Create a token if none is stored yet. Returns the current token.
    std::string ensure_token();
    std::string regenerate_token();

private:
    AIControlApi() = default;
    ~AIControlApi();
    AIControlApi(const AIControlApi &)            = delete;
    AIControlApi &operator=(const AIControlApi &) = delete;

    struct Impl;
    Impl *m_impl{nullptr};

    bool start(int port, const std::string &token);
};

} // namespace GUI
} // namespace Slic3r

#endif
