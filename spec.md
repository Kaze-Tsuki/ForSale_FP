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

[x] enter game stage, init & sync data 
[x] process bid property
[x] process bid check 
[x] call close game to end 

## Client

Nothing done here

### Local Data

Data that should be stored persistant

[x] User previous game token
[x] User config (name, room setting)
[x] (Depends on Logger) Log the latest run in detail, and write it to logs

### Lobby

[x] Connect to server
[x] Basic commands
[x] Rejoin option (impl after server adds it)
[x] Game rule
[x] Config name or roomm setting (ref [Local Data](#local-data))

### Room

[x] Chat
[x] List room setting and status
[x] Prepare command

### Game


