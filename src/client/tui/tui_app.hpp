#ifndef TUI_APP_HPP
#define TUI_APP_HPP

#include "client_config.hpp"
#include "client_protocol.hpp"

#include <ncurses.h>

#include <cstdint>
#include <deque>
#include <filesystem>
#include <string>
#include <vector>

// ncurses TUI for the For Sale client.
//
// Layout (top to bottom): header bar, stage view, message log, input line,
// hint line. The user types the same text commands as the CLI client
// (list/create/join/ready/bid/pass/sell/chat/leave/config/help/quit);
// the game board, room list and messages are rendered in windows instead
// of being printed as plain text.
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
  static constexpr int kLogHeight = 8;
  static constexpr std::size_t kMaxLogLines = 200;

  struct LogLine {
    std::string text;
    int color_pair = 0; // 0 = default
  };

  enum class WizardStep {
    NAME,
    MIN_USERS,
    MAX_USERS,
    ROUNDS,
    BID_DIFF,
    MONEY,
    IS_PRIVATE,
    PASSWORD,
    DONE,
  };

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

  // Single-line editor state.
  std::string input_;
  std::size_t cursor_ = 0;
  std::vector<std::string> history_;
  int history_pos_ = -1; // -1 = not browsing history
  std::string history_saved_;

  // Interactive `config` wizard state.
  bool wizard_active_ = false;
  WizardStep wizard_step_ = WizardStep::NAME;
  long wizard_profile_ = 1;
  std::string wizard_name_;
  RoomConfig wizard_setting_;

  WINDOW *header_ = nullptr;
  WINDOW *main_ = nullptr;
  WINDOW *log_win_ = nullptr;
  WINDOW *input_win_ = nullptr;
  WINDOW *hint_ = nullptr;

  void setup_windows();
  void destroy_windows();
  void draw_all();
  void draw_header();
  void draw_main();
  void draw_main_lobby();
  void draw_main_room();
  void draw_main_game();
  void draw_log();
  void draw_input();
  void draw_hint();

  void log(std::string text, int color_pair = 0);
  void log_error(std::string text) { log(std::move(text), COLOR_ERROR); }

  void handle_key(int ch);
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
