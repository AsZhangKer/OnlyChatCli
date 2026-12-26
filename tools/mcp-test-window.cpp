// Test-only window state: the release EXE is the stdio process, and the client
// code below hosts the real MCP pipe, App and Go bridge without a desktop/clipboard.
#include "app.hpp"
#include "mcp.hpp"

#include <cstdio>

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 2;
    mist::Bridge bridge;
    if (!bridge.start(argv[1], L"", L"", mist::Bridge::Backend::Go)) return 3;
    mist::App app(bridge);
    app.startup();
    mist::McpEndpoint endpoint;
    if (!endpoint.enable()) return 4;
    std::puts(endpoint.connectionConfig().c_str());
    std::fflush(stdout);
    const auto stop = std::chrono::steady_clock::now() + std::chrono::seconds(45);
    const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    while (std::chrono::steady_clock::now() < stop) {
        DWORD available = 0;
        if (!PeekNamedPipe(input, nullptr, 0, nullptr, &available, nullptr)) break;
        if (available) {
            const int cmd = std::getchar();
            if (cmd != 'R') break;
            mist::InputEvent key{};
            key.key = mist::Key::F12;
            app.onKey(key);
            mist::App::McpAction action{};
            if (!app.takeMcpAction(action) || action != mist::App::McpAction::Revoke) return 5;
            endpoint.disable();
            app.setMcpState(false, false, false);
            std::puts("revoked");
            std::fflush(stdout);
        }
        std::string line;
        for (int i = 0; i < 512 && bridge.tryPop(line); ++i) app.onBackendEvent(line);
        app.tick();
        endpoint.tick(app);
        Sleep(5); // Mirror the UI loop cadence; the tests synchronize on responses, not delays.
    }
    endpoint.disable();
    bridge.send("{\"cmd\":\"quit\"}");
    bridge.stop();
    return 0;
}
