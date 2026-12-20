#include "BattleParamsIndex.hh"

#include <phosg/Filesystem.hh>
#include <phosg/Strings.hh>

#include "Loggers.hh"
#include "PSOEncryption.hh"
#include "StaticGameData.hh"

BattleParamsIndex::AttackData BattleParamsIndex::AttackData::from_json(const phosg::JSON& json) {
  return AttackData{
      json.get_int("MinATP", 0),
      json.get_int("MaxATP", 0),
      json.get_int("ATABonus", 0),
      json.get_int("UnknownA4", 0),
      json.get_float("DistanceX", 0),
      json.get_int("Angle", 0),
      json.get_float("DistanceY", 0),
      json.get_int("UnknownA8", 0),
      json.get_int("UnknownA9", 0),
      json.get_int("UnknownA10", 0),
      json.get_int("UnknownA11", 0),
      json.get_int("UnknownA12", 0),
      json.get_int("UnknownA13", 0),
      json.get_int("UnknownA14", 0),
      json.get_int("UnknownA15", 0),
      json.get_int("UnknownA16", 0),
  };
}
phosg::JSON BattleParamsIndex::AttackData::json() const {
  auto ret = phosg::JSON::dict();
  if (this->min_atp != 0) {
    ret.emplace("MinATP", this->min_atp.load());
  }
  if (this->max_atp != 0) {
    ret.emplace("MaxATP", this->max_atp.load());
  }
  if (this->ata_bonus != 0) {
    ret.emplace("ATABonus", this->ata_bonus.load());
  }
  if (this->unknown_a4 != 0) {
    ret.emplace("UnknownA4", this->unknown_a4.load());
  }
  if (this->distance_x != 0) {
    ret.emplace("DistanceX", this->distance_x.load());
  }
  if (this->angle != 0) {
    ret.emplace("Angle", this->angle.load());
  }
  if (this->distance_y != 0) {
    ret.emplace("DistanceY", this->distance_y.load());
  }
  if (this->unknown_a8 != 0) {
    ret.emplace("UnknownA8", this->unknown_a8.load());
  }
  if (this->unknown_a9 != 0) {
    ret.emplace("UnknownA9", this->unknown_a9.load());
  }
  if (this->unknown_a10 != 0) {
    ret.emplace("UnknownA10", this->unknown_a10.load());
  }
  if (this->unknown_a11 != 0) {
    ret.emplace("UnknownA11", this->unknown_a11.load());
  }
  if (this->unknown_a12 != 0) {
    ret.emplace("UnknownA12", this->unknown_a12.load());
  }
  if (this->unknown_a13 != 0) {
    ret.emplace("UnknownA13", this->unknown_a13.load());
  }
  if (this->unknown_a14 != 0) {
    ret.emplace("UnknownA14", this->unknown_a14.load());
  }
  if (this->unknown_a15 != 0) {
    ret.emplace("UnknownA15", this->unknown_a15.load());
  }
  if (this->unknown_a16 != 0) {
    ret.emplace("UnknownA16", this->unknown_a16.load());
  }
  return ret;
}

BattleParamsIndex::ResistData BattleParamsIndex::ResistData::from_json(const phosg::JSON& json) {
  return BattleParamsIndex::ResistData{
      json.get_int("EVPBonus", 0),
      json.get_int("EFR", 0),
      json.get_int("EIC", 0),
      json.get_int("ETH", 0),
      json.get_int("ELT", 0),
      json.get_int("EDK", 0),
      json.get_int("UnknownA6", 0),
      json.get_int("UnknownA7", 0),
      json.get_int("UnknownA8", 0),
      json.get_int("UnknownA9", 0),
      json.get_int("DFPBonus", 0),
  };
}
phosg::JSON BattleParamsIndex::ResistData::json() const {
  auto ret = phosg::JSON::dict();
  if (this->evp_bonus != 0) {
    ret.emplace("EVPBonus", this->evp_bonus.load());
  }
  if (this->efr != 0) {
    ret.emplace("EFR", this->efr.load());
  }
  if (this->eic != 0) {
    ret.emplace("EIC", this->eic.load());
  }
  if (this->eth != 0) {
    ret.emplace("ETH", this->eth.load());
  }
  if (this->elt != 0) {
    ret.emplace("ELT", this->elt.load());
  }
  if (this->edk != 0) {
    ret.emplace("EDK", this->edk.load());
  }
  if (this->unknown_a6 != 0) {
    ret.emplace("UnknownA6", this->unknown_a6.load());
  }
  if (this->unknown_a7 != 0) {
    ret.emplace("UnknownA7", this->unknown_a7.load());
  }
  if (this->unknown_a8 != 0) {
    ret.emplace("UnknownA8", this->unknown_a8.load());
  }
  if (this->unknown_a9 != 0) {
    ret.emplace("UnknownA9", this->unknown_a9.load());
  }
  if (this->dfp_bonus != 0) {
    ret.emplace("DFPBonus", this->dfp_bonus.load());
  }
  return ret;
}

BattleParamsIndex::MovementData BattleParamsIndex::MovementData::from_json(const phosg::JSON& json) {
  auto fparams = json.at("FParams").as<std::array<float, 6>>();
  auto iparams = json.at("IParams").as<std::array<int32_t, 6>>();
  return BattleParamsIndex::MovementData{
      fparams[0], fparams[1], fparams[2], fparams[3], fparams[4], fparams[5],
      iparams[0], iparams[1], iparams[2], iparams[3], iparams[4], iparams[5]};
}
phosg::JSON BattleParamsIndex::MovementData::json() const {
  return phosg::JSON::dict({
      {"FParams",
          phosg::JSON::list({
              this->fparam1.load(),
              this->fparam2.load(),
              this->fparam3.load(),
              this->fparam4.load(),
              this->fparam5.load(),
              this->fparam6.load(),
          })},
      {"IParams",
          phosg::JSON::list({
              this->iparam1.load(),
              this->iparam2.load(),
              this->iparam3.load(),
              this->iparam4.load(),
              this->iparam5.load(),
              this->iparam6.load(),
          })},
  });
}

BattleParamsIndex::Table BattleParamsIndex::Table::from_json(const phosg::JSON& json) {
  BattleParamsIndex::Table ret;
  for (Difficulty difficulty : ALL_DIFFICULTIES_V234) {
    const auto& diff_json = json.at(phosg::name_for_enum(difficulty));
    ret.stats[static_cast<size_t>(difficulty)] = diff_json.at("Stats").as<parray<PlayerStats, 0x60>>();
    ret.attack_data[static_cast<size_t>(difficulty)] = diff_json.at("AttackData").as<parray<AttackData, 0x60>>();
    ret.resist_data[static_cast<size_t>(difficulty)] = diff_json.at("ResistData").as<parray<ResistData, 0x60>>();
    ret.movement_data[static_cast<size_t>(difficulty)] = diff_json.at("MovementData").as<parray<MovementData, 0x60>>();
  }
  return ret;
}

phosg::JSON BattleParamsIndex::Table::json(Episode episode) const {
  auto ret = phosg::JSON::dict();
  for (Difficulty difficulty : ALL_DIFFICULTIES_V234) {
    auto stats_list_json = phosg::JSON::list();
    for (size_t z = 0; z < 0x60; z++) {
      auto stats_json = this->stats_for_index(difficulty, z).json();
      stats_json.emplace("Index", z);
      stats_json.emplace("Enemies", enemy_types_for_battle_param_stats_index(episode, z));
      stats_list_json.emplace_back(std::move(stats_json));
    }
    auto attack_data_list_json = phosg::JSON::list();
    for (size_t z = 0; z < 0x60; z++) {
      auto attack_data_json = this->attack_data_for_index(difficulty, z).json();
      attack_data_json.emplace("Index", z);
      attack_data_json.emplace("Enemies", enemy_types_for_battle_param_attack_data_index(episode, z));
      attack_data_list_json.emplace_back(std::move(attack_data_json));
    }
    auto resist_data_list_json = phosg::JSON::list();
    for (size_t z = 0; z < 0x60; z++) {
      auto resist_data_json = this->resist_data_for_index(difficulty, z).json();
      resist_data_json.emplace("Index", z);
      resist_data_json.emplace("Enemies", enemy_types_for_battle_param_resist_data_index(episode, z));
      resist_data_list_json.emplace_back(std::move(resist_data_json));
    }
    auto movement_data_list_json = phosg::JSON::list();
    for (size_t z = 0; z < 0x60; z++) {
      auto movement_data_json = this->movement_data_for_index(difficulty, z).json();
      movement_data_json.emplace("Index", z);
      movement_data_json.emplace("Enemies", enemy_types_for_battle_param_movement_data_index(episode, z));
      movement_data_list_json.emplace_back(std::move(movement_data_json));
    }
    ret.emplace(
        phosg::name_for_enum(difficulty),
        phosg::JSON::dict({
            {"Stats", std::move(stats_list_json)},
            {"AttackData", std::move(attack_data_list_json)},
            {"ResistData", std::move(resist_data_list_json)},
            {"MovementData", std::move(movement_data_list_json)},
        }));
  }
  return ret;
}

void BattleParamsIndex::Table::print(FILE* stream, Episode episode) const {
  phosg::fwrite_fmt(stream, "========== STATS\n");
  for (Difficulty difficulty : ALL_DIFFICULTIES_V234) {
    phosg::fwrite_fmt(stream, "{} ZZ   ATP   PSV   EVP    HP   DFP   ATA   LCK   ESP   EXP  DIFF  NAMES\n",
        abbreviation_for_difficulty(difficulty));
    for (size_t z = 0; z < 0x60; z++) {
      const auto& e = this->stats[static_cast<size_t>(difficulty)][z];
      phosg::fwrite_fmt(stream, "  {:02X} ", z);
      std::string names_str;
      for (auto type : enemy_types_for_battle_param_stats_index(episode, z)) {
        if (!names_str.empty()) {
          names_str += ", ";
        }
        names_str += phosg::name_for_enum(type);
      }
      phosg::fwrite_fmt(stream,
          "{:5} {:5} {:5} {:5} {:5} {:5} {:5} {:5} {:5} {:5}  {}",
          e.char_stats.atp, e.char_stats.mst, e.char_stats.evp, e.char_stats.hp, e.char_stats.dfp, e.char_stats.ata,
          e.char_stats.lck, e.esp, e.exp, e.meseta, names_str);
      fputc('\n', stream);
    }
  }

  phosg::fwrite_fmt(stream, "========== ATTACK DATA\n");
  for (Difficulty difficulty : ALL_DIFFICULTIES_V234) {
    phosg::fwrite_fmt(stream, "{} ZZ ATP- ATP+ ATA- -A4- -DIST-X- -ANGLE-- -DIST-Y- -A8- -A9- A10- A11- --A12--- --A13--- --A14--- --A15--- --A16---\n",
        abbreviation_for_difficulty(difficulty));
    for (size_t z = 0; z < 0x60; z++) {
      const auto& e = this->attack_data[static_cast<size_t>(difficulty)][z];
      phosg::fwrite_fmt(stream,
          "  {:02X} {:04X} {:04X} {:04X} {:04X} {:8.3f} {:08X} {:8.3f} {:04X} {:04X} {:04X} {:04X} {:08X} {:08X} {:08X} {:08X} {:08X}",
          z, e.min_atp, e.max_atp, e.ata_bonus, e.unknown_a4, e.distance_x, e.angle, e.distance_y, e.unknown_a8,
          e.unknown_a9, e.unknown_a10, e.unknown_a11, e.unknown_a12, e.unknown_a13, e.unknown_a14, e.unknown_a15,
          e.unknown_a16);
      fputc('\n', stream);
    }
  }

  phosg::fwrite_fmt(stream, "========== RESIST DATA\n");
  for (Difficulty difficulty : ALL_DIFFICULTIES_V234) {
    phosg::fwrite_fmt(stream, "{} ZZ EVP- EFR- EIC- ETH- ELT- EDK- ---A6--- ---A7--- ---A8--- ---A9--- --DFP---\n",
        abbreviation_for_difficulty(difficulty));
    for (size_t z = 0; z < 0x60; z++) {
      const auto& e = this->resist_data[static_cast<size_t>(difficulty)][z];
      phosg::fwrite_fmt(stream,
          "  {:02X} {:04X} {:04X} {:04X} {:04X} {:04X} {:04X} {:08X} {:08X} {:08X} {:08X} {:08X}",
          z, e.evp_bonus, e.efr, e.eic, e.eth, e.elt, e.edk, e.unknown_a6, e.unknown_a7, e.unknown_a8, e.unknown_a9,
          e.dfp_bonus);
      fputc('\n', stream);
    }
  }

  phosg::fwrite_fmt(stream, "========== MOVEMENT DATA\n");
  for (Difficulty difficulty : ALL_DIFFICULTIES_V234) {
    phosg::fwrite_fmt(stream, "{} ZZ FPARAM-1 FPARAM-2 FPARAM-3 FPARAM-4 FPARAM-5 FPARAM-6 IPARAM-1 IPARAM-2 IPARAM-3 IPARAM-4 IPARAM-5 IPARAM-6\n",
        abbreviation_for_difficulty(difficulty));
    for (size_t z = 0; z < 0x60; z++) {
      const auto& e = this->movement_data[static_cast<size_t>(difficulty)][z];
      phosg::fwrite_fmt(stream,
          "  {:02X} {:8.3f} {:8.3f} {:8.3f} {:8.3f} {:8.3f} {:8.3f} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}",
          z, e.fparam1, e.fparam2, e.fparam3, e.fparam4, e.fparam5, e.fparam6,
          e.iparam1, e.iparam2, e.iparam3, e.iparam4, e.iparam5, e.iparam6);
      fputc('\n', stream);
    }
  }
}

phosg::JSON BattleParamsIndex::json() const {
  return phosg::JSON::dict({
      {"Episode1-Online", this->get_table(false, Episode::EP1).json(Episode::EP1)},
      {"Episode2-Online", this->get_table(false, Episode::EP2).json(Episode::EP2)},
      {"Episode4-Online", this->get_table(false, Episode::EP4).json(Episode::EP4)},
      {"Episode1-Solo", this->get_table(true, Episode::EP1).json(Episode::EP1)},
      {"Episode2-Solo", this->get_table(true, Episode::EP2).json(Episode::EP2)},
      {"Episode4-Solo", this->get_table(true, Episode::EP4).json(Episode::EP4)},
  });
}

JSONBattleParamsIndex::JSONBattleParamsIndex(const phosg::JSON& json) {
  this->tables[0][0] = Table::from_json(json.at("Episode1-Online"));
  this->tables[0][1] = Table::from_json(json.at("Episode2-Online"));
  this->tables[0][2] = Table::from_json(json.at("Episode4-Online"));
  this->tables[1][0] = Table::from_json(json.at("Episode1-Solo"));
  this->tables[1][1] = Table::from_json(json.at("Episode2-Solo"));
  this->tables[1][2] = Table::from_json(json.at("Episode4-Solo"));
}

const BattleParamsIndex::Table& JSONBattleParamsIndex::get_table(bool solo, Episode episode) const {
  switch (episode) {
    case Episode::EP1:
      return this->tables[!!solo][0];
    case Episode::EP2:
      return this->tables[!!solo][1];
    case Episode::EP4:
      return this->tables[!!solo][2];
    default:
      throw std::invalid_argument("invalid episode");
  }
}

BinaryBattleParamsIndex::BinaryBattleParamsIndex(
    std::shared_ptr<const std::string> data_on_ep1,
    std::shared_ptr<const std::string> data_on_ep2,
    std::shared_ptr<const std::string> data_on_ep4,
    std::shared_ptr<const std::string> data_off_ep1,
    std::shared_ptr<const std::string> data_off_ep2,
    std::shared_ptr<const std::string> data_off_ep4) {
  this->files[0][0].data = data_on_ep1;
  this->files[0][1].data = data_on_ep2;
  this->files[0][2].data = data_on_ep4;
  this->files[1][0].data = data_off_ep1;
  this->files[1][1].data = data_off_ep2;
  this->files[1][2].data = data_off_ep4;

  for (uint8_t is_solo = 0; is_solo < 2; is_solo++) {
    for (uint8_t episode = 0; episode < 3; episode++) {
      auto& file = this->files[is_solo][episode];
      if (file.data->size() < sizeof(Table)) {
        throw std::runtime_error(std::format(
            "battle params table size is incorrect (expected {:X} bytes, have {:X} bytes; is_solo={}, episode={})",
            sizeof(Table), file.data->size(), is_solo, episode));
      }
      file.table = reinterpret_cast<const Table*>(file.data->data());
    }
  }
}

const BattleParamsIndex::Table& BinaryBattleParamsIndex::get_table(bool solo, Episode episode) const {
  switch (episode) {
    case Episode::EP1:
      return *this->files[!!solo][0].table;
    case Episode::EP2:
      return *this->files[!!solo][1].table;
    case Episode::EP4:
      return *this->files[!!solo][2].table;
    default:
      throw std::invalid_argument("invalid episode");
  }
}
