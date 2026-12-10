// SPDX-License-Identifier: AGPL-3.0-only
#include "McpLocalServer.hpp"

#include "McpHttpServer.hpp"
#include "McpProjectTools.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "libslic3r/libslic3r_version.h"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <charconv>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <string_view>

namespace Slic3r::GUI::Mcp {
namespace {

using nlohmann::json;

// Only the GUI thread runs project tools. The gate also prevents reentry from a nested modal event loop.
class UiGate : public std::enable_shared_from_this<UiGate>
{
public:
    explicit UiGate(GUI_App& app) : m_app(&app) {}

    json call(const std::string& name, const json& args)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (!m_app)
            throw std::runtime_error("Bambu Studio is closing");
        if (m_pending)
            throw std::runtime_error("Another project tool is running. Retry when it has completed.");

        const auto request = std::make_shared<Request>();
        m_pending = request;
        try {
            m_app->CallAfter([self = shared_from_this(), request, name, args] {
                self->invoke(request, name, args);
            });
        } catch (...) {
            m_pending.reset();
            throw;
        }

        if (!m_changed.wait_for(lock, std::chrono::seconds(5), [&] { return !m_app || request->started; })) {
            m_pending.reset();
            throw std::runtime_error("The GUI did not accept the request. Close any active dialog and retry.");
        }
        m_changed.wait(lock, [&] { return !m_app || request->finished; });
        if (!request->finished)
            throw std::runtime_error("Bambu Studio is closing");
        if (request->error)
            std::rethrow_exception(request->error);
        return std::move(request->result);
    }

    void close()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_app = nullptr;
        m_changed.notify_all();
    }

private:
    struct Request
    {
        json result;
        std::exception_ptr error;
        bool started = false;
        bool finished = false;
    };

    void invoke(const std::shared_ptr<Request>& request, const std::string& name, const json& args)
    {
        GUI_App* app;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_app || m_pending != request)
                return;
            app = m_app;
            request->started = true;
            m_changed.notify_all();
        }
        try {
            request->result = run_project_tool(*app, name, args);
        } catch (...) {
            request->error = std::current_exception();
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            request->finished = true;
            m_pending.reset();
            m_changed.notify_all();
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_changed;
    GUI_App* m_app;
    std::shared_ptr<Request> m_pending;
};

uint16_t configured_port()
{
    const char* env = std::getenv("BAMBU_STUDIO_MCP_PORT");
    if (!env)
        return 13619;
    const std::string_view value(env);
    unsigned port = 0;
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, port);
    if (parsed.ec != std::errc{} || parsed.ptr != end || port == 0 || port > 65535)
        throw std::runtime_error("BAMBU_STUDIO_MCP_PORT must be an integer between 1 and 65535");
    return static_cast<uint16_t>(port);
}

} // namespace

struct LocalServer::Impl
{
    std::shared_ptr<UiGate> ui;
    McpHttpServer http;

    Impl(GUI_App& app, const std::string& token) : ui(std::make_shared<UiGate>(app)),
        http(token, [gate = ui](const PostRequest& request) {
            return handle_post(request, SLIC3R_VERSION, [gate](const std::string& name, const json& args) {
                return gate->call(name, args);
            });
        })
    {}

    ~Impl()
    {
        ui->close();
        http.stop();
    }
};

LocalServer::LocalServer(GUI_App& app)
{
    const auto* enabled = std::getenv("BAMBU_STUDIO_MCP");
    if (!enabled || std::string_view(enabled) != "1")
        return;

    try {
        const char* env_token = std::getenv("BAMBU_STUDIO_MCP_TOKEN");
        const std::string token = env_token ? env_token : "";
        if (token.size() != 64 || !std::all_of(token.begin(), token.end(), [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            }))
            throw std::runtime_error("BAMBU_STUDIO_MCP_TOKEN must contain 64 hexadecimal characters");
        auto server = std::make_unique<Impl>(app, token);
        const auto port = configured_port();
        std::string error;
        if (!server->http.start(port, error))
            throw std::runtime_error(error);
        BOOST_LOG_TRIVIAL(info) << "Native MCP listening on http://127.0.0.1:" << port << "/mcp";
        m_impl = std::move(server);
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(error) << "Could not enable native MCP: " << e.what();
    }
}

LocalServer::~LocalServer() = default;

} // namespace Slic3r::GUI::Mcp
