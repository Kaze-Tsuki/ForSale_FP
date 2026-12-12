#ifndef TUI_APP_HPP
#define TUI_APP_HPP

#include "client_config.hpp"
#include "client_protocol.hpp"

#include <ncurses.h>

#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

// ncurses TUI for the For Sale client.
//
// Layout: header bar, split body, input line, hint line.
// Lobby is a pure button mode: arrow keys / Tab move between the button
// column and the room list, Enter activates, and text is only typed for
// prompts (player name, room password, rejoin token, room settings).
// In a room / game the left pane shows ready status, table cards, each
// player's money, bid and properties, with action buttons below
// (ready / bid / pass / sell / leave). The right pane is a fixed chat
// window with chat and server messages and the chat input directly
// under the messages; Tab switches focus between buttons and chat.
class TuiApp : public ClientEvents {
public:
  TuiApp(int fd, SavedConfig config, std::filesystem::path config_file,
         std::string server_ip, int server_port);
  ~TuiApp();

  TuiApp(const TuiApp &) = delete;
  TuiApp &operator=(const TuiApp &) = delete;

  // Runs the TUI loop until the user quits or the connection drops.
  // Returns 0 on a clean quit, 1 on disconnect/error.
  int run();

  // ClientEvents: feed the TUI state, everything is rendered by draw_all().
  void on_text(std::string line) override;
  void on_error(std::string line) override;
  void on_rooms(std::vector<RoomInfoBrief> rooms) override;
  void on_room_entered(uint16_t room_id, RoomSetting rule) override;
  void on_game_state(const GameStateMsg &state) override;
  void on_server_closed() override;

private:
  static constexpr std::size_t kMaxLogLines = 200;
  static constexpr int kLobbyButtonCount = 8;

  struct LogLine {
    std::string text;
    int color_pair = 0; // 0 = default
  };

  enum class WizardStep {
    MIN_USERS,
    MAX_USERS,
    ROUNDS,
    BID_DIFF,
    MONEY,
    IS_PRIVATE,
    PASSWORD,
    DONE,
  };

  enum class LobbyPane { BUTTONS, ROOMS };
  enum class GameFocus { ACTIONS, CHAT };
  enum class GameAction { READY, BID, PASS, SELL, HELP, LEAVE };
  struct GameButton {
    std::string label;
    GameAction action;
    int value = 0; // property card for SELL
    bool enabled = true;
  };
  enum class TextEntry { NONE, NAME, PASSWORD, TOKEN, ROOM_ID };

  // ncurses color pairs.
  enum Color : int {
    COLOR_HEADER = 1,
    COLOR_YOU = 2,
    COLOR_TURN = 3,
    COLOR_ERROR = 4,
    COLOR_CARDS = 5,
    COLOR_HINT = 6,
  };

  int fd_;
  SavedConfig config_;
  std::filesystem::path config_file_;
  std::string server_ip_;
  int server_port_;

  ClientStage stage_ = ClientStage::LOBBY;
  ClientGameState game_state_;
  uint16_t room_id_ = 0;
  std::vector<RoomInfoBrief> rooms_;
  bool has_room_rule_ = false;
  RoomSetting room_rule_{};
  uint16_t room_rule_id_ = 0;

  bool running_ = true;
  bool clean_quit_ = false;
  bool colors_ = false;
  bool started_ = false; // ncurses initialized (for safe cleanup)

  std::deque<LogLine> log_;
  std::deque<LogLine> chat_log_;
  std::string recv_buffer_;

  // Lobby button-mode state.
  LobbyPane lobby_pane_ = LobbyPane::BUTTONS;
  int lobby_button_ = 0;
  int lobby_room_ = 0;
  long lobby_profile_ = 1;
  long lobby_page_ = 1; // room list page shown by Refresh Rooms
  TextEntry text_entry_ = TextEntry::NONE;
  int pending_join_id_ = -1; // room id typed for Join by Room ID

  // Ready count parsed from server messages while waiting in a room.
  GameFocus game_focus_ = GameFocus::ACTIONS;
  int action_sel_ = 0;
  int bid_amount_ = 1;
  bool ready_sent_ = false;
  GameStage last_game_stage_ = GameStage::WAITING;
  int ready_count_ = -1;
  int ready_total_ = 0;
  // Property ownership of other players, tracked from server messages
  // (the game state only carries your own properties).
  std::map<std::string, std::vector<int>> owned_properties_;

  // Single-line editor state.
  std::string input_;
  std::size_t cursor_ = 0;
  std::vector<std::string> history_;
  int history_pos_ = -1; // -1 = not browsing history
  std::string history_saved_;

  // Interactive `config` wizard state.
  bool wizard_active_ = false;
  WizardStep wizard_step_ = WizardStep::MIN_USERS;
  long wizard_profile_ = 1;
  RoomConfig wizard_setting_;

  WINDOW *header_ = nullptr;
  WINDOW *main_ = nullptr; // left pane
  WINDOW *side_ = nullptr; // right pane: lobby rooms/log, room/game chat
  WINDOW *input_win_ = nullptr;
  WINDOW *hint_ = nullptr;

  void setup_windows();
  void destroy_windows();
  void draw_all();
  void draw_header();
  void draw_main();
  void draw_main_lobby();
  void draw_side_lobby();
  void draw_main_room();
  void draw_main_game();
  void draw_chat();
  void draw_log_into(WINDOW *win, int top, int height);
  void draw_input();
  void draw_hint();

  void log(std::string text, int color_pair = 0);
  void log_chat(std::string text, int color_pair = 0);
  void log_error(std::string text) { log(std::move(text), COLOR_ERROR); }
  void track_server_message(const std::string &line);

  void handle_key(int ch);
  bool handle_lobby_key(int ch); // true when consumed by button mode
  bool handle_game_key(int ch);  // room/game buttons + chat focus
  std::vector<GameButton> game_buttons() const;
  void activate_game_button(const GameButton &button);
  void draw_game_buttons(int y);
  void activate_lobby_button();
  void join_selected_room(const std::string &password);
  void join_room_by_id(uint16_t room_id, const std::string &password);
  void start_text_entry(TextEntry entry, const std::string &initial);
  std::vector<std::string> lobby_button_labels() const;
  void submit_input();
  void execute_command(const std::string &line);

  void cmd_join(const std::string &arg);
  void cmd_create(const std::string &arg);
  void cmd_bid(const std::string &arg);
  void cmd_sell(const std::string &arg);
  void print_settings();
  void print_help();

  // Config wizard.
  void start_config_wizard(long profile);
  void cancel_wizard();
  std::string wizard_prompt() const;
  void wizard_submit(const std::string &value);
  void finish_wizard();

  std::string input_prompt() const;
  static const char *stage_name(ClientStage stage);
  static std::string player_name(const GamePlayerInfo &player);
};

#endif
