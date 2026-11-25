#pragma once
#include "event_queue.hpp"
#include <atomic>
#include <cstdint>

#define MAX_BUFFER_SIZE 2

enum class RoomEvent : int { NORMMAL_CONNECTION, REJOIN_CONNECTION, SHUTDOWN };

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

public:
  bool push_event(RoomComm msg) {
    if (is_accepting.load() == false)
      return false;
    ev_qu_.put(msg);
    return true;
  }
  virtual void run() = 0;
  virtual void stop() = 0;
  virtual void start() = 0;
};
