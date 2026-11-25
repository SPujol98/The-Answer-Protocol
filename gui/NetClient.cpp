#include "gui/NetClient.hpp"

#include <iterator>
#include <unistd.h>
#include <utility>

namespace tap::gui {

ServerMessage classify(std::string line)
{
    const ServerMessage::Kind kind =
        line.starts_with("EVT ") ? ServerMessage::Kind::Event : ServerMessage::Kind::Reply;
    return {kind, std::move(line)};
}

NetClient::NetClient(int descriptor) : descriptor_(descriptor), output_(descriptor)
{
    output_.start();
    reader_ = std::thread(&NetClient::read_loop, this);
}

NetClient::~NetClient()
{
    output_.stop(false);
    if (reader_.joinable())
        reader_.join();
    ::close(descriptor_);
}

bool NetClient::send(std::string line)
{
    return connected_ && output_.enqueue(std::move(line));
}

std::vector<ServerMessage> NetClient::poll()
{
    std::deque<ServerMessage> received;
    {
        std::lock_guard lock(mutex_);
        received.swap(inbox_);
    }
    return {std::make_move_iterator(received.begin()), std::make_move_iterator(received.end())};
}

bool NetClient::connected() const
{
    return connected_;
}

void NetClient::read_loop()
{
    LineReader reader(descriptor_);
    while (true) {
        std::string line;
        const ReadStatus status = reader.read(line);
        if (status == ReadStatus::TooLong)
            continue;
        if (status != ReadStatus::Line)
            break;
        std::lock_guard lock(mutex_);
        inbox_.push_back(classify(std::move(line)));
    }
    connected_ = false;
    std::lock_guard lock(mutex_);
    inbox_.push_back({ServerMessage::Kind::Closed, {}});
}

} // namespace tap::gui
