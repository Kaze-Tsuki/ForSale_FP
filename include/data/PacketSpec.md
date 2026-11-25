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

## Detail

### RoomMsg

1. CmdType: CREATE_ROOM
  - room_id, password: empty
  - room_setting: fill

2. CmdType: ENTER_ROOM
  - room_setting: empty
  - room_id, password: fill

### ChatMsg

- Server
  - name: sender name 
  - content: fill
- Client
  - name: empty
  - content: fill

### LoginMsg

- Server
  - uid: fill
- Client
  - name: fill

### LIST_ROOM response

- `payload[0]`: number of room records
- Remaining payload: packed `RoomInfoBrief` records, with `room_id` in network
  byte order. Each record contains `room_id`, `min_users`, `max_users`,
  `cur_users`, and `rounds`.

### LEAVE_ROOM

- Client sends an empty `RawPacket`.
- Server returns the connection to the lobby and sends a `NOTIFY` packet with
  `NoteType::TRANSFER_LOBBY`.
