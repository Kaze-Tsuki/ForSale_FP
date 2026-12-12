#pragma once
#include "event_queue.hpp"
#include <atomic>
#include <cstdint>
#include <sys/eventfd.h>
#include <sys/poll.h>
#include <unistd.h>

#define MAX_BUFFER_SIZE 2

enum class RoomEvent : int { NORMMAL_CONNECTION, REJOIN_CONNECTION };

struct RoomComm {
  RoomEvent ev;
  int connfd;
  uint16_t uid = 0;
};

class Room {
protected:
  // Wakes the room thread out of poll() as soon as an event is queued.
  // Without it, a connection handed to an idle lobby/room waits for the
  // 1s poll timeout before TRANSFER_LOBBY / TRANSFER_ROOM is sent
  // (measured ~870ms median on loopback).
  int wake_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

  pollfd wake_pollfd() const { return pollfd{wake_fd_, POLLIN, 0}; }
  void drain_wake() {
    uint64_t v;
    while (wake_fd_ >= 0 && read(wake_fd_, &v, sizeof(v)) > 0) {
    }
  }
  void wake() {
    if (wake_fd_ < 0)
      return;
    uint64_t one = 1;
    // EAGAIN just means a wakeup is already pending.
    (void)!write(wake_fd_, &one, sizeof(one));
  }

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
    wake();
    return true;
  }
  virtual ~Room() {
    if (wake_fd_ >= 0)
      close(wake_fd_);
  }
  virtual void stop() = 0;
  virtual void start() = 0;
};
