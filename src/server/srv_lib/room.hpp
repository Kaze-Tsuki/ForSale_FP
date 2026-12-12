#pragma once
#include "event_queue.hpp"
#include <atomic>
#include <cstdint>

#define MAX_BUFFER_SIZE 2

enum class RoomEvent : int { NORMMAL_CONNECTION, REJOIN_CONNECTION };

struct RoomComm {
  RoomEvent ev;
  int connfd;
  uint16_t uid = 0;
};

class Room {
protected:
  std::atomic<bool> is_accepting = true;
  EventQueue<RoomComm> ev_qu_;
  std::atomic_bool running_{true};
  std::thread worker_;

  virtual void run() = 0;

public:
  bool push_event(RoomComm msg) {
    // New players are only accepted while the room is waiting
    // (is_accepting is cleared when the game starts). A rejoining
    // player, identified by their user token, must still get in
    // after the game has started.
    if (msg.ev == RoomEvent::REJOIN_CONNECTION) {
      if (!running_.load())
        return false;
    } else if (!is_accepting.load()) {
      return false;
    }
    ev_qu_.put(msg);
    return true;
  }
  virtual void stop() = 0;
  virtual void start() = 0;
};
