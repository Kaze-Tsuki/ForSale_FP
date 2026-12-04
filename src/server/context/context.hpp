// Context is used for record threads and data

#pragma once

#include "data/status.hpp"
#include <atomic>
#include <cstdint>
#include <ctime>
#include <memory>
#include <shared_mutex>
#include <stdint.h>
#include <unordered_map>
#include <vector>

class GameRoom;
class LobbyPool;
class ServerContext;

class SessionManager {
private:
  std::atomic<uint16_t> room_id_;
  std::atomic<uint16_t> user_id_;
  std::shared_mutex room_rw_mtx, user_rw_mtx;
  std::unordered_map<uint16_t, std::shared_ptr<GameRoom>> game_room_record_;
  std::unordered_map<uint16_t, std::shared_ptr<GameRoom>> user_room_map_;

public:
  SessionManager();
  ~SessionManager();

  uint16_t create_user_id();
  uint16_t create_room_id();

  void reg_user(uint16_t uuid, std::shared_ptr<GameRoom>);
  void reg_room(uint16_t room_id, std::shared_ptr<GameRoom>);

  std::shared_ptr<GameRoom> get_room_by_uid(uint16_t uuid);
  std::shared_ptr<GameRoom> get_room_by_rid(uint16_t rid);

  void destroy_room(uint16_t room_id);
  void deregister_user(uint16_t uuid);

  void stop_all();

  friend class ServerContext;
};

class ServerContext : std::enable_shared_from_this<ServerContext> {
private:
  mutable std::mutex cache_mtx_;
  std::shared_ptr<const std::vector<RoomInfoBrief>> cached_room_list_;
  std::mutex update_mtx_;
  std::atomic<std::chrono::steady_clock::duration> last_update_ns_{};

public:
  std::shared_ptr<SessionManager> session_mgr_;
  std::shared_ptr<LobbyPool> lobby_pool_;
  ServerContext();
  ~ServerContext();

  std::shared_ptr<const std::vector<RoomInfoBrief>> get_room_info();
};

static inline uint8_t round_func(uint8_t val, uint8_t key);
uint16_t feistel_encode(uint16_t x);
uint16_t feistel_decode(uint16_t x);
