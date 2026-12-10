// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <memory>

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

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

}
}
