#include "common/Protocol.hpp"
#include "server/Game.hpp"
#include "server/World.hpp"

#include <cstdlib>
#include <initializer_list>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace {

class FakeSink final : public tap::MessageSink {
public:
    bool enqueue(std::string message) override
    {
        messages.push_back(std::move(message));
        return true;
    }

    std::vector<std::string> messages;
};

void require(bool condition, const std::string& message)
{
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

tap::CommandResult run(tap::Game& game, const std::string& player, const std::string& command)
{
    return game.handle(player, tap::parse_command(command));
}

using Steps = std::initializer_list<std::string_view>;

/** Moves a player through a sequence of directions, failing the test on a blocked exit. */
void walk(tap::Game& game, const std::string& player, Steps directions)
{
    for (const std::string_view direction : directions) {
        const std::string reply = run(game, player, "MOVE " + std::string(direction)).reply;
        require(reply.starts_with("OK room="), "walk step " + std::string(direction));
    }
}

void test_command_names_are_case_insensitive()
{
    // Arrange
    const std::string line = "chat room hello shared world";

    // Act
    const tap::Command command = tap::parse_command(line);

    // Assert
    require(command.name == "CHAT", "command name is upper-cased");
    require(command.rest(1) == "hello shared world", "free-form arguments are kept");
}

void test_reply_formatting()
{
    // Arrange
    const std::string quoted = "a\"b";

    // Act
    const std::string success = tap::ok("connected");
    const std::string failure = tap::error(301, "NO_EXIT");
    const std::string json = tap::json_string(quoted);

    // Assert
    require(success == "OK connected", "OK reply format");
    require(failure == "ERR 301 NO_EXIT", "ERR reply format");
    require(json == "\"a\\\"b\"", "JSON escaping");
}

void test_utf8_validation()
{
    // Arrange
    const std::string valid = "héros";
    const std::string overlong("\xc0\xaf", 2);

    // Act
    const bool valid_accepted = tap::is_safe_text(valid);
    const bool overlong_accepted = tap::is_safe_text(overlong);

    // Assert
    require(valid_accepted, "valid UTF-8 is accepted");
    require(!overlong_accepted, "overlong UTF-8 is rejected");
}

void test_framing_recovers_after_long_line()
{
    // Arrange
    int sockets[2]{};
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "socketpair creation");
    const std::string payload = std::string(1100, 'x') + "\nLOOK\n";
    require(::send(sockets[0], payload.data(), payload.size(), 0) ==
                static_cast<ssize_t>(payload.size()),
            "test payload send");
    tap::LineReader reader(sockets[1]);
    std::string line;

    // Act
    const tap::ReadStatus first = reader.read(line);
    const tap::ReadStatus second = reader.read(line);

    // Assert
    require(first == tap::ReadStatus::TooLong, "oversized line is rejected");
    require(second == tap::ReadStatus::Line && line == "LOOK", "next line is read");
    ::close(sockets[0]);
    ::close(sockets[1]);
}

void test_world_meets_minimums()
{
    // Arrange
    const std::string path = TAP_WORLD_PATH;

    // Act
    const tap::World world = tap::World::load(path);

    // Assert
    require(world.rooms.size() >= 8, "at least 8 rooms");
    require(world.items.size() >= 4, "at least 4 items");
    require(world.quests.size() >= 2, "at least 2 quests");
}

void test_move_through_exit()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    require(game.connect("alice", std::make_shared<FakeSink>()) == "OK connected", "connect");

    // Act
    const std::string reply = run(game, "alice", "MOVE north").reply;

    // Assert
    require(reply == "OK room=loc.bakery", "valid movement");
}

void test_move_without_exit()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    require(game.connect("alice", std::make_shared<FakeSink>()) == "OK connected", "connect");
    walk(game, "alice", {"north"});

    // Act
    const std::string reply = run(game, "alice", "MOVE north").reply;

    // Assert
    require(reply == "ERR 301 NO_EXIT", "blocked movement");
}

void test_take_multiword_name()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    require(game.connect("alice", std::make_shared<FakeSink>()) == "OK connected", "connect");
    walk(game, "alice", {"north"});

    // Act
    const std::string taken = run(game, "alice", "TAKE Loaf of Bread").reply;
    const std::string again = run(game, "alice", "TAKE Loaf of Bread").reply;
    const std::string inventory = run(game, "alice", "INVENTORY").reply;

    // Assert
    require(taken.starts_with("OK taken=item.bread."), "multi-word TAKE");
    require(again == "ERR 404 ITEM_NOT_FOUND", "taken item leaves the room");
    require(inventory.find("item.bread.") != std::string::npos, "item is in inventory");
}

void test_group_create_invite_join_chat()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    require(game.connect("alice", std::make_shared<FakeSink>()) == "OK connected", "alice");
    require(game.connect("bob", std::make_shared<FakeSink>()) == "OK connected", "bob");

    // Act
    const std::string created = run(game, "alice", "GROUP CREATE").reply;
    const std::string invited = run(game, "alice", "GROUP INVITE bob").reply;
    const std::string joined = run(game, "bob", "GROUP JOIN alice").reply;
    const std::string chat = run(game, "bob", "CHAT GROUP hello").reply;

    // Assert
    require(created == "OK group=group.1", "group creation");
    require(invited == "OK", "group invitation");
    require(joined == "OK group=group.1", "group join");
    require(chat == "OK", "group chat");
}

void test_defeat_quest_completes()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    require(game.connect("alice", std::make_shared<FakeSink>()) == "OK connected", "connect");
    walk(game, "alice", {"north", "east"});
    const std::string accepted = run(game, "alice", "QUEST Village Guard").reply;
    walk(game, "alice", {"east", "south", "south", "down"});
    run(game, "alice", "ATTACK Cave Goblin");
    run(game, "alice", "ATTACK Cave Goblin");

    // Act
    const std::string victory = run(game, "alice", "ATTACK Cave Goblin").reply;
    walk(game, "alice", {"up", "north", "north", "west"});
    const std::string completed = run(game, "alice", "QUEST guard").reply;

    // Assert
    require(accepted.find("\"status\":\"active\"") != std::string::npos, "quest accepted");
    require(victory.find("\"status\":\"victory\"") != std::string::npos, "enemy defeated");
    require(completed.find("\"status\":\"completed\"") != std::string::npos, "quest turned in");
}

void test_defeated_enemy_respawns()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    require(game.connect("alice", std::make_shared<FakeSink>()) == "OK connected", "alice");
    require(game.connect("bob", std::make_shared<FakeSink>()) == "OK connected", "bob");
    walk(game, "alice", {"east", "east", "south", "down"});
    walk(game, "bob", {"east", "east", "south", "down"});
    for (int hit = 0; hit < 3; ++hit)
        run(game, "alice", "ATTACK goblin");

    // Act
    const std::string reply = run(game, "bob", "ATTACK goblin").reply;

    // Assert
    require(reply.starts_with("OK "), "a new goblin is there to attack");
}

void test_fetch_quest_completes()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    require(game.connect("alice", std::make_shared<FakeSink>()) == "OK connected", "connect");
    const std::string accepted = run(game, "alice", "QUEST Village Merchant").reply;
    walk(game, "alice", {"east", "east", "south"});
    const std::string taken = run(game, "alice", "TAKE Healing Herbs").reply;
    walk(game, "alice", {"north", "west", "west"});

    // Act
    const std::string completed = run(game, "alice", "QUEST merchant").reply;
    const std::string inventory = run(game, "alice", "INVENTORY").reply;

    // Assert
    require(accepted.find("\"status\":\"active\"") != std::string::npos, "quest accepted");
    require(taken.starts_with("OK taken=item.herbs."), "objective item taken");
    require(completed.find("\"status\":\"completed\"") != std::string::npos, "quest turned in");
    require(inventory.find("item.coin.") != std::string::npos, "reward received");
}

void test_consumed_fetch_item_respawns()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    require(game.connect("alice", std::make_shared<FakeSink>()) == "OK connected", "alice");
    require(game.connect("bob", std::make_shared<FakeSink>()) == "OK connected", "bob");
    run(game, "alice", "QUEST merchant");
    walk(game, "alice", {"east", "east", "south"});
    run(game, "alice", "TAKE herbs");
    walk(game, "alice", {"north", "west", "west"});
    run(game, "alice", "QUEST merchant");
    walk(game, "bob", {"east", "east", "south"});

    // Act
    const std::string reply = run(game, "bob", "TAKE herbs").reply;

    // Assert
    require(reply.starts_with("OK taken=item.herbs."), "consumed herbs respawn");
}

void test_connect_reply_precedes_stats()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    auto alice = std::make_shared<FakeSink>();

    // Act
    const std::string reply = game.connect("alice", alice);

    // Assert
    require(reply == "OK connected", "connect succeeds");
    require(alice->messages == std::vector<std::string>{"OK connected", "EVT STATS players=1"},
            "newcomer gets its reply first, then the player count");
}

void test_connect_notifies_existing_players()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    auto alice = std::make_shared<FakeSink>();
    require(game.connect("alice", alice) == "OK connected", "alice");
    alice->messages.clear();

    // Act
    const std::string reply = game.connect("bob", std::make_shared<FakeSink>());

    // Assert
    require(reply == "OK connected", "bob connects");
    require(alice->messages ==
                std::vector<std::string>{"EVT ROOM PRESENCE ENTER bob", "EVT STATS players=2"},
            "alice sees bob arrive and the new count");
}

void test_connect_duplicate_name()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    auto first = std::make_shared<FakeSink>();
    auto second = std::make_shared<FakeSink>();
    require(game.connect("alice", first) == "OK connected", "first alice");
    first->messages.clear();

    // Act
    const std::string reply = game.connect("alice", second);

    // Assert
    require(reply == "ERR 201 NAME_IN_USE", "duplicate name is rejected");
    require(second->messages == std::vector<std::string>{"ERR 201 NAME_IN_USE"},
            "rejected client only gets the error");
    require(first->messages.empty(), "nobody is told about a rejected connection");
}

void test_connect_name_too_long()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    auto sink = std::make_shared<FakeSink>();

    // Act
    const std::string reply = game.connect(std::string(33, 'a'), sink);

    // Assert
    require(reply == "ERR 400 BAD_REQUEST", "33-byte name is rejected");
    require(sink->messages == std::vector<std::string>{"ERR 400 BAD_REQUEST"},
            "the error is delivered through the sink");
}

void test_quit_before_connect()
{
    // Arrange
    const tap::Command command = tap::parse_command("QUIT");

    // Act
    const tap::CommandResult result = tap::Game::handle_unauthenticated(command);

    // Assert
    require(result.reply == "OK bye", "QUIT is accepted before CONNECT");
    require(result.quit, "the connection is closed");
}

void test_quit_with_arguments_before_connect()
{
    // Arrange
    const tap::Command command = tap::parse_command("QUIT now");

    // Act
    const tap::CommandResult result = tap::Game::handle_unauthenticated(command);

    // Assert
    require(result.reply == "ERR 400 BAD_REQUEST", "QUIT takes no arguments");
    require(!result.quit, "the connection stays open");
}

void test_game_command_before_connect()
{
    // Arrange
    const tap::Command command = tap::parse_command("LOOK");

    // Act
    const tap::CommandResult result = tap::Game::handle_unauthenticated(command);

    // Assert
    require(result.reply == "ERR 202 NOT_CONNECTED", "known command needs CONNECT first");
    require(!result.quit, "the connection stays open");
}

void test_unknown_or_malformed_before_connect()
{
    // Arrange
    const tap::Command unknown = tap::parse_command("DANCE");
    const tap::Command two_names = tap::parse_command("CONNECT alice bob");

    // Act
    const tap::CommandResult unknown_result = tap::Game::handle_unauthenticated(unknown);
    const tap::CommandResult connect_result = tap::Game::handle_unauthenticated(two_names);

    // Assert
    require(unknown_result.reply == "ERR 400 BAD_REQUEST", "unknown command");
    require(connect_result.reply == "ERR 400 BAD_REQUEST", "CONNECT with two names");
}

void test_move_ends_combat()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    require(game.connect("alice", std::make_shared<FakeSink>()) == "OK connected", "connect");
    walk(game, "alice", {"east", "east", "south", "down"});
    require(run(game, "alice", "ATTACK goblin").reply.find("\"status\":\"combat\"") !=
                std::string::npos,
            "combat starts");

    // Act
    walk(game, "alice", {"up"});
    const std::string defend = run(game, "alice", "DEFEND").reply;

    // Assert
    require(defend == "ERR 407 NOT_IN_COMBAT", "leaving the room ends combat");
}

void test_death_respawns_and_ends_combat()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    require(game.connect("alice", std::make_shared<FakeSink>()) == "OK connected", "connect");
    walk(game, "alice", {"east", "east", "south", "down"});

    // Act
    bool defeated = false;
    for (int attempt = 0; attempt < 50 && !defeated; ++attempt)
        defeated = run(game, "alice", "ATTACK goblin").reply.find("\"status\":\"defeated\"") !=
                   std::string::npos;
    const std::string defend = run(game, "alice", "DEFEND").reply;
    const std::string status = run(game, "alice", "STATUS").reply;
    const std::string look = run(game, "alice", "LOOK").reply;

    // Assert
    require(defeated, "goblins eventually defeat the player");
    require(defend == "ERR 407 NOT_IN_COMBAT", "death ends combat");
    require(status.find("\"hp\":50") != std::string::npos, "respawn with reduced health");
    require(status.find("\"status\":\"healthy\"") != std::string::npos, "no longer in combat");
    require(look.find("\"id\":\"loc.square\"") != std::string::npos, "respawn at a safe room");
}

void test_combat_defend_and_flee()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    auto sink = std::make_shared<FakeSink>();
    require(game.connect("alice", sink) == "OK connected", "connect");
    walk(game, "alice", {"east", "east", "south", "down"});
    require(run(game, "alice", "ATTACK goblin").reply.find("\"status\":\"combat\"") !=
                std::string::npos,
            "enter combat");

    // Act
    const std::string defend_reply = run(game, "alice", "DEFEND").reply;
    const std::string flee_reply = run(game, "alice", "FLEE").reply;
    const std::string after_flee_defend = run(game, "alice", "DEFEND").reply;

    // Assert
    require(defend_reply.starts_with("OK "), "DEFEND succeeds in combat");
    require(flee_reply.starts_with("OK "), "FLEE succeeds in combat");
    require(after_flee_defend == "ERR 407 NOT_IN_COMBAT", "no longer in combat after FLEE");
}

void test_who_and_quests_format()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    require(game.connect("alice", std::make_shared<FakeSink>()) == "OK connected", "alice");
    require(game.connect("bob", std::make_shared<FakeSink>()) == "OK connected", "bob");

    // Act
    const std::string who_reply = run(game, "alice", "WHO").reply;
    const std::string quests_reply = run(game, "alice", "QUESTS").reply;

    // Assert
    require(who_reply.starts_with("OK "), "WHO returns OK");
    require(who_reply.find("alice") != std::string::npos, "WHO includes alice");
    require(who_reply.find("bob") != std::string::npos, "WHO includes bob");
    require(quests_reply.starts_with("OK "), "QUESTS returns OK");
}

void test_group_events_delivered()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    auto alice_sink = std::make_shared<FakeSink>();
    auto bob_sink = std::make_shared<FakeSink>();
    require(game.connect("alice", alice_sink) == "OK connected", "alice");
    require(game.connect("bob", bob_sink) == "OK connected", "bob");
    alice_sink->messages.clear();
    bob_sink->messages.clear();

    // Act
    run(game, "alice", "GROUP CREATE");
    run(game, "alice", "GROUP INVITE bob");
    run(game, "bob", "GROUP JOIN alice");
    run(game, "alice", "CHAT GROUP team ready");

    // Assert
    bool bob_got_group_msg = false;
    for (const auto& msg : bob_sink->messages) {
        if (msg.find("team ready") != std::string::npos) {
            bob_got_group_msg = true;
            break;
        }
    }
    require(bob_got_group_msg, "bob receives group chat event");
}

void test_talk_rotates_dialogue()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    require(game.connect("alice", std::make_shared<FakeSink>()) == "OK connected", "connect");
    walk(game, "alice", {"north"});

    // Act
    const std::string first = run(game, "alice", "TALK baker").reply;
    const std::string second = run(game, "alice", "TALK baker").reply;
    const std::string third = run(game, "alice", "TALK baker").reply;

    // Assert
    require(first == "OK Fresh bread, straight from the oven!", "first dialogue line");
    require(second == "OK The northern path reaches the old watchtower.", "second dialogue line");
    require(third == first, "dialogue wraps around after the last line");
}

void test_talk_progress_is_per_player()
{
    // Arrange
    tap::Logger logger;
    tap::Game game(tap::World::load(TAP_WORLD_PATH), logger);
    require(game.connect("alice", std::make_shared<FakeSink>()) == "OK connected", "alice");
    require(game.connect("bob", std::make_shared<FakeSink>()) == "OK connected", "bob");
    walk(game, "alice", {"north"});
    walk(game, "bob", {"north"});
    const std::string alice_first = run(game, "alice", "TALK baker").reply;

    // Act
    const std::string bob_first = run(game, "bob", "TALK baker").reply;

    // Assert
    require(bob_first == alice_first, "bob starts at the first line too");
}

} // namespace

int main(int argc, char** argv)
{
    const std::map<std::string_view, void (*)()> tests{
        {"command_names_are_case_insensitive", test_command_names_are_case_insensitive},
        {"reply_formatting", test_reply_formatting},
        {"utf8_validation", test_utf8_validation},
        {"framing_recovers_after_long_line", test_framing_recovers_after_long_line},
        {"world_meets_minimums", test_world_meets_minimums},
        {"move_through_exit", test_move_through_exit},
        {"move_without_exit", test_move_without_exit},
        {"take_multiword_name", test_take_multiword_name},
        {"group_create_invite_join_chat", test_group_create_invite_join_chat},
        {"defeat_quest_completes", test_defeat_quest_completes},
        {"defeated_enemy_respawns", test_defeated_enemy_respawns},
        {"fetch_quest_completes", test_fetch_quest_completes},
        {"consumed_fetch_item_respawns", test_consumed_fetch_item_respawns},
        {"connect_reply_precedes_stats", test_connect_reply_precedes_stats},
        {"connect_notifies_existing_players", test_connect_notifies_existing_players},
        {"connect_duplicate_name", test_connect_duplicate_name},
        {"connect_name_too_long", test_connect_name_too_long},
        {"quit_before_connect", test_quit_before_connect},
        {"quit_with_arguments_before_connect", test_quit_with_arguments_before_connect},
        {"game_command_before_connect", test_game_command_before_connect},
        {"unknown_or_malformed_before_connect", test_unknown_or_malformed_before_connect},
        {"move_ends_combat", test_move_ends_combat},
        {"death_respawns_and_ends_combat", test_death_respawns_and_ends_combat},
        {"combat_defend_and_flee", test_combat_defend_and_flee},
        {"who_and_quests_format", test_who_and_quests_format},
        {"group_events_delivered", test_group_events_delivered},
        {"talk_rotates_dialogue", test_talk_rotates_dialogue},
        {"talk_progress_is_per_player", test_talk_progress_is_per_player},
    };
    if (argc == 2 && std::string_view(argv[1]) == "--list") {
        for (const auto& [name, test] : tests)
            std::cout << name << '\n';
        return EXIT_SUCCESS;
    }
    if (argc != 2) {
        std::cerr << "usage: tap-tests <case> | --list\n";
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
