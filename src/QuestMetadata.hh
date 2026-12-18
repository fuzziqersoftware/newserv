#pragma once

#include <stdint.h>

#include <map>
#include <memory>
#include <resource_file/Emulators/Expression.hh>
#include <string>
#include <unordered_map>
#include <vector>

#include "CommonItemSet.hh"
#include "EnemyType.hh"
#include "Map.hh"
#include "PlayerSubordinates.hh"
#include "RareItemSet.hh"
#include "StaticGameData.hh"

struct QuestGlobalMetadata {
  // This metadata must be the same for all versions of a quest; if any field differs, we cannot consider two versions
  // of the quest to be the same
  struct FloorAssignment {
    uint8_t floor = 0xFF;
    uint8_t area = 0xFF;
    uint8_t type = 0xFF;
    uint8_t layout_var = 0xFF;
    uint8_t entities_var = 0xFF;

    bool operator==(const FloorAssignment& other) const = default;
    bool operator!=(const FloorAssignment& other) const = default;

    inline bool empty() const {
      return ((this->floor == 0xFF) &&
          (this->area == 0xFF) &&
          (this->type == 0xFF) &&
          (this->layout_var == 0xFF) &&
          (this->entities_var == 0xFF));
    }

    phosg::JSON json() const;
    std::string str() const;
  };
  struct CreateItemMask {
    struct Range {
      uint8_t min = 0x00;
      uint8_t max = 0x00;

      bool operator==(const Range& other) const = default;
      bool operator!=(const Range& other) const = default;
    };
    std::array<Range, 12> data1_ranges;

    CreateItemMask() = default;
    CreateItemMask(const CreateItemMask& other) = default;
    CreateItemMask(CreateItemMask&& other) = default;
    CreateItemMask& operator=(const CreateItemMask& other) = default;
    CreateItemMask& operator=(CreateItemMask&& other) = default;
    bool operator==(const CreateItemMask& other) const = default;
    bool operator!=(const CreateItemMask& other) const = default;

    explicit CreateItemMask(const std::string& s); // Inverse of str()
    std::string str() const;
    inline phosg::JSON json() const {
      return this->str();
    }

    bool match(const ItemData& item) const;
    uint32_t primary_identifier() const; // Raises if any of data1[0-2] are ambiguous
  };

  uint32_t category_id = 0xFFFFFFFF;
  int64_t quest_number = -1;
  uint8_t download_type = 0;
  Episode episode = Episode::NONE;
  std::array<FloorAssignment, 0x12> floor_assignments;
  bool joinable = false;
  uint8_t max_players = 4;
  std::shared_ptr<const BattleRules> battle_rules;
  ssize_t challenge_stage_number = -1;
  ssize_t challenge_template_index = -1;
  float challenge_exp_multiplier = -1.0f;
  Difficulty challenge_difficulty = Difficulty::UNKNOWN;
  uint8_t description_flag = 0x00;
  std::shared_ptr<const ResourceDASM::Expression::Node> available_expression;
  std::shared_ptr<const ResourceDASM::Expression::Node> enabled_expression;
  std::string common_item_set_name; // blank = use default
  std::string rare_item_set_name; // blank = use default
  uint8_t allowed_drop_modes = 0x00; // 0 = use server default
  ServerDropMode default_drop_mode = ServerDropMode::CLIENT; // Ignored if allowed_drop_modes == 0
  bool allow_start_from_chat_command = false;
  int16_t lock_status_register = -1;
  std::unordered_map<uint32_t, uint32_t> enemy_exp_overrides;
  bool enable_schtserv_commands = false;

  // Extra header fields (only used on BB)
  std::vector<CreateItemMask> create_item_mask_entries;
  std::vector<uint16_t> solo_unlock_flags;

  static std::unordered_map<uint32_t, uint32_t> parse_enemy_exp_overrides(const phosg::JSON& json);
  static inline uint32_t exp_override_key(Difficulty difficulty, uint8_t floor, EnemyType enemy_type) {
    return (static_cast<uint32_t>(difficulty) << 24) |
        (static_cast<uint32_t>(floor) << 16) |
        static_cast<uint32_t>(enemy_type);
  }

  void apply_json_overrides(const phosg::JSON& json);

  void assign_default_floors();
  std::array<uint8_t, 0x12> get_floor_to_area() const;

  void merge_bb_fields_from(const QuestGlobalMetadata& other);
  void assert_compatible(const QuestGlobalMetadata& other) const;

  phosg::JSON json() const;
};

struct QuestVariantMetadata {
  Version version;
  Language language;

  std::string name;
  std::string short_description;
  std::string long_description;
  size_t text_offset;
  size_t label_table_offset;
  size_t total_size;

  std::string preamble;

  // Unknown header fields. These are not used by the client, so they are not required to match across quest versions;
  // however, we still parse them in case we later discover that they had some server-side meaning.
  uint16_t header_unknown_a1 = 0xFFFF; // All versions
  uint16_t header_unknown_a2 = 0xFFFF; // All versions
  uint8_t header_unknown_a4 = 0; // BB only
  uint32_t header_unknown_a5 = 0; // BB only

  bool operator==(const QuestVariantMetadata& other) const = default;
  bool operator!=(const QuestVariantMetadata& other) const = default;

  void apply_json_overrides(const phosg::JSON& json);

  phosg::JSON json() const;
};
