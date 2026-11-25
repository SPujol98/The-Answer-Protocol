#pragma once

#include "common/Socket.hpp"

#include <atomic>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace tap::gui {

/** A line received from the server, tagged by what the GUI should do with it. */
struct ServerMessage {
    enum class Kind { Reply, Event, Closed };

    Kind kind = Kind::Reply;
    std::string text;
};

/** Tags a server line as an event (EVT ...) or as a reply to a command (OK/ERR ...). */
[[nodiscard]] ServerMessage classify(std::string line);

/** Owns a connected socket: a background thread reads lines, the GUI thread drains them. */
class NetClient {
public:
    explicit NetClient(int descriptor);
    ~NetClient();

    NetClient(const NetClient&) = delete;
    NetClient& operator=(const NetClient&) = delete;

    /** Queues one command line for the writer thread; never blocks the caller. */
    bool send(std::string line);
    /** Returns every message received since the last call, oldest first. */
    [[nodiscard]] std::vector<ServerMessage> poll();
    [[nodiscard]] bool connected() const;

private:
    void read_loop();

    int descriptor_;
    OutboundChannel output_;
    std::atomic<bool> connected_{true};
    std::mutex mutex_;
    std::deque<ServerMessage> inbox_;
    std::thread reader_;
};

} // namespace tap::gui
