#include "QuestMetadata.hh"

phosg::JSON QuestGlobalMetadata::FloorAssignment::json() const {
  return phosg::JSON::dict({
      {"Floor", this->floor},
      {"Area", this->area},
      {"Type", this->type},
      {"LayoutVariation", this->layout_var},
      {"EntitiesVariation", this->entities_var},
  });
}

std::string QuestGlobalMetadata::FloorAssignment::str() const {
  return std::format(
      "FloorAssignment(floor=0x{:02X}, area=0x{:02X}, type=0x{:02X}, layout_var=0x{:02X}, entities_var=0x{:02X})",
      this->floor, this->area, this->type, this->layout_var, this->entities_var);
}

void QuestGlobalMetadata::apply_json_overrides(const phosg::JSON& json) {
  if (json.is_null()) {
    return;
  }
  try {
    this->description_flag = json.at("DescriptionFlag").as_int();
  } catch (const std::out_of_range&) {
  }
  try {
    this->available_expression = ResourceDASM::Expression::Node::parse(json.get_string("AvailableIf"));
  } catch (const std::out_of_range&) {
  }
  try {
    this->enabled_expression = ResourceDASM::Expression::Node::parse(json.get_string("EnabledIf"));
  } catch (const std::out_of_range&) {
  }
  try {
    this->allow_start_from_chat_command = json.get_bool("AllowStartFromChatCommand");
  } catch (const std::out_of_range&) {
  }
  try {
    this->joinable = json.get_bool("Joinable");
  } catch (const std::out_of_range&) {
  }
  try {
    this->lock_status_register = json.get_int("LockStatusRegister");
  } catch (const std::out_of_range&) {
  }
  try {
    this->enemy_exp_overrides = QuestGlobalMetadata::parse_enemy_exp_overrides(json.at("EnemyEXPOverrides"));
  } catch (const std::out_of_range&) {
  }
  try {
    this->common_item_set_name = json.at("CommonItemSetName").as_string();
  } catch (const std::out_of_range&) {
  }
  try {
    this->rare_item_set_name = json.at("RareItemSetName").as_string();
  } catch (const std::out_of_range&) {
  }
  try {
    this->allowed_drop_modes = json.at("AllowedDropModes").as_int();
  } catch (const std::out_of_range&) {
  }
  try {
    this->default_drop_mode = phosg::enum_for_name<ServerDropMode>(json.at("DefaultDropMode").as_string());
  } catch (const std::out_of_range&) {
  }
  try {
    this->enable_schtserv_commands = json.at("EnableSchtservCommands").as_bool();
  } catch (const std::out_of_range&) {
  }
}

void QuestGlobalMetadata::assign_default_floors() {
  for (size_t z = 0; z < 0x12; z++) {
    auto& fa = this->floor_assignments[z];
    fa.floor = z;
    // Note: GC NTE doesn't support Episode 2 quests (it doesn't have set_episode or delayed_switch_episode), so we
    // just use the BB default areas, which fully match all versions except GC NTE (and match GC NTE in Episode 1)
    fa.area = SetDataTableBase::default_floor_to_area(Version::BB_V4, this->episode)[z];
    fa.type = 0;
    fa.layout_var = 0;
    fa.entities_var = 0;
  }
}

std::array<uint8_t, 0x12> QuestGlobalMetadata::get_floor_to_area() const {
  std::array<uint8_t, 0x12> ret;
  for (size_t z = 0; z < 0x12; z++) {
    ret[z] = this->floor_assignments[z].area;
  }
  return ret;
}

void QuestGlobalMetadata::merge_bb_fields_from(const QuestGlobalMetadata& other) {
  if (this->create_item_mask_entries.empty() && !other.create_item_mask_entries.empty()) {
    this->create_item_mask_entries = other.create_item_mask_entries;
  }
  if (this->solo_unlock_flags.empty() && !other.solo_unlock_flags.empty()) {
    this->solo_unlock_flags = other.solo_unlock_flags;
  }
}

void QuestGlobalMetadata::assert_compatible(const QuestGlobalMetadata& other) const {
  if (this->quest_number != other.quest_number) {
    throw std::runtime_error(std::format(
        "incorrect quest number (existing: {:08X}, new: {:08X})", this->quest_number, other.quest_number));
  }
  if (this->episode != other.episode) {
    throw std::runtime_error(std::format(
        "quest variant is in a different episode (existing: {}, new: {})",
        phosg::name_for_enum(this->episode), phosg::name_for_enum(other.episode)));
  }
  for (size_t z = 0; z < this->floor_assignments.size(); z++) {
    const auto& this_fa = this->floor_assignments[z];
    const auto& other_fa = other.floor_assignments[z];
    if (this_fa.area != other_fa.area) {
      throw std::runtime_error(std::format(
          "quest variant has different area on floor 0x{:02X} (existing: {}, new: {})",
          z, this_fa.str(), other_fa.str()));
    }
  }
  if (this->joinable != other.joinable) {
    throw std::runtime_error(std::format(
        "quest variant has a different joinability state (existing: {}, new: {})",
        this->joinable ? "true" : "false", other.joinable ? "true" : "false"));
  }
  if (this->max_players != other.max_players) {
    throw std::runtime_error(std::format(
        "quest variant has a different maximum player count (existing: {}, new: {})",
        this->max_players, other.max_players));
  }
  if (!this->battle_rules != !other.battle_rules) {
    throw std::runtime_error(std::format(
        "quest variant has a different battle rules presence state (existing: {}, new: {})",
        this->battle_rules ? "present" : "absent", other.battle_rules ? "present" : "absent"));
  }
  if (this->battle_rules && (*this->battle_rules != *other.battle_rules)) {
    std::string existing_str = this->battle_rules->json().serialize();
    std::string new_str = other.battle_rules->json().serialize();
    throw std::runtime_error(std::format(
        "quest variant has different battle rules (existing: {}, new: {})", existing_str, new_str));
  }
  if (this->challenge_stage_number != other.challenge_stage_number) {
    throw std::runtime_error(std::format(
        "quest variant has different challenge stage number (existing: {}, new: {})",
        this->challenge_stage_number, other.challenge_stage_number));
  }
  if (this->challenge_template_index != other.challenge_template_index) {
    throw std::runtime_error(std::format(
        "quest variant has different challenge template index (existing: {}, new: {})",
        this->challenge_template_index, other.challenge_template_index));
  }
  if (this->challenge_exp_multiplier != other.challenge_exp_multiplier) {
    throw std::runtime_error(std::format(
        "quest variant has different challenge EXP multiplier (existing: {}, new: {})",
        this->challenge_exp_multiplier, other.challenge_exp_multiplier));
  }
  if (this->challenge_difficulty != other.challenge_difficulty) {
    throw std::runtime_error(std::format(
        "quest variant has different challenge difficulty (existing: {}, new: {})",
        phosg::name_for_enum(this->challenge_difficulty), phosg::name_for_enum(other.challenge_difficulty)));
  }
  if (this->description_flag != other.description_flag) {
    throw std::runtime_error(std::format(
        "quest variant has different description flag (existing: {:02X}, new: {:02X})",
        this->description_flag, other.description_flag));
  }
  if (!this->available_expression != !other.available_expression) {
    throw std::runtime_error(std::format(
        "quest variant has available expression but root quest does not, or vice versa (existing: {}, new: {})",
        this->available_expression ? "present" : "absent", other.available_expression ? "present" : "absent"));
  }
  if (this->available_expression && *this->available_expression != *other.available_expression) {
    std::string existing_str = this->available_expression->str();
    std::string new_str = other.available_expression->str();
    throw std::runtime_error(std::format(
        "quest variant has a different available expression (existing: {}, new: {})", existing_str, new_str));
  }
  if (!this->enabled_expression != !other.enabled_expression) {
    throw std::runtime_error(std::format(
        "quest variant has enabled expression but root quest does not, or vice versa (existing: {}, new: {})",
        this->enabled_expression ? "present" : "absent", other.enabled_expression ? "present" : "absent"));
  }
  if (this->enabled_expression && *this->enabled_expression != *other.enabled_expression) {
    std::string existing_str = this->enabled_expression->str();
    std::string new_str = other.enabled_expression->str();
    throw std::runtime_error(std::format(
        "quest variant has a different enabled expression (existing: {}, new: {})", existing_str, new_str));
  }
  if (this->common_item_set_name != other.common_item_set_name) {
    throw std::runtime_error(std::format(
        "quest variant has different common table name (existing: {}, new: {})",
        this->common_item_set_name, other.common_item_set_name));
  }
  if (this->rare_item_set_name != other.rare_item_set_name) {
    throw std::runtime_error(std::format(
        "quest variant has different rare table name (existing: {}, new: {})",
        this->rare_item_set_name, other.rare_item_set_name));
  }
  if (this->allowed_drop_modes != other.allowed_drop_modes) {
    throw std::runtime_error(std::format(
        "quest variant has different allowed drop modes (existing: {:02X}, new: {:02X})",
        this->allowed_drop_modes, other.allowed_drop_modes));
  }
  if (this->default_drop_mode != other.default_drop_mode) {
    throw std::runtime_error(std::format("quest variant has different default drop mode (existing: {}, new: {})",
        phosg::name_for_enum(this->default_drop_mode), phosg::name_for_enum(other.default_drop_mode)));
  }
  if (this->allow_start_from_chat_command != other.allow_start_from_chat_command) {
    throw std::runtime_error(std::format(
        "quest variant has a different allow_start_from_chat_command state (existing: {}, new: {})",
        this->allow_start_from_chat_command ? "true" : "false",
        other.allow_start_from_chat_command ? "true" : "false"));
  }
  if (this->lock_status_register != other.lock_status_register) {
    throw std::runtime_error(std::format(
        "quest variant has a different lock status register (existing: {:04X}, new: {:04X})",
        this->lock_status_register, other.lock_status_register));
  }
  if (this->enemy_exp_overrides != other.enemy_exp_overrides) {
    throw std::runtime_error("quest variant has different enemy EXP overrides");
  }
  if (this->enable_schtserv_commands != other.enable_schtserv_commands) {
    throw std::runtime_error(std::format(
        "quest variant has different value for enable_schtserv_commands (existing: {}, new: {})",
        this->enable_schtserv_commands ? "true" : "false", other.enable_schtserv_commands ? "true" : "false"));
  }
  if (!this->create_item_mask_entries.empty() && !other.create_item_mask_entries.empty() &&
      (this->create_item_mask_entries != other.create_item_mask_entries)) {
    std::string this_str, other_str;
    for (const auto& item : this->create_item_mask_entries) {
      if (!this_str.empty()) {
        this_str += ", ";
      }
      this_str += item.str();
    }
    for (const auto& item : other.create_item_mask_entries) {
      if (!other_str.empty()) {
        other_str += ", ";
      }
      other_str += item.str();
    }
    throw std::runtime_error(std::format(
        "quest variant has a different set of create item masks (existing: {}, new: {})", this_str, other_str));
  }
  if (!this->solo_unlock_flags.empty() && !other.solo_unlock_flags.empty() &&
      (this->solo_unlock_flags != other.solo_unlock_flags)) {
    throw std::runtime_error(std::format("quest variant has a different set of solo unlock flags"));
  }
}

phosg::JSON QuestGlobalMetadata::json() const {
  auto enemy_exp_overrides_json = phosg::JSON::dict();
  for (const auto& [key, exp_override] : this->enemy_exp_overrides) {
    auto difficulty = static_cast<Difficulty>((key >> 24) & 3);
    auto floor = static_cast<uint8_t>((key >> 16) & 0xFF);
    auto enemy_type = static_cast<EnemyType>(key & 0xFFFF);
    auto key_str = std::format(
        "{}:0x{:02X}:{}", phosg::name_for_enum(difficulty), floor, phosg::name_for_enum(enemy_type));
    enemy_exp_overrides_json.emplace(key_str, exp_override);
  }

  return phosg::JSON::dict({
      {"CategoryID", this->category_id},
      {"QuestNumber", this->quest_number},
      {"DownloadType", this->download_type},
      {"Episode", phosg::name_for_enum(this->episode)},
      {"FloorAssignments", this->floor_assignments},
      {"Joinable", this->joinable},
      {"MaxPlayers", this->max_players},
      {"BattleRules", this->battle_rules ? this->battle_rules->json() : phosg::JSON(nullptr)},
      {"ChallengeStageNumber", (this->challenge_stage_number >= 0) ? this->challenge_stage_number : phosg::JSON(nullptr)},
      {"ChallengeTemplateIndex", (this->challenge_template_index >= 0) ? this->challenge_template_index : phosg::JSON(nullptr)},
      {"ChallengeEXPMultiplier", (this->challenge_exp_multiplier >= 0) ? this->challenge_exp_multiplier : phosg::JSON(nullptr)},
      {"ChallengeDifficulty", (this->challenge_difficulty != Difficulty::UNKNOWN) ? phosg::name_for_enum(this->challenge_difficulty) : phosg::JSON(nullptr)},
      {"DescriptionFlag", this->description_flag},
      {"AvailableExpression", this->available_expression ? this->available_expression->str() : phosg::JSON(nullptr)},
      {"EnabledExpression", this->available_expression ? this->available_expression->str() : phosg::JSON(nullptr)},
      {"CommonItemSetName", this->common_item_set_name.empty() ? phosg::JSON(nullptr) : this->common_item_set_name},
      {"RareItemSetName", this->rare_item_set_name.empty() ? phosg::JSON(nullptr) : this->rare_item_set_name},
      {"AllowedDropModes", this->allowed_drop_modes},
      {"DefaultDropMode", phosg::name_for_enum(this->default_drop_mode)},
      {"AllowStartFromChatCommand", this->allow_start_from_chat_command},
      {"LockStatusRegister", (this->lock_status_register >= 0) ? this->lock_status_register : phosg::JSON(nullptr)},
      {"EnemyEXPOverrides", std::move(enemy_exp_overrides_json)},
      {"CreateItemMasks", this->create_item_mask_entries},
      {"SoloUnlockFlags", this->solo_unlock_flags},
  });
}

QuestGlobalMetadata::CreateItemMask::CreateItemMask(const std::string& s) {
  phosg::StringReader r(s);
  // Ignore all whitespace
  auto get_ch = [&]() -> char {
    char ch = r.get_s8();
    while ((ch == ' ') || (ch == '\t')) {
      ch = r.get_s8();
    }
    return ch;
  };
  for (size_t z = 0; z < 12 && !r.eof(); z++) {
    auto& range = this->data1_ranges[z];
    char c = get_ch();
    if (c == '[') {
      c = get_ch();
      range.min = (phosg::value_for_hex_char(c) << 4) | phosg::value_for_hex_char(get_ch());
      if (get_ch() != '-') {
        throw std::runtime_error("invalid range spec");
      }
      c = get_ch();
      range.max = (phosg::value_for_hex_char(c) << 4) | phosg::value_for_hex_char(get_ch());
      if (get_ch() != ']') {
        throw std::runtime_error("invalid range spec");
      }
    } else {
      range.min = (phosg::value_for_hex_char(c) << 4) | phosg::value_for_hex_char(get_ch());
      range.max = range.min;
    }
  }
}

std::string QuestGlobalMetadata::CreateItemMask::str() const {
  std::string ret;
  for (size_t z = 0; z < 12; z++) {
    const auto& r = this->data1_ranges[z];
    if (r.min == r.max) {
      ret += std::format("{:02X}", r.min);
    } else {
      ret += std::format("[{:02X}-{:02X}]", r.min, r.max);
    }
  }
  return ret;
}

bool QuestGlobalMetadata::CreateItemMask::match(const ItemData& item) const {
  for (size_t z = 0; z < 12; z++) {
    const auto& r = this->data1_ranges[z];
    uint8_t v = item.data1[z];
    if (v < r.min || v > r.max) {
      return false;
    }
  }
  return true;
}

uint32_t QuestGlobalMetadata::CreateItemMask::primary_identifier() const {
  uint32_t ret = 0;
  for (size_t z = 0; z < 3; z++) {
    const auto& r = this->data1_ranges[z];
    if (r.min != r.max) {
      throw std::runtime_error("create item mask is ambiguous; cannot compute primary identifier");
    }
    ret = (ret << 8) | r.min;
  }
  return ret << 8;
}

std::unordered_map<uint32_t, uint32_t> QuestGlobalMetadata::parse_enemy_exp_overrides(const phosg::JSON& json) {
  try {
    std::unordered_map<uint32_t, uint32_t> ret;
    for (const auto& [key, exp_value_json] : json.as_dict()) {
      // Key is like "Difficulty:Floor:EnemyType" or "Difficulty:EnemyType"
      auto key_tokens = phosg::split(key, ':');

      static const std::unordered_map<std::string, Difficulty> difficulty_keys{
          {"Normal", Difficulty::NORMAL},
          {"Hard", Difficulty::HARD},
          {"VeryHard", Difficulty::VERY_HARD},
          {"Ultimate", Difficulty::ULTIMATE}};

      Difficulty difficulty = Difficulty::NORMAL;
      EnemyType enemy_type = EnemyType::UNKNOWN;
      uint8_t floor = 0xFF;
      if (key_tokens.size() == 2) {
        enemy_type = phosg::enum_for_name<EnemyType>(key_tokens[1]);
      } else if (key_tokens.size() == 3) {
        floor = stoul(key_tokens[1], nullptr, 0);
        enemy_type = phosg::enum_for_name<EnemyType>(key_tokens[2]);
      } else {
        throw std::runtime_error("malformatted key: " + key);
      }
      difficulty = difficulty_keys.at(key_tokens[0]);
      if (floor == 0xFF) {
        for (size_t floor = 0; floor < 0x12; floor++) {
          ret.emplace(QuestGlobalMetadata::exp_override_key(difficulty, floor, enemy_type), exp_value_json->as_int());
        }
      } else {
        ret.emplace(QuestGlobalMetadata::exp_override_key(difficulty, floor, enemy_type), exp_value_json->as_int());
      }
    }
    return ret;

  } catch (const std::exception& e) {
    throw std::runtime_error(std::format("invalid enemy EXP overrides: ", e.what()));
  }
}

void QuestVariantMetadata::apply_json_overrides(const phosg::JSON& json) {
  if (json.is_null()) {
    return;
  }
  try {
    this->preamble = phosg::parse_data_string(json.at("Preamble").as_string());
  } catch (const std::out_of_range&) {
  }
}

phosg::JSON QuestVariantMetadata::json() const {
  return phosg::JSON::dict({
      {"Version", phosg::name_for_enum(this->version)},
      {"Language", phosg::name_for_enum(this->language)},
      {"Name", this->name},
      {"ShortDescription", this->short_description},
      {"LongDescription", this->long_description},
      {"Preamble", phosg::format_data_string(this->preamble)},
      {"ScriptTextOffset", this->text_offset},
      {"ScriptLabelTableOffset", this->label_table_offset},
      {"ScriptTotalSize", this->total_size},
      {"HeaderUnknownA1", this->header_unknown_a1},
      {"HeaderUnknownA2", this->header_unknown_a2},
      {"HeaderUnknownA4", this->header_unknown_a4},
      {"HeaderUnknownA5", this->header_unknown_a5},
  });
}
