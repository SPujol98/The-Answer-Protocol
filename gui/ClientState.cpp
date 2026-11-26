#include "gui/ClientState.hpp"

#include "common/Protocol.hpp"

#include <utility>

namespace tap::gui {

void ClientState::record_sent(std::string_view line)
{
    pending_.push_back(parse_command(line).name);
    add_log("> " + std::string(line));
}

void ClientState::apply(const ServerMessage& message)
{
    if (message.kind == ServerMessage::Kind::Closed) {
        connected_ = false;
        authenticated_ = false;
        pending_.clear();
        add_log("connection closed");
        return;
    }
    add_log(message.text);
    if (message.kind != ServerMessage::Kind::Reply)
        return;
    if (!greeted_) {
        greeted_ = true;
        return;
    }
    if (pending_.empty())
        return;
    const std::string command = std::move(pending_.front());
    pending_.pop_front();
    if (command == "CONNECT" && message.text.starts_with("OK"))
        authenticated_ = true;
}

const std::deque<std::string>& ClientState::log() const
{
    return log_;
}

bool ClientState::authenticated() const
{
    return authenticated_;
}

bool ClientState::connected() const
{
    return connected_;
}

void ClientState::add_log(std::string line)
{
    log_.push_back(std::move(line));
    if (log_.size() > max_log_lines)
        log_.pop_front();
}

} // namespace tap::gui
