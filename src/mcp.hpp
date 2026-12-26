#pragma once

#include <windows.h>
#include <chrono>
#include <string>

namespace mist {
class App;

// Window-local endpoint. The UI is the only owner of control and game state.
class McpEndpoint {
public:
    McpEndpoint() = default;
    ~McpEndpoint();
    McpEndpoint(const McpEndpoint&) = delete;
    McpEndpoint& operator=(const McpEndpoint&) = delete;

    bool enable();
    void disable();
    std::string connectionConfig() const;
    void tick(App& app);

private:
    enum class Phase { Connect, Read, Write };
    void resetConnection();
    bool process(App& app, const std::string& line);

    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    HANDLE event_ = nullptr;
    OVERLAPPED io_{};
    Phase phase_ = Phase::Connect;
    bool pending_ = false;
    bool authenticated_ = false;
    bool controlled_ = false;
    std::string token_;
    std::string input_;
    std::string output_;
    DWORD written_ = 0;
    char chunk_[4096]{};
    std::chrono::steady_clock::time_point connectedAt_{};
    std::chrono::steady_clock::time_point leaseUntil_{};
};

int runMcpStdio(int argc, char** argv);
}
