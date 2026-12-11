// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <memory>
#include <string>

#include <wx/string.h>

namespace Slic3r::GUI {
class GUI_App;

namespace Mcp {

class LocalServer
{
public:
    explicit LocalServer(GUI_App& app);
    ~LocalServer();

    LocalServer(const LocalServer&) = delete;
    LocalServer& operator=(const LocalServer&) = delete;

    bool start(std::string& error);
    void stop();
    bool running() const;
    std::string url() const;
    std::string bearer_token() const;
    std::string last_error() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    GUI_App* m_app {nullptr};
    std::string m_bearer_token;
    std::string m_last_error;
};

inline constexpr auto NativeMcpEnabledConfigKey = "native_mcp_enabled";

wxString native_mcp_codex_setup(const LocalServer& server);
wxString native_mcp_test_prompt();

}
}
