// SPDX-License-Identifier: AGPL-3.0-only
#include "McpLocalServer.hpp"

#include "McpHttpServer.hpp"
#include "McpProjectTools.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r_version.h"

#include <boost/log/trivial.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>

#include <algorithm>
#include <charconv>
#include <condition_variable>
#include <cstdlib>
#include <array>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <openssl/rand.h>
#include <wx/datetime.h>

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

bool valid_token(const std::string& token)
{
    return token.size() == 64 && std::all_of(token.begin(), token.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    });
}

std::string generated_token()
{
    std::array<unsigned char, 32> bytes {};
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1)
        throw std::runtime_error("OpenSSL could not generate a Native MCP bearer token");

    static constexpr char hex[] = "0123456789abcdef";
    std::string token;
    token.reserve(bytes.size() * 2);
    for (const unsigned char byte : bytes) {
        token.push_back(hex[byte >> 4]);
        token.push_back(hex[byte & 0x0f]);
    }
    return token;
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

LocalServer::LocalServer(GUI_App& app) : m_app(&app)
{
    const auto* enabled = std::getenv("BAMBU_STUDIO_MCP");
    const bool environment_opt_in = enabled && std::string_view(enabled) == "1";
    const bool settings_enabled = app.app_config && app.app_config->get_bool(NativeMcpEnabledConfigKey);
    if (!environment_opt_in && !settings_enabled)
        return;

    std::string error;
    if (!start(error))
        BOOST_LOG_TRIVIAL(error) << "Could not enable native MCP: " << error;
}

LocalServer::~LocalServer()
{
    stop();
}

bool LocalServer::start(std::string& error)
{
    error.clear();
    if (m_impl && m_impl->http.running()) {
        m_last_error.clear();
        return true;
    }
    if (!m_app || m_app->is_closing()) {
        error = "Bambu Studio is closing";
        m_last_error = error;
        return false;
    }

    try {
        std::string token = m_bearer_token;
        const char* env_token = std::getenv("BAMBU_STUDIO_MCP_TOKEN");
        if (env_token) {
            token = env_token;
            if (!valid_token(token))
                throw std::runtime_error("BAMBU_STUDIO_MCP_TOKEN must contain 64 hexadecimal characters");
        } else {
            if (token.empty())
                token = generated_token();
        }

        auto server = std::make_unique<Impl>(*m_app, token);
        const auto port = configured_port();
        std::string start_error;
        if (!server->http.start(port, start_error))
            throw std::runtime_error(start_error);

        m_bearer_token = std::move(token);
        m_impl = std::move(server);
        m_last_error.clear();
        BOOST_LOG_TRIVIAL(info) << "Native MCP listening on " << url();
        return true;
    } catch (const std::exception& e) {
        m_impl.reset();
        error = e.what();
        m_last_error = error;
        return false;
    }
}

void LocalServer::stop()
{
    if (!m_impl)
        return;
    m_impl.reset();
}

bool LocalServer::running() const
{
    return m_impl && m_impl->http.running();
}

std::string LocalServer::url() const
{
    if (!running())
        return {};
    return "http://127.0.0.1:" + std::to_string(m_impl->http.port()) + "/mcp";
}

std::string LocalServer::bearer_token() const
{
    return running() ? m_bearer_token : std::string();
}

std::string LocalServer::last_error() const
{
    return m_last_error;
}

wxString native_mcp_codex_setup(const LocalServer& server)
{
    if (!server.running())
        return {};
    return wxString::Format(
        "[mcp_servers.bambu-studio]\n"
        "url = \"%s\"\n"
        "http_headers = { Authorization = \"Bearer %s\" }\n",
        wxString::FromUTF8(server.url().c_str()),
        wxString::FromUTF8(server.bearer_token().c_str()));
}

wxString native_mcp_test_prompt()
{
    namespace fs = boost::filesystem;

    const fs::path stl_path = fs::absolute(fs::path(Slic3r::resources_dir()) / "model" / "Bambu_Cube.stl").make_preferred();
    if (!fs::is_regular_file(stl_path))
        throw std::runtime_error("The packaged Bambu_Cube.stl model is missing from Bambu Studio resources");

    const std::string data_directory = Slic3r::data_dir();
    if (data_directory.empty())
        throw std::runtime_error("The Bambu Studio data directory is not available");
    const fs::path output_directory = fs::absolute(fs::path(data_directory)).make_preferred();
    if (!fs::is_directory(output_directory))
        throw std::runtime_error("The Bambu Studio data directory does not exist");

    const wxString timestamp = wxDateTime::Now().Format(_T("%Y%m%d_%H%M%S"));
    const std::string output_name = "Bambu_Cube_Native_MCP_" + into_u8(timestamp) + ".3mf";
    const wxString output_path = from_path(output_directory / fs::path(output_name));
    const wxString stl = from_path(stl_path);

    return wxString::Format(
        "Use the connected bambu-studio MCP tools to complete this local test. Close Bambu Studio Preferences before pasting this prompt.\n"
        "1. Call plate_inspect and continue only if plate_count is 1 and project_object_count is 0. If either condition is false, stop and ask the user to open a blank project with one plate and no objects before importing.\n"
        "2. Call project_import with this absolute path: \"%s\"\n"
        "3. Call plate_inspect to discover the exact installed Bambu Lab H3C machine preset with a 0.4 nozzle variant. If it is missing, ask the user to install it and stop. Use only the exact installed machine name.\n"
        "4. Call plate_inspect again with the exact machine name, then find the exact compatible 0.20mm Standard process and Bambu PLA Basic filament for that machine. If either is missing, report exactly what is missing and stop.\n"
        "5. Call presets_select with those exact names and the current single filament slot.\n"
        "6. Call plate_slice, then poll plate_statistics until status is sliced. Report the returned normal-mode print time and filament volume, mass, and length when available.\n"
        "7. Call project_save with this new absolute path: \"%s\". If this exact path already exists, ask the user for a distinct new absolute .3mf path and do not save until they provide one. Do not overwrite an existing file.\n"
        "8. Report the absolute saved path.\n"
        "Do not send anything to a printer, publish anything, or use cloud or publishing operations.",
        stl, output_path);
}

} // namespace Slic3r::GUI::Mcp
