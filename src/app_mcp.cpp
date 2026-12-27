#include "app.hpp"
#include "utf8.hpp"
#include "../third_party/json.hpp"

#include <algorithm>

namespace mist {
using nlohmann::json;

bool App::takeMcpAction(McpAction& action) {
    if (mcpActions_.empty()) return false;
    action = mcpActions_.front();
    mcpActions_.pop_front();
    return true;
}

void App::setMcpState(bool enabled, bool attached, bool controlled, const std::string& notice) {
    if (enabled != mcpEnabled_ || attached != mcpAttached_ || controlled != mcpControlled_ ||
        (!notice.empty() && notice != mcpNotice_)) {
        mouseHitsValid_ = false;
        dirty_ = true;
    }
    if (controlled != mcpControlled_) {
        mouseMenuOpen_ = false;
        mouseKeyboard_ = false;
    }
    mcpEnabled_ = enabled;
    mcpAttached_ = attached;
    mcpControlled_ = controlled;
    if (!notice.empty()) mcpNotice_ = notice;
}

void App::onKeyMcpSettings(const InputEvent& ev) {
    if (ev.key == Key::Esc) {
        if (mcpReturn_ == Screen::Settings) {
            screen_ = Screen::Settings;
            panel_ = Panel::None;
            focus_ = Focus::Left;
            dirty_ = true;
        } else {
            enterServerList();
        }
        return;
    }
    if (ev.key == Key::Enter && mcpActions_.empty()) mcpActions_.push_back(McpAction::Toggle);
    if (ev.key == Key::Char && (ev.ch == L'c' || ev.ch == L'C') && mcpEnabled_ && mcpActions_.size() < 2)
        mcpActions_.push_back(McpAction::Copy);
}

namespace {
std::string toolError(const char* message) {
    return json{{"ok", false}, {"error", message}}.dump();
}

// Bound server-provided text and remove terminal escapes/control characters.
std::string excerpt(const std::string& text) {
    std::string out;
    for (size_t i = 0; i < text.size() && out.size() < 512;) {
        if (text[i] == '\x1b') {
            i += (std::max)(size_t{1}, ansi_seq_len(text.data() + i, text.size() - i));
            continue;
        }
        size_t n = 0;
        const auto cp = utf8_decode(text.data() + i, text.size() - i, n);
        if (!n || out.size() + n > 512) break;
        if (cp >= 32 && (cp < 127 || cp >= 160)) out.append(text, i, n);
        else if (cp == '\n' || cp == '\r' || cp == '\t') out += ' ';
        i += n;
    }
    return out;
}

bool validGameText(const std::string& text) {
    if (text.empty() || text.size() > 1024 || text.find_first_not_of(' ') == std::string::npos) return false;
    size_t units = 0;
    for (size_t i = 0; i < text.size();) {
        size_t n = 0;
        const auto cp = utf8_decode(text.data() + i, text.size() - i, n);
        if (!n || cp < 32 || (cp >= 127 && cp < 160) || cp == 0xa7) return false;
        units += cp > 0xffff ? 2 : 1;
        if (units > 256) return false;
        i += n;
    }
    return true;
}
}

std::string App::mcpOperate(const std::string& name, const std::string& arguments) {
    const auto dump = [](const json& j) { return j.dump(-1, ' ', false, json::error_handler_t::replace); };
    const json args = json::parse(arguments, nullptr, false);
    if (!args.is_object()) return toolError("Expected an arguments object.");

    if (name == "status") {
        json sessions = json::array();
        for (size_t i = 0; i < sessions_.size() && i < 128; ++i) {
            const auto& s = *sessions_[i];
            const char* state = s.conn == ConnState::Playing ? "playing" :
                                s.conn == ConnState::Connecting ? "connecting" :
                                s.conn == ConnState::Login ? "login" :
                                s.conn == ConnState::Disconnected ? "disconnected" : "idle";
            sessions.push_back({{"session", s.id}, {"server", excerpt(s.title)}, {"state", state},
                                {"version", excerpt(s.actualVersion)}, {"health", s.health},
                                {"food", s.food}, {"latency", s.latency}, {"players", s.players.size()},
                                {"foreground", static_cast<int>(i) == fg_}});
        }
        return dump({{"ok", true}, {"controlled", mcpControlled_}, {"sessions", sessions},
                     {"sessions_truncated", sessions_.size() > 128}});
    }
    if (name == "list_servers") {
        json servers = json::array();
        const size_t offset = args.value("offset", size_t{0});
        for (size_t i = offset; i < cfg_.servers.size() && servers.size() < 50; ++i) {
            const auto& s = cfg_.servers[i];
            const auto* status = statusFor(s);
            servers.push_back({{"index", i}, {"name", excerpt(s.name)}, {"host", excerpt(s.host)},
                               {"port", s.port}, {"version", excerpt(s.version)},
                               {"online", status && status->ok}});
        }
        return dump({{"ok", true}, {"servers", servers}, {"total", cfg_.servers.size()}});
    }
    if (name == "connect_server") {
        if (!mcpControlled_) return toolError("Call acquire_control first.");
        const size_t i = args.at("index").get<size_t>();
        if (i >= cfg_.servers.size()) return toolError("Unknown saved server index.");
        if (!bridge_.alive()) return toolError("Minecraft backend unavailable.");
        serverSel_ = static_cast<int>(i);
        connectSelectedServer();
        return dump({{"ok", true}, {"session", fg()->id}, {"note", "Use status to check login progress."}});
    }

    const std::string id = args.value("session", std::string());
    const int index = id.empty() ? fg_ : indexOfSession(id);
    if (index < 0 || index >= static_cast<int>(sessions_.size()))
        return toolError("No such session; call status to find session IDs.");
    auto& s = *sessions_[static_cast<size_t>(index)];
    if (name == "read_chat") {
        const size_t limit = args.value("limit", size_t{20});
        const bool incremental = args.contains("after");
        const uint64_t after = args.value("after", uint64_t{0});
        json lines = json::array();
        const auto append = [&](const ChatLine& l) {
            lines.push_back({{"id", l.sequence}, {"time", l.time}, {"sender", excerpt(l.sender)},
                             {"text", excerpt(l.plain)}, {"kind", l.type == 0 ? "chat" : "system"}});
        };
        if (incremental) {
            for (const auto& l : s.chat) {
                if (l.serverMessage && l.sequence > after) append(l);
                if (lines.size() == limit) break;
            }
        } else {
            for (auto it = s.chat.rbegin(); it != s.chat.rend() && lines.size() < limit; ++it)
                if (it->serverMessage) append(*it);
            std::reverse(lines.begin(), lines.end());
        }
        return dump({{"ok", true}, {"session", s.id}, {"messages", lines},
                     {"next_after", lines.empty() ? after : lines.back().at("id").get<uint64_t>()}});
    }
    if (name == "list_players") {
        json players = json::array();
        for (const auto& p : s.players) {
            if (players.size() == 100) break;
            players.push_back({{"name", excerpt(p.name)}, {"ping", p.ping}, {"self", p.self}});
        }
        return dump({{"ok", true}, {"session", s.id}, {"players", players}, {"total", s.players.size()}});
    }
    if (!mcpControlled_) return toolError("Call acquire_control first.");
    if (name == "focus_session") {
        setForeground(index);
        return dump({{"ok", true}});
    }
    if (name == "disconnect_session") {
        if (index == fg_) leaveChat(true);
        else destroySession(index);
        return dump({{"ok", true}});
    }
    if (name == "send_chat" || name == "send_game_command") {
        if (s.conn != ConnState::Playing) return toolError("Session is not in game.");
        std::string text = args.at("text").get<std::string>();
        if (name == "send_game_command" && !text.empty() && text.front() == '/') text.erase(0, 1);
        if (!validGameText(text)) return toolError("Expected one line of 1–256 characters without control or format codes.");
        if (name == "send_chat" && text[text.find_first_not_of(' ')] == '/')
            return toolError("Use send_game_command for Minecraft slash commands.");
        if (name == "send_game_command" && text[text.find_first_not_of(' ')] == '/')
            return toolError("Expected at most one leading slash.");
        const auto packet = json{{"cmd", name == "send_chat" ? "chat" : "command"},
                                 {"session", s.id}, {"text", text}};
        if (!bridge_.send(packet.dump())) return toolError("Minecraft backend unavailable; nothing sent.");
        return dump({{"ok", true}, {"note", "Submitted to the bridge; server acceptance is not confirmed."}});
    }
    return toolError("Unknown operation.");
}
}
