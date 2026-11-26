#include "gui/ClientState.hpp"
#include "gui/NetClient.hpp"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using Kind = tap::gui::ServerMessage::Kind;

void require(bool condition, const std::string& message)
{
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

/** A connected socket pair: the client end goes to NetClient, the server end stays in the test. */
struct FakeServer {
    int client = -1;
    int server = -1;

    FakeServer()
    {
        int sockets[2]{};
        require(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "socketpair creation");
        client = sockets[0];
        server = sockets[1];
    }

    ~FakeServer()
    {
        if (server >= 0)
            ::close(server);
    }

    void write(std::string_view text) const
    {
        require(::send(server, text.data(), text.size(), MSG_NOSIGNAL) ==
                    static_cast<ssize_t>(text.size()),
                "fake server write");
    }

    void close_connection()
    {
        ::close(server);
        server = -1;
    }
};

/** Polls the client until it has delivered `count` messages or two seconds have passed. */
std::vector<tap::gui::ServerMessage> wait_for(tap::gui::NetClient& client, std::size_t count)
{
    std::vector<tap::gui::ServerMessage> messages;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (messages.size() < count && std::chrono::steady_clock::now() < deadline) {
        for (tap::gui::ServerMessage& message : client.poll())
            messages.push_back(std::move(message));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return messages;
}

void test_classify_replies()
{
    // Arrange
    const std::string ok = "OK connected";
    const std::string error = "ERR 404 ITEM_NOT_FOUND";

    // Act
    const tap::gui::ServerMessage ok_message = tap::gui::classify(ok);
    const tap::gui::ServerMessage error_message = tap::gui::classify(error);

    // Assert
    require(ok_message.kind == Kind::Reply && ok_message.text == ok, "OK is a reply");
    require(error_message.kind == Kind::Reply && error_message.text == error, "ERR is a reply");
}

void test_classify_events()
{
    // Arrange
    const std::string line = "EVT STATS players=2";

    // Act
    const tap::gui::ServerMessage message = tap::gui::classify(line);

    // Assert
    require(message.kind == Kind::Event, "EVT is an event");
    require(message.text == line, "the whole line is kept");
}

void test_receives_lines_in_order()
{
    // Arrange
    FakeServer server;
    tap::gui::NetClient client(server.client);

    // Act
    server.write("OK hello proto=1\nEVT ROOM CHAT bob hi\nOK\n");
    const std::vector<tap::gui::ServerMessage> messages = wait_for(client, 3);

    // Assert
    require(messages.size() == 3, "three messages received");
    require(messages[0].text == "OK hello proto=1", "greeting first");
    require(messages[1].kind == Kind::Event, "event in the middle");
    require(messages[2].text == "OK", "reply last");
}

void test_joins_split_lines()
{
    // Arrange
    FakeServer server;
    tap::gui::NetClient client(server.client);

    // Act
    server.write("EVT GLOBAL CHAT bob hel");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    server.write("lo\n");
    const std::vector<tap::gui::ServerMessage> messages = wait_for(client, 1);

    // Assert
    require(messages.size() == 1, "one message from two chunks");
    require(messages[0].text == "EVT GLOBAL CHAT bob hello", "chunks are joined");
}

void test_send_reaches_server()
{
    // Arrange
    FakeServer server;
    tap::gui::NetClient client(server.client);

    // Act
    const bool sent = client.send("LOOK");
    tap::LineReader reader(server.server);
    std::string line;
    const tap::ReadStatus status = reader.read(line);

    // Assert
    require(sent, "send accepted");
    require(status == tap::ReadStatus::Line && line == "LOOK", "server receives the line");
}

void test_reports_closed_connection()
{
    // Arrange
    FakeServer server;
    tap::gui::NetClient client(server.client);

    // Act
    server.close_connection();
    const std::vector<tap::gui::ServerMessage> messages = wait_for(client, 1);

    // Assert
    require(messages.size() == 1 && messages[0].kind == Kind::Closed, "Closed is delivered");
    require(!client.connected(), "client knows it is disconnected");
    require(!client.send("LOOK"), "sending after close fails");
}

void test_destructor_stops_blocked_reader()
{
    // Arrange
    FakeServer server;
    auto client = std::make_unique<tap::gui::NetClient>(server.client);

    // Act
    const auto start = std::chrono::steady_clock::now();
    client.reset();
    const auto elapsed = std::chrono::steady_clock::now() - start;

    // Assert
    require(elapsed < std::chrono::seconds(1), "destructor returns while the server is silent");
}

tap::gui::ServerMessage reply(std::string text)
{
    return {Kind::Reply, std::move(text)};
}

tap::gui::ServerMessage event(std::string text)
{
    return {Kind::Event, std::move(text)};
}

void test_state_greeting_is_not_a_reply()
{
    // Arrange
    tap::gui::ClientState state;
    state.apply(reply("OK hello proto=1"));
    state.record_sent("CONNECT alice");

    // Act
    state.apply(reply("OK connected"));

    // Assert
    require(state.authenticated(), "OK connected answers CONNECT, not the greeting");
}

void test_state_failed_connect()
{
    // Arrange
    tap::gui::ClientState state;
    state.apply(reply("OK hello proto=1"));
    state.record_sent("CONNECT alice");

    // Act
    state.apply(reply("ERR 201 NAME_IN_USE"));

    // Assert
    require(!state.authenticated(), "a rejected CONNECT does not log in");
}

void test_state_events_do_not_consume_replies()
{
    // Arrange
    tap::gui::ClientState state;
    state.apply(reply("OK hello proto=1"));
    state.record_sent("CONNECT alice");

    // Act
    state.apply(event("EVT ROOM PRESENCE ENTER bob"));
    state.apply(reply("OK connected"));

    // Assert
    require(state.authenticated(), "the event in between is not taken as the reply");
}

void test_state_replies_follow_command_order()
{
    // Arrange
    tap::gui::ClientState state;
    state.apply(reply("OK hello proto=1"));
    state.record_sent("LOOK");
    state.record_sent("CONNECT alice");

    // Act
    state.apply(reply("ERR 202 NOT_CONNECTED"));
    state.apply(reply("OK connected"));

    // Assert
    require(state.authenticated(), "the second reply belongs to the second command");
}

void test_state_log_records_both_directions()
{
    // Arrange
    tap::gui::ClientState state;

    // Act
    state.apply(reply("OK hello proto=1"));
    state.record_sent("LOOK");

    // Assert
    require(state.log().size() == 2, "two log lines");
    require(state.log()[0] == "OK hello proto=1", "received line is logged");
    require(state.log()[1] == "> LOOK", "sent line is logged with a prompt");
}

void test_state_log_is_bounded()
{
    // Arrange
    tap::gui::ClientState state;
    const std::size_t total = tap::gui::ClientState::max_log_lines + 100;

    // Act
    for (std::size_t index = 0; index < total; ++index)
        state.apply(event("EVT TICK " + std::to_string(index)));

    // Assert
    require(state.log().size() == tap::gui::ClientState::max_log_lines, "log keeps its limit");
    require(state.log().back() == "EVT TICK " + std::to_string(total - 1), "newest line kept");
}

void test_state_closed_ends_session()
{
    // Arrange
    tap::gui::ClientState state;
    state.apply(reply("OK hello proto=1"));
    state.record_sent("CONNECT alice");
    state.apply(reply("OK connected"));

    // Act
    state.apply({Kind::Closed, {}});

    // Assert
    require(!state.connected(), "no longer connected");
    require(!state.authenticated(), "no longer logged in");
    require(state.log().back() == "connection closed", "the close is logged");
}

} // namespace

int main(int argc, char** argv)
{
    const std::map<std::string_view, void (*)()> tests{
        {"classify_replies", test_classify_replies},
        {"classify_events", test_classify_events},
        {"receives_lines_in_order", test_receives_lines_in_order},
        {"joins_split_lines", test_joins_split_lines},
        {"send_reaches_server", test_send_reaches_server},
        {"reports_closed_connection", test_reports_closed_connection},
        {"destructor_stops_blocked_reader", test_destructor_stops_blocked_reader},
        {"state_greeting_is_not_a_reply", test_state_greeting_is_not_a_reply},
        {"state_failed_connect", test_state_failed_connect},
        {"state_events_do_not_consume_replies", test_state_events_do_not_consume_replies},
        {"state_replies_follow_command_order", test_state_replies_follow_command_order},
        {"state_log_records_both_directions", test_state_log_records_both_directions},
        {"state_log_is_bounded", test_state_log_is_bounded},
        {"state_closed_ends_session", test_state_closed_ends_session},
    };
    if (argc == 2 && std::string_view(argv[1]) == "--list") {
        for (const auto& [name, test] : tests)
            std::cout << name << '\n';
        return EXIT_SUCCESS;
    }
    if (argc != 2) {
        std::cerr << "usage: tap-gui-tests <case> | --list\n";
        return EXIT_FAILURE;
    }
    const auto test = tests.find(argv[1]);
    if (test == tests.end()) {
        std::cerr << "unknown test case: " << argv[1] << '\n';
        return EXIT_FAILURE;
    }
    test->second();
    return EXIT_SUCCESS;
}
