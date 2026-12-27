// Mistcraft Client —— 配置持久化实现
#include "config.hpp"

#include <windows.h>

#include <cstdio>
#include <string>

#include "../third_party/json.hpp"

namespace mist {

namespace {

// exe 所在目录（运行目录）
std::wstring exeDirW() {
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (n == 0) return {};
    std::wstring path(buf, n);
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return L".";
    return path.substr(0, pos);
}

bool dirWritable(const std::wstring& dir) {
    if (dir.empty()) return false;
    const std::wstring probe = dir + L"\\.mistcraft_write_test";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

std::wstring appDataDir() {
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD n = GetEnvironmentVariableW(L"APPDATA", buf, static_cast<DWORD>(std::size(buf)));
    std::wstring base = (n > 0) ? std::wstring(buf, n) : L".";
    base += L"\\Mistcraft";
    CreateDirectoryW(base.c_str(), nullptr);
    return base;
}

// 数据目录（config.json 等）：
//   1. 环境变量 MISTCRAFT_DATA_DIR（测试/便携启动器用）
//   2. 默认放在「运行目录」= exe 所在目录，整包拷走即可带走配置和服务器清单
//   3. 运行目录不可写（比如装在 Program Files 下）才退回 %APPDATA%\Mistcraft
std::wstring dataDirW() {
    static std::wstring cached;
    static bool resolved = false;
    if (resolved) return cached;
    resolved = true;

    wchar_t buf[MAX_PATH * 2]{};
    const DWORD n = GetEnvironmentVariableW(L"MISTCRAFT_DATA_DIR", buf,
                                            static_cast<DWORD>(std::size(buf)));
    if (n > 0) {
        cached.assign(buf, n);
        CreateDirectoryW(cached.c_str(), nullptr);
        return cached;
    }
    const std::wstring exeDir = exeDirW();
    if (!exeDir.empty() && dirWritable(exeDir)) {
        cached = exeDir;
        return cached;
    }
    cached = appDataDir();
    return cached;
}

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int need = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                         nullptr, 0, nullptr, nullptr);
    if (need <= 0) return {};
    std::string out(static_cast<size_t>(need), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), need,
                        nullptr, nullptr);
    return out;
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int need = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                                         nullptr, 0);
    if (need <= 0) return {};
    std::wstring out(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), need);
    return out;
}

std::wstring configFilePathW() {
    return dataDirW() + L"\\config.json";
}

}  // namespace

std::string configPath() {
    return wideToUtf8(configFilePathW());
}

// 从系统用户名派生一个合法的 Minecraft 离线用户名（3-16 位字母数字下划线）
std::string defaultPlayerName() {
    const char* sys = std::getenv("USERNAME");
    if (!sys) sys = std::getenv("USER");
    std::string out;
    if (sys) {
        for (const char* p = sys; *p && out.size() < 16; ++p) {
            const unsigned char c = static_cast<unsigned char>(*p);
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                c == '_') {
                out += static_cast<char>(c);
            }
        }
    }
    if (out.size() < 3) return "Player";
    return out;
}

std::string dataDir() {
    return wideToUtf8(dataDirW());
}

Config loadConfig() {
    Config cfg;
    const std::wstring path = configFilePathW();
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, path.c_str(), L"rb") != 0 || !fp) {
        // 首次运行：不预置任何服务器，由用户在界面里自行添加；
        // 账户名从系统用户名派生，用户可在账户列表里改成自己想用的名字
        cfg.accounts.push_back(Account{defaultPlayerName(), "offline", {}, {}, false});
        saveConfig(cfg);
        return cfg;
    }
    std::string text;
    char buf[4096];
    size_t got = 0;
    while ((got = std::fread(buf, 1, sizeof(buf), fp)) > 0) text.append(buf, got);
    std::fclose(fp);

    try {
        const auto j = nlohmann::json::parse(text);
        if (j.contains("accounts") && j["accounts"].is_array()) {
            for (const auto& a : j["accounts"]) {
                Account acc;
                acc.name = a.value("name", "");
                acc.auth = a.value("auth", "offline");
                acc.uuid = a.value("uuid", "");
                acc.email = a.value("email", "");
                acc.loggedIn = a.value("loggedIn", false);
                // 正版账户即使还没登录成功也保留（名字可能暂时是邮箱）
                if (!acc.name.empty()) cfg.accounts.push_back(std::move(acc));
            }
        }
        if (j.contains("servers") && j["servers"].is_array()) {
            for (const auto& s : j["servers"]) {
                ServerEntry se;
                se.host = s.value("host", "");
                if (se.host.empty()) continue;
                se.name = s.value("name", se.host);
                se.port = s.value("port", 25565);
                se.version = s.value("version", "auto");
                cfg.servers.push_back(std::move(se));
            }
        }
        cfg.lastAccount = j.value("lastAccount", "");
        cfg.lastServer = j.value("lastServer", "");
        cfg.scrollStep = j.value("scrollStep", 1);
        if (cfg.scrollStep < 1) cfg.scrollStep = 1;
        if (cfg.scrollStep > 8) cfg.scrollStep = 8;
        cfg.showPlayerList = j.value("showPlayerList", false);
        cfg.nfFont = j.value("nfFont", false);
        cfg.msaClientId = j.value("msaClientId", "");
    } catch (...) {
        // 配置损坏时不让程序崩，退回默认值
        cfg = Config{};
    }

    if (cfg.accounts.empty()) {
        cfg.accounts.push_back(Account{defaultPlayerName(), "offline", {}, {}, false});
    }
    return cfg;
}

bool saveConfig(const Config& cfg) {
    nlohmann::json j;
    j["accounts"] = nlohmann::json::array();
    for (const auto& a : cfg.accounts) {
        j["accounts"].push_back({{"name", a.name},
                                 {"auth", a.auth},
                                 {"uuid", a.uuid},
                                 {"email", a.email},
                                 {"loggedIn", a.loggedIn}});
    }
    j["servers"] = nlohmann::json::array();
    for (const auto& s : cfg.servers) {
        j["servers"].push_back(
            {{"name", s.name}, {"host", s.host}, {"port", s.port}, {"version", s.version}});
    }
    j["lastAccount"] = cfg.lastAccount;
    j["lastServer"] = cfg.lastServer;
    int step = cfg.scrollStep;
    if (step < 1) step = 1;
    if (step > 8) step = 8;
    j["scrollStep"] = step;
    j["showPlayerList"] = cfg.showPlayerList;
    j["nfFont"] = cfg.nfFont;
    if (!cfg.msaClientId.empty()) j["msaClientId"] = cfg.msaClientId;

    const std::string text = j.dump(2);
    const std::wstring path = configFilePathW();
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, path.c_str(), L"wb") != 0 || !fp) return false;
    const size_t written = std::fwrite(text.data(), 1, text.size(), fp);
    std::fclose(fp);
    return written == text.size();
}

void applyLocalClientIdEnv() {
    wchar_t probe[2]{};
    if (GetEnvironmentVariableW(L"MISTCRAFT_CLIENT_ID", probe,
                                static_cast<DWORD>(std::size(probe))) > 0) {
        return;
    }
    const Config cfg = loadConfig();
    if (cfg.msaClientId.empty()) return;
    const std::wstring wide = utf8ToWide(cfg.msaClientId);
    if (!wide.empty()) SetEnvironmentVariableW(L"MISTCRAFT_CLIENT_ID", wide.c_str());
}

}  // namespace mist
