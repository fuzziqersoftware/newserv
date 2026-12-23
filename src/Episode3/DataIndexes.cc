#include "DataIndexes.hh"

#include <stdint.h>

#include <array>
#include <chrono>
#include <deque>
#include <filesystem>
#include <phosg/Filesystem.hh>
#include <phosg/Random.hh>
#include <phosg/Time.hh>

#include "../CommonFileFormats.hh"
#include "../Compression.hh"
#include "../Loggers.hh"
#include "../PSOEncryption.hh"
#include "../QuestIndex.hh" // For decode_gci_data
#include "../Text.hh"

namespace Episode3 {

const char* name_for_environment_number(uint8_t environment_number) {
  static constexpr std::array<const char*, 0x1C> names = {
      "Unguis Lapis",
      "Nebula Montana 1",
      "Lupus Silva 1",
      "Lupus Silva 2",
      "Molae Venti",
      "Nebula Montana 2",
      "Tener Sinus",
      "Mortis Fons",
      "Morgue (destroyed)",
      "Tower of Caelum",
      "MapMan",
      "Cyber",
      "Morgue (not destroyed)",
      "Castor/Pollux map",
      "Dolor Odor",
      "Ravum Aedes Sacra",
      "Amplum Umbra map",
      "Via Tubus",
      "Morgue",
      "TCardDemo",
      "unknown",
      "unknown",
      "Battle Results",
      "Game Over",
      "Staff roll",
      "View Battle waiting room",
      "TCard00_Select",
      "blank",
  };
  if (environment_number >= names.size()) {
    return "unknown";
  }
  return names[environment_number];
}

const char* name_for_link_color(uint8_t color) {
  switch (color) {
    case 1:
      return "blue"; // HP halver
    case 2:
      return "red"; // Physical attacks
    case 3:
      return "yellow"; // Techniques
    case 4:
      return "brown"; // Leukon Knight
    case 5:
      return "orange"; // Penetrate/confuse
    case 6:
      return "purple"; // Instant death
    case 7:
      return "white"; // Castor
    case 8:
      return "gray"; // Pollux
    case 9:
      return "green"; // Status effects
    default:
      throw std::invalid_argument("unknown color");
  }
}

phosg::JSON json_for_link_colors(const parray<uint8_t, 8>& colors) {
  phosg::JSON ret = phosg::JSON::list();
  for (size_t z = 0; z < colors.size(); z++) {
    if (colors[z]) {
      ret.emplace_back(name_for_link_color(colors[z]));
    }
  }
  return ret;
}

Location::Location() : Location(0, 0) {}
Location::Location(uint8_t x, uint8_t y) : Location(x, y, Direction::RIGHT) {}
Location::Location(uint8_t x, uint8_t y, Direction direction)
    : x(x),
      y(y),
      direction(direction),
      unused(0) {}

bool Location::operator==(const Location& other) const {
  return (this->x == other.x) && (this->y == other.y) &&
      (this->direction == other.direction) && (this->unused == other.unused);
}
bool Location::operator!=(const Location& other) const {
  return !this->operator==(other);
}

std::string Location::str() const {
  return std::format("Location[x={}, y={}, dir={}:{}, u={}]",
      this->x, this->y, static_cast<uint8_t>(this->direction), phosg::name_for_enum(this->direction), this->unused);
}

void Location::clear() {
  this->x = 0;
  this->y = 0;
  this->direction = Direction::RIGHT;
  this->unused = 0;
}

void Location::clear_FF() {
  this->x = 0xFF;
  this->y = 0xFF;
  this->direction = Direction::INVALID_FF;
  this->unused = 0xFF;
}

Direction turn_left(Direction d) {
  switch (d) {
    case Direction::RIGHT:
      return Direction::UP;
    case Direction::UP:
      return Direction::LEFT;
    case Direction::LEFT:
      return Direction::DOWN;
    case Direction::DOWN:
      return Direction::RIGHT;
    default:
      return Direction::INVALID_FF;
  }
}

Direction turn_right(Direction d) {
  switch (d) {
    case Direction::RIGHT:
      return Direction::DOWN;
    case Direction::UP:
      return Direction::RIGHT;
    case Direction::LEFT:
      return Direction::UP;
    case Direction::DOWN:
      return Direction::LEFT;
    default:
      return Direction::INVALID_FF;
  }
}

Direction turn_around(Direction d) {
  switch (d) {
    case Direction::RIGHT:
      return Direction::LEFT;
    case Direction::UP:
      return Direction::DOWN;
    case Direction::LEFT:
      return Direction::RIGHT;
    case Direction::DOWN:
      return Direction::UP;
    default:
      return Direction::INVALID_FF;
  }
}

bool card_class_is_tech_like(CardClass cc, bool is_nte) {
  // NTE does not consider BOSS_TECH to be a tech-like card class, but that's probably because that card class just
  // doesn't exist on NTE.
  return (cc == CardClass::TECH) || (cc == CardClass::PHOTON_BLAST) || (!is_nte && (cc == CardClass::BOSS_TECH));
}

struct ExprTokenDefinition {
  int32_t value;
  std::string token;
  std::string description;
};
static const std::vector<ExprTokenDefinition> expr_token_defs{
    {0x00, "f", "Number of FCs controlled by current SC"},
    {0x01, "d", "Die roll"},
    {0x02, "ap", "Attacker effective AP"},
    {0x03, "tp", "Attacker effective TP"},
    {0x04, "hp", "Current HP"},
    {0x05, "mhp", "Maximum HP"},
    {0x06, "dm", "Physical damage"},
    {0x07, "tdm", "Technique damage"},
    {0x08, "tf", "Number of SC\'s destroyed FCs"},
    {0x09, "ac", "Remaining ATK points"},
    {0x0A, "php", "Maximum HP"},
    {0x0B, "dc", "Die roll"},
    {0x0C, "cs", "Card set cost"},
    {0x0D, "a", "Number of FCs on all teams"},
    {0x0E, "kap", "Action cards AP"},
    {0x0F, "ktp", "Action cards TP"},
    {0x10, "dn", "Unknown: dn"},
    {0x11, "hf", "Number of item or creature cards in hand"},
    {0x12, "df", "Number of destroyed ally FCs (including SC\'s own)"},
    {0x13, "ff", "Number of ally FCs (including SC\'s own)"},
    {0x14, "ef", "Number of enemy FCs"},
    {0x15, "bi", "Number of Native FCs on either team"},
    {0x16, "ab", "Number of A.Beast FCs on either team"},
    {0x17, "mc", "Number of Machine FCs on either team"},
    {0x18, "dk", "Number of Dark FCs on either team"},
    {0x19, "sa", "Number of Sword-type items on either team"},
    {0x1A, "gn", "Number of Gun-type items on either team"},
    {0x1B, "wd", "Number of Cane-type items on either team"},
    {0x1C, "tt", "Physical damage"},
    {0x1D, "lv", "Dice boost"},
    {0x1E, "adm", "SC attack damage"},
    {0x1F, "ddm", "Attack bonus"},
    {0x20, "sat", "Number of Sword-type items on SC\'s team"},
    {0x21, "edm", "Target attack bonus"},
    {0x22, "ldm", "Last attack damage before defense"}, // Unused
    {0x23, "rdm", "Last attack damage"},
    {0x24, "fdm", "Final damage (after defense)"},
    {0x25, "ndm", "Unknown: ndm"}, // Unused
    {0x26, "ehp", "Attacker HP"},
};

static std::unordered_map<std::string, const ExprTokenDefinition*> generate_expr_token_defs_index() {
  std::unordered_map<std::string, const ExprTokenDefinition*> ret;
  for (const auto& def : expr_token_defs) {
    ret.emplace(def.token, &def);
  }
  return ret;
}

const ExprTokenDefinition& def_for_expr_token(const std::string& token) {
  static const auto index = generate_expr_token_defs_index();
  return *index.at(token);
}

static const std::vector<const char*> description_for_n_condition({
    /* n00 */ "Always true",
    /* n01 */ "Card is Hunters-side SC",
    /* n02 */ "Destroyed with a single attack",
    /* n03 */ "Technique or PB action card was used",
    /* n04 */ "Attack has Pierce",
    /* n05 */ "Attack has Rampage",
    /* n06 */ "Native attribute",
    /* n07 */ "Altered Beast attribute",
    /* n08 */ "Machine attribute",
    /* n09 */ "Dark attribute",
    /* n10 */ "Sword-type item",
    /* n11 */ "Gun-type item",
    /* n12 */ "Cane-type item",
    /* n13 */ "Guard item or MAG",
    /* n14 */ "Story Character",
    /* n15 */ "Attacker does not use action cards",
    /* n16 */ "Aerial attribute",
    /* n17 */ "Same AP as opponent",
    /* n18 */ "Any target is an SC",
    /* n19 */ "Has Paralyzed condition",
    /* n20 */ "Has Frozen condition",
    /* n21 */ "Target is affected by Pierce",
    /* n22 */ "Target is affected by Rampage",
});

static const std::vector<const char*> description_for_p_target({
    /* p00 */ "(Invalid)",
    /* p01 */ "SC / FC who set the card",
    /* p02 */ "Attacking SC / FC",
    /* p03 */ "All item FCs from both teams within attack range", // Unused
    /* p04 */ "All action cards in the chain after this one", // Unused
    /* p05 */ "SC / FC who set the card", // Identical to p01
    /* p06 */ "Attacking card, or SC if attacking card is an item",
    /* p07 */ "Attacking card",
    /* p08 */ "FC\'s owner SC",
    /* p09 */ "All cards from both teams within attack range", // Unused
    /* p10 */ "All ally SCs and FCs",
    /* p11 */ "All ally FCs",
    /* p12 */ "All non-aerial FCs on both teams",
    /* p13 */ "All FCs on both teams that are Frozen",
    /* p14 */ "All FCs on both teams with <= 3 HP",
    /* p15 */ "All FCs on both teams",
    /* p16 */ "All FCs on both teams with >= 8 HP",
    /* p17 */ "This card",
    /* p18 */ "SC who equipped this card",
    /* p19 */ "All HU-class SCs", // Unused
    /* p20 */ "All RA-class SCs", // Unused
    /* p21 */ "All FO-class SCs", // Unused
    /* p22 */ "All characters (SCs & FCs) including this card", // TODO: But why does Shifta apply only to allies then?
    /* p23 */ "All characters (SCs & FCs) except this card",
    /* p24 */ "All FCs on both teams that have Paralysis",
    /* p25 */ "All aerial SCs and FCs", // Unused
    /* p26 */ "All cards not at maximum HP", // Unused
    /* p27 */ "All Native creatures", // Unused
    /* p28 */ "All Altered Beast creatures", // Unused
    /* p29 */ "All Machine creatures", // Unused
    /* p30 */ "All Dark creatures", // Unused
    /* p31 */ "All Sword-type items", // Unused
    /* p32 */ "All Gun-type items", // Unused
    /* p33 */ "All Cane-type items", // Unused
    /* p34 */ "All non-SC targets", // Unused
    /* p35 */ "All characters (SCs & FCs) within range", // Used for Explosion effect
    /* p36 */ "All ally SCs within range, but not the caster", // Resta
    /* p37 */ "All opponent FCs",
    /* p38 */ "All allies except items within range (and not this card)",
    /* p39 */ "All FCs that cost 4 or more points",
    /* p40 */ "All FCs that cost 3 or fewer points",
    /* p41 */ "All FCs next to attacker, and all of attacker\'s equipped items", // Unused
    /* p42 */ "Attacker during defense phase", // Only used by TP Defense
    /* p43 */ "Owner SC of defending FC during attack",
    /* p44 */ "SC\'s own creature FCs within range",
    /* p45 */ "Both attacker and defender", // Used for Snatch, which moves EXP from one to the other
    /* p46 */ "All SCs & FCs one space left or right of this card",
    /* p47 */ "FC\'s owner Boss SC", // Only used for Gibbles+ which explicitly mentions Boss SC, so it looks like this is p08 but for bosses
    /* p48 */ "Everything within range, including this card\'s user", // Madness
    /* p49 */ "All ally FCs within range except this card",
});

struct ConditionDescription {
  bool has_expr;
  const char* name;
  const char* description;
};

static const std::vector<ConditionDescription> description_for_condition_type{
    /* 0x00 */ {false, "NONE", nullptr},
    /* 0x01 */ {true, "AP_BOOST", "Temporarily increase AP"},
    /* 0x02 */ {false, "RAMPAGE", "Rampage"},
    /* 0x03 */ {true, "MULTI_STRIKE", "Duplicate attack N times"},
    /* 0x04 */ {true, "DAMAGE_MODIFIER_1", "Set attack damage / AP to N after action cards applied (step 1)"},
    /* 0x05 */ {false, "IMMOBILE", "Give Immobile condition"},
    /* 0x06 */ {false, "HOLD", "Give Hold condition"},
    /* 0x07 */ {false, "CANNOT_DEFEND", "Cannot defend"},
    /* 0x08 */ {true, "TP_BOOST", "Add N TP temporarily during attack"},
    /* 0x09 */ {true, "GIVE_DAMAGE", "Cause direct N HP loss"},
    /* 0x0A */ {false, "GUOM", "Give Guom condition"},
    /* 0x0B */ {false, "PARALYZE", "Give Paralysis condition"},
    /* 0x0C */ {false, "A_T_SWAP_0C", "Swap AP and TP temporarily"},
    /* 0x0D */ {false, "A_H_SWAP", "Swap AP and HP temporarily"},
    /* 0x0E */ {false, "PIERCE", "Attack SC directly even if they have items equipped"},
    /* 0x0F */ {false, "UNUSED_0F", nullptr},
    /* 0x10 */ {true, "HEAL", "Increase HP"},
    /* 0x11 */ {false, "RETURN_TO_HAND", "Return card to hand"},
    /* 0x12 */ {false, "SET_MV_COST_TO_0", "Movement costs nothing"},
    /* 0x13 */ {false, "UNUSED_13", nullptr},
    /* 0x14 */ {false, "ACID", "Give Acid condition"},
    /* 0x15 */ {false, "ADD_1_TO_MV_COST", "Add 1 to move costs"},
    /* 0x16 */ {true, "MIGHTY_KNUCKLE", "Temporarily increase AP, and set ATK dice to zero"},
    /* 0x17 */ {true, "UNIT_BLOW", "Temporarily increase AP by (expr) * number of this card set within phase"},
    /* 0x18 */ {false, "CURSE", "Give Curse condition"},
    /* 0x19 */ {false, "COMBO_AP", "Temporarily increase AP by number of this card set within phase"},
    /* 0x1A */ {false, "PIERCE_RAMPAGE_BLOCK", "Block attack if Pierce/Rampage (?)"},
    /* 0x1B */ {false, "ABILITY_TRAP", "Temporarily disable opponent abilities"},
    /* 0x1C */ {false, "FREEZE", "Give Freeze condition"},
    /* 0x1D */ {false, "ANTI_ABNORMALITY_1", "Cure all conditions"},
    /* 0x1E */ {false, "PHYSICAL_HALVE_HP", "Halves HP on physical attack"},
    /* 0x1F */ {false, "EXPLOSION", "Damage all SCs and FCs by number of this same card set * 2"},
    /* 0x20 */ {false, "LOW_COST_RAMPAGE", "Rampage affecting only FCs that cost 3 or less"},
    /* 0x21 */ {false, "HIGH_COST_RAMPAGE", "Rampage affecting only FCs that cost more than 3"},
    /* 0x22 */ {false, "SET_TP", "Set base TP to (expr)"},
    /* 0x23 */ {false, "RETURN_TO_DECK", "Cancel discard and move to bottom of deck instead"},
    /* 0x24 */ {false, "AERIAL", "Give Aerial status"},
    /* 0x25 */ {true, "AP_LOSS", "Make attacker temporarily lose N AP during defense"},
    /* 0x26 */ {true, "BONUS_FROM_LEADER", "Gain AP equal to the number of cards of type N on the field"},
    /* 0x27 */ {false, "FREE_MANEUVER", "Enable movement over occupied tiles"},
    /* 0x28 */ {false, "SCALE_MV_COST", "Multiply movement costs by a factor"},
    /* 0x29 */ {true, "CLONE", "Make setting this card free if at least one card of type N is already on the field"},
    /* 0x2A */ {true, "DEF_DISABLE_BY_COST", "Disable use of any defense cards costing between (N / 10) and (N % 10) points, inclusive"},
    /* 0x2B */ {true, "FILIAL", "Increase controlling SC\'s HP when this card is destroyed"},
    /* 0x2C */ {true, "SNATCH", "Steal N EXP during attack"},
    /* 0x2D */ {true, "HAND_DISRUPTER", "Discard N cards from hand immediately"},
    /* 0x2E */ {false, "DROP", "Give Drop condition"},
    /* 0x2F */ {false, "ACTION_DISRUPTER", "Destroy all action cards used by attacker"},
    /* 0x30 */ {true, "SET_HP", "Set HP to N"},
    /* 0x31 */ {false, "NATIVE_SHIELD", "Block attacks from Native creatures"},
    /* 0x32 */ {false, "A_BEAST_SHIELD", "Block attacks from A.Beast creatures"},
    /* 0x33 */ {false, "MACHINE_SHIELD", "Block attacks from Machine creatures"},
    /* 0x34 */ {false, "DARK_SHIELD", "Block attacks from Dark creatures"},
    /* 0x35 */ {false, "SWORD_SHIELD", "Block attacks from Sword items"},
    /* 0x36 */ {false, "GUN_SHIELD", "Block attacks from Gun items"},
    /* 0x37 */ {false, "CANE_SHIELD", "Block attacks from Cane items"},
    /* 0x38 */ {false, "SET_DEF_POINTS", "Set DEF dice value"},
    /* 0x39 */ {false, "DEFENDER2", nullptr}, // TODO: Describe this
    /* 0x3A */ {false, "DEFENDER", "Make attacks go to setter of this card instead of original target"},
    /* 0x3B */ {false, "SURVIVAL_DECOYS", "Redirect damage for multi-sided attack"},
    /* 0x3C */ {true, "GIVE_OR_TAKE_EXP", "Give N EXP, or take if N is negative"},
    /* 0x3D */ {false, "SET_AP", "Set base AP to (expr)"},
    /* 0x3E */ {false, "DEATH_COMPANION", "If this card has 1 or 2 HP, set its HP to N"},
    /* 0x3F */ {true, "EXP_DECOY", "If defender has EXP, lose EXP instead of getting damage when attacked"},
    /* 0x40 */ {true, "SET_MV", "Set MV to N"},
    /* 0x41 */ {true, "GROUP", "Temporarily increase AP by (expr) * number of this card on field, excluding itself"},
    /* 0x42 */ {false, "BERSERK", "User of this card receives the same damage as target, and isn\'t helped by target\'s defense cards"},
    /* 0x43 */ {false, "GUARD_CREATURE", "Attacks on controlling SC damage this card instead"},
    /* 0x44 */ {false, "TECH", "Technique cards cost 1 fewer ATK point"},
    /* 0x45 */ {false, "BIG_SWING", "Increase all attacking ATK costs by 1"},
    /* 0x46 */ {false, "IMMORTALITY", "Prevents cards with card ID (expr) from being destroyed at 0 HP"},
    /* 0x47 */ {false, "SHIELD_WEAPON", "Limit attacker\'s choice of target to guard items"},
    /* 0x48 */ {false, "ATK_DICE_BOOST", "Increase ATK dice roll by 1"},
    /* 0x49 */ {false, "COPY_CONDITIONS_TO_ATTACKER", nullptr},
    /* 0x4A */ {false, "MAJOR_PIERCE", "If SC has over half of max HP, attacks target SC instead of equipped items"},
    /* 0x4B */ {false, "HEAVY_PIERCE", "If SC has 3 or more items equipped, attacks target SC instead of equipped items"},
    /* 0x4C */ {false, "MAJOR_RAMPAGE", "If SC has over half of max HP, attacks target SC and all equipped items"},
    /* 0x4D */ {false, "HEAVY_RAMPAGE", "If SC has 3 or more items equipped, attacks target SC and all equipped items"},
    /* 0x4E */ {true, "AP_GROWTH", "Permanently increase AP"},
    /* 0x4F */ {true, "TP_GROWTH", "Permanently increase TP"},
    /* 0x50 */ {true, "REBORN", "If any card of type N is on the field, this card goes to the hand when destroyed instead of being discarded"},
    /* 0x51 */ {true, "COPY", "Temporarily set AP/TP to 100% percent (or 50% if N <= 50) of opponent\'s values"},
    /* 0x52 */ {false, "UNUSED_DICE_BOOST_MULTIPLIER", "Multiplies dice boost by (expr), but not implemented in engine"},
    /* 0x53 */ {true, "MISC_GUARDS", "Add N to card\'s defense value"},
    /* 0x54 */ {true, "AP_OVERRIDE", "Set AP to N temporarily"},
    /* 0x55 */ {true, "TP_OVERRIDE", "Set TP to N temporarily"},
    /* 0x56 */ {false, "RETURN", "Return card to hand on destruction instead of discarding"},
    /* 0x57 */ {false, "A_T_SWAP_PERM", "Permanently swap AP and TP"},
    /* 0x58 */ {false, "A_H_SWAP_PERM", "Permanently swap AP and HP"},
    /* 0x59 */ {true, "SLAYERS_ASSASSINS", "Temporarily increase AP during attack"},
    /* 0x5A */ {false, "ANTI_ABNORMALITY_2", "Block all abnormal conditions"},
    /* 0x5B */ {false, "FIXED_RANGE", "Use SC\'s range instead of weapon or attack card ranges"},
    /* 0x5C */ {false, "ELUDE", "SC does not lose HP when equipped items are destroyed"},
    /* 0x5D */ {false, "PARRY", "Forward attack to a random FC within one tile of original target, excluding attacker and original target"},
    /* 0x5E */ {false, "BLOCK_ATTACK", "Completely block attack"},
    /* 0x5F */ {false, "OVERRIDE_DAMAGE_BY_GIVER", nullptr},
    /* 0x60 */ {false, "OVERRIDE_DAMAGE_BY_CARD", nullptr},
    /* 0x61 */ {true, "COMBO_TP", "Gain TP equal to the number of cards of type N on the field"},
    /* 0x62 */ {true, "MISC_AP_BONUSES", "Temporarily increase AP"},
    /* 0x63 */ {true, "MISC_TP_BONUSES", "Temporarily increase TP"},
    /* 0x64 */ {false, "ATTACK_BONUS_IF_ALL_TARGETS_MATCH", nullptr},
    /* 0x65 */ {true, "MISC_DEFENSE_BONUSES", "Decrease damage"},
    /* 0x66 */ {true, "MOSTLY_HALFGUARDS", "Reduce damage from incoming attack"},
    /* 0x67 */ {false, "PERIODIC_FIELD", "Swap immunity to tech or physical attacks"},
    /* 0x68 */ {false, "FC_LIMIT_BY_COUNT", "Change FC limit from 8 ATK points total to 4 FCs total"},
    /* 0x69 */ {false, "FREE_SET", "Card can be set for free"},
    /* 0x6A */ {true, "MV_BONUS", "Increase MV"},
    /* 0x6B */ {true, "FORWARD_DAMAGE", "Give N damage back to attacker during defense (?) (TODO)"},
    /* 0x6C */ {true, "WEAK_SPOT_INFLUENCE", "Temporarily decrease AP"},
    /* 0x6D */ {true, "DAMAGE_MODIFIER_2", "Set attack damage / AP after action cards applied (step 2)"},
    /* 0x6E */ {true, "WEAK_HIT_BLOCK", "Block all attacks of N damage or less"},
    /* 0x6F */ {true, "AP_SILENCE", "Temporarily decrease AP of opponent"},
    /* 0x70 */ {true, "TP_SILENCE", "Temporarily decrease TP of opponent"},
    /* 0x71 */ {false, "A_T_SWAP", "Temporarily swap AP and TP"},
    /* 0x72 */ {true, "HALFGUARD", "Halve damage from attacks that would inflict N or more damage"},
    /* 0x73 */ {false, "STRONG_HIT_BLOCK", "Block all attacks of N damage or more"},
    /* 0x74 */ {true, "RAMPAGE_AP_LOSS", "Temporarily reduce AP"},
    /* 0x75 */ {false, "UNKNOWN_75", nullptr},
    /* 0x76 */ {false, "REFLECT", "Generate reverse attack"},
    /* 0x77 */ {false, "DESTROY_ATTACKER_AND_TARGETS", nullptr},
    /* 0x78 */ {false, "ANY", nullptr}, // Treated as "any condition" in find functions
    /* 0x79 */ {false, "UNKNOWN_79", nullptr},
    /* 0x7A */ {false, "UNKNOWN_7A", nullptr},
    /* 0x7B */ {false, "UNKNOWN_7B", nullptr},
    /* 0x7C */ {false, "UNKNOWN_7C", nullptr},
    /* 0x7D */ {false, "ATTACK_AMPLIFY_AND_NULLIFY", "Attacker: 1.5x damage; defender: full immunity"},
};

void CardDefinition::Stat::decode_code() {
  this->type = static_cast<Type>(this->code / 1000);
  int16_t value = this->code - (this->type * 1000);
  if (value != 999) {
    switch (this->type) {
      case Type::BLANK:
        this->stat = 0;
        break;
      case Type::STAT:
      case Type::PLUS_STAT:
      case Type::EQUALS_STAT:
        this->stat = value;
        break;
      case Type::MINUS_STAT:
        this->stat = -value;
        break;
      default:
        throw std::runtime_error("invalid card stat type");
    }
  } else {
    this->stat = 0;
    this->type = static_cast<Type>(this->type + 4);
  }
}

std::string CardDefinition::Stat::str() const {
  switch (this->type) {
    case Type::BLANK:
      return "-";
    case Type::STAT:
      return std::format("{}", this->stat);
    case Type::PLUS_STAT:
      return std::format("+{}", this->stat);
    case Type::MINUS_STAT:
      return std::format("-{}", -this->stat);
    case Type::EQUALS_STAT:
      return std::format("={}", this->stat);
    case Type::UNKNOWN:
      return "?";
    case Type::PLUS_UNKNOWN:
      return "+?";
    case Type::MINUS_UNKNOWN:
      return "-?";
    case Type::EQUALS_UNKNOWN:
      return "=?";
    default:
      return std::format("[{:02X} {:02X}]", static_cast<uint8_t>(this->type), this->stat);
  }
}

std::vector<CardDefinition::Effect::ExprToken> CardDefinition::Effect::ExprToken::parse(const char* expr) {
  using T = ExprToken::Type;

  std::vector<ExprToken> ret;
  while (*expr) {
    size_t ret_count = ret.size();
    switch (*expr) {
      case ' ':
        ret.emplace_back(ExprToken{.type = T::SPACE, .value = 0, .text = expr, .text_size = 1});
        break;
      case '+':
        ret.emplace_back(ExprToken{.type = T::ADD, .value = 0, .text = expr, .text_size = 1});
        break;
      case '-':
        ret.emplace_back(ExprToken{.type = T::SUBTRACT, .value = 0, .text = expr, .text_size = 1});
        break;
      case '*':
        ret.emplace_back(ExprToken{.type = T::MULTIPLY, .value = 0, .text = expr, .text_size = 1});
        break;
      case '/':
        ret.emplace_back(ExprToken{
            .type = ((expr[1] == '/') ? T::FLOOR_DIVIDE : T::ROUND_DIVIDE),
            .value = 0,
            .text = expr,
            .text_size = static_cast<size_t>((expr[1] == '/') ? 2 : 1)});
        break;

      default:
        if ((*expr >= 'a') && (*expr <= 'z')) {
          std::string token_buf;
          for (const char* z = expr; (*z >= 'a') && (*z <= 'z'); z++) {
            token_buf.push_back(*z);
          }

          try {
            const auto& def = def_for_expr_token(token_buf);
            ret.emplace_back(ExprToken{
                .type = T::REFERENCE, .value = def.value, .text = expr, .text_size = token_buf.size()});
          } catch (const std::out_of_range&) {
            throw std::runtime_error("unknown token in card effect expression: " + token_buf);
          }

        } else if ((*expr >= '0') && (*expr <= '9')) {
          const char* end_ptr;
          int32_t value = strtol(expr, const_cast<char**>(&end_ptr), 10);
          ret.emplace_back(ExprToken{
              .type = T::NUMBER, .value = value, .text = expr, .text_size = static_cast<size_t>(end_ptr - expr)});

        } else {
          throw std::runtime_error("invalid card effect expression");
        }
    }

    if (ret.size() != ret_count + 1) {
      throw std::logic_error("expr parsing step did not add exactly one token");
    }
    expr += ret.back().text_size;
  }

  return ret;
}

bool CardDefinition::Effect::is_empty() const {
  return (this->effect_num == 0 &&
      this->type == ConditionType::NONE &&
      this->expr.empty() &&
      this->when == EffectWhen::NONE &&
      this->arg1.empty() &&
      this->arg2.empty() &&
      this->arg3.empty() &&
      this->apply_criterion == CriterionCode::NONE &&
      this->name_index == 0);
}

std::string CardDefinition::Effect::str_for_arg(const std::string& arg) {
  if (arg.empty()) {
    return arg;
  }
  if (arg.size() != 3) {
    return arg + " (invalid)";
  }
  size_t value;
  try {
    value = std::stoul(arg.c_str() + 1, nullptr, 10);
  } catch (const std::invalid_argument&) {
    return arg + " (invalid)";
  }

  switch (arg[0]) {
    case 'a':
      return std::format("{} (Each activation lasts for {} attack{})", arg, value, (value == 1) ? "" : "s");
    case 'C':
    case 'c':
      return std::format("{} (Req. linked item ({}=>{}))", arg, value / 10, value % 10);
    case 'd':
      return std::format("{} (Req. die roll in [{}, {}])", arg, value / 10, value % 10);
    case 'e':
      return arg + " (While equipped)";
    case 'h':
      return std::format("{} (Req. HP >= {})", arg, value);
    case 'i':
      return std::format("{} (Req. HP <= {})", arg, value);
    case 'n':
      try {
        return std::format("{} (Req. condition: {})", arg, description_for_n_condition.at(value));
      } catch (const std::out_of_range&) {
        return arg + " (Req. condition: unknown)";
      }
    case 'o': {
      const char* suffix = ((value / 10) == 1) ? " on opponent card" : " on self";
      if (value == 0) {
        return std::format("{} (Req. any previous effect{})", arg, suffix);
      } else {
        return std::format("{} (Req. effect {} passed{})", arg, static_cast<size_t>(value % 10), suffix);
      }
    }
    case 'p':
      try {
        return std::format("{} (Target: {})", arg, description_for_p_target.at(value));
      } catch (const std::out_of_range&) {
        return arg + " (Target: unknown)";
      }
    case 'r':
      return std::format("{} (Random with {}% chance)", arg, value == 0 ? 100 : value);
    case 's':
      return std::format("{} (Req. cost in [{}, {}])", arg, value / 10, value % 10);
    case 't':
      return std::format("{} (Turns: {})", arg, value);
    default:
      return arg + " (unknown)";
  }
}

std::string CardDefinition::Effect::str(const char* separator, const TextSet* text_archive) const {
  std::vector<std::string> tokens;
  {
    uint8_t type = static_cast<uint8_t>(this->type);
    std::string cmd_str = std::format("({}) {:02X}", this->effect_num, type);
    try {
      const char* name = description_for_condition_type.at(type).name;
      if (name) {
        cmd_str += ':';
        cmd_str += name;
      }
    } catch (const std::out_of_range&) {
    }
    tokens.emplace_back(std::move(cmd_str));
  }
  if (!this->expr.empty()) {
    std::string expr_decoded = this->expr.decode();
    std::vector<std::string> explanation_tokens;
    try {
      auto tokens = ExprToken::parse(expr_decoded.c_str());
      for (const auto& token : tokens) {
        switch (token.type) {
          case ExprToken::Type::REFERENCE:
            try {
              explanation_tokens.emplace_back(expr_token_defs.at(token.value).description);
            } catch (const std::out_of_range&) {
              explanation_tokens.emplace_back(std::format("<<invalid reference: {:X}>>", token.value));
            }
            break;
          case ExprToken::Type::NUMBER:
            explanation_tokens.emplace_back(std::format("{}", token.value));
            break;
          case ExprToken::Type::SUBTRACT:
            explanation_tokens.emplace_back("-");
            break;
          case ExprToken::Type::ADD:
            explanation_tokens.emplace_back("+");
            break;
          case ExprToken::Type::ROUND_DIVIDE:
            explanation_tokens.emplace_back("/ (round-divide)");
            break;
          case ExprToken::Type::FLOOR_DIVIDE:
            explanation_tokens.emplace_back("/ (floor-divide)");
            break;
          case ExprToken::Type::MULTIPLY:
            explanation_tokens.emplace_back("*");
            break;
          default:
            explanation_tokens.emplace_back("<<invalid token>>");
        }
      }
    } catch (const std::exception& e) {
      explanation_tokens.emplace_back(std::format("failed to parse expr: {}", e.what()));
    }
    if ((explanation_tokens.size() == 1) && (explanation_tokens.front() == expr_decoded)) {
      tokens.emplace_back(std::format("expr={}", expr_decoded));
    } else {
      tokens.emplace_back(std::format("expr={} ({})", expr_decoded, phosg::join(explanation_tokens, " ")));
    }
  }
  tokens.emplace_back(std::format("when={:02X}:{}", static_cast<uint8_t>(this->when), phosg::name_for_enum(this->when)));
  tokens.emplace_back("arg1=" + this->str_for_arg(this->arg1.decode()));
  tokens.emplace_back("arg2=" + this->str_for_arg(this->arg2.decode()));
  tokens.emplace_back("arg3=" + this->str_for_arg(this->arg3.decode()));

  if (this->apply_criterion != CriterionCode::NONE) {
    uint8_t type = static_cast<uint8_t>(this->apply_criterion);
    std::string cond_str = std::format("cond={:02X}", type);
    try {
      const char* name = phosg::name_for_enum(this->apply_criterion);
      cond_str += ':';
      cond_str += name;
    } catch (const std::invalid_argument&) {
    }
    tokens.emplace_back(std::move(cond_str));
  }

  if (this->name_index > 0) {
    const char* name = nullptr;
    if (this->name_index && text_archive) {
      try {
        name = text_archive->get(45, this->name_index).c_str();
      } catch (const std::exception&) {
      }
    }
    if (name) {
      std::string formatted_name = name;
      for (char& ch : formatted_name) {
        if (ch == '\t') {
          ch = '$';
        }
      }
      tokens.emplace_back(std::format("name={:02X} \"{}\"", this->name_index, formatted_name));
    } else {
      tokens.emplace_back(std::format("name={:02X}", this->name_index));
    }
  }

  return phosg::join(tokens, separator);
}

bool CardDefinition::is_sc() const {
  return (this->type == CardType::HUNTERS_SC) || (this->type == CardType::ARKZ_SC);
}

bool CardDefinition::is_fc() const {
  return (this->type == CardType::ITEM) || (this->type == CardType::CREATURE);
}

bool CardDefinition::is_named_android_sc() const {
  static const std::unordered_set<uint16_t> TARGET_IDS{0x0005, 0x0007, 0x0110, 0x0113, 0x0114, 0x0117, 0x011B, 0x011F};
  return TARGET_IDS.count(this->card_id);
}

bool CardDefinition::any_top_color_matches(const CardDefinition& other) const {
  for (size_t x = 0; x < this->top_colors.size(); x++) {
    if (this->top_colors[x] != 0) {
      for (size_t y = 0; y < other.top_colors.size(); y++) {
        if (this->top_colors[x] == other.top_colors[y]) {
          return true;
        }
      }
    }
  }
  return false;
}

CardClass CardDefinition::card_class() const {
  return static_cast<CardClass>(this->be_card_class.load());
}

void CardDefinition::decode_range() {
  // If the cell representing the FC is nonzero, the card has a range from a list of constants. Otherwise, its range is
  // already defined in the range array and should be left alone.
  uint8_t index = (this->range[4] >> 8) & 0xF;
  if (index != 0) {
    this->range.clear(0);
    switch (index) {
      case 1: // Single cell in front of FC (Attack)
        this->range[3] = 0x00000100;
        break;
      case 2: // Cell in front of FC and the front-left and front-right (Slash)
        this->range[3] = 0x00001110;
        break;
      case 3: // 3 cells in a line in front of FC (Long Arm)
        this->range[1] = 0x00000100;
        this->range[2] = 0x00000100;
        this->range[3] = 0x00000100;
        break;
      case 4: // All 8 cells around FC (Gifoie)
        this->range[3] = 0x00001110;
        this->range[4] = 0x00001010;
        this->range[5] = 0x00001110;
        break;
      case 5: // 2 cells in a line in front of FC (Mechgun)
        this->range[2] = 0x00000100;
        this->range[3] = 0x00000100;
        break;
      case 6: // Entire field (Grants)
        for (size_t x = 0; x < 6; x++) {
          this->range[x] = 0x000FFFFF;
        }
        break;
      case 7: // Superposition of 4 and 5 (unused)
        this->range[2] = 0x00000100;
        this->range[3] = 0x00001110;
        this->range[4] = 0x00001010;
        this->range[5] = 0x00001110;
        break;
      case 8: // All 8 cells around FC and FC's cell
        this->range[3] = 0x00001110;
        this->range[4] = 0x00001110;
        this->range[5] = 0x00001110;
        break;
      case 9: // No cells
        break;
      // The table in the DOL file only appears to contain 9 entries; there are some pointers immediately after. So
      // probably if a card specified A-F, its range would be filled in with garbage in the original game.
      default:
        throw std::runtime_error("invalid fixed range index");
    }
  }
}

std::string name_for_rank(CardRank rank) {
  static const std::vector<const char*> names{
      "N1", "R1", "S", "E", "N2", "N3", "N4", "R2", "R3", "R4", "SS", "D1", "D2"};
  try {
    return names.at(static_cast<uint8_t>(rank) - 1);
  } catch (const std::out_of_range&) {
    return std::format("({:02X})", static_cast<uint8_t>(rank));
  }
}

const char* name_for_target_mode(TargetMode target_mode) {
  static const std::vector<const char*> names{
      "NONE",
      "SINGLE_RANGE",
      "MULTI_RANGE",
      "SELF",
      "TEAM",
      "EVERYONE",
      "MULTI_RANGE_ALLIES",
      "ALL_ALLIES",
      "ALL",
      "OWN_FCS"};
  try {
    return names.at(static_cast<uint8_t>(target_mode));
  } catch (const std::out_of_range&) {
    return "__UNKNOWN__";
  }
}

std::string string_for_colors(const parray<uint8_t, 8>& colors) {
  std::string ret;
  for (size_t x = 0; x < 8; x++) {
    if (colors[x]) {
      if (!ret.empty()) {
        ret += ",";
      }
      try {
        ret += name_for_link_color(colors[x]);
      } catch (const std::invalid_argument&) {
        ret += std::format("{:02X}", colors[x]);
      }
    }
  }
  if (ret.empty()) {
    return "(none)";
  }
  return ret;
}

std::string string_for_assist_turns(uint8_t turns) {
  if (turns == 90) {
    return "ONCE";
  } else if (turns == 99) {
    return "FOREVER";
  } else {
    return std::format("{}", turns);
  }
}

std::string string_for_range(const parray<be_uint32_t, 6>& range) {
  std::string ret;
  for (size_t x = 0; x < 6; x++) {
    ret += std::format("{:05X}/", range[x]);
  }
  while (ret.starts_with("00000/")) {
    ret = ret.substr(6);
  }
  if (!ret.empty()) {
    ret.resize(ret.size() - 1);
  }
  return ret;
}

std::string string_for_drop_rate(uint16_t drop_rate) {
  std::vector<std::string> tokens;
  switch (drop_rate % 10) {
    case 0:
      tokens.emplace_back("mode=ANY");
      break;
    case 1:
      tokens.emplace_back("mode=OFFLINE_STORY");
      break;
    case 2:
      tokens.emplace_back("mode=OFFLINE_FREE_BATTLE");
      break;
    case 3:
      tokens.emplace_back("mode=OFFLINE_FREE_BATTLE_PVP");
      break;
    case 4:
      tokens.emplace_back("mode=ONLINE");
      break;
    case 5:
      tokens.emplace_back("mode=TOURNAMENT");
      break;
    case 6:
      tokens.emplace_back("mode=FORBIDDEN");
      break;
    default:
      tokens.emplace_back("mode=__UNKNOWN__");
  }
  uint8_t environment_number = (drop_rate / 10) % 100;
  if (environment_number) {
    tokens.emplace_back(std::format("environment_number={:02X}", static_cast<uint8_t>(environment_number - 1)));
  } else {
    tokens.emplace_back("environment_number=ANY");
  }
  tokens.emplace_back(std::format("rarity_class={}", static_cast<uint8_t>((drop_rate / 1000) % 10)));
  switch ((drop_rate / 10000) % 10) {
    case 0:
      tokens.emplace_back("deck_type=ANY");
      break;
    case 1:
      tokens.emplace_back("deck_type=HUNTERS");
      break;
    case 2:
      tokens.emplace_back("deck_type=ARKZ");
      break;
    default:
      tokens.emplace_back("deck_type=__UNKNOWN__");
  }
  return std::format("[{}: {}]", drop_rate, phosg::join(tokens, ", "));
}

static const char* short_name_for_assist_ai_param_target(uint8_t target) {
  switch (target) {
    case 0:
      return "ANY";
    case 1:
      return "SELF";
    case 2:
      return "SELF_OR_ALLY";
    case 3:
      return "ENEMY";
    default:
      return "__UNKNOWN__";
  }
}

static const char* name_for_assist_ai_param_target(uint8_t target) {
  switch (target) {
    case 0:
      return "any player";
    case 1:
      return "self";
    case 2:
      return "self or ally";
    case 3:
      return "enemy player";
    default:
      return "__UNKNOWN__";
  }
}

std::string CardDefinition::str(bool single_line, const TextSet* text_archive) const {
  std::string type_str = phosg::name_for_enum(this->type);
  std::string criterion_str = phosg::name_for_enum(this->usable_criterion);
  std::string card_class_str = phosg::name_for_enum(this->card_class());
  std::string rank_str = name_for_rank(this->rank);
  const char* target_mode_str = name_for_target_mode(this->target_mode);
  std::string assist_turns_str = string_for_assist_turns(this->assist_turns);
  std::string left_str = string_for_colors(this->left_colors);
  std::string right_str = string_for_colors(this->right_colors);
  std::string top_str = string_for_colors(this->top_colors);
  std::string effects_str;
  for (size_t x = 0; x < 3; x++) {
    if (this->effects[x].is_empty()) {
      continue;
    }
    if (!single_line) {
      effects_str += "\n    ";
    } else if (!effects_str.empty()) {
      effects_str += ", ";
    }
    effects_str += this->effects[x].str(single_line ? ", " : "\n      ", text_archive);
  }
  if (!single_line && effects_str.empty()) {
    effects_str = " (none)";
  }

  std::string drop0_str = string_for_drop_rate(this->drop_rates[0]);
  std::string drop1_str = string_for_drop_rate(this->drop_rates[1]);

  std::string cost_str = std::format("{:X}", this->self_cost);
  if (this->ally_cost) {
    if (single_line) {
      cost_str += std::format("+{:X}", this->ally_cost);
    } else {
      cost_str += std::format(" (self) + {:X} (ally)", this->ally_cost);
    }
  }

  std::string en_name_s = this->en_name.decode();
  if (single_line) {
    return std::format(
        "[Card: {:04X} name={} type={} usable_condition={} rank={} "
        "cost={} target={} range={} assist_turns={} cannot_move={} "
        "cannot_attack={} cannot_drop={} hp={} ap={} tp={} mv={} left={} right={} "
        "top={} class={} assist_ai_params=[target={} priority={} effect={}] drop_rates=[{}, {}] effects=[{}]]",
        this->card_id,
        en_name_s,
        type_str,
        criterion_str,
        rank_str,
        cost_str,
        target_mode_str,
        string_for_range(this->range),
        assist_turns_str,
        this->cannot_move ? "true" : "false",
        this->cannot_attack ? "true" : "false",
        this->cannot_drop ? "true" : "false",
        this->hp.str(),
        this->ap.str(),
        this->tp.str(),
        this->mv.str(),
        left_str,
        right_str,
        top_str,
        card_class_str,
        short_name_for_assist_ai_param_target((this->assist_ai_params / 1000) % 10),
        static_cast<uint8_t>((this->assist_ai_params / 100) % 10),
        static_cast<uint8_t>(this->assist_ai_params % 100),
        drop0_str,
        drop1_str,
        effects_str);

  } else { // Not single-line
    std::string range_str;
    if (this->range[0] == 0x000FFFFF) {
      range_str = " (entire field)";
    } else {
      for (size_t x = 0; x < 6; x++) {
        range_str += "\n    ";
        for (size_t z = 0; z < 5; z++) {
          bool is_included = ((this->range[x] >> (16 - (z * 4))) & 0xF);
          if (x == 4 && z == 2) {
            range_str += is_included ? "@" : "#";
          } else {
            range_str += is_included ? "*" : "-";
          }
        }
      }
    }
    std::string jp_name_s = this->jp_name.decode();
    std::string en_name_short_s = this->en_short_name.decode();
    std::string jp_name_short_s = this->jp_short_name.decode();
    std::string names_str;
    if (!en_name_s.empty()) {
      names_str += std::format(" EN: \"{}\"", en_name_s);
      if (!en_name_short_s.empty() && en_name_short_s != en_name_s) {
        names_str += std::format(" (Abr. \"{}\")", en_name_short_s);
      }
    }
    if (!jp_name_s.empty()) {
      names_str += std::format(" JP: \"{}\"", jp_name_s);
      if (!jp_name_short_s.empty() && jp_name_short_s != jp_name_s) {
        names_str += std::format(" (Abr. \"{}\")", jp_name_short_s);
      }
    }
    return std::format(
        "\
Card: {:04X}{}\n\
  Type: {}, class: {}\n\
  Usability condition: {}\n\
  Rank: {}\n\
  Cost: {}\n\
  Target mode: {}\n\
  Range:{}\n\
  Assist turns: {}\n\
  Capabilities: {} move, {} attack\n\
  HP: {}, AP: {}, TP: {}, MV: {}\n\
  Colors:\n\
    Left: {}\n\
    Right: {}\n\
    Top: {}\n\
  Assist AI parameters: [target {}, priority {}, effect {}]\n\
  Drop rates:\n\
    {}\n\
    {}\n\
    {}\n\
  Effects:{}",
        this->card_id,
        names_str,
        type_str,
        card_class_str,
        criterion_str,
        rank_str,
        cost_str,
        target_mode_str,
        range_str,
        assist_turns_str,
        this->cannot_move ? "cannot" : "can",
        this->cannot_attack ? "cannot" : "can",
        this->hp.str(),
        this->ap.str(),
        this->tp.str(),
        this->mv.str(),
        left_str,
        right_str,
        top_str,
        name_for_assist_ai_param_target((this->assist_ai_params / 1000) % 10),
        static_cast<uint8_t>((this->assist_ai_params / 100) % 10),
        static_cast<uint8_t>(this->assist_ai_params % 100),
        drop0_str,
        drop1_str,
        this->cannot_drop ? "Forbidden" : "Permitted",
        effects_str);
  }
}

phosg::JSON CardDefinition::Stat::json() const {
  const char* type_str = "unknown";
  switch (this->type) {
    case Type::BLANK:
      type_str = "BLANK";
      break;
    case Type::STAT:
      type_str = "DEFAULT";
      break;
    case Type::PLUS_STAT:
      type_str = "PLUS";
      break;
    case Type::MINUS_STAT:
      type_str = "MINUS";
      break;
    case Type::EQUALS_STAT:
      type_str = "EQUALS";
      break;
    case Type::UNKNOWN:
      type_str = "UNKNOWN";
      break;
    case Type::PLUS_UNKNOWN:
      type_str = "PLUS_UNKNOWN";
      break;
    case Type::MINUS_UNKNOWN:
      type_str = "MINUS_UNKNOWN";
      break;
    case Type::EQUALS_UNKNOWN:
      type_str = "EQUALS_UNKNOWN";
      break;
  }
  return phosg::JSON::dict({
      {"type", type_str},
      {"value", this->stat},
  });
}

phosg::JSON CardDefinition::Effect::json() const {
  return phosg::JSON::dict({
      {"EffectNum", this->effect_num},
      {"ConditionType", phosg::name_for_enum(this->type)},
      {"Expression", this->expr.decode()},
      {"When", phosg::name_for_enum(this->when)},
      {"Arg1", this->arg1.decode()},
      {"Arg2", this->arg2.decode()},
      {"Arg3", this->arg3.decode()},
      {"ApplyCriterion", phosg::name_for_enum(this->apply_criterion)},
      {"NameIndex", this->name_index},
  });
}

phosg::JSON CardDefinition::json() const {
  phosg::JSON range_json;
  if (this->range[0] == 0x000FFFFF) {
    range_json = "ENTIRE_FIELD";
  } else {
    range_json = phosg::JSON::list();
    for (size_t y = 0; y < 6; y++) {
      uint32_t row = this->range[y];
      auto& row_json = range_json.emplace_back(phosg::JSON::list());
      for (size_t x = 0; x < 5; x++) {
        row_json.emplace_back((row & 0x00010000) ? true : false);
        row <<= 4;
      }
    }
  }

  phosg::JSON effects_json = phosg::JSON::list();
  for (size_t z = 0; z < this->effects.size(); z++) {
    if (!this->effects[z].is_empty()) {
      effects_json.emplace_back(this->effects[z].json());
    }
  }

  return phosg::JSON::dict({
      {"CardID", this->card_id.load()},
      {"JPName", this->jp_name.decode()},
      {"CardType", phosg::name_for_enum(this->type)},
      {"SelfCost", this->self_cost},
      {"AllyCost", this->ally_cost},
      {"HP", this->hp.json()},
      {"AP", this->ap.json()},
      {"TP", this->tp.json()},
      {"MV", this->mv.json()},
      {"LeftColors", json_for_link_colors(this->left_colors)},
      {"RightColors", json_for_link_colors(this->right_colors)},
      {"TopColors", json_for_link_colors(this->top_colors)},
      {"Range", std::move(range_json)},
      {"TargetMode", name_for_target_mode(this->target_mode)},
      {"AssistTurns", this->assist_turns},
      {"CannotMove", this->cannot_move ? true : false},
      {"CannotAttack", this->cannot_attack ? true : false},
      {"CannotDrop", this->cannot_drop ? true : false},
      {"UsableCriterion", phosg::name_for_enum(this->usable_criterion)},
      {"Rank", name_for_rank(this->rank)},
      {"CardClass", phosg::name_for_enum(this->card_class())},
      {"AssistAIParams", this->assist_ai_params.load()},
      {"DropRates", phosg::JSON::list({this->drop_rates[0].load(), this->drop_rates[1].load()})},
      {"ENName", this->en_name.decode()},
      {"JPShortName", this->jp_short_name.decode()},
      {"ENShortName", this->en_short_name.decode()},
      {"Effects", std::move(effects_json)},
  });
}

void PlayerConfig::decrypt() {
  if (!this->is_encrypted) {
    return;
  }
  decrypt_trivial_gci_data(
      &this->card_counts, offsetof(PlayerConfig, decks) - offsetof(PlayerConfig, card_counts), this->basis);
  this->is_encrypted = 0;
  this->basis = 0;
}

void PlayerConfig::encrypt(uint8_t basis) {
  if (this->is_encrypted) {
    if (this->basis == basis) {
      return;
    }
    this->decrypt();
  }
  decrypt_trivial_gci_data(
      &this->card_counts, offsetof(PlayerConfig, decks) - offsetof(PlayerConfig, card_counts), basis);
  this->is_encrypted = 1;
  this->basis = basis;
}

bool PlayerConfig::card_count_checksums_correct() const {
  for (size_t z = 0; z < this->card_count_checksums.size(); z++) {
    uint16_t checksum_value = 0;
    for (size_t w = 0; w < 20; w++) {
      checksum_value += reinterpret_cast<const uint8_t*>(&this->card_counts)[z * 50 + w];
    }
    if (this->card_count_checksums[z] != checksum_value) {
      return false;
    }
  }
  return true;
}

bool PlayerConfig::rare_tokens_correct() const {
  int64_t memcard_serial_number = -1;
  std::map<uint16_t, uint8_t> computed_card_counts;
  for (uint64_t rare_token : this->rare_tokens) {
    if (rare_token != 0) {
      uint8_t c = (rare_token >> 56) & 0xFF;
      uint16_t p = (rare_token >> 44) & 0xFFF;
      uint64_t v = rare_token & 0xFFFFFFFFFFFULL;
      uint8_t computed_c = ((rare_token >> 48) & 0xFF) +
          ((rare_token >> 40) & 0xFF) +
          ((rare_token >> 32) & 0xFF) +
          ((rare_token >> 24) & 0xFF) +
          ((rare_token >> 16) & 0xFF) +
          ((rare_token >> 8) & 0xFF) +
          (rare_token & 0xFF);
      if (computed_c != c) {
        return false;
      }
      uint32_t this_memcard_serial_number = v / p;
      if (memcard_serial_number < 0) {
        memcard_serial_number = this_memcard_serial_number;
      } else if (memcard_serial_number != this_memcard_serial_number) {
        return false;
      }
      computed_card_counts[v % p]++;
    }
  }
  for (const auto& [card_id, count] : computed_card_counts) {
    if (this->card_counts.at(card_id) != count) {
      return false;
    }
  }
  return true;
}

PlayerConfigNTE::PlayerConfigNTE(const PlayerConfig& config)
    : rank_text(config.rank_text),
      unused1(config.unused1),
      tech_menu_shortcut_entries(config.tech_menu_shortcut_entries),
      choice_search_config(config.choice_search_config),
      scenario_progress(config.scenario_progress),
      unused_offline_records(config.unused_offline_records),
      is_encrypted(config.is_encrypted),
      basis(config.basis),
      unused(config.unused),
      card_counts(config.card_counts),
      card_count_checksums(config.card_count_checksums),
      rare_tokens(config.rare_tokens),
      decks(config.decks),
      unknown_a8(config.unknown_a8),
      offline_clv_exp(config.offline_clv_exp),
      online_clv_exp(config.online_clv_exp),
      recent_human_opponents(config.recent_human_opponents),
      recent_battle_start_timestamps(config.recent_battle_start_timestamps),
      unknown_a10(config.unknown_a10),
      init_timestamp(config.init_timestamp),
      last_online_battle_start_timestamp(config.last_online_battle_start_timestamp),
      unknown_t3(config.unknown_t3),
      unknown_a14(config.unknown_a14) {
  // TODO: Do we need to recompute card_count_checksums? (Here or in operator PlayerConfig?)
}

PlayerConfigNTE::operator PlayerConfig() const {
  PlayerConfig ret;
  ret.rank_text = this->rank_text;
  ret.unused1 = this->unused1;
  ret.tech_menu_shortcut_entries = this->tech_menu_shortcut_entries;
  ret.choice_search_config = this->choice_search_config;
  ret.scenario_progress = this->scenario_progress;
  ret.unused_offline_records = this->unused_offline_records;
  ret.is_encrypted = this->is_encrypted;
  ret.basis = this->basis;
  ret.unused = this->unused;
  ret.card_counts = this->card_counts;
  ret.card_count_checksums = this->card_count_checksums;
  ret.rare_tokens = this->rare_tokens;
  ret.decks = this->decks;
  ret.unknown_a8 = this->unknown_a8;
  ret.offline_clv_exp = this->offline_clv_exp;
  ret.online_clv_exp = this->online_clv_exp;
  ret.recent_human_opponents = this->recent_human_opponents;
  ret.recent_battle_start_timestamps = this->recent_battle_start_timestamps;
  ret.unknown_a10 = this->unknown_a10;
  ret.init_timestamp = this->init_timestamp;
  ret.last_online_battle_start_timestamp = this->last_online_battle_start_timestamp;
  ret.unknown_t3 = this->unknown_t3;
  ret.unknown_a14 = this->unknown_a14;
  return ret;
}

Rules::Rules(const phosg::JSON& json) {
  this->clear();
  this->overall_time_limit = json.get_int("OverallTimeLimit", json.get_int("overall_time_limit", this->overall_time_limit));
  this->phase_time_limit = json.get_int("PhaseTimeLimit", json.get_int("phase_time_limit", this->phase_time_limit));
  this->allowed_cards = json.get_enum("AllowedCards", json.get_enum("allowed_cards", this->allowed_cards));
  this->min_dice_value = json.get_int("MinDice", json.get_int("min_dice", this->min_dice_value));
  this->max_dice_value = json.get_int("MaxDice", json.get_int("max_dice", this->max_dice_value));
  this->disable_deck_shuffle = json.get_bool("DisableDeckShuffle", json.get_bool("disable_deck_shuffle", this->disable_deck_shuffle));
  this->disable_deck_loop = json.get_bool("DisableDeckLoop", json.get_bool("disable_deck_loop", this->disable_deck_loop));
  this->char_hp = json.get_int("CharHP", json.get_int("char_hp", this->char_hp));
  this->hp_type = json.get_enum("HPType", json.get_enum("hp_type", this->hp_type));
  this->no_assist_cards = json.get_bool("NoAssistCards", json.get_bool("no_assist_cards", this->no_assist_cards));
  this->disable_dialogue = json.get_bool("DisableDialogue", json.get_bool("disable_dialogue", this->disable_dialogue));
  this->dice_exchange_mode = json.get_enum("DiceExchangeMode", json.get_enum("dice_exchange_mode", this->dice_exchange_mode));
  this->disable_dice_boost = json.get_bool("DisableDiceBoost", json.get_bool("disable_dice_boost", this->disable_dice_boost));
  uint8_t min_dice = json.get_int("MinDEFDice", json.get_int("min_def_dice", (this->def_dice_value_range >> 4) & 0x0F));
  uint8_t max_dice = json.get_int("MaxDEFDice", json.get_int("max_def_dice", this->def_dice_value_range & 0x0F));
  this->def_dice_value_range = ((min_dice << 4) & 0xF0) | (max_dice & 0x0F);
  min_dice = json.get_int("MinATKDice2v1", json.get_int("min_atk_dice_2v1", (this->atk_dice_value_range_2v1 >> 4) & 0x0F));
  max_dice = json.get_int("MaxATKDice2v1", json.get_int("max_atk_dice_2v1", this->atk_dice_value_range_2v1 & 0x0F));
  this->atk_dice_value_range_2v1 = ((min_dice << 4) & 0xF0) | (max_dice & 0x0F);
  min_dice = json.get_int("MinDEFDice2v1", json.get_int("min_def_dice_2v1", (this->def_dice_value_range_2v1 >> 4) & 0x0F));
  max_dice = json.get_int("MaxDEFDice2v1", json.get_int("max_def_dice_2v1", this->def_dice_value_range_2v1 & 0x0F));
  this->def_dice_value_range_2v1 = ((min_dice << 4) & 0xF0) | (max_dice & 0x0F);
}

phosg::JSON Rules::json() const {
  return phosg::JSON::dict({
      {"OverallTimeLimit", this->overall_time_limit},
      {"PhaseTimeLimit", this->phase_time_limit},
      {"AllowedCards", phosg::name_for_enum(this->allowed_cards)},
      {"MinDice", this->min_dice_value},
      {"MaxDice", this->max_dice_value},
      {"DisableDeckShuffle", static_cast<bool>(this->disable_deck_shuffle)},
      {"DisableDeckLoop", static_cast<bool>(this->disable_deck_loop)},
      {"CharHP", this->char_hp},
      {"HPType", phosg::name_for_enum(this->hp_type)},
      {"NoAssistCards", static_cast<bool>(this->no_assist_cards)},
      {"DisableDialogue", static_cast<bool>(this->disable_dialogue)},
      {"DiceExchangeMode", phosg::name_for_enum(this->dice_exchange_mode)},
      {"DisableDiceBoost", static_cast<bool>(this->disable_dice_boost)},
      {"MinDEFDice", ((this->def_dice_value_range >> 4) & 0x0F)},
      {"MaxDEFDice", (this->def_dice_value_range & 0x0F)},
      {"MinATKDice2v1", ((this->atk_dice_value_range_2v1 >> 4) & 0x0F)},
      {"MaxATKDice2v1", (this->atk_dice_value_range_2v1 & 0x0F)},
      {"MinDEFDice2v1", ((this->def_dice_value_range_2v1 >> 4) & 0x0F)},
      {"MaxDEFDice2v1", (this->def_dice_value_range_2v1 & 0x0F)},
  });
}

void Rules::set_defaults() {
  this->clear();
  this->overall_time_limit = 24; // 2 hours
  this->phase_time_limit = 30;
  this->min_dice_value = 1;
  this->max_dice_value = 6;
  this->char_hp = 15;
}

void Rules::clear() {
  this->overall_time_limit = 0;
  this->phase_time_limit = 0;
  this->allowed_cards = AllowedCards::ALL;
  this->min_dice_value = 0;
  this->max_dice_value = 0;
  this->disable_deck_shuffle = 0;
  this->disable_deck_loop = 0;
  this->char_hp = 0;
  this->hp_type = HPType::DEFEAT_PLAYER;
  this->no_assist_cards = 0;
  this->disable_dialogue = 0;
  this->dice_exchange_mode = DiceExchangeMode::HIGH_ATK;
  this->disable_dice_boost = 0;
  this->def_dice_value_range = 0;
  this->atk_dice_value_range_2v1 = 0;
  this->def_dice_value_range_2v1 = 0;
  this->unused.clear(0);
}

std::pair<uint8_t, uint8_t> Rules::atk_dice_range(bool is_1p_2v1) const {
  std::pair<uint8_t, uint8_t> ret;
  if (is_1p_2v1 && this->atk_dice_value_range_2v1 && (this->atk_dice_value_range_2v1 != 0xFF)) {
    ret = std::make_pair((this->atk_dice_value_range_2v1 >> 4) & 0x0F, this->atk_dice_value_range_2v1 & 0x0F);
  } else {
    ret = std::make_pair(this->min_dice_value, this->max_dice_value);
  }
  if (ret.first == 0) {
    ret.first = 1;
  }
  if (ret.second == 0) {
    ret.second = 6;
  }
  if (ret.first > ret.second) {
    ret = std::make_pair(ret.second, ret.first);
  }
  return ret;
}

std::pair<uint8_t, uint8_t> Rules::def_dice_range(bool is_1p_2v1) const {
  std::pair<uint8_t, uint8_t> ret;
  if (is_1p_2v1 && this->def_dice_value_range_2v1 && (this->def_dice_value_range_2v1 != 0xFF)) {
    ret = std::make_pair((this->def_dice_value_range_2v1 >> 4) & 0x0F, this->def_dice_value_range_2v1 & 0x0F);
  } else if (this->def_dice_value_range && (this->def_dice_value_range != 0xFF)) {
    ret = std::make_pair((this->def_dice_value_range >> 4) & 0x0F, this->def_dice_value_range & 0x0F);
  } else {
    ret = std::make_pair(this->min_dice_value, this->max_dice_value);
  }
  if (ret.first == 0) {
    ret.first = 1;
  }
  if (ret.second == 0) {
    ret.second = 6;
  }
  if (ret.first > ret.second) {
    ret = std::make_pair(ret.second, ret.first);
  }
  return ret;
}

std::string Rules::str() const {
  std::vector<std::string> tokens;

  if (this->char_hp == 0xFF) {
    tokens.emplace_back("char_hp=(open)");
  } else {
    tokens.emplace_back(std::format("char_hp={}", this->char_hp));
  }

  switch (this->hp_type) {
    case HPType::DEFEAT_PLAYER:
      tokens.emplace_back("hp_type=defeat-player");
      break;
    case HPType::DEFEAT_TEAM:
      tokens.emplace_back("hp_type=defeat-team");
      break;
    case HPType::COMMON_HP:
      tokens.emplace_back("hp_type=common-hp");
      break;
    default:
      if (static_cast<uint8_t>(this->hp_type) == 0xFF) {
        tokens.emplace_back("hp_type=(open)");
      } else {
        tokens.emplace_back(std::format("hp_type=({:02X})", static_cast<uint8_t>(this->hp_type)));
      }
      break;
  }

  auto format_dice_range = +[](std::pair<uint8_t, uint8_t> range) -> std::string {
    std::string s = "[";
    if (range.first == 0xFF) {
      s += "min=(open), ";
    } else if (range.first == 0x00) {
      s += "min=(default), ";
    } else {
      s += std::format("min={}, ", range.first);
    }
    if (range.second == 0xFF) {
      s += "max=(open)]";
    } else if (range.second == 0x00) {
      s += "max=(default)]";
    } else {
      s += std::format("max={}]", range.second);
    }
    return s;
  };
  tokens.emplace_back("dice_range=" + format_dice_range(std::make_pair(this->min_dice_value, this->max_dice_value)));
  if (this->def_dice_value_range) {
    tokens.emplace_back("def_dice_range=" + format_dice_range(this->def_dice_range(false)));
  }
  if (this->atk_dice_value_range_2v1) {
    tokens.emplace_back("atk_dice_range_2v1=" + format_dice_range(this->atk_dice_range(true)));
  }
  if (this->def_dice_value_range_2v1) {
    tokens.emplace_back("def_dice_range_2v1=" + format_dice_range(this->def_dice_range(true)));
  }

  switch (this->dice_exchange_mode) {
    case DiceExchangeMode::HIGH_ATK:
      tokens.emplace_back("dice_exchange=high-atk");
      break;
    case DiceExchangeMode::HIGH_DEF:
      tokens.emplace_back("dice_exchange=high-def");
      break;
    case DiceExchangeMode::NONE:
      tokens.emplace_back("dice_exchange=none");
      break;
    default:
      if (static_cast<uint8_t>(this->dice_exchange_mode) == 0xFF) {
        tokens.emplace_back("dice_exchange=(open)");
      } else {
        tokens.emplace_back(std::format("dice_exchange=({:02X})", static_cast<uint8_t>(this->dice_exchange_mode)));
      }
      break;
  }

  auto str_for_disable_bool = +[](uint8_t v) -> std::string {
    switch (v) {
      case 0x00:
        return "on";
      case 0x01:
        return "off";
      case 0xFF:
        return "(open)";
      default:
        return std::format("({:02X})", v);
    }
  };

  tokens.emplace_back("dice_boost=" + str_for_disable_bool(this->disable_dice_boost));
  tokens.emplace_back("deck_shuffle=" + str_for_disable_bool(this->disable_deck_shuffle));
  tokens.emplace_back("deck_loop=" + str_for_disable_bool(this->disable_deck_loop));

  switch (this->allowed_cards) {
    case AllowedCards::ALL:
      tokens.emplace_back("allowed_cards=all");
      break;
    case AllowedCards::N_ONLY:
      tokens.emplace_back("allowed_cards=n-only");
      break;
    case AllowedCards::N_R_ONLY:
      tokens.emplace_back("allowed_cards=n-r-only");
      break;
    case AllowedCards::N_R_S_ONLY:
      tokens.emplace_back("allowed_cards=n-r-s-only");
      break;
    default:
      if (static_cast<uint8_t>(this->allowed_cards) == 0xFF) {
        tokens.emplace_back("allowed_cards=(open)");
      } else {
        tokens.emplace_back(std::format("allowed_cards=({:02X})", static_cast<uint8_t>(this->allowed_cards)));
      }
      break;
  }
  tokens.emplace_back("allow_assist_cards=" + str_for_disable_bool(this->no_assist_cards));

  if (this->overall_time_limit == 0xFF) {
    tokens.emplace_back("overall_time_limit=(open)");
  } else if (this->overall_time_limit) {
    tokens.emplace_back(std::format("overall_time_limit={}min", static_cast<size_t>(this->overall_time_limit * 5)));
  } else {
    tokens.emplace_back("overall_time_limit=(infinite)");
  }
  if (this->phase_time_limit == 0xFF) {
    tokens.emplace_back("phase_time_limit=(open)");
  } else if (this->phase_time_limit) {
    tokens.emplace_back(std::format("phase_time_limit={}sec", this->phase_time_limit));
  } else {
    tokens.emplace_back("phase_time_limit=(infinite)");
  }

  tokens.emplace_back("dialogue=" + str_for_disable_bool(this->disable_dialogue));

  return "Rules[" + phosg::join(tokens, ", ") + "]";
}

RulesTrial::RulesTrial(const Rules& r)
    : overall_time_limit(r.overall_time_limit),
      phase_time_limit(r.phase_time_limit),
      allowed_cards(r.allowed_cards),
      // ATK/DEF behaviors set below
      disable_deck_shuffle(r.disable_deck_shuffle),
      disable_deck_loop(r.disable_deck_loop),
      char_hp(r.char_hp),
      hp_type(r.hp_type),
      no_assist_cards(r.no_assist_cards),
      disable_dialogue(r.disable_dialogue),
      dice_exchange_mode(r.dice_exchange_mode) {
  this->atk_die_behavior = (r.max_dice_value == r.min_dice_value) ? r.max_dice_value : 0;
  if (r.def_dice_value_range == 0xFF) {
    this->def_die_behavior = 0xFF;
  } else {
    auto def_range = r.def_dice_range(false);
    this->def_die_behavior = (def_range.first == def_range.second) ? def_range.first : 0;
  }
}

RulesTrial::operator Rules() const {
  Rules ret;
  ret.overall_time_limit = this->overall_time_limit;
  ret.phase_time_limit = this->phase_time_limit;
  ret.allowed_cards = this->allowed_cards;
  if (this->atk_die_behavior) {
    ret.min_dice_value = this->atk_die_behavior;
    ret.max_dice_value = this->atk_die_behavior;
  } else {
    ret.min_dice_value = 1;
    ret.max_dice_value = 6;
  }
  ret.disable_deck_shuffle = this->disable_deck_shuffle;
  ret.disable_deck_loop = this->disable_deck_loop;
  ret.char_hp = this->char_hp;
  ret.hp_type = this->hp_type;
  ret.no_assist_cards = this->no_assist_cards;
  ret.disable_dialogue = this->disable_dialogue;
  ret.dice_exchange_mode = this->dice_exchange_mode;
  ret.disable_dice_boost = 0;
  if (this->def_die_behavior) {
    ret.def_dice_value_range = (this->def_die_behavior << 4) | this->def_die_behavior;
  } else {
    ret.def_dice_value_range = 0x16;
  }
  ret.atk_dice_value_range_2v1 = 0x00;
  ret.def_dice_value_range_2v1 = 0x00;
  ret.unused.clear(0);
  return ret;
}

StateFlags::StateFlags() {
  this->clear();
}

bool StateFlags::operator==(const StateFlags& other) const {
  return (this->turn_num == other.turn_num) &&
      (this->battle_phase == other.battle_phase) &&
      (this->current_team_turn1 == other.current_team_turn1) &&
      (this->current_team_turn2 == other.current_team_turn2) &&
      (this->action_subphase == other.action_subphase) &&
      (this->setup_phase == other.setup_phase) &&
      (this->registration_phase == other.registration_phase) &&
      (this->team_exp == other.team_exp) &&
      (this->team_dice_bonus == other.team_dice_bonus) &&
      (this->first_team_turn == other.first_team_turn) &&
      (this->tournament_flag == other.tournament_flag) &&
      (this->client_sc_card_types == other.client_sc_card_types);
}
bool StateFlags::operator!=(const StateFlags& other) const {
  return !this->operator==(other);
}

void StateFlags::clear() {
  this->turn_num = 0;
  this->battle_phase = BattlePhase::INVALID_00;
  this->current_team_turn1 = 0;
  this->current_team_turn2 = 0;
  this->action_subphase = ActionSubphase::ATTACK;
  this->setup_phase = SetupPhase::REGISTRATION;
  this->registration_phase = RegistrationPhase::AWAITING_NUM_PLAYERS;
  this->team_exp.clear(0);
  this->team_dice_bonus.clear(0);
  this->first_team_turn = 0;
  this->tournament_flag = 0;
  this->client_sc_card_types.clear(CardType::HUNTERS_SC);
}

void StateFlags::clear_FF() {
  this->turn_num = 0xFFFF;
  this->battle_phase = BattlePhase::INVALID_FF;
  this->current_team_turn1 = 0xFF;
  this->current_team_turn2 = 0xFF;
  this->action_subphase = ActionSubphase::INVALID_FF;
  this->setup_phase = SetupPhase::INVALID_FF;
  this->registration_phase = RegistrationPhase::INVALID_FF;
  this->team_exp.clear(0xFFFFFFFF);
  this->team_dice_bonus.clear(0xFF);
  this->first_team_turn = 0xFF;
  this->tournament_flag = 0xFF;
  this->client_sc_card_types.clear(CardType::INVALID_FF);
}

OverlayState::OverlayState() {
  this->clear();
}

void OverlayState::clear() {
  for (size_t y = 0; y < this->tiles.size(); y++) {
    this->tiles[y].clear(0);
  }
  this->unused1.clear(0);
  this->trap_tile_colors_nte.clear(0);
  this->trap_card_ids_nte.clear(0);
}

void MapDefinition::assert_semantically_equivalent(const MapDefinition& other) const {
  if (this->map_number != other.map_number) {
    throw std::runtime_error("map number not equal");
  }
  if (this->width != other.width) {
    throw std::runtime_error("width not equal");
  }
  if (this->height != other.height) {
    throw std::runtime_error("width not equal");
  }
  if (this->environment_number != other.environment_number) {
    throw std::runtime_error("environment number not equal");
  }
  if (this->map_tiles != other.map_tiles) {
    throw std::runtime_error("tiles not equal");
  }
  if (this->start_tile_definitions != other.start_tile_definitions) {
    throw std::runtime_error("start tile definitions not equal");
  }
  if (this->overlay_state.tiles != other.overlay_state.tiles) {
    throw std::runtime_error("modification tiles not equal");
  }
  if (this->default_rules != other.default_rules) {
    throw std::runtime_error("default rules not equal");
  }
  if (this->npc_levels != other.npc_levels) {
    throw std::runtime_error("npc_unknown_a1 not equal");
  }
  if (this->unknown_n1 != other.unknown_n1) {
    throw std::runtime_error("unknown_n1 not equal");
  }
  for (size_t z = 0; z < this->npc_decks.size(); z++) {
    if (this->npc_decks[z].card_ids != other.npc_decks[z].card_ids) {
      throw std::runtime_error("npc deck card IDs not equal");
    }
    const auto& this_ai_params = this->npc_ai_params[z];
    const auto& other_ai_params = other.npc_ai_params[z];
    if (this_ai_params.params != other_ai_params.params) {
      throw std::runtime_error("npc AI params not equal");
    }
    if (this_ai_params.is_arkz != other_ai_params.is_arkz) {
      throw std::runtime_error("npc AI params is_arkz not equal");
    }
  }
  if (this->npc_ai_params_entry_index != other.npc_ai_params_entry_index) {
    throw std::runtime_error("npc AI params entry indexes not equal");
  }
  if (this->reward_card_ids != other.reward_card_ids) {
    throw std::runtime_error("reward card IDs not equal");
  }
  if (this->win_level_override != other.win_level_override) {
    throw std::runtime_error("win level override not equal");
  }
  if (this->loss_level_override != other.loss_level_override) {
    throw std::runtime_error("loss level override not equal");
  }
  if (this->field_offset_x != other.field_offset_x) {
    throw std::runtime_error("field x offset not equal");
  }
  if (this->field_offset_y != other.field_offset_y) {
    throw std::runtime_error("field y offset not equal");
  }
  if (this->map_category != other.map_category) {
    throw std::runtime_error("map category not equal");
  }
  if (this->cyber_block_type != other.cyber_block_type) {
    throw std::runtime_error("cyber block type not equal");
  }
  if (this->unknown_a11 != other.unknown_a11) {
    throw std::runtime_error("unknown_a11 not equal");
  }
  if (this->unavailable_sc_cards != other.unavailable_sc_cards) {
    throw std::runtime_error("unavailable SC cards not equal");
  }
  if (this->entry_states != other.entry_states) {
    throw std::runtime_error("entry states not equal");
  }
}

phosg::JSON MapDefinition::CameraSpec::json() const {
  return phosg::JSON::dict({
      {"Camera", phosg::JSON::list({this->camera_x.load(), this->camera_y.load(), this->camera_z.load()})},
      {"Focus", phosg::JSON::list({this->focus_x.load(), this->focus_y.load(), this->focus_z.load()})},
      {"OverviewCamera", phosg::JSON::list({this->overview_camera_x.load(), this->overview_camera_y.load(), this->overview_camera_z.load()})},
      {"OverviewFocus", phosg::JSON::list({this->overview_focus_x.load(), this->overview_focus_y.load(), this->overview_focus_z.load()})},
      {"UnknownA2", phosg::JSON::list({this->unknown_a2[0].load(), this->unknown_a2[1].load(), this->unknown_a2[2].load()})},
      {"HeightRange", phosg::JSON::list({this->min_height.load(), this->max_height.load()})},
      {"HorizScale", this->horiz_scale.load()},
  });
}

phosg::JSON MapDefinition::NPCDeck::json(Language language) const {
  phosg::JSON card_ids_json = phosg::JSON::list();
  for (size_t z = 0; z < this->card_ids.size(); z++) {
    if (this->card_ids[z] != 0xFFFF) {
      card_ids_json.emplace_back(this->card_ids[z].load());
    }
  }
  return phosg::JSON::dict({
      {"Name", this->deck_name.decode(language)},
      {"CardIDs", std::move(card_ids_json)},
  });
}

phosg::JSON MapDefinition::AIParams::json(Language language) const {
  phosg::JSON params_json = phosg::JSON::list();
  for (size_t z = 0; z < this->params.size(); z++) {
    params_json.emplace_back(this->params[z].load());
  }
  return phosg::JSON::dict({
      {"IsArkz", this->is_arkz ? true : false},
      {"Name", this->ai_name.decode(language)},
      {"Params", std::move(params_json)},
  });
}

phosg::JSON MapDefinition::DialogueSet::json(Language language) const {
  phosg::JSON strings_json = phosg::JSON::list();
  for (size_t z = 0; z < this->strings.size(); z++) {
    strings_json.emplace_back(this->strings[z].decode(language));
  }
  return phosg::JSON::dict({
      {"When", this->when.load()},
      {"PercentChance", this->percent_chance.load()},
      {"Strings", std::move(strings_json)},
  });
}

phosg::JSON MapDefinition::EntryState::json() const {
  phosg::JSON player_type_json;
  switch (this->player_type) {
    case 0x00:
      player_type_json = "Player";
      break;
    case 0x01:
      player_type_json = "Player/COM";
      break;
    case 0x02:
      player_type_json = "COM";
      break;
    case 0x03:
      player_type_json = "NPC";
      break;
    case 0x04:
      player_type_json = "NONE";
      break;
    case 0xFF:
      player_type_json = "FREE";
      break;
    default:
      player_type_json = this->player_type;
  }
  phosg::JSON deck_type_json;
  switch (this->deck_type) {
    case 0x00:
      deck_type_json = "HERO ONLY";
      break;
    case 0x01:
      deck_type_json = "DARK ONLY";
      break;
    case 0xFF:
      deck_type_json = "ANY";
      break;
    default:
      deck_type_json = this->deck_type;
  }
  return phosg::JSON::dict({{"PlayerType", std::move(player_type_json)}, {"DeckType", std::move(deck_type_json)}});
}

std::string MapDefinition::CameraSpec::str() const {
  return std::format(
      "CameraSpec[camera=({:g}, {:g}, {:g}), focus=({:g}, {:g}, {:g}), max_height={:g}, min_height={:g}, horiz_scale={:g}, overview_camera=({:g}, {:g}, {:g}), overview_focus=({:g}, {:g}, {:g}), a2=({:g}, {:g}, {:g})]",
      this->camera_x, this->camera_y, this->camera_z, this->focus_x, this->focus_y, this->focus_z,
      this->max_height, this->min_height, this->horiz_scale,
      this->overview_camera_x, this->overview_camera_y, this->overview_camera_z,
      this->overview_focus_x, this->overview_focus_y, this->overview_focus_z,
      this->unknown_a2[0], this->unknown_a2[1], this->unknown_a2[1]);
}

struct UnavailableSCCardDefinition {
  size_t index;
  uint16_t card_id;
  const char* internal_name;
};

static const std::array<UnavailableSCCardDefinition, 0x2A> unavailable_sc_card_defs = {
    UnavailableSCCardDefinition{0x00, 0x0005, "Guykild"},
    UnavailableSCCardDefinition{0x01, 0x0006, "Kylria"},
    UnavailableSCCardDefinition{0x02, 0x0110, "Saligun"},
    UnavailableSCCardDefinition{0x03, 0x0111, "Relmitos"},
    UnavailableSCCardDefinition{0x04, 0x0002, "Kranz"},
    UnavailableSCCardDefinition{0x05, 0x0004, "Sil'fer"},
    UnavailableSCCardDefinition{0x06, 0x0003, "Ino'lis"},
    UnavailableSCCardDefinition{0x07, 0x0112, "Viviana"},
    UnavailableSCCardDefinition{0x08, 0x0113, "Teifu"},
    UnavailableSCCardDefinition{0x09, 0x0001, "Orland"},
    UnavailableSCCardDefinition{0x0A, 0x0114, "Stella"},
    UnavailableSCCardDefinition{0x0B, 0x0115, "Glustar"},
    UnavailableSCCardDefinition{0x0C, 0x0117, "Hyze"},
    UnavailableSCCardDefinition{0x0D, 0x0118, "Rufina"},
    UnavailableSCCardDefinition{0x0E, 0x0119, "Peko"},
    UnavailableSCCardDefinition{0x0F, 0x011A, "Creinu"},
    UnavailableSCCardDefinition{0x10, 0x011B, "Reiz"},
    UnavailableSCCardDefinition{0x11, 0x0007, "Lura"},
    UnavailableSCCardDefinition{0x12, 0x0008, "Break"},
    UnavailableSCCardDefinition{0x13, 0x011C, "Rio"},
    UnavailableSCCardDefinition{0x14, 0x0116, "Endu"},
    UnavailableSCCardDefinition{0x15, 0x011D, "Memoru"},
    UnavailableSCCardDefinition{0x16, 0x011E, "K.C."},
    UnavailableSCCardDefinition{0x17, 0x011F, "Ohgun"},
    UnavailableSCCardDefinition{0x18, 0x02AA, "HERO_1"},
    UnavailableSCCardDefinition{0x19, 0x02AB, "HERO_2"},
    UnavailableSCCardDefinition{0x1A, 0x02AC, "HERO_3"},
    UnavailableSCCardDefinition{0x1B, 0x02AD, "HERO_4"},
    UnavailableSCCardDefinition{0x1C, 0x02AE, "HERO_5"},
    UnavailableSCCardDefinition{0x1D, 0x02AF, "HERO_6"},
    UnavailableSCCardDefinition{0x1E, 0x02B0, "DARK_1"},
    UnavailableSCCardDefinition{0x1F, 0x02B1, "DARK_2"},
    UnavailableSCCardDefinition{0x20, 0x02B2, "DARK_3"},
    UnavailableSCCardDefinition{0x21, 0x02B3, "DARK_4"},
    UnavailableSCCardDefinition{0x22, 0x02B4, "DARK_5"},
    UnavailableSCCardDefinition{0x23, 0x02B5, "DARK_6"},
    UnavailableSCCardDefinition{0x24, 0x029B, "LEUKON"},
    UnavailableSCCardDefinition{0x25, 0x029C, "CASTOR"},
    UnavailableSCCardDefinition{0x26, 0x029D, "POLLUX"},
    UnavailableSCCardDefinition{0x27, 0x029E, "AMPLUM"},
    UnavailableSCCardDefinition{0x28, 0x02BE, "CASTOR_USR"},
    UnavailableSCCardDefinition{0x29, 0x02BF, "POLLUX_USR"},
};

std::string MapDefinition::str(const CardIndex* card_index, Language language) const {
  std::deque<std::string> lines;
  auto add_map = [&](const parray<parray<uint8_t, 0x10>, 0x10>& tiles) {
    for (size_t y = 0; y < this->height; y++) {
      std::string line = "   ";
      for (size_t x = 0; x < this->width; x++) {
        line += std::format(" {:02X}", tiles[y][x]);
      }
      lines.emplace_back(std::move(line));
    }
  };

  lines.emplace_back(std::format("Map {:08X}: {}x{}", this->map_number, this->width, this->height));
  lines.emplace_back(std::format("  tag: {:08X}", this->tag));
  lines.emplace_back(std::format("  environment_number: {:02X} ({})",
      this->environment_number, name_for_environment_number(this->environment_number)));
  lines.emplace_back(std::format("  num_camera_zones: {:02X}", this->num_camera_zones));
  lines.emplace_back("  tiles:");
  add_map(this->map_tiles);
  lines.emplace_back(std::format(
      "  start_tile_definitions: A:[1p: {:02X}; 2p: {:02X},{:02X}; 3p: {:02X},{:02X},{:02X}], B:[1p: {:02X}; 2p: {:02X},{:02X}; 3p: {:02X},{:02X},{:02X}]",
      this->start_tile_definitions[0][0], this->start_tile_definitions[0][1], this->start_tile_definitions[0][2],
      this->start_tile_definitions[0][3], this->start_tile_definitions[0][4], this->start_tile_definitions[0][5],
      this->start_tile_definitions[1][0], this->start_tile_definitions[1][1], this->start_tile_definitions[1][2],
      this->start_tile_definitions[1][3], this->start_tile_definitions[1][4], this->start_tile_definitions[1][5]));
  for (size_t z = 0; z < this->num_camera_zones; z++) {
    for (size_t w = 0; w < 2; w++) {
      lines.emplace_back(std::format("  camera zone {} (team {}):", z, w ? 'A' : 'B'));
      add_map(this->camera_zone_maps[w][z]);
      lines.emplace_back("    " + this->camera_zone_specs[w][z].str());
    }
  }
  for (size_t z = 0; z < 2; z++) {
    lines.emplace_back(std::format("  move_set_overview_specs[team {}]: {}", z, this->move_set_overview_specs[z].str()));
  }
  for (size_t z = 0; z < 2; z++) {
    lines.emplace_back(std::format("  pause_menu_specs[team {}]: {}", z, this->pause_menu_specs[z].str()));
  }
  for (size_t z = 0; z < 2; z++) {
    lines.emplace_back(std::format("  attack_direction_specs[team {}]: {}", z, this->attack_direction_specs[z].str()));
  }
  lines.emplace_back("  overlay tiles:");
  add_map(this->overlay_state.tiles);
  lines.emplace_back(std::format(
      "  unused1: {:08X} {:08X} {:08X} {:08X} {:08X}",
      this->overlay_state.unused1[0], this->overlay_state.unused1[1], this->overlay_state.unused1[2],
      this->overlay_state.unused1[3], this->overlay_state.unused1[4]));
  lines.emplace_back(std::format(
      "  trap_tile_colors_nte: {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}",
      this->overlay_state.trap_tile_colors_nte[0], this->overlay_state.trap_tile_colors_nte[1],
      this->overlay_state.trap_tile_colors_nte[2], this->overlay_state.trap_tile_colors_nte[3],
      this->overlay_state.trap_tile_colors_nte[4], this->overlay_state.trap_tile_colors_nte[5],
      this->overlay_state.trap_tile_colors_nte[6], this->overlay_state.trap_tile_colors_nte[7],
      this->overlay_state.trap_tile_colors_nte[8], this->overlay_state.trap_tile_colors_nte[9],
      this->overlay_state.trap_tile_colors_nte[10], this->overlay_state.trap_tile_colors_nte[11],
      this->overlay_state.trap_tile_colors_nte[12], this->overlay_state.trap_tile_colors_nte[13],
      this->overlay_state.trap_tile_colors_nte[14], this->overlay_state.trap_tile_colors_nte[15]));
  lines.emplace_back(std::format(
      "  trap_card_ids_nte: #{:04X} #{:04X} #{:04X} #{:04X} #{:04X} #{:04X} #{:04X} #{:04X} #{:04X} #{:04X} #{:04X} #{:04X} #{:04X} #{:04X} #{:04X} #{:04X}",
      this->overlay_state.trap_card_ids_nte[0], this->overlay_state.trap_card_ids_nte[1],
      this->overlay_state.trap_card_ids_nte[2], this->overlay_state.trap_card_ids_nte[3],
      this->overlay_state.trap_card_ids_nte[4], this->overlay_state.trap_card_ids_nte[5],
      this->overlay_state.trap_card_ids_nte[6], this->overlay_state.trap_card_ids_nte[7],
      this->overlay_state.trap_card_ids_nte[8], this->overlay_state.trap_card_ids_nte[9],
      this->overlay_state.trap_card_ids_nte[10], this->overlay_state.trap_card_ids_nte[11],
      this->overlay_state.trap_card_ids_nte[12], this->overlay_state.trap_card_ids_nte[13],
      this->overlay_state.trap_card_ids_nte[14], this->overlay_state.trap_card_ids_nte[15]));

  lines.emplace_back("  default_rules: " + this->default_rules.str());
  lines.emplace_back("  name: " + this->name.decode(language));
  lines.emplace_back("  location_name: " + this->location_name.decode(language));
  lines.emplace_back("  quest_name: " + this->quest_name.decode(language));
  lines.emplace_back("  description: " + this->description.decode(language));
  lines.emplace_back(std::format("  map_xy: {} {}", this->map_x, this->map_y));
  lines.emplace_back("  n1: " + phosg::format_data_string(this->unknown_n1.data(), this->unknown_n1.bytes()));
  for (size_t z = 0; z < 3; z++) {
    lines.emplace_back(std::format("  npc_chars[{}]:", z));
    lines.emplace_back(std::format("    name: {}", this->npc_ai_params[z].ai_name.decode(language)));
    lines.emplace_back(std::format("    level: {}", this->npc_levels[z]));
    lines.emplace_back(std::format("    ai_params.is_arkz: {}", this->npc_ai_params[z].is_arkz ? "true" : "false"));
    for (size_t w = 0; w < 0x80; w += 0x08) {
      lines.emplace_back(std::format(
          "    ai_params.params[0x{:02X}:0x{:02X}]: {:04X} {:04X} {:04X} {:04X} {:04X} {:04X} {:04X} {:04X}",
          w, w + 0x08,
          static_cast<uint16_t>(this->npc_ai_params[z].params[w + 0x00].load()),
          static_cast<uint16_t>(this->npc_ai_params[z].params[w + 0x01].load()),
          static_cast<uint16_t>(this->npc_ai_params[z].params[w + 0x02].load()),
          static_cast<uint16_t>(this->npc_ai_params[z].params[w + 0x03].load()),
          static_cast<uint16_t>(this->npc_ai_params[z].params[w + 0x04].load()),
          static_cast<uint16_t>(this->npc_ai_params[z].params[w + 0x05].load()),
          static_cast<uint16_t>(this->npc_ai_params[z].params[w + 0x06].load()),
          static_cast<uint16_t>(this->npc_ai_params[z].params[w + 0x07].load())));
    }
    lines.emplace_back(std::format("  npc_decks[{}]:", z));
    lines.emplace_back("    name: " + this->npc_decks[z].deck_name.decode(language));
    for (size_t w = 0; w < 0x20; w++) {
      uint16_t card_id = this->npc_decks[z].card_ids[w];
      std::shared_ptr<const CardIndex::CardEntry> entry;
      if (card_index) {
        try {
          entry = card_index->definition_for_id(card_id);
        } catch (const std::out_of_range&) {
        }
      }
      if (entry) {
        lines.emplace_back(std::format("    cards[{:02}]: #{:04X} ({})",
            w, card_id, entry->def.en_name.decode(language)));
      } else {
        lines.emplace_back(std::format("    cards[{:02}]: #{:04X}", w, card_id));
      }
    }
    for (size_t x = 0; x < 0x10; x++) {
      const auto& set = this->dialogue_sets[z][x];
      if (set.when == -1 && set.percent_chance == 0xFFFF) {
        continue;
      }
      lines.emplace_back(std::format("  npc_dialogue[{}][{}] (when: {:04X}, chance: {}%):",
          z, x, set.when, set.percent_chance));
      for (size_t w = 0; w < 4; w++) {
        if (!set.strings[w].empty() && set.strings[w].at(0) != 0xFF) {
          lines.emplace_back(std::format("    strings[{}]: {}", w, set.strings[w].decode(language)));
        }
      }
    }
  }
  lines.emplace_back(std::format("  npc_ai_params_entry_index: [{:08X}, {:08X}, {:08X}]",
      this->npc_ai_params_entry_index[0], this->npc_ai_params_entry_index[1], this->npc_ai_params_entry_index[2]));
  if (!this->before_message.empty()) {
    lines.emplace_back("  before_message: " + this->before_message.decode(language));
  }
  if (!this->after_message.empty()) {
    lines.emplace_back("  after_message: " + this->after_message.decode(language));
  }
  if (!this->dispatch_message.empty()) {
    lines.emplace_back("  dispatch_message: " + this->dispatch_message.decode(language));
  }
  for (size_t z = 0; z < 0x10; z++) {
    uint16_t card_id = this->reward_card_ids[z];
    std::shared_ptr<const CardIndex::CardEntry> entry;
    if (card_index) {
      try {
        entry = card_index->definition_for_id(card_id);
      } catch (const std::out_of_range&) {
      }
    }
    if (entry) {
      lines.emplace_back(std::format("  reward_cards[{:02}]: #{:04X} ({})",
          z, card_id, entry->def.en_name.decode(language)));
    } else {
      lines.emplace_back(std::format("  reward_cards[{:02}]: #{:04X}", z, card_id));
    }
  }
  lines.emplace_back(std::format("  level_overrides: [win: {}, loss: {}]",
      this->win_level_override, this->loss_level_override));
  lines.emplace_back(std::format("  field_offset: (x: {} units, y:{} units) (x: {:g} tiles, y: {:g} tiles)", this->field_offset_x, this->field_offset_y, static_cast<double>(this->field_offset_x) / 25.0, static_cast<double>(this->field_offset_y) / 25.0));
  lines.emplace_back(std::format("  map_category: {:02X}", this->map_category));
  lines.emplace_back(std::format("  cyber_block_type: {:02X}", this->cyber_block_type));
  lines.emplace_back(std::format("  a11: {:04X}", this->unknown_a11));
  std::string unavailable_sc_cards = "  unavailable_sc_cards: [";
  for (size_t z = 0; z < 0x18; z++) {
    if (this->unavailable_sc_cards[z] == 0xFFFF) {
      continue;
    }
    if (unavailable_sc_cards.size() > 25) {
      unavailable_sc_cards += ", ";
    }
    if (this->unavailable_sc_cards[z] >= unavailable_sc_card_defs.size()) {
      unavailable_sc_cards += std::format("{:04X} (invalid)", this->unavailable_sc_cards[z]);
    } else {
      const auto& def = unavailable_sc_card_defs[this->unavailable_sc_cards[z]];
      unavailable_sc_cards += std::format("{:04X} ({}; {:04X})", def.index, def.internal_name, def.card_id);
    }
  }
  unavailable_sc_cards += ']';
  lines.emplace_back(std::move(unavailable_sc_cards));
  for (size_t z = 0; z < 4; z++) {
    std::string player_type;
    switch (this->entry_states[z].player_type) {
      case 0x00:
        player_type = "Player";
        break;
      case 0x01:
        player_type = "Player/COM";
        break;
      case 0x02:
        player_type = "COM";
        break;
      case 0x03:
        player_type = "FIXED_COM";
        break;
      case 0x04:
        player_type = "NONE";
        break;
      case 0xFF:
        player_type = "FREE";
        break;
      default:
        player_type = std::format("({:02X})", this->entry_states[z].player_type);
        break;
    }
    std::string deck_type;
    switch (this->entry_states[z].deck_type) {
      case 0x00:
        deck_type = "HERO ONLY";
        break;
      case 0x01:
        deck_type = "DARK ONLY";
        break;
      case 0xFF:
        deck_type = "any deck allowed";
        break;
      default:
        deck_type = std::format("({:02X})", this->entry_states[z].deck_type);
        break;
    }
    lines.emplace_back(std::format("  entry_states[{}]: {} / {}", z, player_type, deck_type));
  }
  return phosg::join(lines, "\n");
}

phosg::JSON MapDefinition::json(Language language) const {
  phosg::JSON camera_zones_json = phosg::JSON::list();
  for (size_t team_id = 0; team_id < 2; team_id++) {
    phosg::JSON team_camera_zones_json = phosg::JSON::list();
    for (size_t camera_zone_id = 0; camera_zone_id < std::min<size_t>(this->num_camera_zones, 10); camera_zone_id++) {
      team_camera_zones_json.emplace_back(phosg::JSON::dict({
          {"Map", this->camera_zone_maps[team_id][camera_zone_id]},
          {"Spec", this->camera_zone_specs[team_id][camera_zone_id]},
      }));
    }
    camera_zones_json.emplace_back(std::move(team_camera_zones_json));
  }

  auto overlay_state_json = phosg::JSON::dict({
      {"Tiles", this->overlay_state.tiles},
      {"NTETrapTileColors", this->overlay_state.trap_tile_colors_nte},
      {"NTETrapCardIDs", this->overlay_state.trap_card_ids_nte},
  });

  // Note: All typos/errors here are from AIPrm.dat
  static const std::array<std::string, 30> default_ai_names{
      "Sample_Hunter", "Glustar", "Guykild", "Inolis", "Kilia", "Kranz", "Orland", "Relmitos", "Saligun", "Silfer",
      "Sample_Hunter", "Teifu", "Viviana", "Sample_Dark", "Break", "Creinu", "Endu", "Heiz", "KC", "Lura",
      "memoru", "Ohgun", "Peko", "Reiz", "Rio", "Rufina", "LKnight", "Boss_Castor", "Boss_Pollux", "Sample_Dark"};

  auto npcs_json = phosg::JSON::list();
  for (size_t npc_index = 0; npc_index < 3; npc_index++) {
    auto npc = phosg::JSON::dict();

    const auto& deck = this->npc_decks[npc_index];
    npc.emplace("Deck", deck.deck_name.at(0) ? deck.json(language) : nullptr);
    npc.emplace("Level", this->npc_levels[npc_index].load());

    int32_t entry_index = this->npc_ai_params_entry_index[npc_index];
    if (entry_index < 0) {
      const auto& ai_params = this->npc_ai_params[npc_index];
      npc.emplace("AIParams", ai_params.ai_name.at(0) ? ai_params.json(language) : nullptr);
    } else if (static_cast<uint32_t>(entry_index) < default_ai_names.size()) {
      npc.emplace("AIParams", default_ai_names[entry_index]);
    } else {
      npc.emplace("AIParams", entry_index);
    }

    auto dialogue_set_json = phosg::JSON::list();
    for (size_t ds_index = 0; ds_index < this->dialogue_sets[npc_index].size(); ds_index++) {
      const auto& ds = this->dialogue_sets[npc_index][ds_index];
      if (ds.when >= 0) {
        dialogue_set_json.emplace_back(ds.json(language));
      }
    }
    npc.emplace("DialogueSet", std::move(dialogue_set_json));
    npcs_json.emplace_back(std::move(npc));
  }

  auto unavailable_sc_cards_json = phosg::JSON::list();
  for (size_t z = 0; z < this->unavailable_sc_cards.size(); z++) {
    uint16_t index = this->unavailable_sc_cards[z];
    if (index < unavailable_sc_card_defs.size()) {
      const auto& def = unavailable_sc_card_defs[index];
      unavailable_sc_cards_json.emplace_back(phosg::JSON::dict({
          {"Index", def.index},
          {"Name", def.internal_name},
          {"CardID", def.card_id},
      }));
    } else if (index != 0xFFFF) {
      unavailable_sc_cards_json.emplace_back(index);
    }
  }

  auto reward_card_ids_json = phosg::JSON::list();
  for (size_t z = 0; z < this->reward_card_ids.size(); z++) {
    if (this->reward_card_ids[z] != 0xFFFF) {
      reward_card_ids_json.emplace_back(this->reward_card_ids[z].load());
    }
  }

  return phosg::JSON::dict({
      {"Tag", this->tag.load()},
      {"MapNumber", this->map_number.load()},
      {"Width", this->width},
      {"Height", this->height},
      {"EnvironmentNumber", this->environment_number},
      {"EnvironmentName", name_for_environment_number(this->environment_number)},
      {"MapTiles", this->map_tiles.json()},
      {"StartTileDefinitions", this->start_tile_definitions.json()},
      {"CameraZones", std::move(camera_zones_json)},
      {"MoveSetOverviewSpecs", this->move_set_overview_specs},
      {"PauseMenuSpecs", this->pause_menu_specs},
      {"AttackDirectionSpecs", this->attack_direction_specs},
      {"OverlayState", std::move(overlay_state_json)},
      {"Rules", this->default_rules.json()},
      {"Name", this->name.decode(language)},
      {"LocationName", this->location_name.decode(language)},
      {"QuestName", this->quest_name.decode(language)},
      {"Description", this->description.decode(language)},
      {"WorldMapCoords", phosg::JSON::list({this->map_x.load(), this->map_y.load()})},
      {"NPCs", std::move(npcs_json)},
      {"BeforeMessage", this->before_message.decode(language)},
      {"AfterMessage", this->after_message.decode(language)},
      {"DispatchMessage", this->dispatch_message.decode(language)},
      {"UnavailableSCCards", std::move(unavailable_sc_cards_json)},
      {"RewardCardIDs", std::move(reward_card_ids_json)},
      {"WinLevelOverride", this->win_level_override.load()},
      {"LossLevelOverride", this->loss_level_override.load()},
      {"FieldOffset", phosg::JSON::list({this->field_offset_x.load(), this->field_offset_y.load()})},
      {"MapCategory", this->map_category},
      {"CyberBlockType", this->cyber_block_type},
      {"EntryStates", this->entry_states},
  });
}

MapDefinitionTrial::MapDefinitionTrial(const MapDefinition& map)
    : tag(map.tag),
      map_number(map.map_number),
      width(map.width),
      height(map.height),
      environment_number(map.environment_number),
      num_camera_zones(map.num_camera_zones),
      map_tiles(map.map_tiles),
      start_tile_definitions(map.start_tile_definitions),
      camera_zone_maps(map.camera_zone_maps),
      camera_zone_specs(map.camera_zone_specs),
      move_set_overview_specs(map.move_set_overview_specs),
      pause_menu_specs(map.pause_menu_specs),
      attack_direction_specs(map.attack_direction_specs),
      overlay_state(map.overlay_state),
      default_rules(map.default_rules),
      name(map.name),
      location_name(map.location_name),
      quest_name(map.quest_name),
      description(map.description),
      map_x(map.map_x),
      map_y(map.map_y),
      npc_decks(map.npc_decks),
      npc_levels(map.npc_levels),
      unused1(0xFF),
      npc_ai_params(map.npc_ai_params),
      npc_ai_params_entry_index(map.npc_ai_params_entry_index),
      before_message(map.before_message),
      after_message(map.after_message),
      dispatch_message(map.dispatch_message),
      dialogue_sets(),
      reward_card_ids(map.reward_card_ids),
      win_level_override(map.win_level_override),
      loss_level_override(map.loss_level_override),
      field_offset_x(map.field_offset_x),
      field_offset_y(map.field_offset_y),
      map_category(map.map_category),
      unused2(0xFF),
      unknown_a12(0xFFFF),
      unused3(0xFF) {
  for (size_t z = 0; z < this->dialogue_sets.size(); z++) {
    this->dialogue_sets[z] = map.dialogue_sets[z].sub<8>(0);
  }

  // TODO: NTE expects team A to always be facing up, and B to always be facing down, so it would be nice to
  // automatically rotate the map to make that the case. However, we'd also have to fix up the camera zones and camera
  // specs, and the spec structure is not (yet) fully understood.
}

MapDefinitionTrial::operator MapDefinition() const {
  MapDefinition ret;
  // Trial Edition maps seem to have different tag values; we just always use the value that the final version expects.
  ret.tag = 0x00000100;
  ret.map_number = this->map_number;
  ret.width = this->width;
  ret.height = this->height;
  ret.environment_number = this->environment_number;
  ret.num_camera_zones = this->num_camera_zones;
  ret.map_tiles = this->map_tiles;
  ret.start_tile_definitions = this->start_tile_definitions;
  ret.camera_zone_maps = this->camera_zone_maps;
  ret.camera_zone_specs = this->camera_zone_specs;
  ret.move_set_overview_specs = this->move_set_overview_specs;
  ret.pause_menu_specs = this->pause_menu_specs;
  ret.attack_direction_specs = this->attack_direction_specs;
  ret.overlay_state = this->overlay_state;
  ret.default_rules = this->default_rules;
  ret.name = this->name;
  ret.location_name = this->location_name;
  ret.quest_name = this->quest_name;
  ret.description = this->description;
  ret.map_x = this->map_x;
  ret.map_y = this->map_y;
  ret.npc_decks = this->npc_decks;
  ret.npc_levels = this->npc_levels;
  ret.unknown_n1.clear(0xFF);
  ret.npc_ai_params = this->npc_ai_params;
  ret.npc_ai_params_entry_index = this->npc_ai_params_entry_index;
  ret.before_message = this->before_message;
  ret.after_message = this->after_message;
  ret.dispatch_message = this->dispatch_message;
  for (size_t z = 0; z < ret.dialogue_sets.size(); z++) {
    ret.dialogue_sets[z].sub<8>(0) = this->dialogue_sets[z];
    for (size_t x = 8; x < ret.dialogue_sets[z].size(); x++) {
      ret.dialogue_sets[z][x].when = -1;
      ret.dialogue_sets[z][x].percent_chance = 0xFFFF;
      for (size_t w = 0; w < 4; w++) {
        ret.dialogue_sets[z][x].strings[w].clear(0xFF);
        ret.dialogue_sets[z][x].strings[w].set_byte(0, 0);
      }
    }
  }
  ret.reward_card_ids = this->reward_card_ids;
  ret.win_level_override = this->win_level_override;
  ret.loss_level_override = this->loss_level_override;
  ret.field_offset_x = this->field_offset_x;
  ret.field_offset_y = this->field_offset_y;
  ret.map_category = this->map_category;
  ret.cyber_block_type = 0;
  ret.unknown_a11 = 0xFFFF;
  ret.unavailable_sc_cards.clear(0xFFFF);
  // The trial edition doesn't seem to have entry_states at all, so we have to guess and fill in the field
  // appropriately here.
  size_t num_npc_decks = 0;
  for (size_t z = 0; z < ret.npc_decks.size(); z++) {
    if (!ret.npc_decks[z].deck_name.empty()) {
      num_npc_decks++;
    }
  }
  for (size_t z = 0; z < 4; z++) {
    ret.entry_states[z].deck_type = 0xFF;
  }
  switch (num_npc_decks) {
    case 0: // No NPCs; it's a free battle map
      ret.entry_states[0].player_type = 0xFF;
      ret.entry_states[1].player_type = 0xFF;
      ret.entry_states[2].player_type = 0xFF;
      ret.entry_states[3].player_type = 0xFF;
      break;
    case 1: // One NPC; assume it's a 1v1 quest (Player vs. COM)
      ret.entry_states[0].player_type = 0x00;
      ret.entry_states[1].player_type = 0x04;
      ret.entry_states[2].player_type = 0x03;
      ret.entry_states[3].player_type = 0x04;
      break;
    case 2: // Two NPCs; assume it's a 2v2 quest (Player+Player/COM vs. COM+COM)
      ret.entry_states[0].player_type = 0x00;
      ret.entry_states[1].player_type = 0x02;
      ret.entry_states[2].player_type = 0x03;
      ret.entry_states[3].player_type = 0x03;
      break;
    case 3: // Three NPCs; assume it's a 2v2 quest (Player+COM vs. COM+COM)
      ret.entry_states[0].player_type = 0x00;
      ret.entry_states[1].player_type = 0x03;
      ret.entry_states[2].player_type = 0x03;
      ret.entry_states[3].player_type = 0x03;
      break;
    default: // Should be impossible
      throw std::logic_error("too many NPC decks in trial map definition");
  }
  return ret;
}

template <size_t Size>
struct PermutationTable {
  using LinkT = std::conditional_t<(Size > 0x100000000ULL), uint64_t, std::conditional_t<(Size > 0x10000), uint32_t, std::conditional_t<(Size > 0x100), uint16_t, uint8_t>>>;

  struct Node {
    LinkT prev;
    LinkT next;
  };
  std::array<Node, Size> nodes;
  PermutationTable() {
    for (size_t z = 0; z < Size; z++) {
      auto& node = this->nodes[z];
      node.prev = z;
      node.next = z;
    }
  }
  void expand_cycle(LinkT from, LinkT to) {
    auto& from_node = this->nodes.at(from);
    auto& after_from_node = this->nodes.at(from_node.next);
    auto& to_node = this->nodes.at(to);
    auto& before_to_node = this->nodes.at(to_node.prev);
    std::swap(from_node.next, before_to_node.next);
    std::swap(after_from_node.prev, to_node.prev);
  }
  LinkT get_next(LinkT v) const {
    return this->nodes[v].next;
  }
};

void MapDefinition::rewrite_map_tiles_for_preview(
    parray<parray<uint8_t, 0x10>, 0x10>& dest_map_tiles,
    const parray<parray<uint8_t, 0x10>, 0x10>& src_map_tiles,
    const parray<parray<uint8_t, 6>, 2>& start_tile_definitions,
    uint8_t lone_player,
    bool is_nte) {
  PermutationTable<0x40> table;

  if ((lone_player > 0) && (lone_player < 5)) {
    // The 3-player team is always team A
    const auto& team1_starts = start_tile_definitions[0];
    table.expand_cycle(team1_starts[3] & 0x3F, 3);
    table.expand_cycle(team1_starts[4] & 0x3F, 4);
    table.expand_cycle(team1_starts[5] & 0x3F, 6 + is_nte);
    table.expand_cycle(start_tile_definitions[1][0] & 0x3F, 7 + is_nte);

  } else {
    for (size_t team_id = 0; team_id < 2; team_id++) {
      const auto& team_starts = start_tile_definitions[team_id];
      uint8_t p1 = 3 + (team_id * (3 + is_nte)); // 3 for team A, 6 for team B on final or 7 for team B on NTE
      uint8_t start1 = team_starts[1];
      uint8_t start2 = team_starts[2];
      if ((start1 == 0xFF) || (start2 == 0xFF)) { // The map only has a 1-player start location; use that instead
        table.expand_cycle(team_starts[0] & 0x3F, p1);
      } else { // The map has 2-player start locations
        table.expand_cycle(start1 & 0x3F, p1);
        if (start2 != start1) { // One map has these equal (lol) and the game engine allows it, so we do too
          table.expand_cycle(start2 & 0x3F, p1 + 1);
        }
      }
    }
  }

  // The client doesn't receive start_tile_definitions in this context, so we don't need to update it - we only need to
  // rewrite map_tiles
  for (uint8_t y = 0; y < src_map_tiles.size(); y++) {
    auto& src_row = src_map_tiles[y];
    auto& dest_row = dest_map_tiles[y];
    for (uint8_t x = 0; x < src_row.size(); x++) {
      dest_row[x] = table.get_next(src_row[x]);
    }
  }
}

bool Rules::check_invalid_fields() const {
  Rules t = *this;
  return t.check_and_reset_invalid_fields();
}

bool Rules::check_and_reset_invalid_fields() {
  bool ret = false;
  if (this->overall_time_limit > 36) {
    this->overall_time_limit = 6;
    ret = true;
  }
  if (this->phase_time_limit > 120) {
    this->phase_time_limit = 60;
    ret = true;
  }
  if (static_cast<uint8_t>(this->allowed_cards) > 3) {
    this->allowed_cards = AllowedCards::ALL;
    ret = true;
  }
  if (this->min_dice_value > 9) {
    this->min_dice_value = 0;
    ret = true;
  }
  if (this->max_dice_value > 9) {
    this->max_dice_value = 0;
    ret = true;
  }
  if ((this->min_dice_value != 0) && (this->max_dice_value != 0) && (this->max_dice_value < this->min_dice_value)) {
    uint8_t t = this->min_dice_value;
    this->min_dice_value = this->max_dice_value;
    this->max_dice_value = t;
    ret = true;
  }

  // These ranges are a newserv-specific extension and are not part of the original implementation.
  auto check_compressed_dice_range = +[](uint8_t* range) -> bool {
    bool ret = false;
    uint8_t min_dice = ((*range) >> 4) & 0x0F;
    uint8_t max_dice = (*range) & 0x0F;
    if (min_dice > 9) {
      min_dice = 0;
      ret = true;
    }
    if (max_dice > 9) {
      max_dice = 0;
      ret = true;
    }
    if ((min_dice != 0) && (max_dice != 0) && (max_dice < min_dice)) {
      uint8_t t = min_dice;
      min_dice = max_dice;
      max_dice = t;
      ret = true;
    }
    *range = ((min_dice << 4) & 0xF0) | (max_dice & 0x0F);
    return ret;
  };
  ret |= check_compressed_dice_range(&this->def_dice_value_range);
  ret |= check_compressed_dice_range(&this->atk_dice_value_range_2v1);
  ret |= check_compressed_dice_range(&this->def_dice_value_range_2v1);

  if (this->disable_deck_shuffle > 1) {
    this->disable_deck_shuffle = 0;
    ret = true;
  }

  if (this->disable_deck_loop > 1) {
    this->disable_deck_loop = 0;
    ret = true;
  }
  if (this->char_hp > 99) {
    this->char_hp = 0;
    ret = true;
  }
  if (static_cast<uint8_t>(this->hp_type) > 2) {
    this->hp_type = HPType::DEFEAT_PLAYER;
    ret = true;
  }
  if (this->no_assist_cards > 1) {
    this->no_assist_cards = 0;
    ret = true;
  }
  if (static_cast<uint8_t>(this->dice_exchange_mode) > 2) {
    this->dice_exchange_mode = DiceExchangeMode::HIGH_ATK;
    ret = true;
  }
  if (this->disable_dice_boost > 1) {
    this->disable_dice_boost = 0;
    ret = true;
  }
  // Due to newserv's custom range overrides, it doesn't make sense to disable Dice Boost for everyone based on the
  // Rules struct. Instead, we skip setting the flag at roll time.
  // if ((this->max_dice_value != 0) && (this->max_dice_value < 3)) {
  //   this->disable_dice_boost = 1;
  //   ret = true;
  // }
  return ret;
}

phosg::JSON COMDeckDefinition::json() const {
  auto card_ids_list = phosg::JSON::list();
  for (size_t z = 0; z < this->card_ids.size(); z++) {
    card_ids_list.emplace_back(this->card_ids[z].load());
  }
  return phosg::JSON::dict({
      {"Index", this->index},
      {"PlayerName", this->player_name},
      {"DeckName", this->deck_name},
      {"CardIDs", std::move(card_ids_list)},
      {"AIParamsIndex", this->ai_params_index},
      {"PlayerLevel", this->player_level},
  });
}

CardIndex::CardIndex(
    const std::string& filename,
    const std::string& decompressed_filename,
    const std::string& text_filename,
    const std::string& decompressed_text_filename,
    const std::string& dice_text_filename,
    const std::string& decompressed_dice_text_filename,
    bool text_is_sjis) {
  std::unordered_map<uint32_t, std::vector<std::string>> card_text_pages;
  std::unordered_map<uint32_t, std::vector<std::string>> card_tags;
  std::unordered_map<uint32_t, std::string> card_text;
  try {
    std::string text_bin_data;
    if (!decompressed_text_filename.empty() && std::filesystem::is_regular_file(decompressed_text_filename)) {
      text_bin_data = phosg::load_file(decompressed_text_filename);
    } else if (!text_filename.empty() && std::filesystem::is_regular_file(text_filename)) {
      text_bin_data = prs_decompress(phosg::load_file(text_filename));
    }
    if (!text_bin_data.empty()) {
      phosg::StringReader r(text_bin_data);

      while (!r.eof()) {
        std::string card_id_str{r.get_cstr()};
        if (card_id_str.empty() || (static_cast<uint8_t>(card_id_str[0]) == 0xFF)) {
          break;
        }
        phosg::strip_leading_whitespace(card_id_str);
        uint32_t card_id = std::stoul(card_id_str);

        // Read all pages for this card
        std::string text;
        std::string first_page;
        std::vector<std::string> pages;
        for (;;) {
          std::string_view orig_line = r.get_cstr();
          if (orig_line.empty()) {
            break;
          }
          std::string line = text_is_sjis ? tt_sega_sjis_to_utf8(orig_line) : tt_8859_to_utf8(orig_line);
          if (first_page.empty()) {
            first_page = line;
          }
          text += '\n';
          text += line;

          pages.emplace_back(std::move(line));
        }

        // In orig_text, turn all \t into $ (following newserv conventions)
        std::string orig_text = text;
        for (char& ch : orig_text) {
          if (ch == '\t') {
            ch = '$';
          }
        }

        // Preprocess first page: first, delete all color markers
        size_t offset = first_page.find("\tC");
        while (offset != std::string::npos) {
          first_page = first_page.substr(0, offset) + first_page.substr(offset + 3);
          offset = first_page.find("\tC");
        }
        // Preprocess first page: delete all lines that don't start with \t
        offset = first_page.find('\t');
        if (offset == std::string::npos) {
          first_page.clear();
        } else {
          first_page = first_page.substr(offset);
        }
        // Preprocess first page: merge lines that don't begin with \t
        for (offset = 0; offset < first_page.size(); offset++) {
          if (first_page[offset] == '\n' && first_page[offset + 1] != '\t') {
            first_page = first_page.substr(0, offset) + first_page.substr(offset + 1);
            offset--;
          }
        }

        // Split first page into tags, and collapse whitespace in the tag names
        std::vector<std::string> tags;
        auto lines = phosg::split(first_page, '\n');
        for (const auto& line : lines) {
          std::string tag;
          if (line[0] == '\t' && line[1] == 'D') {
            tag = "D: " + line.substr(2);
          } else if (line[0] == '\t' && line[1] == 'S') {
            tag = "S: " + line.substr(2);
          }
          if (!tag.empty()) {
            for (size_t offset = tag.find("  "); offset != std::string::npos; offset = tag.find("  ")) {
              tag = tag.substr(0, offset) + tag.substr(offset + 1);
            }
            tags.emplace_back(std::move(tag));
          }
        }
        phosg::strip_leading_whitespace(orig_text);

        if (!card_text_pages.emplace(card_id, std::move(pages)).second) {
          throw std::runtime_error("duplicate card text id");
        }
        if (!card_text.emplace(card_id, std::move(orig_text)).second) {
          throw std::runtime_error("duplicate card text id");
        }
        if (!card_tags.emplace(card_id, std::move(tags)).second) {
          throw std::logic_error("duplicate card tags id");
        }

        r.go((r.where() + 0x3FF) & (~0x3FF));
      }
    }
  } catch (const std::exception& e) {
    static_game_data_log.warning_f("Failed to load card text: {}", e.what());
  }

  std::unordered_map<uint32_t, std::pair<std::string, std::string>> card_dice_text;
  try {
    std::string text_bin_data;
    if (!decompressed_dice_text_filename.empty() && std::filesystem::is_regular_file(decompressed_dice_text_filename)) {
      text_bin_data = phosg::load_file(decompressed_dice_text_filename);
    } else if (!dice_text_filename.empty() && std::filesystem::is_regular_file(dice_text_filename)) {
      text_bin_data = prs_decompress(phosg::load_file(dice_text_filename));
    }
    if (!text_bin_data.empty()) {
      phosg::StringReader r(text_bin_data);

      while (!r.eof()) {
        uint32_t card_id = r.get_u32l();
        std::string dice_caption{r.read(0xFE)};
        std::string dice_text{r.read(0xFE)};
        phosg::strip_trailing_zeroes(dice_caption);
        phosg::strip_trailing_zeroes(dice_text);
        card_dice_text.emplace(card_id, make_pair(std::move(dice_caption), std::move(dice_text)));
      }
    }
  } catch (const std::exception& e) {
    static_game_data_log.warning_f("Failed to load card dice text: {}", e.what());
  }

  try {
    std::string decompressed_data;
    try {
      decompressed_data = phosg::load_file(decompressed_filename);
      this->compressed_card_definitions.clear();
    } catch (const phosg::cannot_open_file&) {
      this->compressed_card_definitions = phosg::load_file(filename);
      decompressed_data = prs_decompress(this->compressed_card_definitions);
    }

    // The client can't handle files larger than this
    if (decompressed_data.size() > 0x36EC0) {
      throw std::runtime_error("decompressed card list data is too long");
    }
    this->defs_hash = phosg::fnv1a64(decompressed_data);

    // The card definitions file is a standard REL file; the root offset points to an ArrayRef which specifies an array
    // of CardDefinition structs
    phosg::StringReader r(decompressed_data);
    const auto& footer = r.pget<RELFileFooterBE>(r.size() - sizeof(RELFileFooterBE));
    uint32_t offset = r.pget_u32b(footer.root_offset);
    uint32_t count = r.pget_u32b(footer.root_offset + 4);
    if (offset > decompressed_data.size() || ((offset + count * sizeof(CardDefinition)) > decompressed_data.size())) {
      throw std::runtime_error("definitions array reference out of bounds");
    }
    CardDefinition* defs = reinterpret_cast<CardDefinition*>(decompressed_data.data() + offset);
    for (size_t x = 0; x < count; x++) {
      auto& def = defs[x];

      // The last card entry has the build date and some other metadata (and isn't a real card, obviously), so skip it.
      // The game detects this by checking for a negative value in type, which we also do here.
      if (static_cast<int8_t>(def.type) < 0) {
        continue;
      }

      auto entry = std::make_shared<CardEntry>(CardEntry{def, {}, "", "", "", {}});
      if (!this->card_definitions.emplace(entry->def.card_id, entry).second) {
        throw std::runtime_error(std::format("duplicate card id: {:08X}", entry->def.card_id));
      }

      // Some cards intentionally have the same name, so we just leave the extras unindexed (they can still be looked
      // up by ID, of course)
      std::string name = entry->def.en_name.decode(Language::ENGLISH);
      this->card_definitions_by_name.emplace(name, entry);
      this->card_definitions_by_name_normalized.emplace(this->normalize_card_name(name), entry);

      entry->def.hp.decode_code();
      entry->def.ap.decode_code();
      entry->def.tp.decode_code();
      entry->def.mv.decode_code();
      entry->def.decode_range();

      if (!text_filename.empty() || !decompressed_text_filename.empty()) {
        try {
          entry->text_pages = std::move(card_text_pages.at(def.card_id));
        } catch (const std::out_of_range&) {
        }
        try {
          entry->text = std::move(card_text.at(def.card_id));
        } catch (const std::out_of_range&) {
        }
        try {
          entry->debug_tags = std::move(card_tags.at(def.card_id));
        } catch (const std::out_of_range&) {
        }
      }
      if (!dice_text_filename.empty() || !decompressed_dice_text_filename.empty()) {
        try {
          auto& dice_text_it = card_dice_text.at(def.card_id);
          entry->dice_caption = std::move(dice_text_it.first);
          entry->dice_text = std::move(dice_text_it.second);
        } catch (const std::out_of_range&) {
        }
      }
    }

    if (this->compressed_card_definitions.empty()) {
      uint64_t start = phosg::now();
      this->compressed_card_definitions = prs_compress_optimal(decompressed_data);
      uint64_t diff = phosg::now() - start;
      static_game_data_log.info_f(
          "Compressed card definitions ({} bytes -> {} bytes) in {}us",
          decompressed_data.size(), this->compressed_card_definitions.size(), diff);
    }

    if (this->compressed_card_definitions.size() > 0x7BF8) {
      // Try to reduce the compressed size by clearing out text
      static_game_data_log.info_f("Compressed card list data is too long (0x{:X} bytes); removing text", this->compressed_card_definitions.size());
      for (size_t x = 0; x < count; x++) {
        if (static_cast<int8_t>(defs[x].type) < 0) {
          continue;
        }
        defs[x].jp_name.clear();
        defs[x].jp_short_name.clear();
      }
      uint64_t start = phosg::now();
      this->compressed_card_definitions = prs_compress_optimal(decompressed_data.data(), decompressed_data.size());
      uint64_t diff = phosg::now() - start;
      static_game_data_log.info_f(
          "Compressed card definitions (0x{:X} bytes -> 0x{:X} bytes) in {}us",
          decompressed_data.size(), this->compressed_card_definitions.size(), diff);
    }

    if (this->compressed_card_definitions.size() > 0x7BF8) {
      throw std::runtime_error("compressed card list data is too long");
    }

    static_game_data_log.info_f("Indexed {} Episode 3 card definitions", this->card_definitions.size());
  } catch (const std::exception& e) {
    static_game_data_log.warning_f("Failed to load Episode 3 card update: {}", e.what());
  }
}

const std::string& CardIndex::get_compressed_definitions() const {
  if (this->compressed_card_definitions.empty()) {
    throw std::runtime_error("card definitions are not available");
  }
  return this->compressed_card_definitions;
}

std::shared_ptr<const CardIndex::CardEntry> CardIndex::definition_for_id(uint32_t id) const {
  return this->card_definitions.at(id);
}

std::shared_ptr<const CardIndex::CardEntry> CardIndex::definition_for_name(const std::string& name) const {
  return this->card_definitions_by_name.at(name);
}

std::shared_ptr<const CardIndex::CardEntry> CardIndex::definition_for_name_normalized(const std::string& name) const {
  return this->card_definitions_by_name_normalized.at(this->normalize_card_name(name));
}

std::set<uint32_t> CardIndex::all_ids() const {
  std::set<uint32_t> ret;
  for (const auto& it : this->card_definitions) {
    ret.emplace(it.first);
  }
  return ret;
}

uint64_t CardIndex::definitions_hash() const {
  return this->defs_hash;
}

phosg::JSON CardIndex::definitions_json() const {
  phosg::JSON ret = phosg::JSON::dict();
  for (const auto& it : this->card_definitions_by_name) {
    ret.emplace(it.first, it.second->def.json());
  }
  return ret;
}

std::string CardIndex::normalize_card_name(const std::string& name) {
  std::string ret;
  for (char ch : name) {
    if (ch == ' ') {
      continue;
    }
    ret.push_back(tolower(ch));
  }
  return ret;
}

MapIndex::VersionedMap::VersionedMap(std::shared_ptr<const MapDefinition> map, Language language)
    : map(map), language(language) {}

MapIndex::VersionedMap::VersionedMap(std::string&& compressed_data, Language language) : language(language) {
  std::string decompressed = prs_decompress(compressed_data);
  if (decompressed.size() == sizeof(MapDefinitionTrial)) {
    this->map = std::make_shared<MapDefinition>(*reinterpret_cast<const MapDefinitionTrial*>(decompressed.data()));
    // Don't set compressed_data here, since it contains NTE-format data - it will be lazily computed when needed
  } else if (decompressed.size() == sizeof(MapDefinition)) {
    this->map = std::make_shared<MapDefinition>(*reinterpret_cast<const MapDefinition*>(decompressed.data()));
    this->compressed_data = std::make_shared<std::string>(std::move(compressed_data));
  } else {
    throw std::runtime_error(std::format(
        "decompressed data size is incorrect (expected {} bytes, read {} bytes)",
        sizeof(MapDefinition), decompressed.size()));
  }
}

std::shared_ptr<const MapDefinitionTrial> MapIndex::VersionedMap::trial() const {
  if (!this->trial_map) {
    this->trial_map = std::make_shared<MapDefinitionTrial>(*this->map);
  }
  return this->trial_map;
}

std::shared_ptr<const std::string> MapIndex::VersionedMap::compressed(bool trial) const {
  if (trial) {
    if (!this->compressed_data_trial) {
      auto md = this->trial();
      this->compressed_data_trial = std::make_shared<std::string>(prs_compress_optimal(md.get(), sizeof(*md)));
    }
    return this->compressed_data_trial;
  } else {
    if (!this->compressed_data) {
      this->compressed_data = std::make_shared<std::string>(prs_compress_optimal(this->map.get(), sizeof(*this->map)));
    }
    return this->compressed_data;
  }
}

std::shared_ptr<const std::string> MapIndex::VersionedMap::trial_download() const {
  if (!this->download_data_trial) {
    MapDefinitionTrial trial_map = *this->map;
    trial_map.tag = 0x96;
    this->download_data_trial = std::make_shared<std::string>(prs_compress_optimal(&trial_map, sizeof(trial_map)));
  }
  return this->download_data_trial;
}

MapIndex::Map::Map(std::shared_ptr<const VersionedMap> initial_version, uint8_t visibility_flags)
    : map_number(initial_version->map->map_number),
      visibility_flags(visibility_flags),
      initial_version(initial_version) {
  size_t lang_index = static_cast<size_t>(this->initial_version->language);
  this->versions.resize(lang_index + 1);
  this->versions[lang_index] = initial_version;
}

void MapIndex::Map::add_version(std::shared_ptr<const VersionedMap> vm) {
  size_t lang_index = static_cast<size_t>(vm->language);
  if (this->versions.size() <= lang_index) {
    this->versions.resize(lang_index + 1);
  }
  if (this->versions[lang_index]) {
    throw std::runtime_error("map version already exists");
  }
  this->initial_version->map->assert_semantically_equivalent(*vm->map);
  this->versions[lang_index] = vm;
}

bool MapIndex::Map::has_version(Language language) const {
  size_t lang_index = static_cast<size_t>(language);
  return (this->versions.size() > lang_index) && !!this->versions[lang_index];
}

std::shared_ptr<const MapIndex::VersionedMap> MapIndex::Map::version(Language language) const {
  size_t lang_index = static_cast<size_t>(language);

  // If the requested language exists, return it
  if ((lang_index < this->versions.size()) && this->versions[lang_index]) {
    return this->versions[lang_index];
  }
  // If English exists, return it
  constexpr size_t english_lang_index = static_cast<size_t>(Language::ENGLISH);
  if ((english_lang_index < this->versions.size()) && this->versions[english_lang_index]) {
    return this->versions[english_lang_index];
  }
  // Return the first version that exists
  for (const auto& vm : this->versions) {
    if (vm) {
      return vm;
    }
  }
  // This should never happen because Map cannot be constructed without an initial_version
  throw std::logic_error("no map versions exist");
}

MapIndex::Category::Category(uint32_t category_id, const phosg::JSON& json)
    : category_id(category_id),
      visibility_flags(json.get_int("VisibilityFlags")),
      name(json.get_string("Name", "")),
      description(json.get_string("Description", "")) {}

MapIndex::MapIndex(const std::string& directory, bool raise_on_any_failure) {
  std::map<uint32_t, std::shared_ptr<Map>> mutable_maps;

  auto try_add_map_file = [&](std::shared_ptr<Category> category, const std::string& file_path) -> void {
    try {
      std::string_view filename = phosg::basename(file_path);
      std::string_view base_filename;
      std::string compressed_data;
      std::shared_ptr<MapDefinition> decompressed_data;
      if (filename.ends_with(".mnmd") || filename.ends_with(".bind")) {
        decompressed_data = std::make_shared<MapDefinition>(phosg::load_object_file<MapDefinition>(file_path));
        base_filename = filename.substr(0, filename.size() - 5);
      } else if (filename.ends_with(".mnm") || filename.ends_with(".bin")) {
        compressed_data = phosg::load_file(file_path);
        base_filename = filename.substr(0, filename.size() - 4);
      } else if (filename.ends_with(".bin.gci") || filename.ends_with(".mnm.gci")) {
        compressed_data = decode_gci_data(phosg::load_file(file_path));
        base_filename = filename.substr(0, filename.size() - 8);
      } else if (filename.ends_with(".gci")) {
        compressed_data = decode_gci_data(phosg::load_file(file_path));
        base_filename = filename.substr(0, filename.size() - 4);
      } else if (filename.ends_with(".bin.vms") || filename.ends_with(".mnm.vms")) {
        compressed_data = decode_vms_data(phosg::load_file(file_path));
        base_filename = filename.substr(0, filename.size() - 8);
      } else if (filename.ends_with(".vms")) {
        compressed_data = decode_vms_data(phosg::load_file(file_path));
        base_filename = filename.substr(0, filename.size() - 4);
      } else if (filename.ends_with(".bin.dlq") || filename.ends_with(".mnm.dlq")) {
        compressed_data = decode_dlq_data(phosg::load_file(file_path));
        base_filename = filename.substr(0, filename.size() - 8);
      } else if (filename.ends_with(".dlq")) {
        compressed_data = decode_dlq_data(phosg::load_file(file_path));
        base_filename = filename.substr(0, filename.size() - 4);
      } else {
        return; // Silently skip file
      }

      if (base_filename.size() < 2) {
        throw std::runtime_error("filename too short for language code");
      }
      if ((base_filename[base_filename.size() - 2] != '-') && (base_filename[base_filename.size() - 2] != '_')) {
        throw std::runtime_error("language code not present");
      }
      Language language = language_for_char(base_filename[base_filename.size() - 1]);

      std::shared_ptr<VersionedMap> vm;
      if (decompressed_data) {
        vm = std::make_shared<VersionedMap>(decompressed_data, language);
      } else if (!compressed_data.empty()) {
        vm = std::make_shared<VersionedMap>(std::move(compressed_data), language);
      } else {
        throw std::runtime_error("unknown map file format");
      }

      uint8_t visibility_flags = category ? category->visibility_flags : 0x00;

      std::string name = vm->map->name.decode(vm->language);
      auto map_it = mutable_maps.find(vm->map->map_number);
      if (map_it == mutable_maps.end()) {
        map_it = mutable_maps.emplace(vm->map->map_number, std::make_shared<Map>(vm, visibility_flags)).first;
        this->maps.emplace(vm->map->map_number, map_it->second);

        std::string in_category_str;
        if (category) {
          in_category_str = std::format(" in category {}", category->name);
          category->add_map(map_it->second);
        }
        static_game_data_log.debug_f("({}) Created Episode 3 map {:08X} {}{} ({}; {})",
            filename,
            vm->map->map_number,
            char_for_language(vm->language),
            in_category_str,
            vm->map->is_quest() ? "quest" : "free",
            name);
      } else {
        if (map_it->second->visibility_flags != visibility_flags) {
          throw std::runtime_error(std::format(
              "visibility flags {:02X} for added map {} do not match existing flags {}",
              map_it->second->visibility_flags, file_path, visibility_flags));
        }
        map_it->second->add_version(vm);
        static_game_data_log.debug_f("({}) Added Episode 3 map version {:08X} {} ({}; {})",
            filename,
            vm->map->map_number,
            char_for_language(vm->language),
            vm->map->is_quest() ? "quest" : "free",
            name);
      }
      this->maps_by_name.emplace(vm->map->name.decode(vm->language), map_it->second);

    } catch (const std::exception& e) {
      if (raise_on_any_failure) {
        throw;
      }
      static_game_data_log.warning_f("Failed to index Episode 3 map {}: {}", file_path, e.what());
    }
  };

  std::vector<std::filesystem::directory_entry> cat_items;
  for (const auto& cat_item : std::filesystem::directory_iterator(directory)) {
    cat_items.emplace_back(cat_item);
  }
  auto sort_fn = +[](const std::filesystem::directory_entry& a, const std::filesystem::directory_entry& b) -> bool {
    return a.path().filename().string() < b.path().filename().string();
  };
  sort(cat_items.begin(), cat_items.end(), sort_fn);

  for (const auto& cat_item : cat_items) {
    std::string cat_dir_path = cat_item.path().string();

    if (cat_item.is_directory()) {
      std::shared_ptr<Category> category;
      try {
        std::string json_filename = std::format("{}/{}", cat_item.path().string(), "category.json");
        auto category_json = phosg::JSON::parse(phosg::load_file(json_filename));
        uint32_t category_id = this->categories.size() + 1;
        auto category = std::make_shared<Category>(category_id, category_json);
        this->categories.emplace(category_id, category);
        static_game_data_log.debug_f("({}) Created Episode 3 map category {:08X} ({})",
            cat_item.path().filename().string(), category_id, category->name);

        for (const auto& map_item : std::filesystem::directory_iterator(cat_item)) {
          try_add_map_file(category, map_item.path().string());
        }

      } catch (const std::exception& e) {
        if (raise_on_any_failure) {
          throw;
        }
        static_game_data_log.warning_f("Failed to index Episode 3 map category {}: {}", cat_item.path().string(), e.what());
      }

    } else {
      try_add_map_file(nullptr, cat_dir_path);
    }
  }
}

const std::string& MapIndex::get_compressed_list(size_t num_players, Language language, bool is_trial) const {
  if (num_players == 0) {
    throw std::runtime_error("cannot generate map list for no players");
  }
  if (num_players > 4) {
    throw std::logic_error("player count is too high in map list generation");
  }

  auto& compressed_lists = is_trial ? this->compressed_map_lists_trial : this->compressed_map_lists_final;

  size_t lang_index = static_cast<size_t>(language);
  if (lang_index >= compressed_lists.size()) {
    compressed_lists.resize(lang_index + 1);
  }
  std::string& compressed_map_list = compressed_lists[lang_index].at(num_players - 1);
  if (compressed_map_list.empty()) {
    phosg::StringWriter entries_w;
    phosg::StringWriter strings_w;

    auto vis_flag = is_trial
        ? Episode3::MapIndex::VisibilityFlag::ONLINE_TRIAL
        : Episode3::MapIndex::VisibilityFlag::ONLINE_FINAL;

    size_t num_maps = 0;
    for (const auto& map_it : this->maps) {
      if (!map_it.second->check_visibility_flag(vis_flag)) {
        continue;
      }

      auto vm = map_it.second->version(language);
      size_t map_num_players = 0;
      for (size_t z = 0; z < 4; z++) {
        uint8_t player_type = vm->map->entry_states[z].player_type;
        if (player_type == 0x00 || player_type == 0x01 || player_type == 0xFF) {
          map_num_players++;
        }
      }
      if (map_num_players < num_players) {
        continue;
      }

      MapList::Entry e;
      e.map_x = vm->map->map_x;
      e.map_y = vm->map->map_y;
      e.environment_number = vm->map->environment_number;
      e.map_number = vm->map->map_number;
      e.width = vm->map->width;
      e.height = vm->map->height;
      MapDefinition::rewrite_map_tiles_for_preview(
          e.map_tiles,
          vm->map->map_tiles,
          vm->map->start_tile_definitions,
          vm->map->default_rules.lone_player,
          is_trial);
      e.modification_tiles = vm->map->overlay_state.tiles;

      e.name_offset = strings_w.size();
      strings_w.write(vm->map->name.data, vm->map->name.used_chars_8());
      strings_w.put_u8(0);
      e.location_name_offset = strings_w.size();
      strings_w.write(vm->map->location_name.data, vm->map->location_name.used_chars_8());
      strings_w.put_u8(0);
      e.quest_name_offset = strings_w.size();
      strings_w.write(vm->map->quest_name.data, vm->map->quest_name.used_chars_8());
      strings_w.put_u8(0);
      e.description_offset = strings_w.size();
      strings_w.write(vm->map->description.data, vm->map->description.used_chars_8());
      strings_w.put_u8(0);
      e.map_category = vm->map->map_category;

      entries_w.put(e);
      num_maps++;
    }

    MapList header;
    header.num_maps = num_maps;
    header.unknown_a1 = 0;
    header.strings_offset = entries_w.size();
    header.total_size = sizeof(MapList) + entries_w.size() + strings_w.size();

    PRSCompressor prs;
    prs.add(&header, sizeof(header));
    prs.add(entries_w.str());
    prs.add(strings_w.str());

    phosg::StringWriter compressed_w;
    compressed_w.put_u32b(prs.input_size());
    compressed_w.write(prs.close());
    compressed_map_list = std::move(compressed_w.str());
    if (compressed_map_list.size() > 0x7BEC) {
      throw std::runtime_error(std::format("compressed {} map list for {} players is too large (0x{:X} bytes)",
          is_trial ? "trial" : "final", num_players, compressed_map_list.size()));
    }
    size_t decompressed_size = sizeof(header) + entries_w.size() + strings_w.size();
    static_game_data_log.info_f(
        "Generated Episode 3 compressed {} map list for {} player(s) ({} maps; 0x{:X} -> 0x{:X} bytes)",
        is_trial ? "trial" : "final", num_players, num_maps, decompressed_size, compressed_map_list.size());
  }
  return compressed_map_list;
}

COMDeckIndex::COMDeckIndex(const std::string& filename) {
  try {
    auto json = phosg::JSON::parse(phosg::load_file(filename));
    for (const auto& def_json : json.as_list()) {
      auto& def = this->decks.emplace_back(std::make_shared<COMDeckDefinition>());
      def->index = this->decks.size() - 1;
      def->player_name = def_json->at(0).as_string();
      def->deck_name = def_json->at(1).as_string();
      def->ai_params_index = def_json->at(2).as_int();
      def->player_level = def_json->at(3).as_int();
      auto card_ids_json = def_json->at(4);
      for (size_t z = 0; z < 0x1F; z++) {
        def->card_ids[z] = card_ids_json.at(z).as_int();
      }
      if (!this->decks_by_name.emplace(def->deck_name, def).second) {
        throw std::runtime_error("duplicate COM deck name: " + def->deck_name);
      }
    }
  } catch (const std::exception& e) {
    static_game_data_log.warning_f("Failed to load Episode 3 COM decks: {}", e.what());
  }
}

size_t COMDeckIndex::num_decks() const {
  return this->decks.size();
}

std::shared_ptr<const COMDeckDefinition> COMDeckIndex::deck_for_index(size_t which) const {
  return this->decks.at(which);
}

std::shared_ptr<const COMDeckDefinition> COMDeckIndex::deck_for_name(const std::string& which) const {
  return this->decks_by_name.at(which);
}

std::shared_ptr<const COMDeckDefinition> COMDeckIndex::random_deck() const {
  return this->decks[phosg::random_object<size_t>() % this->decks.size()];
}

phosg::JSON COMDeckIndex::json() const {
  auto ret = phosg::JSON::list();
  for (const auto& deck : this->decks) {
    ret.emplace_back(deck->json());
  }
  return ret;
}

} // namespace Episode3

template <>
Episode3::HPType phosg::enum_for_name<Episode3::HPType>(const char* name) {
  if (!strcmp(name, "DEFEAT_PLAYER")) {
    return Episode3::HPType::DEFEAT_PLAYER;
  } else if (!strcmp(name, "DEFEAT_TEAM")) {
    return Episode3::HPType::DEFEAT_TEAM;
  } else if (!strcmp(name, "COMMON_HP")) {
    return Episode3::HPType::COMMON_HP;
  } else {
    throw std::out_of_range("invalid HP type name");
  }
}

template <>
const char* phosg::name_for_enum<Episode3::HPType>(Episode3::HPType hp_type) {
  switch (hp_type) {
    case Episode3::HPType::DEFEAT_PLAYER:
      return "DEFEAT_PLAYER";
    case Episode3::HPType::DEFEAT_TEAM:
      return "DEFEAT_TEAM";
    case Episode3::HPType::COMMON_HP:
      return "COMMON_HP";
    default:
      throw std::out_of_range("invalid HP type");
  }
}

template <>
Episode3::DiceExchangeMode phosg::enum_for_name<Episode3::DiceExchangeMode>(const char* name) {
  if (!strcmp(name, "HIGH_ATK")) {
    return Episode3::DiceExchangeMode::HIGH_ATK;
  } else if (!strcmp(name, "HIGH_DEF")) {
    return Episode3::DiceExchangeMode::HIGH_DEF;
  } else if (!strcmp(name, "NONE")) {
    return Episode3::DiceExchangeMode::NONE;
  } else {
    throw std::out_of_range("invalid dice exchange mode name");
  }
}

template <>
const char* phosg::name_for_enum<Episode3::DiceExchangeMode>(Episode3::DiceExchangeMode dice_exchange_mode) {
  switch (dice_exchange_mode) {
    case Episode3::DiceExchangeMode::HIGH_ATK:
      return "HIGH_ATK";
    case Episode3::DiceExchangeMode::HIGH_DEF:
      return "HIGH_DEF";
    case Episode3::DiceExchangeMode::NONE:
      return "NONE";
    default:
      throw std::out_of_range("invalid dice exchange mode");
  }
}

template <>
Episode3::AllowedCards phosg::enum_for_name<Episode3::AllowedCards>(const char* name) {
  if (!strcmp(name, "ALL")) {
    return Episode3::AllowedCards::ALL;
  } else if (!strcmp(name, "N_ONLY")) {
    return Episode3::AllowedCards::N_ONLY;
  } else if (!strcmp(name, "N_R_ONLY")) {
    return Episode3::AllowedCards::N_R_ONLY;
  } else if (!strcmp(name, "N_R_S_ONLY")) {
    return Episode3::AllowedCards::N_R_S_ONLY;
  } else {
    throw std::out_of_range("invalid allowed cards name");
  }
}

template <>
const char* phosg::name_for_enum<Episode3::AllowedCards>(Episode3::AllowedCards allowed_cards) {
  switch (allowed_cards) {
    case Episode3::AllowedCards::ALL:
      return "ALL";
    case Episode3::AllowedCards::N_ONLY:
      return "N_ONLY";
    case Episode3::AllowedCards::N_R_ONLY:
      return "N_R_ONLY";
    case Episode3::AllowedCards::N_R_S_ONLY:
      return "N_R_S_ONLY";
    default:
      return "__INVALID__";
  }
}

template <>
const char* phosg::name_for_enum<Episode3::BattlePhase>(Episode3::BattlePhase phase) {
  switch (phase) {
    case Episode3::BattlePhase::INVALID_00:
      return "INVALID_00";
    case Episode3::BattlePhase::DICE:
      return "DICE";
    case Episode3::BattlePhase::SET:
      return "SET";
    case Episode3::BattlePhase::MOVE:
      return "MOVE";
    case Episode3::BattlePhase::ACTION:
      return "ACTION";
    case Episode3::BattlePhase::DRAW:
      return "DRAW";
    case Episode3::BattlePhase::INVALID_FF:
      return "INVALID_FF";
    default:
      return "__INVALID__";
  }
}

template <>
const char* phosg::name_for_enum<Episode3::SetupPhase>(Episode3::SetupPhase phase) {
  switch (phase) {
    case Episode3::SetupPhase::REGISTRATION:
      return "REGISTRATION";
    case Episode3::SetupPhase::STARTER_ROLLS:
      return "STARTER_ROLLS";
    case Episode3::SetupPhase::HAND_REDRAW_OPTION:
      return "HAND_REDRAW_OPTION";
    case Episode3::SetupPhase::MAIN_BATTLE:
      return "MAIN_BATTLE";
    case Episode3::SetupPhase::BATTLE_ENDED:
      return "BATTLE_ENDED";
    case Episode3::SetupPhase::INVALID_FF:
      return "INVALID_FF";
    default:
      return "__INVALID__";
  }
}

template <>
const char* phosg::name_for_enum<Episode3::RegistrationPhase>(Episode3::RegistrationPhase phase) {
  switch (phase) {
    case Episode3::RegistrationPhase::AWAITING_NUM_PLAYERS:
      return "AWAITING_NUM_PLAYERS";
    case Episode3::RegistrationPhase::AWAITING_PLAYERS:
      return "AWAITING_PLAYERS";
    case Episode3::RegistrationPhase::AWAITING_DECKS:
      return "AWAITING_DECKS";
    case Episode3::RegistrationPhase::REGISTERED:
      return "REGISTERED";
    case Episode3::RegistrationPhase::BATTLE_STARTED:
      return "BATTLE_STARTED";
    case Episode3::RegistrationPhase::INVALID_FF:
      return "INVALID_FF";
    default:
      return "__INVALID__";
  }
}

template <>
const char* phosg::name_for_enum<Episode3::ActionSubphase>(Episode3::ActionSubphase phase) {
  switch (phase) {
    case Episode3::ActionSubphase::ATTACK:
      return "ATTACK";
    case Episode3::ActionSubphase::DEFENSE:
      return "DEFENSE";
    case Episode3::ActionSubphase::INVALID_FF:
      return "INVALID_FF";
    default:
      return "__INVALID__";
  }
}

template <>
const char* phosg::name_for_enum<Episode3::AttackMedium>(Episode3::AttackMedium medium) {
  switch (medium) {
    case Episode3::AttackMedium::UNKNOWN:
      return "UNKNOWN";
    case Episode3::AttackMedium::PHYSICAL:
      return "PHYSICAL";
    case Episode3::AttackMedium::TECH:
      return "TECH";
    case Episode3::AttackMedium::UNKNOWN_03:
      return "UNKNOWN_03";
    case Episode3::AttackMedium::INVALID_FF:
      return "INVALID_FF";
    default:
      return "__INVALID__";
  }
}

template <>
const char* phosg::name_for_enum<Episode3::CriterionCode>(Episode3::CriterionCode code) {
  switch (code) {
    case Episode3::CriterionCode::NONE:
      return "NONE";
    case Episode3::CriterionCode::HU_CLASS_SC:
      return "HU_CLASS_SC";
    case Episode3::CriterionCode::RA_CLASS_SC:
      return "RA_CLASS_SC";
    case Episode3::CriterionCode::FO_CLASS_SC:
      return "FO_CLASS_SC";
    case Episode3::CriterionCode::SELF_OR_ALLY:
      return "SELF_OR_ALLY";
    case Episode3::CriterionCode::NOT_SELF:
      return "NOT_SELF";
    case Episode3::CriterionCode::ALLY_ONLY:
      return "ALLY_ONLY";
    case Episode3::CriterionCode::FC:
      return "FC";
    case Episode3::CriterionCode::NOT_SC:
      return "NOT_SC";
    case Episode3::CriterionCode::SC:
      return "SC";
    case Episode3::CriterionCode::HU_OR_RA_CLASS_SC:
      return "HU_OR_RA_CLASS_SC";
    case Episode3::CriterionCode::HUNTER_NON_ANDROID_SC:
      return "HUNTER_NON_ANDROID_SC";
    case Episode3::CriterionCode::HUNTER_HU_CLASS_MALE_SC:
      return "HUNTER_HU_CLASS_MALE_SC";
    case Episode3::CriterionCode::HUNTER_FEMALE_SC:
      return "HUNTER_FEMALE_SC";
    case Episode3::CriterionCode::HUNTER_NON_RA_CLASS_HUMAN_SC:
      return "HUNTER_NON_RA_CLASS_HUMAN_SC";
    case Episode3::CriterionCode::HUNTER_HU_CLASS_ANDROID_SC:
      return "HUNTER_HU_CLASS_ANDROID_SC";
    case Episode3::CriterionCode::HUNTER_NON_RA_CLASS_NON_NEWMAN_SC:
      return "HUNTER_NON_RA_CLASS_NON_NEWMAN_SC";
    case Episode3::CriterionCode::HUNTER_NON_NEWMAN_NON_FORCE_MALE_SC:
      return "HUNTER_NON_NEWMAN_NON_FORCE_MALE_SC";
    case Episode3::CriterionCode::HUNTER_HUNEWEARL_CLASS_SC:
      return "HUNTER_HUNEWEARL_CLASS_SC";
    case Episode3::CriterionCode::HUNTER_RA_CLASS_MALE_SC:
      return "HUNTER_RA_CLASS_MALE_SC";
    case Episode3::CriterionCode::HUNTER_RA_CLASS_FEMALE_SC:
      return "HUNTER_RA_CLASS_FEMALE_SC";
    case Episode3::CriterionCode::HUNTER_RA_OR_FO_CLASS_FEMALE_SC:
      return "HUNTER_RA_OR_FO_CLASS_FEMALE_SC";
    case Episode3::CriterionCode::HUNTER_HU_OR_RA_CLASS_HUMAN_SC:
      return "HUNTER_HU_OR_RA_CLASS_HUMAN_SC";
    case Episode3::CriterionCode::HUNTER_RA_CLASS_ANDROID_SC:
      return "HUNTER_RA_CLASS_ANDROID_SC";
    case Episode3::CriterionCode::HUNTER_FO_CLASS_FEMALE_SC:
      return "HUNTER_FO_CLASS_FEMALE_SC";
    case Episode3::CriterionCode::HUNTER_HUMAN_FEMALE_SC:
      return "HUNTER_HUMAN_FEMALE_SC";
    case Episode3::CriterionCode::HUNTER_ANDROID_SC:
      return "HUNTER_ANDROID_SC";
    case Episode3::CriterionCode::HU_OR_FO_CLASS_SC:
      return "HU_OR_FO_CLASS_SC";
    case Episode3::CriterionCode::RA_OR_FO_CLASS_SC:
      return "RA_OR_FO_CLASS_SC";
    case Episode3::CriterionCode::PHYSICAL_OR_UNKNOWN_ATTACK_MEDIUM:
      return "PHYSICAL_OR_UNKNOWN_ATTACK_MEDIUM";
    case Episode3::CriterionCode::TECH_OR_UNKNOWN_ATTACK_MEDIUM:
      return "TECH_OR_UNKNOWN_ATTACK_MEDIUM";
    case Episode3::CriterionCode::PHYSICAL_OR_TECH_OR_UNKNOWN_ATTACK_MEDIUM:
      return "PHYSICAL_OR_TECH_OR_UNKNOWN_ATTACK_MEDIUM";
    case Episode3::CriterionCode::NON_PHYSICAL_NON_UNKNOWN_ATTACK_MEDIUM_NON_SC:
      return "NON_PHYSICAL_NON_UNKNOWN_ATTACK_MEDIUM_NON_SC";
    case Episode3::CriterionCode::NON_PHYSICAL_NON_TECH_ATTACK_MEDIUM_NON_SC:
      return "NON_PHYSICAL_NON_TECH_ATTACK_MEDIUM_NON_SC";
    case Episode3::CriterionCode::NON_PHYSICAL_NON_TECH_NON_UNKNOWN_ATTACK_MEDIUM_NON_SC:
      return "NON_PHYSICAL_NON_TECH_NON_UNKNOWN_ATTACK_MEDIUM_NON_SC";
    default:
      return "__UNKNOWN__";
  }
}

template <>
const char* phosg::name_for_enum<Episode3::CardType>(Episode3::CardType type) {
  switch (type) {
    case Episode3::CardType::HUNTERS_SC:
      return "HUNTERS_SC";
    case Episode3::CardType::ARKZ_SC:
      return "ARKZ_SC";
    case Episode3::CardType::ITEM:
      return "ITEM";
    case Episode3::CardType::CREATURE:
      return "CREATURE";
    case Episode3::CardType::ACTION:
      return "ACTION";
    case Episode3::CardType::ASSIST:
      return "ASSIST";
    case Episode3::CardType::INVALID_FF:
      return "INVALID_FF";
    default:
      return "__UNKNOWN__";
  }
}

template <>
const char* phosg::name_for_enum<Episode3::CardClass>(Episode3::CardClass cc) {
  switch (cc) {
    case Episode3::CardClass::HU_SC:
      return "HU_SC";
    case Episode3::CardClass::RA_SC:
      return "RA_SC";
    case Episode3::CardClass::FO_SC:
      return "FO_SC";
    case Episode3::CardClass::NATIVE_CREATURE:
      return "NATIVE_CREATURE";
    case Episode3::CardClass::A_BEAST_CREATURE:
      return "A_BEAST_CREATURE";
    case Episode3::CardClass::MACHINE_CREATURE:
      return "MACHINE_CREATURE";
    case Episode3::CardClass::DARK_CREATURE:
      return "DARK_CREATURE";
    case Episode3::CardClass::GUARD_ITEM:
      return "GUARD_ITEM";
    case Episode3::CardClass::MAG_ITEM:
      return "MAG_ITEM";
    case Episode3::CardClass::SWORD_ITEM:
      return "SWORD_ITEM";
    case Episode3::CardClass::GUN_ITEM:
      return "GUN_ITEM";
    case Episode3::CardClass::CANE_ITEM:
      return "CANE_ITEM";
    case Episode3::CardClass::ATTACK_ACTION:
      return "ATTACK_ACTION";
    case Episode3::CardClass::DEFENSE_ACTION:
      return "DEFENSE_ACTION";
    case Episode3::CardClass::TECH:
      return "TECH";
    case Episode3::CardClass::PHOTON_BLAST:
      return "PHOTON_BLAST";
    case Episode3::CardClass::CONNECT_ONLY_ATTACK_ACTION:
      return "CONNECT_ONLY_ATTACK_ACTION";
    case Episode3::CardClass::BOSS_ATTACK_ACTION:
      return "BOSS_ATTACK_ACTION";
    case Episode3::CardClass::BOSS_TECH:
      return "BOSS_TECH";
    case Episode3::CardClass::ASSIST:
      return "ASSIST";
    default:
      return "__INVALID__";
  }
}

template <>
const char* phosg::name_for_enum<Episode3::ConditionType>(Episode3::ConditionType cond_type) {
  try {
    return Episode3::description_for_condition_type.at(static_cast<size_t>(cond_type)).name;
  } catch (const std::out_of_range&) {
    return "__INVALID__";
  }
}

template <>
const char* phosg::name_for_enum<Episode3::EffectWhen>(Episode3::EffectWhen when) {
  switch (when) {
    case Episode3::EffectWhen::NONE:
      return "NONE";
    case Episode3::EffectWhen::CARD_SET:
      return "CARD_SET";
    case Episode3::EffectWhen::AFTER_ANY_CARD_ATTACK:
      return "AFTER_ANY_CARD_ATTACK";
    case Episode3::EffectWhen::BEFORE_ANY_CARD_ATTACK:
      return "BEFORE_ANY_CARD_ATTACK";
    case Episode3::EffectWhen::BEFORE_DICE_PHASE_THIS_TEAM_TURN:
      return "BEFORE_DICE_PHASE_THIS_TEAM_TURN";
    case Episode3::EffectWhen::CARD_DESTROYED:
      return "CARD_DESTROYED";
    case Episode3::EffectWhen::AFTER_SET_PHASE:
      return "AFTER_SET_PHASE";
    case Episode3::EffectWhen::BEFORE_MOVE_PHASE:
      return "BEFORE_MOVE_PHASE";
    case Episode3::EffectWhen::UNKNOWN_0A:
      return "UNKNOWN_0A";
    case Episode3::EffectWhen::AFTER_ATTACK_TARGET_RESOLUTION:
      return "AFTER_ATTACK_TARGET_RESOLUTION";
    case Episode3::EffectWhen::AFTER_THIS_CARD_ATTACK:
      return "AFTER_THIS_CARD_ATTACK";
    case Episode3::EffectWhen::BEFORE_THIS_CARD_ATTACK:
      return "BEFORE_THIS_CARD_ATTACK";
    case Episode3::EffectWhen::BEFORE_ACT_PHASE:
      return "BEFORE_ACT_PHASE";
    case Episode3::EffectWhen::BEFORE_DRAW_PHASE:
      return "BEFORE_DRAW_PHASE";
    case Episode3::EffectWhen::AFTER_CARD_MOVE:
      return "AFTER_CARD_MOVE";
    case Episode3::EffectWhen::UNKNOWN_15:
      return "UNKNOWN_15";
    case Episode3::EffectWhen::AFTER_THIS_CARD_ATTACKED:
      return "AFTER_THIS_CARD_ATTACKED";
    case Episode3::EffectWhen::BEFORE_THIS_CARD_ATTACKED:
      return "BEFORE_THIS_CARD_ATTACKED";
    case Episode3::EffectWhen::AFTER_CREATURE_OR_HUNTER_SC_ATTACK:
      return "AFTER_CREATURE_OR_HUNTER_SC_ATTACK";
    case Episode3::EffectWhen::BEFORE_CREATURE_OR_HUNTER_SC_ATTACK:
      return "BEFORE_CREATURE_OR_HUNTER_SC_ATTACK";
    case Episode3::EffectWhen::UNKNOWN_22:
      return "UNKNOWN_22";
    case Episode3::EffectWhen::BEFORE_MOVE_PHASE_AND_AFTER_CARD_MOVE_FINAL:
      return "BEFORE_MOVE_PHASE_AND_AFTER_CARD_MOVE_FINAL";
    case Episode3::EffectWhen::UNKNOWN_29:
      return "UNKNOWN_29";
    case Episode3::EffectWhen::UNKNOWN_2A:
      return "UNKNOWN_2A";
    case Episode3::EffectWhen::UNKNOWN_2B:
      return "UNKNOWN_2B";
    case Episode3::EffectWhen::UNKNOWN_33:
      return "UNKNOWN_33";
    case Episode3::EffectWhen::UNKNOWN_34:
      return "UNKNOWN_34";
    case Episode3::EffectWhen::UNKNOWN_35:
      return "UNKNOWN_35";
    case Episode3::EffectWhen::ATTACK_STAT_OVERRIDES:
      return "ATTACK_STAT_OVERRIDES";
    case Episode3::EffectWhen::ATTACK_DAMAGE_ADJUSTMENT:
      return "ATTACK_DAMAGE_ADJUSTMENT";
    case Episode3::EffectWhen::DEFENSE_DAMAGE_ADJUSTMENT:
      return "DEFENSE_DAMAGE_ADJUSTMENT";
    case Episode3::EffectWhen::BEFORE_DICE_PHASE_ALL_TURNS_FINAL:
      return "BEFORE_DICE_PHASE_ALL_TURNS_FINAL";
    default:
      return "__INVALID__";
  }
}

template <>
const char* phosg::name_for_enum<Episode3::Direction>(Episode3::Direction d) {
  switch (d) {
    case Episode3::Direction::RIGHT:
      return "RIGHT";
    case Episode3::Direction::UP:
      return "UP";
    case Episode3::Direction::LEFT:
      return "LEFT";
    case Episode3::Direction::DOWN:
      return "DOWN";
    case Episode3::Direction::INVALID_FF:
      return "INVALID_FF";
    default:
      return "__INVALID__";
  }
}
