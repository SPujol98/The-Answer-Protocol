#pragma once

#include "gui/NetClient.hpp"

#include <cstddef>
#include <deque>
#include <string>
#include <string_view>

namespace tap::gui {

/** What the GUI knows about the session, rebuilt only from the lines the server sends. */
class ClientState {
public:
    static constexpr std::size_t max_log_lines = 500;

    /** Remembers a command that was just sent, so its reply can be matched later. */
    void record_sent(std::string_view line);
    /** Updates the state with one message received from the server. */
    void apply(const ServerMessage& message);

    [[nodiscard]] const std::deque<std::string>& log() const;
    [[nodiscard]] bool authenticated() const;
    [[nodiscard]] bool connected() const;

private:
    void add_log(std::string line);

    std::deque<std::string> log_;
    std::deque<std::string> pending_;
    bool greeted_ = false;
    bool authenticated_ = false;
    bool connected_ = true;
};

} // namespace tap::gui
