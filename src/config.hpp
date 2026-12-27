// Mistcraft Client —— 配置持久化
//
// 保存账户与服务器列表到 %APPDATA%\Mistcraft\config.json。
// 只存非敏感信息：用户名、认证方式、正版账户的 UUID 与登录状态。
// 令牌由后端放在 msa-cache 目录里，配置文件不碰。
#pragma once

#include <string>
#include <vector>

namespace mist {

struct Account {
    std::string name;             // 玩家名（离线=自己起；正版=登录后的真实名）
    std::string auth = "offline"; // offline | microsoft
    std::string uuid;             // 正版登录后拿到的档案 ID
    std::string email;            // 正版账户标识，用于 token 缓存目录与再次登录
    bool loggedIn = false;        // 正版账户是否已经完成过登录
};

struct ServerEntry {
    std::string name;           // 显示名，空则用 host
    std::string host;
    int port = 25565;
    std::string version = "auto";
};

struct Config {
    std::vector<Account> accounts;
    std::vector<ServerEntry> servers;
    std::string lastAccount;
    std::string lastServer;
    int scrollStep = 1;         // 滚轮每格滚动行数
    bool showPlayerList = false;
    bool nfFont = false;        // NF（Nerd Font）图标/符号模式
};

// 配置文件绝对路径（目录不存在时自动创建）
std::string configPath();

// 数据目录（%APPDATA%\Mistcraft）
std::string dataDir();

// 读取；文件不存在时返回默认配置并写入一次
Config loadConfig();

// 写入
bool saveConfig(const Config& cfg);

}  // namespace mist
