#include "AIControlGatewayProxy.hpp"

#include "AIControlTrafficLog.hpp"

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/log/trivial.hpp>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace Slic3r {
namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
namespace net = boost::asio;
using tcp = net::ip::tcp;

constexpr std::size_t kMaxProxyBody = 64 * 1024 * 1024;

std::mutex g_mutex;
std::atomic<bool> g_running{false};
std::uint16_t g_gateway_port = 0;
std::uint16_t g_proxy_port = 0;
std::thread g_thread;
net::io_context* g_ioc = nullptr;
tcp::acceptor* g_acceptor = nullptr;

void log_page_frame(const std::string& direction, const std::string& message)
{
    ai_control_log_traffic("gateway_page", direction, message);
}

void relay_websocket(tcp::socket client, http::request<http::string_body> req, std::uint16_t gateway_port)
{
    beast::error_code ec;
    websocket::stream<tcp::socket> downstream(std::move(client));
    downstream.set_option(websocket::stream_base::timeout::suggested(beast::role_type::server));
    downstream.accept(req, ec);
    if (ec)
        return;

    net::io_context ioc;
    websocket::stream<tcp::socket> upstream(ioc);
    tcp::resolver resolver(ioc);
    const auto endpoints = resolver.resolve("127.0.0.1", std::to_string(gateway_port), ec);
    if (ec)
        return;
    net::connect(beast::get_lowest_layer(upstream), endpoints, ec);
    if (ec)
        return;
    upstream.set_option(websocket::stream_base::decorator([](websocket::request_type& request) {
        request.set(http::field::user_agent, "Snapmaker_Orca_AI_Proxy");
    }));
    const std::string target = req.target().empty() ? std::string("/ws") : std::string(req.target());
    upstream.handshake("127.0.0.1:" + std::to_string(gateway_port), target, ec);
    if (ec)
        return;

    std::atomic<bool> closed{false};
    std::thread upstream_reader([&]() {
        beast::flat_buffer buffer;
        while (!closed.load()) {
            buffer.clear();
            beast::error_code read_ec;
            upstream.read(buffer, read_ec);
            if (read_ec) {
                closed.store(true);
                beast::error_code close_ec;
                beast::get_lowest_layer(downstream).shutdown(tcp::socket::shutdown_both, close_ec);
                break;
            }
            const std::string message = beast::buffers_to_string(buffer.data());
            if (upstream.got_text())
                log_page_frame("in", message);
            beast::error_code write_ec;
            downstream.text(upstream.got_text());
            downstream.write(net::buffer(message), write_ec);
            if (write_ec) {
                closed.store(true);
                break;
            }
        }
    });

    beast::flat_buffer buffer;
    while (!closed.load()) {
        buffer.clear();
        beast::error_code read_ec;
        downstream.read(buffer, read_ec);
        if (read_ec) {
            closed.store(true);
            beast::error_code close_ec;
            beast::get_lowest_layer(upstream).shutdown(tcp::socket::shutdown_both, close_ec);
            break;
        }
        const std::string message = beast::buffers_to_string(buffer.data());
        if (downstream.got_text())
            log_page_frame("out", message);
        beast::error_code write_ec;
        upstream.text(downstream.got_text());
        upstream.write(net::buffer(message), write_ec);
        if (write_ec) {
            closed.store(true);
            break;
        }
    }
    if (upstream_reader.joinable())
        upstream_reader.join();
}

void forward_http(tcp::socket& client, http::request<http::string_body> req, std::uint16_t gateway_port)
{
    beast::error_code ec;
    net::io_context ioc;
    tcp::resolver resolver(ioc);
    const auto endpoints = resolver.resolve("127.0.0.1", std::to_string(gateway_port), ec);
    if (ec)
        return;
    tcp::socket upstream(ioc);
    net::connect(upstream, endpoints, ec);
    if (ec)
        return;

    req.set(http::field::host, "127.0.0.1:" + std::to_string(gateway_port));
    http::write(upstream, req, ec);
    if (ec)
        return;

    beast::flat_buffer buffer;
    http::response_parser<http::string_body> parser;
    parser.body_limit(kMaxProxyBody);
    http::read(upstream, buffer, parser, ec);
    if (ec)
        return;
    http::response<http::string_body> res = parser.release();
    const std::string path = std::string(req.target());
    if (path.rfind("/api/", 0) == 0)
        ai_control_log_traffic("gateway_page", "http", std::string(req.method_string()) + " " + path);
    http::write(client, res, ec);
    client.shutdown(tcp::socket::shutdown_both, ec);
}

void handle_client(tcp::socket client, std::uint16_t gateway_port)
{
    try {
        beast::flat_buffer buffer;
        http::request_parser<http::string_body> parser;
        parser.body_limit(kMaxProxyBody);
        beast::error_code ec;
        http::read(client, buffer, parser, ec);
        if (ec)
            return;
        http::request<http::string_body> req = parser.release();
        if (websocket::is_upgrade(req))
            relay_websocket(std::move(client), std::move(req), gateway_port);
        else
            forward_http(client, std::move(req), gateway_port);
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(warning) << "AI gateway proxy client error: " << e.what();
    } catch (...) {
        BOOST_LOG_TRIVIAL(warning) << "AI gateway proxy client error";
    }
}

void accept_loop()
{
    while (g_running.load()) {
        beast::error_code ec;
        tcp::socket socket(*g_ioc);
        g_acceptor->accept(socket, ec);
        if (!g_running.load())
            break;
        if (ec)
            continue;
        const std::uint16_t gateway_port = g_gateway_port;
        std::thread([sock = std::move(socket), gateway_port]() mutable {
            handle_client(std::move(sock), gateway_port);
        }).detach();
    }
}

} // namespace

bool ai_control_gateway_proxy_enabled()
{
    return g_running.load();
}

std::uint16_t ai_control_gateway_proxy_ensure(std::uint16_t gateway_port)
{
    if (gateway_port == 0)
        return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_running.load() && g_gateway_port == gateway_port && g_proxy_port != 0)
        return g_proxy_port;
    if (g_running.load()) {
        g_running.store(false);
        if (g_acceptor != nullptr) {
            beast::error_code ec;
            g_acceptor->close(ec);
        }
        if (g_thread.joinable())
            g_thread.join();
        delete g_acceptor;
        delete g_ioc;
        g_acceptor = nullptr;
        g_ioc = nullptr;
        g_proxy_port = 0;
    }

    try {
        g_ioc = new net::io_context();
        g_acceptor = new tcp::acceptor(*g_ioc, tcp::endpoint(net::ip::make_address("127.0.0.1"), 0));
        g_proxy_port = g_acceptor->local_endpoint().port();
        g_gateway_port = gateway_port;
        g_running.store(true);
        g_thread = std::thread(accept_loop);
        ai_control_log_traffic("gateway_page", "out",
                               "proxy listening on 127.0.0.1:" + std::to_string(g_proxy_port) +
                                   " -> 127.0.0.1:" + std::to_string(gateway_port));
        BOOST_LOG_TRIVIAL(warning) << "[gateway] debug proxy listening on 127.0.0.1:" << g_proxy_port
                                   << " -> 127.0.0.1:" << gateway_port;
        return g_proxy_port;
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(error) << "AI gateway proxy failed to start: " << e.what();
        g_running.store(false);
        delete g_acceptor;
        delete g_ioc;
        g_acceptor = nullptr;
        g_ioc = nullptr;
        g_proxy_port = 0;
        return 0;
    }
}

std::string ai_control_gateway_proxy_rewrite(const std::string& url, std::uint16_t gateway_port)
{
    const std::uint16_t proxy_port = ai_control_gateway_proxy_ensure(gateway_port);
    if (proxy_port == 0)
        return url;
    const std::string from = "http://127.0.0.1:" + std::to_string(gateway_port);
    const std::string to = "http://127.0.0.1:" + std::to_string(proxy_port);
    if (url.rfind(from, 0) != 0)
        return url;
    return to + url.substr(from.size());
}

bool ai_control_gateway_proxy_matches(const std::string& url)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_running.load() || g_proxy_port == 0)
        return false;
    const std::string base = "http://127.0.0.1:" + std::to_string(g_proxy_port);
    if (url.rfind(base, 0) != 0)
        return false;
    if (url.size() == base.size())
        return true;
    const char next = url[base.size()];
    return next == '/' || next == '?' || next == '#';
}

void ai_control_gateway_proxy_stop()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_running.load() && g_thread.joinable() == false)
        return;
    g_running.store(false);
    if (g_acceptor != nullptr) {
        beast::error_code ec;
        g_acceptor->close(ec);
    }
    if (g_thread.joinable())
        g_thread.join();
    delete g_acceptor;
    delete g_ioc;
    g_acceptor = nullptr;
    g_ioc = nullptr;
    g_proxy_port = 0;
    g_gateway_port = 0;
}

} // namespace Slic3r
