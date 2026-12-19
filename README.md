# For Sale (Network Programming Final Project)

A multiplayer TCP client/server implementation of the board game **For Sale**,
written in C++20. One server hosts a lobby with many game rooms; players join
with either the CLI client or the ncurses TUI client.

---

## Environment & Build

### Prerequisites

- **OS**: Linux (POSIX sockets; the lobby uses `epoll`, game rooms use `poll`)
- **Compiler**: C++20 compiler (`g++` ≥ 11 or `clang++`)
- **Build system**: CMake ≥ 3.16 and `make` (or `ninja`)
- **Library**: ncurses development package (TUI client only)

On Debian/Ubuntu:

```bash
sudo apt update
sudo apt install -y build-essential cmake libncurses-dev
```

On Fedora/RHEL:

```bash
sudo dnf install -y gcc-c++ cmake ncurses-devel
```

On Arch Linux:

```bash
sudo pacman -S base-devel cmake ncurses
```

### Build

Release build (server logs only warnings/errors to the log file):

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

Debug build (server prints live logs to stdout/stderr):

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
```

The live-log behavior can also be forced either way with
`-DFORSALE_LIVE_LOG=ON` / `-DFORSALE_LIVE_LOG=OFF`.

Build targets:

| Target | Path | Description |
|---|---|---|
| `server_app` | `build/src/server/server_app` | Game server |
| `client_app` | `build/src/client/client_app` | CLI client |
| `client_tui` | `build/src/client/client_tui` | ncurses TUI client |
| `test_data` | `build/src/test/test_data` | Packet-layout test (all wire structs are 256 bytes) |
| `stress_test` | `build/src/test/stress_test` | Load generator (see `src/test/README-stress.md`) |

Run the packet-layout test:

```bash
./build/src/test/test_data
```

---

## Running

### 1. Start the server

```bash
./build/src/server/server_app 8888
```

The port is an optional argument (`./server_app [port]`, default `8888`).
At startup the server raises its `RLIMIT_NOFILE` soft limit to
`min(hard, 65536)` so a default `ulimit -n 1024` shell does not strangle
`accept()` at ~1000 clients; if the hard limit is also low, raise it via
systemd `LimitNOFILE=65536` or `/etc/security/limits.conf`.
Warning/error logs are written to `logs/YY-MM-DD-HH.log`.

### 2. Start clients

CLI client:

```bash
./build/src/client/client_app 127.0.0.1 8888
```

TUI client (button-mode lobby and game actions, Tab switches between
action buttons and the chat input):

```bash
./build/src/client/client_tui 127.0.0.1 8888
```

Usage: `<server-ip> <port> [config-file]`. The optional config file stores
the player name, saved room-setting profiles, and the rejoin token; it
defaults to a `.forsale` file next to the executable. Give each local
client its own config file so names/settings stay separate:

```bash
./build/src/client/client_tui 127.0.0.1 8888 p1.conf
./build/src/client/client_tui 127.0.0.1 8888 p2.conf
```

### 3. CLI commands

- **Lobby (`lobby>`)**:
  - `list [page]` — list visible rooms (42 per page; a page past the end
    returns an empty list)
  - `settings` — show saved room setting profiles
  - `config [number]` — edit player name and a saved room profile
  - `create [number]` — create a room using saved profile `number` (default `1`)
  - `join <id> [password]` — join room `<id>` (password for private rooms)
  - `rejoin [token]` — rejoin your game with the saved/user token
  - `quit` — disconnect and exit
- **Room (`room>`)**:
  - `ready` — mark yourself ready (the game starts once at least
    `min_users` have joined and everyone is ready)
  - `chat <message>` — send a chat message to the room
  - `leave` — return to the lobby
  - `help` / `quit`
- **Game (`game>`)**:
  - `bid <price>` — raise the bid during Phase 1 (`BID_PROPERTY`)
  - `pass` — Phase 1: drop out and take the lowest property card;
    Phase 2: sell nothing this round and win no check
  - `sell <property>` — play an owned property card during Phase 2 (`BID_CHECK`)
  - `chat <message>` — send room chat
  - `leave` — leave the room and return to the lobby
  - `help` / `quit`

Disconnecting mid-game is recoverable: joining a room gives you a user
token (saved in the config file), and `rejoin` in the lobby puts you back
into your seat with the current game state. Joining a room whose game has
already started is rejected; rejoin is the way back in.

---

## "For Sale" Game Rules

### Setup

- Each player starts with `money` cash (room setting, default `30`).
- **Property deck**: values `1..30` shuffled (expanded if custom room
  settings require more).
- **Check deck**: two copies each of
  `0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15`, shuffled
  (or custom counts from `RoomSetting::check_deck`).

### Phase 1 — Buying Properties (`BID_PROPERTY`)

- In each of the configured `rounds`,
  `players + bid_target_amount_diff` property cards are revealed face-up
  (`bid_target_amount_diff` may be negative; the count is clamped to
  `1..16`).
- Starting from the round starter (random in round 1, then the previous
  round's winner), players take turns (30-second timeout; timeout
  auto-passes):
  - **`bid <price>`**: raise the bid above the current highest bid
    (must not exceed your remaining cash).
  - **`pass`**: drop out of the round, take the **lowest** remaining
    property card, and pay **half** of your current bid rounded down
    (`floor(bid / 2)`). If fewer cards than players remain, passing
    empty-handed pays nothing.
- The last remaining active player wins the **highest** remaining
  property card and pays their **full** bid.

### Phase 2 — Selling Properties for Checks (`BID_CHECK`)

- In each round, check cards equal to the number of players who still
  hold property are revealed face-up.
- All property holders simultaneously submit one owned property card
  secretly via `sell <property>`, or `pass` to sell nothing and win no
  check (the lowest check then goes unclaimed). The CLI/TUI blocks a
  pass that would guarantee leftover property at game end.
  30-second timeout auto-plays the player's lowest owned property.
- Played cards are revealed and discarded: the highest property wins
  the highest check, down to the lowest property winning the lowest
  check. Won check values are added to each player's money.
- A round where nobody holds property ends the game early.

### Scoring & Game End (`END`)

- Final score = remaining Phase 1 cash + total checks won in Phase 2.
- The highest score wins; the room announces the final rankings and
  everyone returns to the lobby.

---

## Project Layout

- `include/data/` — wire protocol structs (`packet.hpp`), commands, room
  settings, and `PacketSpec.md`
- `src/server/` — server: `lobby/` (epoll lobby pool), `game/` (one
  thread per room), `context/` (sessions, room list cache),
  `srv_lib/` (room base, event queue, logging macros)
- `src/client/` — shared protocol/config layer, `cli/` and `tui/`
  (ncurses) front ends
- `src/logger/` — singleton file logger (5 levels, hourly rotation)
- `src/helper/` — packet byte-order conversion and room-rule checks
- `src/test/` — packet-layout test and the stress-test generator/report
