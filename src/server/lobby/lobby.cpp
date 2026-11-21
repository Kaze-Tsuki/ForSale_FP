#include "lobby.hpp"
#include "../context/context.hpp"
#include <atomic>
#include <memory>
#include <thread>

LobbyPool::LobbyPool(std::shared_ptr<ServerContext> ctx)
    : ctx_(ctx), push_counter(0) {
  for (int i = 0; i < LOBBY_THREAD_AMOUNT; i++) {
    auto lobby = std::make_shared<Lobby>(ctx_.lock());
    pool.push_back(lobby);
    std::thread th{&Lobby::run, lobby};
    th.detach();
  }
}

void LobbyPool::push_connection(RoomComm msg) {
  int x = push_counter.fetch_add(1, std::memory_order_relaxed) %
          LOBBY_THREAD_AMOUNT;
  pool.at(x)->get_queue().put(msg);
}

void LobbyPool::notify_all(RoomComm msg) {
  for (auto lobby : pool) {
    lobby->get_queue().put(msg);
  }
}

Lobby::Lobby(std::shared_ptr<ServerContext> ctx) : ctx_(ctx) {}

void Lobby::run() {
  // TODO
}
