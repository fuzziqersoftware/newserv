#include <filesystem>

#include "GameEventReporter.hh"

struct BinFile {
  std::unique_ptr<FILE, void (*)(FILE*)> f;
  size_t file_size;

  explicit BinFile(const std::string& filename, bool write) : f(phosg::fopen_unique(filename, write ? "wb" : "rb")) {
    fseek(this->f.get(), 0, SEEK_END);
    this->file_size = ftell(this->f.get());
    fseek(this->f.get(), 0, SEEK_SET);
  }
  ~BinFile() {
    this->close();
  }

  void close() {
    fflush(this->f.get());
    this->f.reset();
  }

  bool eof() const {
    return (static_cast<size_t>(ftell(this->f.get())) >= this->file_size);
  }

  uint64_t read() {
    uint8_t v = phosg::freadx<uint8_t>(this->f.get());
    if (v <= 0xFC) {
      return v;
    } else if (v == 0xFD) {
      return phosg::freadx<phosg::le_uint16_t>(this->f.get());
    } else if (v == 0xFE) {
      return phosg::freadx<phosg::le_uint32_t>(this->f.get());
    } else {
      return phosg::freadx<phosg::le_uint64_t>(this->f.get());
    }
  }
  void write(uint64_t v) {
    if (v <= 0xFCULL) {
      phosg::fwritex<uint8_t>(this->f.get(), v);
      this->file_size++;
    } else if (v < 0x10000ULL) {
      phosg::fwritex<uint8_t>(this->f.get(), 0xFD);
      phosg::fwritex<phosg::le_uint16_t>(this->f.get(), v);
      this->file_size += 3;
    } else if (v < 0x100000000ULL) {
      phosg::fwritex<uint8_t>(this->f.get(), 0xFE);
      phosg::fwritex<phosg::le_uint32_t>(this->f.get(), v);
      this->file_size += 5;
    } else {
      phosg::fwritex<uint8_t>(this->f.get(), 0xFF);
      phosg::fwritex<phosg::le_uint64_t>(this->f.get(), v);
      this->file_size += 9;
    }
  }

  template <typename V, size_t N>
    requires(std::is_integral_v<V> || std::is_floating_point_v<V>)
  std::array<V, N> read_array() {
    std::array<V, N> ret;
    for (size_t z = 0; z < N; z++) {
      ret[z] = this->read();
    }
    return ret;
  }
  template <typename V, size_t N>
  void write_array(const std::array<V, N>& arr) {
    for (const auto& v : arr) {
      this->write(v);
    }
  }

  template <typename K, typename V>
    requires(std::is_integral_v<V> || std::is_floating_point_v<V>)
  std::unordered_map<K, V> read_map() {
    std::unordered_map<K, V> ret;
    size_t count = this->read();
    for (size_t z = 0; z < count; z++) {
      K key = static_cast<K>(this->read());
      ret.emplace(key, this->read());
    }
    return ret;
  }
  template <typename K, typename V>
    requires(!std::is_integral_v<V> && !std::is_floating_point_v<V>)
  std::unordered_map<K, V> read_map(uint64_t version) {
    std::unordered_map<K, V> ret;
    size_t count = this->read();
    for (size_t z = 0; z < count; z++) {
      K key = static_cast<K>(this->read());
      ret.emplace(key, V{}).first->second.parse(*this, version);
    }
    return ret;
  }
  template <typename K, typename V>
  void write_map(const std::unordered_map<K, V>& map) {
    this->write(map.size());
    for (const auto& [key, value] : map) {
      this->write(static_cast<uint64_t>(key));
      if constexpr (requires { value.serialize(*this); }) {
        value.serialize(*this);
      } else {
        this->write(value);
      }
    }
  }
};

struct GameStatsLogger {
  struct BattleStats {
    std::array<size_t, 4> place_counts = {}; // [0] = times placed first, [1] = times placed second, etc.
    size_t disconnect_count = 0;

    void report_result(uint8_t place) {
      if (place == 0) {
        this->disconnect_count++;
      } else {
        this->place_counts.at(place - 1)++;
      }
    }

    void serialize(BinFile& f) const {
      for (size_t c : this->place_counts) {
        f.write(c);
      }
      f.write(this->disconnect_count);
    }
    void parse(BinFile& f, uint64_t format_version) {
      (void)format_version;
      for (size_t z = 0; z < this->place_counts.size(); z++) {
        this->place_counts[z] = f.read();
      }
      this->disconnect_count = f.read();
    }
    phosg::JSON json() const {
      return phosg::JSON::dict({
          {"Disconnects", this->disconnect_count},
          {"Places", phosg::JSON::list({this->place_counts[0], this->place_counts[1], this->place_counts[2], this->place_counts[3]})},
      });
    }
  };

  struct ChallengeQuestStats {
    size_t times_completed = 0;
    size_t total_completion_time_secs = 0; // Sum of all completion times (for computing average)
    size_t fastest_completion_time_secs = 0;
    size_t slowest_completion_time_secs = 0;

    void report_time(size_t time_secs) {
      if (this->times_completed == 0) {
        this->times_completed = 1;
        this->total_completion_time_secs = time_secs;
        this->fastest_completion_time_secs = time_secs;
        this->slowest_completion_time_secs = time_secs;
      } else {
        this->times_completed++;
        this->total_completion_time_secs += time_secs;
        this->fastest_completion_time_secs = std::min(this->fastest_completion_time_secs, time_secs);
        this->slowest_completion_time_secs = std::max(this->slowest_completion_time_secs, time_secs);
      }
    }

    void serialize(BinFile& f) const {
      f.write(this->times_completed);
      f.write(this->total_completion_time_secs);
      f.write(this->fastest_completion_time_secs);
      f.write(this->slowest_completion_time_secs);
    }
    void parse(BinFile& f, uint64_t format_version) {
      (void)format_version;
      this->times_completed = f.read();
      this->total_completion_time_secs = f.read();
      this->fastest_completion_time_secs = f.read();
      this->slowest_completion_time_secs = f.read();
    }
    phosg::JSON json() const {
      return phosg::JSON::dict({
          {"TimesCompleted", this->times_completed},
          {"AverageTime", static_cast<double>(this->total_completion_time_secs) / this->times_completed},
          {"FastestTime", this->fastest_completion_time_secs},
          {"SlowestTime", this->slowest_completion_time_secs},
      });
    }
  };

  struct ChallengeEpisodeStats {
    std::array<size_t, 3> times_rank_achieved = {};
    std::array<size_t, 3> rank_prizes_awarded = {};

    void report_rank(uint8_t rank) {
      this->times_rank_achieved.at(rank)++;
    }
    void report_prize(uint8_t rank) {
      this->rank_prizes_awarded.at(rank)++;
    }

    void serialize(BinFile& f) const {
      f.write_array(this->times_rank_achieved);
      f.write_array(this->rank_prizes_awarded);
    }
    void parse(BinFile& f, uint64_t format_version) {
      (void)format_version;
      this->times_rank_achieved = f.read_array<size_t, 3>();
      this->rank_prizes_awarded = f.read_array<size_t, 3>();
    }
    phosg::JSON json() const {
      return phosg::JSON::dict({
          {"TimesRankAchieved", phosg::JSON::list({this->times_rank_achieved[0], this->times_rank_achieved[1], this->times_rank_achieved[2]})},
          {"RankPrizesAwarded", phosg::JSON::list({this->rank_prizes_awarded[0], this->rank_prizes_awarded[1], this->rank_prizes_awarded[2]})},
      });
    }
  };

  struct Stats {
    uint64_t expiration_time = 0; // If not zero and <= than the current time, will be deleted on next sweep

    size_t logins = 0; // Not relevant for lobby or character stats
    std::unordered_map<uint32_t, size_t> enemy_kills;
    std::unordered_map<uint32_t, BattleStats> battle_stats;
    std::unordered_map<uint32_t, ChallengeQuestStats> challenge_quest_stats;
    std::unordered_map<Episode, ChallengeEpisodeStats> challenge_episode_stats;
    size_t exp_stolen = 0; // From 6xC6 (BB only)
    size_t exp_earned = 0; // From 6xC8 (BB only)
    std::unordered_map<uint32_t, size_t> quests_loaded;

    static uint32_t enemy_kills_key(
        Episode episode, Difficulty difficulty, GameMode game_mode, uint8_t area, EnemyType enemy_type) {
      return (static_cast<uint32_t>(episode) << 24) |
          (static_cast<uint32_t>(difficulty) << 20) |
          (static_cast<uint32_t>(game_mode) << 16) |
          (static_cast<uint32_t>(area) << 8) |
          static_cast<uint32_t>(enemy_type);
    }
    static std::tuple<Episode, Difficulty, GameMode, uint8_t, EnemyType> decode_enemy_kills_key(uint32_t key) {
      return std::make_tuple(
          static_cast<Episode>((key >> 24) & 0xFF),
          static_cast<Difficulty>((key >> 20) & 0xF),
          static_cast<GameMode>((key >> 16) & 0xF),
          ((key >> 8) & 0xFF), // area
          static_cast<EnemyType>(key & 0xFF));
    }

    void serialize(BinFile& f) const {
      f.write(this->logins);
      f.write_map(this->enemy_kills);
      f.write_map(this->battle_stats);
      f.write_map(this->challenge_quest_stats);
      f.write_map(this->challenge_episode_stats);
      f.write(this->exp_stolen);
      f.write(this->exp_earned);
      f.write_map(this->quests_loaded);
    }
    void parse(BinFile& f, uint64_t format_version) {
      (void)format_version;
      this->logins = f.read();
      this->enemy_kills = f.read_map<uint32_t, size_t>();
      this->battle_stats = f.read_map<uint32_t, BattleStats>(format_version);
      this->challenge_quest_stats = f.read_map<uint32_t, ChallengeQuestStats>(format_version);
      this->challenge_episode_stats = f.read_map<Episode, ChallengeEpisodeStats>(format_version);
      this->exp_stolen = f.read();
      this->exp_earned = f.read();
      this->quests_loaded = f.read_map<uint32_t, size_t>();
    }
    phosg::JSON json() const {
      auto enemy_kills_json = phosg::JSON::dict();
      for (const auto& [k, v] : this->enemy_kills) {
        auto [episode, difficulty, game_mode, area, enemy_type] = Stats::decode_enemy_kills_key(k);
        auto k_str = std::format("{}:{}:{}:{}:{}",
            token_name_for_episode(episode),
            token_name_for_difficulty(difficulty),
            phosg::name_for_enum(game_mode),
            FloorDefinition::get_by_area(episode, area).json_name,
            phosg::name_for_enum(enemy_type));
        enemy_kills_json.emplace(std::move(k_str), v);
      }
      return phosg::JSON::dict({
          {"Logins", this->logins},
          {"EnemyKills", std::move(enemy_kills_json)},
          {"BattleStats", this->battle_stats},
          {"ChallengeQuestStats", this->challenge_quest_stats},
          {"ChallengeEpisodeStats", this->challenge_episode_stats},
          {"EXPStolen", this->exp_stolen},
          {"EXPEarned", this->exp_earned},
          {"QuestsLoaded", this->quests_loaded},
      });
    }
  };

  static constexpr const char* filename = "system/stats.nss";
  static constexpr const char* new_filename = "system/stats.new.nss";

  phosg::PrefixedLogger log;
  std::shared_ptr<asio::io_context> io_context;
  asio::steady_timer save_timer;
  bool persist_stats;

  Stats root_stats;
  std::unordered_map<uint32_t, Stats> lobby_stats;
  std::unordered_map<uint32_t, Stats> team_stats;
  std::unordered_map<uint32_t, Stats> account_stats;
  std::unordered_map<uint64_t, Stats> character_stats; // Key is account_id | (character_index << 32)
  std::unordered_map<uint64_t, Stats> client_stats;

  GameStatsLogger(std::shared_ptr<asio::io_context> io_context, bool persist_stats)
      : log("[GameStatsLogger] ", config_log.min_level),
        io_context(io_context),
        save_timer(*this->io_context),
        persist_stats(persist_stats) {
    if (this->persist_stats) {
      if (std::filesystem::is_regular_file(this->filename)) {
        BinFile stats_file(this->filename, false);
        uint64_t format_version = stats_file.read();
        this->root_stats.parse(stats_file, format_version);
        // lobby_stats is not saved since it is keyed on ephemeral values
        this->team_stats = stats_file.read_map<uint32_t, Stats>(format_version);
        this->account_stats = stats_file.read_map<uint32_t, Stats>(format_version);
        this->character_stats = stats_file.read_map<uint64_t, Stats>(format_version);
        // client_stats is not saved since it is keyed on ephemeral values
        if (!stats_file.eof()) {
          throw std::runtime_error(std::format(
              "{} is corrupt or in the wrong format; delete stats.nss to reset stats", this->filename));
        }
        this->log.info_f("Loaded stats from {} ({})", this->filename, phosg::format_size(stats_file.file_size));
      } else {
        this->log.info_f("{} does not exist; starting with blank stats", this->filename);
      }

      this->reschedule_save_data_timer();
    }
  }

  ~GameStatsLogger() {
    if (this->persist_stats) {
      this->rewrite_stats_file();
    }
  }

  static constexpr uint64_t char_stats_key(uint32_t account_id, ssize_t char_index) {
    return static_cast<uint64_t>(account_id) | (static_cast<uint64_t>(char_index) << 32);
  }
  inline Stats& char_stats(uint32_t account_id, ssize_t char_index) {
    return this->character_stats[this->char_stats_key(account_id, char_index)];
  }
  inline Stats* char_stats_if_exists(uint32_t account_id, ssize_t char_index) {
    auto it = this->character_stats.find(this->char_stats_key(account_id, char_index));
    return (it != this->character_stats.end()) ? &it->second : nullptr;
  }

  void rewrite_stats_file() {
    // TODO: When we do this concurrently, make sure to handle updates from other threads occurring during this
    {
      BinFile new_stats_file(this->new_filename, true);
      new_stats_file.write(0); // format_version
      this->root_stats.serialize(new_stats_file);
      // lobby_stats is not saved since it is keyed on ephemeral values
      new_stats_file.write_map(this->team_stats);
      new_stats_file.write_map(this->account_stats);
      new_stats_file.write_map(this->character_stats);
      // client_stats is not saved since it is keyed on ephemeral values
      this->log.debug_f("Wrote stats file {} ({})", this->filename, phosg::format_size(new_stats_file.file_size));
    }
    std::filesystem::rename(this->new_filename, this->filename);
  }

  void reschedule_save_data_timer() {
    this->save_timer.expires_after(std::chrono::seconds(60));
    this->save_timer.async_wait([this](std::error_code ec) {
      if (!ec) {
        this->rewrite_stats_file();
        this->reschedule_save_data_timer();
      }
    });
  }

  template <typename FnT, typename... ArgTs>
    requires(std::is_invocable_r_v<void, FnT, Stats&, ArgTs...>)
  void for_non_shared_stats(const EventSource& source, FnT&& fn, ArgTs&&... args) {
    if (source.team_id != 0) {
      fn(this->team_stats[source.team_id], std::forward<ArgTs>(args)...);
    }
    if (source.account_id != 0) {
      fn(this->account_stats[source.account_id], std::forward<ArgTs>(args)...);
    }
    if (source.client_id != 0) {
      if (source.bb_char_index >= 0) {
        fn(this->char_stats(source.account_id, source.bb_char_index), std::forward<ArgTs>(args)...);
      }
      fn(this->client_stats[source.client_id], std::forward<ArgTs>(args)...);
    }
  }
  template <typename FnT, typename... ArgTs>
    requires(std::is_invocable_r_v<void, FnT, Stats&, ArgTs...>)
  void for_all_stats(const EventSource& source, FnT&& fn, ArgTs&&... args) {
    fn(this->root_stats, std::forward<ArgTs>(args)...);
    if (source.lobby_id != 0) {
      fn(this->lobby_stats[source.lobby_id], std::forward<ArgTs>(args)...);
    }
    this->for_non_shared_stats(source, fn, std::forward<ArgTs>(args)...);
  }

  void on_player_login(const EventSource& source) {
    this->for_all_stats(source, [](Stats& st) -> void { st.logins++; });
  }

  void on_load_quest(const EventSource& source, uint32_t quest_number, bool populate_shared) {
    auto fn = [quest_number](Stats& st) -> void {
      st.quests_loaded[quest_number]++;
    };
    if (populate_shared) {
      this->for_all_stats(source, fn);
    } else {
      this->for_non_shared_stats(source, fn);
    }
  }
  void on_enemy_kill(
      const EventSource& source,
      Episode episode,
      Difficulty difficulty,
      GameMode game_mode,
      uint8_t area,
      EnemyType enemy_type) {
    uint32_t key = Stats::enemy_kills_key(episode, difficulty, game_mode, area, enemy_type);
    this->for_all_stats(source, [key](Stats& stats) -> void {
      stats.enemy_kills[key]++;
    });
  }
  void on_steal_exp(const EventSource& source, size_t amount) {
    this->for_all_stats(source, [amount](Stats& stats) -> void {
      stats.exp_stolen += amount;
    });
  }
  void on_earn_exp(const EventSource& source, size_t amount) {
    this->for_all_stats(source, [amount](Stats& stats) -> void {
      stats.exp_earned += amount;
    });
  }
  void on_battle_result(const EventSource& source, uint32_t quest_number, uint8_t place) {
    this->for_all_stats(source, [quest_number, place](Stats& stats) -> void {
      stats.battle_stats[quest_number].report_result(place);
    });
  }
  void on_challenge_time(const EventSource& source, uint32_t quest_number, size_t time_secs) {
    this->for_all_stats(source, [quest_number, time_secs](Stats& stats) -> void {
      stats.challenge_quest_stats[quest_number].report_time(time_secs);
    });
  }
  void on_challenge_rank(const EventSource& source, Episode episode, uint8_t rank) {
    this->for_all_stats(source, [episode, rank](Stats& stats) -> void {
      stats.challenge_episode_stats[episode].report_rank(rank);
    });
  }
  void on_challenge_prize(const EventSource& source, Episode episode, uint8_t rank) {
    this->for_all_stats(source, [episode, rank](Stats& stats) -> void {
      stats.challenge_episode_stats[episode].report_prize(rank);
    });
  }
};

struct GameEventLogger {
  static constexpr const char* dirname = "system/event-logs";

  phosg::PrefixedLogger log;
  std::shared_ptr<HTTPServer> http_server;

  std::unique_ptr<FILE, void (*)(FILE*)> event_log_file;
  size_t event_log_file_size = 0;
  size_t max_event_log_file_size = 0;
  size_t next_event_log_file_number = 1;

  GameEventLogger(std::shared_ptr<HTTPServer> http_server, size_t max_event_log_file_size)
      : log("[GameEventLogger] ", config_log.min_level),
        http_server(http_server),
        event_log_file(nullptr, [](FILE* f) -> void { fclose(f); }),
        max_event_log_file_size(max_event_log_file_size) {
    if (this->max_event_log_file_size > 0) {
      if (!std::filesystem::exists(this->dirname)) {
        this->log.info_f("Event log directory {} does not exist; creating it", this->dirname);
        std::filesystem::create_directories(this->dirname);
        this->open_next_event_log_file();

      } else {
        // Find all existing log files and set next_log_file_number
        this->log.info_f("Finding existing event log files in {}", this->dirname);
        size_t last_log_file_size = 0;
        for (const auto& item : std::filesystem::directory_iterator("system/event-logs")) {
          auto tokens = phosg::split(item.path().filename().string(), '.');
          if ((tokens.size() == 2) && (tokens.back() == "jsonl")) {
            size_t log_file_number = phosg::int_for_string_view<size_t>(tokens[tokens.size() - 2]);
            if ((log_file_number > 0) && (log_file_number >= this->next_event_log_file_number)) {
              this->next_event_log_file_number = log_file_number + 1;
              last_log_file_size = std::filesystem::file_size(item);
            }
          }
        }

        // Open the last log file if it exists and is not too big, otherwise make a new one
        if (this->next_event_log_file_number == 1) {
          this->log.info_f("No existing event logs were found");
          this->open_next_event_log_file();
        } else if (last_log_file_size >= this->max_event_log_file_size) {
          this->log.info_f("Last existing event log is {}.jsonl ({}) which is too large",
              this->next_event_log_file_number - 1, phosg::format_size(last_log_file_size));
          this->open_next_event_log_file();
        } else {
          this->log.info_f("Last existing event log is {}.jsonl ({}); opening it",
              this->next_event_log_file_number - 1, phosg::format_size(last_log_file_size));
          auto filename = std::format("system/event-logs/{}.jsonl", this->next_event_log_file_number - 1);
          this->event_log_file = phosg::fopen_unique(filename, "at");
          this->event_log_file_size = last_log_file_size;
        }
      }
    }
  }

  static std::string event_log_filename_for_index(size_t index) {
    return std::format("system/event-logs/{}.jsonl", index);
  }

  void open_next_event_log_file() {
    auto filename = std::format("system/event-logs/{}.jsonl", this->next_event_log_file_number++);
    this->log.info_f("Opening event log file {}", filename);
    this->event_log_file = phosg::fopen_unique(filename, "at");
    this->event_log_file_size = 0;
  }

  template <typename FnT>
    requires(std::is_invocable_r_v<phosg::JSON, FnT>)
  void write_json_event(GameEventType type, FnT&& generate_json) {
    bool should_send_http_notif = this->http_server && this->http_server->event_enabled(type);
    if (!this->event_log_file && !should_send_http_notif) {
      return;
    }

    phosg::JSON json = generate_json();
    uint64_t timestamp = phosg::now();
    json.emplace("EventType", phosg::name_for_enum(type));
    json.emplace("ServerTimestamp", phosg::format_time(timestamp));
    json.emplace("ServerTimestampUsecs", timestamp);
    auto data = std::make_shared<const std::string>(json.serialize());
    if (this->event_log_file) {
      phosg::fwritex(this->event_log_file.get(), *data);
      fputc('\n', this->event_log_file.get());
      this->event_log_file_size += (data->size() + 1);
      if (this->event_log_file_size >= this->max_event_log_file_size) {
        this->open_next_event_log_file();
      }
    }
    if (should_send_http_notif) {
      this->http_server->send_event_notification(type, std::move(data));
    }
  }
};

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

// These must be explicitly declared here, and not defaulted / omitted in the class definition, so they will be
// implemented in a place where the unique_ptrs point to complete types (i.e. here, not in the header file).
GameEventReporter::GameEventReporter() {}
GameEventReporter::~GameEventReporter() {}

void GameEventReporter::start(
    std::shared_ptr<asio::io_context> io_context,
    std::shared_ptr<HTTPServer> http_server,
    size_t max_event_log_file_size,
    bool persist_stats) {
  this->el = std::make_unique<GameEventLogger>(http_server, max_event_log_file_size);
  this->sl = std::make_unique<GameStatsLogger>(io_context, persist_stats);
}

void GameEventReporter::on_create_lobby(const EventSource& source, bool is_game) {
  if (this->el) {
    this->el->write_json_event(GameEventType::CREATE_LOBBY, [&]() -> phosg::JSON {
      return phosg::JSON::dict({{"LobbyID", source.lobby_id}, {"IsGame", is_game}});
    });
  }
}

void GameEventReporter::on_destroy_lobby(const EventSource& source) {
  if (this->el) {
    this->el->write_json_event(GameEventType::DESTROY_LOBBY, [&]() -> phosg::JSON {
      return phosg::JSON::dict({{"LobbyID", source.lobby_id}});
    });
  }
  if (this->sl) {
    this->sl->lobby_stats.erase(source.lobby_id);
  }
}

void GameEventReporter::on_player_login(const EventSource& source) {
  if (this->el) {
    this->el->write_json_event(GameEventType::PLAYER_LOGIN, [&]() -> phosg::JSON {
      return phosg::JSON::dict({{"AccountID", source.account_id}, {"ClientID", source.client_id}});
    });
  }
  if (this->sl) {
    this->sl->on_player_login(source);
  }
}

void GameEventReporter::on_client_disconnect(const EventSource& source) {
  // This is called even if the client never logged in; in that case, account_id will be 0
  if (this->el && (source.account_id != 0)) {
    this->el->write_json_event(GameEventType::PLAYER_LOGOUT, [&]() -> phosg::JSON {
      return phosg::JSON::dict({{"AccountID", source.account_id}, {"ClientID", source.client_id}});
    });
  }
  if (this->sl) {
    this->sl->client_stats.erase(source.client_id);
  }
}

void GameEventReporter::on_create_character(const EventSource& source) {
  if (this->sl) {
    this->sl->character_stats.erase(this->sl->char_stats_key(source.account_id, source.bb_char_index));
  }
}

void GameEventReporter::on_disband_team(const EventSource& source) {
  if (this->sl) {
    this->sl->team_stats.erase(source.team_id);
  }
}

void GameEventReporter::on_delete_account(uint32_t account_id) {
  if (this->sl) {
    this->sl->account_stats.erase(account_id);
  }
}

void GameEventReporter::on_player_join_lobby(const EventSource& source, uint8_t lobby_client_id) {
  if (this->el) {
    this->el->write_json_event(GameEventType::PLAYER_JOIN_LOBBY, [&]() -> phosg::JSON {
      return phosg::JSON::dict(
          {{"LobbyID", source.lobby_id}, {"ClientID", source.client_id}, {"LobbyClientID", lobby_client_id}});
    });
  }
}

void GameEventReporter::on_player_leave_lobby(const EventSource& source) {
  if (this->el) {
    this->el->write_json_event(GameEventType::PLAYER_LEAVE_LOBBY, [&]() -> phosg::JSON {
      return phosg::JSON::dict({{"LobbyID", source.lobby_id}, {"ClientID", source.client_id}});
    });
  }
}

void GameEventReporter::on_load_quest(const EventSource& source, uint32_t quest_number, bool populate_shared) {
  if (this->sl) {
    this->sl->on_load_quest(source, quest_number, populate_shared);
  }
  if (populate_shared && this->el) {
    this->el->write_json_event(GameEventType::SET_LOBBY_QUEST, [&]() -> phosg::JSON {
      return phosg::JSON::dict({{"LobbyID", source.lobby_id}, {"QuestNumber", quest_number}});
    });
  }
}

void GameEventReporter::on_rare_drop(
    const EventSource& source,
    const std::string& player_name,
    Version version,
    const std::string& lobby_name,
    ServerDropMode drop_mode,
    const ItemData& item,
    const std::string& item_desc,
    bool should_send_game_notif,
    bool should_send_global_notif) {
  if (this->el) {
    this->el->write_json_event(GameEventType::RARE_DROP, [&]() -> phosg::JSON {
      return phosg::JSON::dict({
          {"AccountID", source.account_id},
          {"LobbyID", source.lobby_id},
          {"ClientID", source.client_id},
          {"PlayerName", player_name},
          {"PlayerVersion", phosg::name_for_enum(version)},
          {"GameName", lobby_name},
          {"GameDropMode", phosg::name_for_enum(drop_mode)},
          {"ItemData", item.hex()},
          {"ItemDescription", item_desc},
          {"NotifyGame", should_send_game_notif},
          {"NotifyServer", should_send_global_notif},
      });
    });
  }
}

void GameEventReporter::on_enemy_kill(
    const EventSource& source,
    Episode episode,
    Difficulty difficulty,
    GameMode game_mode,
    uint8_t area,
    EnemyType enemy_type) {
  if (this->sl) {
    this->sl->on_enemy_kill(source, episode, difficulty, game_mode, area, enemy_type);
  }
  if (this->el) {
    this->el->write_json_event(GameEventType::ENEMY_KILL, [&]() -> phosg::JSON {
      return phosg::JSON::dict({
          {"AccountID", source.account_id},
          {"LobbyID", source.lobby_id},
          {"ClientID", source.client_id},
          {"Episode", phosg::name_for_enum(episode)},
          {"Difficulty", phosg::name_for_enum(difficulty)},
          {"GameMode", phosg::name_for_enum(game_mode)},
          {"Area", area},
          {"EnemyType", enemy_type},
      });
    });
  }
}

void GameEventReporter::on_steal_exp(const EventSource& source, size_t amount) {
  if (this->sl) {
    this->sl->on_steal_exp(source, amount);
  }
}

void GameEventReporter::on_earn_exp(const EventSource& source, size_t amount) {
  if (this->sl) {
    this->sl->on_earn_exp(source, amount);
  }
}

void GameEventReporter::on_battle_result(const EventSource& source, uint32_t quest_number, uint8_t place) {
  if (this->sl) {
    this->sl->on_battle_result(source, quest_number, place);
  }
  if (this->el) {
    this->el->write_json_event(GameEventType::BATTLE_RESULT, [&]() -> phosg::JSON {
      return phosg::JSON::dict({
          {"AccountID", source.account_id},
          {"LobbyID", source.lobby_id},
          {"ClientID", source.client_id},
          {"QuestNumber", quest_number},
          {"Place", place},
      });
    });
  }
}

void GameEventReporter::on_challenge_time(const EventSource& source, uint32_t quest_number, size_t time_secs) {
  if (this->sl) {
    this->sl->on_challenge_time(source, quest_number, time_secs);
  }
  if (this->el) {
    this->el->write_json_event(GameEventType::CHALLENGE_TIME, [&]() -> phosg::JSON {
      return phosg::JSON::dict({
          {"AccountID", source.account_id},
          {"LobbyID", source.lobby_id},
          {"ClientID", source.client_id},
          {"QuestNumber", quest_number},
          {"TimeSeconds", time_secs},
      });
    });
  }
}

void GameEventReporter::on_challenge_rank(const EventSource& source, Episode episode, uint8_t rank) {
  if (this->sl) {
    this->sl->on_challenge_rank(source, episode, rank);
  }
  if (this->el) {
    std::string rank_str;
    switch (rank) {
      case 0:
        rank_str = "B";
        break;
      case 1:
        rank_str = "A";
        break;
      case 2:
        rank_str = "S";
        break;
      default:
        rank_str = std::format("{:02X}", rank);
    }
    this->el->write_json_event(GameEventType::CHALLENGE_RANK, [&]() -> phosg::JSON {
      return phosg::JSON::dict({
          {"AccountID", source.account_id},
          {"LobbyID", source.lobby_id},
          {"ClientID", source.client_id},
          {"Episode", phosg::name_for_enum(episode)},
          {"Rank", rank_str},
      });
    });
  }
}

void GameEventReporter::on_challenge_prize(
    const EventSource& source, Episode episode, uint8_t rank, const ItemData& prize, const std::string& prize_desc) {
  if (this->sl) {
    this->sl->on_challenge_prize(source, episode, rank);
  }
  if (this->el) {
    std::string rank_str;
    switch (rank) {
      case 0:
        rank_str = "B";
        break;
      case 1:
        rank_str = "A";
        break;
      case 2:
        rank_str = "S";
        break;
      default:
        rank_str = std::format("{:02X}", rank);
    }
    this->el->write_json_event(GameEventType::CHALLENGE_PRIZE, [&]() -> phosg::JSON {
      return phosg::JSON::dict({
          {"AccountID", source.account_id},
          {"LobbyID", source.lobby_id},
          {"ClientID", source.client_id},
          {"Episode", phosg::name_for_enum(episode)},
          {"PrizeRank", rank_str},
          {"PrizeItemData", prize.hex()},
          {"PrizeItemDescription", prize_desc},
      });
    });
  }
}

phosg::JSON GameEventReporter::json_for_client_stats(uint64_t client_id) {
  if (!this->sl) {
    return nullptr;
  } else if (auto it = this->sl->client_stats.find(client_id); it != this->sl->client_stats.end()) {
    return it->second.json();
  } else {
    return nullptr;
  }
}

phosg::JSON GameEventReporter::json_for_character_stats(uint32_t account_id, ssize_t char_index) {
  const auto* st = this->sl ? this->sl->char_stats_if_exists(account_id, char_index) : nullptr;
  return st ? st->json() : nullptr;
}

phosg::JSON GameEventReporter::json_for_account_stats(uint32_t account_id) {
  if (!this->sl) {
    return nullptr;
  } else if (auto it = this->sl->account_stats.find(account_id); it != this->sl->account_stats.end()) {
    return it->second.json();
  } else {
    return nullptr;
  }
}

phosg::JSON GameEventReporter::json_for_team_stats(uint32_t team_id) {
  if (!this->sl) {
    return nullptr;
  } else if (auto it = this->sl->team_stats.find(team_id); it != this->sl->team_stats.end()) {
    return it->second.json();
  } else {
    return nullptr;
  }
}

phosg::JSON GameEventReporter::json_for_lobby_stats(uint32_t lobby_id) {
  if (!this->sl) {
    return nullptr;
  } else if (auto it = this->sl->lobby_stats.find(lobby_id); it != this->sl->lobby_stats.end()) {
    return it->second.json();
  } else {
    return nullptr;
  }
}

phosg::JSON GameEventReporter::json_for_root_stats() {
  return this->sl ? this->sl->root_stats.json() : nullptr;
}
