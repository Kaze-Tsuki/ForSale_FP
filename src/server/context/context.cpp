#include "context.hpp"
#include "server_log.hpp"
#include "../game/game.hpp"
#include "../lobby/lobby.hpp"
#include "data/status.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

static inline uint8_t round_func(uint8_t val, uint8_t key) {
  uint16_t v = (val ^ key) * 0x2Du;
  return static_cast<uint8_t>((v ^ (v >> 5)) & 0xFFu);
}

uint16_t feistel_encode(uint16_t x, const uint8_t keys[4]) {
  uint8_t L = x >> 8;
  uint8_t R = x & 0xFF;

  for (int i = 0; i < 4; ++i) {
    uint8_t next_L = R;
    uint8_t next_R = L ^ round_func(R, keys[i]);
    L = next_L;
    R = next_R;
  }
  return (static_cast<uint16_t>(L) << 8) | R;
}

uint16_t feistel_decode(uint16_t x, const uint8_t keys[4]) {
  uint8_t L = x >> 8;
  uint8_t R = x & 0xFF;

  for (int i = 3; i >= 0; --i) {
    uint8_t prev_R = L;
    uint8_t prev_L = R ^ round_func(L, keys[i]);
    L = prev_L;
    R = prev_R;
  }
  return (static_cast<uint16_t>(L) << 8) | R;
}

SessionManager::SessionManager() : room_id_(0), user_id_(0) {
  SLOG("[SessionManager][init] finished\n");
}

SessionManager::~SessionManager() {
  SLOG("[SessionManager][deconstruct] finished\n");
  // TODO: race condition of global resource deconstruct first
}

uint16_t SessionManager::create_user_id() {
  static const uint8_t keys[4] = {0x1a, 0xb2, 0xf9, 0x55};
  int x = user_id_.fetch_add(1, std::memory_order_relaxed);
  return feistel_encode(x, keys);
}

uint16_t SessionManager::create_room_id() {
  int x = room_id_.fetch_add(1, std::memory_order_relaxed);
  return x;
}

void SessionManager::reg_user(uint16_t uuid, std::shared_ptr<GameRoom> ptr) {
  std::unique_lock lock{user_rw_mtx};
  user_room_map_.insert({uuid, ptr});
}
void SessionManager::deregister_user(uint16_t uuid) {
  std::unique_lock lock{user_rw_mtx};
  user_room_map_.erase(uuid);
}

void SessionManager::reg_room(uint16_t room_id, std::shared_ptr<GameRoom> ptr) {
  std::unique_lock lock{room_rw_mtx};
  game_room_record_.insert({room_id, ptr});
}
void SessionManager::destroy_room(uint16_t room_id) {
  std::unique_lock lock{room_rw_mtx};
  game_room_record_.erase(room_id);
}

std::shared_ptr<GameRoom> SessionManager::get_room_by_uid(uint16_t uuid) {
  std::shared_lock lock{user_rw_mtx};
  auto tmp = user_room_map_.find(uuid);
  if (tmp != user_room_map_.end())
    return tmp->second;
  else
    return std::shared_ptr<GameRoom>{};
}

std::shared_ptr<GameRoom> SessionManager::get_room_by_rid(uint16_t rid) {
  std::shared_lock lock{room_rw_mtx};
  auto tmp = game_room_record_.find(rid);
  if (tmp != game_room_record_.end())
    return tmp->second;
  else
    return std::shared_ptr<GameRoom>{};
}

void SessionManager::stop_all() {
  std::vector<std::shared_ptr<GameRoom>> rooms;
  {
    std::shared_lock lock{room_rw_mtx};
    rooms.reserve(game_room_record_.size());
    for (const auto &entry : game_room_record_) {
      rooms.push_back(entry.second);
    }
  }
  for (const auto &room : rooms) {
    room->stop();
  }
}

// Server Context
ServerContext::ServerContext()
    : session_mgr_(std::make_shared<SessionManager>()),
      lobby_pool_(std::make_shared<LobbyPool>(this)) {
  SLOG("[ServerContext][init] finished\n");
}

ServerContext::~ServerContext() {
  SLOG("[ServerContext][deconstruct] start\n");
  // broadcast shutdown
  session_mgr_->stop_all();
  lobby_pool_->stop_all();
  SLOG("[ServerContext][deconstruct] All clear\n");
}

std::shared_ptr<const std::vector<RoomInfoBrief>>
ServerContext::get_room_info() {
  using namespace std::chrono;
  auto now_ns = steady_clock::now().time_since_epoch();
  auto last_ns = last_update_ns_.load(std::memory_order_acquire);

  auto read_cache =
      [this]() -> std::shared_ptr<const std::vector<RoomInfoBrief>> {
    std::lock_guard<std::mutex> lock(cache_mtx_);
    return cached_room_list_;
  };

  // fast path: room list cache TTL 1.5s (LIST_ROOM is hot under load)
  if (now_ns - last_ns < milliseconds(1500)) {
    return read_cache();
  }

  // slow path
  std::lock_guard update_lock{update_mtx_};
  now_ns = steady_clock::now().time_since_epoch();
  // backup slow path
  if (now_ns - last_update_ns_.load(std::memory_order_relaxed) < milliseconds(1500)) {
    return read_cache();
  }

  auto tmp = std::make_shared<std::vector<RoomInfoBrief>>();
  {
    std::shared_lock room_lock{session_mgr_->room_rw_mtx};
    tmp->reserve(session_mgr_->game_room_record_.size());

    for (const auto &[room_id, room_ptr] : session_mgr_->game_room_record_) {
      if (!room_ptr->visible.load(std::memory_order_acquire))
        continue;

      RoomInfoBrief info;
      info.room_id = room_id;
      info.cur_users = room_ptr->users.size();
      info.max_users = room_ptr->config->max_users;
      info.min_users = room_ptr->config->min_users;
      info.rounds = room_ptr->config->rounds;

      tmp->push_back(std::move(info));
    }
  }

  std::shared_ptr<const std::vector<RoomInfoBrief>> result = tmp;
  {
    std::lock_guard<std::mutex> lock(cache_mtx_);
    cached_room_list_ = result;
  }
  last_update_ns_.store(steady_clock::now().time_since_epoch(),
                        std::memory_order_release);

  return result;
}
