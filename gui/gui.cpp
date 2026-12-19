#include "common/Protocol.hpp"
#include "common/Socket.hpp"

#include <GLFW/glfw3.h>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <deque>
#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>
#include <iostream>
#include <optional>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>
#include <yaml-cpp/yaml.h>

namespace {

void report_glfw_error(int code, const char* description)
{
    std::cerr << "GLFW error " << code << ": " << description << '\n';
}

struct Options {
    std::string host = "127.0.0.1";
    std::string port = "4242";
    std::string name;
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
        else if (flag == "--name")
            options.name = argv[index + 1];
        else
            throw std::runtime_error("Unknown option: " + flag);
    }
    return options;
}

// yaml-cpp eats json just fine, no need for a custom parser
std::optional<YAML::Node> parse_json(std::string_view text)
{
    try {
        return YAML::Load(std::string(text));
    }
    catch (const YAML::Exception&) {
        return std::nullopt;
    }
}

std::string string_field(const YAML::Node& object, const char* key)
{
    const YAML::Node field = object[key];
    return field && field.IsScalar() ? field.as<std::string>() : std::string{};
}

int int_field(const YAML::Node& object, const char* key, int fallback)
{
    const YAML::Node field = object[key];
    if (!field || !field.IsScalar())
        return fallback;
    try {
        return field.as<int>();
    }
    catch (const YAML::Exception&) {
        return fallback;
    }
}

std::vector<std::string> string_array(const YAML::Node& node)
{
    std::vector<std::string> values;
    if (!node || !node.IsSequence())
        return values;
    for (const YAML::Node& entry : node) {
        if (entry.IsScalar())
            values.push_back(entry.as<std::string>());
    }
    return values;
}

bool parse_int(std::string_view text, int& value)
{
    const char* end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), end, value);
    return ec == std::errc{} && ptr == end;
}

std::string format_chat_event(std::string_view data)
{
    const std::size_t space = data.find(' ');
    if (space == std::string_view::npos)
        return std::string(data);
    return std::string(data.substr(0, space)) + ": " + std::string(data.substr(space + 1));
}

struct ExitInfo {
    std::string direction;
    std::string destination;
};

struct PendingCommand {
    std::string name;
    std::string arguments;
    bool automatic = false;
};

struct ClientSession {
    static constexpr std::size_t max_log_lines = 500;
    static constexpr std::size_t max_chat_lines = 200;

    ClientSession(int descriptor, std::string name)
        : descriptor_(descriptor), desired_name_(std::move(name))
    {
    }

    void poll();
    bool send_command(std::string line, bool automatic = false);

    bool connected = true;
    bool authenticated = false;
    bool greeted = false;
    bool quit_requested = false;

    std::deque<std::string> log_lines;
    std::array<std::deque<std::string>, 3> chat_lines;

    bool has_room = false;
    std::string room_id;
    std::string room_name;
    std::string room_description;
    std::vector<ExitInfo> exits;
    std::vector<std::string> room_players;
    std::vector<std::string> room_items;
    std::vector<std::string> room_npcs;
    std::vector<std::string> inventory;

    bool has_status = false;
    int hp = 0;
    int max_hp = 0;
    std::string status_text = "healthy";

    bool has_server_players = false;
    int server_players = 0;

    std::string dialogue_npc;
    std::string dialogue_text;
    std::vector<std::string> quests;
    std::string quest_message;
    std::string group_id;

private:
    void disconnect();
    void process_lines();
    void handle_line(const std::string& line);
    void handle_reply(const std::string& line);
    void handle_event(const std::string& line);
    void apply_ok(const PendingCommand& command, const std::string& payload);
    void update_player_count(std::string_view text);
    void parse_look(const std::string& payload);
    void parse_inventory(const std::string& payload);
    void parse_status(const std::string& payload);
    void parse_quests(const std::string& payload);
    void parse_quest(const std::string& payload);
    void flush_refreshes();
    void add_log(std::string line);
    void add_chat(int scope, std::string line);

    int descriptor_ = -1;
    std::string desired_name_;
    std::string read_buffer_;
    std::deque<PendingCommand> pending_;
    bool connect_pending_ = false;
    bool connect_attempted_ = false;
    bool need_look_ = false;
    bool need_inventory_ = false;
    bool need_status_ = false;
    bool need_quests_ = false;
    bool need_who_ = false;
};

void ClientSession::add_log(std::string line)
{
    log_lines.push_back(std::move(line));
    while (log_lines.size() > max_log_lines)
        log_lines.pop_front();
}

void ClientSession::add_chat(int scope, std::string line)
{
    auto& lines = chat_lines[static_cast<std::size_t>(scope)];
    lines.push_back(std::move(line));
    while (lines.size() > max_chat_lines)
        lines.pop_front();
}

void ClientSession::disconnect()
{
    if (!connected)
        return;
    connected = false;
    authenticated = false;
    connect_pending_ = false;
    pending_.clear();
    add_log("Connection closed.");
}

void ClientSession::poll()
{
    if (connected) {
        char chunk[4096];
        while (true) {
            pollfd input{descriptor_, POLLIN, 0};
            const int ready = ::poll(&input, 1, 0);
            if (ready < 0) {
                if (errno == EINTR)
                    continue;
                disconnect();
                break;
            }
            if (ready == 0)
                break;
            if ((input.revents & (POLLERR | POLLNVAL)) != 0) {
                disconnect();
                break;
            }
            if ((input.revents & (POLLIN | POLLHUP)) == 0)
                break;
            const ssize_t count = ::recv(descriptor_, chunk, sizeof(chunk), 0);
            if (count == 0) {
                disconnect();
                break;
            }
            if (count < 0) {
                if (errno == EINTR)
                    continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    break;
                disconnect();
                break;
            }
            read_buffer_.append(chunk, static_cast<std::size_t>(count));
            process_lines();
            if (!connected)
                break;
        }
    }

    if (connected && greeted && !authenticated && !connect_attempted_ && !desired_name_.empty()) {
        connect_attempted_ = true;
        send_command("CONNECT " + desired_name_);
    }
    flush_refreshes();
}

bool ClientSession::send_command(std::string line, bool automatic)
{
    if (!connected || quit_requested)
        return false;
    if (line.empty() || line.size() > 1024 || !tap::is_safe_text(line)) {
        if (!automatic)
            add_log("Command rejected locally.");
        return false;
    }
    const tap::Command command = tap::parse_command(line);
    if (!authenticated && command.name != "CONNECT") {
        if (!automatic)
            add_log("Not connected yet.");
        return false;
    }
    if (command.name == "CONNECT" && connect_pending_)
        return false;
    if (!tap::send_line(descriptor_, line)) {
        disconnect();
        return false;
    }
    pending_.push_back({command.name, command.rest(0), automatic});
    if (!automatic && command.name != "CHAT")
        add_log("> " + line);
    if (command.name == "CONNECT") {
        connect_pending_ = true;
        connect_attempted_ = true;
    }
    if (command.name == "QUIT" && command.arguments.empty())
        quit_requested = true;
    return true;
}

void ClientSession::process_lines()
{
    std::size_t newline = 0;
    while ((newline = read_buffer_.find('\n')) != std::string::npos) {
        std::string line = read_buffer_.substr(0, newline);
        read_buffer_.erase(0, newline + 1);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        handle_line(line);
        if (!connected)
            break;
    }
}

void ClientSession::handle_line(const std::string& line)
{
    if (line.starts_with("EVT ")) {
        handle_event(line);
        return;
    }
    if (!greeted) {
        greeted = true;
        add_log(line);
        return;
    }
    if (line == "OK" || line.starts_with("OK ") || line.starts_with("ERR ")) {
        handle_reply(line);
        return;
    }
    add_log(line);
}

void ClientSession::handle_reply(const std::string& line)
{
    if (pending_.empty()) {
        add_log(line);
        return;
    }
    const PendingCommand command = std::move(pending_.front());
    pending_.pop_front();
    const bool ok = (line == "OK" || line.starts_with("OK "));
    const std::string payload = (ok && line.size() > 3) ? line.substr(3) : std::string{};

    const bool suppress_ok = command.automatic || command.name == "CHAT";
    if (!ok || !suppress_ok)
        add_log(line);

    if (command.name == "CONNECT") {
        connect_pending_ = false;
        if (ok) {
            authenticated = true;
            group_id.clear();
            need_look_ = true;
            need_inventory_ = true;
            need_status_ = true;
            need_quests_ = true;
            need_who_ = true;
        }
        return;
    }
    if (!ok)
        return;
    apply_ok(command, payload);
}

void ClientSession::update_player_count(std::string_view text)
{
    if (!text.starts_with("players="))
        return;
    int value = 0;
    if (parse_int(text.substr(8), value)) {
        server_players = value;
        has_server_players = true;
    }
}

void ClientSession::apply_ok(const PendingCommand& command, const std::string& payload)
{
    if (command.name == "LOOK") {
        parse_look(payload);
    }
    else if (command.name == "INVENTORY") {
        parse_inventory(payload);
    }
    else if (command.name == "STATUS") {
        parse_status(payload);
    }
    else if (command.name == "TALK") {
        dialogue_npc = command.arguments;
        dialogue_text = payload;
    }
    else if (command.name == "MOVE") {
        need_look_ = true;
        need_status_ = true;
    }
    else if (command.name == "TAKE" || command.name == "DROP") {
        need_look_ = true;
        need_inventory_ = true;
    }
    else if (command.name == "ATTACK") {
        need_look_ = true;
        need_status_ = true;
    }
    else if (command.name == "DEFEND" || command.name == "FLEE") {
        need_status_ = true;
    }
    else if (command.name == "WHO") {
        update_player_count(payload);
    }
    else if (command.name == "QUESTS") {
        parse_quests(payload);
    }
    else if (command.name == "QUEST") {
        parse_quest(payload);
        need_inventory_ = true;
        need_quests_ = true;
        need_look_ = true;
    }
    else if (command.name == "GROUP") {
        if (payload.starts_with("group="))
            group_id = payload.substr(6);
        else if (tap::lower_copy(command.arguments) == "leave")
            group_id.clear();
    }
}

void ClientSession::handle_event(const std::string& line)
{
    if (line.starts_with("EVT GLOBAL CHAT ")) {
        add_chat(0, format_chat_event(std::string_view(line).substr(16)));
        return;
    }
    if (line.starts_with("EVT ROOM CHAT ")) {
        add_chat(1, format_chat_event(std::string_view(line).substr(14)));
        return;
    }
    if (line.starts_with("EVT GROUP CHAT ")) {
        add_chat(2, format_chat_event(std::string_view(line).substr(15)));
        return;
    }

    add_log(line);
    if (line.starts_with("EVT ROOM PRESENCE ")) {
        need_look_ = true;
    }
    else if (line.starts_with("EVT ROOM ITEM ")) {
        need_look_ = true;
        need_inventory_ = true;
    }
    else if (line.starts_with("EVT ROOM COMBAT ")) {
        need_look_ = true;
        need_status_ = true;
    }
    else if (line.starts_with("EVT QUEST COMPLETE ")) {
        need_inventory_ = true;
        need_quests_ = true;
        need_look_ = true;
    }
    else if (line.starts_with("EVT QUEST OBJECTIVE ")) {
        need_quests_ = true;
    }
    else if (line.starts_with("EVT STATS ")) {
        update_player_count(std::string_view(line).substr(10));
    }
}

void ClientSession::parse_look(const std::string& payload)
{
    const auto root = parse_json(payload);
    if (!root || !root->IsMap() || !(*root)["room"].IsMap()) {
        add_log("Malformed LOOK reply.");
        return;
    }
    const YAML::Node room = (*root)["room"];
    room_id = string_field(room, "id");
    room_name = string_field(room, "name");
    room_description = string_field(room, "description");
    exits.clear();
    if (const YAML::Node exit_map = room["exits"]; exit_map && exit_map.IsMap()) {
        for (const auto& entry : exit_map) {
            if (entry.first.IsScalar() && entry.second.IsScalar())
                exits.push_back({entry.first.as<std::string>(), entry.second.as<std::string>()});
        }
    }
    room_players = string_array((*root)["players"]);
    room_items = string_array((*root)["items"]);
    room_npcs = string_array((*root)["npcs"]);
    has_room = true;
}

void ClientSession::parse_inventory(const std::string& payload)
{
    const auto root = parse_json(payload);
    if (!root || !root->IsSequence()) {
        add_log("Malformed INVENTORY reply.");
        return;
    }
    inventory = string_array(*root);
}

void ClientSession::parse_status(const std::string& payload)
{
    const auto root = parse_json(payload);
    if (!root || !root->IsMap()) {
        add_log("Malformed STATUS reply.");
        return;
    }
    hp = int_field(*root, "hp", hp);
    max_hp = int_field(*root, "max_hp", max_hp);
    status_text = string_field(*root, "status");
    if (status_text.empty())
        status_text = "unknown";
    has_status = true;
}

void ClientSession::parse_quests(const std::string& payload)
{
    const auto root = parse_json(payload);
    if (!root || !root->IsSequence()) {
        add_log("Malformed QUESTS reply.");
        return;
    }
    quests.clear();
    for (const YAML::Node& entry : *root) {
        if (!entry.IsMap())
            continue;
        std::string line = string_field(entry, "quest_id");
        if (const std::string state = string_field(entry, "status"); !state.empty())
            line += " - " + state;
        if (const std::string progress = string_field(entry, "progress"); !progress.empty())
            line += " (" + progress + ")";
        if (!line.empty())
            quests.push_back(std::move(line));
    }
}

void ClientSession::parse_quest(const std::string& payload)
{
    const auto root = parse_json(payload);
    if (!root || !root->IsMap()) {
        add_log("Malformed QUEST reply.");
        return;
    }
    std::string message = "Quest";
    if (const std::string id = string_field(*root, "quest_id"); !id.empty())
        message += " " + id;
    if (const std::string state = string_field(*root, "status"); !state.empty())
        message += " [" + state + "]";
    if (const std::string description = string_field(*root, "description"); !description.empty())
        message += ": " + description;
    if (const std::string reward = string_field(*root, "reward"); !reward.empty())
        message += " (reward: " + reward + ")";
    if (const std::string progress = string_field(*root, "progress"); !progress.empty())
        message += " progress " + progress;
    quest_message = std::move(message);
}

void ClientSession::flush_refreshes()
{
    if (!connected || !authenticated || quit_requested) {
        need_look_ = false;
        need_inventory_ = false;
        need_status_ = false;
        need_quests_ = false;
        need_who_ = false;
        return;
    }
    if (need_look_) {
        need_look_ = false;
        send_command("LOOK", true);
    }
    if (need_inventory_) {
        need_inventory_ = false;
        send_command("INVENTORY", true);
    }
    if (need_status_) {
        need_status_ = false;
        send_command("STATUS", true);
    }
    if (need_quests_) {
        need_quests_ = false;
        send_command("QUESTS", true);
    }
    if (need_who_) {
        need_who_ = false;
        send_command("WHO", true);
    }
}

struct UiState {
    std::array<char, 33> name{};
    std::array<char, 65> direction{};
    std::array<char, 129> item{};
    std::array<char, 129> npc{};
    std::array<char, 129> group{};
    std::array<char, 512> chat{};
    std::array<char, 512> raw_command{};
};

void render_lines(const std::deque<std::string>& lines)
{
    const bool at_bottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f;
    for (const std::string& line : lines)
        ImGui::TextWrapped("%s", line.c_str());
    if (at_bottom)
        ImGui::SetScrollHereY(1.0f);
}

void draw_login(ClientSession& session, UiState& ui)
{
    ImGui::SeparatorText("Login");
    if (!session.connected) {
        ImGui::TextUnformatted("Disconnected from server.");
    }
    else {
        ImGui::TextUnformatted("Enter a username to connect.");
        ImGui::SetNextItemWidth(240.0f);
        const bool submitted =
            ImGui::InputTextWithHint("##username", "Username", ui.name.data(), ui.name.size(),
                                     ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        const bool clicked = ImGui::Button("Connect");
        if ((submitted || clicked) && ui.name[0] != '\0')
            session.send_command(std::string("CONNECT ") + ui.name.data());
    }
    ImGui::SeparatorText("Log");
    ImGui::BeginChild("login_log", ImVec2(0, 0), ImGuiChildFlags_Borders);
    render_lines(session.log_lines);
    ImGui::EndChild();
}

void draw_status_bar(const ClientSession& session)
{
    if (session.has_room)
        ImGui::Text("Players here: %zu", session.room_players.size());
    else
        ImGui::TextUnformatted("Players here: ?");
    ImGui::SameLine();
    if (session.has_server_players)
        ImGui::Text("| Server players: %d", session.server_players);
    else
        ImGui::TextUnformatted("| Server players: ?");
    ImGui::SameLine();
    if (session.has_status)
        ImGui::Text("| HP: %d/%d (%s)", session.hp, session.max_hp, session.status_text.c_str());
    else
        ImGui::TextUnformatted("| HP: ?");
    ImGui::SameLine();
    if (session.group_id.empty())
        ImGui::TextUnformatted("| Group: -");
    else
        ImGui::Text("| Group: %s", session.group_id.c_str());
}

void draw_room_details(ClientSession& session)
{
    ImGui::SeparatorText("Room");
    if (!session.has_room) {
        ImGui::TextDisabled("Loading room...");
    }
    else {
        ImGui::TextUnformatted(session.room_name.c_str());
        ImGui::TextDisabled("%s", session.room_id.c_str());
        ImGui::TextWrapped("%s", session.room_description.c_str());

        ImGui::SeparatorText("Exits");
        if (session.exits.empty())
            ImGui::TextDisabled("No exits.");
        for (std::size_t i = 0; i < session.exits.size(); ++i) {
            const ExitInfo& exit = session.exits[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::Text("%s -> %s", exit.direction.c_str(), exit.destination.c_str());
            ImGui::SameLine();
            if (ImGui::Button("MOVE"))
                session.send_command("MOVE " + exit.direction);
            ImGui::PopID();
        }

        ImGui::SeparatorText("Players here");
        if (session.room_players.empty())
            ImGui::TextDisabled("No players listed.");
        for (const std::string& player : session.room_players)
            ImGui::BulletText("%s", player.c_str());

        ImGui::SeparatorText("Items here");
        if (session.room_items.empty())
            ImGui::TextDisabled("No items on the ground.");
        for (std::size_t i = 0; i < session.room_items.size(); ++i) {
            const std::string& item = session.room_items[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::TextUnformatted(item.c_str());
            ImGui::SameLine();
            if (ImGui::Button("TAKE"))
                session.send_command("TAKE " + item);
            ImGui::PopID();
        }

        ImGui::SeparatorText("NPCs here");
        if (session.room_npcs.empty())
            ImGui::TextDisabled("No NPCs here.");
        for (std::size_t i = 0; i < session.room_npcs.size(); ++i) {
            const std::string& npc = session.room_npcs[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::TextUnformatted(npc.c_str());
            ImGui::SameLine();
            if (ImGui::Button("TALK"))
                session.send_command("TALK " + npc);
            ImGui::SameLine();
            if (ImGui::Button("ATTACK"))
                session.send_command("ATTACK " + npc);
            ImGui::SameLine();
            if (ImGui::Button("QUEST"))
                session.send_command("QUEST " + npc);
            ImGui::PopID();
        }
    }

    ImGui::SeparatorText("Dialogue");
    if (session.dialogue_text.empty()) {
        ImGui::TextDisabled("Talk to an NPC to hear a response.");
    }
    else {
        if (!session.dialogue_npc.empty())
            ImGui::TextDisabled("%s", session.dialogue_npc.c_str());
        ImGui::TextWrapped("%s", session.dialogue_text.c_str());
    }
}

void draw_inventory_actions(ClientSession& session, UiState& ui)
{
    ImGui::SeparatorText("Inventory");
    if (session.inventory.empty())
        ImGui::TextDisabled("You are carrying nothing.");
    for (std::size_t i = 0; i < session.inventory.size(); ++i) {
        const std::string& item = session.inventory[i];
        ImGui::PushID(static_cast<int>(i));
        ImGui::TextUnformatted(item.c_str());
        ImGui::SameLine();
        if (ImGui::Button("DROP"))
            session.send_command("DROP " + item);
        ImGui::PopID();
    }

    ImGui::SeparatorText("Quests");
    if (!session.quest_message.empty())
        ImGui::TextWrapped("%s", session.quest_message.c_str());
    if (session.quests.empty())
        ImGui::TextDisabled("No quests.");
    for (const std::string& quest : session.quests)
        ImGui::BulletText("%s", quest.c_str());

    ImGui::SeparatorText("Actions");
    if (ImGui::Button("LOOK"))
        session.send_command("LOOK");
    ImGui::SameLine();
    if (ImGui::Button("STATUS"))
        session.send_command("STATUS");
    ImGui::SameLine();
    if (ImGui::Button("WHO"))
        session.send_command("WHO");
    ImGui::SameLine();
    if (ImGui::Button("QUESTS"))
        session.send_command("QUESTS");
    ImGui::SameLine();
    if (ImGui::Button("QUIT"))
        session.send_command("QUIT");
    ImGui::SameLine();
    if (ImGui::Button("DEFEND"))
        session.send_command("DEFEND");
    ImGui::SameLine();
    if (ImGui::Button("FLEE"))
        session.send_command("FLEE");

    ImGui::SetNextItemWidth(140.0f);
    ImGui::InputTextWithHint("##move", "Direction", ui.direction.data(), ui.direction.size());
    ImGui::SameLine();
    if (ImGui::Button("MOVE") && ui.direction[0] != '\0')
        session.send_command(std::string("MOVE ") + ui.direction.data());

    ImGui::SetNextItemWidth(260.0f);
    ImGui::InputTextWithHint("##item_target", "Item ID or display name", ui.item.data(),
                             ui.item.size());
    ImGui::SameLine();
    if (ImGui::Button("TAKE") && ui.item[0] != '\0')
        session.send_command(std::string("TAKE ") + ui.item.data());
    ImGui::SameLine();
    if (ImGui::Button("DROP") && ui.item[0] != '\0')
        session.send_command(std::string("DROP ") + ui.item.data());

    ImGui::SetNextItemWidth(260.0f);
    ImGui::InputTextWithHint("##npc_target", "NPC ID or display name", ui.npc.data(),
                             ui.npc.size());
    ImGui::SameLine();
    if (ImGui::Button("TALK") && ui.npc[0] != '\0')
        session.send_command(std::string("TALK ") + ui.npc.data());
    ImGui::SameLine();
    if (ImGui::Button("ATTACK") && ui.npc[0] != '\0')
        session.send_command(std::string("ATTACK ") + ui.npc.data());
    ImGui::SameLine();
    if (ImGui::Button("QUEST") && ui.npc[0] != '\0')
        session.send_command(std::string("QUEST ") + ui.npc.data());

    ImGui::SetNextItemWidth(200.0f);
    ImGui::InputTextWithHint("##group_target", "Player name (invite/join)", ui.group.data(),
                             ui.group.size());
    if (ImGui::Button("GROUP CREATE"))
        session.send_command("GROUP CREATE");
    ImGui::SameLine();
    if (ImGui::Button("GROUP INVITE") && ui.group[0] != '\0')
        session.send_command(std::string("GROUP INVITE ") + ui.group.data());
    ImGui::SameLine();
    if (ImGui::Button("GROUP JOIN") && ui.group[0] != '\0')
        session.send_command(std::string("GROUP JOIN ") + ui.group.data());
    ImGui::SameLine();
    if (ImGui::Button("GROUP LEAVE"))
        session.send_command("GROUP LEAVE");
}

void draw_chat_tab(ClientSession& session, UiState& ui, const char* title, int scope_index,
                   const char* scope_name)
{
    if (!ImGui::BeginTabItem(title))
        return;
    const float input_height = ImGui::GetFrameHeightWithSpacing();
    const std::string child_id = std::string("chat_") + scope_name;
    ImGui::BeginChild(child_id.c_str(), ImVec2(0, -input_height), ImGuiChildFlags_None);
    render_lines(session.chat_lines[static_cast<std::size_t>(scope_index)]);
    ImGui::EndChild();
    ImGui::PushID(scope_name);
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 70.0f);
    const bool submitted =
        ImGui::InputTextWithHint("##message", "Message", ui.chat.data(), ui.chat.size(),
                                 ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    const bool clicked = ImGui::Button("Send");
    if ((submitted || clicked) && ui.chat[0] != '\0') {
        session.send_command(std::string("CHAT ") + scope_name + " " + ui.chat.data());
        ui.chat[0] = '\0';
    }
    ImGui::PopID();
    ImGui::EndTabItem();
}

void draw_right_column(ClientSession& session, UiState& ui)
{
    const float total_height = ImGui::GetContentRegionAvail().y;
    const float chat_height = total_height * 0.45f;
    ImGui::BeginChild("chat_panel", ImVec2(0, chat_height), ImGuiChildFlags_Borders);
    ImGui::SeparatorText("Chat");
    if (ImGui::BeginTabBar("chat_tabs")) {
        draw_chat_tab(session, ui, "Global", 0, "GLOBAL");
        draw_chat_tab(session, ui, "Room", 1, "ROOM");
        draw_chat_tab(session, ui, "Group", 2, "GROUP");
        ImGui::EndTabBar();
    }
    ImGui::EndChild();

    ImGui::SeparatorText("Log");
    const float input_height = ImGui::GetFrameHeightWithSpacing();
    ImGui::BeginChild("log_panel", ImVec2(0, -input_height), ImGuiChildFlags_Borders);
    render_lines(session.log_lines);
    ImGui::EndChild();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 70.0f);
    const bool submitted =
        ImGui::InputTextWithHint("##raw_command", "Raw command", ui.raw_command.data(),
                                 ui.raw_command.size(), ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    const bool clicked = ImGui::Button("Run");
    if ((submitted || clicked) && ui.raw_command[0] != '\0') {
        session.send_command(ui.raw_command.data());
        ui.raw_command[0] = '\0';
    }
}

void draw_ui(ClientSession& session, UiState& ui)
{
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImGui::GetMainViewport()->Size, ImGuiCond_Always);
    ImGui::Begin("TAP", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoBringToFrontOnFocus);
    if (!session.authenticated) {
        draw_login(session, ui);
        ImGui::End();
        return;
    }

    draw_status_bar(session);
    ImGui::Separator();
    ImGui::BeginDisabled(session.quit_requested);

    const ImVec2 available = ImGui::GetContentRegionAvail();
    const float left_width = available.x * 0.48f;
    ImGui::BeginChild("left_column", ImVec2(left_width, 0), ImGuiChildFlags_None);
    const float room_height = ImGui::GetContentRegionAvail().y * 0.48f;
    ImGui::BeginChild("room_details", ImVec2(0, room_height), ImGuiChildFlags_Borders);
    draw_room_details(session);
    ImGui::EndChild();
    ImGui::BeginChild("inventory_actions", ImVec2(0, 0), ImGuiChildFlags_Borders);
    draw_inventory_actions(session, ui);
    ImGui::EndChild();
    ImGui::EndChild();

    ImGui::SameLine();
    ImGui::BeginChild("right_column", ImVec2(0, 0), ImGuiChildFlags_None);
    draw_right_column(session, ui);
    ImGui::EndChild();

    ImGui::EndDisabled();
    ImGui::End();
}

} // namespace

int main(int argc, char** argv)
{
    Options options;
    try {
        options = parse_options(argc, argv);
    }
    catch (const std::exception& exception) {
        std::cerr << "tap-gui: " << exception.what() << '\n';
        return EXIT_FAILURE;
    }

    const int descriptor = tap::connect_tcp(options.host, options.port);
    if (descriptor < 0) {
        std::cerr << "tap-gui: could not connect to " << options.host << ':' << options.port
                  << '\n';
        return EXIT_FAILURE;
    }

    ClientSession session(descriptor, options.name);
    UiState ui;
    options.name.copy(ui.name.data(), ui.name.size() - 1);

    glfwSetErrorCallback(report_glfw_error);
    if (!glfwInit()) {
        ::close(descriptor);
        return EXIT_FAILURE;
    }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
    GLFWwindow* window = glfwCreateWindow(1280, 720, "TAP client", nullptr, nullptr);
    if (window == nullptr) {
        glfwTerminate();
        ::close(descriptor);
        return EXIT_FAILURE;
    }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 130");

    while (!glfwWindowShouldClose(window)) {
        glfwPollEvents();
        session.poll();
        if (session.quit_requested && !session.connected)
            glfwSetWindowShouldClose(window, GLFW_TRUE);

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        draw_ui(session, ui);

        ImGui::Render();
        int width = 0;
        int height = 0;
        glfwGetFramebufferSize(window, &width, &height);
        glViewport(0, 0, width, height);
        glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(window);
    }

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    ::close(descriptor);
    return EXIT_SUCCESS;
}
