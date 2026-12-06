# Spec of For Sale 

## Stages

- Lobby
- Room
- Game 

## Universal Setting

[o] Environment & compile
[o] basic communication define
[x] logger
[x] logic completeness test 
[x] load perform test 

## Server

### Lobby 

[x] Queue users 
[o] Create room
[o] Enter room 
[x] Rejoin room 
[o] List room 

### Room 

[o] Setup rule 
[o] Accept user 
[o] handle user config
[o] Prepare and enter game stage 
[x] rejoin logic

### Game

[o] enter game stage, init & sync data 
[o] process bid property
[o] process bid check 
[o] transition to END stage & announce final rankings

## Client

### Local Data

Data that should be stored persistant

[x] User previous game token
[o] User config (name, room setting)
[x] (Depends on Logger) Log the latest run in detail, and write it to logs

### Lobby

[o] Connect to server
[o] Basic commands
[o] Rejoin option (impl after server adds it)
[o] Game rule
[o] Config name or room setting (ref [Local Data](#local-data))

### Room

[o] Chat
[o] List room setting and status
[o] Prepare command

### Game

[o] Display `GAME_STATE` updates (stage, round, table cards, players, your properties) and `PURE_TEXT` notifications
[o] Phase 1 commands (`bid <price>`, `pass`)
[o] Phase 2 command (`sell <property>`)
[o] In-game `chat`, `leave`, `help`, `quit`
