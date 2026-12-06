# For Sale (Network Programming Final Project)

A multiplayer TCP client/server implementation of the board game **For Sale** written in C++20.

---

## Prerequisites & Build

- **OS**: Linux (POSIX sockets & `poll`)
- **Compiler**: C++20 compatible compiler (`g++` / `clang++`)
- **Build System**: CMake `>= 3.16`
- **Dependencies**: `ncurses` (`Curses`)

Build all targets (`server_app`, `client_app`, `test_data`):

```bash
cmake -B build
cmake --build build
```

Run the packet-layout verification test (checks that all wire structs are 256 bytes):

```bash
./build/src/test/test_data
```

---

## Running the Game

### 1. Start the Server

The server listens on TCP port `8888`:

```bash
./build/src/server/server_app
```

### 2. Start Clients

Connect one client per player (pass a distinct `[config-file]` per local client so player settings and names are kept separate):

```bash
./build/src/client/client_app 127.0.0.1 8888 p1.conf
./build/src/client/client_app 127.0.0.1 8888 p2.conf
```

### 3. CLI Commands

- **Lobby (`lobby>`)**:
  - `list` — list visible rooms
  - `settings` — show saved room setting profiles
  - `config [number]` — edit player name and a saved room profile
  - `create [number]` — create a room using saved profile `number` (default `1`)
  - `join <id>` — join room `<id>`
  - `quit` — disconnect and exit
- **Room (`room>`)**:
  - `ready` — mark yourself ready (game starts once at least `min_users` have joined and all are ready)
  - `chat <message>` — send a chat message to the room
  - `leave` — return to the lobby
  - `help` / `quit`
- **Game (`game>`)**:
  - `bid <price>` — raise the bid during Phase 1 (`BID_PROPERTY`)
  - `pass` — pass during Phase 1 and take the lowest property card
  - `sell <property>` — play an owned property card during Phase 2 (`BID_CHECK`)
  - `chat <message>` — send room chat
  - `leave` — leave the room and return to the lobby
  - `help` / `quit`

---

## "For Sale" Game Rules

### Setup
- Each player starts with `money` cash (configured by the room setting, default `30`).
- **Property deck**: Default values `1..30` shuffled (or expanded up to `256` if required by custom room settings).
- **Check deck**: Default 30 cards consisting of two copies each of `0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15`, shuffled (or custom counts from `RoomSetting::check_deck`).

### Phase 1 — Buying Properties (`BID_PROPERTY`)
- In each of the configured `rounds`, `players + bid_target_amount_diff` property cards are revealed face-up.
- Starting from the round starter (random in Round 1, then the previous round's winner), players take turns (30-second timeout; timeout auto-passes):
  - **`bid <price>`**: Raise the bid above the current highest bid (must not exceed your remaining cash).
  - **`pass`**: Drop out of the current round, take the **lowest** remaining property card on the table, and pay **half** of your current bid rounded down (`floor(bid / 2)`).
- The last remaining active player wins the **highest** remaining property card on the table and pays their **full** bid.

### Phase 2 — Selling Properties for Checks (`BID_CHECK`)
- In each round, check cards equal to the number of players are revealed face-up.
- All players simultaneously submit one owned property card secretly via `sell <property>` (30-second timeout auto-plays the player's lowest owned property).
- Once all players have submitted, the played cards are revealed and discarded: the highest property wins the highest check, down to the lowest property winning the lowest check. Won check values are added to each player's money.

### Scoring & Game End (`END`)
- After all check rounds finish, each player's final score is their remaining Phase 1 cash plus the sum of checks won in Phase 2.
- The player with the highest total score wins (tie-breaker: most leftover cash after Phase 1).
- The room transitions to `GameStage::END` and announces the final rankings.
