#include "common/Logger.hpp"
#include "common/Protocol.hpp"
#include "common/Socket.hpp"
#include "server/Game.hpp"
#include "server/World.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <map>
#include <memory>
#include <netdb.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {

constexpr std::size_t max_connections = 128;
constexpr auto connect_timeout = std::chrono::seconds(5);
volatile std::sig_atomic_t stop_requested = 0;

void handle_signal(int)
{
    stop_requested = 1;
}

struct Options {
    std::string host = "127.0.0.1";
    std::string port = "4242";
    std::string world = "world.yaml";
};

Options parse_options(int argc, char** argv)
{
    Options options;
    for (int index = 1; index < argc; index += 2) {
        if (index + 1 >= argc)
            throw std::runtime_error("Expected a value after " + std::string(argv[index]));
        const std::string flag = argv[index];
        if (flag == "--host")
            options.host = argv[index + 1];
        else if (flag == "--port")
            options.port = argv[index + 1];
        else if (flag == "--world")
            options.world = argv[index + 1];
        else
            throw std::runtime_error("Unknown option: " + flag);
    }
    return options;
}

int create_listener(const Options& options)
{
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    addrinfo* addresses = nullptr;
    const char* host = options.host.empty() ? nullptr : options.host.c_str();
    if (::getaddrinfo(host, options.port.c_str(), &hints, &addresses) != 0)
        return -1;

    int listener = -1;
    for (addrinfo* address = addresses; address != nullptr; address = address->ai_next) {
        listener = ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (listener < 0)
            continue;
        int reuse = 1;
        ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        if (::bind(listener, address->ai_addr, address->ai_addrlen) == 0 &&
            ::listen(listener, 64) == 0)
            break;
        ::close(listener);
        listener = -1;
    }
    ::freeaddrinfo(addresses);
    return listener;
}

std::string peer_address(const sockaddr_storage& address, socklen_t length)
{
    char host[NI_MAXHOST]{};
    char service[NI_MAXSERV]{};
    if (::getnameinfo(reinterpret_cast<const sockaddr*>(&address), length, host, sizeof(host),
                      service, sizeof(service), NI_NUMERICHOST | NI_NUMERICSERV) != 0)
        return "unknown";
    return std::string(host) + ':' + service;
}

std::string peer_host(const sockaddr_storage& address, socklen_t length)
{
    char host[NI_MAXHOST]{};
    if (::getnameinfo(reinterpret_cast<const sockaddr*>(&address), length, host, sizeof(host),
                      nullptr, 0, NI_NUMERICHOST) != 0)
        return "unknown";
    return host;
}

struct ConnectionSlot { // RAII guard for active connection slot
    std::atomic<std::size_t>& counter;
    explicit ConnectionSlot(std::atomic<std::size_t>& active) : counter(active)
    {
        counter.fetch_add(1, std::memory_order_relaxed);
    }
    ~ConnectionSlot()
    {
        counter.fetch_sub(1, std::memory_order_relaxed);
    }
    ConnectionSlot(const ConnectionSlot&) = delete;
    ConnectionSlot& operator=(const ConnectionSlot&) = delete;
};

void serve_client(int descriptor, std::string remote, std::shared_ptr<tap::Game> game,
                  std::shared_ptr<tap::Logger> logger, std::atomic<std::size_t>& active_connections)
{
    ConnectionSlot slot(active_connections); // Track active client until thread exits
    auto output = std::make_shared<tap::OutboundChannel>(descriptor);
    try {
        output->start();
    }
    catch (const std::exception& exception) {
        logger->error("writer_thread_failed", {{"remote", remote}, {"reason", exception.what()}});
        ::close(descriptor);
        return;
    }

    timeval recv_timeout{}; // Timeout while waiting for CONNECT
    recv_timeout.tv_sec = static_cast<time_t>(connect_timeout.count());
    ::setsockopt(descriptor, SOL_SOCKET, SO_RCVTIMEO, &recv_timeout, sizeof(recv_timeout));

    const std::string greeting = tap::ok("hello proto=1");
    if (!output->enqueue(greeting)) {
        output->stop(false);
        ::close(descriptor);
        return;
    }
    logger->info("response", {{"remote", remote}, {"response", greeting}});
    tap::LineReader reader(descriptor);
    std::string player_name;
    bool graceful = false;
    auto window_start = std::chrono::steady_clock::now();
    unsigned commands = 0;
    const auto log_reply = [&](const std::string& reply) {
        if (reply.starts_with("ERR"))
            logger->warn("response_error", {{"remote", remote}, {"response", reply}});
        else
            logger->info("response", {{"remote", remote}, {"response", reply}});
    };

    while (output->running()) {
        std::string line;
        errno = 0;
        const tap::ReadStatus status = reader.read(line);
        if (status == tap::ReadStatus::TooLong) {
            output->enqueue(tap::error(400, "BAD_REQUEST"));
            logger->warn("line_too_long", {{"remote", remote}});
            continue;
        }
        if (status != tap::ReadStatus::Line) {
            if (player_name.empty() && (errno == EAGAIN || errno == EWOULDBLOCK))
                logger->warn("connect_timeout", {{"remote", remote}});
            break;
        }
        if (!tap::is_safe_text(line)) {
            const std::string reply = tap::error(400, "BAD_REQUEST");
            output->enqueue(reply);
            logger->warn("response_error", {{"remote", remote}, {"response", reply}});
            continue;
        }

        const auto now = std::chrono::steady_clock::now();
        if (now - window_start >= std::chrono::seconds(1)) {
            window_start = now;
            commands = 0;
        }
        if (++commands == 21)
            logger->warn("abuse_command_flood", {{"remote", remote}, {"player", player_name}});

        const tap::Command command = tap::parse_command(line);
        logger->info("command_received",
                     {{"remote", remote}, {"player", player_name}, {"line", line}});
        if (player_name.empty()) {
            if (command.name == "CONNECT" && command.arguments.size() == 1) {
                const std::string reply = game->connect(command.arguments.front(), output);
                log_reply(reply);
                if (!reply.starts_with("ERR")) {
                    player_name = command.arguments.front();
                    timeval no_timeout{}; // Clear CONNECT timeout once authenticated
                    ::setsockopt(descriptor, SOL_SOCKET, SO_RCVTIMEO, &no_timeout,
                                 sizeof(no_timeout));
                }
                continue;
            }
            const tap::CommandResult result = tap::Game::handle_unauthenticated(command);
            output->enqueue(result.reply);
            log_reply(result.reply);
            if (result.quit) {
                graceful = true;
                break;
            }
            continue;
        }

        const tap::CommandResult result = game->handle(player_name, command);
        if (!output->enqueue(result.reply))
            break;
        if (result.quit) {
            graceful = true;
            break;
        }
    }

    if (!player_name.empty())
        game->disconnect(player_name);
    output->stop(graceful);
    ::shutdown(descriptor, SHUT_RDWR);
    ::close(descriptor);
    logger->info("connection_close", {{"remote", remote}, {"player", player_name}});
}

} // namespace

int main(int argc, char** argv)
{
    std::signal(SIGPIPE, SIG_IGN);
    struct sigaction signal_action{};
    signal_action.sa_handler = handle_signal;
    ::sigemptyset(&signal_action.sa_mask);
    signal_action.sa_flags = 0;
    ::sigaction(SIGINT, &signal_action, nullptr);
    ::sigaction(SIGTERM, &signal_action, nullptr);
    auto logger = std::make_shared<tap::Logger>();
    try {
        const Options options = parse_options(argc, argv);
        auto game = std::make_shared<tap::Game>(tap::World::load(options.world), *logger);
        const int listener = create_listener(options);
        if (listener < 0)
            throw std::runtime_error("Could not bind " + options.host + ':' + options.port);

        logger->info("server_started",
                     {{"host", options.host}, {"port", options.port}, {"world", options.world}});
        std::map<std::string, std::deque<std::chrono::steady_clock::time_point>> recent_connections;
        std::atomic<std::size_t> active_connections{0};
        while (stop_requested == 0) {
            sockaddr_storage address{};
            socklen_t length = sizeof(address);
            const int descriptor =
                ::accept(listener, reinterpret_cast<sockaddr*>(&address), &length);
            if (descriptor < 0) {
                if (errno == EINTR)
                    continue;
                logger->error("accept_failed", {{"reason", std::strerror(errno)}});
                std::this_thread::sleep_for(std::chrono::milliseconds(100)); // Backoff
                continue;
            }
            if (active_connections.load(std::memory_order_relaxed) >= max_connections) {
                logger->warn("max_connections_reached",
                             {{"limit", std::to_string(max_connections)}});
                ::close(descriptor);
                continue;
            }
            timeval send_timeout{};
            send_timeout.tv_sec = 2;
            ::setsockopt(descriptor, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));
            const std::string remote = peer_address(address, length);
            const std::string host = peer_host(address, length);
            const auto now = std::chrono::steady_clock::now();
            for (auto it = recent_connections.begin(); it != recent_connections.end();) {
                auto& entries = it->second;
                while (!entries.empty() && now - entries.front() > std::chrono::seconds(10))
                    entries.pop_front();
                if (entries.empty())
                    it = recent_connections.erase(it);
                else
                    ++it;
            }
            auto& history = recent_connections[host];
            history.push_back(now);
            if (history.size() == 11)
                logger->warn("abuse_rapid_connections",
                             {{"host", host}, {"count", std::to_string(history.size())}});
            logger->info("connection_open", {{"remote", remote}});
            try {
                std::thread(serve_client, descriptor, remote, game, logger,
                            std::ref(active_connections))
                    .detach();
            }
            catch (const std::exception& exception) {
                logger->error("connection_thread_failed",
                              {{"remote", remote}, {"reason", exception.what()}});
                ::close(descriptor);
            }
        }
        ::close(listener); // Close listening socket on shutdown
        logger->info("server_stopping", {}); // Log before Logger destructor drains queue
        return EXIT_SUCCESS;
    }
    catch (const std::exception& exception) {
        logger->error("server_fatal", {{"reason", exception.what()}});
        std::cerr << "tap-server: " << exception.what() << '\n';
        return EXIT_FAILURE;
    }
}
