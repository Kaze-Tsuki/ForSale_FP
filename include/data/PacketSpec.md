# Packet Definition

## Type Map 

| CmdType   | Packet    | Sender |
|--------------- | --------------- | ------------- |
| *   | RawPacket   | Both |
| INFO   | InfoMsg   | Server |
| ERROR_MSG   | InfoMsg   | Server |
| CHAT | ChatMsg | Both |
| CREATE_ROOM | RoomMsg | Client |
| ENTER_ROOM | RoomMsg | Both |
| LOGIN | LoginMsg | Both |
| EXIT | RawPacket | Client |
| LEAVE_ROOM | RawPacket | Client |
| ROOM_READY | RawPacket | Client |
| LIST_ROOM | RawPacket | Both |
| BID_PRICE | BidMsg | Both |
| BID_PROPERTY | BidMsg | Both |
| GAME_STATE | GameStateMsg | Server |

## Detail

### RoomMsg

1. CmdType: CREATE_ROOM
  - room_id, password: empty
  - room_setting: fill

2. CmdType: ENTER_ROOM
  - room_setting: empty
  - room_id, password: fill
  - Only accepted while the room is waiting to start. Once the game
    has started, new players are rejected; a disconnected player
    returns with the rejoin flow below instead.

### ChatMsg

- Server
  - name: sender name 
  - content: fill
- Client
  - name: empty
  - content: fill

### LoginMsg

- Server
  - uuid: the player's user token (their `user_id` as a decimal
    string), distributed when they join a room. The client saves it
    for rejoining.
- Client
  - name: fill
  - uuid: in a room, the previously saved token (ignored by the
    server, which replies with the current token); in the lobby,
    presenting a token is a rejoin request. The lobby looks up the
    token's room and hands the connection to it as a rejoin event.
    Tokens are deregistered when the game ends, so a token from a
    finished game is rejected as invalid/expired.

### LIST_ROOM

- Request `payload[0..3]`: 1-based page number in network byte order
  (0 also means the first page). 42 rooms per page; a page past the
  end returns an empty list. No other page validation.
- Response `payload[0]`: number of room records on that page
- Remaining payload: packed `RoomInfoBrief` records, with `room_id` in network
  byte order. Each record contains `room_id`, `min_users`, `max_users`,
  `cur_users`, and `rounds`.

### LEAVE_ROOM

- Client sends an empty `RawPacket`.
- Server returns the connection to the lobby and sends a `NOTIFY` packet with
  `NoteType::TRANSFER_LOBBY`.

### BID_PRICE / BID_PROPERTY (`BidMsg`)

- `BID_PRICE` (Phase 1: buying properties):
  - Bid: `money` = bid amount (`> 0`), `bid_result = 0`.
  - Pass: `money = 0`, `bid_result = 1`.
- `BID_PROPERTY` (Phase 2: selling a property for a check):
  - Sell: `property` = owned property card ID, `bid_result = 0`.
  - Pass: `property = -1`, `bid_result = 1`. The player keeps every
    property for a later round and wins no check this round.

### GAME_STATE (`GameStateMsg`)

- Sent by the server (personalized per player for `your_index` and
  `your_properties`, with `players[i].money` in network byte order).
- Carries `stage`, `cur_round`, `total_rounds`, `cur_users`, `waiting_user`,
  `highest_bid`, `table_count`, `table_cards[16]`, `your_properties[32]`
  (256-bit mask), and `players[8]` (`name`, `money`, `current_bid`,
  `state_flags`).
