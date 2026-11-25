#include "gui/NetClient.hpp"

#include <cstdlib>
#include <iostream>
#include <map>
#include <string>
#include <string_view>

namespace {

using Kind = tap::gui::ServerMessage::Kind;

void require(bool condition, const std::string& message)
{
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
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

} // namespace

int main(int argc, char** argv)
{
    const std::map<std::string_view, void (*)()> tests{
        {"classify_replies", test_classify_replies},
        {"classify_events", test_classify_events},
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
