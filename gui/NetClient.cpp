#include "gui/NetClient.hpp"

#include <unistd.h>

namespace tap::gui {

ServerMessage classify(std::string line)
{
    const ServerMessage::Kind kind =
        line.starts_with("EVT ") ? ServerMessage::Kind::Event : ServerMessage::Kind::Reply;
    return {kind, std::move(line)};
}

} // namespace tap::gui
