#pragma once
#include "data/packet.hpp"
#include "event_queue.hpp"

#define MAX_BUFFER_SIZE 2

enum class RoomEvent : int { NORMMAL_CONNECTION, REJOIN_CONNECTION, SHUTDOWN };

struct RoomComm {
  RoomEvent ev;
  int connfd;
};

class Room {
protected:
  EventQueue<RoomComm> ev_qu_;

public:
  EventQueue<RoomComm> &get_queue() { return ev_qu_; }
  virtual void run();
};
