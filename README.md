*This project has been created as part of the 42 curriculum by vvan-ach, sasanche, spujol-s.*

# The Answer Protocol (TAP)

![Language](https://img.shields.io/badge/Language-C%2B%2B20-blue)
![Networking](https://img.shields.io/badge/Networking-TCP%20%C2%B7%20RFC%2042TAP-orange)
![GUI](https://img.shields.io/badge/GUI-Dear%20ImGui%20%2B%20GLFW-purple)
![Tests](https://img.shields.io/badge/CTest-28%20passing-brightgreen)

![tap-gui connected to a live server: room view, global chat and the event log](assets/gui.png)

*`tap-gui` connected to a live server. Another player (`alice`, on the terminal client) writes in the global chat and walks in and out of the room; the room view and the event log update in real time.*

## Description

TAP is a small multiplayer text adventure game (MUD style) built in C++20. Multiple players can connect to the same TCP server to explore rooms, pick up and drop items, talk to NPCs, fight enemies, complete quests, and chat together in real time.

The project delivers three binaries and a YAML world file:
- `tap-server`: authoritative TCP server speaking RFC 42TAP.
- `tap-cli`: lightweight terminal client.
- `tap-gui`: graphical client built with GLFW and Dear ImGui.
- `world.yaml`: static world data (rooms, items, NPCs and quests).

## Instructions

You need CMake (3.20+), a C++20 compiler (`g++` or `clang++`), GNU Make, Git, and OpenGL + X11 development headers for the GUI. Third-party libraries (`yaml-cpp`, `glfw`, and `imgui`) are downloaded automatically by CMake during configure.

Quick start:

```sh
make install-deps
make build
make run-server
make run-client NAME=alice
make run-client-gui NAME=bob
```

Default address is `127.0.0.1:4242`. You can override `HOST`, `PORT`, `WORLD`, and `NAME` directly on the `make` command line.

## Architecture

We kept the server architecture simple and easy to reason about, using a central command dispatcher and a single mutex protecting the game state:

- **Networking (`common/Socket.*`, `server/server.cpp`)**: each client gets one blocking reader thread (`LineReader`) and one dedicated writer thread (`OutboundChannel`). `LineReader` buffers incoming TCP bytes until `\n`, which handles fragmented and coalesced packets properly.
- **Non-blocking broadcasts**: outgoing lines go into a bounded queue (256 messages max per client). If a client stops reading or falls too far behind, its queue closes without slowing down broadcasts to everyone else.
- **Authoritative game state (`server/Game.*`)**: `Game` owns all mutable rooms, players, groups, combat state, item instances, and quest progress. One mutex serializes commands so actions like taking a unique item or finishing a quest are always atomic.
- **Static world (`server/World.*`)**: loaded once from `world.yaml` at startup and fully validated before opening the listening socket.
- **Graceful shutdown**: `ActiveClients` tracks active client file descriptors in a `shared_ptr`. On `SIGINT` or `SIGTERM`, the server stops accepting new connections, shuts down active client sockets, waits for every client thread to clean up, and then exits cleanly.

Project layout:

```text
common/Protocol.*   command parsing, RFC reply/event formatting, UTF-8 checks
common/Socket.*     TCP line framing, outbound writer queue, TCP connect helper
common/Logger.*     asynchronous JSON logger
server/World.*      YAML world loader and validator
server/Game.*       game state and command dispatcher
server/server.cpp   TCP listener, connection lifecycle, rate monitoring
cli/cli.cpp         asynchronous raw-protocol CLI client
gui/gui.cpp         Dear ImGui / GLFW graphical client
tests/tests.cpp     unit and gameplay tests (CTest)
world.yaml          world definition
```

## Protocol Implementation

Everything on the wire follows RFC 42TAP: UTF-8 over TCP, one `\n`-terminated line per message. On connect, the server sends `OK hello proto=1` and waits for `CONNECT <username>`.

All mandatory commands are implemented:
`CONNECT`, `LOOK`, `MOVE`, `QUIT`, `CHAT`, `WHO`, `GROUP CREATE`, `GROUP INVITE`, `GROUP JOIN`, `GROUP LEAVE`, `TAKE`, `DROP`, `INVENTORY`, `TALK`, `ATTACK`, `STATUS`, `QUEST`, and `QUESTS`.

**CLI interface choice**: we chose the raw-protocol approach for `tap-cli`. Whatever the user types is sent directly to the server (with local checks for max length and control characters), while a background thread prints server replies and `EVT` lines in real time. This makes it very easy to test protocol compliance and to connect to other groups' servers.

**Extensions and deviations from RFC 42TAP**:
- Added `DEFEND` and `FLEE` for turn-based combat, as encouraged by the subject.
- Added explicit error codes for cases left unspecified in the RFC: `ERR 400 BAD_REQUEST` (malformed input or invalid UTF-8/control chars), `ERR 202 NOT_CONNECTED` (game command before `CONNECT`), `ERR 203 ALREADY_CONNECTED` (second `CONNECT`), `ERR 407 NOT_IN_COMBAT` (`DEFEND`/`FLEE` outside combat), and `ERR 408 TARGET_MISSING` (missing required argument).
- Group edge cases reuse `404` with `PLAYER_NOT_FOUND` / `GROUP_INVITE_NOT_FOUND`, and `401 NOT_GROUP_LEADER` when a non-leader tries to invite.
- `WHO` returns `OK players=<count>` and `TALK` returns `OK <dialogue>`, matching the RFC specification (rather than the JSON variants shown in the subject's example section).
- Extra informational events (`EVT ROOM ITEM ...`, `EVT ROOM COMBAT ...`, `EVT QUEST OBJECTIVE ...`, `EVT QUEST COMPLETE ...`) notify clients of world changes; clients that don't know them can safely ignore them.
- Item and NPC lookup is case-insensitive and matches by runtime instance ID, definition ID, short suffix (e.g. `herbs`), or full display name (e.g. `Healing Herbs`).
- When a player disconnects, any items in their inventory are dropped back in their last room so unique items are never lost.
- Input lines are capped at 1024 bytes and control characters are rejected.

## Graphical Client

`tap-gui` is a Dear ImGui / GLFW client that turns the line-based protocol into a live game view: room details with clickable exits and NPC actions, inventory, quests, HP and group in a status bar, global/room/group chat tabs, an event log, and a raw command box for anything the buttons don't cover.

- **Single thread, never blocks**: the socket is polled with a zero timeout once per frame, so the UI keeps rendering at the display rate while partial lines are buffered until `\n`.
- **Reply matching without IDs**: RFC 42TAP replies (`OK` / `ERR`) carry no request ID, so every sent command goes into a FIFO of pending commands and each reply is matched to the oldest one, the same order the server answers in.
- **Event-driven refresh**: server events mark what is stale (`EVT ROOM PRESENCE` → room, `EVT ROOM ITEM` → room and inventory, `EVT QUEST COMPLETE` → quests, inventory and room). Flags are flushed once per frame, so a burst of events costs one `LOOK`, not one per event, and automatic refreshes stay out of the log.
- **Same input rules as the server**: commands over 1024 bytes or with control characters are rejected locally before they reach the socket.


We implemented a simple turn-based combat system:

- Every player starts with 100 HP (`max_hp = 100`).
- **Initiative**: the player always strikes first when using `ATTACK <npc>`.
- **Damage formula**: base player damage is `12`, plus any `attack_bonus` from items currently held in inventory (for example, the Iron Sword adds `+5`).
- **Counter-attack**: if the enemy survives the hit, it immediately counter-attacks for its configured `attack` stat (`Forest Bandit`: 25 HP / 6 ATK, `Cave Goblin`: 30 HP / 8 ATK, `Crypt Skeleton`: 20 HP / 5 ATK).
- **DEFEND**: prepares a guard while in combat that halves the next counter-attack (minimum 1 damage).
- **FLEE**: exits combat immediately without dealing or taking damage. Moving to another room also ends combat.
- **Death and respawn**: reaching 0 HP respawns the player in `loc.square` (safe room) with 50 HP, clears combat state, and broadcasts presence leave/enter events.
- **Enemy respawn**: defeated enemies are removed from the room and a fresh instance spawns so other players can still fight and complete quests.

All combat hits, victories, and respawns are logged on the server and broadcast to players in the room.

## Quest System

Quests are started and turned in using `QUEST <npc>` at the quest giver:

- First call accepts the quest and returns its description, reward, and `active` status.
- Calling `QUEST <npc>` again checks completion:
  - **Fetch quests** count matching item instances in the player's inventory. When enough items are held, turning in consumes them and respawns replacements at their original room spawn so other players aren't locked out.
  - **Defeat quests** increment whenever the player kills the target enemy type and emit `EVT QUEST OBJECTIVE <quest-id> ready` once the count is reached.
- On completion, the server creates a new unique reward item instance in the player's inventory, marks the quest as `completed` (it cannot be accepted again), and emits `EVT QUEST COMPLETE <quest-id>`.
- `QUESTS` returns a JSON array of the player's active and completed quests with progress (`"0/1"`, `"1/1"`).

## World Design

`world.yaml` defines 10 interconnected rooms with two loops and four branches:

- **Main loop 1**: `Village Square` ↔ `Village Bakery` ↔ `North Gate` ↔ `Market Street` ↔ `Village Square`.
- **Main loop 2**: `North Gate` ↔ `Old Watchtower` ↔ `Forest Path` ↔ `Market Street` ↔ `North Gate`.
- **Optional branches**: `The Copper Mug` (west of Square), `Old Well` (south of Square), `Forest Clearing` (south of Forest Path) → `Forgotten Crypt` (down from Clearing).

**NPC roles (7 types)**:
- Dialogue NPCs: `Village Baker`, `Barkeep` (dialogue lines rotate per player).
- Quest givers: `Village Merchant` (`quest.herbs` — bring Healing Herbs for a Gold Coin), `Village Guard` (`quest.goblin` — defeat the Cave Goblin for an Iron Sword).
- Hostile enemies: `Forest Bandit`, `Cave Goblin`, `Crypt Skeleton`.

**Items (6 types)**:
- Obtainable in the world: `Loaf of Bread` (Bakery), `Old Torch` (Watchtower), `Healing Herbs` (Clearing), `Frothy Ale` (Tavern).
- Quest rewards: `Gold Coin`, `Iron Sword` (`+5` attack bonus).

At startup, `World::validate()` checks that all room exits, spawns, quest givers, targets, rewards, combat stats, and minimum world counts are valid.

## Server Logging

The server writes one JSON object per line to `stderr` using a dedicated background thread (`common/Logger.*`), so logging I/O never blocks the game mutex.

Each log entry includes a UTC millisecond timestamp (`ts`), a level (`INFO`, `WARN`, `ERROR`), an `event` name, and structured fields:
- Connections and disconnections with remote IP/port (`connection_open`, `connection_close`, `player_connected`, `player_disconnected`).
- Every command received and every server reply/error (`command`, `response`, `response_error`).
- World state changes (`move`, `item_take`, `item_drop`, `item_respawn`, `npc_talk`, `combat_attack`, `combat_counter`, `combat_victory`, `combat_defend`, `combat_flee`, `player_respawn`, `npc_respawn`, `chat`, `group_created`).
- Quest events (`quest_accepted`, `quest_progress`, `quest_completed`).
- Abuse detection:
  - `abuse_command_flood` (`WARN`): triggered when a connection sends more than 20 commands in 1 second.
  - `abuse_rapid_connections` (`WARN`): triggered when the same host opens more than 10 connections in 10 seconds (tracking map is bounded to prevent memory exhaustion).
- Queue overflow protection: the logger queue is capped at 4096 entries; if logs ever get dropped under extreme load, a `WARN` event `log_dropped` reports the exact count.

To save logs to a file:

```sh
make run-server 2> server.log
```

## Building and Running

The project uses CMake with a `Makefile` wrapper at the root.

Available `make` targets:

```sh
make install-deps                 # check tools and configure CMake (downloads yaml-cpp, glfw, imgui)
make build                        # compile server, CLI, GUI, and tests
make run-server                   # start server on HOST:PORT with WORLD
make run-client NAME=alice        # start CLI client (NAME is optional)
make run-client-gui NAME=bob      # start GUI client (NAME is optional)
make test                         # run the CTest suite
make lint                         # clean -Werror rebuild + clang-format check (.clang-format)
make clean                        # remove build/
make re                           # clean and rebuild
```

You can also run CMake and the binaries directly (for example to enable sanitizers or skip the GUI):

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DENABLE_SANITIZERS=ON -DTAP_BUILD_GUI=ON
cmake --build build --parallel
./build/bin/tap-server --host 127.0.0.1 --port 4242 --world world.yaml
./build/bin/tap-cli --host 127.0.0.1 --port 4242 --name alice
./build/bin/tap-gui --host 127.0.0.1 --port 4242 --name bob
```

## Testing

**Automated tests**: run `make test` to execute all 28 CTest cases in `tests/tests.cpp`. They cover command parsing, UTF-8 validation, oversized line recovery, world validation, movement, unique multi-word items, groups and group events, combat (`ATTACK`, `DEFEND`, `FLEE`, death/respawn), fetch & defeat quests, item/enemy respawns, and dialogue rotation.

**Manual multiplayer test**:
1. Start the server: `make run-server 2> server.log`.
2. Open a CLI client (`make run-client NAME=alice`) and a GUI client (`make run-client-gui NAME=bob`).
3. Verify `LOOK`, room/global/group chat, `WHO`, and presence events when moving between rooms.
4. Pick up an item (`TAKE Healing Herbs`) on one client and check that it disappears from the other client's room view, then `DROP` it so the other player can take it.
5. Accept `QUEST Village Guard` in `North Gate`, travel to `Forgotten Crypt`, fight the `Cave Goblin` (`ATTACK`, `DEFEND`, `FLEE`), defeat it, and turn in the quest to receive the `Iron Sword`.
6. Accept `QUEST Village Merchant` in `Village Square`, fetch `Healing Herbs` from `Forest Clearing`, and turn it in for a `Gold Coin`.
7. Close a client abruptly (Ctrl-C or close window) and check that `EVT ROOM PRESENCE LEAVE`, `EVT STATS`, and JSON logs are properly emitted.

## Group Contributions

- `vvan-ach`: TCP server networking, RFC 42TAP protocol parsing and framing, asynchronous JSON logging, and CLI client.
- `sasanche`: Game logic (`Game`), combat and quest systems, YAML world design and validation (`world.yaml`, `World`), and automated tests.
- `spujol-s`: Dear ImGui / GLFW graphical client (`tap-gui`), CMake/Makefile build system, documentation, and multiplayer integration testing.

## Resources

- RFC 42TAP protocol specification (attached with the subject)
- RFC 2119 (Requirement Levels), RFC 5234 (ABNF), RFC 793 (TCP), RFC 3629 (UTF-8)
- [CMake Documentation](https://cmake.org/documentation/)
- [yaml-cpp](https://github.com/jbeder/yaml-cpp)
- [GLFW](https://www.glfw.org/documentation.html) and [Dear ImGui](https://github.com/ocornut/imgui)

**AI Usage**: AI tools were used as a helper to review RFC 42TAP compliance against the subject, simplify the CMake/Makefile setup and GUI JSON parsing (switching to `yaml-cpp`), spot concurrency edge cases (such as server shutdown cleanup), and double-check our test coverage and documentation. All code was reviewed, tested, and understood by the team.
