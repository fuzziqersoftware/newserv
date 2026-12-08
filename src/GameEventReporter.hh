#pragma once

#include "EnemyType.hh"
#include "HTTPServer.hh"
#include "ItemData.hh"
#include "ItemParameterTable.hh"
#include "StaticGameData.hh"

// These implementations are opaque to the caller, hence the incomplete types and make_* functions here
struct GameStatsLogger;
struct GameEventLogger;

struct EventSource {
  uint64_t client_id = 0;
  ssize_t bb_char_index = -1;
  uint32_t account_id = 0;
  uint32_t team_id = 0;
  uint32_t lobby_id = 0; // 0 if not in a game
};

struct GameEventReporter {
  std::unique_ptr<GameEventLogger> el;
  std::unique_ptr<GameStatsLogger> sl;

  GameEventReporter();
  ~GameEventReporter();

  void start(
      std::shared_ptr<asio::io_context> io_context,
      std::shared_ptr<HTTPServer> http_server,
      size_t max_event_log_file_size,
      bool persist_stats);

  void on_create_lobby(const EventSource& source, bool is_game);
  void on_destroy_lobby(const EventSource& source);

  void on_player_login(const EventSource& source);
  void on_client_disconnect(const EventSource& source);

  void on_create_character(const EventSource& source);
  void on_disband_team(const EventSource& source);
  void on_delete_account(uint32_t account_id); // This is done by admins, not clients, hence no EventSource

  void on_player_join_lobby(const EventSource& source, uint8_t lobby_client_id);
  void on_player_leave_lobby(const EventSource& source);

  void on_load_quest(const EventSource& source, uint32_t quest_number, bool populate_shared);

  void on_rare_drop(
      const EventSource& source,
      const std::string& player_name,
      Version version,
      const std::string& lobby_name,
      ServerDropMode drop_mode,
      const ItemData& item,
      const std::string& item_desc,
      bool should_send_game_notif,
      bool should_send_global_notif);

  void on_enemy_kill(
      const EventSource& source,
      Episode episode,
      Difficulty difficulty,
      GameMode game_mode,
      uint8_t area,
      EnemyType enemy_type);
  void on_steal_exp(const EventSource& source, size_t amount);
  void on_earn_exp(const EventSource& source, size_t amount);

  // Place should be in [1, 4], or 0 in case of disconnection
  void on_battle_result(const EventSource& source, uint32_t quest_number, uint8_t place);

  void on_challenge_time(const EventSource& source, uint32_t quest_number, size_t time_secs);
  void on_challenge_rank(const EventSource& source, Episode episode, uint8_t rank);
  void on_challenge_prize(
      const EventSource& source, Episode episode, uint8_t rank, const ItemData& prize, const std::string& prize_desc);

  phosg::JSON json_for_client_stats(uint64_t client_id);
  phosg::JSON json_for_character_stats(uint32_t account_id, ssize_t char_index);
  phosg::JSON json_for_account_stats(uint32_t account_id);
  phosg::JSON json_for_team_stats(uint32_t team_id);
  phosg::JSON json_for_lobby_stats(uint32_t lobby_id);
  phosg::JSON json_for_root_stats();
};
