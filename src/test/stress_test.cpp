// Stress-test load generator for the For Sale server.
//
// One process drives thousands of bot connections with epoll (no
// thread per bot), so the generator itself is not the bottleneck:
//
//   * "active" bots form rooms, ready up, and play full games
//     (bid/pass in Phase 1, sell/pass in Phase 2, periodic chat);
//   * the remaining bots stay in the lobby and periodically send
//     LIST_ROOM, which also gives a request/response latency sample.
//
// See README-stress.md in this directory for the test method, the
// staged targets (5000 connections / 2000 active / 300 rooms), and
// how to split the generator across two machines when one host's
// fd limit or ephemeral ports are not enough.

#include "data/command.hpp"
#include "data/packet.hpp"
#include "data/status.hpp"
#include "rule/rule.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

struct Options {
  std::string host = "127.0.0.1";
  int port = 8888;
  int connections = 100;
  int active = 40;
  int rooms = 10;
  int duration_sec = 60;
  int ramp_per_sec = 500;
  int rounds = 2;
  int chat_interval_sec = 10;
  int list_interval_sec = 5;
  int id_offset = 0;
  int report_interval_sec = 5;
  bool repeat = true; // start a new game when a room finishes
};

enum class BotState {
  CONNECTING,
  LOBBY,        // connected, idle (or waiting for its room id)
  CREATING,     // sent CREATE_ROOM, waiting for the room id reply
  JOINING,      // sent ENTER_ROOM
  IN_ROOM,      // waiting for the game to start
  IN_GAME,
  DONE,         // game finished, back in lobby, holding the connection
  FAILED,
};

struct Bot {
  int id = 0;
  int fd = -1;
  BotState state = BotState::CONNECTING;
  bool is_active = false;
  int room_index = -1;   // which planned room (active bots)
  bool is_creator = false;
  int room_size = 0;
  bool ready_sent = false;
  bool login_sent = false;
  std::string inbuf;
  size_t inbuf_offset = 0; // consumed prefix, compacted lazily
  std::string outbuf;
  size_t outbuf_offset = 0; // sent prefix, compacted lazily
  Clock::time_point connect_started;
  Clock::time_point next_list;
  Clock::time_point next_chat;
  Clock::time_point list_sent_at;
  bool list_pending = false;
  // Last game-state action key, to avoid acting twice on one state.
  std::string last_action_key;
  // Diagnostics for ERROR_MSG replies: what this bot last sent.
  int last_sent_cmd = -1;
  Clock::time_point last_sent_at;
};

struct Stats {
  long connect_ok = 0;
  long connect_fail = 0;
  long disconnects = 0;
  long rooms_created = 0;
  long joined = 0;
  long games_started = 0;
  long games_finished = 0;
  long packets_rx = 0;
  long packets_tx = 0;
  long error_msgs = 0;
  long timeouts = 0; // server auto-pass/auto-play notices seen
  long bids = 0;
  long passes = 0;
  long sells = 0;
  long chats = 0;
  std::vector<double> connect_ms;
  std::vector<double> list_rtt_ms;
};

Options opt;
Stats stats;
std::vector<Bot> bots;
std::vector<int> room_ids; // planned room -> server room id, -1 unknown
std::vector<std::vector<int>> room_members; // planned room -> bot indexes
int epoll_fd = -1;
Clock::time_point run_started;

const char *state_name(BotState state) {
  switch (state) {
  case BotState::CONNECTING: return "CONNECTING";
  case BotState::LOBBY: return "LOBBY";
  case BotState::CREATING: return "CREATING";
  case BotState::JOINING: return "JOINING";
  case BotState::IN_ROOM: return "IN_ROOM";
  case BotState::IN_GAME: return "IN_GAME";
  case BotState::DONE: return "DONE";
  case BotState::FAILED: return "FAILED";
  }
  return "?";
}

double ms_since(Clock::time_point t) {
  return std::chrono::duration<double, std::milli>(Clock::now() - t)
      .count();
}

bool set_nonblocking(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

void epoll_mod(Bot &bot) {
  epoll_event ev{};
  ev.events = EPOLLIN | EPOLLRDHUP;
  if (bot.outbuf_offset < bot.outbuf.size() ||
      bot.state == BotState::CONNECTING)
    ev.events |= EPOLLOUT;
  ev.data.ptr = &bot;
  epoll_ctl(epoll_fd, EPOLL_CTL_MOD, bot.fd, &ev);
}

void queue_packet(Bot &bot, const void *packet) {
  bot.outbuf.append(static_cast<const char *>(packet), 256);
  bot.last_sent_cmd =
      static_cast<unsigned char>(static_cast<const char *>(packet)[0]);
  bot.last_sent_at = Clock::now();
  stats.packets_tx++;
  epoll_mod(bot);
}

void send_login(Bot &bot) {
  if (bot.login_sent)
    return;
  bot.login_sent = true;
  LoginMsg pkt{};
  pkt.cmd = CmdType::LOGIN;
  std::snprintf(pkt.name, sizeof(pkt.name), "bot%d", bot.id);
  queue_packet(bot, &pkt);
}

void send_ready(Bot &bot) {
  if (bot.ready_sent)
    return;
  bot.ready_sent = true;
  RawPacket pkt{};
  pkt.cmd = CmdType::ROOM_READY;
  queue_packet(bot, &pkt);
}

void create_room(Bot &bot) {
  RoomMsg pkt{};
  pkt.cmd = CmdType::CREATE_ROOM;
  pkt.room_set.min_users = static_cast<uint8_t>(bot.room_size);
  // check_room_rule requires min_users < max_users <= 8.
  pkt.room_set.max_users =
      static_cast<uint8_t>(std::min(bot.room_size + 1, 8));
  pkt.room_set.rounds = static_cast<uint8_t>(opt.rounds);
  pkt.room_set.bid_target_amount_diff = 0;
  pkt.room_set.is_private = 0;
  pkt.room_set.money = 30;
  toNetworkMsg(reinterpret_cast<RawPacket *>(&pkt));
  bot.state = BotState::CREATING;
  queue_packet(bot, &pkt);
  send_login(bot);
}

void join_room(Bot &bot, int room_id) {
  RoomMsg pkt{};
  pkt.cmd = CmdType::ENTER_ROOM;
  pkt.room_id = htons(static_cast<uint16_t>(room_id));
  bot.state = BotState::JOINING;
  queue_packet(bot, &pkt);
  send_login(bot);
}

void maybe_join(Bot &bot) {
  if (!bot.is_active || bot.is_creator || bot.state != BotState::LOBBY)
    return;
  int room_id = room_ids[bot.room_index];
  if (room_id >= 0)
    join_room(bot, room_id);
}

void act_on_game_state(Bot &bot, const GameStateMsg &st) {
  if (st.your_index >= st.cur_users)
    return;
  const auto &me = st.players[st.your_index];
  bool done = me.state_flags & PLAYER_FLAG_DONE;
  char key[64];
  std::snprintf(key, sizeof(key), "%d/%u/%u/%u/%u/%d",
                static_cast<int>(st.stage), st.cur_round, st.waiting_user,
                st.highest_bid, st.table_count, done ? 1 : 0);
  if (bot.last_action_key == key)
    return;

  if (st.stage == GameStage::BID_PROPERTY) {
    if (st.waiting_user != st.your_index || done)
      return;
    bot.last_action_key = key;
    BidMsg pkt{};
    pkt.cmd = CmdType::BID_PRICE;
    // Bid a little so auctions have several rounds of traffic, then
    // pass; this keeps games moving without exhausting money.
    if (st.highest_bid < 5 &&
        static_cast<int>(me.money) > st.highest_bid + 1) {
      pkt.money = static_cast<int8_t>(st.highest_bid + 1);
      pkt.bid_result = 0;
      stats.bids++;
    } else {
      pkt.money = 0;
      pkt.bid_result = 1; // pass
      stats.passes++;
    }
    queue_packet(bot, &pkt);
  } else if (st.stage == GameStage::BID_CHECK) {
    if (done)
      return;
    bot.last_action_key = key;
    int lowest = -1;
    for (int card = 0; card < 256; ++card) {
      if (has_property(st.your_properties, static_cast<uint8_t>(card))) {
        lowest = card;
        break;
      }
    }
    BidMsg pkt{};
    pkt.cmd = CmdType::BID_PROPERTY;
    if (lowest >= 0) {
      pkt.property = static_cast<int8_t>(lowest);
      pkt.bid_result = 0;
      stats.sells++;
    } else {
      pkt.property = -1;
      pkt.bid_result = 1; // pass: nothing to sell
      stats.passes++;
    }
    queue_packet(bot, &pkt);
  }
}

void handle_packet(Bot &bot, const RawPacket &packet) {
  stats.packets_rx++;
  switch (packet.cmd) {
  case CmdType::NOTIFY: {
    const auto &note = reinterpret_cast<const NoteMsg &>(packet);
    if (note.note == NoteType::TRANSFER_ROOM) {
      if (bot.state == BotState::JOINING ||
          bot.state == BotState::CREATING) {
        bot.state = BotState::IN_ROOM;
        stats.joined++;
        send_ready(bot);
      }
    } else if (note.note == NoteType::TRANSFER_GAME) {
      bot.state = BotState::IN_GAME;
      stats.games_started++;
    } else if (note.note == NoteType::GAME_END) {
      if (bot.state == BotState::IN_GAME) {
        bot.state = BotState::DONE;
        stats.games_finished++;
      }
    } else if (note.note == NoteType::PURE_TEXT) {
      if (std::strstr(note.ctrl_msg, "timed out") != nullptr) {
        stats.timeouts++;
        int timed_out_id = -1;
        if (std::sscanf(note.ctrl_msg, "bot%d timed out", &timed_out_id) ==
                1 &&
            timed_out_id == bot.id && stats.timeouts <= 200) {
          std::printf(
              "[timeout t=%.1fs] bot=%d state=%s room=%d inbuf=%zu "
              "outbuf=%zu last_sent_cmd=%d last_sent_ago_ms=%.0f "
              "action_key=%s\n",
              std::chrono::duration<double>(Clock::now() - run_started)
                  .count(),
              bot.id, state_name(bot.state), bot.room_index,
              bot.inbuf.size() - bot.inbuf_offset,
              bot.outbuf.size() - bot.outbuf_offset, bot.last_sent_cmd,
              ms_since(bot.last_sent_at), bot.last_action_key.c_str());
          std::fflush(stdout);
        }
      }
    } else if (note.note == NoteType::TRANSFER_LOBBY) {
      if (bot.state == BotState::IN_GAME) {
        bot.state = BotState::DONE;
        stats.games_finished++;
      } else if (bot.state == BotState::CONNECTING) {
        bot.state = BotState::LOBBY;
      }
    }
    break;
  }
  case CmdType::ENTER_ROOM: {
    // Room-rule reply; for the creator this carries the new room id.
    const auto &room = reinterpret_cast<const RoomMsg &>(packet);
    int room_id = ntohs(room.room_id);
    if (bot.is_creator && room_ids[bot.room_index] < 0) {
      room_ids[bot.room_index] = room_id;
      stats.rooms_created++;
      for (int idx : room_members[bot.room_index])
        maybe_join(bots[idx]);
    }
    if (bot.state == BotState::CREATING || bot.state == BotState::JOINING) {
      bot.state = BotState::IN_ROOM;
      stats.joined++;
      send_ready(bot);
    }
    break;
  }
  case CmdType::GAME_STATE:
    if (bot.state == BotState::IN_ROOM)
      bot.state = BotState::IN_GAME;
    act_on_game_state(
        bot, reinterpret_cast<const GameStateMsg &>(packet));
    break;
  case CmdType::LIST_ROOM:
    if (bot.list_pending) {
      bot.list_pending = false;
      stats.list_rtt_ms.push_back(ms_since(bot.list_sent_at));
    }
    break;
  case CmdType::ERROR_MSG: {
    stats.error_msgs++;
    // Keep the first errors visible with enough bot context to tell
    // which request the server rejected; later ones only count.
    if (stats.error_msgs <= 50) {
      const auto &note = reinterpret_cast<const NoteMsg &>(packet);
      char msg[sizeof(note.ctrl_msg) + 1];
      std::memcpy(msg, note.ctrl_msg, sizeof(note.ctrl_msg));
      msg[sizeof(note.ctrl_msg)] = '\0';
      std::printf(
          "[error t=%.1fs] bot=%d state=%s room=%d creator=%d "
          "last_sent_cmd=%d last_sent_ago_ms=%.0f inbuf=%zu action_key=%s msg=%s\n",
          std::chrono::duration<double>(Clock::now() - run_started)
              .count(),
          bot.id, state_name(bot.state), bot.room_index,
          bot.is_creator ? 1 : 0, bot.last_sent_cmd,
          ms_since(bot.last_sent_at),
          bot.inbuf.size() - bot.inbuf_offset,
          bot.last_action_key.c_str(), msg);
      std::fflush(stdout);
    }
    break;
  }
  default:
    break;
  }
}

void close_bot(Bot &bot, bool failed) {
  if (bot.fd >= 0) {
    epoll_ctl(epoll_fd, EPOLL_CTL_DEL, bot.fd, nullptr);
    close(bot.fd);
    bot.fd = -1;
  }
  if (bot.state != BotState::FAILED && bot.state != BotState::DONE)
    stats.disconnects++;
  bot.state = failed ? BotState::FAILED : BotState::DONE;
}

bool start_connect(Bot &bot) {
  bot.fd = socket(AF_INET, SOCK_STREAM, 0);
  if (bot.fd < 0)
    return false;
  set_nonblocking(bot.fd);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(opt.port));
  inet_pton(AF_INET, opt.host.c_str(), &addr.sin_addr);
  bot.connect_started = Clock::now();
  int rc = connect(bot.fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
  if (rc < 0 && errno != EINPROGRESS) {
    close(bot.fd);
    bot.fd = -1;
    return false;
  }
  epoll_event ev{};
  ev.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP;
  ev.data.ptr = &bot;
  epoll_ctl(epoll_fd, EPOLL_CTL_ADD, bot.fd, &ev);
  return true;
}

void on_connect_done(Bot &bot) {
  int err = 0;
  socklen_t len = sizeof(err);
  getsockopt(bot.fd, SOL_SOCKET, SO_ERROR, &err, &len);
  if (err != 0) {
    stats.connect_fail++;
    close_bot(bot, true);
    return;
  }
  stats.connect_ok++;
  stats.connect_ms.push_back(ms_since(bot.connect_started));
  bot.state = BotState::LOBBY;
  auto now = Clock::now();
  // Stagger periodic work so 5000 bots do not fire in one burst.
  bot.next_list = now + std::chrono::milliseconds(bot.id % 5000);
  bot.next_chat = now + std::chrono::milliseconds(bot.id % 10000);
  epoll_mod(bot);
  if (bot.is_active && bot.is_creator)
    create_room(bot);
  else
    maybe_join(bot);
}

void on_readable(Bot &bot) {
  char chunk[8192];
  // Cap the recv chunks per call: epoll is level-triggered, so a
  // bot with a deep socket backlog is reported again next loop.
  // Draining one fast room's bot until EAGAIN starves the other
  // bots for seconds, and their delayed bids then hit the server's
  // 30 s turn timeout (auto-pass), producing ERROR_MSG replies when
  // the stale bid/sell finally arrives.
  int budget = 4; // recv chunks per call
  while (budget > 0) {
    if (bot.inbuf.size() - bot.inbuf_offset < 256) {
      budget--;
      ssize_t n = recv(bot.fd, chunk, sizeof(chunk), 0);
      if (n > 0) {
        bot.inbuf.append(chunk, static_cast<size_t>(n));
      } else if (n == 0) {
        close_bot(bot, bot.state != BotState::DONE);
        return;
      } else {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
          break;
        close_bot(bot, true);
        return;
      }
    }
    while (bot.inbuf.size() - bot.inbuf_offset >= 256) {
      RawPacket packet{};
      std::memcpy(&packet, bot.inbuf.data() + bot.inbuf_offset, 256);
      bot.inbuf_offset += 256;
      handle_packet(bot, packet);
      if (bot.fd < 0)
        return;
    }
  }
  // Compact the consumed prefix once, instead of erasing per packet.
  if (bot.inbuf_offset == bot.inbuf.size()) {
    bot.inbuf.clear();
    bot.inbuf_offset = 0;
  } else if (bot.inbuf_offset >= 8192) {
    bot.inbuf.erase(0, bot.inbuf_offset);
    bot.inbuf_offset = 0;
  }
}

void on_writable(Bot &bot) {
  if (bot.state == BotState::CONNECTING) {
    on_connect_done(bot);
    if (bot.fd < 0)
      return;
  }
  while (bot.outbuf_offset < bot.outbuf.size()) {
    ssize_t n = send(bot.fd, bot.outbuf.data() + bot.outbuf_offset,
                     bot.outbuf.size() - bot.outbuf_offset, MSG_NOSIGNAL);
    if (n > 0) {
      bot.outbuf_offset += static_cast<size_t>(n);
    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      break;
    } else {
      close_bot(bot, true);
      return;
    }
  }
  if (bot.outbuf_offset == bot.outbuf.size()) {
    bot.outbuf.clear();
    bot.outbuf_offset = 0;
  }
  epoll_mod(bot);
}

double percentile(std::vector<double> values, double q) {
  if (values.empty())
    return 0;
  std::sort(values.begin(), values.end());
  size_t idx = static_cast<size_t>(q * (values.size() - 1) + 0.5);
  return values[idx];
}

void report(const char *tag, double elapsed_sec) {
  long in_game = 0, in_room = 0, lobby = 0, done = 0, failed = 0;
  for (const auto &bot : bots) {
    switch (bot.state) {
    case BotState::IN_GAME: in_game++; break;
    case BotState::IN_ROOM: in_room++; break;
    case BotState::LOBBY:
    case BotState::CREATING:
    case BotState::JOINING:
    case BotState::CONNECTING: lobby++; break;
    case BotState::DONE: done++; break;
    case BotState::FAILED: failed++; break;
    }
  }
  std::printf(
      "[%s t=%.0fs] conn_ok=%ld conn_fail=%ld rooms=%ld joined=%ld "
      "in_game=%ld in_room=%ld lobby=%ld done=%ld failed=%ld "
      "games_started=%ld games_finished=%ld errors=%ld timeouts=%ld disconnects=%ld "
      "rx=%ld tx=%ld bid=%ld pass=%ld sell=%ld chat=%ld "
      "connect_ms p50=%.1f p95=%.1f max=%.1f | list_rtt_ms n=%zu "
      "p50=%.1f p95=%.1f p99=%.1f max=%.1f\n",
      tag, elapsed_sec, stats.connect_ok, stats.connect_fail,
      stats.rooms_created, stats.joined, in_game, in_room, lobby, done,
      failed, stats.games_started, stats.games_finished,
      stats.error_msgs, stats.timeouts, stats.disconnects, stats.packets_rx,
      stats.packets_tx, stats.bids, stats.passes, stats.sells,
      stats.chats, percentile(stats.connect_ms, 0.50),
      percentile(stats.connect_ms, 0.95),
      percentile(stats.connect_ms, 1.0), stats.list_rtt_ms.size(),
      percentile(stats.list_rtt_ms, 0.50),
      percentile(stats.list_rtt_ms, 0.95),
      percentile(stats.list_rtt_ms, 0.99),
      percentile(stats.list_rtt_ms, 1.0));
  std::fflush(stdout);
}

void maybe_restart_rooms() {
  if (!opt.repeat)
    return;
  for (int room = 0; room < opt.rooms; ++room) {
    bool all_done = !room_members[room].empty();
    for (int idx : room_members[room])
      if (bots[idx].state != BotState::DONE)
        all_done = false;
    if (!all_done)
      continue;
    room_ids[room] = -1;
    for (int idx : room_members[room]) {
      Bot &bot = bots[idx];
      bot.state = BotState::LOBBY;
      bot.ready_sent = false;
      bot.login_sent = false;
      bot.last_action_key.clear();
    }
    for (int idx : room_members[room])
      if (bots[idx].is_creator)
        create_room(bots[idx]);
  }
}

void periodic_work() {
  maybe_restart_rooms();
  auto now = Clock::now();
  for (auto &bot : bots) {
    if (bot.fd < 0)
      continue;
    if ((bot.state == BotState::LOBBY || bot.state == BotState::DONE) &&
        !bot.is_active && now >= bot.next_list) {
      RawPacket pkt{};
      pkt.cmd = CmdType::LIST_ROOM;
      bot.list_pending = true;
      bot.list_sent_at = now;
      queue_packet(bot, &pkt);
      bot.next_list =
          now + std::chrono::seconds(opt.list_interval_sec);
    }
    if ((bot.state == BotState::IN_ROOM ||
         bot.state == BotState::IN_GAME) &&
        now >= bot.next_chat) {
      ChatMsg pkt{};
      pkt.cmd = CmdType::CHAT;
      std::snprintf(pkt.content, sizeof(pkt.content),
                    "stress chat from bot%d", bot.id);
      queue_packet(bot, &pkt);
      stats.chats++;
      bot.next_chat =
          now + std::chrono::seconds(opt.chat_interval_sec);
    }
  }
}

bool parse_args(int argc, char **argv) {
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    auto value = [&](const char *name) -> const char * {
      if (arg == name && i + 1 < argc)
        return argv[++i];
      return nullptr;
    };
    const char *v;
    if ((v = value("--host"))) opt.host = v;
    else if ((v = value("--port"))) opt.port = std::atoi(v);
    else if ((v = value("--connections"))) opt.connections = std::atoi(v);
    else if ((v = value("--active"))) opt.active = std::atoi(v);
    else if ((v = value("--rooms"))) opt.rooms = std::atoi(v);
    else if ((v = value("--duration"))) opt.duration_sec = std::atoi(v);
    else if ((v = value("--ramp"))) opt.ramp_per_sec = std::atoi(v);
    else if ((v = value("--rounds"))) opt.rounds = std::atoi(v);
    else if ((v = value("--chat-interval"))) opt.chat_interval_sec = std::atoi(v);
    else if ((v = value("--list-interval"))) opt.list_interval_sec = std::atoi(v);
    else if ((v = value("--id-offset"))) opt.id_offset = std::atoi(v);
    else if ((v = value("--report-interval"))) opt.report_interval_sec = std::atoi(v);
    else if (arg == "--no-repeat") opt.repeat = false;
    else {
      std::fprintf(stderr, "unknown argument: %s\n", arg.c_str());
      return false;
    }
  }
  if (opt.active > opt.connections)
    opt.active = opt.connections;
  if (opt.rooms < 1)
    opt.rooms = 1;
  return true;
}

} // namespace

int main(int argc, char **argv) {
  if (!parse_args(argc, argv))
    return 2;

  // Raise the fd soft limit as far as the hard limit allows; the
  // caller still has to pick a connection count the host can hold.
  rlimit rl{};
  if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
    rl.rlim_cur = rl.rlim_max;
    setrlimit(RLIMIT_NOFILE, &rl);
    getrlimit(RLIMIT_NOFILE, &rl);
    std::printf("fd limit: soft=%lu hard=%lu\n",
                static_cast<unsigned long>(rl.rlim_cur),
                static_cast<unsigned long>(rl.rlim_max));
  }
  std::printf(
      "stress_test host=%s port=%d connections=%d active=%d rooms=%d "
      "duration=%ds ramp=%d/s rounds=%d id_offset=%d\n",
      opt.host.c_str(), opt.port, opt.connections, opt.active, opt.rooms,
      opt.duration_sec, opt.ramp_per_sec, opt.rounds, opt.id_offset);
  std::fflush(stdout);

  bots.resize(opt.connections);
  room_ids.assign(opt.rooms, -1);
  // Distribute active bots over rooms as evenly as possible.
  int base = opt.rooms ? opt.active / opt.rooms : 0;
  int extra = opt.rooms ? opt.active % opt.rooms : 0;
  int bot_index = 0;
  for (int room = 0; room < opt.rooms && bot_index < opt.active; ++room) {
    int size = base + (room < extra ? 1 : 0);
    if (size < 2)
      size = 2;
    if (size > 7) { // min_users=size needs max_users=size+1 <= 8
      std::fprintf(stderr,
                   "room size %d too large: active/rooms must be <= 7\n",
                   size);
      return 2;
    }
    for (int member = 0; member < size && bot_index < opt.active;
         ++member, ++bot_index) {
      Bot &bot = bots[bot_index];
      bot.is_active = true;
      bot.room_index = room;
      bot.room_size = size;
      bot.is_creator = member == 0;
    }
  }
  room_members.assign(opt.rooms, {});
  for (int i = 0; i < opt.connections; ++i) {
    bots[i].id = opt.id_offset + i;
    if (bots[i].is_active)
      room_members[bots[i].room_index].push_back(i);
  }

  epoll_fd = epoll_create1(0);
  if (epoll_fd < 0) {
    std::perror("epoll_create1");
    return 1;
  }

  auto started = Clock::now();
  run_started = started;
  auto deadline = started + std::chrono::seconds(opt.duration_sec);
  auto next_report =
      started + std::chrono::seconds(opt.report_interval_sec);
  auto next_periodic = started;
  int next_to_connect = 0;
  double connect_credit = 0;
  auto last_tick = Clock::now();

  std::vector<epoll_event> events(4096);
  while (Clock::now() < deadline) {
    // Ramp connections at the requested rate.
    auto now = Clock::now();
    connect_credit +=
        std::chrono::duration<double>(now - last_tick).count() *
        opt.ramp_per_sec;
    last_tick = now;
    while (next_to_connect < opt.connections && connect_credit >= 1) {
      connect_credit -= 1;
      Bot &bot = bots[next_to_connect++];
      if (!start_connect(bot)) {
        stats.connect_fail++;
        bot.state = BotState::FAILED;
      }
    }

    int n = epoll_wait(epoll_fd, events.data(), events.size(), 50);
    for (int i = 0; i < n; ++i) {
      Bot *bot = static_cast<Bot *>(events[i].data.ptr);
      if (bot->fd < 0)
        continue;
      if (events[i].events & (EPOLLOUT | EPOLLERR))
        on_writable(*bot);
      if (bot->fd >= 0 &&
          (events[i].events & (EPOLLIN | EPOLLRDHUP | EPOLLHUP)))
        on_readable(*bot);
    }
    if (Clock::now() >= next_periodic) {
      periodic_work();
      next_periodic = Clock::now() + std::chrono::milliseconds(100);
    }
    if (Clock::now() >= next_report) {
      report("progress",
             std::chrono::duration<double>(Clock::now() - started)
                 .count());
      next_report = Clock::now() +
                    std::chrono::seconds(opt.report_interval_sec);
    }
  }
  report("final",
         std::chrono::duration<double>(Clock::now() - started).count());
  return stats.connect_fail == 0 && stats.disconnects == 0 ? 0 : 1;
}
