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
  curs_set(1);
  colors_ = has_colors();
  if (colors_) {
    start_color();
    use_default_colors();
    init_pair(COLOR_HEADER, COLOR_BLACK, COLOR_CYAN);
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
  log("Type 'help' for commands.");
  draw_all();

  while (running_) {
    pollfd pfd{fd_, POLLIN, 0};
    int ready = poll(&pfd, 1, 50);
    if (ready > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
      RawPacket packet{};
      ssize_t received = recv(fd_, &packet, sizeof(packet), 0);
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
      if (received == static_cast<ssize_t>(sizeof(packet))) {
        handle_packet(packet, stage_, room_id_, config_, config_file_,
                      game_state_, *this);
        if (stage_ == ClientStage::LOBBY)
          has_room_rule_ = false;
        draw_all();
      }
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

void TuiApp::on_text(std::string line) { log(std::move(line)); }

void TuiApp::on_error(std::string line) { log_error(std::move(line)); }

void TuiApp::on_rooms(std::vector<RoomInfoBrief> rooms) {
  rooms_ = std::move(rooms);
}

void TuiApp::on_room_entered(uint16_t room_id, RoomSetting rule) {
  room_rule_id_ = room_id;
  room_rule_ = rule;
  has_room_rule_ = true;
}

void TuiApp::on_game_state(const GameStateMsg &) {
  // handle_packet already stored the state into game_state_.
}

void TuiApp::on_server_closed() {
  log_error("Server closed the connection.");
}

void TuiApp::setup_windows() {
  destroy_windows();
  clear();
  int log_h = kLogHeight;
  if (LINES < 18)
    log_h = 4;
  if (LINES < 12)
    log_h = 2;
  int main_h = LINES - 5 - log_h;
  if (main_h < 1)
    main_h = 1;

  header_ = newwin(1, COLS, 0, 0);
  main_ = newwin(main_h, COLS, 1, 0);
  log_win_ = newwin(log_h, COLS, 2 + main_h, 0);
  input_win_ = newwin(1, COLS, 3 + main_h + log_h, 0);
  hint_ = newwin(1, COLS, 4 + main_h + log_h, 0);
  keypad(input_win_, TRUE);
  nodelay(input_win_, TRUE);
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
  if (log_win_) {
    delwin(log_win_);
    log_win_ = nullptr;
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
  draw_log();
  draw_input();
  draw_hint();
  // Separator lines between the main view / log / input sections.
  int sep1 = getbegy(main_) + getmaxy(main_);
  int sep2 = getbegy(log_win_) - 1;
  if (sep1 >= 0 && sep1 < LINES)
    mvwhline(stdscr, sep1, 0, ACS_HLINE, COLS);
  if (sep2 >= 0 && sep2 < LINES)
    mvwhline(stdscr, sep2, 0, ACS_HLINE, COLS);
  refresh();
  wrefresh(header_);
  wrefresh(main_);
  wrefresh(log_win_);
  wrefresh(hint_);
  wrefresh(input_win_); // last: leaves the cursor in the input line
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

void TuiApp::draw_main_lobby() {
  int y = 0;
  put_line(main_, y++, "Rooms (type 'list' to refresh)", 0);
  put_line(main_, y++, " ID   Players  Capacity  Rounds", 0);
  if (rooms_.empty()) {
    put_line(main_, y++, " (none)", 0);
  } else {
    for (const auto &room : rooms_) {
      char buf[128];
      std::snprintf(buf, sizeof(buf), " %-4u %-8u %u-%u       %u",
                    ntohs(room.room_id),
                    static_cast<unsigned>(room.cur_users),
                    static_cast<unsigned>(room.min_users),
                    static_cast<unsigned>(room.max_users),
                    static_cast<unsigned>(room.rounds));
      put_line(main_, y++, buf, 0);
    }
  }
  ++y;
  put_line(main_, y++, "Saved settings:", 0);
  for (std::size_t i = 0; i < config_.settings.size(); ++i) {
    const auto &setting = config_.settings[i];
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  " %zu: users=%u-%u rounds=%u bid_diff=%d money=%u "
                  "private=%s",
                  i + 1, static_cast<unsigned>(setting.min_users),
                  static_cast<unsigned>(setting.max_users),
                  static_cast<unsigned>(setting.rounds),
                  static_cast<int>(setting.bid_diff),
                  static_cast<unsigned>(setting.money),
                  setting.is_private ? "yes" : "no");
    put_line(main_, y++, buf, 0);
  }
}

void TuiApp::draw_main_room() {
  int y = 0;
  char buf[256];
  std::snprintf(buf, sizeof(buf), "Room #%u", room_rule_id_);
  put_line(main_, y++, buf, 0);
  if (has_room_rule_) {
    const auto &rule = room_rule_;
    std::snprintf(buf, sizeof(buf), "Users: %u/%u",
                  static_cast<unsigned>(rule.min_users),
                  static_cast<unsigned>(rule.max_users));
    put_line(main_, y++, buf, 0);
    std::snprintf(buf, sizeof(buf),
                  "Private: %s  Rounds: %u  Money: %u  Bid target diff: %d",
                  rule.is_private ? "yes" : "no",
                  static_cast<unsigned>(rule.rounds),
                  static_cast<unsigned>(rule.money),
                  static_cast<int>(rule.bid_target_amount_diff));
    put_line(main_, y++, buf, 0);
  } else {
    put_line(main_, y++, "(waiting for room info...)", 0);
  }
  ++y;
  put_line(main_, y++, "Type 'ready' when everyone is here.", 0);
  put_line(main_, y++, "Chat with: chat <message>", 0);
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
  put_line(main_, y++, buf, 0);

  std::string cards = "Table:";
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
    put_line(main_, y++, "Sell a property: sell <property> (or pass to keep it)", 0);
  }

  put_line(main_, y++, "Players:", 0);
  const uint8_t player_limit =
      std::min<uint8_t>(st.cur_users, MAX_GAME_PLAYERS);
  for (uint8_t i = 0; i < player_limit; ++i) {
    const auto &p = st.players[i];
    const char *turn_tag =
        (st.stage == GameStage::BID_PROPERTY && i == st.waiting_user) ? "*"
                                                                      : " ";
    std::snprintf(buf, sizeof(buf), " %s[%u] %s%s: money=%u bid=%u%s%s",
                  turn_tag, static_cast<unsigned>(i),
                  player_name(p).c_str(),
                  (i == st.your_index) ? " (you)" : "",
                  static_cast<unsigned>(p.money),
                  static_cast<unsigned>(p.current_bid),
                  (p.state_flags & PLAYER_FLAG_DONE) ? " [done]" : "",
                  (p.state_flags & PLAYER_FLAG_DISCONNECTED) ? " [dc]" : "");
    int color = 0;
    if (i == st.your_index)
      color = colors_ ? COLOR_YOU : 0;
    else if (i == st.waiting_user && st.stage == GameStage::BID_PROPERTY)
      color = colors_ ? COLOR_TURN : 0;
    put_line(main_, y++, buf, color);
  }

  if (st.your_index != 0xFF) {
    std::string props = "Your properties:";
    bool any_prop = false;
    for (int card = 0; card < 256; ++card) {
      if (has_property(st.your_properties, static_cast<uint8_t>(card))) {
        props += " ";
        props += std::to_string(card);
        any_prop = true;
      }
    }
    if (!any_prop)
      props += " (none)";
    put_line(main_, y++, props, colors_ ? COLOR_CARDS : 0);
  }
}

void TuiApp::draw_log() {
  werase(log_win_);
  int height = getmaxy(log_win_);
  int width = getmaxx(log_win_);
  std::size_t total = log_.size();
  std::size_t start = total > static_cast<std::size_t>(height)
                          ? total - height
                          : 0;
  int y = 0;
  for (std::size_t i = start; i < total; ++i, ++y) {
    int pair = colors_ ? log_[i].color_pair : 0;
    if (pair != 0)
      wattron(log_win_, COLOR_PAIR(pair));
    mvwaddnstr(log_win_, y, 0, log_[i].text.c_str(), width);
    if (pair != 0)
      wattroff(log_win_, COLOR_PAIR(pair));
  }
}

void TuiApp::draw_input() {
  werase(input_win_);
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
  } else if (stage_ == ClientStage::LOBBY) {
    hint = "list | create [n] | join <id> [password] | rejoin | settings | "
           "[n] | help | "
           "quit";
  } else if (stage_ == ClientStage::ROOM) {
    hint = "ready | chat <msg> | leave | help | quit";
  } else {
    hint = "bid <price> | pass | sell <property> | chat <msg> | leave | help "
           "| quit";
  }
  hint += "   (Up/Down: history, Ctrl-C: quit)";
  if (colors_)
    wattron(hint_, COLOR_PAIR(COLOR_HINT));
  int width = getmaxx(hint_);
  if (static_cast<int>(hint.size()) > width - 1)
    hint.resize(width - 1);
  waddstr(hint_, hint.c_str());
  if (colors_)
    wattroff(hint_, COLOR_PAIR(COLOR_HINT));
}

void TuiApp::log(std::string text, int color_pair) {
  log_.push_back(LogLine{std::move(text), color_pair});
  while (log_.size() > kMaxLogLines)
    log_.pop_front();
}

void TuiApp::handle_key(int ch) {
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
    if (wizard_active_)
      cancel_wizard();
    break;
  case 3: // Ctrl-C
    if (wizard_active_) {
      cancel_wizard();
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

void TuiApp::submit_input() {
  std::string line = input_;
  input_.clear();
  cursor_ = 0;
  history_pos_ = -1;
  if (wizard_active_) {
    wizard_submit(line);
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
    RawPacket packet{};
    packet.cmd = CmdType::LIST_ROOM;
    send_packet(fd_, &packet);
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
      profile_number < 1 ||
      static_cast<std::size_t>(profile_number) > config_.settings.size()) {
    char buf[128];
    std::snprintf(buf, sizeof(buf),
                  "Usage: create <setting-number> (1-%zu)",
                  config_.settings.size());
    log_error(buf);
    return;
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
    log("Lobby commands:");
    log("  list            - list visible rooms");
    log("  settings        - list saved room settings");
    log("  config [number] - edit player name and that room setting");
    log("  create [number] - create using a saved setting (default: 1)");
    log("  join <id> [password] - enter a room (password for private)");
    log("  rejoin [token] - rejoin your game (default: saved token)");
    log("  quit");
  } else if (stage_ == ClientStage::ROOM) {
    log("Room commands:");
    log("  ready           - send room-ready");
    log("  chat <message>  - send room chat");
    log("  leave           - leave the room");
    log("  help");
    log("  quit");
  } else {
    log("Game commands:");
    log("  bid <price>            - bid in property phase");
    log("  pass                   - pass (Phase 1: take lowest property; Phase 2: play none)");
    log("  sell <property>        - play a property in check phase");
    log("  chat <message>         - send room chat");
    log("  leave                  - leave the room");
    log("  help");
    log("  quit");
  }
}

void TuiApp::start_config_wizard(long profile) {
  wizard_profile_ = profile;
  if (static_cast<std::size_t>(profile) > config_.settings.size())
    config_.settings.resize(profile);
  wizard_name_ = config_.name;
  wizard_setting_ = config_.settings[profile - 1];
  wizard_step_ = WizardStep::NAME;
  wizard_active_ = true;
}

void TuiApp::cancel_wizard() {
  wizard_active_ = false;
  log("Config cancelled.");
}

std::string TuiApp::wizard_prompt() const {
  char buf[256];
  switch (wizard_step_) {
  case WizardStep::NAME:
    std::snprintf(buf, sizeof(buf), "Player name [%s]: ",
                  wizard_name_.c_str());
    return buf;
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
  case WizardStep::NAME:
    if (!value.empty())
      wizard_name_ = value;
    wizard_step_ = WizardStep::MIN_USERS;
    break;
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
  config_.name = wizard_name_;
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
}

std::string TuiApp::input_prompt() const {
  if (wizard_active_)
    return wizard_prompt();
  if (stage_ == ClientStage::LOBBY)
    return "lobby> ";
  if (stage_ == ClientStage::ROOM)
    return "room> ";
  return "game> ";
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
