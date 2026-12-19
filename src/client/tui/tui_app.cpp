#include "tui_app.hpp"

#include "data/command.hpp"
#include "data/packet.hpp"
#include "data/status.hpp"
#include "rule/rule.hpp"

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace {

// Print one (already formatted) line into a window, clipped to its width.
void put_line(WINDOW *win, int y, const std::string &text, int color_pair) {
  int width = getmaxx(win);
  if (y < 0 || y >= getmaxy(win) || width <= 0)
    return;
  if (color_pair != 0)
    wattron(win, COLOR_PAIR(color_pair));
  mvwaddnstr(win, y, 0, text.c_str(), width);
  if (color_pair != 0)
    wattroff(win, COLOR_PAIR(color_pair));
}

const char *game_stage_name(GameStage stage) {
  switch (stage) {
  case GameStage::WAITING:
    return "WAITING";
  case GameStage::BID_PROPERTY:
    return "BID_PROPERTY";
  case GameStage::BID_CHECK:
    return "BID_CHECK";
  case GameStage::END:
    return "END";
  }
  return "UNKNOWN";
}

} // namespace

TuiApp::TuiApp(int fd, SavedConfig config, std::filesystem::path config_file,
               std::string server_ip, int server_port)
    : fd_(fd), config_(std::move(config)),
      config_file_(std::move(config_file)),
      server_ip_(std::move(server_ip)), server_port_(server_port) {}

TuiApp::~TuiApp() {
  if (started_) {
    destroy_windows();
    endwin();
  }
}

int TuiApp::run() {
  initscr();
  started_ = true;
  cbreak();
  noecho();
  keypad(stdscr, TRUE);
  set_escdelay(25); // Esc must cancel prompts at once, not after the
                    // default 1s escape-sequence wait (which also
                    // garbles the next keypress)
  mousemask(ALL_MOUSE_EVENTS, nullptr);
  curs_set(0); // lobby starts in button mode
  colors_ = has_colors();
  if (colors_) {
    start_color();
    use_default_colors();
    // Deeper green than the terminal's default bright COLOR_GREEN
    // (init_color components are 0..1000); used by COLOR_YOU and the top bar.
    if (can_change_color())
      init_color(COLOR_GREEN, 0, 450, 0);
    init_pair(COLOR_HEADER, COLOR_BLACK, COLOR_GREEN); // top bar: black on green
    init_pair(COLOR_YOU, COLOR_GREEN, -1);
    init_pair(COLOR_TURN, COLOR_YELLOW, -1);
    init_pair(COLOR_ERROR, COLOR_RED, -1);
    init_pair(COLOR_CARDS, COLOR_MAGENTA, -1);
    init_pair(COLOR_HINT, COLOR_CYAN, -1);
  }
  setup_windows();

  char buffer[256];
  std::snprintf(buffer, sizeof(buffer), "Connected to %s:%d as %s",
                server_ip_.c_str(), server_port_, config_.name.c_str());
  log(buffer);
  log("Use arrow keys and Enter in the lobby.");
  send_list_room(fd_, static_cast<uint32_t>(lobby_page_));
  draw_all();

  while (running_) {
    pollfd pfd{fd_, POLLIN, 0};
    int ready = poll(&pfd, 1, 50);
    if (ready > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
      char chunk[4096];
      ssize_t received = recv(fd_, chunk, sizeof(chunk), 0);
      if (received == 0) {
        log_error("Disconnected from server.");
        break;
      }
      if (received < 0) {
        if (errno == EINTR)
          continue;
        log_error(std::string("recv failed: ") + std::strerror(errno));
        break;
      }
      // Accumulate and process complete 256-byte packets only; a
      // burst (e.g. rejoin) must not desync on a partial read.
      recv_buffer_.append(chunk, static_cast<size_t>(received));
      bool stage_changed = false;
      while (recv_buffer_.size() >= sizeof(RawPacket)) {
        RawPacket packet{};
        std::memcpy(&packet, recv_buffer_.data(), sizeof(packet));
        recv_buffer_.erase(0, sizeof(packet));
        ClientStage before = stage_;
        handle_packet(packet, stage_, room_id_, config_, config_file_,
                      game_state_, *this);
        if (stage_ != before) {
          stage_changed = true;
          if (stage_ == ClientStage::LOBBY) {
            has_room_rule_ = false;
            send_list_room(fd_, static_cast<uint32_t>(lobby_page_));
          }
          if (stage_ == ClientStage::GAME)
            owned_properties_.clear();
          game_focus_ = GameFocus::ACTIONS;
          action_sel_ = 0;
        }
      }
      if (stage_changed)
        setup_windows();
      draw_all();
    } else if (ready < 0 && errno != EINTR) {
      log_error(std::string("poll failed: ") + std::strerror(errno));
      break;
    }

    int ch;
    bool key_handled = false;
    while ((ch = wgetch(input_win_)) != ERR) {
      handle_key(ch);
      key_handled = true;
      if (!running_)
        break;
    }
    if (key_handled)
      draw_all();
  }

  destroy_windows();
  endwin();
  started_ = false;
  close(fd_);
  return clean_quit_ ? 0 : 1;
}

void TuiApp::on_text(std::string line) {
  const std::string server_prefix = "[Server Message] ";
  if (line.rfind(server_prefix, 0) == 0) {
    std::string message = line.substr(server_prefix.size());
    track_server_message(message);
    log_chat("Server: " + message);
    return;
  }
  // Chat lines arrive as "[name] content".
  if (!line.empty() && line[0] == '[' &&
      line.find("] ") != std::string::npos) {
    log_chat(line);
    return;
  }
  // System lines (transfer notifications, login, returned to lobby)
  // stay in the lobby log instead of the chat window.
  log_.push_back(LogLine{line, 0});
  while (log_.size() > kMaxLogLines)
    log_.pop_front();
}

void TuiApp::on_error(std::string line) { log_error(std::move(line)); }

void TuiApp::on_rooms(std::vector<RoomInfoBrief> rooms) {
  rooms_ = std::move(rooms);
  if (lobby_room_ >= static_cast<int>(rooms_.size()))
    lobby_room_ = rooms_.empty() ? 0 : static_cast<int>(rooms_.size()) - 1;
}

void TuiApp::on_room_entered(uint16_t room_id, RoomSetting rule) {
  room_rule_id_ = room_id;
  room_rule_ = rule;
  has_room_rule_ = true;
  ready_count_ = -1;
  ready_total_ = 0;
  ready_sent_ = false;
}

void TuiApp::track_server_message(const std::string &line) {
  // Ready count while waiting: "User prepared: X/Y".
  int ready = 0, total = 0;
  if (std::sscanf(line.c_str(), "User prepared: %d/%d", &ready, &total) ==
      2) {
    ready_count_ = ready;
    ready_total_ = total;
    return;
  }
  // Property ownership of other players, from result broadcasts.
  struct Pattern {
    const char *text;
    bool gain;
  };
  static const Pattern patterns[] = {
      {" passed and took property ", true},
      {" timed out (auto-pass) and took property ", true},
      {" won the round and took property ", true},
      {" played property ", false},
      {" timed out and auto-played property ", false},
  };
  for (const auto &pattern : patterns) {
    std::size_t pos = line.find(pattern.text);
    if (pos == std::string::npos || pos == 0)
      continue;
    std::string name = line.substr(0, pos);
    int card = std::atoi(line.c_str() + pos + std::strlen(pattern.text));
    auto &owned = owned_properties_[name];
    if (pattern.gain) {
      if (std::find(owned.begin(), owned.end(), card) == owned.end()) {
        owned.push_back(card);
        std::sort(owned.begin(), owned.end());
      }
    } else {
      owned.erase(std::remove(owned.begin(), owned.end(), card),
                  owned.end());
    }
    return;
  }
}

void TuiApp::on_game_state(const GameStateMsg &state) {
  // handle_packet already stored the state into game_state_.
  if (state.stage == GameStage::BID_PROPERTY &&
      bid_amount_ <= state.highest_bid)
    bid_amount_ = state.highest_bid + 1;
  if (state.stage != last_game_stage_) {
    last_game_stage_ = state.stage;
    action_sel_ = 0; // button list changes with the phase
  }
}

void TuiApp::on_server_closed() {
  log_error("Server closed the connection.");
}

void TuiApp::setup_windows() {
  destroy_windows();
  clear();
  // header / body / input / hint. The body is split into a left pane
  // (lobby buttons, or room/game status) and a right pane (lobby room
  // list, or the fixed chat window in a room/game).
  int body_h = stage_ == ClientStage::LOBBY ? LINES - 3 : LINES - 2;
  if (body_h < 1)
    body_h = 1;
  int left_w;
  if (stage_ == ClientStage::LOBBY)
    left_w = std::min(38, std::max(24, COLS / 2));
  else
    left_w = std::max(36, COLS * 3 / 5);
  if (left_w > COLS - 24)
    left_w = std::max(10, COLS - 24);
  int right_w = COLS - left_w - 1; // 1 column separator
  if (right_w < 1)
    right_w = 1;

  header_ = newwin(1, COLS, 0, 0);
  main_ = newwin(body_h, left_w, 1, 0);
  side_ = newwin(body_h, right_w, 1, left_w + 1);
  input_win_ = newwin(1, COLS, 1 + body_h, 0);
  hint_ = newwin(1, COLS, 2 + body_h, 0);
  keypad(input_win_, TRUE);
  nodelay(input_win_, TRUE);
  curs_set(wizard_active_ || text_entry_ != TextEntry::NONE ||
                   (stage_ != ClientStage::LOBBY &&
                    game_focus_ == GameFocus::CHAT)
               ? 1
               : 0);
}

void TuiApp::destroy_windows() {
  if (header_) {
    delwin(header_);
    header_ = nullptr;
  }
  if (main_) {
    delwin(main_);
    main_ = nullptr;
  }
  if (side_) {
    delwin(side_);
    side_ = nullptr;
  }
  if (input_win_) {
    delwin(input_win_);
    input_win_ = nullptr;
  }
  if (hint_) {
    delwin(hint_);
    hint_ = nullptr;
  }
}

void TuiApp::draw_all() {
  if (!header_)
    return;
  draw_header();
  draw_main();
  if (stage_ == ClientStage::LOBBY)
    draw_side_lobby();
  else
    draw_chat();
  draw_input();
  draw_hint();
  // Vertical separator between the left and right panes.
  int sep_x = getbegx(side_) - 1;
  if (sep_x >= 0 && sep_x < COLS)
    mvwvline(stdscr, 1, sep_x, '|', getmaxy(main_));
  wnoutrefresh(stdscr);
  wnoutrefresh(header_);
  wnoutrefresh(main_);
  wnoutrefresh(side_);
  wnoutrefresh(hint_);
  wnoutrefresh(input_win_);
  if (stage_ != ClientStage::LOBBY && game_focus_ == GameFocus::CHAT)
    wnoutrefresh(side_); // last: cursor in the chat input
  doupdate();
}

void TuiApp::draw_header() {
  werase(header_);
  if (colors_)
    wattron(header_, COLOR_PAIR(COLOR_HEADER) | A_BOLD);
  else
    wattron(header_, A_REVERSE);
  std::string line = " For Sale  ";
  line += stage_name(stage_);
  line += " | ";
  line += config_.name;
  if (stage_ != ClientStage::LOBBY) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), " | Room #%u", room_id_);
    line += buf;
  }
  int width = getmaxx(header_);
  if (static_cast<int>(line.size()) < width)
    line += std::string(width - line.size(), ' ');
  else
    line.resize(width);
  waddnstr(header_, line.c_str(), width);
  if (colors_)
    wattroff(header_, COLOR_PAIR(COLOR_HEADER) | A_BOLD);
  else
    wattroff(header_, A_REVERSE);
}

void TuiApp::draw_main() {
  werase(main_);
  if (stage_ == ClientStage::LOBBY)
    draw_main_lobby();
  else if (stage_ == ClientStage::ROOM)
    draw_main_room();
  else
    draw_main_game();
}

std::vector<std::string> TuiApp::lobby_button_labels() const {
  char buf[128];
  std::vector<std::string> labels;
  std::snprintf(buf, sizeof(buf), "Refresh Rooms  (page %ld)", lobby_page_);
  labels.push_back(buf);
  std::snprintf(buf, sizeof(buf), "Create Room  (setting %ld)", lobby_profile_);
  labels.push_back(buf);
  labels.push_back("Join Selected Room");
  labels.push_back("Join by Room ID (private)");
  labels.push_back(config_.rejoin_token.empty()
                       ? "Rejoin Game"
                       : "Rejoin Game  (token " + config_.rejoin_token + ")");
  labels.push_back("Player Name: " + config_.name);
  std::snprintf(buf, sizeof(buf), "Room Settings  (setting %ld)",
                lobby_profile_);
  labels.push_back(buf);
  labels.push_back("Quit");
  return labels;
}

void TuiApp::draw_main_lobby() {
  int y = 0;
  put_line(main_, y++, "Lobby", colors_ ? COLOR_TURN : 0);
  ++y;
  auto labels = lobby_button_labels();
  for (int i = 0; i < static_cast<int>(labels.size()); ++i) {
    bool selected =
        lobby_pane_ == LobbyPane::BUTTONS && i == lobby_button_;
    std::string line = selected ? " > [ " : "   [ ";
    line += labels[i];
    line += " ]";
    if (selected)
      wattron(main_, A_REVERSE | A_BOLD);
    put_line(main_, y, line, 0);
    if (selected)
      wattroff(main_, A_REVERSE | A_BOLD);
    ++y;
  }
  ++y;
  put_line(main_, y++, "Up/Down: select", colors_ ? COLOR_HINT : 0);
  put_line(main_, y++, "Tab: buttons / rooms", colors_ ? COLOR_HINT : 0);
  put_line(main_, y++, "Left/Right: page / setting no.", colors_ ? COLOR_HINT : 0);
  put_line(main_, y++, "Enter: activate", colors_ ? COLOR_HINT : 0);
}

void TuiApp::draw_side_lobby() {
  werase(side_);
  int height = getmaxy(side_);
  int y = 0;
    {
    char title[64];
    std::snprintf(title, sizeof(title), "Rooms (page %ld)", lobby_page_);
    put_line(side_, y++, title, colors_ ? COLOR_TURN : 0);
  }
  put_line(side_, y++, " ID   Players  Capacity  Rounds", 0);
  if (rooms_.empty()) {
    put_line(side_, y++, " (none - Refresh Rooms)", 0);
  } else {
    for (int i = 0; i < static_cast<int>(rooms_.size()) && y < height - 8;
         ++i) {
      const auto &room = rooms_[i];
      char buf[128];
      std::snprintf(buf, sizeof(buf), " %-4u %-8u %u-%u       %u",
                    ntohs(room.room_id),
                    static_cast<unsigned>(room.cur_users),
                    static_cast<unsigned>(room.min_users),
                    static_cast<unsigned>(room.max_users),
                    static_cast<unsigned>(room.rounds));
      bool selected = lobby_pane_ == LobbyPane::ROOMS && i == lobby_room_;
      if (selected)
        wattron(side_, A_REVERSE | A_BOLD);
      put_line(side_, y, std::string(selected ? ">" : " ") + buf, 0);
      if (selected)
        wattroff(side_, A_REVERSE | A_BOLD);
      ++y;
    }
  }
  ++y;
  if (lobby_profile_ >= 1) {
    bool exists =
        lobby_profile_ <= static_cast<long>(config_.settings.size());
    RoomConfig fallback;
    const auto &setting =
        exists ? config_.settings[lobby_profile_ - 1] : fallback;
    char buf[256];
    std::snprintf(buf, sizeof(buf), "Setting %ld:%s", lobby_profile_,
                  exists ? "" : " (default, not saved yet)");
    put_line(side_, y++, buf, 0);
    std::snprintf(buf, sizeof(buf),
                  " users=%u-%u rounds=%u bid_diff=%d money=%u private=%s",
                  static_cast<unsigned>(setting.min_users),
                  static_cast<unsigned>(setting.max_users),
                  static_cast<unsigned>(setting.rounds),
                  static_cast<int>(setting.bid_diff),
                  static_cast<unsigned>(setting.money),
                  setting.is_private ? "yes" : "no");
    put_line(side_, y++, buf, 0);
  }
  ++y;
  put_line(side_, y++, "Messages", colors_ ? COLOR_TURN : 0);
  draw_log_into(side_, y, height - y);
}

void TuiApp::draw_log_into(WINDOW *win, int top, int height) {
  if (height <= 0)
    return;
  int width = getmaxx(win);
  std::size_t total = log_.size();
  std::size_t start =
      total > static_cast<std::size_t>(height) ? total - height : 0;
  int y = top;
  for (std::size_t i = start; i < total && y < top + height; ++i, ++y) {
    int pair = colors_ ? log_[i].color_pair : 0;
    if (pair != 0)
      wattron(win, COLOR_PAIR(pair));
    mvwaddnstr(win, y, 0, log_[i].text.c_str(), width);
    if (pair != 0)
      wattroff(win, COLOR_PAIR(pair));
  }
}

void TuiApp::draw_chat() {
  werase(side_);
  int height = getmaxy(side_);
  int width = getmaxx(side_);
  put_line(side_, 0, "Chat", colors_ ? COLOR_TURN : 0);
  if (height <= 1 || width <= 2)
    return;
  // Wrap chat lines to the pane width and show the tail.
  struct Wrapped {
    std::string text;
    int color_pair;
  };
  std::vector<Wrapped> wrapped;
  const std::size_t wrap_w = static_cast<std::size_t>(width - 1);
  for (const auto &line : chat_log_) {
    std::string rest = line.text;
    if (rest.empty()) {
      wrapped.push_back({"", line.color_pair});
      continue;
    }
    while (rest.size() > wrap_w) {
      std::size_t cut = rest.rfind(' ', wrap_w);
      if (cut == std::string::npos || cut == 0)
        cut = wrap_w;
      wrapped.push_back({rest.substr(0, cut), line.color_pair});
      rest.erase(0, cut);
      while (!rest.empty() && rest[0] == ' ')
        rest.erase(0, 1);
    }
    wrapped.push_back({rest, line.color_pair});
  }
  int avail = height - 3; // title + separator + chat input row
  if (avail < 0)
    avail = 0;
  std::size_t start = wrapped.size() > static_cast<std::size_t>(avail)
                          ? wrapped.size() - avail
                          : 0;
  int y = 1;
  for (std::size_t i = start; i < wrapped.size() && y < 1 + avail;
       ++i, ++y) {
    int pair = colors_ ? wrapped[i].color_pair : 0;
    if (pair != 0)
      wattron(side_, COLOR_PAIR(pair));
    mvwaddnstr(side_, y, 0, wrapped[i].text.c_str(), width);
    if (pair != 0)
      wattroff(side_, COLOR_PAIR(pair));
  }
  // Chat input directly under the messages.
  int input_y = height - 1;
  if (input_y > 1) {
    mvwhline(side_, input_y - 1, 0, '-', width);
    bool focused = game_focus_ == GameFocus::CHAT;
    std::string prompt = focused ? "chat> " : "[Tab] chat> ";
    if (focused)
      wattron(side_, A_BOLD);
    else if (colors_)
      wattron(side_, COLOR_PAIR(COLOR_HINT));
    mvwaddnstr(side_, input_y, 0, prompt.c_str(), width);
    int text_w = width - static_cast<int>(prompt.size());
    if (text_w > 0) {
      std::size_t offset = 0;
      if (cursor_ >= static_cast<std::size_t>(text_w))
        offset = cursor_ - text_w + 1;
      if (offset > input_.size())
        offset = input_.size();
      mvwaddnstr(side_, input_y, static_cast<int>(prompt.size()),
                 input_.c_str() + offset, text_w);
      wmove(side_, input_y,
            static_cast<int>(prompt.size() + (cursor_ - offset)));
    }
    if (focused)
      wattroff(side_, A_BOLD);
    else if (colors_)
      wattroff(side_, COLOR_PAIR(COLOR_HINT));
  }
}

void TuiApp::draw_main_room() {
  int y = 0;
  char buf[256];
  std::snprintf(buf, sizeof(buf), "Room #%u", room_rule_id_);
  put_line(main_, y++, buf, colors_ ? COLOR_TURN : 0);
  if (has_room_rule_) {
    const auto &rule = room_rule_;
    std::snprintf(buf, sizeof(buf), "Users: %u-%u",
                  static_cast<unsigned>(rule.min_users),
                  static_cast<unsigned>(rule.max_users));
    put_line(main_, y++, buf, 0);
    std::snprintf(buf, sizeof(buf), "Private: %s",
                  rule.is_private ? "yes" : "no");
    put_line(main_, y++, buf, 0);
    std::snprintf(buf, sizeof(buf), "Rounds: %u",
                  static_cast<unsigned>(rule.rounds));
    put_line(main_, y++, buf, 0);
    std::snprintf(buf, sizeof(buf), "Starting money: %u",
                  static_cast<unsigned>(rule.money));
    put_line(main_, y++, buf, 0);
    std::snprintf(buf, sizeof(buf), "Bid target diff: %d",
                  static_cast<int>(rule.bid_target_amount_diff));
    put_line(main_, y++, buf, 0);
  } else {
    put_line(main_, y++, "(waiting for room info...)", 0);
  }
  ++y;
  put_line(main_, y++, "Ready status:", colors_ ? COLOR_TURN : 0);
  if (ready_count_ >= 0) {
    std::snprintf(buf, sizeof(buf), " %d/%d players ready", ready_count_,
                  ready_total_);
    put_line(main_, y++, buf,
             (ready_count_ == ready_total_ && ready_total_ > 0)
                 ? (colors_ ? COLOR_YOU : 0)
                 : 0);
  } else {
    put_line(main_, y++, " (waiting...)", 0);
  }
  ++y;
  if (has_room_rule_ && room_rule_.is_private) {
    char invite[128];
    std::snprintf(invite, sizeof(invite),
                  "Private room: share Room #%u + password to invite.",
                  room_rule_id_);
    put_line(main_, y++, invite, colors_ ? COLOR_TURN : 0);
    put_line(main_, y++, "Others join via 'Join by Room ID'.", 0);
    ++y;
  }
  draw_game_buttons(y);
}

void TuiApp::draw_main_game() {
  int y = 0;
  if (!game_state_.valid) {
    put_line(main_, y++, "(waiting for game state...)", 0);
    return;
  }
  const auto &st = game_state_.state;
  char buf[512];
  std::snprintf(buf, sizeof(buf), "Phase: %s   Round %u/%u",
                game_stage_name(st.stage),
                static_cast<unsigned>(st.cur_round),
                static_cast<unsigned>(st.total_rounds));
  put_line(main_, y++, buf, colors_ ? COLOR_TURN : 0);

  std::string cards = st.stage == GameStage::BID_CHECK ? "Checks:" : "Table:";
  const uint8_t card_limit =
      std::min<uint8_t>(st.table_count, MAX_TABLE_CARDS);
  if (card_limit == 0) {
    cards += " (none)";
  } else {
    for (uint8_t i = 0; i < card_limit; ++i) {
      cards += " ";
      cards += std::to_string(st.table_cards[i]);
    }
  }
  put_line(main_, y++, cards, colors_ ? COLOR_CARDS : 0);

  if (st.stage == GameStage::BID_PROPERTY) {
    std::snprintf(buf, sizeof(buf), "Highest bid: %u",
                  static_cast<unsigned>(st.highest_bid));
    std::string line = buf;
    if (st.waiting_user < st.cur_users &&
        st.waiting_user < MAX_GAME_PLAYERS) {
      line += " | Turn: ";
      line += player_name(st.players[st.waiting_user]);
      if (st.waiting_user == st.your_index)
        line += " (you)";
    }
    put_line(main_, y++, line, colors_ ? COLOR_TURN : 0);
  } else if (st.stage == GameStage::BID_CHECK) {
    put_line(main_, y++, "Choose a property to sell, or pass.", 0);
  }
  ++y;

  put_line(main_, y++, "Players (money / bid / status / properties):",
           colors_ ? COLOR_TURN : 0);
  const uint8_t player_limit =
      std::min<uint8_t>(st.cur_users, MAX_GAME_PLAYERS);
  for (uint8_t i = 0; i < player_limit; ++i) {
    const auto &p = st.players[i];
    std::string name = player_name(p);
    const char *turn_tag =
        (st.stage == GameStage::BID_PROPERTY && i == st.waiting_user) ? "*"
                                                                      : " ";
    std::string status;
    if (p.state_flags & PLAYER_FLAG_DISCONNECTED)
      status += " [dc]";
    if (p.state_flags & PLAYER_FLAG_DONE)
      status += st.stage == GameStage::BID_CHECK ? " [submitted]"
                                                 : " [passed]";
    std::snprintf(buf, sizeof(buf), " %s[%u] %s%s: money=%u bid=%u%s",
                  turn_tag, static_cast<unsigned>(i), name.c_str(),
                  (i == st.your_index) ? " (you)" : "",
                  static_cast<unsigned>(p.money),
                  static_cast<unsigned>(p.current_bid), status.c_str());
    int color = 0;
    if (i == st.your_index)
      color = colors_ ? COLOR_YOU : 0;
    else if (i == st.waiting_user && st.stage == GameStage::BID_PROPERTY)
      color = colors_ ? COLOR_TURN : 0;
    put_line(main_, y++, buf, color);

    // Property ownership: yours from the game state, other players'
    // tracked from server result messages.
    std::string props = "     properties:";
    bool any_prop = false;
    if (i == st.your_index) {
      for (int card = 0; card < 256; ++card) {
        if (has_property(st.your_properties, static_cast<uint8_t>(card))) {
          props += " ";
          props += std::to_string(card);
          any_prop = true;
        }
      }
    } else {
      auto it = owned_properties_.find(name);
      if (it != owned_properties_.end()) {
        for (int card : it->second) {
          props += " ";
          props += std::to_string(card);
          any_prop = true;
        }
      }
    }
    if (!any_prop)
      props += " (none)";
    put_line(main_, y++, props, colors_ ? COLOR_CARDS : 0);
  }
  ++y;
  draw_game_buttons(y);
}

void TuiApp::draw_input() {
  werase(input_win_);
  if (stage_ != ClientStage::LOBBY && !wizard_active_)
    return; // room/game: buttons + chat input in the right pane
  std::string prompt = input_prompt();
  int width = getmaxx(input_win_);
  std::size_t text_w =
      width > static_cast<int>(prompt.size())
          ? static_cast<std::size_t>(width - prompt.size())
          : 0;
  std::size_t offset = 0;
  if (text_w > 0 && cursor_ >= text_w)
    offset = cursor_ - text_w + 1;
  if (offset > input_.size())
    offset = input_.size();
  waddstr(input_win_, prompt.c_str());
  if (text_w > 0)
    waddnstr(input_win_, input_.c_str() + offset, text_w);
  wmove(input_win_, 0,
        static_cast<int>(prompt.size() + (cursor_ - offset)));
}

void TuiApp::draw_hint() {
  werase(hint_);
  std::string hint;
  if (wizard_active_) {
    hint = "Enter: confirm (empty keeps current)   Esc: cancel";
  } else if (text_entry_ != TextEntry::NONE) {
    hint = "Enter: confirm   Esc: cancel";
  } else if (stage_ == ClientStage::LOBBY) {
    hint = "Up/Down: select   Tab: buttons/rooms   Left/Right: setting   "
           "Enter: activate";
  } else if (game_focus_ == GameFocus::CHAT) {
    hint = "Chat: type + Enter to send   Tab/Esc: back to buttons";
  } else {
    hint = "Up/Down: select action   Left/Right: bid amount   Enter: "
           "activate   Tab: chat";
  }
  if (wizard_active_ || text_entry_ != TextEntry::NONE)
    hint += "   (Up/Down: history, Ctrl-C: quit)";
  int width = getmaxx(hint_);
  if (static_cast<int>(hint.size()) > width - 1)
    hint.resize(width - 1);
  if (colors_)
    wattron(hint_, COLOR_PAIR(COLOR_HINT));
  waddstr(hint_, hint.c_str());
  if (colors_)
    wattroff(hint_, COLOR_PAIR(COLOR_HINT));
}

void TuiApp::log(std::string text, int color_pair) {
  // Local feedback goes to the lobby message area, or to the chat
  // window once in a room/game so it stays visible there.
  if (stage_ == ClientStage::LOBBY) {
    log_.push_back(LogLine{std::move(text), color_pair});
    while (log_.size() > kMaxLogLines)
      log_.pop_front();
  } else {
    log_chat(std::move(text), color_pair);
  }
}

void TuiApp::log_chat(std::string text, int color_pair) {
  chat_log_.push_back(LogLine{text, color_pair});
  while (chat_log_.size() > kMaxLogLines)
    chat_log_.pop_front();
  // Also keep it in the lobby message history, so final results are
  // still visible after the game returns to the lobby.
  log_.push_back(LogLine{std::move(text), color_pair});
  while (log_.size() > kMaxLogLines)
    log_.pop_front();
}

void TuiApp::handle_key(int ch) {
  if (stage_ == ClientStage::LOBBY && !wizard_active_ &&
      text_entry_ == TextEntry::NONE && handle_lobby_key(ch))
    return;
  if (stage_ != ClientStage::LOBBY && !wizard_active_ &&
      handle_game_key(ch))
    return;
  switch (ch) {
  case KEY_RESIZE:
    setup_windows();
    break;
  case '\n':
  case '\r':
  case KEY_ENTER:
    submit_input();
    break;
  case KEY_BACKSPACE:
  case 127:
  case 8:
    if (cursor_ > 0) {
      input_.erase(cursor_ - 1, 1);
      --cursor_;
    }
    break;
  case KEY_DC:
    if (cursor_ < input_.size())
      input_.erase(cursor_, 1);
    break;
  case KEY_LEFT:
    if (cursor_ > 0)
      --cursor_;
    break;
  case KEY_RIGHT:
    if (cursor_ < input_.size())
      ++cursor_;
    break;
  case KEY_HOME:
    cursor_ = 0;
    break;
  case KEY_END:
    cursor_ = input_.size();
    break;
  case KEY_UP:
    if (!history_.empty()) {
      if (history_pos_ == -1) {
        history_saved_ = input_;
        history_pos_ = static_cast<int>(history_.size()) - 1;
      } else if (history_pos_ > 0) {
        --history_pos_;
      }
      input_ = history_[history_pos_];
      cursor_ = input_.size();
    }
    break;
  case KEY_DOWN:
    if (history_pos_ != -1) {
      if (history_pos_ < static_cast<int>(history_.size()) - 1) {
        ++history_pos_;
        input_ = history_[history_pos_];
      } else {
        history_pos_ = -1;
        input_ = history_saved_;
      }
      cursor_ = input_.size();
    }
    break;
  case 21: // Ctrl-U: clear line
    input_.clear();
    cursor_ = 0;
    break;
  case 23: // Ctrl-W: delete word before cursor
    if (cursor_ > 0) {
      std::size_t end = cursor_;
      std::size_t start = end;
      while (start > 0 && input_[start - 1] == ' ')
        --start;
      while (start > 0 && input_[start - 1] != ' ')
        --start;
      input_.erase(start, end - start);
      cursor_ = start;
    }
    break;
  case 27: // Esc
    if (wizard_active_) {
      cancel_wizard();
    } else if (text_entry_ != TextEntry::NONE) {
      text_entry_ = TextEntry::NONE;
      input_.clear();
      cursor_ = 0;
      setup_windows();
    }
    break;
  case 3: // Ctrl-C
    if (wizard_active_) {
      cancel_wizard();
    } else if (text_entry_ != TextEntry::NONE) {
      text_entry_ = TextEntry::NONE;
      input_.clear();
      cursor_ = 0;
      setup_windows();
    } else {
      RawPacket packet{};
      packet.cmd = CmdType::EXIT;
      send_packet(fd_, &packet);
      clean_quit_ = true;
      running_ = false;
    }
    break;
  default:
    if (ch >= 32 && ch < 127) {
      input_.insert(cursor_, 1, static_cast<char>(ch));
      ++cursor_;
    }
    break;
  }
}

std::vector<TuiApp::GameButton> TuiApp::game_buttons() const {
  std::vector<GameButton> buttons;
  char buf[128];
  if (stage_ == ClientStage::ROOM) {
    buttons.push_back({ready_sent_ ? "Ready (sent)" : "Ready",
                       GameAction::READY, 0, !ready_sent_});
  } else if (stage_ == ClientStage::GAME && game_state_.valid) {
    const auto &st = game_state_.state;
    bool you = st.your_index < st.cur_users;
    bool done = you && (st.players[st.your_index].state_flags &
                        PLAYER_FLAG_DONE);
    if (st.stage == GameStage::BID_PROPERTY) {
      bool your_turn = you && st.waiting_user == st.your_index && !done;
      int money = you ? static_cast<int>(st.players[st.your_index].money)
                      : 0;
      int amount = std::max(1, std::min(bid_amount_, std::max(money, 1)));
      std::snprintf(buf, sizeof(buf), "Bid %d  (Left/Right adjusts)",
                    amount);
      buttons.push_back({buf, GameAction::BID, amount, your_turn});
      buttons.push_back({"Pass", GameAction::PASS, 0, your_turn});
      if (!your_turn)
        buttons.push_back(
            {done ? "(passed - waiting)" : "(waiting for your turn)",
             GameAction::HELP, 0, false});
    } else if (st.stage == GameStage::BID_CHECK) {
      if (done) {
        buttons.push_back(
            {"(submitted - waiting)", GameAction::HELP, 0, false});
      } else {
        for (int card = 0; card < 256; ++card) {
          if (has_property(st.your_properties,
                           static_cast<uint8_t>(card))) {
            std::snprintf(buf, sizeof(buf), "Sell property %d", card);
            buttons.push_back({buf, GameAction::SELL, card, true});
          }
        }
        buttons.push_back({"Pass (keep properties)", GameAction::PASS, 0,
                           true});
      }
    }
  }
  buttons.push_back({"Help", GameAction::HELP, 0, true});
  buttons.push_back({"Leave Room", GameAction::LEAVE, 0, true});
  return buttons;
}

void TuiApp::draw_game_buttons(int y) {
  auto buttons = game_buttons();
  if (action_sel_ >= static_cast<int>(buttons.size()))
    action_sel_ = static_cast<int>(buttons.size()) - 1;
  if (action_sel_ < 0)
    action_sel_ = 0;
  put_line(main_, y++, "Actions:", colors_ ? COLOR_TURN : 0);
  for (int i = 0; i < static_cast<int>(buttons.size()); ++i) {
    bool selected =
        game_focus_ == GameFocus::ACTIONS && i == action_sel_;
    std::string line = selected ? " > [ " : "   [ ";
    line += buttons[i].label;
    line += " ]";
    if (selected)
      wattron(main_, A_REVERSE | A_BOLD);
    else if (!buttons[i].enabled && colors_)
      wattron(main_, COLOR_PAIR(COLOR_HINT));
    put_line(main_, y, line, 0);
    if (selected)
      wattroff(main_, A_REVERSE | A_BOLD);
    else if (!buttons[i].enabled && colors_)
      wattroff(main_, COLOR_PAIR(COLOR_HINT));
    ++y;
  }
}

void TuiApp::activate_game_button(const GameButton &button) {
  if (!button.enabled) {
    log_error("That action is not available right now.");
    return;
  }
  switch (button.action) {
  case GameAction::READY: {
    RawPacket packet{};
    packet.cmd = CmdType::ROOM_READY;
    send_packet(fd_, &packet);
    ready_sent_ = true;
    break;
  }
  case GameAction::BID:
    cmd_bid(std::to_string(button.value));
    break;
  case GameAction::PASS: {
    std::string error;
    if (can_submit_pass(game_state_, error)) {
      BidMsg packet = make_pass_packet(game_state_);
      send_packet(fd_, &packet);
    } else {
      log_error(error);
    }
    break;
  }
  case GameAction::SELL:
    cmd_sell(std::to_string(button.value));
    break;
  case GameAction::HELP:
    print_help();
    break;
  case GameAction::LEAVE: {
    RawPacket packet{};
    packet.cmd = CmdType::LEAVE_ROOM;
    if (send_packet(fd_, &packet))
      log("Leaving room...");
    else
      log_error("Failed to send leave request.");
    break;
  }
  }
}

bool TuiApp::handle_game_key(int ch) {
  if (ch == '\t' || ch == KEY_BTAB) {
    game_focus_ = game_focus_ == GameFocus::ACTIONS ? GameFocus::CHAT
                                                    : GameFocus::ACTIONS;
    setup_windows(); // cursor visibility follows focus
    return true;
  }
  if (game_focus_ == GameFocus::CHAT) {
    if (ch == 27) { // Esc back to buttons
      game_focus_ = GameFocus::ACTIONS;
      setup_windows();
      return true;
    }
    return false; // typing goes to the shared line editor
  }
  // Button mode.
  auto buttons = game_buttons();
  switch (ch) {
  case KEY_UP:
  case 'k':
    action_sel_ = (action_sel_ + static_cast<int>(buttons.size()) - 1) %
                  static_cast<int>(buttons.size());
    return true;
  case KEY_DOWN:
  case 'j':
    action_sel_ = (action_sel_ + 1) % static_cast<int>(buttons.size());
    return true;
  case KEY_LEFT:
  case 'h':
  case KEY_RIGHT:
  case 'l': {
    int delta = (ch == KEY_LEFT || ch == 'h') ? -1 : 1;
    if (action_sel_ < static_cast<int>(buttons.size()) &&
        buttons[action_sel_].action == GameAction::BID) {
      int money = 127;
      if (game_state_.valid &&
          game_state_.state.your_index < game_state_.state.cur_users)
        money = static_cast<int>(
            game_state_.state.players[game_state_.state.your_index].money);
      bid_amount_ = std::max(1, std::min(bid_amount_ + delta,
                                         std::max(money, 1)));
    } else {
      action_sel_ =
          (action_sel_ + delta + static_cast<int>(buttons.size())) %
          static_cast<int>(buttons.size());
    }
    return true;
  }
  case '\n':
  case '\r':
  case KEY_ENTER:
  case ' ':
    if (action_sel_ < static_cast<int>(buttons.size()))
      activate_game_button(buttons[action_sel_]);
    return true;
  case KEY_MOUSE: {
    MEVENT event;
    if (getmouse(&event) != OK || !(event.bstate & BUTTON1_CLICKED))
      return true;
    if (event.x > getmaxx(main_)) {
      // Click in the chat pane focuses the chat input.
      game_focus_ = GameFocus::CHAT;
      setup_windows();
    }
    return true;
  }
  default:
    return true; // no typed commands in a room/game anymore
  }
}

bool TuiApp::handle_lobby_key(int ch) {
  auto cycle_profile = [this](long delta) {
    // Allow selecting settings that do not exist yet (at least up to
    // 8); Room Settings creates them, Create Room uses defaults.
    long count = std::max<long>(8, config_.settings.size());
    lobby_profile_ += delta;
    if (lobby_profile_ < 1)
      lobby_profile_ = count;
    if (lobby_profile_ > count)
      lobby_profile_ = 1;
  };
  switch (ch) {
  case KEY_UP:
  case 'k':
    if (lobby_pane_ == LobbyPane::BUTTONS) {
      lobby_button_ =
          (lobby_button_ + kLobbyButtonCount - 1) % kLobbyButtonCount;
    } else if (lobby_room_ > 0) {
      --lobby_room_;
    }
    return true;
  case KEY_DOWN:
  case 'j':
    if (lobby_pane_ == LobbyPane::BUTTONS) {
      lobby_button_ = (lobby_button_ + 1) % kLobbyButtonCount;
    } else if (lobby_room_ + 1 < static_cast<int>(rooms_.size())) {
      ++lobby_room_;
    }
    return true;
  case '\t':
  case KEY_BTAB:
    lobby_pane_ = lobby_pane_ == LobbyPane::BUTTONS ? LobbyPane::ROOMS
                                                    : LobbyPane::BUTTONS;
    return true;
  case KEY_LEFT:
  case 'h':
    if (lobby_pane_ == LobbyPane::ROOMS)
      lobby_pane_ = LobbyPane::BUTTONS;
    else if (lobby_button_ == 0) {
      if (lobby_page_ > 1)
        --lobby_page_;
    } else
      cycle_profile(-1);
    return true;
  case KEY_RIGHT:
  case 'l':
    if (lobby_pane_ == LobbyPane::BUTTONS && lobby_button_ == 0)
      ++lobby_page_; // no upper bound: empty page just lists nothing
    else if (lobby_pane_ == LobbyPane::BUTTONS &&
             (lobby_button_ == 1 || lobby_button_ == 6))
      cycle_profile(1);
    else
      lobby_pane_ = LobbyPane::ROOMS;
    return true;
  case '\n':
  case '\r':
  case KEY_ENTER:
  case ' ':
    if (lobby_pane_ == LobbyPane::ROOMS) {
      if (!rooms_.empty()) {
        pending_join_id_ = -1;
        start_text_entry(TextEntry::PASSWORD, "");
      }
    } else {
      activate_lobby_button();
    }
    return true;
  case 'q':
  case 3: { // Ctrl-C
    RawPacket packet{};
    packet.cmd = CmdType::EXIT;
    send_packet(fd_, &packet);
    clean_quit_ = true;
    running_ = false;
    return true;
  }
  case KEY_MOUSE: {
    MEVENT event;
    if (getmouse(&event) != OK || !(event.bstate & BUTTON1_CLICKED))
      return true;
    int body_y = event.y - 1; // header is row 0
    int left_w = getmaxx(main_);
    if (event.x < left_w) {
      int button = body_y - 2; // title + blank line above the buttons
      if (button >= 0 && button < kLobbyButtonCount) {
        lobby_pane_ = LobbyPane::BUTTONS;
        if (lobby_button_ == button)
          activate_lobby_button();
        else
          lobby_button_ = button;
      }
    } else {
      int room = body_y - 2; // title + column header above the rooms
      if (room >= 0 && room < static_cast<int>(rooms_.size())) {
        if (lobby_pane_ == LobbyPane::ROOMS && lobby_room_ == room) {
          pending_join_id_ = -1;
          start_text_entry(TextEntry::PASSWORD, "");
        }
        else {
          lobby_pane_ = LobbyPane::ROOMS;
          lobby_room_ = room;
        }
      }
    }
    return true;
  }
  default:
    // Pure button mode: typed characters do nothing in the lobby.
    return true;
  }
}

void TuiApp::start_text_entry(TextEntry entry, const std::string &initial) {
  text_entry_ = entry;
  input_ = initial;
  cursor_ = input_.size();
  setup_windows(); // shows the cursor for typing
}

void TuiApp::join_selected_room(const std::string &password) {
  if (rooms_.empty() || lobby_room_ >= static_cast<int>(rooms_.size())) {
    log_error("No room selected. Refresh Rooms first.");
    return;
  }
  join_room_by_id(ntohs(rooms_[lobby_room_].room_id), password);
}

void TuiApp::join_room_by_id(uint16_t room_id, const std::string &password) {
  RoomMsg packet{};
  packet.cmd = CmdType::ENTER_ROOM;
  packet.room_id = htons(room_id);
  std::string effective =
      password.empty() ? config_.settings.front().password : password;
  std::snprintf(packet.password, sizeof(packet.password), "%s",
                effective.c_str());
  send_packet(fd_, &packet);
  send_login(fd_, config_);
}

void TuiApp::activate_lobby_button() {
  switch (lobby_button_) {
  case 0: // Refresh Rooms (page chosen with Left/Right)
    send_list_room(fd_, static_cast<uint32_t>(lobby_page_));
    break;
  case 1: // Create Room
    cmd_create(std::to_string(lobby_profile_));
    break;
  case 2: // Join Selected Room
    if (rooms_.empty())
      log_error("No rooms. Refresh Rooms first.");
    else {
      pending_join_id_ = -1;
      start_text_entry(TextEntry::PASSWORD, "");
    }
    break;
  case 3: // Join by Room ID (private rooms are not listed)
    start_text_entry(TextEntry::ROOM_ID, "");
    break;
  case 4: // Rejoin Game: prefill the saved token, but let the user
          // edit/replace it (e.g. a token from another client, or a
          // stale one left over from a finished game).
    start_text_entry(TextEntry::TOKEN, config_.rejoin_token);
    break;
  case 5: // Player Name (separate from room settings)
    start_text_entry(TextEntry::NAME, config_.name);
    break;
  case 6: // Room Settings
    start_config_wizard(lobby_profile_);
    setup_windows();
    break;
  case 7: { // Quit
    RawPacket packet{};
    packet.cmd = CmdType::EXIT;
    send_packet(fd_, &packet);
    clean_quit_ = true;
    running_ = false;
    break;
  }
  }
}

void TuiApp::submit_input() {
  std::string line = input_;
  input_.clear();
  cursor_ = 0;
  history_pos_ = -1;
  if (wizard_active_) {
    wizard_submit(line);
    return;
  }
  if (text_entry_ != TextEntry::NONE) {
    TextEntry entry = text_entry_;
    text_entry_ = TextEntry::NONE;
    if (entry == TextEntry::NAME) {
      if (!line.empty()) {
        config_.name = line;
        if (save_config(config_, config_file_))
          log("Player name set to " + config_.name + ".");
        else
          log_error("Failed to save config.");
      }
    } else if (entry == TextEntry::ROOM_ID) {
      char *end = nullptr;
      long id = std::strtol(line.c_str(), &end, 10);
      if (end == line.c_str() || *end != '\0' || id < 0 || id > 65535) {
        log_error("Enter a room id (0-65535).");
      } else {
        pending_join_id_ = static_cast<int>(id);
        start_text_entry(TextEntry::PASSWORD, "");
        return;
      }
    } else if (entry == TextEntry::PASSWORD) {
      if (pending_join_id_ >= 0) {
        join_room_by_id(static_cast<uint16_t>(pending_join_id_), line);
        pending_join_id_ = -1;
      } else {
        join_selected_room(line);
      }
    } else if (entry == TextEntry::TOKEN) {
      if (line.empty()) {
        log_error("No token entered.");
      } else {
        log("Rejoining with token " + line + "...");
        send_rejoin(fd_, config_, line);
      }
    }
    setup_windows();
    return;
  }
  if (stage_ != ClientStage::LOBBY && game_focus_ == GameFocus::CHAT) {
    if (!line.empty())
      send_chat(fd_, line);
    return;
  }
  if (line.empty())
    return;
  history_.push_back(line);
  if (history_.size() > 100)
    history_.erase(history_.begin());
  execute_command(line);
}

void TuiApp::execute_command(const std::string &line) {
  std::size_t split = line.find_first_of(" \t");
  std::string command = line.substr(0, split);
  std::string argument =
      split == std::string::npos ? "" : line.substr(split + 1);

  if (command == "quit" || command == "exit") {
    RawPacket packet{};
    packet.cmd = CmdType::EXIT;
    send_packet(fd_, &packet);
    clean_quit_ = true;
    running_ = false;
  } else if (command == "list") {
    char *end = nullptr;
    long page = argument.empty() ? lobby_page_
                                 : std::strtol(argument.c_str(), &end, 10);
    if (!argument.empty() && (end == argument.c_str() || *end != '\0')) {
      log_error("Usage: list [page]");
    } else {
      if (page >= 1)
        lobby_page_ = page;
      send_list_room(fd_, static_cast<uint32_t>(page));
    }
  } else if (command == "join" || command == "enter") {
    cmd_join(argument);
  } else if (command == "create") {
    cmd_create(argument);
  } else if (command == "rejoin") {
    if (stage_ != ClientStage::LOBBY) {
      log_error("Rejoin is available only in the lobby.");
    } else {
      std::string token = argument.empty() ? config_.rejoin_token : argument;
      if (token.empty()) {
        log_error("No saved rejoin token. Usage: rejoin <token>");
      } else {
        log("Rejoining with token " + token + "...");
        send_rejoin(fd_, config_, token);
      }
    }
  } else if (command == "chat") {
    if (stage_ == ClientStage::LOBBY) {
      log_error("Chat is available only in a room.");
    } else if (argument.empty()) {
      log_error("Usage: chat <message>");
    } else {
      send_chat(fd_, argument);
    }
  } else if (command == "ready") {
    if (stage_ == ClientStage::LOBBY) {
      log_error("Ready is available only in a room.");
    } else {
      RawPacket packet{};
      packet.cmd = CmdType::ROOM_READY;
      send_packet(fd_, &packet);
    }
  } else if (command == "leave") {
    if (stage_ == ClientStage::LOBBY) {
      log_error("You are not in a room.");
    } else {
      RawPacket packet{};
      packet.cmd = CmdType::LEAVE_ROOM;
      if (send_packet(fd_, &packet))
        log("Leaving room...");
      else
        log_error("Failed to send leave request.");
    }
  } else if (command == "bid") {
    cmd_bid(argument);
  } else if (command == "pass") {
    if (stage_ != ClientStage::GAME) {
      log_error("Pass is available only during a game.");
    } else {
      std::string error;
      if (can_submit_pass(game_state_, error)) {
        BidMsg packet = make_pass_packet(game_state_);
        send_packet(fd_, &packet);
      } else {
        log_error(error);
      }
    }
  } else if (command == "sell") {
    cmd_sell(argument);
  } else if (command == "settings") {
    print_settings();
  } else if (command == "config") {
    char *end = nullptr;
    long profile =
        argument.empty() ? 1 : std::strtol(argument.c_str(), &end, 10);
    if ((!argument.empty() && (end == argument.c_str() || *end != '\0')) ||
        profile < 1 || profile > 32) {
      log_error("Usage: config [setting-number] (1-32)");
    } else {
      start_config_wizard(profile);
    }
  } else if (command == "help") {
    print_help();
  } else {
    log_error("Unknown command. Type 'help' for commands.");
  }
}

void TuiApp::cmd_join(const std::string &arg) {
  if (stage_ != ClientStage::LOBBY) {
    log_error("You must leave the room before joining another room.");
    return;
  }
  char *end = nullptr;
  unsigned long id = std::strtoul(arg.c_str(), &end, 10);
  if (end == arg.c_str() || id > 65535 ||
      (*end != '\0' && *end != ' ' && *end != '\t')) {
    log_error("Usage: join <room-id> [password]");
    return;
  }
  std::string password = config_.settings.front().password;
  while (*end == ' ' || *end == '\t')
    ++end;
  if (*end != '\0')
    password = end;
  RoomMsg packet{};
  packet.cmd = CmdType::ENTER_ROOM;
  packet.room_id = htons(static_cast<uint16_t>(id));
  std::snprintf(packet.password, sizeof(packet.password), "%s",
                password.c_str());
  send_packet(fd_, &packet);
  send_login(fd_, config_);
}

void TuiApp::cmd_create(const std::string &arg) {
  if (stage_ != ClientStage::LOBBY) {
    log_error("You must leave the room before creating one.");
    return;
  }
  char *end = nullptr;
  long profile_number =
      arg.empty() ? 1 : std::strtol(arg.c_str(), &end, 10);
  if ((!arg.empty() && (end == arg.c_str() || *end != '\0')) ||
      profile_number < 1 || profile_number > 32) {
    log_error("Usage: create <setting-number> (1-32)");
    return;
  }
  if (static_cast<std::size_t>(profile_number) > config_.settings.size()) {
    // First use of this setting: create it with defaults and save.
    config_.settings.resize(profile_number);
    save_config(config_, config_file_);
  }
  RoomMsg packet{};
  packet.cmd = CmdType::CREATE_ROOM;
  packet.room_set =
      make_room_setting(config_.settings[profile_number - 1]);
  toNetworkMsg(reinterpret_cast<RawPacket *>(&packet));
  if (send_packet(fd_, &packet)) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "Creating room using setting %ld.",
                  profile_number);
    log(buf);
    send_login(fd_, config_);
  } else {
    log_error("Failed to send create-room request.");
  }
}

void TuiApp::cmd_bid(const std::string &arg) {
  if (stage_ != ClientStage::GAME) {
    log_error("Bidding is available only during a game.");
    return;
  }
  char *end = nullptr;
  long money = std::strtol(arg.c_str(), &end, 10);
  while (*end == ' ')
    ++end;
  long property = 0;
  bool valid = (end != arg.c_str() && money > 0 && money <= 127);
  if (valid && *end != '\0') {
    char *property_end = nullptr;
    property = std::strtol(end, &property_end, 10);
    if (property_end == end || *property_end != '\0' || property < -128 ||
        property > 127)
      valid = false;
  }
  if (!valid) {
    log_error("Usage: bid <price> (1-127)");
    return;
  }
  std::string error;
  if (can_submit_bid(game_state_, money, error)) {
    BidMsg packet{};
    packet.cmd = CmdType::BID_PRICE;
    packet.money = static_cast<int8_t>(money);
    packet.property = static_cast<int8_t>(property);
    packet.bid_result = 0;
    send_packet(fd_, &packet);
  } else {
    log_error(error);
  }
}

void TuiApp::cmd_sell(const std::string &arg) {
  if (stage_ != ClientStage::GAME) {
    log_error("Selling is available only during a game.");
    return;
  }
  char *end = nullptr;
  long property = std::strtol(arg.c_str(), &end, 10);
  if (end == arg.c_str() || *end != '\0' || property < 0 || property > 127) {
    log_error("Usage: sell <property>");
    return;
  }
  std::string error;
  if (can_submit_sell(game_state_, property, error)) {
    BidMsg packet{};
    packet.cmd = CmdType::BID_PROPERTY;
    packet.money = 0;
    packet.property = static_cast<int8_t>(property);
    packet.bid_result = 0;
    send_packet(fd_, &packet);
  } else {
    log_error(error);
  }
}

void TuiApp::print_settings() {
  log("Saved room settings:");
  for (std::size_t i = 0; i < config_.settings.size(); ++i) {
    const auto &setting = config_.settings[i];
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "%zu: users=%u-%u rounds=%u bid_diff=%d money=%u "
                  "private=%s",
                  i + 1, static_cast<unsigned>(setting.min_users),
                  static_cast<unsigned>(setting.max_users),
                  static_cast<unsigned>(setting.rounds),
                  static_cast<int>(setting.bid_diff),
                  static_cast<unsigned>(setting.money),
                  setting.is_private ? "yes" : "no");
    log(buf);
  }
}

void TuiApp::print_help() {
  if (stage_ == ClientStage::LOBBY) {
    log("Lobby: Up/Down select, Tab switches buttons/rooms,");
    log("Left/Right changes the setting number, Enter activates.");
  } else {
    log("Up/Down select an action button, Enter activates it.");
    log("Left/Right adjusts the bid amount on the Bid button.");
    log("Tab switches to the chat input under the messages;");
    log("type and press Enter to send, Tab/Esc returns to buttons.");
  }
}

void TuiApp::start_config_wizard(long profile) {
  wizard_profile_ = profile;
  wizard_setting_ =
      static_cast<std::size_t>(profile) <= config_.settings.size()
          ? config_.settings[profile - 1]
          : RoomConfig{};
  wizard_step_ = WizardStep::MIN_USERS;
  wizard_active_ = true;
}

void TuiApp::cancel_wizard() {
  wizard_active_ = false;
  log("Config cancelled.");
  setup_windows();
}

std::string TuiApp::wizard_prompt() const {
  char buf[256];
  switch (wizard_step_) {
  case WizardStep::MIN_USERS:
    std::snprintf(buf, sizeof(buf), "Setting %ld minimum users [%u]: ",
                  wizard_profile_,
                  static_cast<unsigned>(wizard_setting_.min_users));
    return buf;
  case WizardStep::MAX_USERS:
    std::snprintf(buf, sizeof(buf), "Setting %ld maximum users [%u]: ",
                  wizard_profile_,
                  static_cast<unsigned>(wizard_setting_.max_users));
    return buf;
  case WizardStep::ROUNDS:
    std::snprintf(buf, sizeof(buf), "Rounds [%u]: ",
                  static_cast<unsigned>(wizard_setting_.rounds));
    return buf;
  case WizardStep::BID_DIFF:
    std::snprintf(buf, sizeof(buf), "Bid target diff [%d]: ",
                  static_cast<int>(wizard_setting_.bid_diff));
    return buf;
  case WizardStep::MONEY:
    std::snprintf(buf, sizeof(buf), "Starting money [%u]: ",
                  static_cast<unsigned>(wizard_setting_.money));
    return buf;
  case WizardStep::IS_PRIVATE:
    std::snprintf(buf, sizeof(buf), "Private room? (0/1) [%u]: ",
                  static_cast<unsigned>(wizard_setting_.is_private));
    return buf;
  case WizardStep::PASSWORD:
    std::snprintf(buf, sizeof(buf), "Room password [%s]: ",
                  wizard_setting_.password.c_str());
    return buf;
  case WizardStep::DONE:
    return "";
  }
  return "";
}

void TuiApp::wizard_submit(const std::string &value) {
  auto parse_byte = [&](const char *field, uint8_t &out) -> bool {
    if (value.empty())
      return true; // keep current value
    char *end = nullptr;
    long parsed = std::strtol(value.c_str(), &end, 10);
    if (end == value.c_str() || *end != '\0' || parsed < 0 || parsed > 255) {
      log_error(std::string("Expected a number 0-255 for ") + field +
                "; try again.");
      return false;
    }
    out = static_cast<uint8_t>(parsed);
    return true;
  };
  auto parse_sbyte = [&](const char *field, int8_t &out) -> bool {
    if (value.empty())
      return true; // keep current value
    char *end = nullptr;
    long parsed = std::strtol(value.c_str(), &end, 10);
    if (end == value.c_str() || *end != '\0' || parsed < -128 ||
        parsed > 127) {
      log_error(std::string("Expected a number -128-127 for ") + field +
                "; try again.");
      return false;
    }
    out = static_cast<int8_t>(parsed);
    return true;
  };

  switch (wizard_step_) {
  case WizardStep::MIN_USERS:
    if (!parse_byte("minimum users", wizard_setting_.min_users))
      return;
    wizard_step_ = WizardStep::MAX_USERS;
    break;
  case WizardStep::MAX_USERS:
    if (!parse_byte("maximum users", wizard_setting_.max_users))
      return;
    wizard_step_ = WizardStep::ROUNDS;
    break;
  case WizardStep::ROUNDS:
    if (!parse_byte("rounds", wizard_setting_.rounds))
      return;
    wizard_step_ = WizardStep::BID_DIFF;
    break;
  case WizardStep::BID_DIFF:
    if (!parse_sbyte("bid target diff", wizard_setting_.bid_diff))
      return;
    wizard_step_ = WizardStep::MONEY;
    break;
  case WizardStep::MONEY:
    if (!parse_byte("starting money", wizard_setting_.money))
      return;
    wizard_step_ = WizardStep::IS_PRIVATE;
    break;
  case WizardStep::IS_PRIVATE:
    if (!value.empty()) {
      if (value != "0" && value != "1") {
        log_error("Expected 0 or 1; try again.");
        return;
      }
      wizard_setting_.is_private = static_cast<uint8_t>(value[0] - '0');
    }
    if (wizard_setting_.is_private) {
      wizard_step_ = WizardStep::PASSWORD;
    } else {
      wizard_setting_.password.clear();
      finish_wizard();
    }
    break;
  case WizardStep::PASSWORD:
    if (!value.empty())
      wizard_setting_.password = value;
    finish_wizard();
    break;
  case WizardStep::DONE:
    break;
  }
}

void TuiApp::finish_wizard() {
  wizard_active_ = false;
  if (static_cast<std::size_t>(wizard_profile_) > config_.settings.size())
    config_.settings.resize(wizard_profile_);
  config_.settings[wizard_profile_ - 1] = wizard_setting_;
  if (save_config(config_, config_file_)) {
    char buf[512];
    std::snprintf(buf, sizeof(buf), "Saved setting %ld to %s",
                  wizard_profile_, config_file_.c_str());
    log(buf);
    if (stage_ != ClientStage::LOBBY)
      send_login(fd_, config_);
  } else {
    log_error("Failed to save config.");
  }
  setup_windows();
}

std::string TuiApp::input_prompt() const {
  if (wizard_active_)
    return wizard_prompt();
  if (text_entry_ == TextEntry::NAME)
    return "Player name: ";
  if (text_entry_ == TextEntry::PASSWORD)
    return "Room password (empty = saved/none): ";
  if (text_entry_ == TextEntry::TOKEN)
    return "Rejoin token: ";
  if (text_entry_ == TextEntry::ROOM_ID)
    return "Room ID: ";
  if (stage_ == ClientStage::LOBBY)
    return ""; // pure button mode: no command line in the lobby
  return ""; // room/game use buttons + chat input in the right pane
}

const char *TuiApp::stage_name(ClientStage stage) {
  switch (stage) {
  case ClientStage::LOBBY:
    return "LOBBY";
  case ClientStage::ROOM:
    return "ROOM";
  case ClientStage::GAME:
    return "GAME";
  }
  return "?";
}

std::string TuiApp::player_name(const GamePlayerInfo &player) {
  std::string name(player.name, 18);
  const std::size_t end = name.find('\0');
  if (end != std::string::npos)
    name.resize(end);
  return name;
}
