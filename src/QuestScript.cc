#include "QuestScript.hh"

#include <stdint.h>
#include <string.h>

#include <array>
#include <deque>
#include <filesystem>
#include <map>
#include <phosg/Math.hh>
#include <phosg/Strings.hh>
#include <resource_file/Emulators/PPC32Emulator.hh>
#include <resource_file/Emulators/SH4Emulator.hh>
#include <resource_file/Emulators/X86Emulator.hh>
#include <set>
#include <unordered_map>
#include <vector>

#include "BattleParamsIndex.hh"
#include "ClientFunctionIndex.hh"
#include "CommandFormats.hh"
#include "Compression.hh"
#include "StaticGameData.hh"

// This file documents PSO's quest script execution system.

// The quest execution system has several relevant data structures:
// - The quest script is a stream of binary data containing opcodes (as defined below), each followed by their
//   arguments. The offset of the code section of this stream is defined here.
// - The execution state specifies what the client should do on every frame. There are many possible states here, such
//   as waiting for the player to dismiss a chat bubble, choose an item from a menu, etc.
// - The function table is a list of offsets into the quest script which can be used as targets for jumps and calls, as
//   well as references to large data structures that don't fit in quest opcode arguments.
// - The quest registers are 32-bit integers referred to as r0-r255. In later versions, registers may contain floating-
//   point values, in which case they're referred to as f0-f255 (but they still occupy the same memory as r0-255).
// - The args list is a list of up to 8 32-bit values used for many quest opcodes in v3 and later. These opcodes are
//   preceded by one or more arg_push opcodes, which allow scripts the ability to pass values from immediate data,
//   registers, labels, or even pointers to registers. Opcodes that use the args list are tagged with F_ARGS below.
// - The stack is an array of 32-bit integers (16 of them on v1/v2, 64 of them on v3/v4), which is used by the call and
//   ret opcodes (which push and pop offsets into the quest script), but may also be used by the stack_push and
//   stack_pop opcodes to work with arbitrary data. There is protection from stack underflows (the caller receives the
//   value 0, or the thread terminates in case of the ret opcode), but there is no protection from overflows.
// - The quest flags are a per-character array of 1024 single-bit flags saved with the character data. (On Episode 3,
//   there are 8192 instead.) Each character has independent sets of quest flags for each difficulty level.
// - The quest counters are a per-character array of 16 32-bit values saved with the character data. (On Episode 3,
//   there are 48 instead.) Unlike quest flags, there is only one set of quest counters, used for all difficulties.
// - The event flags are an array of 0x100 bytes stored in the system file (not the character file).

using AttackData = BattleParamsIndex::AttackData;
using ResistData = BattleParamsIndex::ResistData;
using MovementData = BattleParamsIndex::MovementData;

static TextEncoding encoding_for_language(Language language) {
  return ((language == Language::JAPANESE) ? TextEncoding::SJIS : TextEncoding::ISO8859);
}

static std::string escape_string(std::string_view data, TextEncoding encoding = TextEncoding::UTF8) {
  std::string decoded;
  try {
    switch (encoding) {
      case TextEncoding::UTF8:
        decoded = data;
        break;
      case TextEncoding::UTF16:
      case TextEncoding::UTF16_ALWAYS_MARKED:
        decoded = tt_utf16_to_utf8(data);
        break;
      case TextEncoding::SJIS:
        decoded = tt_sega_sjis_to_utf8(data);
        break;
      case TextEncoding::ISO8859:
        decoded = tt_8859_to_utf8(data);
        break;
      case TextEncoding::ASCII:
        decoded = tt_ascii_to_utf8(data);
        break;
      default:
        return phosg::format_data_string(data);
    }
  } catch (const std::runtime_error&) {
    return phosg::format_data_string(data);
  }

  std::string ret = "\"";
  for (char ch : decoded) {
    if (ch == '\n') {
      ret += "\\n";
    } else if (ch == '\r') {
      ret += "\\r";
    } else if (ch == '\t') {
      ret += "\\t";
    } else if (static_cast<uint8_t>(ch) < 0x20) {
      ret += std::format("\\x{:02X}", ch);
    } else if (ch == '\'') {
      ret += "\\\'";
    } else if (ch == '\"') {
      ret += "\\\"";
    } else if (ch == '\\') {
      ret += "\\\\";
    } else {
      ret += ch;
    }
  }
  ret += "\"";
  return ret;
}

static std::string format_and_indent_data(const void* data, size_t size, uint64_t start_address) {
  std::string ret = "  ";
  auto write_fn = [&ret](const void* vdata, size_t size) -> void {
    const char* data = reinterpret_cast<const char*>(vdata);
    for (size_t z = 0; z < size; z++) {
      if (data[z] == '\n') {
        ret += "\n  ";
      } else {
        ret.push_back(data[z]);
      }
    }
  };
  phosg::format_data_custom(write_fn, data, size, start_address, phosg::FormatDataFlags::PRINT_ASCII);
  phosg::strip_trailing_whitespace(ret);
  return ret;
}

constexpr uint32_t v_flag(Version v) {
  return (1 << static_cast<uint32_t>(v));
}

QuestOpcodeIndex::OpcodeDefinition::Argument::Argument(Type type, const char* name, int64_t default_value)
    : type(type), data_type(DataType::NONE), name(name) {
  if (this->is_reg_tuple_type()) {
    if ((default_value < 2) || (default_value > 0xFF)) {
      throw std::logic_error("Invalid register count for REG_TUPLE_FIXED argument");
    }
    this->reg_count = default_value;
  } else {
    this->default_value = default_value;
  }
}

QuestOpcodeIndex::OpcodeDefinition::Argument::Argument(Type type, const char* name, const char* write_name)
    : type(type), data_type(DataType::NONE), name(name), write_name(write_name) {}

QuestOpcodeIndex::OpcodeDefinition::Argument::Argument(
    Type type, DataType data_type, const char* name, int64_t default_value)
    : Argument(type, name, default_value) {
  this->data_type = data_type;
}

QuestOpcodeIndex::OpcodeDefinition::Argument::Argument(Type type, std::vector<Argument> sub_args)
    : type(type), data_type(DataType::NONE), sub_args(std::move(sub_args)), name("") {}

QuestOpcodeIndex::OpcodeDefinition::Argument::Argument(Type type, std::initializer_list<Argument> sub_args)
    : type(type), data_type(DataType::NONE), sub_args(sub_args), name("") {}

QuestOpcodeIndex::OpcodeDefinition::Argument::Argument(Type type, std::vector<const char*> ro_names)
    : type(type), data_type(DataType::NONE), name("") {
  for (const auto& name : ro_names) {
    this->sub_args.emplace_back(Argument{Type::R_REG, name});
  }
}

QuestOpcodeIndex::OpcodeDefinition::Argument::Argument(Type type, std::initializer_list<const char*> ro_names)
    : type(type), data_type(DataType::NONE), name("") {
  for (const auto& name : ro_names) {
    this->sub_args.emplace_back(Argument{Type::R_REG, name});
  }
}

QuestOpcodeIndex::OpcodeDefinition::Argument::Argument(const phosg::JSON& json) {
  this->type = phosg::enum_for_name<Type>(json.get_string("Type").c_str());
  this->data_type = phosg::enum_for_name<DataType>(json.get_string("DataType", "NONE").c_str());
  if (json.count("SubArgs")) {
    for (const auto& sub_arg : json.get_list("SubArgs")) {
      this->sub_args.emplace_back(*sub_arg);
    }
  }
  this->reg_count = json.get_int("RegCount", 0);
  this->name = json.get_string("Name", "");
  this->write_name = json.get_string("WriteName", "");
  // TODO: Document this field in custom-quest-opcodes.json
  this->default_value = json.get_int("DefaultValue", NO_DEFAULT_VALUE);
}

phosg::JSON QuestOpcodeIndex::OpcodeDefinition::Argument::json() const {
  auto ret = phosg::JSON::dict();
  ret.emplace("Type", phosg::name_for_enum(this->type));
  if (this->data_type != DataType::NONE) {
    ret.emplace("DataType", phosg::name_for_enum(this->data_type));
  }
  if (!this->sub_args.empty()) {
    auto sub_args_json = phosg::JSON::list();
    for (const auto& sub_arg : this->sub_args) {
      sub_args_json.emplace_back(sub_arg.json());
    }
    ret.emplace("SubArgs", std::move(sub_args_json));
  }
  if (this->reg_count != 0) {
    ret.emplace("RegCount", this->reg_count);
  }
  if (!this->name.empty()) {
    ret.emplace("Name", this->name);
  }
  if (!this->write_name.empty()) {
    ret.emplace("WriteName", this->write_name);
  }
  if (this->default_value != NO_DEFAULT_VALUE) {
    ret.emplace("DefaultValue", this->default_value);
  }
  return ret;
}

QuestOpcodeIndex::OpcodeDefinition::OpcodeDefinition(const phosg::JSON& json) {
  this->opcode = json.get_int("Opcode");
  this->flags = json.get_int("Flags");
  for (const auto& name : json.get_list("Names")) {
    this->names.emplace_back(name->as_string());
  }
  for (const auto& arg : json.get_list("Arguments")) {
    this->args.emplace_back(*arg);
  }
}

phosg::JSON QuestOpcodeIndex::OpcodeDefinition::json() const {
  auto names_json = phosg::JSON::list();
  for (const auto& name : this->names) {
    names_json.emplace_back(name);
  }
  auto args_json = phosg::JSON::list();
  for (const auto& arg : this->args) {
    args_json.emplace_back(arg.json());
  }
  return phosg::JSON::dict({
      {"Opcode", this->opcode},
      {"Flags", this->flags},
      {"Names", std::move(names_json)},
      {"Arguments", std::move(args_json)},
  });
}

std::string QuestOpcodeIndex::OpcodeDefinition::str() const {
  return std::format("{:04X}: {} flags={:04X}", this->opcode, phosg::join(this->names, "/"), this->flags);
}

QuestOpcodeIndex::QuestOpcodeIndex(std::vector<QuestOpcodeIndex::OpcodeDefinition>&& custom_opcodes)
    : custom_opcodes(std::move(custom_opcodes)) {
  this->default_opcodes = this->create_default_opcode_defs();
  this->add_opcodes(this->default_opcodes.data(), this->default_opcodes.size(), false);
  this->add_opcodes(this->custom_opcodes.data(), this->custom_opcodes.size(), true);
}

QuestOpcodeIndex::QuestOpcodeIndex(const phosg::JSON& json) {
  this->default_opcodes = this->create_default_opcode_defs();
  for (const auto& it : json.as_list()) {
    this->custom_opcodes.emplace_back(*it);
  }
  this->add_opcodes(this->default_opcodes.data(), this->default_opcodes.size(), false);
  this->add_opcodes(this->custom_opcodes.data(), this->custom_opcodes.size(), true);
}

void QuestOpcodeIndex::add_opcodes(const QuestOpcodeIndex::OpcodeDefinition* opcodes, size_t count, bool overwrite) {
  for (Version v : ALL_NON_PATCH_VERSIONS) {
    auto& v_by_opcode = this->by_opcode[static_cast<size_t>(v)];
    auto& v_by_name = this->by_name[static_cast<size_t>(v)];
    uint32_t vf = v_flag(v);

    for (size_t z = 0; z < count; z++) {
      const auto* def = opcodes + z;
      if (!(def->flags & vf)) {
        continue; // Opcode does not apply to this version
      }
      if (overwrite) {
        v_by_opcode[def->opcode] = def;
      } else if (!v_by_opcode.emplace(def->opcode, def).second) {
        throw std::logic_error(std::format("duplicate definition for opcode {:04X}", def->opcode));
      }
      for (const auto& name : def->names) {
        if (overwrite) {
          v_by_name[phosg::tolower(name)] = def;
        } else {
          auto emplace_ret = v_by_name.emplace(phosg::tolower(name), def);
          if (!emplace_ret.second && (emplace_ret.first->second->opcode != def->opcode)) {
            throw std::logic_error(std::format("name conflict for opcode {} (existing: {:04X}, new: {:04X})",
                name, emplace_ret.first->second->opcode, def->opcode));
          }
        }
      }
    }
  }
}

const std::unordered_map<uint16_t, const QuestOpcodeIndex::OpcodeDefinition*>&
QuestOpcodeIndex::by_opcode_for_version(Version v) const {
  return this->by_opcode.at(static_cast<size_t>(v));
}

const std::unordered_map<std::string, const QuestOpcodeIndex::OpcodeDefinition*>&
QuestOpcodeIndex::by_name_for_version(Version v) const {
  return this->by_name.at(static_cast<size_t>(v));
}

using Arg = QuestOpcodeIndex::OpcodeDefinition::Argument;
using T = Arg::Type;

static_assert(NUM_VERSIONS == 14, "Don\'t forget to update the QuestScript flags and opcode definitions table");

static constexpr uint32_t F_PUSH_ARG = 0x00010000;
static constexpr uint32_t F_CLEAR_ARGS = 0x00020000;
// F_ARGS means this opcode uses the argument list on v3 and later; it has no effect on v2 and earlier
static constexpr uint32_t F_ARGS = 0x00040000;
// The following flags are used to specify which versions support each opcode
static constexpr uint32_t F_DC_NTE = 0x00000004; // Version::DC_NTE
static constexpr uint32_t F_DC_112000 = 0x00000008; // Version::DC_11_2000
static constexpr uint32_t F_DC_V1 = 0x00000010; // Version::DC_V1
static constexpr uint32_t F_DC_V2 = 0x00000020; // Version::DC_V2
static constexpr uint32_t F_PC_NTE = 0x00000040; // Version::PC_NTE
static constexpr uint32_t F_PC_V2 = 0x00000080; // Version::PC_V2
static constexpr uint32_t F_GC_NTE = 0x00000100; // Version::GC_NTE
static constexpr uint32_t F_GC_V3 = 0x00000200; // Version::GC_V3
static constexpr uint32_t F_GC_EP3TE = 0x00000400; // Version::GC_EP3_NTE
static constexpr uint32_t F_GC_EP3 = 0x00000800; // Version::GC_EP3
static constexpr uint32_t F_XB_V3 = 0x00001000; // Version::XB_V3
static constexpr uint32_t F_BB_V4 = 0x00002000; // Version::BB_V4

static_assert(F_DC_NTE == v_flag(Version::DC_NTE));
static_assert(F_DC_112000 == v_flag(Version::DC_11_2000));
static_assert(F_DC_V1 == v_flag(Version::DC_V1));
static_assert(F_DC_V2 == v_flag(Version::DC_V2));
static_assert(F_PC_NTE == v_flag(Version::PC_NTE));
static_assert(F_PC_V2 == v_flag(Version::PC_V2));
static_assert(F_GC_NTE == v_flag(Version::GC_NTE));
static_assert(F_GC_V3 == v_flag(Version::GC_V3));
static_assert(F_GC_EP3TE == v_flag(Version::GC_EP3_NTE));
static_assert(F_GC_EP3 == v_flag(Version::GC_EP3));
static_assert(F_XB_V3 == v_flag(Version::XB_V3));
static_assert(F_BB_V4 == v_flag(Version::BB_V4));

// clang-format off
// These are shortcuts for common version ranges in the definitions below.
static constexpr uint32_t F_V0_V2  = F_DC_NTE | F_DC_112000 | F_DC_V1 | F_DC_V2 | F_PC_NTE | F_PC_V2 | F_GC_NTE;
static constexpr uint32_t F_V0_V4  = F_DC_NTE | F_DC_112000 | F_DC_V1 | F_DC_V2 | F_PC_NTE | F_PC_V2 | F_GC_NTE | F_GC_V3 | F_GC_EP3TE | F_GC_EP3 | F_XB_V3 | F_BB_V4;
static constexpr uint32_t F_V05_V2 =            F_DC_112000 | F_DC_V1 | F_DC_V2 | F_PC_NTE | F_PC_V2 | F_GC_NTE;
static constexpr uint32_t F_V05_V4 =            F_DC_112000 | F_DC_V1 | F_DC_V2 | F_PC_NTE | F_PC_V2 | F_GC_NTE | F_GC_V3 | F_GC_EP3TE | F_GC_EP3 | F_XB_V3 | F_BB_V4;
static constexpr uint32_t F_V1_V2  =                          F_DC_V1 | F_DC_V2 | F_PC_NTE | F_PC_V2 | F_GC_NTE;
static constexpr uint32_t F_V1_V4  =                          F_DC_V1 | F_DC_V2 | F_PC_NTE | F_PC_V2 | F_GC_NTE | F_GC_V3 | F_GC_EP3TE | F_GC_EP3 | F_XB_V3 | F_BB_V4;
static constexpr uint32_t F_V2     =                                    F_DC_V2 | F_PC_NTE | F_PC_V2 | F_GC_NTE;
static constexpr uint32_t F_V2_V3  =                                    F_DC_V2 | F_PC_NTE | F_PC_V2 | F_GC_NTE | F_GC_V3 | F_GC_EP3TE | F_GC_EP3 | F_XB_V3;
static constexpr uint32_t F_V2_V4  =                                    F_DC_V2 | F_PC_NTE | F_PC_V2 | F_GC_NTE | F_GC_V3 | F_GC_EP3TE | F_GC_EP3 | F_XB_V3 | F_BB_V4;
static constexpr uint32_t F_V3     =                                                                              F_GC_V3 | F_GC_EP3TE | F_GC_EP3 | F_XB_V3;
static constexpr uint32_t F_V3_V4  =                                                                              F_GC_V3 | F_GC_EP3TE | F_GC_EP3 | F_XB_V3 | F_BB_V4;
static constexpr uint32_t F_V4     =                                                                                                                          F_BB_V4;
// clang-format on
static constexpr uint32_t F_HAS_ARGS = F_V3_V4;

std::vector<QuestOpcodeIndex::OpcodeDefinition> QuestOpcodeIndex::create_default_opcode_defs() {
  std::vector<QuestOpcodeIndex::OpcodeDefinition> ret;
  auto add_opcode = [&ret](uint16_t opcode, std::vector<std::string> names, std::vector<Arg> args, uint32_t flags) -> void {
    auto& def = ret.emplace_back();
    def.opcode = opcode;
    def.names = std::move(names);
    def.args = std::move(args);
    def.flags = flags;
  };

  // Aliases for commonly-used argument type/name combinations
  Arg i32_unused(T::I32, "unused", static_cast<int64_t>(0));
  Arg r_unused(T::R_REG, "unused", static_cast<int64_t>(0));
  Arg r_src_reg(T::R_REG, "src_reg");
  Arg r_src_reg_f(T::R_REG, Arg::DataType::FLOAT, "src_reg");
  Arg r32_src_reg(T::R_REG32, "src_reg");
  Arg r_left(T::R_REG, "left");
  Arg r_right(T::R_REG, "right");
  Arg r_client_id(T::R_REG, "client_id");
  Arg r32_client_id(T::R_REG32, "client_id");
  Arg r_floor(T::R_REG, "floor");
  Arg r_item_id(T::R_REG, "item_id");
  Arg r_object_token(T::R_REG, "object_token");
  Arg r_event_flag(T::R_REG, "event_flag");
  Arg r_address(T::R_REG, "address");
  Arg r_seconds(T::R_REG, "seconds");
  Arg w_dest_reg(T::W_REG, "dest_reg");
  Arg w_dest_reg_f(T::W_REG, Arg::DataType::FLOAT, "dest_reg");
  Arg w32_dest_reg(T::W_REG32, "dest_reg");
  Arg w_object_token(T::W_REG, "object_token");
  Arg w_item_id(T::W_REG, "item_id");
  Arg rw_dest_reg(T::RW_REG, "dest_reg");
  Arg rw_dest_reg_f(T::RW_REG, Arg::DataType::FLOAT, "dest_reg");
  Arg i8_value(T::I8, "value");
  Arg i16_value(T::I16, "value");
  Arg i16_quest_flag(T::I16, "quest_flag");
  Arg i32_value(T::I32, "value");
  Arg i32_amount(T::I32, "amount");
  Arg i32_client_id(T::I32, "client_id");
  Arg i32_floor(T::I32, "floor");
  Arg i32_item_id(T::I32, "item_id");
  Arg i32_color(T::I32, "color");
  Arg i32_quest_board_item(T::I32, "quest_board_item");
  Arg i32_npc_id(T::I32, "npc_id");
  Arg i32_switch_flag(T::I32, "switch_flag");
  Arg i32_event_flag(T::I32, "event_flag");
  Arg i32_quest_counter(T::I32, "quest_counter");
  Arg i32_initial_state(T::I32, "initial_state");
  Arg i32_template_index(T::I32, "template_index");
  Arg i32_event_number(T::I32, "event_number");
  Arg i32_address(T::I32, "address");
  Arg i32_right(T::I32, "right");
  Arg f32_value(T::FLOAT32, "value");
  Arg l16_label(T::LABEL16, "label");
  Arg l16_target(T::LABEL16, Arg::DataType::SCRIPT, "target");
  Arg l16_fn(T::LABEL16, Arg::DataType::SCRIPT, "fn");
  Arg l16_success_fn(T::LABEL16, Arg::DataType::SCRIPT, "success_fn");
  Arg l16_failure_fn(T::LABEL16, Arg::DataType::SCRIPT, "failure_fn");
  Arg l16_string_label(T::LABEL16, Arg::DataType::CSTRING, "fn");
  Arg l32_fn(T::LABEL32, Arg::DataType::SCRIPT, "fn");
  Arg r_regs(T::R_REG_SET, "regs");
  Arg s_string(T::CSTRING, "string");
  Arg s_text(T::CSTRING, "text");
  Arg s_name(T::CSTRING, "name");
  Arg s_filename(T::CSTRING, "filename");
  Arg s_message(T::CSTRING, "message");
  Arg s_choices(T::CSTRING, "choices");
  // Some opcodes take floating-point values in this format. The value ultimately used in these cases is
  // (integer + (numberator / denominator)). For example, one way to specify the value 3.4 would be to use {3, 2, 5}.
  Arg split_float(T::REG_SET_FIXED, {"integer", "numerator", "denominator"});

  // The quest opcodes are defined below. Two-byte opcodes begin with F8 or F9; all other opcodes are one byte.
  // Unlike network commands and subcommands, all versions use the same values for almost all opcodes (there is one
  // exception), but not all opcodes are supported on all versions. The flags denote which versions support each
  // opcode; opcodes are defined multiple times below if their call signatures are different across versions.

  // Arguments are encoded in the order specified for each opcode. The exact encoding of each argument type is
  // described in the comments in the QuestOpcodeIndex::OpcodeDefinition::Argument::Type enum.

  // Does nothing
  add_opcode(0x00, {"nop"}, {}, F_V0_V4);

  // Pops new PC off stack
  add_opcode(0x01, {"ret"}, {}, F_V0_V4);

  // Stops execution for the current frame. Execution resumes immediately after this opcode on the next frame.
  add_opcode(0x02, {"sync"}, {}, F_V0_V4);

  // Exits entirely
  add_opcode(0x03, {"exit"}, {i32_unused}, F_V0_V4);

  // Starts a new thread at fn. The thread is not destroyed when the player changes floors; if you want it to be, use
  // thread_stg instead.
  add_opcode(0x04, {"thread"}, {l16_fn}, F_V0_V4);

  // Pushes r1-r7 to the stack
  add_opcode(0x05, {"va_start"}, {}, F_V3_V4 | F_CLEAR_ARGS);

  // Pops r7-r1 from the stack (inverse of va_start)
  add_opcode(0x06, {"va_end"}, {}, F_V3_V4);

  // Replaces r1-r7 with the args list, then calls fn. This opcode doesn't directly clear the args list, but we
  // assume during disassembly that the code being called does so.
  add_opcode(0x07, {"va_call"}, {l16_fn}, F_V3_V4 | F_CLEAR_ARGS);

  // Copies a value from src_reg to dest_reg
  add_opcode(0x08, {"let"}, {w_dest_reg, r_src_reg}, F_V0_V4);

  // Sets dest_reg to value
  add_opcode(0x09, {"leti"}, {w_dest_reg, i32_value}, F_V0_V4);

  // Sets dest_reg to the memory address of src_reg. Note that this opcode was moved to 0C in v3 and later.
  add_opcode(0x0A, {"leta"}, {w_dest_reg, r_src_reg}, F_V0_V2);

  // Sets dest_reg to value (zero-extended)
  add_opcode(0x0A, {"letb"}, {w_dest_reg, i8_value}, F_V3_V4);

  // Sets dest_reg to value (zero-extended)
  add_opcode(0x0B, {"letw"}, {w_dest_reg, i16_value}, F_V3_V4);

  // Sets dest_reg to the memory address of src_reg
  add_opcode(0x0C, {"leta"}, {w_dest_reg, r_src_reg}, F_V3_V4);

  // Sets dest_reg to the address of the offset of src_label in the function table (to get the offset, use read4
  // after this)
  add_opcode(0x0D, {"leto"}, {w_dest_reg, l16_label}, F_V3_V4);

  // Sets dest_reg to 1
  add_opcode(0x10, {"set"}, {w_dest_reg}, F_V0_V4);

  // Sets dest_reg to 0
  add_opcode(0x11, {"clear"}, {w_dest_reg}, F_V0_V4);

  // Sets a dest_reg to 0 if it's nonzero and vice versa
  add_opcode(0x12, {"rev"}, {rw_dest_reg}, F_V0_V4);

  // Sets quest_flag to 1. Sends 6x75.
  add_opcode(0x13, {"gset"}, {i16_quest_flag}, F_V0_V4);

  // Clears quest_flag to 0. Sends 6x75 on BB, but does not send anything on other versions.
  add_opcode(0x14, {"gclear"}, {i16_quest_flag}, F_V0_V4);

  // Inverts quest_flag. Like the above two opcodes, sends 6x75 if the flag is set by this opcode. Only BB sends 6x75
  // if the flag is cleared by this opcode; the other versions send nothing if the flag is cleared.
  add_opcode(0x15, {"grev"}, {i16_quest_flag}, F_V0_V4);

  // If src_reg is nonzero, sets quest_flag; otherwise, clears it
  add_opcode(0x16, {"glet"}, {i16_quest_flag, r_src_reg}, F_V0_V4);

  // Sets dest_reg to the value of quest_flag (0 or 1)
  add_opcode(0x17, {"gget"}, {i16_quest_flag, w_dest_reg}, F_V0_V4);

  // dest_reg += src_reg
  add_opcode(0x18, {"add"}, {rw_dest_reg, r_src_reg}, F_V0_V4);

  // dest_reg += value
  add_opcode(0x19, {"addi"}, {rw_dest_reg, i32_value}, F_V0_V4);

  // dest_reg -= src_reg
  add_opcode(0x1A, {"sub"}, {rw_dest_reg, r_src_reg}, F_V0_V4);

  // dest_reg -= value
  add_opcode(0x1B, {"subi"}, {rw_dest_reg, i32_value}, F_V0_V4);

  // dest_reg *= src_reg
  add_opcode(0x1C, {"mul"}, {rw_dest_reg, r_src_reg}, F_V0_V4);

  // dest_reg *= value
  add_opcode(0x1D, {"muli"}, {rw_dest_reg, i32_value}, F_V0_V4);

  // dest_reg /= src_reg
  add_opcode(0x1E, {"div"}, {rw_dest_reg, r_src_reg}, F_V0_V4);

  // dest_reg /= value
  add_opcode(0x1F, {"divi"}, {rw_dest_reg, i32_value}, F_V0_V4);

  // dest_reg &= src_reg
  add_opcode(0x20, {"and"}, {rw_dest_reg, r_src_reg}, F_V0_V4);

  // dest_reg &= value
  add_opcode(0x21, {"andi"}, {rw_dest_reg, i32_value}, F_V0_V4);

  // dest_reg |= src_reg
  add_opcode(0x22, {"or"}, {rw_dest_reg, r_src_reg}, F_V0_V4);

  // dest_reg |= value
  add_opcode(0x23, {"ori"}, {rw_dest_reg, i32_value}, F_V0_V4);

  // dest_reg ^= src_reg
  add_opcode(0x24, {"xor"}, {rw_dest_reg, r_src_reg}, F_V0_V4);

  // dest_reg ^= value
  add_opcode(0x25, {"xori"}, {rw_dest_reg, i32_value}, F_V0_V4);

  // dest_reg %= src_reg
  // Note: This does signed division, so if the value is negative, you might get unexpected results.
  add_opcode(0x26, {"mod"}, {rw_dest_reg, r_src_reg}, F_V3_V4);

  // dest_reg %= value
  // Note: Unlike mod, this does unsigned division.
  add_opcode(0x27, {"modi"}, {rw_dest_reg, i32_value}, F_V3_V4);

  // Jumps to target
  add_opcode(0x28, {"jmp"}, {l16_target}, F_V0_V4);

  // Pushes the script offset immediately after this opcode and jumps to fn
  // Note: This opcode doesn't directly clear the args list, but we assume during disassembly that the code being
  // called does so.
  add_opcode(0x29, {"call"}, {l16_fn}, F_V0_V4 | F_CLEAR_ARGS);

  // If the values of all registers in regs are nonzero, jumps to target
  add_opcode(0x2A, {"jmp_on"}, {l16_target, r_regs}, F_V0_V4);

  // If the values of all registers in regs are zero, jumps to target
  add_opcode(0x2B, {"jmp_off"}, {l16_target, r_regs}, F_V0_V4);

  // If left == right, jumps to target
  add_opcode(0x2C, {"jmp_eq", "jmp_="}, {r_left, r_right, l16_target}, F_V0_V4);
  add_opcode(0x2D, {"jmpi_eq", "jmpi_="}, {r_left, i32_right, l16_target}, F_V0_V4);

  // If left != right, jumps to target
  add_opcode(0x2E, {"jmp_ne", "jmp_!="}, {r_left, r_right, l16_target}, F_V0_V4);
  add_opcode(0x2F, {"jmpi_ne", "jmpi_!="}, {r_left, i32_right, l16_target}, F_V0_V4);

  // If left > right (unsigned), jumps to target
  add_opcode(0x30, {"ujmp_gt", "ujmp_>"}, {r_left, r_right, l16_target}, F_V0_V4);
  add_opcode(0x31, {"ujmpi_gt", "ujmpi_>"}, {r_left, i32_right, l16_target}, F_V0_V4);

  // If left > right (signed), jumps to target
  add_opcode(0x32, {"jmp_gt", "jmp_>"}, {r_left, r_right, l16_target}, F_V0_V4);
  add_opcode(0x33, {"jmpi_gt", "jmpi_>"}, {r_left, i32_right, l16_target}, F_V0_V4);

  // If left < right (unsigned), jumps to target
  add_opcode(0x34, {"ujmp_lt", "ujmp_<"}, {r_left, r_right, l16_target}, F_V0_V4);
  add_opcode(0x35, {"ujmpi_lt", "ujmpi_<"}, {r_left, i32_right, l16_target}, F_V0_V4);

  // If left < right (signed), jumps to target
  add_opcode(0x36, {"jmp_lt", "jmp_<"}, {r_left, r_right, l16_target}, F_V0_V4);
  add_opcode(0x37, {"jmpi_lt", "jmpi_<"}, {r_left, i32_right, l16_target}, F_V0_V4);

  // If left >= right (unsigned), jumps to target
  add_opcode(0x38, {"ujmp_ge", "ujmp_>="}, {r_left, r_right, l16_target}, F_V0_V4);
  add_opcode(0x39, {"ujmpi_ge", "ujmpi_>="}, {r_left, i32_right, l16_target}, F_V0_V4);

  // If left >= right (signed), jumps to target
  add_opcode(0x3A, {"jmp_ge", "jmp_>="}, {r_left, r_right, l16_target}, F_V0_V4);
  add_opcode(0x3B, {"jmpi_ge", "jmpi_>="}, {r_left, i32_right, l16_target}, F_V0_V4);

  // If left <= right (unsigned), jumps to target
  add_opcode(0x3C, {"ujmp_le", "ujmp_<="}, {r_left, r_right, l16_target}, F_V0_V4);
  add_opcode(0x3D, {"ujmpi_le", "ujmpi_<="}, {r_left, i32_right, l16_target}, F_V0_V4);

  // If left <= right (signed), jumps to target
  add_opcode(0x3E, {"jmp_le", "jmp_<="}, {r_left, r_right, l16_target}, F_V0_V4);
  add_opcode(0x3F, {"jmpi_le", "jmpi_<="}, {r_left, i32_right, l16_target}, F_V0_V4);

  // Jumps to targets[value]; if value is out of range of targets, does nothing
  add_opcode(0x40, {"switch_jmp"}, {r_src_reg, Arg(T::LABEL16_SET, Arg::DataType::SCRIPT, "targets")}, F_V0_V4);

  // Calls fns[value]; if value is out of range of fns, does nothing
  // Note: This opcode doesn't directly clear the args list, but we assume during disassembly that the code being
  // called does so.
  add_opcode(0x41, {"switch_call"}, {r_src_reg, Arg(T::LABEL16_SET, Arg::DataType::SCRIPT, "fns")}, F_V0_V4 | F_CLEAR_ARGS);

  // Does nothing
  add_opcode(0x42, {"nop_42"}, {i32_unused}, F_V0_V2);

  // Pushes the value in src_reg to the stack
  add_opcode(0x42, {"stack_push"}, {r_src_reg}, F_V3_V4);

  // Pops a value from the stack and puts it into dest_reg
  add_opcode(0x43, {"stack_pop"}, {w_dest_reg}, F_V3_V4);

  // Pushes (count) regs in increasing order starting at lowest_reg
  add_opcode(0x44, {"stack_pushm"}, {Arg(T::R_REG, "lowest_reg"), Arg(T::I32, "count")}, F_V3_V4);

  // Pops (count) regs in decreasing order ending at lowest_reg
  add_opcode(0x45, {"stack_popm"}, {Arg(T::W_REG, "lowest_reg"), Arg(T::I32, "count")}, F_V3_V4);

  // Appends src_reg to the args list
  add_opcode(0x48, {"arg_pushr"}, {r_src_reg}, F_V3_V4 | F_PUSH_ARG);

  // Appends value to the args list
  add_opcode(0x49, {"arg_pushl"}, {i32_value}, F_V3_V4 | F_PUSH_ARG);
  add_opcode(0x4A, {"arg_pushb"}, {i8_value}, F_V3_V4 | F_PUSH_ARG);
  add_opcode(0x4B, {"arg_pushw"}, {i16_value}, F_V3_V4 | F_PUSH_ARG);

  // Appends the memory address of src_reg to the args list
  add_opcode(0x4C, {"arg_pusha"}, {r_src_reg}, F_V3_V4 | F_PUSH_ARG);

  // Appends the address of label's entry in the function table to the args list; as with leto, this points to the
  // stored script offset, not to the code at that offset
  add_opcode(0x4D, {"arg_pusho"}, {l16_label}, F_V3_V4 | F_PUSH_ARG);

  // Appends str to the args list
  add_opcode(0x4E, {"arg_pushs"}, {s_string}, F_V3_V4 | F_PUSH_ARG);

  // Creates dialogue with an object/NPC starting with message msg
  add_opcode(0x50, {"message"}, {i32_npc_id, s_message}, F_V0_V4 | F_ARGS);

  // Prompts the player with a list of choices (items separated by newlines) and returns the index of their choice in
  // dest_reg
  add_opcode(0x51, {"list"}, {w_dest_reg, s_choices}, F_V0_V4 | F_ARGS);

  // Fades from black
  add_opcode(0x52, {"fadein"}, {}, F_V0_V4);

  // Fades to black
  add_opcode(0x53, {"fadeout"}, {}, F_V0_V4);

  // Plays a sound effect
  add_opcode(0x54, {"sound_effect", "se"}, {Arg(T::I32, "se_index")}, F_V0_V4 | F_ARGS);

  // Plays a fanfare (clear.adx if bgm_index is 0, or miniclear.adx if it's 1). There is no bounds check on this;
  // values other than 0 or 1 will result in undefined behavior.
  add_opcode(0x55, {"bgm"}, {Arg(T::I32, "bgm_index")}, F_V0_V4 | F_ARGS);

  // Does nothing
  add_opcode(0x56, {"nop_56"}, {}, F_V0_V2);
  add_opcode(0x57, {"nop_57"}, {}, F_V0_V2);
  add_opcode(0x58, {"nop_58", "enable"}, {i32_unused}, F_V0_V2);
  add_opcode(0x59, {"nop_59", "disable"}, {i32_unused}, F_V0_V2);

  // Displays a message. Special tokens are interpolated within the string; these special tokens are:
  //   <rXX> => value of rXX as %d (signed integer)
  //   <fXX> => value of rXX as %f (floating-point) (v3 and later)
  //   <color X> => changes text color like $CX would (supported on 11/2000 and later); X must be numeric and in the
  //     range 0-7, so <color 8>, <color 9>, and <color G> do not work (though \tC8, \tC9, and \tCG can be used
  //     directly in the text, and do work)
  //   <cr> => newline (\n also works normally)
  //   <hero name> or <name hero> => local character's name
  //   <hero job> or <name job> => local character's class
  //   <time> => always "01:12" (seems like an oversight that was never fixed, even on BB)
  //   <award item> => name of the chosen challenge mode reward (v2 and later)
  //   <challenge title> => character's challenge rank text (v2 and later)
  //   <pl_name> => name of character selected with get_pl_name (v2 and later)
  //   <pl_job> => class of character selected with get_pl_job (v2 and later)
  //   <last_word> => challenge mode grave message (v2 and later)
  //   <team_name> => name of the game (set by 8A command) (v2 and later)
  //   <last_chat> => last chat message (v2 and later)
  //   <meseta_slot_prize> => description of the last item sent by the server in a 6xE3 command (BB only)
  add_opcode(0x5A, {"window_msg"}, {s_message}, F_V0_V4 | F_ARGS);

  // Adds a message to an existing message (or window_msg). Tokens are interpolated as for window_msg.
  add_opcode(0x5B, {"add_msg"}, {s_message}, F_V0_V4 | F_ARGS);

  // Closes the current message box
  add_opcode(0x5C, {"message_end", "mesend"}, {}, F_V0_V4);

  // Gets the current time, in seconds since 00:00:00 on 1 January 2000
  add_opcode(0x5D, {"gettime"}, {w_dest_reg}, F_V0_V4);

  // Closes a window_msg
  add_opcode(0x5E, {"window_msg_end", "winend"}, {}, F_V0_V4);

  // Creates an NPC as client ID 1. Sends 6x69 with command = 0.
  // Values for initial_state: 0 = alive, 1 = dead, 2 = invisible text box (according to qedit.info)
  // For template_index values, see the comments about 6x69 in CommandFormats.hh.
  add_opcode(0x60, {"npc_crt", "npc_crt_V1"}, {i32_initial_state, i32_template_index}, F_V0_V2 | F_ARGS);
  add_opcode(0x60, {"npc_crt", "npc_crt_V3"}, {i32_initial_state, i32_template_index}, F_V3_V4 | F_ARGS);

  // Tells an NPC to stop following
  add_opcode(0x61, {"npc_stop"}, {i32_client_id}, F_V0_V4 | F_ARGS);

  // Tells an NPC to follow the player
  add_opcode(0x62, {"npc_play"}, {i32_client_id}, F_V0_V4 | F_ARGS);

  // Destroys an NPC
  add_opcode(0x63, {"npc_kill"}, {i32_client_id}, F_V0_V4 | F_ARGS);

  // Disables or enables the ability to talk to NPCs
  add_opcode(0x64, {"npc_talk_off", "npc_nont"}, {}, F_V0_V4);
  add_opcode(0x65, {"npc_talk_on", "npc_talk"}, {}, F_V0_V4);

  // Creates an NPC as client ID 1. Sends 6x69 with command = 0.
  // Values for initial_state: 0 = alive, 1 = dead, 2 = invisible text box (according to qedit.info)
  // For template_index values, see the comments about 6x69 in CommandFormats.hh.
  add_opcode(0x66, {"npc_crp", "npc_crp_V1"},
      {Arg(T::REG_SET_FIXED, {"x", "y", "z", "angle", "initial_state", "template_index"}), i32_unused}, F_V0_V2);
  add_opcode(0x66, {"npc_crp", "npc_crp_V3"},
      {Arg(T::REG_SET_FIXED, {"x", "y", "z", "angle", "initial_state", "template_index"})}, F_V3_V4);

  // Creates a pipe
  add_opcode(0x68, {"create_pipe"}, {i32_client_id}, F_V0_V4 | F_ARGS);

  // Checks player HP, but in a roundabout manner: sets dest_reg to 1 if (current_hp / max_hp) < (1 / dest_reg) for
  // the specified client. Sets dest_reg to 0 otherwise.
  add_opcode(0x69, {"p_hpstat", "p_hpstat_V1"}, {rw_dest_reg, i32_client_id}, F_V0_V2 | F_ARGS);
  add_opcode(0x69, {"p_hpstat", "p_hpstat_V3"}, {rw_dest_reg, i32_client_id}, F_V3_V4 | F_ARGS);

  // Sets dest_red to 1 if the specified player is dead, or 0 if alive.
  add_opcode(0x6A, {"p_dead", "p_dead_V1"}, {w_dest_reg, i32_client_id}, F_V0_V2 | F_ARGS);
  add_opcode(0x6A, {"p_dead", "p_dead_V3"}, {w_dest_reg, i32_client_id}, F_V3_V4 | F_ARGS);

  // Disables/enables telepipes and Ryuker
  add_opcode(0x6B, {"p_disablewarp"}, {}, F_V0_V4);
  add_opcode(0x6C, {"p_enablewarp"}, {}, F_V0_V4);

  // Moves a player.
  add_opcode(0x6D, {"p_move", "p_move_v1"},
      {Arg(T::REG_SET_FIXED, {"x", "y", "z", "angle", "client_id"}), i32_unused}, F_V0_V2);
  add_opcode(0x6D, {"p_move", "p_move_V3"},
      {Arg(T::REG_SET_FIXED, {"x", "y", "z", "angle", "client_id"})}, F_V3_V4);

  // Causes the specified player to look at an unspecified other player. The specified player looks at the player
  // with the lowest client ID (except for the specified player).
  // TODO: TObjPlayer::state is involved in determining which player to look at; figure out exactly what this does
  add_opcode(0x6E, {"p_look"}, {i32_client_id}, F_V0_V4 | F_ARGS);

  // Disables/enables attacks for the local player
  add_opcode(0x70, {"p_action_disable"}, {}, F_V0_V4);
  add_opcode(0x71, {"p_action_enable"}, {}, F_V0_V4);

  // Disables/enables movement for the specified player
  add_opcode(0x72, {"disable_movement1"}, {i32_client_id}, F_V0_V4 | F_ARGS);
  add_opcode(0x73, {"enable_movement1"}, {i32_client_id}, F_V0_V4 | F_ARGS);

  // These appear to do nothing at all. On v3, they set and clear a flag that is never read. On DC NTE and v1, code
  // exists to read this flag, but it belongs to an object that appears to never be constructed anywhere.
  add_opcode(0x74, {"clear_unused_flag_74", "p_noncol"}, {}, F_V0_V4);
  add_opcode(0x75, {"set_unused_flag_75", "p_col"}, {}, F_V0_V4);

  // Sets a player's starting position.
  add_opcode(0x76, {"set_player_start_position", "p_setpos"},
      {i32_client_id, Arg(T::REG_SET_FIXED, {"x", "y", "z", "angle"})}, F_V0_V4 | F_ARGS);

  // Returns the local player and any NPCs following them to the Hunter's Guild counter.
  add_opcode(0x77, {"p_return_guild"}, {}, F_V0_V4);

  // Opens the Hunter's Guild counter menu.
  add_opcode(0x78, {"p_talk_guild"}, {i32_client_id}, F_V0_V4 | F_ARGS);

  // Creates an NPC which only appears near a given location
  // Values for initial_state: 0 = alive, 1 = dead, 2 = invisible text box (according to qedit.info)
  // For template_index values, see the comments about 6x69 in CommandFormats.hh.
  std::vector<const char*> npc_talk_pl_args{
      "x", "y", "z", "visibility_radius", "angle", "template_index", "initial_state", "client_id"};
  add_opcode(0x79, {"npc_talk_pl", "npc_talk_pl_V1"}, {Arg(T::REG32_SET_FIXED, npc_talk_pl_args)}, F_V0_V2);
  add_opcode(0x79, {"npc_talk_pl", "npc_talk_pl_V3"}, {Arg(T::REG_SET_FIXED, npc_talk_pl_args)}, F_V3_V4);

  // Destroys an NPC created with npc_talk_pl. This opcode cannot be executed multiple times on the same frame; if it
  // is, only the last one will take effect.
  add_opcode(0x7A, {"npc_talk_kill"}, {Arg(T::I32, "token")}, F_V0_V4 | F_ARGS);

  // Creates attacker NPC
  // Values for initial_state: 0 = alive, 1 = dead, 2 = invisible text box (according to qedit.info)
  // For template_index values, see the comments about 6x69 in CommandFormats.hh.
  add_opcode(0x7B, {"npc_crtpk", "npc_crtpk_V1"}, {i32_initial_state, i32_template_index}, F_V0_V2 | F_ARGS);
  add_opcode(0x7B, {"npc_crtpk", "npc_crtpk_V3"}, {i32_initial_state, i32_template_index}, F_V3_V4 | F_ARGS);
  add_opcode(0x7C, {"npc_crppk", "npc_crppk_V1"},
      {Arg(T::REG32_SET_FIXED, {"x", "y", "z", "angle", "initial_state", "template_index", "client_id"}), i32_unused},
      F_V0_V2);
  add_opcode(0x7C, {"npc_crppk", "npc_crppk_V3"},
      {Arg(T::REG_SET_FIXED, {"x", "y", "z", "angle", "initial_state", "template_index", "client_id"})}, F_V3_V4);

  // Creates an NPC in slot 3. It is not recommended to use this opcode if a player can be in that slot; use
  // npc_crptalk_id instead in that case.
  // Values for initial_state: 0 = alive, 1 = dead, 2 = invisible text box (according to qedit.info)
  // For template_index values, see the comments about 6x69 in CommandFormats.hh.
  add_opcode(0x7D, {"npc_crptalk", "npc_crptalk_v1"},
      {Arg(T::REG32_SET_FIXED, {"x", "y", "z", "angle", "initial_state", "template_index"}), i32_unused}, F_V0_V2);
  add_opcode(0x7D, {"npc_crptalk", "npc_crptalk_V3"},
      {Arg(T::REG_SET_FIXED, {"x", "y", "z", "angle", "initial_state", "template_index"})}, F_V3_V4);

  // Causes the first specified client to look at the second specified client. Sends 6x3E.
  add_opcode(0x7E, {"p_look_at"}, {i32_client_id, i32_client_id}, F_V0_V4 | F_ARGS);

  // Creates an NPC.
  // Values for initial_state: 0 = alive, 1 = dead, 2 = invisible text box (according to qedit.info)
  // For template_index values, see the comments about 6x69 in CommandFormats.hh.
  add_opcode(0x7F, {"npc_crp_id", "npc_crp_id_V1"},
      {Arg(T::REG32_SET_FIXED, {"x", "y", "z", "angle", "initial_state", "client_id", "template_index"}), i32_unused}, F_V0_V2);
  add_opcode(0x7F, {"npc_crp_id", "npc_crp_id_v3"},
      {Arg(T::REG_SET_FIXED, {"x", "y", "z", "angle", "initial_state", "client_id", "template_index"})}, F_V3_V4);

  // Causes the camera to shake.
  add_opcode(0x80, {"cam_quake"}, {}, F_V0_V4);

  // Moves the camera to where your character is looking.
  add_opcode(0x81, {"cam_adj"}, {}, F_V0_V4);

  // Zooms the camera in or out.
  add_opcode(0x82, {"cam_zmin"}, {}, F_V0_V4);
  add_opcode(0x83, {"cam_zmout"}, {}, F_V0_V4);

  // Pans the camera. Times are specified in frames (at 30 frames per second)
  add_opcode(0x84, {"cam_pan", "cam_pan_V1"},
      {Arg(T::REG32_SET_FIXED, {"x", "y", "z", "pan_time", "end_time"}), i32_unused}, F_V0_V2);
  add_opcode(0x84, {"cam_pan", "cam_pan_V3"},
      {Arg(T::REG_SET_FIXED, {"x", "y", "z", "pan_time", "end_time"})}, F_V3_V4);

  // Temporarily sets the game's difficulty to Very Hard (even on v2). On v3 and later, does nothing.
  add_opcode(0x85, {"game_lev_super"}, {}, F_V0_V2);
  add_opcode(0x85, {"nop_85"}, {}, F_V3_V4);

  // Restores the previous difficulty level after game_lev_super. On v3 and later, does nothing.
  add_opcode(0x86, {"game_lev_reset"}, {}, F_V0_V2);
  add_opcode(0x86, {"nop_86"}, {}, F_V3_V4);

  // Creates a telepipe. The telepipe disappears upon being used.
  add_opcode(0x87, {"pos_pipe", "pos_pipe_V1"},
      {Arg(T::REG32_SET_FIXED, {"x", "y", "z", "owner_client_id"}), i32_unused}, F_V0_V2);
  add_opcode(0x87, {"pos_pipe", "pos_pipe_V3"}, {Arg(T::REG_SET_FIXED, {"x", "y", "z", "owner_client_id"})}, F_V3_V4);

  // Checks if all set events (enemies) have been destroyed in a given room. Sets dest_reg to 1 if so, or 0 if not.
  add_opcode(0x88, {"if_zone_clear"}, {w_dest_reg, Arg(T::REG_SET_FIXED, {"floor", "room_id"})}, F_V0_V4);

  // Returns the number of enemies destroyed so far in this game (since the quest began).
  add_opcode(0x89, {"chk_ene_num"}, {w_dest_reg}, F_V0_V4);

  // Constructs all objects or enemies that match the values specified in the arguments.
  add_opcode(0x8A, {"construct_delayed_object", "unhide_obj"},
      {Arg(T::REG_SET_FIXED, {"floor", "room_id", "group"})}, F_V0_V4);
  add_opcode(0x8B, {"construct_delayed_enemy", "unhide_ene"},
      {Arg(T::REG_SET_FIXED, {"floor", "room_id", "group"})}, F_V0_V4);

  // Starts a new thread when the player is close enough to the given point. The collision is created on the current
  // floor; the thread is created when the player enters the given radius. The returned object token can be used in
  // del_obj_param, move_coords_object, etc. Object tokens are not the same as object IDs.
  std::vector<Arg> at_coords_call_args{
      Arg(T::RW_REG, "x", "object_token"),
      Arg(T::R_REG, "y"),
      Arg(T::R_REG, "z"),
      Arg(T::R_REG, "radius"),
      Arg(T::R_REG, "target_label"),
  };
  add_opcode(0x8C, {"at_coords_call"}, {Arg(T::REG_SET_FIXED, at_coords_call_args)}, F_V0_V4);

  // Like at_coords_call, but the thread is not started automatically. Instead, the player's primary action button
  // becomes "talk" within the radius, and the label is called when the player presses that button.
  add_opcode(0x8D, {"at_coords_talk"}, {Arg(T::REG_SET_FIXED, at_coords_call_args)}, F_V0_V4);

  // Like at_coords_call, but only triggers if an NPC enters the radius.
  add_opcode(0x8E, {"npc_coords_call", "walk_to_coord_call"}, {Arg(T::REG_SET_FIXED, at_coords_call_args)}, F_V0_V4);

  // Like at_coords_call, but triggers when a player within the event radius is also within the player radius of any
  // other player.
  std::vector<Arg> party_coords_call_args{
      Arg(T::RW_REG, "x", "object_token"),
      Arg(T::R_REG, "y"),
      Arg(T::R_REG, "z"),
      Arg(T::R_REG, "event_radius"), // Centered at (x, y, z)
      Arg(T::R_REG, "player_radius"), // Centered at player
      Arg(T::R_REG, "target_label"),
  };
  add_opcode(0x8F, {"party_coords_call", "col_npcinr"}, {Arg(T::REG_SET_FIXED, party_coords_call_args)}, F_V0_V4);

  // Enables/disables a switch flag. Does NOT send 6x05, so other players will not know about this change! Use sw_send
  // instead to keep switch flag state synced.
  add_opcode(0x90, {"switch_on"}, {i32_switch_flag}, F_V0_V4 | F_ARGS);
  add_opcode(0x91, {"switch_off"}, {i32_switch_flag}, F_V0_V4 | F_ARGS);

  // Plays a BGM. Values:
  //    1: epi1.adx           2: epi2.adx           3: ED_PIANO.adx       4: matter.adx         5: open.adx
  //    6: dreams.adx         7: mambo.adx          8: carnaval.adx       9: hearts.adx        10: smile.adx
  //   11: nomal.adx         12: chu_f.adx         13: ENDING_LOOP.adx   14: DreamS_KIDS.adx   15: ESCAPE.adx
  //   16: LIVE.adx          17: MILES.adx
  add_opcode(0x92, {"playbgm_epi"}, {Arg(T::I32, "bgm_index")}, F_V0_V4 | F_ARGS);

  // Enables access to an area via the Pioneer 2 Ragol warp. Area numbers are 0-17 for Episode 1, 18-35 for Episode 2,
  // or 36-46 for Episode 4.
  add_opcode(0x93, {"set_mainwarp"}, {Arg(T::I32, "area")}, F_V0_V4 | F_ARGS);

  // Creates an object that the player can talk to. A reticle appears when the player is nearby. The returned object
  // token can be used with del_obj_param.
  std::vector<const char*> set_obj_param_args{"x", "y", "z", "target_radius", "label_number", "reticle_height"};
  add_opcode(0x94, {"set_obj_param"}, {Arg(T::REG_SET_FIXED, set_obj_param_args), w_object_token}, F_V0_V4);

  // Causes fn to be called on a new thread when the player warps to the specified floor. If the floor already has a
  // registered handler, it is replaced with the new one (each floor may have at most one handler).
  add_opcode(0x95, {"set_floor_handler"}, {i32_floor, l32_fn}, F_V0_V2);
  add_opcode(0x95, {"set_floor_handler"}, {i32_floor, l16_fn}, F_V3_V4 | F_ARGS);

  // Deletes the handler for the specified floor.
  add_opcode(0x96, {"clr_floor_handler"}, {i32_floor}, F_V0_V4 | F_ARGS);

  // Creates a collision object that checks if the NPC with client ID 1 is too far away from the player, when the
  // player enters its check radius. Arguments:
  //   x, y, z = check location (as integers)
  //   radius = check radius
  //   label_number = what to call when triggered
  //   player_radius = if NPC is closer to player than this, label is not called
  //   warp_x, warp_y, warp_z = warp location (as integers) for use with npc_chkwarp within the triggered function
  std::vector<const char*> check_npc_straggle_args{
      "x", "y", "z", "radius", "label_number", "player_radius", "warp_x", "warp_y", "warp_z"};
  add_opcode(0x97, {"check_npc_straggle", "col_plinaw"}, {Arg(T::REG_SET_FIXED, check_npc_straggle_args)}, F_V1_V4);

  // Hides or shows the HUD.
  add_opcode(0x98, {"hud_hide"}, {}, F_V0_V4);
  add_opcode(0x99, {"hud_show"}, {}, F_V0_V4);

  // Enables/disables the cinema effect (black bars above/below screen)
  add_opcode(0x9A, {"cine_enable"}, {}, F_V0_V4);
  add_opcode(0x9B, {"cine_disable"}, {}, F_V0_V4);

  // Unused opcode. It's not clear what this was supposed to do. The behavior appears to be the same on all versions
  // of PSO, from DC NTE through BB. The game constructs a message list object from choices; the game will softlock
  // unless this string contains exactly 2 messages (separated by \n). After doing this, it destroys the message list
  // and does nothing else.
  add_opcode(0xA0, {"nop_A0_debug", "broken_list"}, {i32_unused, s_choices}, F_V0_V4 | F_ARGS);

  // Sets a function to be called (on a new thread) when the quest is failed. The quest is considered failed when you
  // talk to the Hunter's Guild counter and r253 has the value 1 (specifically 1; other nonzero values do not trigger
  // this function).
  add_opcode(0xA1, {"set_qt_failure"}, {l32_fn}, F_V0_V2);
  add_opcode(0xA1, {"set_qt_failure"}, {l16_fn}, F_V3_V4);

  // Like set_qt_failure, but uses r255 instead. If r255 and r253 both have the value 1 when the player talks to the
  // Hunter's Guild counter, the success label is called and the failure label is not called.
  add_opcode(0xA2, {"set_qt_success"}, {l32_fn}, F_V0_V2);
  add_opcode(0xA2, {"set_qt_success"}, {l16_fn}, F_V3_V4);

  // Clears the quest failure handler (opposite of set_qt_failure).
  add_opcode(0xA3, {"clr_qt_failure"}, {}, F_V0_V4);

  // Clears the quest success handler (opposite of set_qt_success).
  add_opcode(0xA4, {"clr_qt_success"}, {}, F_V0_V4);

  // Sets a function to be called when the quest is cancelled via the Hunter's Guild counter.
  add_opcode(0xA5, {"set_qt_cancel"}, {l32_fn}, F_V0_V2);
  add_opcode(0xA5, {"set_qt_cancel"}, {l16_fn}, F_V3_V4);

  // Clears the quest cancel handler (opposite of set_qt_cancel).
  add_opcode(0xA6, {"clr_qt_cancel"}, {}, F_V0_V4);

  // Makes a player or NPC walk to a location. The target y coordinate is ignored.
  add_opcode(0xA8, {"pl_walk", "pl_walk_V1"},
      {Arg(T::REG32_SET_FIXED, {"x", "y", "z", "client_id"}), i32_unused}, F_V0_V2);
  add_opcode(0xA8, {"pl_walk", "pl_walk_V3"}, {Arg(T::REG_SET_FIXED, {"x", "y", "z", "client_id"})}, F_V3_V4);

  // Gives Meseta to the specified player. Negative values do not appear to be handled properly; if this opcode
  // attempts to take more meseta than the player has, the player ends up with 999999 Meseta.
  add_opcode(0xB0, {"pl_add_meseta"}, {i32_client_id, i32_amount}, F_V0_V4 | F_ARGS);

  // Starts a new thread. Unlike the thread opcode, threads created by this opcode are automatically destroyed when the
  // player changes floors.
  add_opcode(0xB1, {"thread_stg"}, {l16_fn}, F_V0_V4);

  // Deletes an interactable object previously created by set_obj_param or at_coords_call.
  add_opcode(0xB2, {"del_obj_param"}, {r_object_token}, F_V0_V4);

  // Creates an item in the player's inventory. If the item is successfully created, this opcode sends 6x2B on all
  // versions except BB. On BB, this opcode sends 6xCA, and the server sends 6xBE to create the item; the requested
  // item must match one of the item creation masks in the quest script's header. The former of these specifies only
  // the first three bytes of the item data; the latter specifies the first twelve bytes. The item ID is returned in
  // item_id; if the item can't be created, FFFFFFFF is returned instead.
  add_opcode(0xB3, {"item_create"}, {Arg(T::R_REG_TUPLE_FIXED, "data1", 3), w_item_id}, F_V0_V4);
  add_opcode(0xB4, {"item_create2"}, {Arg(T::R_REG_TUPLE_FIXED, "data1", 12), w_item_id}, F_V0_V4);

  // Deletes an item from the player's inventory. Sends 6x29 if the item is found and deleted. If the item is
  // stackable, only one of it is deleted; the rest of the stack is not deleted.
  // The destination register tuple must not wrap around (that is, the first register cannot be in the range [r245,
  // r255]). If the item is not found, data1[0] is set to 0xFFFFFFFF and the rest of the registers are not affected.
  add_opcode(0xB5, {"item_delete"}, {r_item_id, Arg(T::W_REG_TUPLE_FIXED, "data1", 12)}, F_V0_V4);

  // Like item_delete, but searches by item.data1[0-2] instead of by item ID.
  add_opcode(0xB6, {"item_delete_by_type", "item_delete2"},
      {Arg(T::R_REG_TUPLE_FIXED, "search_data1", 3), Arg(T::W_REG_TUPLE_FIXED, "found_data1", 12)}, F_V0_V4);

  // Searches the player's inventory for an item and returns its item ID. Returns 0xFFFFFFFF if not found.
  // The condition depends on the item's type:
  //   Weapons: data1[0-2] must match, and data1[4] (special/flags) must be 0
  //   Armor/shield/unit: data1[0-2] must match
  //   Mag: data1[0-1] must match; data1[2] is ignored
  //   Tool: data1[0-2] must match; if it's a tech disk, data1[4] must be 0
  add_opcode(0xB7, {"find_inventory_item", "item_check"}, {Arg(T::R_REG_TUPLE_FIXED, "data1", 3), w_item_id}, F_V0_V4);

  // Triggers a set event on the current floor. Sends 6x67.
  add_opcode(0xB8, {"setevt"}, {i32_event_number}, F_V05_V4 | F_ARGS);

  // Returns the current difficulty level. If game_lev_super has been executed, returns 2. This opcode only returns
  // 0-2, even in Ultimate (which results in 2 as well). All non-v1 quests should use get_difficulty_level_v2 instead.
  add_opcode(0xB9, {"get_difficulty_level_v1", "get_difflvl"}, {Arg(T::W_REG, "difficulty_level")}, F_V05_V4);

  // Sets a label to be called (in a new thread) when the quest exits. This happens during the unload procedure when
  // leaving the game, so most opcodes cannot be used in these handlers. Generally they should only be used for
  // setting quest flags, event flags, or quest counters.
  add_opcode(0xBA, {"set_qt_exit"}, {l32_fn}, F_V05_V2);
  add_opcode(0xBA, {"set_qt_exit"}, {l16_fn}, F_V3_V4);

  // Clears the quest exit handler (opposite of set_qt_exit).
  add_opcode(0xBB, {"clr_qt_exit"}, {}, F_V05_V4);

  // This opcode does nothing, even on 11/2000.
  add_opcode(0xBC, {"nop_BC", "unknownBC"}, {s_string}, F_V05_V4);

  // Creates a timed particle effect.
  std::vector<const char*> particle_args{"x", "y", "z", "effect_type", "duration_frames"};
  add_opcode(0xC0, {"particle", "particle_V1"}, {Arg(T::REG32_SET_FIXED, particle_args), i32_unused}, F_V05_V2);
  add_opcode(0xC0, {"particle", "particle_V3"}, {Arg(T::REG_SET_FIXED, particle_args)}, F_V3_V4);

  // Specifies what NPCs should say in various situations. This opcode sets messages for all NPCs; to set messages for
  // only specific NPCs, use npc_text_id (on v3 and later). The message can be up to 52 characters long.
  //   Situation numbers:
  //     0x00: NPC engaging in combat (NPC HP > 25% and 3 hitboxes (not necessarily 3 different enemies) are nearby)
  //     0x01: Same as 0x00, but used when NPC NP <= 25%
  //     0x02: NPC casting any technique except those in cases 0x16 and 0x17 below
  //     0x03: NPC about to cast an attack technique that would leave them with < 20% of max TP
  //     0x04: NPC died
  //     0x05: NPC has been dead for a while (1024 frames, or about 34 seconds)
  //     0x06: Seems to be entirely unused
  //     0x07: NPC stuck while trying to follow player
  //     0x08: NPC trying to target nearby enemies, but no clear line of sight exists to any of them
  //     0x09: Player received poison, paralysis, or confusion status effect
  //     0x0A: Seems to be entirely unused
  //     0x0B: NPC standing still for 3 minutes
  //     0x0C: Followed player has <= 75% HP and a nearby enemy hitbox
  //     0x0D: NPC performed a 3-hit combo
  //     0x0E: NPC hit for > 30% of max HP
  //     0x0F: NPC hit for > 20% of max HP (and <= 30%)
  //     0x10: NPC hit for <= 20% of max HP
  //     0x11: NPC healed for >= 2 HP, except by the NPC themself using a mate or casting Resta
  //     0x12: Room cleared (wave cleared which did not trigger another wave)
  //     0x13: NPC used an HP recovery item or cast Resta
  //     0x14: NPC cannot recover HP (no recovery items and no TP / doesn't have Resta)
  //     0x15: Wave but not room cleared (wave triggered by another wave)
  //     0x16: NPC casting Resta or Anti
  //     0x17: NPC casting Foie, Zonde, or Barta
  //     0x18: NPC unstuck (end of condition 0x07) (not valid on 11/2000)
  add_opcode(0xC1, {"npc_text"}, {Arg(T::I32, "situation_number"), s_message}, F_V05_V4 | F_ARGS);

  // Warps an NPC to a predetermined location. See npc_check_straggle for more details.
  add_opcode(0xC2, {"npc_chkwarp"}, {}, F_V05_V4);

  // Disables PK mode (battle mode) for all players. Sends 6x1C for each one.
  add_opcode(0xC3, {"pl_pkoff"}, {}, F_V05_V4);

  // Specifies how objects and enemies should be populated for a floor. On v2, the ability to reassign areas was
  // added, which can be done with map_designate_ex (F80D). The entities variation is always set to zero.
  // Values for type: 0 = use layout, 1 = use offline template, 2 = use online template, 3 = nothing
  add_opcode(0xC4, {"map_designate"}, {Arg(T::REG_SET_FIXED, {"floor", "type", "layout_var", "unused"})}, F_V05_V4);

  // Locks all doors (masterkey_on) or removes that override (masterkey_off).
  add_opcode(0xC5, {"masterkey_on"}, {}, F_V05_V4);
  add_opcode(0xC6, {"masterkey_off"}, {}, F_V05_V4);

  // Enables/disables the timer window.
  add_opcode(0xC7, {"show_timer", "window_time"}, {}, F_V05_V4);
  add_opcode(0xC8, {"hide_timer", "winend_time"}, {}, F_V05_V4);

  // Sets the time displayed in the timer window.
  add_opcode(0xC9, {"winset_time"}, {r_seconds}, F_V05_V4);

  // Returns the time from the system clock. The returned value depends on the client's architecture:
  // - On DC, reads from hardware registers
  // - On GC, reads from the TBRs
  // - On PCv2, XB, and BB, calls QueryPerformanceCounter
  add_opcode(0xCA, {"getmtime"}, {Arg(T::W_REG, "time")}, F_V05_V4);

  // Creates an item in the quest board. There are six items (numbered 0-5 in the first argument to this opcode); each
  // may have a label to call when chosen from the menu, and a name that appears when selected in the menu. Note that
  // executing this opcode is not enough for the item to appear! The item only appears if its corresponding display
  // register is also set to 1. The display registers are r74-r79 (for item indexes 0-5 respectively).
  add_opcode(0xCB, {"set_quest_board_handler"}, {i32_quest_board_item, l32_fn, s_name}, F_V05_V2);
  add_opcode(0xCB, {"set_quest_board_handler"}, {i32_quest_board_item, l16_fn, s_name}, F_V3_V4 | F_ARGS);

  // Deletes an item by index from the quest board.
  add_opcode(0xCC, {"clear_quest_board_handler"}, {i32_quest_board_item}, F_V05_V4 | F_ARGS);

  // Creates a particle effect on a given entity. The entity ID is not an object token; it's a standard entity ID
  // (client ID, 0x1000 + enemy set index, or 0x4000 + object set index).
  add_opcode(0xCD, {"particle_id", "particle_id_V1"},
      {Arg(T::REG32_SET_FIXED, {"effect_type", "duration_frames", "entity_id", "y_offset"}), i32_unused}, F_V05_V2);
  add_opcode(0xCD, {"particle_id", "particle_id_V3"},
      {Arg(T::REG_SET_FIXED, {"effect_type", "duration_frames", "entity_id", "y_offset"})}, F_V3_V4);

  // Creates an NPC.
  // Values for initial_state: 0 = alive, 1 = dead, 2 = invisible text box (according to qedit.info)
  // For template_index values, see the comments about 6x69 in CommandFormats.hh.
  add_opcode(0xCE, {"npc_crptalk_id", "npc_crptalk_id_V1"},
      {Arg(T::REG32_SET_FIXED, {"x", "y", "z", "angle", "initial_state", "template_index", "client_id"}), i32_unused},
      F_V05_V2);
  add_opcode(0xCE, {"npc_crptalk_id", "npc_crptalk_id_V3"},
      {Arg(T::REG_SET_FIXED, {"x", "y", "z", "angle", "initial_state", "template_index", "client_id"})}, F_V3_V4);

  // Deletes all strings registered with npc_text.
  add_opcode(0xCF, {"npc_text_clear_all", "npc_lang_clean"}, {}, F_V05_V4);

  // Enables PK mode (battle mode) for all players. Sends 6x1B for each one.
  add_opcode(0xD0, {"pl_pkon"}, {}, F_V1_V4);

  // Like find_inventory_item, but the input specifies data1[0-2] as well as data1[4]. The matching conditions are the
  // same as in find_inventory_item except that data1[4] is not assumed to be zero. Returns 0xFFFFFFFF if not found.
  add_opcode(0xD1, {"find_inventory_item_ex", "pl_chk_item2"},
      {Arg(T::R_REG_TUPLE_FIXED, "data1", 4), w_item_id}, F_V1_V4);

  // Enables/disables the main menu and shortcut menu.
  add_opcode(0xD2, {"enable_mainmenu"}, {}, F_V1_V4);
  add_opcode(0xD3, {"disable_mainmenu"}, {}, F_V1_V4);

  // Enables or disables battle music override. When enabled, the battle segments of the BGM will play regardless of
  // whether there are enemies nearby. Changing this value only takes effect after any currently-queued music
  // segments are done playing. The override is cleared upon changing areas.
  add_opcode(0xD4, {"start_battlebgm"}, {}, F_V1_V4);
  add_opcode(0xD5, {"end_battlebgm"}, {}, F_V1_V4);

  // Shows a message in the Quest Board message window
  add_opcode(0xD6, {"disp_msg_qb"}, {s_message}, F_V1_V4 | F_ARGS);

  // Closes the Quest Board message window
  add_opcode(0xD7, {"close_msg_qb"}, {}, F_V1_V4);

  // Writes a value (a single byte) to an event flag.
  add_opcode(0xD8, {"set_eventflag", "set_eventflag_v1"}, {i32_event_flag, i32_value}, F_V1_V2 | F_ARGS);
  add_opcode(0xD8, {"set_eventflag", "set_eventflag_v3"}, {i32_event_flag, i32_value}, F_V3_V4 | F_ARGS);

  // Sets a register's value, and sends 6x77 so other clients will also set their local register to that value.
  add_opcode(0xD9, {"sync_register", "sync_leti"}, {w32_dest_reg, i32_value}, F_V1_V2 | F_ARGS);
  add_opcode(0xD9, {"sync_register", "sync_leti"}, {w_dest_reg, i32_value}, F_V3_V4 | F_ARGS);

  // TODO: Document these
  add_opcode(0xDA, {"set_returnhunter"}, {}, F_V1_V4);
  add_opcode(0xDB, {"set_returncity"}, {}, F_V1_V4);

  // Loads quest texture data from the memory card file named PSO______099. Does nothing if the player is not in the
  // city (Pioneer 2 or Lab).
  // TODO: On BB, this reads from the local filesystem. Figure out the path pattern and document it here.
  add_opcode(0xDC, {"load_pvr"}, {}, F_V1_V4);
  // TODO: Document this
  // Does nothing on all non-DC versions.
  add_opcode(0xDD, {"load_midi"}, {}, F_V1_V4);

  // Finds an item in the player's bank whose first 6 bytes of data1 exactly match the given values, and clears its
  // entry in the bank. Returns 1 if the item was found and cleared, or 0 if not.
  add_opcode(0xDE, {"delete_bank_item", "unknownDE"}, {Arg(T::R_REG_TUPLE_FIXED, "data1", 6), w_dest_reg}, F_V1_V4);

  // Sets parameters for the NPC template specified by template_index (0x00-0x3F). This affects any NPCs created after
  // this opcode is executed; it does not affect any already-existing NPCs.
  std::vector<const char*> npc_param_args{
      // This parameter appears to do nothing at all
      /* 0 */ "unused_a0",
      // The NPC's base level. NPC's actual level depends on difficulty:
      //   Normal: min(base level + 1, 199)
      //   Hard: min(base level + 26, 199)
      //   Very Hard: min(base level + 51, 199)
      //   Ultimate: min(base level + 151, 199)
      /* 1 */ "base_level",
      // Sets the TNpcPlayer::technique_flags value:
      //   0x00 = flags 0x40: no techniques
      //   0x01 = flags 0x04: Resta, Anti, Foie, and Gifoie
      //   0x02 = flags 0x08: Resta, Anti, Barta, and Gibarta
      //   0x03, 0x0A = flags 0xC0: no techniques; enables hostile NPC retreat behavior (see argument 13)
      //   0x0B = flags 0x84: same techniques as 01; enables hostile NPC retreat behavior
      //   0x0C = flags 0x88: same techniques as 02; enables hostile NPC retreat behavior
      //   0x0D = flags 0x90: Resta, Anti, Zonde, and Razonde; enables hostile NPC retreat behavior
      //   Anything else = uninitialized value written to the flags
      /* 2 */ "tech_flags_type",
      // Horizontal target hitbox search radius (friendly NPCs look for enemies; hostile NPCs look for their target
      // player)
      /* 3 */ "lock_on_range",
      // This parameter appears to do nothing at all
      /* 4 */ "unused_a4",
      // THe NPC will run toward its current target when the target is further than this distance away.
      /* 5 */ "run_distance",
      // If further than this distance away from the player, the NPC will prioritize moving to the player.
      /* 6 */ "max_combat_distance",
      // While moving to the player, the NPC may counterattack nearby enemies inside this range.
      /* 7 */ "counterattack_range",
      // Max distance to each attack target (horizontal distance must be less than attack_range + 10 to attack).
      /* 8 */ "attack_range",
      // Attack technique level. This applies to all techniques the NPC knows except Resta and Anti. This value has the
      // usual encoding for levels: 0xFF = no technique, 0x00 = level 1, 0x01 = level 2, ..., 0x1D = level 30. See
      // parameter 2 to determine which attack techniques the NPC has.
      /* 9 */ "attack_tech_level",
      // Support technique level (Resta and Anti), encoded in the same way as attack_technique_level.
      /* 10 */ "support_tech_level",
      // Attack delay reduction. This is usually treated as a percentage (0-100) but it actually isn't - it's used in
      // the formula that determines how long the NPC waits when it's ready to attack before attacking, which is:
      //   delay_frames = max(0, trunc(100.0 * rand() / 32768.0 - attack_frequency * scale))
      // ...where scale is 2 when counterattacking (with counterattack_range), and 1 otherwise. Higher values for
      // attack_delay_reduction mean shorter wait times; in practice, 100 means the NPC will never wait.
      /* 11 */ "attack_delay_reduction",
      // Percentage chance to choose an attack technique instead of a weapon attack. The value is inclusive, so even if
      // set to 0, the NPC can still perform an attack technique if rand() returns 0 (this is likely an oversight). If
      // there are 3 or more target hitboxes nearby (not necessarily 3 or more different enemies) and the NPC has <=
      // 75% HP, the NPC will use a multi-target attack technique instead.
      /* 12 */ "attack_tech_percent",
      // Distance maintained from the target for hostile NPCs (they will retreat to this distance when too close to
      // their target). Friendly NPCs ignore this value.
      /* 13 */ "player_target_retreat_distance",
  };
  add_opcode(0xDF, {"npc_param", "npc_param_V1"},
      {Arg(T::REG32_SET_FIXED, npc_param_args), i32_template_index}, F_V1_V2);
  add_opcode(0xDF, {"npc_param", "npc_param_V3"},
      {Arg(T::REG_SET_FIXED, npc_param_args), i32_template_index}, F_V3_V4 | F_ARGS);

  // Enables manual control of the Dragon, but not in the same way the control_dragon opcode does. This opcode only
  // enables controller 2 (on DC), or controller 3 (on GC/Xbox) to control the Dragon without affecting the player's
  // control of their character. Notably, release_dragon does not disable this mode; the only way this can be disabled
  // is by unloading the Dragon arena and warping to a different area.
  add_opcode(0xE0, {"control_dragon_static", "pad_dragon"}, {}, F_V1_V4);

  // Disables access to a floor via the Pioneer 2 Ragol warp. This is the logical opposite of set_mainwarp.
  add_opcode(0xE1, {"clear_mainwarp"}, {i32_floor}, F_V1_V4 | F_ARGS);

  // Sets camera parameters for the current frame. The focus and camera locations are relative to the player.
  add_opcode(0xE2, {"pcam_param", "pcam_param_V1"},
      {Arg(T::REG32_SET_FIXED, {"focus_x", "focus_y", "focus_z", "cam_x", "cam_y", "cam_z"})}, F_V1_V2);
  add_opcode(0xE2, {"pcam_param", "pcam_param_V3"},
      {Arg(T::REG_SET_FIXED, {"focus_x", "focus_y", "focus_z", "cam_x", "cam_y", "cam_z"})}, F_V3_V4);

  // Triggers a set event on a specific floor. Sends 6x67.
  add_opcode(0xE3, {"start_setevt", "start_setevt_v1"}, {i32_floor, i32_event_number}, F_V1_V2 | F_ARGS);
  add_opcode(0xE3, {"start_setevt", "start_setevt_v3"}, {i32_floor, i32_event_number}, F_V3_V4 | F_ARGS);

  // Enables or disables warps
  add_opcode(0xE4, {"warp_on"}, {}, F_V1_V4);
  add_opcode(0xE5, {"warp_off"}, {}, F_V1_V4);

  // Returns the client ID of the local client
  add_opcode(0xE6, {"get_client_id", "get_slotnumber"}, {w_dest_reg}, F_V1_V4);

  // Returns the client ID of the lobby/game leader
  add_opcode(0xE7, {"get_leader_id", "get_servernumber"}, {w_dest_reg}, F_V1_V4);

  // Sets an event flag from a register. In v3 and later, this is not needed, since set_eventflag can be called with
  // F_ARGS, but it still exists.
  add_opcode(0xE8, {"set_eventflag2"}, {i32_event_flag, r_src_reg}, F_V1_V4 | F_ARGS);

  // This is exactly the same as the mod opcode (including its quirk).
  add_opcode(0xE9, {"mod2", "res"}, {rw_dest_reg, r_src_reg}, F_V1_V4);

  // This is exactly the same as the modi opcode (including its quirk).
  add_opcode(0xEA, {"modi2", "unknownEA"}, {rw_dest_reg, i32_value}, F_V1_V4);

  // Changes the background music. create_bgmctrl must be run before this. The values are the same as for playbgm_epi.
  add_opcode(0xEB, {"set_bgm", "enable_bgmctrl"}, {Arg(T::I32, "bgm_index")}, F_V1_V4 | F_ARGS);

  // Changes the state of a switch flag and sends the update to all players (unlike switch_on/switch_off). See the 6x05
  // definition in CommandFormats.hh for the meaning of the flags argument.
  add_opcode(0xEC, {"update_switch_flag", "sw_send"}, {Arg(T::REG_SET_FIXED, {"switch_flag", "floor", "flags"})}, F_V1_V4);

  // Creates a BGM controller object. Use this before set_bgm.
  add_opcode(0xED, {"create_bgmctrl"}, {}, F_V1_V4);

  // Like pl_add_meseta, but can only give Meseta to the local player.
  add_opcode(0xEE, {"pl_add_meseta2"}, {i32_amount}, F_V1_V4 | F_ARGS);

  // Like sync_register, but takes the value from another register rather than using an immediate value. On v3 and
  // later, this is identical to sync_register.
  add_opcode(0xEF, {"sync_register2", "sync_let"}, {w32_dest_reg, r32_src_reg}, F_V1_V2);
  add_opcode(0xEF, {"sync_register2"}, {w_dest_reg, i32_value}, F_V3_V4 | F_ARGS);

  // Same as sync_register2, but sends the value via UDP if UDP is enabled. This opcode was removed after GC NTE and
  // is missing from v3 and v4.
  add_opcode(0xF0, {"sync_register2_udp", "send_regwork"}, {w32_dest_reg, r32_src_reg}, F_V1_V2);

  // Sets the camera's location and direction.
  std::vector<const char*> leti_fixed_camera_args{"cam_x", "cam_y", "cam_z", "focus_x", "focus_y", "focus_z"};
  add_opcode(0xF1, {"leti_fixed_camera", "leti_fixed_camera_V1"},
      {Arg(T::REG32_SET_FIXED, leti_fixed_camera_args)}, F_V2);
  add_opcode(0xF1, {"leti_fixed_camera", "leti_fixed_camera_V3"},
      {Arg(T::REG_SET_FIXED, leti_fixed_camera_args)}, F_V3_V4);

  // Resets the camera to non-fixed (default behavior).
  add_opcode(0xF2, {"default_camera_pos1"}, {}, F_V2_V4);

  // Same as 50, but uses fixed arguments - with the string "俺は節政だ！！", which Google Translate translates as "I
  // am frugal!!"
  add_opcode(0xF800, {"debug_F800"}, {}, F_V2);

  // Creates a region that calls a label if a specified string is said (via chat) by a player within the region. This
  // is implemented by the TOChatSensor object; see that object's comments on Map.cc for details. The trigger string
  // can be up to 32 characters long. If the trigger string contains any newlines (\n), it's truncated at the first \n.
  // Before matching, the game prepends and appends a single space to the chat message (presumably so that callers
  // can use strings like " word " to avoid matching substrings of longer words) and transforms the chat message to
  // lowercase, so the string should not contain any uppercase letters. The lowercasing logic (probably accidentally)
  // also affects some symbols, as follows: [ => {    \ => |    ] => }    ^ => ~    _ => <DEL>
  // Curiously, the function that checks for matches appears to be used incorrectly. The function takes an array of
  // char[0x20] and returns the index of the string that matched, or -1 if none matched. This list of match strings
  // is expected to end with an empty string, but TOChatSensor doesn't correctly terminate it this way. However, the
  // following field is the TQuestThread pointer, which is non-null only if the sensor has already triggered, so it
  // doesn't misbehave.
  std::vector<const char*> set_chat_callback_args{"x", "y", "z", "radius", "label_number"};
  add_opcode(0xF801, {"set_chat_callback", "set_chat_callback?"},
      {Arg(T::REG32_SET_FIXED, set_chat_callback_args), s_string}, F_V2_V4 | F_ARGS);

  // Returns the difficulty level. Unlike get_difficulty_level_v1, this correctly returns 3 in Ultimate.
  add_opcode(0xF808, {"get_difficulty_level_v2", "get_difflvl2"}, {w_dest_reg}, F_V2_V4);

  // Returns the number of players in the game.
  add_opcode(0xF809, {"get_number_of_players", "get_number_of_player1"}, {w_dest_reg}, F_V2_V4);

  // Returns the location of the specified player. If the specified player does not exist, the output registers are not
  // modified.
  add_opcode(0xF80A, {"get_coord_of_player"}, {Arg(T::W_REG_TUPLE_FIXED, "pos", 3), r_client_id}, F_V2_V4);

  // Enables or disables the area map and minimap.
  add_opcode(0xF80B, {"enable_map"}, {}, F_V2_V4);
  add_opcode(0xF80C, {"disable_map"}, {}, F_V2_V4);

  // Like map_designate, but also allows changing the area assignment and entities variation.
  add_opcode(0xF80D, {"map_designate_ex"},
      {Arg(T::REG_SET_FIXED, {"floor", "area", "type", "layout_var", "entities_var"})}, F_V2_V4);

  // Enables or disables weapon dropping upon death for a player. Sends 6x81 (disable) or 6x82 (enable).
  add_opcode(0xF80E, {"disable_weapon_drop", "unknownF80E"}, {i32_client_id}, F_V2_V4 | F_ARGS);
  add_opcode(0xF80F, {"enable_weapon_drop", "unknownF80F"}, {i32_client_id}, F_V2_V4 | F_ARGS);

  // Sets the floor where the players will start. This generally should be used in the start label (where
  // map_designate, etc. are used). ba_floor specifies which floor to start on, but indirectly:
  //   ba_floor = 0: Temple (floor 0x10)
  //   ba_floor = 1: Spaceship (floor 0x11)
  //   ba_floor > 1 and < 0x12: Episode 1 areas, in order (2 = Pioneer 2, 3 = Forest 1, etc.)
  //   ba_floor >= 0x12: No effect
  // Note that if the player doesn't start in the city (Pioneer 2 or Lab), the client will not reload the common and
  // rare item tables (ItemPT and ItemRT). This means, for example, that starting an Episode 2 quest from an Episode
  // 1 game will result in Episode 2 enemies' drop-anything rates being all zeroes, since the Episode 1 ItemPT is
  // still loaded. This is only an issue in client drop mode; on newserv, you can forbid client drop mode in the
  // quest's metadata JSON file if needed. (See q058.json for documentation on how to do this.)
  add_opcode(0xF810, {"ba_initial_floor"}, {Arg(T::I32, "ba_floor")}, F_V2_V4 | F_ARGS);

  // Clears the battle rule settings. Notably, this does not include the score weights (F848-F850) or the score
  // announcements (F860-F861).
  add_opcode(0xF811, {"clear_ba_rules", "set_ba_rules"}, {}, F_V2_V4);

  // Sets the tech disk mode in battle. Values (does NOT match enum):
  //   0 => FORBID_ALL
  //   1 => ALLOW
  //   2 => LIMIT_LEVEL
  add_opcode(0xF812, {"ba_set_tech_disk_mode", "ba_set_tech"}, {Arg(T::I32, "tech_disk_mode")}, F_V2_V4 | F_ARGS);

  // Sets the weapon and armor mode in battle. Values (does NOT match enum):
  //   0 => FORBID_ALL
  //   1 => ALLOW
  //   2 => CLEAR_AND_ALLOW
  //   3 => FORBID_RARES
  add_opcode(0xF813, {"ba_set_weapon_and_armor_mode", "ba_set_equip"},
      {Arg(T::I32, "weapon_and_armor_mode")}, F_V2_V4 | F_ARGS);

  // Sets the mag mode in battle. Values (does NOT match enum):
  //   0 => FORBID_ALL
  //   1 => ALLOW
  add_opcode(0xF814, {"ba_set_forbid_mags", "ba_set_mag"}, {Arg(T::I32, "mag_mode")}, F_V2_V4 | F_ARGS);

  // Sets the tool mode in battle. Values (does NOT match enum):
  //   0 => FORBID_ALL
  //   1 => ALLOW
  //   2 => CLEAR_AND_ALLOW
  add_opcode(0xF815, {"ba_set_tool_mode", "ba_set_item"}, {Arg(T::I32, "tool_mode")}, F_V2_V4 | F_ARGS);

  // Sets the trap mode in battle. Values (matches enum):
  //   0 => DEFAULT
  //   1 => ALL_PLAYERS
  add_opcode(0xF816, {"ba_set_trap_mode", "ba_set_trapmenu"}, {Arg(T::I32, "trap_mode")}, F_V2_V4 | F_ARGS);

  // This appears to be unused - the value is copied into the main battle rules struct, but the field is never read
  // from there. This may have been an early implementation of F851 that affected all trap types, but this field is
  // no longer used.
  add_opcode(0xF817, {"ba_set_unused_F817", "unknownF817"}, {i32_unused}, F_V2_V4 | F_ARGS);

  // Sets the respawn mode in battle. Values (does NOT match enum):
  //   0 => FORBID
  //   1 => ALLOW
  //   2 => LIMIT_LIVES
  add_opcode(0xF818, {"ba_set_respawn"}, {Arg(T::I32, "respawn_mode")}, F_V2_V4 | F_ARGS);

  // Enables (1) or disables (0) character replacement in battle mode
  add_opcode(0xF819, {"ba_set_replace_char", "ba_set_char"}, {Arg(T::I32, "enable_replacement")}, F_V2_V4 | F_ARGS);

  // Enables (1) or disables (0) weapon dropping upon death in battle
  add_opcode(0xF81A, {"ba_dropwep"}, {Arg(T::I32, "enable_death_weapon_drop")}, F_V2_V4 | F_ARGS);

  // Enables (1) or disables (0) teams in battle. If teams are enabled, there must be 4 players; clients 0 and 2 are
  // assigned to one team, and clients 1 and 3 to the other team.
  add_opcode(0xF81B, {"ba_teams"}, {Arg(T::I32, "enable_teams")}, F_V2_V4 | F_ARGS);

  // Shows the rules window and start message, and starts the battle. This should be used after setting up all the
  // rules and score weights with the various ba_* opcodes.
  add_opcode(0xF81C, {"ba_start", "ba_disp_msg"}, {s_message}, F_V2_V4 | F_ARGS);

  // Sets the number of levels to gain upon respawn in battle
  add_opcode(0xF81D, {"ba_death_lvl_up", "death_lvl_up"}, {Arg(T::I32, "levels")}, F_V2_V4 | F_ARGS);

  // Sets the Meseta mode in battle. Values (matches enum):
  //   0 => ALLOW
  //   1 => FORBID_ALL
  //   2 => CLEAR_AND_ALLOW
  add_opcode(0xF81E, {"ba_set_meseta_drop_mode", "ba_set_meseta"}, {Arg(T::I32, "meseta_mode")}, F_V2_V4 | F_ARGS);

  // Sets the challenge mode stage number
  add_opcode(0xF820, {"cmode_stage"}, {Arg(T::I32, "stage_number")}, F_V2_V4 | F_ARGS);

  // Registers [3] through [8] specify first 6 bytes of an ItemData. This opcode consumes an item ID, but does nothing
  // else.
  add_opcode(0xF821, {"nop_F821"}, {Arg(T::R_REG_TUPLE_FIXED, "unused", 9)}, F_V2_V4);

  // This opcode does nothing. It has two branches (one for online, one for offline), but both branches do nothing.
  add_opcode(0xF822, {"nop_F822"}, {r_src_reg}, F_V2_V4);

  // Sets the challenge template index and creates the player data overlay, essentially replacing the player. See
  // Client::create_challenge_overlay for details on what the overlay consists of.
  add_opcode(0xF823, {"set_cmode_char_template"}, {i32_template_index}, F_V2_V4 | F_ARGS);

  // Sets the game difficulty (0-3) in challenge mode. Does nothing in modes other than challenge.
  add_opcode(0xF824, {"set_cmode_difficulty", "set_cmode_diff"}, {Arg(T::I32, "difficulty")}, F_V2_V4 | F_ARGS);

  // Sets the factor by which all EXP is multiplied in challenge mode.
  // The multiplier value is integer + (numerator / denominator).
  add_opcode(0xF825, {"exp_multiplication"}, {split_float}, F_V2_V4);

  // Checks if any player is still alive in challenge mode. Returns 1 if all players are dead, or 0 if not.
  add_opcode(0xF826, {"cmode_check_all_players_dead", "if_player_alive_cm"}, {w_dest_reg}, F_V2_V4);

  // Checks if all players are still alive in challenge mode. Returns 1 if any player is dead, or 0 if not.
  add_opcode(0xF827, {"cmode_check_any_player_dead", "get_user_is_dead?"}, {w_dest_reg}, F_V2_V4);

  // Sends a player to a floor. Does nothing if r_client_id doesn't refer to the local player.
  add_opcode(0xF828, {"go_floor"}, {r_client_id, r_floor}, F_V2_V4);

  // Returns the number of enemies killed by the specified player. This value is capped to 999.
  add_opcode(0xF829, {"get_num_kills"}, {r_client_id, w_dest_reg}, F_V2_V4);

  // Resets the kill count for the specified player.
  add_opcode(0xF82A, {"reset_kills"}, {r_client_id}, F_V2_V4);

  // Sets or clears a switch flag and synchronizes the switch flag's value to all players.
  add_opcode(0xF82B, {"set_switch_flag_sync", "unlock_door2"}, {i32_floor, i32_switch_flag}, F_V2_V4 | F_ARGS);
  add_opcode(0xF82C, {"clear_switch_flag_sync", "lock_door2"}, {i32_floor, i32_switch_flag}, F_V2_V4 | F_ARGS);

  // Checks a switch flag on the current floor
  add_opcode(0xF82D, {"read_switch_flag", "if_switch_not_pressed"},
      {Arg(T::REG_SET_FIXED, {Arg(T::R_REG, "switch_flag"), Arg(T::W_REG, "result")})}, F_V2_V4);

  // Checks a switch flag on any floor
  add_opcode(0xF82E, {"read_switch_flag_on_floor", "if_switch_pressed"},
      {Arg(T::REG_SET_FIXED, {Arg(T::R_REG, "floor"), Arg(T::R_REG, "switch_flag"), Arg(T::W_REG, "result")})},
      F_V2_V4);

  // Enables a player to control the Dragon.
  add_opcode(0xF830, {"control_dragon"}, {r_client_id}, F_V2_V4);

  // Disables player control of the Dragon.
  add_opcode(0xF831, {"release_dragon"}, {}, F_V2_V4);

  // Shrinks a player or returns them to normal size.
  add_opcode(0xF838, {"shrink"}, {r_client_id}, F_V2_V4);
  add_opcode(0xF839, {"unshrink"}, {r_client_id}, F_V2_V4);

  // These set some shrink camera parameters for the specified player. These parameters appear to be unused, so these
  // opcodes essentially do nothing.
  add_opcode(0xF83A, {"set_shrink_cam1"}, {Arg(T::REG_SET_FIXED, {"client_id", "cam_x", "cam_y", "cam_z"})}, F_V2_V4);
  add_opcode(0xF83B, {"set_shrink_cam2"}, {Arg(T::REG_SET_FIXED, {"client_id", "cam_x", "cam_y", "cam_z"})}, F_V2_V4);

  // Sets the Challenge clock baseline.
  add_opcode(0xF83C, {"set_cmode_base_time"}, {r_seconds}, F_V2_V4);

  // Sets the total number of areas across all challenge quests for the current episode.
  add_opcode(0xF83D, {"set_area_total", "unknownF83D"}, {Arg(T::I32, "area_count")}, F_V2_V4 | F_ARGS);

  // Sets the number of the current challenge mode area.
  add_opcode(0xF83E, {"set_current_area_number", "delete_area_title?"}, {Arg(T::I32, "area_number")}, F_V2_V4 | F_ARGS);

  // Loads a custom visual config for creating NPCs. Generally the sequence should go like this:
  //   prepare_npc_visual   label_containing_PlayerVisualConfig (either V123 or V4)
  //   enable_npc_visual
  //   <opcode that creates an NPC>
  // After any NPC is created, the effects of these opcodes are undone; if the script wants to create another NPC
  // with a custom visual config, it must run these opcodes again.
  add_opcode(0xF840, {"enable_npc_visual", "load_npc_data"}, {}, F_V2_V4);
  add_opcode(0xF841, {"prepare_npc_visual", "get_npc_data"},
      {Arg(T::LABEL16, Arg::DataType::PLAYER_VISUAL_CONFIG, "visual_config")}, F_V2_V4);

  // These are used to set the scores for each type of action in battle mode. These values are not reset between battle
  // quests or upon joining/leaving games, so battle quests should always explicitly set these! The scores which can be
  // set are:
  //   ba_player_give_damage_score: Score earned per point of damage given to other players. (Default 0.05)
  //   ba_player_take_damage_score: Score lost per point of damage taken from other players. (Default 0.02)
  //   ba_enemy_give_damage_score: Score earned per point of damage given to non-player enemies. (Default 0.01)
  //   ba_enemy_take_damage_score: Score lost per point of damage taken from non-player enemies. (Default 0)
  //   ba_player_kill_score: Score earned by killing another player. (Default 10)
  //   ba_player_death_score: Score lost by dying to another player. (Default 7)
  //   ba_enemy_kill_score: Score earned by killing a non-player enemy. (Default 3)
  //   ba_enemy_death_score: Score lost by dying to a non-player enemy. (Default 7)
  //   ba_meseta_score: Score earned per Meseta in the player's inventory. (Default 0)
  add_opcode(0xF848, {"ba_player_give_damage_score", "give_damage_score"}, {split_float}, F_V2_V4);
  add_opcode(0xF849, {"ba_player_take_damage_score", "take_damage_score"}, {split_float}, F_V2_V4);
  add_opcode(0xF84A, {"ba_enemy_give_damage_score", "enemy_give_score"}, {split_float}, F_V2_V4);
  add_opcode(0xF84B, {"ba_enemy_take_damage_score", "enemy_take_score"}, {split_float}, F_V2_V4);
  add_opcode(0xF84C, {"ba_player_kill_score", "kill_score"}, {split_float}, F_V2_V4);
  add_opcode(0xF84D, {"ba_player_death_score", "death_score"}, {split_float}, F_V2_V4);
  add_opcode(0xF84E, {"ba_enemy_kill_score", "enemy_kill_score"}, {split_float}, F_V2_V4);
  add_opcode(0xF84F, {"ba_enemy_death_score", "enemy_death_score"}, {split_float}, F_V2_V4);
  add_opcode(0xF850, {"ba_meseta_score", "meseta_score"}, {split_float}, F_V2_V4);

  // Sets the number of traps players can use in battle mode. The trap types are:
  //   0 = Damage trap (internal type 0)
  //   1 = Slow trap (internal type 2)
  //   2 = Confuse trap (internal type 3)
  //   3 = Freeze trap (internal type 1)
  add_opcode(0xF851, {"ba_set_trap_count", "ba_set_trap"}, {Arg(T::REG_SET_FIXED, {"trap_type", "amount"})}, F_V2_V4);

  // Enables (0) or disables (1) the targeting reticle in battle
  add_opcode(0xF852, {"ba_hide_target_reticle", "ba_set_target"}, {Arg(T::I32, "enable")}, F_V2_V4 | F_ARGS);

  // Enables or disables overrides of warp destination floors. When enabled, area warps will always go to the next
  // floor (current floor + 1); when disabled, they will go to the floor specified in their constructor args.
  add_opcode(0xF853, {"override_warp_dest_floor", "reverse_warps"}, {}, F_V2_V4);
  add_opcode(0xF854, {"restore_warp_dest_floor", "unreverse_warps"}, {}, F_V2_V4);

  // Enables or disables overriding graphical features with those used in Ultimate
  add_opcode(0xF855, {"set_ult_map"}, {}, F_V2_V4);
  add_opcode(0xF856, {"unset_ult_map"}, {}, F_V2_V4);

  // Sets the area title in challenge mode
  add_opcode(0xF857, {"set_area_title"}, {s_name}, F_V2_V4 | F_ARGS);

  // Enables or disables the ability to see your own traps.
  add_opcode(0xF858, {"ba_show_self_traps", "BA_Show_Self_Traps"}, {}, F_V2_V4);
  add_opcode(0xF859, {"ba_hide_self_traps", "BA_Hide_Self_Traps"}, {}, F_V2_V4);

  // Creates an item in a player's inventory and equips it.
  add_opcode(0xF85A, {"equip_item", "equip_item_v2"},
      {Arg(T::REG32_SET_FIXED, {"client_id", "data1_0", "data1_1", "data1_2"})}, F_V2);
  add_opcode(0xF85A, {"equip_item", "equip_item_v3"},
      {Arg(T::REG_SET_FIXED, {"client_id", "data1_0", "data1_1", "data1_2"})}, F_V3_V4);

  // Unequips an item from a client. Sends 6x26 if an item is unequipped. The equip slots in this opcode are not the
  // same as the EquipSlot enum; instead, they are:
  //   0 = weapon
  //   1 = armor
  //   2 = shield
  //   3 = mag
  //   4-7 = units 1-4
  add_opcode(0xF85B, {"unequip_item", "unequip_item_V2"}, {i32_client_id, Arg(T::I32, "slot")}, F_V2 | F_ARGS);
  add_opcode(0xF85B, {"unequip_item", "unequip_item_V3"}, {i32_client_id, Arg(T::I32, "slot")}, F_V3_V4 | F_ARGS);

  // Same as p_talk_guild except it always refers to the local player.
  add_opcode(0xF85C, {"p_talk_guild_local", "QEXIT2"}, {i32_unused}, F_V2_V4);

  // Sets flags that forbid types of items from being used. To forbid multiple types of items, use this opcode
  // multiple times. The values are:
  //   0 = allow normal item usage (undoes all of the following)
  //   1 = disallow weapons
  //   2 = disallow armors
  //   3 = disallow shields
  //   4 = disallow units
  //   5 = disallow mags
  //   6 = disallow tools
  add_opcode(0xF85D, {"set_allow_item_flags", "allow_weapons"}, {Arg(T::I32, "what")}, F_V2_V4 | F_ARGS);

  // Enables (1) or disables (0) sonar in battle
  add_opcode(0xF85E, {"ba_enable_sonar", "unknownF85E"}, {Arg(T::I32, "enable_sonar")}, F_V2_V4 | F_ARGS);

  // Sets the number of sonar uses per character in battle
  add_opcode(0xF85F, {"ba_sonar_count", "ba_use_sonar"}, {i32_amount}, F_V2_V4 | F_ARGS);

  // Deletes all announcement times set by set_score_announce.
  add_opcode(0xF860, {"clear_score_announce", "unknownF860"}, {}, F_V2_V4);

  // Specifies when score announcements should occur during battle. The values are measured in minutes elapsed since
  // battle start time. There can be up to 8 score announcements; any further set_score_announce calls are ignored.
  add_opcode(0xF861, {"set_score_announce", "unknownF861"}, {Arg(T::I32, "minutes")}, F_V2_V4 | F_ARGS);

  // Creates an S-rank weapon in the player's inventory. This opcode is not used in challenge mode, presumably since
  // it doesn't offer a mechanism for the player to choose their weapon's name. The award_item_give opcode is used
  // instead.
  add_opcode(0xF862, {"give_s_rank_weapon"}, {r32_client_id, Arg(T::R_REG32, "data1_1"), s_name}, F_V2);
  add_opcode(0xF862, {"give_s_rank_weapon"}, {i32_client_id, Arg(T::R_REG, "data1_1"), s_name}, F_V3_V4 | F_ARGS);

  // Returns the currently-equipped mag's levels. If no mag is equipped, the destination registers are unaffected! Make
  // sure to initialize them before using this.
  std::vector<Arg> get_mag_levels_args{
      Arg(T::W_REG, "def"), Arg(T::W_REG, "pow"), Arg(T::W_REG, "dex"), Arg(T::W_REG, "mind")};
  add_opcode(0xF863, {"get_mag_levels"}, {Arg(T::REG32_SET_FIXED, get_mag_levels_args)}, F_V2);
  add_opcode(0xF863, {"get_mag_levels"}, {Arg(T::REG_SET_FIXED, get_mag_levels_args)}, F_V3_V4);

  // Sets the color and rank text if the player manages to complete the current challenge stage. The color is specified
  // in XRGB8888 format; the rank text may be up to 11 characters.
  add_opcode(0xF864, {"set_cmode_rank_result", "cmode_rank"}, {i32_color, s_text}, F_V2_V4 | F_ARGS);

  // Shows the item name entry window and suspends the calling thread
  add_opcode(0xF865, {"award_item_name", "award_item_name?"}, {}, F_V2_V4);

  // Shows the item choice window and suspends the calling thread
  add_opcode(0xF866, {"award_item_select", "award_item_select?"}, {}, F_V2_V4);

  // Creates an item in the player's inventory (or bank in offline Challenge), chosen via the previous
  // award_item_name and award_item_select opcodes, and updates the player's challenge rank text and color according
  // to the rank they achieved. Sends 07DF on BB; on other versions, sends nothing. Returns 1 if the item was created
  // successfully, or 0 otherwise.
  add_opcode(0xF867, {"award_item_give", "award_item_give_to?"}, {w_dest_reg}, F_V2_V4);

  // Specifies the time threshold and award flags for a challenge rank. Arguments:
  //   rank: 0 = B, 1 = A, 2 = S
  //   time: time in seconds (times faster than this are considered to be this rank or better)
  //   award_flags_mask: generally should be (1 << rank)
  // Returns 1 if successful, or 0 otherwise.
  add_opcode(0xF868, {"set_cmode_rank_threshold", "set_cmode_rank"},
      {Arg(T::REG_SET_FIXED, {"rank", "time", "award_flags_mask"}), w_dest_reg}, F_V2_V4);

  // Registers a timing result (in seconds) for the current challenge mode stage. Returns one of these result codes:
  //   0 = B rank award available
  //   1 = A rank award available
  //   2 = S rank award available
  //   3 = stage records are incomplete, so there is no aggregate completion time
  //   4 = no unclaimed rank award available (also used for invalid rank thresholds)
  //   5 = prize storage is full (online: local inventory; offline: client 0's bank)
  //   6 = invalid situations (e.g. not in Challenge mode, save file missing, stage number not set)
  add_opcode(0xF869, {"check_rank_time"}, {Arg(T::R_REG, "time"), w_dest_reg}, F_V2_V4);

  // Creates an item in the local player's bank (or client 0's bank if offline), marks the award as received, and
  // saves the player's challenge rank and title color. Sends 07DF on BB. This is used for the A and B rank prizes.
  // Returns 1 if successful, or 0 if not.
  add_opcode(0xF86A, {"item_create_cmode"}, {Arg(T::R_REG_TUPLE_FIXED, "data1", 6), w_dest_reg}, F_V2_V4);

  // Sets the effective area for item drops in battle. The area number should be in the range [1, 10].
  add_opcode(0xF86B, {"ba_set_box_drop_area", "ba_box_drops"}, {Arg(T::R_REG, "area")}, F_V2_V4);

  // Shows a confirmation window asking if the player is satisfied with their choice of S rank prize and weapon name.
  // Returns 0 if the player chooses OK, or 1 if they choose to reconsider.
  add_opcode(0xF86C, {"award_item_ok", "award_item_ok?"}, {w_dest_reg}, F_V2_V4);

  // Enables or disables traps' ability to hurt the player who set them
  add_opcode(0xF86D, {"ba_set_trapself"}, {}, F_V2_V4);
  add_opcode(0xF86E, {"ba_clear_trapself", "ba_ignoretrap"}, {}, F_V2_V4);

  // Sets the number of lives each player gets in battle when the LIMIT_LIVES respawn mode is used.
  add_opcode(0xF86F, {"ba_set_lives"}, {i32_amount}, F_V2_V4 | F_ARGS);

  // Sets the maximum level for any technique in battle
  add_opcode(0xF870, {"ba_set_max_tech_level", "ba_set_tech_lvl"}, {Arg(T::I32, "level")}, F_V2_V4 | F_ARGS);

  // Sets the character's overlay level in battle
  add_opcode(0xF871, {"ba_set_char_level", "ba_set_lvl"}, {Arg(T::I32, "level")}, F_V2_V4 | F_ARGS);

  // Sets the battle time limit
  add_opcode(0xF872, {"ba_set_time_limit"}, {Arg(T::I32, "minutes")}, F_V2_V4 | F_ARGS);

  // Returns 1 if Dark Falz has been defeated, or 0 if not.
  add_opcode(0xF873, {"dark_falz_is_dead", "falz_is_dead"}, {w_dest_reg}, F_V2_V4);

  // Sets an override for the challenge rank text. Does nothing in offline Challenge mode. At the time the rank is
  // checked via check_rank_time, these overrides are applied in the order they were created. For each one, if the
  // existing rank matches the check string, it is replaced with the override string and the color is replaced with
  // the override color. The color is specified as XRGB8888; names should be the check string, followed by \t
  // or \n, followed by the override string.
  add_opcode(0xF874, {"set_cmode_rank_override", "unknownF874"},
      {i32_color, Arg(T::CSTRING, "names")}, F_V2_V4 | F_ARGS);

  // Enables or disables the transparency effect, similar to the Stealth Suit
  add_opcode(0xF875, {"enable_stealth_suit_effect"}, {r_client_id}, F_V2_V4);
  add_opcode(0xF876, {"disable_stealth_suit_effect"}, {r_client_id}, F_V2_V4);

  // Enables or disables the use of techniques for a player
  add_opcode(0xF877, {"enable_techs"}, {r_client_id}, F_V2_V4);
  add_opcode(0xF878, {"disable_techs"}, {r_client_id}, F_V2_V4);

  // Returns the gender of a character. Returns 0 for male, 1 for female, or 2 if there's no player present with the
  // specified client ID or there is a player but their class flags are not valid.
  add_opcode(0xF879, {"get_gender"}, {r_client_id, w_dest_reg}, F_V2_V4);

  // Returns the race and class of a character. The returned values are:
  //   race: 0 = human, 1 = newman, 2 = android, 3 = no player present or invalid class flags
  //   class: 0 = hunter, 1 = ranger, 2 = force, 3 = no player present or invalid class flags
  add_opcode(0xF87A, {"get_chara_class"},
      {r_client_id, Arg(T::REG_SET_FIXED, {Arg(T::W_REG, "race"), Arg(T::W_REG, "class")})}, F_V2_V4);

  // Removes an amount of Meseta from a player. Sends 6xC9 on BB. The format of the returned values is a bit odd:
  //   present_retcode = result code if player is present (1 = taken, 0 = player didn't have enough)
  //   absent_retcode = result code if player not present (set to 0 if there is no player with the specified client ID)
  // Note that only one of present_retcode or absent_retcode is written; the other is unchanged. Therefore, it's good
  // practice to set the register corresponding to absent_retcode to a nonzero value before using this opcode, so the
  // caller can determine which case occurred.
  add_opcode(0xF87B, {"take_slot_meseta"},
      {Arg(T::REG_SET_FIXED, {"client_id", "amount"}),
          Arg(T::REG_SET_FIXED, {Arg(T::W_REG, "present_retcode"), Arg(T::W_REG, "absent_retcode")})},
      F_V2_V4);

  // Returns the Guild Card file creation time in seconds since 00:00:00 on 1 January 2000.
  add_opcode(0xF87C, {"get_guild_card_file_creation_time", "get_encryption_key"}, {w_dest_reg}, F_V2_V4);

  // Kills a player
  add_opcode(0xF87D, {"kill_player"}, {r_client_id}, F_V2_V4);

  // Returns the player's serial number. On BB, returns 0.
  add_opcode(0xF87E, {"get_serial_number"}, {w_dest_reg}, F_V2_V3);
  add_opcode(0xF87E, {"return_0_F87E"}, {w_dest_reg}, F_V4);

  // Reads an event flag from the system file. The event flag index should be in the range [0x00, 0xFF]; the value read
  // is zero-extended (unlike get_eventflag16, below).
  add_opcode(0xF87F, {"get_eventflag", "read_guildcard_flag"}, {r_event_flag, w_dest_reg}, F_V2_V4);

  // Normally, trap damage is computed with the following formula:
  //   (700.0 * area_factor[area] * 2.0 * (0.01 * level + 0.1))
  // This opcode overrides that computation.
  add_opcode(0xF880, {"set_trap_damage", "ba_set_dmgtrap"}, {split_float}, F_V2_V4);

  // Loads the name of the specified player into a static buffer, which can later be referred to with "<pl_name>" in
  // message strings. Returns 1 if the player exists, or 0 if not.
  add_opcode(0xF881, {"get_pl_name", "get_pl_name?"}, {Arg(T::RW_REG, "client_id", "result")}, F_V2_V4);

  // Loads the class name (Hunter, Ranger, or Force) of the specified player into a static buffer, which can later be
  // referred to with "<pl_job>" in message strings. Returns 1 if the player exists, or 0 if not.
  add_opcode(0xF882, {"get_pl_job"}, {Arg(T::RW_REG, "client_id", "result")}, F_V2_V4);

  // Counts the number of players near the specified player.
  add_opcode(0xF883, {"get_player_proximity", "players_in_range"},
      {Arg(T::REG_SET_FIXED, {"client_id", "radius"}), w_dest_reg}, F_V2_V4);

  // Writes 2 or 4 bytes to the event flags in the system file. The event flag number must be <= 0xFE for a 16-bit
  // write, or <= 0xFC for a 32-bit write.
  add_opcode(0xF884, {"set_eventflag16", "write_guild_flagw"}, {i32_event_flag, r_src_reg}, F_V2);
  add_opcode(0xF884, {"set_eventflag16", "write_guild_flagw"}, {i32_event_flag, i32_value}, F_V3_V4 | F_ARGS);
  add_opcode(0xF885, {"set_eventflag32", "write_guild_flagl"}, {i32_event_flag, r_src_reg}, F_V2);
  add_opcode(0xF885, {"set_eventflag32", "write_guild_flagl"}, {i32_event_flag, i32_value}, F_V3_V4 | F_ARGS);

  // Returns the battle result place (1, 2, 3, or 4) of the specified player
  add_opcode(0xF886, {"ba_get_place"}, {r_client_id, w_dest_reg}, F_V2_V4);

  // Returns the battle score of the specified player
  add_opcode(0xF887, {"ba_get_score"}, {r_client_id, w_dest_reg}, F_V2_V4);

  // Enables/disables the battle winner's particle effects.
  add_opcode(0xF888, {"enable_win_pfx", "ba_close_msg"}, {}, F_V2_V4);
  add_opcode(0xF889, {"disable_win_pfx"}, {}, F_V2_V4);

  // Returns the state of the specified player. The returned values are:
  //   0 = no player present, or warping (non-BB)
  //   1 = standing
  //   2 = walking
  //   3 = running
  //   4 = attacking
  //   5 = casting technique
  //   6 = performing photon blast
  //   7 = defending
  //   8 = taking damage / knocked down
  //   9 = dead
  //   10 = cutscene
  //   11 = reviving
  //   12 = frozen
  //   13 = warping (BB only)
  add_opcode(0xF88A, {"get_player_state", "get_player_status"}, {r_client_id, w_dest_reg}, F_V2_V4);

  // Sends a Simple Mail message to the local player. The message string should contain the sender's name, then \n,
  // then the message contents.
  add_opcode(0xF88B, {"send_mail"}, {Arg(T::R_REG, "sender_guild_card_number"), s_message}, F_V2_V4 | F_ARGS);

  // Returns the game's major version (2 on DCv2/PC/GCNTE, 3 on GC/Ep3, 4 on Xbox and BB)
  add_opcode(0xF88C, {"get_game_version"}, {w_dest_reg}, F_V2_V4);

  // Sets the local player's stage completion time (in seconds) in challenge mode. On BB, the second argument is used
  // in computation of token_v4 (see 6x95 in CommandFormats.hh for details).
  add_opcode(0xF88D, {"chl_set_timerecord", "chl_set_timerecord?"}, {Arg(T::R_REG, "time")}, F_V2 | F_V3);
  add_opcode(0xF88D, {"chl_set_timerecord", "chl_set_timerecord?"},
      {Arg(T::R_REG, "time"), Arg(T::R_REG, "token_input")}, F_V4);

  // Gets the slowest completion time for the current challenge stage in seconds, across all players in the game. If
  // the resulting time is invalid or faster than the time set by chl_set_min_time_online (or 5 minutes, if offline),
  // returns -2. If used in non-challenge mode or if some player has no completion time for the current stage,
  // returns -1.
  add_opcode(0xF88E, {"chl_get_timerecord", "chl_get_timerecord?"}, {w_dest_reg}, F_V2_V4);

  // Sets the probabilities of getting recovery items from challenge mode graves. There are 10 floating-point values,
  // specified as fractions in an array of 20 registers (pairs of numerator and denominator). The number of items
  // generated is capped by the number of players present; for example, if the game chooses to generate 4 items but
  // only 2 players are present, 2 items are generated. The first four values (counts) should all sum to 1.0 or less,
  // and the last six values (types) should also all sum to 1.0 or less.
  std::vector<const char*> set_cmode_grave_rates_args{
      "count_1_numer", "count_1_denom", // Chance of getting 1 recovery item
      "count_2_numer", "count_2_denom", // Chance of getting 2 recovery items
      "count_3_numer", "count_3_denom", // Chance of getting 3 recovery items
      "count_4_numer", "count_4_denom", // Chance of getting 4 recovery items
      "monomate_numer", "monomate_denom", // Chance of getting Monomate x1
      "dimate_numer", "dimate_denom", // Chance of getting Dimate x1
      "trimate_numer", "trimate_denom", // Chance of getting Trimate x1
      "monofluid_numer", "monofluid_denom", // Chance of getting Monofluid x1
      "difluid_numer", "difluid_denom", // Chance of getting Difluid x1
      "trifluid_numer", "trifluid_denom"}; // Chance of getting Trifluid x1
  add_opcode(0xF88F, {"set_cmode_grave_rates"}, {Arg(T::REG_SET_FIXED, set_cmode_grave_rates_args)}, F_V2_V4);

  // Clears all levels from the main warp.
  add_opcode(0xF890, {"clear_mainwarp_all", "clear_area_list"}, {}, F_V2_V4);

  // Specifies which enemy should be affected by subsequent get_*_data opcodes (the following 4 definitions).
  add_opcode(0xF891, {"set_override_enemy_bp_index", "load_enemy_data"}, {Arg(T::I32, "bp_index")}, F_V2_V4 | F_ARGS);

  // Replaces enemy stats with the given structures (PlayerStats, AttackData, ResistData, or MovementData) for the
  // enemy previously specified with load_enemy_data.
  add_opcode(0xF892, {"set_enemy_physical_data", "get_physical_data"},
      {Arg(T::LABEL16, Arg::DataType::PLAYER_STATS, "stats")}, F_V2_V4);
  add_opcode(0xF893, {"set_enemy_attack_data", "get_attack_data"},
      {Arg(T::LABEL16, Arg::DataType::ATTACK_DATA, "attack_data")}, F_V2_V4);
  add_opcode(0xF894, {"set_enemy_resist_data", "get_resist_data"},
      {Arg(T::LABEL16, Arg::DataType::RESIST_DATA, "resist_data")}, F_V2_V4);
  add_opcode(0xF895, {"set_enemy_movement_data", "get_movement_data"},
      {Arg(T::LABEL16, Arg::DataType::MOVEMENT_DATA, "movement_data")}, F_V2_V4);

  // Reads 2 or 4 bytes from the event flags in the system file. For get_eventflag16, the value is sign-extended.
  add_opcode(0xF896, {"get_eventflag16", "read_guildflag_16b"}, {r_event_flag, w_dest_reg}, F_V2_V4);
  add_opcode(0xF897, {"get_eventflag32", "read_guildflag_32b"}, {r_event_flag, w_dest_reg}, F_V2_V4);

  // dest_reg <<= src_reg
  add_opcode(0xF898, {"shift_left"}, {rw_dest_reg, r_src_reg}, F_V2_V4);

  // dest_reg >>= src_reg
  add_opcode(0xF899, {"shift_right"}, {rw_dest_reg, r_src_reg}, F_V2_V4);

  // Generates a random number by calling rand(). Note that the returned value is not uniform! The algorithm generates
  // a uniform random number, scales it to the range 0 through (max-1) inclusive, then clamps it to the range
  // [min, (max-1)]. So, if the minimum value is not 0, the minimum value is more likely than all other possible
  // results. To get an unbiased result with a minimum not equal to zero, use this with a minimum of zero, then use add
  // or addi. Note also that this is implemented by calling rand(), which returns a 15-bit random integer. If your
  // range of values is larger than 15 bits, call this multiple times and combine the results appropriately.
  add_opcode(0xF89A, {"get_random"}, {Arg(T::REG_SET_FIXED, {"min", "max"}), w_dest_reg}, F_V2_V4);

  // Clears all game state, including all floor items, set states (enemy and object), enemy and object states, wave
  // event flags, and switch flags. Also destroys all running quest threads which were started with the thread_stg
  // opcode (threads started with the thread opcode are not affected). This opcode does not inform the server when it
  // runs, even on BB, so the server's map and item state is not reset, which causes incorrect behavior. In general,
  // this opcode should only be used in Challenge mode when the retry option is chosen; there is another codepath that
  // resets the map on the server at approximately the same time.
  add_opcode(0xF89B, {"reset_map"}, {}, F_V2_V4);

  // Returns the leader's choice when a challenge is failed. Values:
  //   0 = not chosen yet
  //   1 = no (releases players to interact on Pioneer 2)
  //   2 = yes (restarts the stage)
  add_opcode(0xF89C, {"get_chl_retry_choice", "retry_menu"}, {w_dest_reg}, F_V2_V4);

  // Creates the retry menu when a challenge stage is failed
  add_opcode(0xF89D, {"chl_create_retry_menu", "chl_enable_retry"}, {}, F_V2_V4);

  // Enables (0) or disables (1) the use of scape dolls in battle
  add_opcode(0xF89E, {"ba_forbid_scape_dolls", "ba_forbid_scape_doll"}, {i32_value}, F_V2_V4 | F_ARGS);

  // Restores a player's HP and TP, clears status effects, and revives the player if dead.
  add_opcode(0xF89F, {"player_recovery", "unknownF89F"}, {r_client_id}, F_V2_V4);

  // Disables or enables a flag that controls whether the Yes/No menu appears when entering a boss warp.
  add_opcode(0xF8A0, {"disable_bosswarp_option", "unknownF8A0"}, {}, F_V2_V4);
  add_opcode(0xF8A1, {"enable_bosswarp_option", "unknownF8A1"}, {}, F_V2_V4);

  // Gets the value of the flag set by the above two opcodes (0 = Yes/No menu enabled, 1 = disabled).
  add_opcode(0xF8A2, {"is_bosswarp_opt_disabled", "get_bosswarp_option"}, {w_dest_reg}, F_V2_V4);

  // Loads the player's serial number into the "flag buffer", which is a 4-byte buffer that can be written to event
  // flags. It's not obvious why this can't just be done with get_serial_number and set_eventflag32. This opcode
  // loads 0 to the flag buffer on BB.
  add_opcode(0xF8A3, {"load_serial_number_to_flag_buf", "init_online_key?"}, {}, F_V2_V4);

  // Writes the flag buffer to event flags. This opcode writes 4 consecutive bytes starting at the specified flag.
  add_opcode(0xF8A4, {"write_flag_buf_to_event_flags", "encrypt_gc_entry_auto"}, {r_event_flag}, F_V2_V4);

  // Like set_chat_callback, but with no filter string. The registers' meanings are the same as for set_chat_callback.
  add_opcode(0xF8A5, {"set_chat_callback_no_filter", "chat_detect"},
      {Arg(T::REG_SET_FIXED, set_chat_callback_args)}, F_V2_V4);

  // Creates a symbol chat collision object. See the description of TOSymbolchatColli in Map.cc for details on how
  // this object behaves and what these arguments mean.
  add_opcode(0xF8A6, {"set_symbol_chat_collision", "symbol_chat_create"},
      {Arg(T::REG_SET_FIXED, {"x", "y", "z", "radius", "spec1", "spec2", "spec3", "data1", "data2", "data3"})},
      F_V2_V4);

  // Sets the size that a player shrinks to when using the shrink opcode
  add_opcode(0xF8A7, {"set_shrink_size"}, {r_client_id, split_float}, F_V2_V4);

  // Sets the amount by which techniques level up upon respawn in battle
  add_opcode(0xF8A8, {"ba_death_tech_level_up", "death_tech_lvl_up2"}, {i32_amount}, F_V2_V4 | F_ARGS);

  // Returns 1 if Vol Opt has been defeated in the current game/quest
  add_opcode(0xF8A9, {"vol_opt_is_dead", "volopt_is_dead"}, {w_dest_reg}, F_V2_V4);

  // Returns 1 if the local player has a challenge mode grave message
  add_opcode(0xF8AA, {"is_there_grave_message"}, {w_dest_reg}, F_V2_V4);

  // Returns the local player's battle mode records. The values returned are the first 7 fields of the
  // PlayerRecordsBattle structure (see PlayerSubordinates.hh).
  std::vector<const char*> get_ba_record_args{
      "times_first", "times_second", "times_third", "times_fourth", "disconnects", "unknown_a1_0", "unknown_a1_1"};
  add_opcode(0xF8AB, {"get_ba_record"}, {Arg(T::REG_SET_FIXED, get_ba_record_args)}, F_V2_V4);

  // Returns the current player's challenge mode rank. Reads from the state corresponding to the current game mode
  // (that is, reads from online Ep1 records in online Ep1 challenge mode, reads from offline Ep1 records in offline
  // challenge mode, reads from Ep2 records in Ep2). Return values:
  //   0 = challenge mode not completed
  //   1 = B rank
  //   2 = A rank
  //   3 = S rank
  add_opcode(0xF8AC, {"get_cmode_prize_rank"}, {w_dest_reg}, F_V2_V4);

  // Returns the number of players. Unlike get_number_of_players, this counts the number of objects that have entity
  // IDs assigned in the players' ID space, whereas get_number_of_players counts the number of TObjPlayer objects. For
  // all practical purposes, these should result in the same number.
  add_opcode(0xF8AD, {"get_number_of_players2", "get_number_of_player2"}, {w_dest_reg}, F_V2_V4);

  // Returns 1 if the current game has a nonempty name. The game name is set by command 8A from the server.
  add_opcode(0xF8AE, {"party_has_name"}, {w_dest_reg}, F_V2_V4);

  // Returns 1 if there is a chat message available (that is, if anyone has sent a chat message in the current game).
  add_opcode(0xF8AF, {"someone_has_spoken"}, {w_dest_reg}, F_V2_V4);

  // Reads a 1-byte, 2-byte, or 4-byte value from the given address. The reads use the machine's native byte order.
  // 1-byte and 2-byte reads are sign-extended.
  add_opcode(0xF8B0, {"read1"}, {w_dest_reg, r_address}, F_V2);
  add_opcode(0xF8B0, {"read1"}, {w_dest_reg, i32_address}, F_V3_V4 | F_ARGS);
  add_opcode(0xF8B1, {"read2"}, {w_dest_reg, r_address}, F_V2);
  add_opcode(0xF8B1, {"read2"}, {w_dest_reg, i32_address}, F_V3_V4 | F_ARGS);
  add_opcode(0xF8B2, {"read4"}, {w_dest_reg, r_address}, F_V2);
  add_opcode(0xF8B2, {"read4"}, {w_dest_reg, i32_address}, F_V3_V4 | F_ARGS);

  // Writes a 1-byte, 2-byte, or 4-byte value to the given address. On v2 and GC NTE, these opcodes have a bug which
  // makes them essentially useless: they ignore src_reg and instead write the address to the address. The writes use
  // the machine's native byte order.
  add_opcode(0xF8B3, {"write1"}, {r_address, r_src_reg}, F_V2);
  add_opcode(0xF8B3, {"write1"}, {i32_address, i32_value}, F_V3_V4 | F_ARGS);
  add_opcode(0xF8B4, {"write2"}, {r_address, r_src_reg}, F_V2);
  add_opcode(0xF8B4, {"write2"}, {i32_address, i32_value}, F_V3_V4 | F_ARGS);
  add_opcode(0xF8B5, {"write4"}, {r_address, r_src_reg}, F_V2);
  add_opcode(0xF8B5, {"write4"}, {i32_address, i32_value}, F_V3_V4 | F_ARGS);

  // Returns a bitmask of 5 different types of detectable hacking. This opcode only works on DCv2 - it crashes on all
  // other versions, since it tries to access memory in the 8Cxxxxxx range, which is only valid on DC. The bits are:
  //   0x01 = any bit in [8C004000, 8C008000) is nonzero on DCv2 (crashes on non-DC); curiously, on all later versions
  //     (including PCv2), the address range was changed to [8C007220, 8C007520), but that range is not valid on any
  //     non-DC version of the game either
  //   0x02 = has cheat device save files on VMU (always zero on non-DC); looks for names: CDX_CODES_00, CDX_SETTINGS,
  //     XT-CHEATS, FCDCHEATS
  //   0x04 = any of the first 3 VMU-like devices (with function_code & 0x0E not equal to zero) on any of the 4 Maple
  //     buses reports power usage (standby or max) above 4 amps; always zero on non-DC systems
  //   0x08 = hacked item flag has been set (see implementation of are_rare_drops_allowed in ItemCreator.cc)
  //   0x10 = any bits in validation_flags in the character file are set (see PSOGCCharacterFile::Character)
  add_opcode(0xF8B6, {"check_for_hacking", "is_mag_hacked"}, {w_dest_reg}, F_V2_V4);

  // Challenge mode cannot be completed unless this many seconds have passed since the stage began. If not set or if
  // offline, 5 minutes is used as the threshold instead. The value must be in the range [60, 3600].
  add_opcode(0xF8B7, {"chl_set_min_time_online", "unknownF8B7"}, {r_seconds}, F_V2_V4);

  // Disables the challenge mode retry menu
  add_opcode(0xF8B8, {"disable_retry_menu", "unknownF8B8"}, {}, F_V2_V4);

  // Shows the list of dead players in challenge mode
  add_opcode(0xF8B9, {"chl_show_dead_player_list", "chl_death_recap"}, {}, F_V2_V4);

  // Loads the Guild Card file creation time to the flag buffer. (See F8A3 and F8A4 for more details.)
  add_opcode(0xF8BA, {"load_guild_card_file_creation_time_to_flag_buf", "encrypt_gc_entry_auto2"}, {}, F_V2_V4);

  // Behaves exactly the same as write_flag_buf_to_event_flags (F8A4).
  add_opcode(0xF8BB, {"write_flag_buf_to_event_flags2", "unknownF8BB"}, {r_event_flag}, F_V2_V4);

  // Returns the Guild Card number of the specified player. If there is no player with that client ID, returns
  // 0xFFFFFFFF. This opcode is only implemented on certain later versions of PC v2, and not on v3 or later.
  add_opcode(0xF8BC, {"get_player_guild_card_number"}, {r_client_id, w_dest_reg}, F_PC_V2);

  // Sets the current episode. Must be used in the start label. The value should be 0 for Episode 1 (which is the
  // default), 1 for Episode 2, or 2 for Episode 4 (BB only). This opcode also resets the floor configuration, so it
  // will undo any effects of the map_designate family of opcodes.
  add_opcode(0xF8BC, {"set_episode"}, {Arg(T::I32, "episode")}, F_V3_V4);

  // This opcode returns the full symbol chat data for the symbol chat currently being said by the specified player.
  // The symbol chat data is only returned for 120 frames (4 seconds) after the corresponding 6x07 command is received;
  // after that, this opcode will return a blank symbol chat instead. This opcode only works if
  // create_symbol_chat_monitor is run first.
  // This opcode is only implemented on certain later versions of PC v2, and not on any v3 or later versions.
  add_opcode(0xF8BD, {"get_current_symbol_chat"},
      {r_client_id, Arg(T::W_REG_TUPLE_FIXED, "symbol_chat_data", 15)}, F_PC_V2);

  // This opcode enables the usage of get_current_symbol_chat. This opcode is only implemented on certain later
  // versions of PC v2, and not on any v3 or later versions.
  add_opcode(0xF8BE, {"create_symbol_chat_monitor"}, {}, F_PC_V2);

  // This opcode causes the client to immediately save the PSO______COM (system) and PSO______GUD (Guild Card) files to
  // disk. This opcode is only implemented on certain later versions of PC v2, and not on v3 or later versions.
  add_opcode(0xF8BF, {"save_system_and_gc_files"}, {}, F_PC_V2);

  // Requests a file from the server by sending a D7 command. The header flag's value in the D7 command is specified by
  // the first argument, though it's not clear what the server would have used this for. The filename may be up to 16
  // character long. This opcode works on Xbox, but the GBA opcodes do not, so it's ultimately not useful there. This
  // opcode does nothing on BB.
  add_opcode(0xF8C0, {"file_dl_req"}, {Arg(T::I32, "header_flag", static_cast<int64_t>(0)), s_filename}, F_V3 | F_ARGS);
  add_opcode(0xF8C0, {"nop_F8C0"}, {Arg(T::I32, "header_flag", static_cast<int64_t>(0)), s_filename}, F_V4 | F_ARGS);

  // Returns the status of the download requested with file_dl_req. Return values:
  //   0 = failed (server sent a D7 command)
  //   1 = pending
  //   2 = complete
  add_opcode(0xF8C1, {"get_dl_status"}, {w_dest_reg}, F_V3);
  add_opcode(0xF8C1, {"nop_F8C1"}, {r_unused}, F_V4);

  // Prepares to load a GBA ROM from a previous file_dl_req opcode. Does nothing on Xbox and BB.
  add_opcode(0xF8C2, {"prepare_gba_rom_from_download", "gba_unknown4?"}, {}, F_GC_V3 | F_GC_EP3TE | F_GC_EP3);
  add_opcode(0xF8C2, {"nop_F8C2"}, {}, F_XB_V3 | F_V4);

  // Starts loading a GBA ROM to a connected GBA, or checks the status of a previous load request. One of
  // prepare_gba_rom_from_download or prepare_gba_rom_from_disk must be called before calling this, then this should
  // be called repeatedly until it succeeds or fails. Return values:
  //   0 = not started
  //   1 = failed
  //   2 = timed out
  //   3 = in progress
  //   4 = complete
  // This opcode always returns 0 on Xbox, and does nothing on BB.
  add_opcode(0xF8C3, {"start_or_update_gba_joyboot", "get_gba_state?"}, {w_dest_reg}, F_GC_V3 | F_GC_EP3TE | F_GC_EP3);
  add_opcode(0xF8C3, {"return_0_F8C3"}, {w_dest_reg}, F_XB_V3);
  add_opcode(0xF8C3, {"nop_F8C3"}, {r_unused}, F_V4);

  // Shows the challenge mode result window in split-screen mode. Does nothing on BB. The argument is the completion
  // time in seconds, as returned by chl_get_timerecord.
  add_opcode(0xF8C4, {"congrats_msg_multi_cm", "unknownF8C4"}, {r_seconds}, F_V3);
  add_opcode(0xF8C4, {"nop_F8C4"}, {r_unused}, F_V4);

  // Returns 1 if any offline Challenge results window is still active, or 0 if all are closed. Does nothing on BB.
  add_opcode(0xF8C5, {"results_window_visible_multi_cm", "stage_end_multi_cm"}, {w_dest_reg}, F_V3);
  add_opcode(0xF8C5, {"nop_F8C5"}, {r_unused}, F_V4);

  // Causes a fade to black, then exits the game. This is the same result as receiving a 6x73 command.
  add_opcode(0xF8C6, {"qexit", "QEXIT"}, {}, F_V3_V4);

  // Causes a player to perform an animation. (TODO: document the animation numbers)
  add_opcode(0xF8C7, {"use_animation"}, {r_client_id, Arg(T::R_REG, "animation_number")}, F_V3_V4);

  // Stops an animation started with use_animation.
  add_opcode(0xF8C8, {"stop_animation"}, {r_client_id}, F_V3_V4);

  // Causes a player to run to a location, as 6x42 does. Sends 6x42. The y coordinate is ignored.
  add_opcode(0xF8C9, {"run_to_coord"}, {Arg(T::REG_SET_FIXED, {"x", "y", "z", "client_id"}), r_unused}, F_V3_V4);

  // Makes a player invincible for a certain amount of time.
  add_opcode(0xF8CA, {"set_slot_invincible"}, {r_client_id, Arg(T::R_REG, "invincibility_frames")}, F_V3_V4);

  // Removes a player's invincibility. clear_slot_invincible rXX is equivalent to set_slot_invincible rXX, 0.
  add_opcode(0xF8CB, {"clear_slot_invincible", "set_slot_targetable?"}, {r_client_id}, F_V3_V4);

  // These opcodes inflict various status conditions on a player. In the case of Shifta/Deband/Jellen/Zalure, the
  // effective technique level is 21.
  add_opcode(0xF8CC, {"set_slot_poison"}, {r_client_id}, F_V3_V4);
  add_opcode(0xF8CD, {"set_slot_paralyze"}, {r_client_id}, F_V3_V4);
  add_opcode(0xF8CE, {"set_slot_shock"}, {r_client_id}, F_V3_V4);
  add_opcode(0xF8CF, {"set_slot_freeze"}, {r_client_id}, F_V3_V4);
  add_opcode(0xF8D0, {"set_slot_slow"}, {r_client_id}, F_V3_V4);
  add_opcode(0xF8D1, {"set_slot_confuse"}, {r_client_id}, F_V3_V4);
  add_opcode(0xF8D2, {"set_slot_shifta"}, {r_client_id}, F_V3_V4);
  add_opcode(0xF8D3, {"set_slot_deband"}, {r_client_id}, F_V3_V4);
  add_opcode(0xF8D4, {"set_slot_jellen"}, {r_client_id}, F_V3_V4);
  add_opcode(0xF8D5, {"set_slot_zalure"}, {r_client_id}, F_V3_V4);

  // Same as leti_fixed_camera, but the arguments are encoded as floats.
  std::vector<Arg> fleti_fixed_camera_args{
      Arg(T::R_REG, Arg::DataType::FLOAT, "cam_x"),
      Arg(T::R_REG, Arg::DataType::FLOAT, "cam_y"),
      Arg(T::R_REG, Arg::DataType::FLOAT, "cam_z"),
      Arg(T::R_REG, Arg::DataType::FLOAT, "focus_x"),
      Arg(T::R_REG, Arg::DataType::FLOAT, "focus_y"),
      Arg(T::R_REG, Arg::DataType::FLOAT, "focus_z"),
  };
  add_opcode(0xF8D6, {"fleti_fixed_camera"}, {Arg(T::REG_SET_FIXED, fleti_fixed_camera_args)}, F_V3_V4 | F_ARGS);

  // Sets the camera to follow the player at a fixed angle.
  std::vector<Arg> fleti_locked_camera_args{
      Arg(T::R_REG, Arg::DataType::FLOAT, "angle_x"),
      Arg(T::R_REG, Arg::DataType::FLOAT, "angle_y"),
      Arg(T::R_REG, Arg::DataType::FLOAT, "angle_z"),
  };
  add_opcode(0xF8D7, {"fleti_locked_camera"},
      {i32_client_id, Arg(T::REG_SET_FIXED, fleti_locked_camera_args)}, F_V3_V4 | F_ARGS);

  // This opcode appears to be exactly the same as default_camera_pos. TODO: Is there any difference?
  add_opcode(0xF8D8, {"default_camera_pos2"}, {}, F_V3_V4);

  // Enables a motion blur visual effect.
  add_opcode(0xF8D9, {"set_motion_blur"}, {}, F_V3_V4);

  // Enables a monochrome visual effect.
  add_opcode(0xF8DA, {"set_screen_bw", "set_screen_b&w"}, {}, F_V3_V4);

  // Computes a point along a path composed of multiple control points.
  std::vector<Arg> get_vector_from_path_args{
      Arg(T::I32, "num_control_points"),
      Arg(T::FLOAT32, "speed"), // Speed along path
      Arg(T::FLOAT32, "position"), // Current position along path
      Arg(T::I32, "enable_loop"), // 0 = don't loop, 1 = loop
      // x, y, z are the resulting point; complete is 1 if the path has ended (and is not looping)
      Arg(T::REG_SET_FIXED, {Arg(T::W_REG, "x"), Arg(T::W_REG, "y"), Arg(T::W_REG, "z"), Arg(T::W_REG, "complete")}),
      Arg(T::LABEL16, Arg::DataType::VECTOR4F_LIST, "control_points_label"), // Array of VectorXYZTF structs
  };
  add_opcode(0xF8DB, {"get_vector_from_path", "unknownF8DB"}, get_vector_from_path_args, F_V3_V4 | F_ARGS);

  // Same as npc_text, but only applies to a specific player slot. The situation_number argument has the same meaning
  // as in npc_text. The string comes from a label instead of an immediate value; the string may be up to 52 characters
  // long.
  add_opcode(0xF8DC, {"npc_text_id", "NPC_action_string"}, {r_client_id, Arg(T::R_REG, "situation_number"), l16_string_label}, F_V3_V4);

  // Returns a bitmask of the buttons which are currently pressed or held on this frame.
  add_opcode(0xF8DD, {"get_held_buttons", "get_pad_cond"},
      {Arg(T::R_REG, "controller_port_number"), w_dest_reg}, F_V3_V4);

  // Returns a bitmask of the buttons which were newly pressed on this frame. Buttons which were pressed on previous
  // frames and still held down are not returned.
  add_opcode(0xF8DE, {"get_pressed_buttons", "get_button_cond"},
      {Arg(T::R_REG, "controller_port_number"), w_dest_reg}, F_V3_V4);

  // Freezes enemies and makes them untargetable, or unfreezes them and makes them targetable again. Internally, this
  // toggles a flag that disables updates for every child object of TL_04.
  add_opcode(0xF8DF, {"toggle_freeze_enemies", "freeze_enemies"}, {}, F_V3_V4);

  // Unfreezes enemies and makes them targetable again.
  add_opcode(0xF8E0, {"unfreeze_enemies"}, {}, F_V3_V4);

  // Freezes (almost) everything, or unfreezes (almost) everything. Internally, this toggles the disable-updates flag
  // for every child of all root objects except TL_SU, TL_00, TL_CAMERA, and TL_01.
  add_opcode(0xF8E1, {"toggle_freeze_everything", "freeze_everything"}, {}, F_V3_V4);

  // Unfreezes (almost) everything, if toggle_freeze_everything has been executed before.
  add_opcode(0xF8E2, {"unfreeze_everything"}, {}, F_V3_V4);

  // Sets a player's HP or TP to their maximum HP or TP.
  add_opcode(0xF8E3, {"restore_hp"}, {r_client_id}, F_V3_V4);
  add_opcode(0xF8E4, {"restore_tp"}, {r_client_id}, F_V3_V4);

  // Closes a chat bubble for a player, if one is open.
  add_opcode(0xF8E5, {"close_chat_bubble"}, {r_client_id}, F_V3_V4);

  // Moves a dynamic collision object. Valid object tokens are returned by set_obj_param, etc.
  add_opcode(0xF8E6, {"move_coords_object"}, {r_object_token, Arg(T::REG_SET_FIXED, {"x", "y", "z"})}, F_V3_V4);

  // These are the same as their counterparts without _ex, but these also return the object ID (which is distinct
  // from the object token). There is a bug in set_obj_param_ex - the object token is not returned anywhere, and only
  // the object ID is returned.
  add_opcode(0xF8E7, {"at_coords_call_ex"}, {{Arg(T::REG_SET_FIXED, at_coords_call_args)}, w_dest_reg}, F_V3_V4);
  add_opcode(0xF8E8, {"at_coords_talk_ex"}, {{Arg(T::REG_SET_FIXED, at_coords_call_args)}, w_dest_reg}, F_V3_V4);
  add_opcode(0xF8E9, {"npc_coords_call_ex", "walk_to_coord_call_ex"},
      {Arg(T::REG_SET_FIXED, at_coords_call_args), w_dest_reg}, F_V3_V4);
  add_opcode(0xF8EA, {"party_coords_call_ex", "col_npcinr_ex"},
      {Arg(T::REG_SET_FIXED, party_coords_call_args), w_dest_reg}, F_V3_V4);
  add_opcode(0xF8EB, {"set_obj_param_ex", "unknownF8EB"},
      {Arg(T::REG_SET_FIXED, set_obj_param_args), w_dest_reg}, F_V3_V4);
  add_opcode(0xF8EC, {"check_npc_straggle_ex", "npc_check_straggle_ex", "col_plinaw_ex"},
      {Arg(T::REG_SET_FIXED, check_npc_straggle_args), w_dest_reg}, F_V3_V4);

  // On GC, reads the player's animation completion flag (TObjMotion flag 0x10). This is set when a non-looping
  // animation reaches its final frame and is held there, and cleared when the animation changes. If the player does
  // not exist, dest_reg is unchanged.
  add_opcode(0xF8ED, {"animation_check"}, {r_client_id, w_dest_reg}, F_V3_V4);

  // Specifies which image to use for the image board in Pioneer 2 (if placed). Only one image may be loaded at a
  // time. Images must be square and dimensions must be a power of two, similar to the B9 command on Ep3. The expected
  // format varies between systems:
  //   DC or PCv2: PRS-compressed PVR file
  //   GC: PRS-compressed GVR file
  //   Xbox and BB: PRS-compressed XVR file
  add_opcode(0xF8EE, {"call_image_data"},
      {Arg(T::I32, "decompressed_size"), Arg(T::LABEL16, Arg::DataType::IMAGE_DATA, "compressed_data_label")},
      F_V3_V4 | F_ARGS);

  // This opcode does nothing on all versions where it's implemented.
  add_opcode(0xF8EF, {"nop_F8EF", "unknownF8EF"}, {}, F_V3_V4);

  // Disables or enables the background music on Pioneer 2. If the BGM has not been overridden with create_bgmctrl
  // and set_bgm, the music will resume at the points where it would normally change (e.g. entering or leaving the
  // shop area). turn_off_bgm_p2 may be repeated every frame to avoid this consequence.
  add_opcode(0xF8F0, {"turn_off_bgm_p2"}, {}, F_V3_V4);
  add_opcode(0xF8F1, {"turn_on_bgm_p2"}, {}, F_V3_V4);

  // Computes a point along a Bezier curve defined by a sequence of vectors. This is similar to get_vector_from_path,
  // but results in a smoother curve. The arguments are the same as for get_vector_from_path.
  add_opcode(0xF8F2, {"compute_bezier_curve_point", "load_unk_data"}, get_vector_from_path_args, F_V3_V4 | F_ARGS);

  // Creates a timed particle effect. Like the particle opcode, but the location and duration are floats.
  std::vector<Arg> fparticle_reg_args{
      Arg(T::R_REG, Arg::DataType::FLOAT, "x"),
      Arg(T::R_REG, Arg::DataType::FLOAT, "y"),
      Arg(T::R_REG, Arg::DataType::FLOAT, "z"),
  };
  std::vector<Arg> fparticle_args{
      Arg(T::REG_SET_FIXED, fparticle_reg_args),
      Arg(T::I32, "effect_type"),
      Arg(T::FLOAT32, "duration_frames"),
  };
  add_opcode(0xF8F3, {"fparticle", "particle2"}, fparticle_args, F_V3_V4 | F_ARGS);

  // Converts an integer into a float
  add_opcode(0xF901, {"dec2float"}, {w_dest_reg_f, r_src_reg}, F_V3_V4);

  // Converts a float into an integer
  add_opcode(0xF902, {"float2dec"}, {w_dest_reg, r_src_reg_f}, F_V3_V4);

  // These are the same as let and leti. Nominally src_reg/value should be a float, but the implementation treats it as
  // an int (which is still correct, since the float is already encoded before the handler function is called).
  add_opcode(0xF903, {"flet", "floatlet"}, {w_dest_reg_f, r_src_reg_f}, F_V3_V4);
  add_opcode(0xF904, {"fleti", "floati"}, {w_dest_reg_f, f32_value}, F_V3_V4);

  // dest_reg += src_reg or value, as floats
  add_opcode(0xF908, {"fadd"}, {rw_dest_reg_f, r_src_reg_f}, F_V3_V4);
  add_opcode(0xF909, {"faddi"}, {rw_dest_reg_f, f32_value}, F_V3_V4);

  // dest_reg -= src_reg or value, as floats
  add_opcode(0xF90A, {"fsub"}, {rw_dest_reg_f, r_src_reg_f}, F_V3_V4);
  add_opcode(0xF90B, {"fsubi"}, {rw_dest_reg_f, f32_value}, F_V3_V4);

  // dest_reg *= src_reg or value, as floats
  add_opcode(0xF90C, {"fmul"}, {rw_dest_reg_f, r_src_reg_f}, F_V3_V4);
  add_opcode(0xF90D, {"fmuli"}, {rw_dest_reg_f, f32_value}, F_V3_V4);

  // dest_reg /= src_reg or value, as floats
  add_opcode(0xF90E, {"fdiv"}, {rw_dest_reg_f, r_src_reg_f}, F_V3_V4);
  add_opcode(0xF90F, {"fdivi"}, {rw_dest_reg_f, f32_value}, F_V3_V4);

  // Returns the number of times a player has ever died - not just in the current quest/game/session!
  add_opcode(0xF910, {"get_total_deaths", "get_unknown_count?"}, {i32_client_id, w_dest_reg}, F_V3_V4 | F_ARGS);

  // Returns the stack size of the specified item in the player's inventory. If the specified item isn't stackable,
  // returns the number of matching items in the player's inventory.
  add_opcode(0xF911, {"get_stackable_item_count", "get_item_count"},
      {Arg(T::REG_SET_FIXED, {"client_id", "data1_0", "data1_1", "data1_2"}), w_dest_reg}, F_V3_V4);

  // Freezes a character and hides their equips, or does the opposite. Internally, this toggles the disable-update
  // flag on TL_03.
  add_opcode(0xF912, {"toggle_freeze_and_hide_equip", "freeze_and_hide_equip"}, {}, F_V3_V4);

  // Undoes the effect of toggle_freeze_and_hide_equip, if it has been run an odd number of times. (Otherwise, does
  // nothing.)
  add_opcode(0xF913, {"thaw_and_show_equip"}, {}, F_V3_V4);

  // These opcodes are generally used in the following sequence:
  //   set_palettex_callback   client_id, callback_label
  //   activate_palettex       client_id
  //   enable_palettex         client_id
  //   ... (X button now runs the specified quest function when pressed)
  //   disable_palettex        client_id
  //   restore_palettex        client_id
  //   ... (X button now behaves normally)
  add_opcode(0xF914, {"set_palettex_callback", "set_paletteX_callback"}, {i32_client_id, l16_fn}, F_V3_V4 | F_ARGS);
  add_opcode(0xF915, {"activate_palettex", "activate_paletteX"}, {i32_client_id}, F_V3_V4 | F_ARGS);
  add_opcode(0xF916, {"enable_palettex", "enable_paletteX"}, {i32_client_id}, F_V3_V4 | F_ARGS);
  add_opcode(0xF917, {"restore_palettex", "restore_paletteX"}, {i32_client_id}, F_V3_V4 | F_ARGS);
  add_opcode(0xF918, {"disable_palettex", "disable_paletteX"}, {i32_client_id}, F_V3_V4 | F_ARGS);

  // Checks if activate_palettex has been run for a player (returns 1 if activate_palettex is in effect).
  add_opcode(0xF919, {"get_palettex_activated", "get_paletteX_activated"},
      {i32_client_id, w_dest_reg}, F_V3_V4 | F_ARGS);

  // Checks whether palette overrides are enabled for a player (returns 1 if enable_palettex is in effect).
  // The ignored argument here seems to be a bug. At least one official quest uses this opcode preceded by only two
  // arg_push opcodes, implying that it was intended to take two arguments, but the client really does only use
  // quest_arg_list[0] and quest_arg_list[2].
  add_opcode(0xF91A, {"get_palettex_enabled", "get_unknown_paletteX_status?"},
      {i32_client_id, i32_unused, w_dest_reg}, F_V3_V4 | F_ARGS);

  // Disables/enables movement for a player. Unlike disable_movement1, this does not send 6x2C.
  add_opcode(0xF91B, {"disable_movement2"}, {i32_client_id}, F_V3_V4 | F_ARGS);
  add_opcode(0xF91C, {"enable_movement2"}, {i32_client_id}, F_V3_V4 | F_ARGS);

  // Returns the local player's play time in seconds.
  add_opcode(0xF91D, {"get_time_played"}, {w_dest_reg}, F_V3_V4);

  // Returns the number of Guild Cards saved to the Guild Card file.
  add_opcode(0xF91E, {"get_guildcard_total"}, {w_dest_reg}, F_V3_V4);

  // Returns the amount of Meseta the player has in both their inventory and bank.
  add_opcode(0xF91F, {"get_slot_meseta"},
      {Arg(T::REG_SET_FIXED, {Arg(T::W_REG, "inventory_meseta"), Arg(T::W_REG, "bank_meseta")})}, F_V3_V4);

  // Returns a player's level.
  add_opcode(0xF920, {"get_player_level"}, {i32_client_id, w_dest_reg}, F_V3_V4 | F_ARGS);

  // Returns a player's section ID (see name_to_section_id in StaticGameData.cc for values).
  add_opcode(0xF921, {"get_section_id", "get_Section_ID"}, {i32_client_id, w_dest_reg}, F_V3_V4 | F_ARGS);

  // Returns a player's maximum and current HP and TP. If there's no player with the given client ID, the returned
  // values are all FFFFFFFF.
  std::vector<Arg> get_player_hp_tp_ret{
      Arg(T::W_REG, "max_hp"), Arg(T::W_REG, "current_hp"), Arg(T::W_REG, "max_tp"), Arg(T::W_REG, "current_tp")};
  add_opcode(0xF922, {"get_player_hp_tp", "get_player_hp"},
      {i32_client_id, Arg(T::REG_SET_FIXED, get_player_hp_tp_ret)}, F_V3_V4 | F_ARGS);

  // Returns the floor and room ID of the given player. If there's no player with the given client ID, the returned
  // values are both FFFFFFFF.
  std::vector<Arg> get_player_room_ret{Arg(T::W_REG, "floor"), Arg(T::W_REG, "room_id")};
  add_opcode(0xF923, {"get_player_room", "get_floor_number"},
      {i32_client_id, Arg(T::REG_SET_FIXED, get_player_room_ret)}, F_V3_V4 | F_ARGS);

  // Checks if each player (individually) is near the given location. For each player, the corresponding return value
  // is 0 if they aren't near the location, or 1 if they are.
  add_opcode(0xF924, {"get_coord_player_detect"},
      {Arg(T::REG_SET_FIXED, {"x", "z", "radius"}), Arg(T::W_REG_TUPLE_FIXED, "player_results", 4)}, F_V3_V4);

  // Reads the value of a quest counter. quest_counter must be in therange [0, 15].
  add_opcode(0xF925, {"read_counter", "read_global_flag"}, {i32_quest_counter, w_dest_reg}, F_V3_V4 | F_ARGS);

  // Writes a value to a quest counter. quest_counter must be in therange [0, 15].
  add_opcode(0xF926, {"write_counter", "write_global_flag"}, {i32_quest_counter, i32_value}, F_V3_V4 | F_ARGS);

  // Checks if an item exists in the local player's bank. The matching logic is the same as in find_inventory_item_ex.
  // Unlike that opcode, find_bank_item does not return an item ID; instead, it returns 1 if item was found, 0 if not,
  // or -1 on internal errors (e.g. character file missing).
  add_opcode(0xF927, {"find_bank_item", "item_check_bank"},
      {Arg(T::R_REG_TUPLE_FIXED, "data1", 4), w_dest_reg}, F_V3_V4);

  // Returns whether each player is present (1 if present, 0 if not).
  add_opcode(0xF928, {"get_players_present", "floor_player_detect"},
      {Arg(T::W_REG_TUPLE_FIXED, "present_flags", 4)}, F_V3_V4);

  // Prepares to load a GBA ROM from a local GSL file. Does nothing on Xbox and BB.
  add_opcode(0xF929, {"prepare_gba_rom_from_disk", "read_disk_file?"},
      {s_filename}, F_GC_V3 | F_GC_EP3TE | F_GC_EP3 | F_ARGS);
  add_opcode(0xF929, {"nop_F929"}, {s_filename}, F_XB_V3 | F_V4 | F_ARGS);

  // Opens a window for the player to choose an item.
  add_opcode(0xF92A, {"open_pack_select"}, {}, F_V3_V4);

  // Prevents the player from choosing a specific item in the item select window opened by open_pack_select.
  // Generally used for subsequent item choices when trading multiple items.
  add_opcode(0xF92B, {"prevent_item_select", "item_select"}, {r_item_id}, F_V3_V4);

  // Returns the item chosen by the player in an open_pack_select window, or 0xFFFFFFFF if they canceled it.
  add_opcode(0xF92C, {"get_chosen_item_id", "get_item_id"}, {w_dest_reg}, F_V3_V4);

  // Adds a color overlay on the player's screen. The overlay fades in linearly over the given number of frames. The
  // overlay is not deleted until the player changes areas or leaves the game, but it can be overwritten with another
  // overlay with this same opcode. The overlay is under 2-dimensional objects like the HUD, pause menu, minimap, and
  // text messages from the server, but is above everything else.
  std::vector<Arg> add_color_overlay_args{
      Arg(T::I32, "red"), // In range [0x00, 0xFF]
      Arg(T::I32, "green"), // In range [0x00, 0xFF]
      Arg(T::I32, "blue"), // In range [0x00, 0xFF]
      Arg(T::I32, "alpha"), // In range [0x00, 0xFF]
      Arg(T::I32, "fade_duration_frames"),
  };
  add_opcode(0xF92D, {"add_color_overlay", "color_change"}, add_color_overlay_args, F_V3_V4 | F_ARGS);

  // Sends a statistic to the server via the AA command. The server is expected to respond with an AB command
  // containing one of the label indexes set by prepare_statistic. The arguments to this opcode are sent verbatim in
  // the params field of the AA command; the other fields in the AA command come from prepare_statistic.
  std::vector<Arg> send_statistic_args{
      Arg(T::I32, "param0"), Arg(T::I32, "param1"), Arg(T::I32, "param2"), Arg(T::I32, "param3"),
      Arg(T::I32, "param4"), Arg(T::I32, "param5"), Arg(T::I32, "param6"), Arg(T::I32, "param7")};
  add_opcode(0xF92E, {"send_statistic", "send_statistic?"}, send_statistic_args, F_V3_V4 | F_ARGS);

  // Enables patching a GBA ROM before sending it to the GBA. If enable_patching is 1, the game writes two 32-bit
  // values to the GBA ROM data before sending it:
  //   At offset 0x2C0, writes system_file->creation_timestamp
  //   At offset 0x2C4, writes current_time + rand(0, 100)
  // current_time is in seconds since 00:00:00 on 1 January 2000. On Xbox and BB, this opcode does nothing.
  add_opcode(0xF92F, {"gba_write_identifiers", "gba_unknown5"},
      {i32_unused, Arg(T::I32, "enable_patching")}, F_GC_V3 | F_GC_EP3TE | F_GC_EP3 | F_ARGS);
  add_opcode(0xF92F, {"nop_F92F"}, {i32_unused, i32_unused}, F_XB_V3 | F_V4 | F_ARGS);

  // Shows a message in a chat window. Can be closed with the winend opcode.
  std::vector<Arg> chat_box_args{
      Arg(T::I32, "screen_x"),
      Arg(T::I32, "screen_y"),
      Arg(T::I32, "window_width"), // Ex. on console versions, in character cols: pixel width = 18 * window_width + 8
      Arg(T::I32, "window_height"), // Ex. on console versions, in text rows: pixel height = 20 * window_height + 18
      Arg(T::I32, "window_style"), // 0 = white window, 1 = chat box, anything else = no window, just text
      s_message,
  };
  add_opcode(0xF930, {"chat_box"}, chat_box_args, F_V3_V4 | F_ARGS);

  // Shows a chat bubble linked to object/NPC.
  add_opcode(0xF931, {"chat_bubble"}, {Arg(T::I32, "client_id_or_object_token"), s_message}, F_V3_V4 | F_ARGS);

  // Sets the episode to be loaded the next time an area is loaded (e.g. by the player changing floors). The values are
  // the same as for set_episode (though the value comes from a register rather than an immediate value). Like
  // set_episode, it resets the floor configuration to the defaults, but this happens at the time the player changes
  // floors, not when the opcode is executed.
  add_opcode(0xF932, {"delayed_switch_episode", "set_episode2"}, {Arg(T::R_REG, "episode")}, F_V3_V4);

  // Sets the rank prizes in offline challenge mode.
  std::vector<const char*> item_create_multi_cm_args{
      "rank", // Unusual value order: 0 = S, 1 = B, 2 = A
      "data1_0", "data1_1", "data1_2", "data1_3", "data1_4", "data1_5"};
  add_opcode(0xF933, {"item_create_multi_cm", "unknownF933"},
      {Arg(T::REG_SET_FIXED, item_create_multi_cm_args)}, F_V3);
  add_opcode(0xF933, {"nop_F933"}, {Arg(T::REG_SET_FIXED, item_create_multi_cm_args)}, F_V4);

  // Shows a scrolling text window.
  std::vector<Arg> scroll_text_args{
      Arg(T::I32, "screen_x"),
      Arg(T::I32, "screen_y"),
      Arg(T::I32, "window_width"), // Ex. on console versions, in character cols: pixel width = 18 * window_width + 8
      Arg(T::I32, "window_height"), // Ex. on console versions, in text rows: pixel height = 20 * window_height + 18
      Arg(T::I32, "window_style"), // Same as for chat_box
      Arg(T::FLOAT32, "scroll_speed"),
      Arg(T::W_REG, "finished_reg"), // Set to 1 when message has entirely scrolled past
      s_message,
  };
  add_opcode(0xF934, {"scroll_text"}, scroll_text_args, F_V3_V4 | F_ARGS);

  // Creates, destroys, or updates the GBA loading progress bar (same as the quest download progress bar). These
  // opcodes do nothing on Xbox and BB.
  add_opcode(0xF935, {"gba_create_dl_graph", "gba_unknown1"}, {}, F_GC_V3 | F_GC_EP3TE | F_GC_EP3);
  add_opcode(0xF935, {"nop_F935"}, {}, F_XB_V3 | F_V4);
  add_opcode(0xF936, {"gba_destroy_dl_graph", "gba_unknown2"}, {}, F_GC_V3 | F_GC_EP3TE | F_GC_EP3);
  add_opcode(0xF936, {"nop_F936"}, {}, F_XB_V3 | F_V4);
  add_opcode(0xF937, {"gba_update_dl_graph", "gba_unknown3"}, {}, F_GC_V3 | F_GC_EP3TE | F_GC_EP3);
  add_opcode(0xF937, {"nop_F937"}, {}, F_XB_V3 | F_V4);

  // Damages a player.
  add_opcode(0xF938, {"add_damage_to", "add_damage_to?"}, {i32_client_id, i32_amount}, F_V3_V4 | F_ARGS);

  // Deletes an item from the local player's inventory. Like item_delete, but doesn't return anything.
  add_opcode(0xF939, {"item_delete_noreturn", "item_delete_slot"}, {i32_item_id}, F_V3_V4 | F_ARGS);

  // Returns all 12 bytes of data1 for the specified item. If the item doesn't exist, the first returned register is
  // set to 0xFFFFFFFF and the rest of the register tuple is unaffected.
  add_opcode(0xF93A, {"get_item_info"}, {i32_item_id, Arg(T::W_REG_TUPLE_FIXED, "data1", 12)}, F_V3_V4 | F_ARGS);

  // Wraps an item in the player's inventory. The specified item is deleted and a new one is created with the wrapped
  // flag set. The new item has a different item ID, which is not returned. Sends 6x29, then 6x26 if deleting the
  // item causes the player's equipped weapon to no longer be usable, then 6x2B. It appears Sega did not intend for
  // this to be used on BB, since the behavior wasn't changed - normally, item-related functions should be done by
  // the server on BB, as the following opcode does.
  add_opcode(0xF93B, {"wrap_item", "item_packing1"}, {i32_item_id}, F_V3_V4 | F_ARGS);

  // Like wrap_item, but also sets the present color. On BB, sends 6xD6, and the server should respond with the
  // sequence of 6x29, 6x26 (if it was equipped), then 6xBE. present_color should be in the range [0, 15].
  add_opcode(0xF93C, {"wrap_item_with_color", "item_packing2"},
      {i32_item_id, Arg(T::I32, "present_color")}, F_V3_V4 | F_ARGS);

  // Returns the local player's language setting. For values, see the Language specialization of phosg::name_for_enum
  // in StaticGameData.cc.
  add_opcode(0xF93D, {"get_lang_setting", "get_lang_setting?"}, {w_dest_reg}, F_V3_V4 | F_ARGS);

  // Sets some values to be sent to the server with send_statistic. If prepare_statistic is not used, stat_id defaults
  // to the quest number from the quest's header.
  std::vector<Arg> prepare_statistic_args{
      Arg(T::I32, "stat_id"),
      Arg(T::LABEL32, Arg::DataType::SCRIPT, "label1"),
      Arg(T::LABEL32, Arg::DataType::SCRIPT, "label2"),
  };
  add_opcode(0xF93E, {"prepare_statistic", "prepare_statistic?"}, prepare_statistic_args, F_V3_V4 | F_ARGS);

  // Enables use of the check_for_keyword opcode.
  add_opcode(0xF93F, {"enable_keyword_detect", "keyword_detect"}, {}, F_V3_V4);

  // Checks if a word was said by a specific player. All of the same behaviors surrounding the message string apply
  // as for set_chat_callback. Generally, this should be called every frame until the keyword is found (or the quest
  // no longer cares if it is), since it will only return a match on the first frame that a string is said. Returns 1
  // if the word was said, or 0 if not.
  add_opcode(0xF940, {"check_for_keyword", "keyword"}, {w_dest_reg, i32_client_id, s_string}, F_V3_V4 | F_ARGS);

  // Returns a player's Guild Card number.
  add_opcode(0xF941, {"get_guildcard_num"}, {i32_client_id, w_dest_reg}, F_V3_V4 | F_ARGS);

  // Returns the last symbol chat that a player said (at least, since the capture buffer was created). Use
  // create_symbol_chat_capture_buffer before using this opcode. The data is returned as raw values in a sequence of
  // 15 registers, in the same internal format as the game uses. On GC, this is SymbolChatBE; on all other platforms,
  // it is SymbolChat (see SymbolChatT in PlayerSubordinates.hh for details).
  add_opcode(0xF942, {"get_recent_symbol_chat", "symchat_unknown"},
      {i32_client_id, Arg(T::W_REG_TUPLE_FIXED, "symbol_chat_data", 15)}, F_V3_V4 | F_ARGS);

  // Creates the capture buffer required by get_recent_symbol_chat.
  add_opcode(0xF943, {"create_symbol_chat_capture_buffer", "unknownF943"}, {}, F_V3_V4);

  // Checks whether an item is stackable. Returns 0 if not stackable, 1 if stackable, or FFFFFFFF if no item was found.
  add_opcode(0xF944, {"get_item_stackability", "get_wrap_status"}, {i32_item_id, w_dest_reg}, F_V3_V4 | F_ARGS);

  // Sets the floor where the players will start. This generally should be used in the start label (where
  // map_designate, etc. are used). This is exactly the same as ba_initial_floor, except the floor numbers are not
  // remapped: in Episode 1, 0 means Pioneer 2, 1 means Forest 1, etc. The warning on ba_initial_floor about common
  // and rare item tables also applies to this opcode.
  add_opcode(0xF945, {"initial_floor"}, {i32_floor}, F_V3_V4 | F_ARGS);

  // Computes the sine, cosine, or tangent of the input angle. Angles are in the range [0, 65535].
  add_opcode(0xF946, {"sin"}, {w_dest_reg, i32_value}, F_V3_V4 | F_ARGS);
  add_opcode(0xF947, {"cos"}, {w_dest_reg, i32_value}, F_V3_V4 | F_ARGS);
  add_opcode(0xF948, {"tan"}, {w_dest_reg, i32_value}, F_V3_V4 | F_ARGS);

  // Computes the arctangent of the input ratio. The result is an integer angle in the range [0, 65535]. The equivalent
  // C expression is (int)((atan2(numerator, denominator) * 65536.0) / (2 * M_PI))).
  add_opcode(0xF949, {"atan2_int", "atan"},
      {w_dest_reg, Arg(T::FLOAT32, "numerator"), Arg(T::FLOAT32, "denominator")}, F_V3_V4 | F_ARGS);

  // Returns 1 if Olga Flow has been defeated, or 0 otherwise.
  add_opcode(0xF94A, {"olga_flow_is_dead", "olga_is_dead"}, {w_dest_reg}, F_V3_V4);

  // Creates a timed particle effect. Similar to the particle opcode, but the created particles have no draw
  // distance, so they are visible from very far away. Same arguments as the particle opcode.
  add_opcode(0xF94B, {"particle_effect_nc", "particle3"}, {Arg(T::REG_SET_FIXED, particle_args)}, F_V3_V4);

  // Creates a particle effect on a given entity. Similar to the particle_id opcode, but the created particles have
  // no draw distance, so they are visible from very far away. The entity ID is a client ID or enemy/object set ID
  // (0x1000 + enemy ID, or 0x4000 + object ID).
  std::vector<const char*> player_effect_nc_args{"effect_type", "duration_frames", "entity_id", "y_offset"};
  add_opcode(0xF94C, {"player_effect_nc", "particle3f_id"}, {Arg(T::REG_SET_FIXED, player_effect_nc_args)}, F_V3_V4);

  // Returns 1 if a file named PSO3_CHARACTER is present on either memory card. This opcode is only available on PSO
  // Plus on GC; that is, it only exists on JP v1.4, JP v1.5, and US v1.2.
  add_opcode(0xF94D, {"has_ep3_save_file"}, {w_dest_reg}, F_GC_V3 | F_ARGS);

  // Gives the player one copy of a card.
  add_opcode(0xF94D, {"give_card", "is_there_cardbattle?"}, {Arg(T::R_REG, "card_id")}, F_GC_EP3TE);

  // Gives the player one copy of a card (if action >= 0), or takes one copy away (if action < 0).
  add_opcode(0xF94D, {"give_or_take_card", "is_there_cardbattle?"},
      {Arg(T::REG_SET_FIXED, {"card_id", "action"})}, F_GC_EP3);

  // Returns 1 if the specified player is speaking recently. More specifically:
  // - For remote players, returns 1 if any audio data has been received from that player via 6xB3 within 30 frames
  // - For the local player, returns 1 if any audio has been sent within the past second
  add_opcode(0xF94D, {"player_is_speaking"}, {i32_client_id, w_dest_reg}, F_XB_V3 | F_ARGS);

  // These opcodes all do nothing on BB. F94D is presumably the voice chat opcode from Xbox, which was removed, but
  // it's not clear what the other two might have originally been.
  add_opcode(0xF94D, {"nop_F94D"}, {}, F_V4);
  add_opcode(0xF94E, {"nop_F94E"}, {}, F_V4);
  add_opcode(0xF94F, {"nop_F94F"}, {}, F_V4);

  // Opens one of the Pioneer 2 counter menus. Values:
  //   0 = weapon shop
  //   1 = medical center
  //   2 = armor shop
  //   3 = item shop
  //   4 = Hunter's Guild quest counter
  //   5 = bank
  //   6 = tekker
  //   7 = government quest counter
  //   8 = Momoka item exchange (this opens a menu displaying the items specified in the quest header, which sends
  //       6xD9 when the player chooses an item)
  // counter_id is not bounds-checked, so it could be used to write a byte with the value 1 anywhere in memory.
  add_opcode(0xF950, {"bb_p2_menu", "BB_p2_menu"}, {Arg(T::I32, "counter_id")}, F_V4 | F_ARGS);

  // Behaves exactly the same as map_designate_ex, but the arguments are specified as immediate values and not via
  // registers or arg_push. Sega probably added this opcode so their quest authoring tools could easily generate the
  // necessary header fields without doing any fancy static analysis.
  std::vector<Arg> bb_map_designate_args{
      Arg(T::I8, "floor"),
      Arg(T::I8, "area"),
      Arg(T::I8, "type"), // 0: use layout, 1: use offline template, 2: use online template, 3: nothing
      Arg(T::I8, "layout_var"),
      Arg(T::I8, "entities_var"),
  };
  add_opcode(0xF951, {"bb_map_designate", "BB_Map_Designate"}, bb_map_designate_args, F_V4);

  // Returns the number of items in the player's inventory.
  add_opcode(0xF952, {"bb_get_number_in_pack", "BB_get_number_in_pack"}, {w_dest_reg}, F_V4);

  // Requests an item exchange in the player's inventory. Sends 6xD5. The requested item must match one of the item
  // creation masks in the quest script's header.
  std::vector<Arg> bb_swap_item_args{
      Arg(T::I32, "search_data1_0"), Arg(T::I32, "search_data1_1"), Arg(T::I32, "search_data1_2"),
      Arg(T::I32, "replace_data1_0"), Arg(T::I32, "replace_data1_1"), Arg(T::I32, "replace_data1_2"),
      l16_success_fn, // Label to call on success
      l16_failure_fn}; // Label to call on failure
  add_opcode(0xF953, {"bb_swap_item", "BB_swap_item"}, bb_swap_item_args, F_V4 | F_ARGS);

  // Checks if an item can be wrapped. Returns 0 if it can't be wrapped, 1 if it can be wrapped, or 2 if the item
  // wasn't found. The following rules are applied:
  // - All weapons can be wrapped except Sealed J-Sword (003300) and Lame d'Argent (00AB00)
  // - All armors, shields, and units can be wrapped, except Ragol Ring (010252)
  // - All non-stackable tools can be wrapped except Scape Dolls (030900) and holiday Rappy items (0315xx)
  // - Mags and Meseta cannot be wrapped.
  // These rules describe a strict subset of the items that actually can be wrapped; internally, only Meseta and
  // stackable tools cannot be wrapped. Mags can be wrapped by wrap_item or wrap_item_with_color, but they cannot
  // have a present color (unlike all other wrappable items). For the exception items mentioned above, Sega
  // presumably didn't want to encourage wrapping them since it could cause client misbehavior or violate player
  // expectations.
  add_opcode(0xF954, {"bb_check_wrap", "BB_check_wrap"}, {i32_item_id, w_dest_reg}, F_V4 | F_ARGS);

  // Requests an item exchange for Photon Drops. Sends 6xD7. The requested item must match one of the item creation
  // masks in the quest script's header.
  std::vector<Arg> bb_exchange_pd_item_args{
      Arg(T::I32, "data1_0"), Arg(T::I32, "data1_1"), Arg(T::I32, "data1_2"),
      l16_success_fn, // Label to call on success
      l16_failure_fn}; // Label to call on failure
  add_opcode(0xF955, {"bb_exchange_pd_item", "BB_exchange_PD_item"}, bb_exchange_pd_item_args, F_V4 | F_ARGS);

  // Requests an S-rank special upgrade in exchange for Photon Drops. Sends 6xD8.
  std::vector<Arg> bb_exchange_pd_srank_args{
      Arg(T::I32, "item_id"),
      Arg(T::I32, "data1_0"), Arg(T::I32, "data1_1"), Arg(T::I32, "data1_2"),
      Arg(T::I32, "special_type"),
      l16_success_fn, // Label to call on success
      l16_failure_fn}; // Label to call on failure
  add_opcode(0xF956, {"bb_exchange_pd_srank", "BB_exchange_PD_srank"}, bb_exchange_pd_srank_args, F_V4 | F_ARGS);

  // Requests a weapon attribute upgrade in exchange for Photon Drops. Sends 6xDA.
  std::vector<Arg> bb_exchange_pd_percent_args{
      Arg(T::I32, "item_id"),
      Arg(T::I32, "data1_0"), Arg(T::I32, "data1_1"), Arg(T::I32, "data1_2"),
      Arg(T::I32, "attribute"), // In range [1, 5] (Native, A.Beast, Machine, Dark, Hit, in that order)
      Arg(T::I32, "payment_count"), // Number of PDs
      l16_success_fn, // Label to call on success
      l16_failure_fn}; // Label to call on failure
  add_opcode(0xF957, {"bb_exchange_pd_percent", "BB_exchange_PD_special"}, bb_exchange_pd_percent_args, F_V4 | F_ARGS);

  // Requests a weapon attribute upgrade in exchange for Photon Spheres. Sends 6xDA. Same arguments as
  // bb_exchange_pd_percent, except Photon Spheres are used instead.
  add_opcode(0xF958, {"bb_exchange_ps_percent", "BB_exchange_PS_percent"}, bb_exchange_pd_percent_args, F_V4 | F_ARGS);

  // Specifies whether the Episode 4 boss can escape if undefeated after 20 minutes. The default is 1 (can escape).
  add_opcode(0xF959, {"bb_set_ep4_boss_can_escape", "BB_set_ep4boss_can_escape"},
      {Arg(T::I32, "can_escape")}, F_V4 | F_ARGS);

  // Returns 1 if the Episode 4 boss death cutscene is playing, or 0 if not (even if the boss is already defeated).
  add_opcode(0xF95A, {"bb_is_ep4_boss_dying"}, {w_dest_reg}, F_V4);

  // Requests an item exchange. Sends 6xD9. The requested item must match one of the item creation masks in the quest
  // script's header.
  std::vector<Arg> bb_replace_item_args{
      Arg(T::I32, "search_data1"), // Low 3 bytes are data1[0-2]; high byte is unused
      Arg(T::I32, "replace_data1"), // Low 3 bytes are data1[0-2]; high byte is unused
      Arg(T::I32, "token1"), // See 6xD9 in CommandFormats.hh
      Arg(T::I32, "token2"), // See 6xD9 in CommandFormats.hh
      l16_success_fn, // Label to call on success
      l16_failure_fn}; // Label to call on failure
  add_opcode(0xF95B, {"bb_replace_item", "bb_send_6xD9"}, bb_replace_item_args, F_V4 | F_ARGS);

  // Requests an exchange of Secret Lottery Tickets for items. Sends 6xDE. The pool of items that can be returned by
  // this opcode is determined by the quest's header; newserv assembles/disassembles this field as .allow_create_item
  // directives. The first entry in the header is the currency item (which is to be deleted from the inventory); the
  // others are the items the server randomly chooses from. Note that failure_label is unused because of a client bug;
  // see the 6xDE description in CommandFormats.hh for more information.
  std::vector<Arg> bb_exchange_slt_args{
      Arg(T::I32, "index"),
      Arg(T::I32, "start_reg_num"),
      l16_success_fn, // Label to call on success
      l16_failure_fn}; // Label to call on failure
  add_opcode(0xF95C, {"bb_exchange_slt", "BB_exchange_SLT"}, bb_exchange_slt_args, F_V4 | F_ARGS);

  // Removes a Photon Crystal from the player's inventory, and disables drops for the rest of the quest. Sends 6xDF.
  add_opcode(0xF95D, {"bb_exchange_pc", "BB_exchange_PC"}, {}, F_V4);

  // Requests an item drop within a quest. Sends 6xE0.
  std::vector<Arg> bb_box_create_bp_args{
      Arg(T::I32, "type"), // Corresponds to QuestF95EResultItems in config.json
      Arg(T::FLOAT32, "x"),
      Arg(T::FLOAT32, "z")};
  add_opcode(0xF95E, {"bb_box_create_bp", "BB_box_create_BP"}, bb_box_create_bp_args, F_V4 | F_ARGS);

  // Requests an exchange of Photon Tickets for items. Sends 6xE1. The result codes are:
  //   0 = success
  //   1 = player doesn't have enough Photon Tickets
  //   2 = inventory is full
  //   3, 4, or 5 = "server send error" (from Gallon's Plan script; newserv never sends these)
  std::vector<Arg> bb_exchange_pt_args{
      Arg(T::W_REG32, "result_code_reg"), // Set to result code upon server response
      Arg(T::W_REG32, "result_index_reg"), // Set to result_index upon server response
      Arg(T::I32, "result_index"), // Index into QuestF95FResultItems in config.json
      l16_success_fn,
      l16_failure_fn,
  };
  add_opcode(0xF95F, {"bb_exchange_pt", "BB_exchage_PT"}, bb_exchange_pt_args, F_V4 | F_ARGS);

  // Requests a prize from the Meseta gambling prize list. Sends 6xE2. The server responds with 6xE3, which sets the
  // <meseta_slot_prize> replacement token in message strings. The status of this can be checked with
  // bb_get_6xE3_status. See QuestF960SuccessResultItems and QuestF960FailureResultItems in config.json for the various
  // result tiers.
  add_opcode(0xF960, {"bb_send_6xE2", "unknownF960"}, {Arg(T::I32, "result_tier")}, F_V4 | F_ARGS);

  // Returns the status of the expected 6xE3 command from a preceding bb_send_6xE2 opcode. Return values:
  //   0 = 6xE3 hasn't been received
  //   1 = the received item is valid
  //   2 = the received item is invalid, or the item ID was already in use
  add_opcode(0xF961, {"bb_get_6xE3_status", "unknownF961"}, {w_dest_reg}, F_V4);

  return ret;
};

void check_default_quest_opcode_definitions() {
  QuestOpcodeIndex index;
  for (Version v : ALL_NON_PATCH_VERSIONS) {
    const auto& opcodes_by_name = index.by_name_for_version(v);
    const auto& opcodes = index.by_opcode_for_version(v);
    phosg::log_info_f("Version {} has {} opcodes with {} mnemonics",
        phosg::name_for_enum(v), opcodes.size(), opcodes_by_name.size());
  }
}

CreateItemMaskEntry::CreateItemMaskEntry(const QuestGlobalMetadata::CreateItemMask& mask) {
  for (size_t z = 0; z < 12; z++) {
    auto& r = mask.data1_ranges[z];
    if (r.min == r.max) {
      this->data1_fields[z] = r.min;
    } else if (r.min == 0x00 && r.max == 0xFF) {
      this->data1_fields[z] = -1;
    } else {
      this->data1_fields[z] = 1000000 + (r.max * 1000) + r.min;
    }
  }
  this->present = this->is_valid();
}

CreateItemMaskEntry::operator QuestGlobalMetadata::CreateItemMask() const {
  using Range = QuestGlobalMetadata::CreateItemMask::Range;

  QuestGlobalMetadata::CreateItemMask ret;
  for (size_t z = 0; z < 12; z++) {
    int32_t v = this->data1_fields[z];

    if (v < 0) {
      // If v is negative, any value is allowed in this field
      ret.data1_ranges[z] = Range{.min = 0x00, .max = 0xFF};

    } else if (v < 0x100) {
      // If v fits in an unsigned byte, this field must match exactly
      ret.data1_ranges[z] = Range{.min = static_cast<uint8_t>(v), .max = static_cast<uint8_t>(v)};

    } else if (v >= 1000000 && v <= 2000000) {
      // Otherwise, the allowed range of values is encoded in decimal as 1MMMmmm (m = min, M = max)
      uint32_t min = v % 1000;
      uint32_t max = (v / 1000) % 1000;
      if ((min > 0xFF) || (max > 0xFF) || (min > max)) {
        throw std::runtime_error(std::format("invalid range spec {} (0x{:X})", v, v));
      }
      ret.data1_ranges[z] = Range{.min = static_cast<uint8_t>(min), .max = static_cast<uint8_t>(max)};

    } else {
      throw std::runtime_error(std::format("invalid range spec {} (0x{:X})", v, v));
    }
  }

  return ret;
}

std::string disassemble_quest_script(
    const QuestOpcodeIndex& opcode_index,
    const void* bin_data,
    size_t bin_size,
    Version version,
    Language language,
    std::shared_ptr<const MapFile> dat,
    bool reassembly_mode,
    bool use_qedit_names) {

  phosg::StringReader r(bin_data, bin_size);
  std::deque<std::string> lines;
  lines.emplace_back(std::format(".version {}", phosg::name_for_enum(version)));

  // Phase 0: Parse the header and generate the metadata section

  QuestGlobalMetadata gmeta;
  QuestVariantMetadata vmeta;
  populate_quest_metadata_from_script(opcode_index, gmeta, vmeta, bin_data, bin_size, -1, version, language);
  if (version != Version::DC_NTE) {
    lines.emplace_back(std::format(".quest_num {}", gmeta.quest_number));
  }
  lines.emplace_back(".name " + escape_string(vmeta.name));
  if (version != Version::DC_NTE) {
    lines.emplace_back(std::format(".short_desc {}", escape_string(vmeta.short_description)));
    lines.emplace_back(std::format(".long_desc {}", escape_string(vmeta.long_description)));
  }
  if (!is_v1_or_v2(version) || (version == Version::GC_NTE)) {
    lines.emplace_back(std::format(".episode {}", token_name_for_episode(gmeta.episode)));
  }
  lines.emplace_back(std::format(".language {}", char_for_language(vmeta.language)));
  if (!is_pre_v1(version)) {
    lines.emplace_back(std::format(".download_type 0x{:02X}", gmeta.download_type));
  }
  if (is_v4(version)) {
    lines.emplace_back(std::format(".max_players {}", gmeta.max_players));
    if (gmeta.joinable) {
      lines.emplace_back(".joinable");
    }
    for (uint16_t flag : gmeta.solo_unlock_flags) {
      lines.emplace_back(std::format(".solo_unlock_flag 0x{:04X}", flag));
    }
    for (const auto& mask : gmeta.create_item_mask_entries) {
      lines.emplace_back(std::format(".allow_create_item {}", mask.str()));
    }
  }
  lines.emplace_back(std::format(".header_unknown_a1 0x{:04X}", vmeta.header_unknown_a1));
  lines.emplace_back(std::format(".header_unknown_a2 0x{:04X}", vmeta.header_unknown_a2));
  if (is_v4(version)) {
    lines.emplace_back(std::format(".header_unknown_a4 0x{:02X}", vmeta.header_unknown_a4));
    lines.emplace_back(std::format(".header_unknown_a5 0x{:08X}", vmeta.header_unknown_a5));
  }
  lines.emplace_back();

  // Phase 1: Parse label table

  phosg::StringReader text_r, label_table_r, extra_r;
  if (vmeta.label_table_offset >= vmeta.total_size) {
    throw std::runtime_error("label table is beyond end of file");
  }
  if (vmeta.text_offset >= vmeta.total_size) {
    throw std::runtime_error("text is beyond end of file");
  }
  if (vmeta.text_offset < vmeta.label_table_offset) {
    text_r = r.sub(vmeta.text_offset, vmeta.label_table_offset - vmeta.text_offset);
    label_table_r = r.sub(vmeta.label_table_offset, vmeta.total_size - vmeta.label_table_offset);
  } else {
    label_table_r = r.sub(vmeta.label_table_offset, vmeta.text_offset - vmeta.label_table_offset);
    text_r = r.sub(vmeta.text_offset, vmeta.total_size - vmeta.text_offset);
  }
  extra_r = r.sub(vmeta.total_size);

  struct Label {
    struct ObjectSetRef {
      uint8_t floor;
      size_t set_index;
      const MapFile::ObjectSetEntry* obj_set;
    };
    struct EnemySetRef {
      uint8_t floor;
      size_t set_index;
      const MapFile::EnemySetEntry* ene_set;
    };

    std::set<uint32_t> label_nums;
    uint32_t offset;
    uint32_t size = 0;
    std::set<size_t> script_refs;
    std::vector<ObjectSetRef> object_refs;
    std::vector<EnemySetRef> enemy_refs;
    Arg::DataType type = Arg::DataType::NONE;
    std::deque<std::string> lines;
  };

  std::vector<std::shared_ptr<Label>> label_table;
  std::map<size_t, std::shared_ptr<Label>> offset_to_label;
  std::deque<std::pair<std::shared_ptr<Label>, Arg::DataType>> pending_labels;
  while (!label_table_r.eof()) {
    try {
      uint32_t offset = label_table_r.get_u32l();
      if (offset <= text_r.size()) {
        std::shared_ptr<Label> l;
        try {
          l = offset_to_label.at(offset);
        } catch (const std::out_of_range&) {
          l = std::make_shared<Label>();
          l->offset = offset;
          if (label_table.size() == 0) {
            pending_labels.emplace_back(make_pair(l, Arg::DataType::SCRIPT));
          }
          offset_to_label.emplace(l->offset, l);
        }
        l->label_nums.emplace(label_table.size());
        label_table.emplace_back(l);
      } else {
        label_table.emplace_back(nullptr);
      }
    } catch (const std::out_of_range&) {
      label_table_r.skip(label_table_r.remaining());
    }
  }
  // If there's no label at offset 0, make a fake one, but don't put it in the label table because the script cannot
  // reference it
  if (!offset_to_label.count(0)) {
    auto l = std::make_shared<Label>();
    l->offset = 0;
    offset_to_label.emplace(l->offset, l);
  }

  // Phase 2: Calculate the size of each label's data

  {
    auto it = offset_to_label.begin();
    while (it != offset_to_label.end()) {
      auto next_it = it;
      next_it++;
      it->second->size = ((next_it == offset_to_label.end()) ? text_r.size() : next_it->second->offset) - it->second->offset;
      it = next_it;
    }
  }

  // Phase 3: Collect label references from the map, if present

  if (dat) {
    for (uint8_t floor = 0; floor < 0x12; floor++) {
      auto& fs = dat->floor(floor);
      if (fs.object_sets) {
        for (size_t z = 0; z < fs.object_set_count; z++) {
          const auto& obj_set = fs.object_sets[z];
          size_t label_num = label_table.size();
          switch (obj_set.base_type) {
            case 0x0012: // TObjQuestCol
            case 0x0015: // TObjQuestColA
            case 0x008B: // TObjComputer
            case 0x02B7: // TObjGbAdvance
              label_num = obj_set.param4;
              break;
            case 0x02B8: // TObjQuestColALock2
            case 0x02BA: // TObjQuestCol2
              if (obj_set.param5 <= 0) {
                label_num = obj_set.param4;
              }
              break;
            case 0x0023: // TOAttackableCol
              if (obj_set.param6 > 0) {
                label_num = obj_set.param6;
              }
              break;
            case 0x0026: // TOChatSensor
              if (obj_set.angle.x == 0) {
                label_num = obj_set.param4;
              }
              break;
            case 0x008D: // TOCapsuleAncient01
            case 0x0104: // TOComputerMachine01
            case 0x0155: // TOMonumentAncient01
            case 0x0229: // TOCapsuleLabo
              // NOTE: These objects can call quest functions in either the free play or quest script managers. We
              // assume the caller knows what they're doing, and we don't check for this.
              label_num = obj_set.param6;
              break;
          }
          if (label_num < label_table.size()) {
            auto l = label_table[label_num];
            if (l) {
              l->object_refs.emplace_back(Label::ObjectSetRef{.floor = floor, .set_index = z, .obj_set = &obj_set});
              pending_labels.emplace_back(make_pair(l, Arg::DataType::SCRIPT));
            }
          }
        }
      }
      if (fs.enemy_sets) {
        uint8_t area = gmeta.floor_assignments.at(floor).area;
        for (size_t z = 0; z < fs.enemy_set_count; z++) {
          // Only NPCs use script labels; no other enemies do
          const auto& ene_set = fs.enemy_sets[z];
          if ((((ene_set.base_type >= 0x0001) && (ene_set.base_type <= 0x000E)) ||
                  ((ene_set.base_type >= 0x0010) && (ene_set.base_type <= 0x0022)) ||
                  ((ene_set.base_type >= 0x0024) && (ene_set.base_type <= 0x0029)) ||
                  ((ene_set.base_type >= 0x002B) && (ene_set.base_type <= 0x002D)) ||
                  ((ene_set.base_type >= 0x0030) && (ene_set.base_type <= 0x0033)) ||
                  ((ene_set.base_type >= 0x0045) && (ene_set.base_type <= 0x0047)) ||
                  ((ene_set.base_type >= 0x00D0) && (ene_set.base_type <= 0x00D7) && (area == 0)) ||
                  ((ene_set.base_type >= 0x00F0) && (ene_set.base_type <= 0x0100)) ||
                  ((ene_set.base_type >= 0x0110) && (ene_set.base_type <= 0x0112) && (area == 0)) ||
                  (ene_set.base_type == 0x00A9) ||
                  (ene_set.base_type == 0x0118)) &&
              (ene_set.param5 > 0) && (ene_set.param5 < label_table.size())) {
            auto l = label_table[ene_set.param5];
            if (l) {
              l->enemy_refs.emplace_back(Label::EnemySetRef{.floor = floor, .set_index = z, .ene_set = &ene_set});
              pending_labels.emplace_back(make_pair(l, Arg::DataType::SCRIPT));
            }
          }
        }
      }
    }
  }
  if (!reassembly_mode) {
    lines.emplace_back(std::format("// 0x{:X} data bytes in script section with {} labels", text_r.size(), offset_to_label.size()));
    lines.emplace_back();
  }

  // Phase 4: Disassemble all referenced label regions, starting with label 0

  auto add = [](std::shared_ptr<Label> l, std::string&& s) -> void {
    l->lines.emplace_back(std::move(s));
  };
  auto addf = []<typename... ArgTs>(std::shared_ptr<Label> l, std::format_string<ArgTs...> fmt, ArgTs&&... args) -> void {
    l->lines.emplace_back(std::format(fmt, std::forward<ArgTs>(args)...));
  };

  auto disassemble_label_as_struct = [&]<typename StructT>(std::shared_ptr<Label> l, auto print_fn) {
    if (reassembly_mode) {
      addf(l, "  .data {}", phosg::format_data_string(text_r.pgetv(l->offset, l->size), l->size));
    } else if (l->size >= sizeof(StructT)) {
      print_fn(text_r.pget<StructT>(l->offset));
      if (l->size > sizeof(StructT)) {
        size_t struct_end_offset = l->offset + sizeof(StructT);
        size_t remaining_size = l->size - sizeof(StructT);
        addf(l, "  // Extra data after structure");
        add(l, format_and_indent_data(text_r.pgetv(struct_end_offset, remaining_size), remaining_size, struct_end_offset));
      }
    } else {
      addf(l, "  // As raw data (0x{:X} bytes; too small for referenced type)", l->size);
      add(l, format_and_indent_data(text_r.pgetv(l->offset, l->size), l->size, l->offset));
    }
  };

  auto disassemble_label_as_data = [&](std::shared_ptr<Label> l) -> void {
    addf(l, "  // As raw data (0x{:X} bytes)", l->size);
    if (reassembly_mode) {
      addf(l, "  .data {}", phosg::format_data_string(text_r.pgetv(l->offset, l->size), l->size));
    } else {
      add(l, format_and_indent_data(text_r.pgetv(l->offset, l->size), l->size, l->offset));
    }
  };

  auto disassemble_label_as_cstring = [&](std::shared_ptr<Label> l) -> void {
    addf(l, "  // As C string");

    std::string str_data{text_r.pread(l->offset, l->size)};
    phosg::strip_trailing_zeroes(str_data);

    std::string formatted;
    size_t extra_zero_bytes;
    if (uses_utf16(version)) {
      if (str_data.size() & 1) {
        str_data.push_back(0);
      }
      extra_zero_bytes = l->size - str_data.size();
      if (extra_zero_bytes >= 2) {
        extra_zero_bytes -= 2;
      }
      formatted = escape_string(str_data, TextEncoding::UTF16);
    } else {
      extra_zero_bytes = l->size - str_data.size();
      if (extra_zero_bytes >= 1) {
        extra_zero_bytes--;
      }
      formatted = escape_string(str_data, encoding_for_language(language));
    }
    if (reassembly_mode) {
      addf(l, "  .cstr {}", formatted);
      if (extra_zero_bytes) {
        addf(l, "  .data {}", std::string(extra_zero_bytes * 2, '0'));
      }
    } else {
      addf(l, "  {:04X}  .cstr {}", l->offset, formatted);
      if (extra_zero_bytes) {
        addf(l, "  {:04X}  .data {}", l->offset + l->size - extra_zero_bytes, std::string(extra_zero_bytes * 2, '0'));
      }
    }
  };

  auto disassemble_label_as_player_visual_config = [&](std::shared_ptr<Label> l) -> void {
    auto add_shared_fields = [&](const PlayerVisualConfigSharedT<false>& sh, size_t offset) -> void {
      using SH = PlayerVisualConfigSharedT<false>;
      addf(l, "  {:04X}  name_color        {:08X}", offset + offsetof(SH, name_color), sh.name_color);
      addf(l, "  {:04X}  a2                {}", offset + offsetof(SH, unknown_a2), phosg::format_data_string(sh.unknown_a2.data(), sizeof(sh.unknown_a2)));
      addf(l, "  {:04X}  extra_model       {:02X}", offset + offsetof(SH, extra_model), sh.extra_model);
      addf(l, "  {:04X}  unused            {}", offset + offsetof(SH, unused), phosg::format_data_string(sh.unused.data(), sh.unused.bytes()));
      addf(l, "  {:04X}  name_color_cs     {:08X}", offset + offsetof(SH, name_color_checksum), sh.name_color_checksum);
      addf(l, "  {:04X}  section_id        {:02X} ({})", offset + offsetof(SH, section_id), sh.section_id, name_for_section_id(sh.section_id));
      addf(l, "  {:04X}  char_class        {:02X} ({})", offset + offsetof(SH, char_class), sh.char_class, name_for_char_class(sh.char_class));
      addf(l, "  {:04X}  validation_flags  {:02X}", offset + offsetof(SH, validation_flags), sh.validation_flags);
      addf(l, "  {:04X}  version           {:02X}", offset + offsetof(SH, version), sh.version);
      addf(l, "  {:04X}  class_flags       {:08X}", offset + offsetof(SH, class_flags), sh.class_flags);
      addf(l, "  {:04X}  costume           {:04X}", offset + offsetof(SH, costume), sh.costume);
      addf(l, "  {:04X}  skin              {:04X}", offset + offsetof(SH, skin), sh.skin);
      addf(l, "  {:04X}  face              {:04X}", offset + offsetof(SH, face), sh.face);
      addf(l, "  {:04X}  head              {:04X}", offset + offsetof(SH, head), sh.head);
      addf(l, "  {:04X}  hair              {:04X}", offset + offsetof(SH, hair), sh.hair);
      addf(l, "  {:04X}  hair_color        {:04X}, {:04X}, {:04X}", offset + offsetof(SH, hair_r), sh.hair_r, sh.hair_g, sh.hair_b);
      addf(l, "  {:04X}  proportion        {:g}, {:g}", offset + offsetof(SH, proportion_x), sh.proportion_x, sh.proportion_y);
    };
    if (version != Version::BB_V4) {
      disassemble_label_as_struct.template operator()<PlayerVisualConfigV123>(l, [&](const PlayerVisualConfigV123& visual) -> void {
        l->lines.emplace_back("  // As PlayerVisualConfigV123");
        addf(l, "  {:04X}  name              {}", l->offset + offsetof(PlayerVisualConfigV123, name), escape_string(visual.name.decode(language)));
        add_shared_fields(visual.sh, offsetof(PlayerVisualConfigV123, sh));
      });
    } else {
      disassemble_label_as_struct.template operator()<PlayerVisualConfigV4>(l, [&](const PlayerVisualConfigV4& visual) -> void {
        l->lines.emplace_back("  // As PlayerVisualConfigV4");
        addf(l, "  {:04X}  __unused_name__   {}", l->offset + offsetof(PlayerVisualConfigV4, guild_card_number), escape_string(visual.guild_card_number.decode(language)));
        add_shared_fields(visual.sh, offsetof(PlayerVisualConfigV4, sh));
        addf(l, "  {:04X}  name              {}", l->offset + offsetof(PlayerVisualConfigV4, name), escape_string(visual.name.decode(language)));
      });
    }
  };
  auto disassemble_label_as_player_stats = [&](std::shared_ptr<Label> l) -> void {
    disassemble_label_as_struct.template operator()<PlayerStats>(l, [&](const PlayerStats& stats) -> void {
      l->lines.emplace_back("  // As PlayerStats");
      addf(l, "  {:04X}  atp               {:04X} /* {} */", l->offset + offsetof(PlayerStats, char_stats.atp), stats.char_stats.atp, stats.char_stats.atp);
      addf(l, "  {:04X}  mst               {:04X} /* {} */", l->offset + offsetof(PlayerStats, char_stats.mst), stats.char_stats.mst, stats.char_stats.mst);
      addf(l, "  {:04X}  evp               {:04X} /* {} */", l->offset + offsetof(PlayerStats, char_stats.evp), stats.char_stats.evp, stats.char_stats.evp);
      addf(l, "  {:04X}  hp                {:04X} /* {} */", l->offset + offsetof(PlayerStats, char_stats.hp), stats.char_stats.hp, stats.char_stats.hp);
      addf(l, "  {:04X}  dfp               {:04X} /* {} */", l->offset + offsetof(PlayerStats, char_stats.dfp), stats.char_stats.dfp, stats.char_stats.dfp);
      addf(l, "  {:04X}  ata               {:04X} /* {} */", l->offset + offsetof(PlayerStats, char_stats.ata), stats.char_stats.ata, stats.char_stats.ata);
      addf(l, "  {:04X}  lck               {:04X} /* {} */", l->offset + offsetof(PlayerStats, char_stats.lck), stats.char_stats.lck, stats.char_stats.lck);
      addf(l, "  {:04X}  esp               {:04X} /* {} */", l->offset + offsetof(PlayerStats, esp), stats.esp, stats.esp);
      addf(l, "  {:04X}  attack_range      {:08X} /* {:g} */", l->offset + offsetof(PlayerStats, attack_range), stats.attack_range.load_raw(), stats.attack_range);
      addf(l, "  {:04X}  knockback_range   {:08X} /* {:g} */", l->offset + offsetof(PlayerStats, knockback_range), stats.knockback_range.load_raw(), stats.knockback_range);
      addf(l, "  {:04X}  level             {:08X} /* level {} */", l->offset + offsetof(PlayerStats, level), stats.level, stats.level + 1);
      addf(l, "  {:04X}  exp               {:08X} /* {} */", l->offset + offsetof(PlayerStats, exp), stats.exp, stats.exp);
      addf(l, "  {:04X}  meseta            {:08X} /* {} */", l->offset + offsetof(PlayerStats, meseta), stats.meseta, stats.meseta);
    });
  };
  auto disassemble_label_as_resist_data = [&](std::shared_ptr<Label> l) -> void {
    disassemble_label_as_struct.template operator()<ResistData>(l, [&](const ResistData& resist) -> void {
      l->lines.emplace_back("  // As ResistData");
      addf(l, "  {:04X}  evp_bonus         {:04X} /* {} */", l->offset + offsetof(ResistData, evp_bonus), resist.evp_bonus, resist.evp_bonus);
      addf(l, "  {:04X}  efr               {:04X} /* {} */", l->offset + offsetof(ResistData, efr), resist.efr, resist.efr);
      addf(l, "  {:04X}  eic               {:04X} /* {} */", l->offset + offsetof(ResistData, eic), resist.eic, resist.eic);
      addf(l, "  {:04X}  eth               {:04X} /* {} */", l->offset + offsetof(ResistData, eth), resist.eth, resist.eth);
      addf(l, "  {:04X}  elt               {:04X} /* {} */", l->offset + offsetof(ResistData, elt), resist.elt, resist.elt);
      addf(l, "  {:04X}  edk               {:04X} /* {} */", l->offset + offsetof(ResistData, edk), resist.edk, resist.edk);
      addf(l, "  {:04X}  a6                {:08X} /* {} */", l->offset + offsetof(ResistData, unknown_a6), resist.unknown_a6, resist.unknown_a6);
      addf(l, "  {:04X}  a7                {:08X} /* {} */", l->offset + offsetof(ResistData, unknown_a7), resist.unknown_a7, resist.unknown_a7);
      addf(l, "  {:04X}  a8                {:08X} /* {} */", l->offset + offsetof(ResistData, unknown_a8), resist.unknown_a8, resist.unknown_a8);
      addf(l, "  {:04X}  a9                {:08X} /* {} */", l->offset + offsetof(ResistData, unknown_a9), resist.unknown_a9, resist.unknown_a9);
      addf(l, "  {:04X}  dfp_bonus         {:08X} /* {} */", l->offset + offsetof(ResistData, dfp_bonus), resist.dfp_bonus, resist.dfp_bonus);
    });
  };
  auto disassemble_label_as_attack_data = [&](std::shared_ptr<Label> l) -> void {
    disassemble_label_as_struct.template operator()<AttackData>(l, [&](const AttackData& attack) -> void {
      l->lines.emplace_back("  // As AttackData");
      addf(l, "  {:04X}  min_atp           {:04X} /* {} */", l->offset + offsetof(AttackData, min_atp), attack.min_atp, attack.min_atp);
      addf(l, "  {:04X}  max_atp           {:04X} /* {} */", l->offset + offsetof(AttackData, max_atp), attack.max_atp, attack.max_atp);
      addf(l, "  {:04X}  ata_bonus         {:04X} /* {} */", l->offset + offsetof(AttackData, ata_bonus), attack.ata_bonus, attack.ata_bonus);
      addf(l, "  {:04X}  a4                {:04X} /* {} */", l->offset + offsetof(AttackData, unknown_a4), attack.unknown_a4, attack.unknown_a4);
      addf(l, "  {:04X}  distance_x        {:08X} /* {:g} */", l->offset + offsetof(AttackData, distance_x), attack.distance_x.load_raw(), attack.distance_x);
      addf(l, "  {:04X}  angle             {:08X} /* {}/65536 */", l->offset + offsetof(AttackData, angle), attack.angle.load_raw(), attack.angle);
      addf(l, "  {:04X}  distance_y        {:08X} /* {:g} */", l->offset + offsetof(AttackData, distance_y), attack.distance_y.load_raw(), attack.distance_y);
      addf(l, "  {:04X}  a8                {:04X} /* {} */", l->offset + offsetof(AttackData, unknown_a8), attack.unknown_a8, attack.unknown_a8);
      addf(l, "  {:04X}  a9                {:04X} /* {} */", l->offset + offsetof(AttackData, unknown_a9), attack.unknown_a9, attack.unknown_a9);
      addf(l, "  {:04X}  a10               {:04X} /* {} */", l->offset + offsetof(AttackData, unknown_a10), attack.unknown_a10, attack.unknown_a10);
      addf(l, "  {:04X}  a11               {:04X} /* {} */", l->offset + offsetof(AttackData, unknown_a11), attack.unknown_a11, attack.unknown_a11);
      addf(l, "  {:04X}  a12               {:08X} /* {} */", l->offset + offsetof(AttackData, unknown_a12), attack.unknown_a12, attack.unknown_a12);
      addf(l, "  {:04X}  a13               {:08X} /* {} */", l->offset + offsetof(AttackData, unknown_a13), attack.unknown_a13, attack.unknown_a13);
      addf(l, "  {:04X}  a14               {:08X} /* {} */", l->offset + offsetof(AttackData, unknown_a14), attack.unknown_a14, attack.unknown_a14);
      addf(l, "  {:04X}  a15               {:08X} /* {} */", l->offset + offsetof(AttackData, unknown_a15), attack.unknown_a15, attack.unknown_a15);
      addf(l, "  {:04X}  a16               {:08X} /* {} */", l->offset + offsetof(AttackData, unknown_a16), attack.unknown_a16, attack.unknown_a16);
    });
  };
  auto disassemble_label_as_movement_data = [&](std::shared_ptr<Label> l) -> void {
    disassemble_label_as_struct.template operator()<MovementData>(l, [&](const MovementData& movement) -> void {
      l->lines.emplace_back("  // As MovementData");
      addf(l, "  {:04X}  fparam1           {:08X} /* {:g} */", l->offset + offsetof(MovementData, fparam1), movement.fparam1.load_raw(), movement.fparam1);
      addf(l, "  {:04X}  fparam2           {:08X} /* {:g} */", l->offset + offsetof(MovementData, fparam2), movement.fparam2.load_raw(), movement.fparam2);
      addf(l, "  {:04X}  fparam3           {:08X} /* {:g} */", l->offset + offsetof(MovementData, fparam3), movement.fparam3.load_raw(), movement.fparam3);
      addf(l, "  {:04X}  fparam4           {:08X} /* {:g} */", l->offset + offsetof(MovementData, fparam4), movement.fparam4.load_raw(), movement.fparam4);
      addf(l, "  {:04X}  fparam5           {:08X} /* {:g} */", l->offset + offsetof(MovementData, fparam5), movement.fparam5.load_raw(), movement.fparam5);
      addf(l, "  {:04X}  fparam6           {:08X} /* {:g} */", l->offset + offsetof(MovementData, fparam6), movement.fparam6.load_raw(), movement.fparam6);
      addf(l, "  {:04X}  iparam1           {:08X} /* {} */", l->offset + offsetof(MovementData, iparam1), movement.iparam1, movement.iparam1);
      addf(l, "  {:04X}  iparam2           {:08X} /* {} */", l->offset + offsetof(MovementData, iparam2), movement.iparam2, movement.iparam2);
      addf(l, "  {:04X}  iparam3           {:08X} /* {} */", l->offset + offsetof(MovementData, iparam3), movement.iparam3, movement.iparam3);
      addf(l, "  {:04X}  iparam4           {:08X} /* {} */", l->offset + offsetof(MovementData, iparam4), movement.iparam4, movement.iparam4);
      addf(l, "  {:04X}  iparam5           {:08X} /* {} */", l->offset + offsetof(MovementData, iparam5), movement.iparam5, movement.iparam5);
      addf(l, "  {:04X}  iparam6           {:08X} /* {} */", l->offset + offsetof(MovementData, iparam6), movement.iparam6, movement.iparam6);
    });
  };
  auto disassemble_label_as_image_data = [&](std::shared_ptr<Label> l) -> void {
    if (reassembly_mode) {
      addf(l, "  // As compressed image data (0x{:X} bytes)", l->size);
      l->lines.emplace_back("  .data " + phosg::format_data_string(text_r.pgetv(l->offset, l->size), l->size));
    } else {
      const void* data = text_r.pgetv(l->offset, l->size);
      auto decompressed = prs_decompress_with_meta(data, l->size);
      addf(l, "  // As decompressed image data (0x{:X} bytes)", decompressed.data.size());
      l->lines.emplace_back(format_and_indent_data(decompressed.data.data(), decompressed.data.size(), 0));
      if (decompressed.input_bytes_used < l->size) {
        size_t compressed_end_offset = l->offset + decompressed.input_bytes_used;
        size_t remaining_size = l->size - decompressed.input_bytes_used;
        l->lines.emplace_back("  // Extra data after compressed data");
        l->lines.emplace_back(format_and_indent_data(text_r.pgetv(compressed_end_offset, remaining_size), remaining_size, compressed_end_offset));
      }
    }
  };
  auto disassemble_label_as_vector4f_list = [&](std::shared_ptr<Label> l) -> void {
    if (reassembly_mode) {
      addf(l, "  // As VectorXYZTF list (0x{:X} bytes)", l->size);
      l->lines.emplace_back("  .data " + phosg::format_data_string(text_r.pgetv(l->offset, l->size), l->size));
    } else {
      phosg::StringReader r = text_r.sub(l->offset, l->size);
      l->lines.emplace_back("  // As VectorXYZTF list");
      while (r.remaining() >= sizeof(VectorXYZTF)) {
        size_t offset = l->offset + r.where();
        const auto& e = r.get<VectorXYZTF>();
        addf(l, "  {:04X}  vector       x={:g}, y={:g}, z={:g}, t={:g}", offset, e.x, e.y, e.z, e.t);
      }
      if (r.remaining() > 0) {
        size_t struct_end_offset = l->offset + r.where();
        size_t remaining_size = r.remaining();
        addf(l, "  // Extra data after structures");
        add(l, format_and_indent_data(r.getv(remaining_size), remaining_size, struct_end_offset));
      }
    }
  };
  auto disassemble_label_as_script = [&](std::shared_ptr<Label> l, bool fail_on_invalid) -> void {
    struct ArgStackValue {
      enum class Type {
        REG,
        REG_PTR,
        LABEL,
        INT,
        CSTRING,
      };
      Type type;
      uint32_t as_int;
      std::string as_string;

      ArgStackValue(Type type, uint32_t value) {
        this->type = type;
        this->as_int = value;
      }
      ArgStackValue(std::string_view value) {
        this->type = Type::CSTRING;
        this->as_string = value;
      }
    };

    const auto& opcodes = opcode_index.by_opcode_for_version(version);
    bool version_has_args = F_HAS_ARGS & v_flag(version);

    auto label_r = text_r.sub(l->offset, l->size);
    std::vector<ArgStackValue> arg_stack_values;
    while (!label_r.eof()) {
      size_t opcode_start_offset = label_r.where();
      std::string dasm_line;
      try {
        uint16_t opcode = label_r.get_u8();
        if ((opcode & 0xFE) == 0xF8) {
          opcode = (opcode << 8) | label_r.get_u8();
        }

        const QuestOpcodeIndex::OpcodeDefinition* def = nullptr;
        try {
          def = opcodes.at(opcode);
        } catch (const std::out_of_range&) {
        }

        auto dasm_label = [&](uint32_t label_id, Arg::DataType type) -> std::string {
          if (label_id >= label_table.size()) {
            if (fail_on_invalid) {
              throw std::runtime_error(std::format("script refers to label{:04X} which is out of range", label_id));
            }
            return std::format("label{:04X} /* warning: label index out of range */", label_id);
          }
          auto& ref_l = label_table.at(label_id);
          if (!ref_l) {
            if (fail_on_invalid) {
              throw std::runtime_error(std::format("script refers to label{:04X} which is not defined", label_id));
            }
            return std::format("label{:04X} /* warning: label is not defined */", label_id);
          }
          ref_l->script_refs.emplace(l->offset + opcode_start_offset);
          if (type != Arg::DataType::NONE) {
            pending_labels.emplace_back(make_pair(ref_l, type));
          }
          return reassembly_mode
              ? std::format("label{:04X}", label_id)
              : std::format("label{:04X} /* {:04X} */", label_id, ref_l->offset);
        };

        if (def == nullptr) {
          if (fail_on_invalid) {
            throw std::runtime_error(std::format("script uses opcode {:04X} which does not exist", opcode));
          }
          dasm_line = std::format(".unknown {:04X}", opcode);
        } else {
          const std::string& op_name = use_qedit_names ? def->names.back() : def->names.front();
          dasm_line = op_name.empty() ? std::format("[{:04X}]", opcode) : op_name;
          if (!version_has_args || !(def->flags & F_ARGS)) {
            dasm_line.resize(std::max<size_t>(dasm_line.size() + 1, 0x20), ' ');
            bool is_first_arg = true;
            for (const auto& arg : def->args) {
              using Type = QuestOpcodeIndex::OpcodeDefinition::Argument::Type;

              std::string dasm_arg;
              switch (arg.type) {
                case Type::LABEL16:
                case Type::LABEL32: {
                  uint32_t label_id = (arg.type == Type::LABEL32) ? label_r.get_u32l() : label_r.get_u16l();
                  if (def->flags & F_PUSH_ARG) {
                    arg_stack_values.emplace_back(ArgStackValue::Type::LABEL, label_id);
                  }
                  dasm_arg = dasm_label(label_id, arg.data_type);
                  break;
                }
                case Type::LABEL16_SET: {
                  if (def->flags & F_PUSH_ARG) {
                    throw std::logic_error("LABEL16_SET cannot be pushed to arg list");
                  }
                  uint8_t num_functions = label_r.get_u8();
                  for (size_t z = 0; z < num_functions; z++) {
                    dasm_arg += (dasm_arg.empty() ? "[" : ", ");
                    dasm_arg += dasm_label(label_r.get_u16l(), arg.data_type);
                  }
                  if (dasm_arg.empty()) {
                    dasm_arg = "[]";
                  } else {
                    dasm_arg += "]";
                  }
                  break;
                }
                case Type::R_REG:
                case Type::W_REG:
                case Type::RW_REG:
                case Type::R_REG32:
                case Type::W_REG32:
                case Type::RW_REG32: {
                  uint32_t reg = arg.is_reg32_type() ? label_r.get_u32l() : label_r.get_u8();
                  if (def->flags & F_PUSH_ARG) {
                    arg_stack_values.emplace_back((def->opcode == 0x004C) ? ArgStackValue::Type::REG_PTR : ArgStackValue::Type::REG, reg);
                  }
                  if (reg > 0xFF) {
                    dasm_arg = std::format("r{} /* warning: register number out of range */", reg);
                  } else {
                    dasm_arg = std::format("r{}", reg);
                  }
                  break;
                }
                case Type::R_REG_SET: {
                  if (def->flags & F_PUSH_ARG) {
                    throw std::logic_error("REG_SET cannot be pushed to arg list");
                  }
                  uint8_t num_regs = label_r.get_u8();
                  for (size_t z = 0; z < num_regs; z++) {
                    dasm_arg += std::format("{}r{}", (dasm_arg.empty() ? "[" : ", "), label_r.get_u8());
                  }
                  if (dasm_arg.empty()) {
                    dasm_arg = "[]";
                  } else {
                    dasm_arg += "]";
                  }
                  break;
                }
                case Type::REG_SET_FIXED:
                case Type::REG32_SET_FIXED:
                case Type::R_REG_TUPLE_FIXED:
                case Type::R_REG32_TUPLE_FIXED:
                case Type::W_REG_TUPLE_FIXED:
                case Type::W_REG32_TUPLE_FIXED: {
                  if (def->flags & F_PUSH_ARG) {
                    throw std::logic_error("Fixed-size reg sets/tuples cannot be pushed to arg list");
                  }
                  uint32_t first_reg = arg.is_reg32_type() ? label_r.get_u32l() : label_r.get_u8();
                  dasm_arg = std::format(
                      "r{}-r{}", first_reg, static_cast<uint8_t>(first_reg + arg.effective_reg_count() - 1));
                  break;
                }
                case Type::I8: {
                  uint8_t v = label_r.get_u8();
                  if (def->flags & F_PUSH_ARG) {
                    arg_stack_values.emplace_back(ArgStackValue::Type::INT, v);
                  }
                  dasm_arg = std::format("0x{:02X}", v);
                  break;
                }
                case Type::I16: {
                  uint16_t v = label_r.get_u16l();
                  if (def->flags & F_PUSH_ARG) {
                    arg_stack_values.emplace_back(ArgStackValue::Type::INT, v);
                  }
                  dasm_arg = std::format("0x{:04X}", v);
                  break;
                }
                case Type::I32: {
                  uint32_t v = label_r.get_u32l();
                  if (def->flags & F_PUSH_ARG) {
                    arg_stack_values.emplace_back(ArgStackValue::Type::INT, v);
                  }
                  dasm_arg = std::format("0x{:08X}", v);
                  break;
                }
                case Type::FLOAT32: {
                  float v = label_r.get_f32l();
                  if (def->flags & F_PUSH_ARG) {
                    arg_stack_values.emplace_back(ArgStackValue::Type::INT, std::bit_cast<uint32_t>(v));
                  }
                  dasm_arg = std::format("{}", v);
                  break;
                }
                case Type::CSTRING:
                  if (uses_utf16(version)) {
                    phosg::StringWriter w;
                    for (uint16_t ch = label_r.get_u16l(); ch; ch = label_r.get_u16l()) {
                      w.put_u16l(ch);
                    }
                    if (def->flags & F_PUSH_ARG) {
                      arg_stack_values.emplace_back(tt_utf16_to_utf8(w.str()));
                    }
                    dasm_arg = escape_string(w.str(), TextEncoding::UTF16);
                  } else {
                    std::string_view s = label_r.get_cstr();
                    if (def->flags & F_PUSH_ARG) {
                      arg_stack_values.emplace_back((language == Language::JAPANESE)
                              ? tt_sega_sjis_to_utf8(s)
                              : tt_8859_to_utf8(s));
                    }
                    dasm_arg = escape_string(s, encoding_for_language(language));
                  }
                  break;
                default:
                  throw std::logic_error("invalid argument type");
              }
              if (!is_first_arg) {
                dasm_line += ", ";
              } else {
                is_first_arg = false;
              }
              dasm_line += dasm_arg;
            }
          } else { // (def->flags & F_ARGS)
            dasm_line.resize(std::max<size_t>(0x20, dasm_line.size() + 1), ' ');
            dasm_line += "... ";

            // Can't match if there aren't enough args
            if (def->args.size() > arg_stack_values.size()) {
              if (fail_on_invalid) {
                throw std::runtime_error("received insufficient arguments for F_ARGS-type opcode");
              }
              dasm_line += std::format("/* matching error: expected {} arguments, received {} arguments */",
                  def->args.size(), arg_stack_values.size());
            } else {
              // CAN match if there are too many args, but show a warning
              if (def->args.size() < arg_stack_values.size() && !reassembly_mode) {
                dasm_line += std::format("/* warning: expected {} arguments, received {} arguments */ ",
                    def->args.size(), arg_stack_values.size());
              }

              bool is_first_arg = true;
              for (size_t z = 0; z < def->args.size(); z++) {
                const auto& arg_def = def->args[z];
                const auto& arg_value = arg_stack_values[z];

                std::string dasm_arg;
                switch (arg_def.type) {
                  case Arg::Type::LABEL16:
                  case Arg::Type::LABEL32:
                    switch (arg_value.type) {
                      case ArgStackValue::Type::REG:
                        dasm_arg = std::format("r{} /* warning: cannot determine label data type */", arg_value.as_int);
                        break;
                      case ArgStackValue::Type::LABEL:
                      case ArgStackValue::Type::INT:
                        dasm_arg = dasm_label(arg_value.as_int, arg_def.data_type);
                        break;
                      default:
                        if (fail_on_invalid) {
                          throw std::runtime_error("incorrect argument data type (expected REG, LABEL, or INT for LABEL16/LABEL32)");
                        }
                        dasm_arg = "/* invalid-type */";
                    }
                    break;
                  case Arg::Type::R_REG:
                  case Arg::Type::W_REG:
                  case Arg::Type::RW_REG:
                  case Arg::Type::R_REG32:
                  case Arg::Type::W_REG32:
                  case Arg::Type::RW_REG32:
                    switch (arg_value.type) {
                      case ArgStackValue::Type::REG:
                        dasm_arg = std::format("regs[r{}]", arg_value.as_int);
                        break;
                      case ArgStackValue::Type::INT:
                        dasm_arg = std::format("r{}", arg_value.as_int);
                        break;
                      default:
                        if (fail_on_invalid) {
                          throw std::runtime_error("incorrect argument data type (expected REG or INT for [RW]_REG(32)?)");
                        }
                        dasm_arg = "/* invalid-type */";
                    }
                    break;
                  case Arg::Type::REG_SET_FIXED:
                  case Arg::Type::REG32_SET_FIXED:
                  case Arg::Type::R_REG_TUPLE_FIXED:
                  case Arg::Type::R_REG32_TUPLE_FIXED:
                  case Arg::Type::W_REG_TUPLE_FIXED:
                  case Arg::Type::W_REG32_TUPLE_FIXED: {
                    switch (arg_value.type) {
                      case ArgStackValue::Type::REG:
                        dasm_arg = std::format("regs[r{}]-regs[r{}+{}]",
                            arg_value.as_int, arg_value.as_int, arg_def.effective_reg_count() - 1);
                        break;
                      case ArgStackValue::Type::INT:
                        dasm_arg = std::format("r{}-r{}",
                            arg_value.as_int, static_cast<uint8_t>(arg_value.as_int + arg_def.effective_reg_count() - 1));
                        break;
                      default:
                        if (fail_on_invalid) {
                          throw std::runtime_error("incorrect argument data type (expected REG or INT for [RW]_REG(32)?_SET_FIXED)");
                        }
                        dasm_arg = "/* invalid-type */";
                    }
                    break;
                  }
                  case Arg::Type::I8:
                  case Arg::Type::I16:
                  case Arg::Type::I32:
                    switch (arg_value.type) {
                      case ArgStackValue::Type::REG:
                        dasm_arg = std::format("r{}", arg_value.as_int);
                        break;
                      case ArgStackValue::Type::REG_PTR:
                        dasm_arg = std::format("&r{}", arg_value.as_int);
                        break;
                      case ArgStackValue::Type::INT:
                        dasm_arg = std::format("0x{:X} /* {} */", arg_value.as_int, arg_value.as_int);
                        break;
                      default:
                        if (fail_on_invalid) {
                          throw std::runtime_error("incorrect argument data type (expected REG, REG_PTR, or INT for I8/I16/I32)");
                        }
                        dasm_arg = "/* invalid-type */";
                    }
                    break;
                  case Arg::Type::FLOAT32:
                    switch (arg_value.type) {
                      case ArgStackValue::Type::REG:
                        dasm_arg = std::format("f{}", arg_value.as_int);
                        break;
                      case ArgStackValue::Type::INT:
                        dasm_arg = std::format("{:g}", std::bit_cast<float>(arg_value.as_int));
                        break;
                      default:
                        if (fail_on_invalid) {
                          throw std::runtime_error("incorrect argument data type (expected REG or INT for FLOAT32)");
                        }
                        dasm_arg = "/* invalid-type */";
                    }
                    break;
                  case Arg::Type::CSTRING:
                    if (arg_value.type == ArgStackValue::Type::CSTRING) {
                      dasm_arg = escape_string(arg_value.as_string);
                    } else {
                      if (fail_on_invalid) {
                        throw std::runtime_error("incorrect argument data type (expected CSTRING)");
                      }
                      dasm_arg = "/* invalid-type */";
                    }
                    break;
                  case Arg::Type::LABEL16_SET:
                  case Arg::Type::R_REG_SET:
                  default:
                    throw std::logic_error("set-type arg found on arg list");
                }

                if (!is_first_arg) {
                  dasm_line += ", ";
                } else {
                  is_first_arg = false;
                }
                dasm_line += dasm_arg;
              }
            }
          }

          if (def->flags & (F_ARGS | F_CLEAR_ARGS)) {
            arg_stack_values.clear();
          }
        }
      } catch (const std::exception& e) {
        if (fail_on_invalid) {
          throw;
        }
        dasm_line = std::format(".failed ({})", e.what());
      }
      phosg::strip_trailing_whitespace(dasm_line);

      std::string line_text;
      if (reassembly_mode) {
        line_text = std::format("  {}", dasm_line);
      } else {
        size_t opcode_size = label_r.where() - opcode_start_offset;
        std::string hex_data = phosg::format_data_string(
            label_r.preadx(opcode_start_offset, opcode_size), phosg::FormatDataStringFlags::HEX_ONLY);
        if (hex_data.size() > 14) {
          hex_data.resize(12);
          hex_data += "...";
        }
        hex_data.resize(16, ' ');
        line_text = std::format("  {:04X}  {}  {}", l->offset + opcode_start_offset, hex_data, dasm_line);
      }
      l->lines.emplace_back(std::move(line_text));
    }
  };

  // In "parallel", iterate through all labels and process the queue of un-disassembled labels. The queue takes
  // priority, since we know the intended data types of those labels. When the queue is empty, we resume sweeping the
  // label table to disassemble any labels whose types we don't know, either as SCRIPT or DATA. If an unknown label
  // successfully disassembles as SCRIPT, it may enqueue more labels, so we'll switch back to processing the queue. We
  // only need to sweep for unknown labels once, since a label's type never becomes unknown once it's known.
  auto unknown_label_it = offset_to_label.begin();
  while (!pending_labels.empty() || (unknown_label_it != offset_to_label.end())) {
    if (!pending_labels.empty()) {
      auto [l, type] = pending_labels.front();
      pending_labels.pop_front();

      // Only disassemble if the data type has changed, and enforce a priority order for changing data types. The order
      // is NONE < DATA < SCRIPT < (CSTRING and all struct types)
      bool should_disassemble = false;
      switch (type) {
        case Arg::DataType::NONE:
          throw std::logic_error("Cannot disassemble label with no data type");
        case Arg::DataType::FLOAT:
          throw std::logic_error("FLOAT data type is not valid for labels");
        case Arg::DataType::DATA:
          should_disassemble = (l->type == Arg::DataType::NONE);
          break;
        case Arg::DataType::SCRIPT:
          should_disassemble = (l->type == Arg::DataType::NONE) || (l->type == Arg::DataType::DATA);
          break;
        case Arg::DataType::CSTRING:
        case Arg::DataType::PLAYER_STATS:
        case Arg::DataType::PLAYER_VISUAL_CONFIG:
        case Arg::DataType::RESIST_DATA:
        case Arg::DataType::ATTACK_DATA:
        case Arg::DataType::MOVEMENT_DATA:
        case Arg::DataType::IMAGE_DATA:
        case Arg::DataType::VECTOR4F_LIST:
          should_disassemble = (l->type == Arg::DataType::NONE) || (l->type == Arg::DataType::DATA) || (l->type == Arg::DataType::SCRIPT);
          break;
      }
      if (!should_disassemble) {
        continue;
      }

      l->type = type;
      l->lines.clear();
      switch (type) {
        case Arg::DataType::NONE:
          throw std::logic_error("Cannot disassemble label with no data type");
        case Arg::DataType::FLOAT:
          throw std::logic_error("FLOAT data type is not valid for labels");
        case Arg::DataType::DATA:
          disassemble_label_as_data(l);
          break;
        case Arg::DataType::CSTRING:
          disassemble_label_as_cstring(l);
          break;
        case Arg::DataType::PLAYER_STATS:
          disassemble_label_as_player_stats(l);
          break;
        case Arg::DataType::PLAYER_VISUAL_CONFIG:
          disassemble_label_as_player_visual_config(l);
          break;
        case Arg::DataType::RESIST_DATA:
          disassemble_label_as_resist_data(l);
          break;
        case Arg::DataType::ATTACK_DATA:
          disassemble_label_as_attack_data(l);
          break;
        case Arg::DataType::MOVEMENT_DATA:
          disassemble_label_as_movement_data(l);
          break;
        case Arg::DataType::IMAGE_DATA:
          disassemble_label_as_image_data(l);
          break;
        case Arg::DataType::VECTOR4F_LIST:
          disassemble_label_as_vector4f_list(l);
          break;
        case Arg::DataType::SCRIPT:
          try {
            disassemble_label_as_script(l, reassembly_mode);
          } catch (const std::exception& e) {
            l->lines.clear();
            l->lines.emplace_back(std::format("  // Warning: label is code, but disassembly failed ({})", e.what()));
            disassemble_label_as_data(l);
          }
          break;
      }

    } else { // unknown_label_it != offset_to_label.end()
      auto [_, l] = *unknown_label_it;
      if (l->type == Arg::DataType::NONE) {
        l->lines.clear();
        try {
          disassemble_label_as_script(l, true);
        } catch (const std::exception& e) {
          l->lines.clear();
          l->lines.emplace_back(std::format("  // Label type is not known; could not disassemble as code ({})", e.what()));
          disassemble_label_as_data(l);
        }
      }
      unknown_label_it++;
    }
  }

  // Phase 5: Generate disassembly for all the label sections

  for (const auto& [_, l] : offset_to_label) {
    // Don't include __before__ in reassembly mode
    if (reassembly_mode && (l->label_nums.empty())) {
      continue;
    }

    if (l->label_nums.empty()) {
      lines.emplace_back("__before__:");
    } else {
      for (uint32_t label_num : l->label_nums) {
        if (label_num == 0) {
          lines.emplace_back("start:");
        } else if (reassembly_mode) {
          lines.emplace_back(std::format("label{:04X}@0x{:04X}:", label_num, label_num));
        } else {
          lines.emplace_back(std::format("label{:04X}:", label_num));
        }
      }
    }

    if (!reassembly_mode) {
      // The reassembly-mode script doesn't have offsets, so these reference comments are only useful when it's off
      if (l->script_refs.size() == 1) {
        lines.emplace_back(std::format("  // Referenced by instruction at {:04X}", *l->script_refs.begin()));
      } else if (!l->script_refs.empty()) {
        std::vector<std::string> tokens;
        tokens.reserve(l->script_refs.size());
        for (size_t ref_offset : l->script_refs) {
          tokens.emplace_back(std::format("{:04X}", ref_offset));
        }
        lines.emplace_back("  // Referenced by instructions at " + phosg::join(tokens, ", "));
      }
    }

    for (const auto& obj_ref : l->object_refs) {
      lines.emplace_back(std::format("  // Referenced by map object KS-{:02X}-{:03X} {}",
          obj_ref.floor, obj_ref.set_index, obj_ref.obj_set->str()));
    }
    for (const auto& ene_ref : l->enemy_refs) {
      lines.emplace_back(std::format("  // Referenced by map enemy ES-{:02X}-{:03X} {}",
          ene_ref.floor, ene_ref.set_index, ene_ref.ene_set->str()));
    }

    for (auto& line : l->lines) {
      lines.emplace_back(std::move(line));
    }
    lines.emplace_back();
  }

  // Phase 6: Produce any extra (unused!) data if present
  if (extra_r.size() > 0) {
    if (reassembly_mode) {
      lines.emplace_back(std::format(
          "// Warning: 0x{:X} bytes of extra data after quest contents; ignoring it", extra_r.size()));
    } else {
      lines.emplace_back("// Warning: Extra data after quest contents");
      lines.emplace_back(format_and_indent_data(extra_r.getv(extra_r.size()), extra_r.size(), vmeta.total_size));
    }
    lines.emplace_back();
  }

  return phosg::join(lines, "\n");
}

Episode episode_for_quest_episode_number(uint8_t episode_number) {
  switch (episode_number) {
    case 0x00:
    case 0xFF:
      return Episode::EP1;
    case 0x01:
      return Episode::EP2;
    case 0x02:
      return Episode::EP4;
    default:
      throw std::runtime_error(std::format("invalid episode number {:02X}", episode_number));
  }
}

struct RegisterAssigner {
  struct Register {
    std::string name;
    int16_t number = -1; // -1 = unassigned (any number)
    std::shared_ptr<Register> prev;
    std::shared_ptr<Register> next;
    std::unordered_set<size_t> offsets;

    std::string str() const {
      return std::format("Register(name=\"{}\", number={})", this->name, this->number);
    }
  };

  ~RegisterAssigner() {
    for (auto& it : this->named_regs) {
      it.second->prev.reset();
      it.second->next.reset();
    }
    for (auto& reg : this->numbered_regs) {
      if (reg) {
        reg->prev.reset();
        reg->next.reset();
      }
    }
  }

  RegisterAssigner() {
    // Map registers that have hardcoded behaviors so we don't assign named registers to them
    static const std::map<std::string, uint8_t> special_regs{
        // Registers used by va_start and va_end
        {"va_arg1", 1}, {"va_arg2", 2}, {"va_arg3", 3}, {"va_arg4", 4}, {"va_arg5", 5}, {"va_arg6", 6}, {"va_arg7", 7},
        // Registers that control item visibility on the Quest Board
        {"quest_board_item1", 74}, {"quest_board_item2", 75}, {"quest_board_item3", 76}, {"quest_board_item4", 77},
        {"quest_board_item5", 78}, {"quest_board_item6", 79}, {"quest_board_item7", 80},
        // Registers used by the Hunter's Guild counter
        {"quest_failed", 253}, {"quest_succeeded", 255}};

    for (const auto& [name, reg_num] : special_regs) {
      this->get_or_create(name, reg_num);
    }
  }

  std::shared_ptr<Register> get_or_create(const std::string& name, int16_t number) {
    if ((number < -1) || (number >= 0x100)) {
      throw std::runtime_error("invalid register number");
    }

    std::shared_ptr<Register> reg;
    if (!name.empty()) {
      try {
        reg = this->named_regs.at(name);
      } catch (const std::out_of_range&) {
      }
    }
    if (!reg && number >= 0) {
      reg = this->numbered_regs.at(number);
    }

    if (!reg) {
      reg = std::make_shared<Register>();
    }

    if (number >= 0) {
      if (reg->number < 0) {
        reg->number = number;
        auto& numbered_reg = this->numbered_regs.at(reg->number);
        if (numbered_reg) {
          throw std::runtime_error(reg->str() + " cannot be assigned due to conflict with " + numbered_reg->str());
        }
        this->numbered_regs.at(reg->number) = reg;
      } else if (reg->number != number) {
        throw std::runtime_error(std::format("register {} is assigned multiple numbers", reg->name));
      }
    }

    if (!name.empty()) {
      if (reg->name.empty()) {
        reg->name = name;
        if (!this->named_regs.emplace(reg->name, reg).second) {
          throw std::runtime_error(std::format("name {} is already assigned to a different register", reg->name));
        }
      } else if (reg->name != name) {
        throw std::runtime_error(std::format("register {} is assigned multiple names", reg->number));
      }
    }

    return reg;
  }

  void assign_number(std::shared_ptr<Register> reg, uint8_t number) {
    if (reg->number < 0) {
      reg->number = number;
      if (this->numbered_regs.at(reg->number)) {
        throw std::logic_error(std::format("register number {} assigned multiple times", reg->number));
      }
      this->numbered_regs.at(reg->number) = reg;
    } else if (reg->number != static_cast<int16_t>(number)) {
      throw std::runtime_error(std::format("assigning different register number {} over existing register number {}", number, reg->number));
    }
  }

  void constrain(std::shared_ptr<Register> first_reg, std::shared_ptr<Register> second_reg) {
    if (!first_reg->next) {
      first_reg->next = second_reg;
    } else if (first_reg->next != second_reg) {
      throw std::runtime_error(std::format("register {} must come after {}, but is already constrained to another register", second_reg->name, first_reg->name));
    }
    if (!second_reg->prev) {
      second_reg->prev = first_reg;
    } else if (second_reg->prev != first_reg) {
      throw std::runtime_error(std::format("register {} must come before {}, but is already constrained to another register", first_reg->name, second_reg->name));
    }
    if ((first_reg->number >= 0) && (second_reg->number >= 0) && (first_reg->number != ((second_reg->number - 1) & 0xFF))) {
      throw std::runtime_error(std::format("register {} must come before {}, but both registers already have non-consecutive numbers", first_reg->name, second_reg->name));
    }
  }

  void assign_all() {
    // TODO: Technically, we should assign the biggest blocks first to minimize fragmentation. I am lazy and haven't
    // implemented this yet.
    std::vector<std::shared_ptr<Register>> unassigned;
    for (auto it : this->named_regs) {
      if (it.second->number < 0) {
        unassigned.emplace_back(it.second);
      }
    }

    for (auto reg : unassigned) {
      // If this register is already assigned, skip it
      if (reg->number >= 0) {
        continue;
      }

      // If any next register is assigned, assign this register
      size_t next_delta = 1;
      for (auto next_reg = reg->next; next_reg; next_reg = next_reg->next, next_delta++) {
        if (next_reg->number >= 0) {
          this->assign_number(reg, (next_reg->number - next_delta) & 0xFF);
          break;
        }
      }
      if (reg->number >= 0) {
        continue;
      }

      // If any prev register is assigned, assign this register
      size_t prev_delta = 1;
      for (auto prev_reg = reg->prev; prev_reg; prev_reg = prev_reg->prev, prev_delta++) {
        if (prev_reg->number >= 0) {
          this->assign_number(reg, (prev_reg->number + prev_delta) & 0xFF);
          break;
        }
      }
      if (reg->number >= 0) {
        continue;
      }

      // No prev or next register is assigned; find an interval in the register number space that fits this block of
      // registers. The total number of register numbers needed is (prev_delta - 1) + (next_delta - 1) + 1.
      size_t num_regs = prev_delta + next_delta - 1;
      this->assign_number(reg, (this->find_register_number_space(num_regs) + (prev_delta - 1)) & 0xFF);

      // We don't need to assign the prev and next registers; they should also be in the unassigned set and will be
      // assigned by the above logic
    }

    // At this point, all registers should be assigned
    for (const auto& it : this->named_regs) {
      if (it.second->number < 0) {
        throw std::logic_error(std::format("register {} was not assigned", it.second->name));
      }
    }
    for (size_t z = 0; z < 0x100; z++) {
      auto reg = this->numbered_regs[z];
      if (reg && (reg->number != static_cast<int16_t>(z))) {
        throw std::logic_error(std::format("register {} has incorrect number {}", z, reg->number));
      }
    }
  }

  uint8_t find_register_number_space(size_t num_regs) const {
    for (size_t candidate = 0; candidate < 0x100; candidate++) {
      size_t z;
      for (z = 0; z < num_regs; z++) {
        if (this->numbered_regs[candidate + z]) {
          break;
        }
      }
      if (z == num_regs) {
        return candidate;
      }
    }
    throw std::runtime_error("not enough space to assign registers");
  }

  std::map<std::string, std::shared_ptr<Register>> named_regs;
  std::array<std::shared_ptr<Register>, 0x100> numbered_regs;
};

AssembledQuestScript assemble_quest_script(
    const QuestOpcodeIndex& opcode_index,
    std::string_view text,
    const std::vector<std::string>& script_include_directories,
    const std::vector<std::string>& native_include_directories,
    bool strict) {

  struct Line {
    std::string filename; // Empty if this is the main file
    size_t number; // 1-based (there is no line 0)
    std::string text;
    ssize_t parent_index; // -1 if it's from the root file
  };

  auto wrap_exceptions_with_line_ref = [](const Line& line, auto fn) -> void {
    try {
      fn();
    } catch (const std::exception& e) {
      if (line.filename.empty()) {
        throw std::runtime_error(std::format("(__main__:{}) {}", line.number, e.what()));
      } else {
        throw std::runtime_error(std::format("({}:{}) {}", line.filename, line.number, e.what()));
      }
    }
  };

  std::vector<Line> lines;
  auto include_file = [&](std::string_view filename, std::string_view orig_text, ssize_t parent_index) {
    // Inserts the new lines after the parent line and preprocesses them. The parent line is not modified or deleted.
    std::string text{orig_text};
    phosg::strip_comments_inplace(text);

    std::vector<Line> new_lines;
    auto text_lines = phosg::split(text, '\n');
    for (size_t z = 0; z < text_lines.size(); z++) {
      auto& line = new_lines.emplace_back();
      line.filename = filename;
      line.number = z + 1;
      line.text = std::move(text_lines[z]);
      line.parent_index = parent_index;
      phosg::strip_trailing_whitespace(line.text);
      phosg::strip_leading_whitespace(line.text);
    }

    if (parent_index < 0) { // Root file
      lines = std::move(new_lines);
    } else {
      lines.insert(
          lines.begin() + (parent_index + 1),
          std::make_move_iterator(new_lines.begin()),
          std::make_move_iterator(new_lines.end()));
    }
  };
  include_file("", text, -1);

  // Process all includes
  for (size_t z = 0; z < lines.size(); z++) {
    if (lines[z].text.starts_with(".include ")) {
      std::string filename = lines[z].text.substr(9);
      phosg::strip_leading_whitespace(filename);

      // Make sure there's not a cycle
      std::unordered_set<std::string> seen_filenames;
      for (ssize_t index = lines[z].parent_index; index >= 0; index = lines[index].parent_index) {
        if (!seen_filenames.emplace(lines.at(index).filename).second) {
          throw std::runtime_error(std::format("detected cycle while including {}", filename));
        }
      }

      bool found = false;
      for (const auto& include_dir : script_include_directories) {
        std::string include_path = include_dir + "/" + filename;
        if (std::filesystem::is_regular_file(include_path)) {
          found = true;
          include_file(filename, phosg::load_file(include_path), z);
          break;
        }
      }
      if (!found) {
        throw std::runtime_error(std::format("included file {} not found in any include directory", filename));
      }

      // We leave the .include line there; it will be ignored in the logic below
    }
  }

  // Collect metadata directives

  static const std::unordered_set<std::string> metadata_directive_names{
      ".include", ".version", ".name", ".short_desc", ".long_desc", ".allow_create_item", ".solo_unlock_flag",
      ".quest_num", ".language", ".download_type", ".episode", ".max_players", ".joinable", ".header_unknown_a1",
      ".header_unknown_a2", ".header_unknown_a4", ".header_unknown_a5"};

  AssembledQuestScript ret;
  for (const auto& line : lines) {
    if (line.text.empty()) {
      continue;
    }
    wrap_exceptions_with_line_ref(line, [&]() -> void {
      if (line.text[0] == '.') {
        if (line.text.starts_with(".include ")) {
          // Nothing to do (see above)
        } else if (line.text.starts_with(".version ")) {
          std::string name = line.text.substr(9);
          phosg::strip_leading_whitespace(name);
          ret.vmeta.version = phosg::enum_for_name<Version>(name);
          if ((ret.gmeta.episode == Episode::NONE) &&
              is_v1_or_v2(ret.vmeta.version) && (ret.vmeta.version != Version::GC_NTE)) {
            ret.gmeta.episode = Episode::EP1;
          }
        } else if (line.text.starts_with(".name ")) {
          ret.vmeta.name = phosg::parse_data_string(line.text.substr(6));
        } else if (line.text.starts_with(".short_desc ")) {
          ret.vmeta.short_description = phosg::parse_data_string(line.text.substr(12));
        } else if (line.text.starts_with(".long_desc ")) {
          ret.vmeta.long_description = phosg::parse_data_string(line.text.substr(11));
        } else if (line.text.starts_with(".allow_create_item ")) {
          if (ret.gmeta.create_item_mask_entries.size() >= 0x40) {
            throw std::runtime_error("too many .allow_create_item directives; at most 64 are allowed");
          }
          ret.gmeta.create_item_mask_entries.emplace_back(line.text.substr(19));
        } else if (line.text.starts_with(".solo_unlock_flag ")) {
          if (ret.gmeta.solo_unlock_flags.size() >= 8) {
            throw std::runtime_error("too many .solo_unlock_flag directives; at most 8 are allowed");
          }
          ret.gmeta.solo_unlock_flags.emplace_back(stoul(line.text.substr(18), nullptr, 0));
        } else if (line.text.starts_with(".quest_num ")) {
          ret.gmeta.quest_number = stoul(line.text.substr(11), nullptr, 0);
        } else if (line.text.starts_with(".language ")) {
          auto code = line.text.substr(10);
          if (code.size() != 1) {
            throw std::runtime_error(".language directive argument is invalid");
          }
          ret.vmeta.language = language_for_char(code[0]);
        } else if (line.text.starts_with(".download_type ")) {
          ret.gmeta.download_type = stoul(line.text.substr(15), nullptr, 0);
        } else if (line.text.starts_with(".episode ")) {
          ret.gmeta.episode = phosg::enum_for_name<Episode>(line.text.substr(9));
        } else if (line.text.starts_with(".max_players ")) {
          ret.gmeta.max_players = stoul(line.text.substr(12), nullptr, 0);
        } else if (line.text.starts_with(".joinable")) {
          ret.gmeta.joinable = true;
        } else if (line.text.starts_with(".header_unknown_a1 ")) {
          ret.vmeta.header_unknown_a1 = stoul(line.text.substr(19), nullptr, 0);
        } else if (line.text.starts_with(".header_unknown_a2 ")) {
          ret.vmeta.header_unknown_a2 = stoul(line.text.substr(19), nullptr, 0);
        } else if (line.text.starts_with(".header_unknown_a4 ")) {
          ret.vmeta.header_unknown_a4 = stoul(line.text.substr(19), nullptr, 0);
        } else if (line.text.starts_with(".header_unknown_a5 ")) {
          ret.vmeta.header_unknown_a5 = stoul(line.text.substr(19), nullptr, 0);
        }
      }
    });
  }
  if ((ret.vmeta.version == Version::PC_PATCH) ||
      (ret.vmeta.version == Version::BB_PATCH) ||
      (ret.vmeta.version == Version::UNKNOWN)) {
    throw std::runtime_error(".version directive is missing or invalid");
  }
  if (ret.gmeta.quest_number < 0) {
    throw std::runtime_error(".quest_num directive is missing or invalid");
  }
  if (ret.vmeta.name.empty()) {
    throw std::runtime_error(".name directive is missing or invalid");
  }

  // Find all label names
  struct Label {
    std::string name;
    ssize_t index = -1;
    ssize_t offset = -1;
  };
  std::map<std::string, std::shared_ptr<Label>> labels_by_name;
  std::map<ssize_t, std::shared_ptr<Label>> labels_by_index;
  for (const auto& line : lines) {
    wrap_exceptions_with_line_ref(line, [&]() -> void {
      if (line.text.ends_with(":")) {
        auto label = std::make_shared<Label>();
        label->name = line.text.substr(0, line.text.size() - 1);
        size_t at_offset = label->name.find('@');
        if (at_offset != std::string::npos) {
          try {
            label->index = stoul(label->name.substr(at_offset + 1), nullptr, 0);
          } catch (const std::exception& e) {
            throw std::runtime_error(std::format("invalid index in label ({})", e.what()));
          }
          label->name.resize(at_offset);
          if (label->name == "start" && label->index != 0) {
            throw std::runtime_error("start label cannot have a nonzero label ID");
          }
        } else if (label->name == "start") {
          label->index = 0;
        }
        if (!labels_by_name.emplace(label->name, label).second) {
          throw std::runtime_error("duplicate label name: " + label->name);
        }
        if (label->index >= 0) {
          auto index_emplace_ret = labels_by_index.emplace(label->index, label);
          if (label->index >= 0 && !index_emplace_ret.second) {
            throw std::runtime_error(std::format(
                "duplicate label index: {} (0x{:X}) from {} and {}",
                label->index, label->index, label->name, index_emplace_ret.first->second->name));
          }
        }
      }
    });
  }
  if (!labels_by_name.count("start")) {
    throw std::runtime_error("start label is not defined");
  }

  // Assign indexes to labels without explicit indexes
  {
    size_t next_index = 0;
    for (auto& it : labels_by_name) {
      if (it.second->index >= 0) {
        continue;
      }
      while (labels_by_index.count(next_index)) {
        next_index++;
      }
      it.second->index = next_index++;
      labels_by_index.emplace(it.second->index, it.second);
    }
  }

  // Prepare to collect named registers
  RegisterAssigner reg_assigner;
  auto parse_reg = [&reg_assigner](const std::string& arg, bool allow_unnumbered = true) -> std::shared_ptr<RegisterAssigner::Register> {
    if (arg.size() < 2) {
      throw std::runtime_error("register argument is too short");
    }
    if ((arg[0] != 'r') && (arg[0] != 'f')) {
      throw std::runtime_error("a register is required");
    }
    std::string name;
    ssize_t number = -1;
    if (arg[1] == ':') {
      auto tokens = phosg::split(arg.substr(2), '@');
      if (tokens.size() == 1) {
        name = std::move(tokens[0]);
      } else if (tokens.size() == 2) {
        name = std::move(tokens[0]);
        number = stoull(tokens[1], nullptr, 0);
      } else {
        throw std::runtime_error("invalid register specification");
      }
    } else {
      number = stoull(arg.substr(1), nullptr, 0);
    }
    if (!allow_unnumbered && (number < 0)) {
      throw std::runtime_error("a numbered register is required");
    }
    if (number > 0xFF) {
      throw std::runtime_error("invalid register number");
    }
    return reg_assigner.get_or_create(name, number);
  };
  auto parse_reg_set_fixed = [&reg_assigner, &parse_reg](std::string_view name, size_t expected_count) -> std::vector<std::shared_ptr<RegisterAssigner::Register>> {
    if (expected_count == 0) {
      throw std::logic_error("REG_SET_FIXED argument expects no registers");
    }
    if (name.empty()) {
      throw std::runtime_error("no register specified for REG_SET_FIXED argument");
    }
    std::vector<std::shared_ptr<RegisterAssigner::Register>> regs;
    if ((name[0] == '(') && (name.back() == ')')) {
      auto tokens = phosg::split(name.substr(1, name.size() - 2), ',');
      if (tokens.size() != expected_count) {
        throw std::runtime_error("incorrect number of registers in REG_SET_FIXED");
      }
      for (auto& token : tokens) {
        phosg::strip_trailing_whitespace(token);
        phosg::strip_leading_whitespace(token);
        regs.emplace_back(parse_reg(token));
        if (regs.size() > 1) {
          reg_assigner.constrain(regs.at(regs.size() - 2), regs.back());
        }
      }
    } else {
      auto tokens = phosg::split(name, '-');
      if (tokens.size() == 1) {
        regs.emplace_back(parse_reg(tokens[0], false));
        while (regs.size() < expected_count) {
          regs.emplace_back(parse_reg("", (regs.back()->number + 1) & 0xFF));
          reg_assigner.constrain(regs.at(regs.size() - 2), regs.back());
        }
      } else if (tokens.size() == 2) {
        regs.emplace_back(parse_reg(tokens[0], false));
        while (regs.size() < expected_count - 1) {
          regs.emplace_back(reg_assigner.get_or_create("", (regs.back()->number + 1) & 0xFF));
          reg_assigner.constrain(regs.at(regs.size() - 2), regs.back());
        }
        regs.emplace_back(parse_reg(tokens[1], false));
        if (static_cast<size_t>(regs.back()->number - regs.front()->number + 1) != expected_count) {
          throw std::runtime_error("incorrect number of registers used");
        }
        reg_assigner.constrain(regs.at(regs.size() - 2), regs.back());
      } else {
        throw std::runtime_error("invalid fixed register set syntax");
      }
    }
    if (regs.empty() || regs.size() != expected_count) {
      throw std::logic_error("incorrect register count in REG_SET_FIXED after parsing");
    }
    return regs;
  };

  // Assemble code segment

  auto get_native_include = [&](std::string_view filename) -> std::string {
    for (const auto& include_dir : native_include_directories) {
      std::string path = std::format("{}/{}", include_dir, filename);
      if (std::filesystem::is_regular_file(path)) {
        return phosg::load_file(path);
      }
    }
    throw std::runtime_error(std::format("data not found for native include: ", filename));
  };

  bool version_has_args = F_HAS_ARGS & v_flag(ret.vmeta.version);
  const auto& opcodes = opcode_index.by_name_for_version(ret.vmeta.version);
  phosg::StringWriter code_w;
  std::vector<size_t> bb_map_designate_args_offsets;
  for (const auto& line : lines) {
    wrap_exceptions_with_line_ref(line, [&]() -> void {
      if (line.text.empty()) {
        return;
      }

      if (line.text.ends_with(":")) {
        size_t at_offset = line.text.find('@');
        std::string label_name = line.text.substr(
            0, (at_offset == std::string::npos) ? (line.text.size() - 1) : at_offset);
        labels_by_name.at(label_name)->offset = code_w.size();
        return;
      }

      if (line.text[0] == '.') {
        std::string directive, args;
        size_t space_loc = line.text.find(' ');
        if (space_loc == std::string::npos) {
          directive = line.text;
        } else {
          directive = line.text.substr(0, space_loc);
          args = line.text.substr(space_loc + 1);
          phosg::strip_whitespace(args);
        }

        if ((directive == ".data") || (directive == ".binary")) {
          code_w.write(phosg::parse_data_string(args));
        } else if (directive == ".cstr") {
          std::string data = phosg::parse_data_string(args);
          if (uses_utf16(ret.vmeta.version)) {
            code_w.write(tt_utf8_to_utf16(data));
            code_w.put_u16l(0);
          } else {
            code_w.write((ret.vmeta.language == Language::JAPANESE) ? tt_utf8_to_sega_sjis(data) : tt_utf8_to_8859(data));
            code_w.put_u8(0);
          }
        } else if (directive == ".zero") {
          size_t size = std::stoull(args, nullptr, 0);
          code_w.extend_by(size, 0x00);
        } else if (directive == ".zero_until") {
          size_t size = std::stoull(args, nullptr, 0);
          code_w.extend_to(size, 0x00);
        } else if (directive == ".align") {
          size_t alignment = std::stoull(args, nullptr, 0);
          while (code_w.size() % alignment) {
            code_w.put_u8(0);
          }
        } else if (directive == ".include") {
          // This was already handled in a previous phase
        } else if (directive == ".include_bin ") {
          code_w.write(get_native_include(args));
        } else if (directive == ".include_native") {
          auto tokens = phosg::split(args, ',');
          if (tokens.size() < 1 || tokens.size() > 2) {
            throw std::runtime_error("Invalid .include_native arguments");
          }
          phosg::strip_whitespace(tokens[0]);
          std::string native_text = get_native_include(tokens[0]);
          std::unordered_map<SpecificVersion, std::string> preprocessed_texts;
          const std::string* effective_text = &native_text;
          if (tokens.size() > 1) {
            phosg::strip_whitespace(tokens[1]);
            preprocessed_texts = ClientFunctionIndex::preprocess_function_code(native_text);
            if (auto it = preprocessed_texts.find(specific_version_for_str(tokens[1]));
                it != preprocessed_texts.end()) {
              effective_text = &it->second;
            } else {
              throw std::runtime_error(std::format("Specific version {} not defined in native include", tokens[1]));
            }
          }
          std::string code;
          if (is_ppc(ret.vmeta.version)) {
            code = std::move(ResourceDASM::PPC32Emulator::assemble(*effective_text).code);
          } else if (is_x86(ret.vmeta.version)) {
            code = std::move(ResourceDASM::X86Emulator::assemble(*effective_text).code);
          } else if (is_sh4(ret.vmeta.version)) {
            code = std::move(ResourceDASM::SH4Emulator::assemble(*effective_text).code);
          } else {
            throw std::runtime_error("Unknown architecture");
          }
          code_w.write(code);
        } else if (!metadata_directive_names.count(directive)) { // These were handled in an earlier phase
          throw std::runtime_error("Unknown directive: " + directive);
        }
        return;
      }

      auto line_tokens = phosg::split(line.text, ' ', 1);
      const QuestOpcodeIndex::OpcodeDefinition* opcode_def;
      try {
        opcode_def = opcodes.at(phosg::tolower(line_tokens.at(0)));
      } catch (const std::out_of_range&) {
        throw std::runtime_error(std::format("invalid opcode name: {}", line_tokens.at(0)));
      }

      bool use_args = version_has_args && (opcode_def->flags & F_ARGS);
      if (!use_args) {
        if ((opcode_def->opcode & 0xFF00) == 0x0000) {
          code_w.put_u8(opcode_def->opcode);
        } else {
          code_w.put_u16b(opcode_def->opcode);
        }
      }

      // Collect bb_map_designate offsets during assembly, to generate the necessary server-side header field afterward
      if (opcode_def->opcode == 0xF951) {
        if (bb_map_designate_args_offsets.size() >= 0x10) {
          throw std::runtime_error("bb_map_designate was used too many times; up to 16 uses are allowed");
        }
        bb_map_designate_args_offsets.emplace_back(code_w.size());
      }

      if (opcode_def->args.empty()) {
        if (line_tokens.size() > 1) {
          throw std::runtime_error(std::format("arguments not allowed for {}", opcode_def->names.front()));
        }
        return;
      }

      if (line_tokens.size() < 2) {
        throw std::runtime_error(std::format("arguments required for {}", opcode_def->names.front()));
      }
      phosg::strip_trailing_whitespace(line_tokens[1]);
      phosg::strip_leading_whitespace(line_tokens[1]);

      if (line_tokens[1].starts_with("...")) {
        if (!use_args) {
          throw std::runtime_error("\'...\' can only be used with F_ARGS opcodes");
        }

      } else { // Not "..."
        auto args = phosg::split_context(line_tokens[1], ',');
        if (args.size() != opcode_def->args.size()) {
          throw std::runtime_error("incorrect argument count");
        }

        for (size_t z = 0; z < args.size(); z++) {
          using Type = QuestOpcodeIndex::OpcodeDefinition::Argument::Type;

          std::string& arg = args[z];
          const auto& arg_def = opcode_def->args[z];
          phosg::strip_trailing_whitespace(arg);
          phosg::strip_leading_whitespace(arg);

          try {
            auto add_cstr = [&](std::string_view text, bool bin) -> void {
              switch (ret.vmeta.version) {
                case Version::DC_NTE:
                  code_w.write(bin ? text : tt_utf8_to_sega_sjis(text));
                  code_w.put_u8(0);
                  break;
                case Version::DC_11_2000:
                case Version::DC_V1:
                case Version::DC_V2:
                case Version::GC_NTE:
                case Version::GC_V3:
                case Version::GC_EP3_NTE:
                case Version::GC_EP3:
                case Version::XB_V3:
                  code_w.write(bin ? text : ((ret.vmeta.language == Language::JAPANESE) ? tt_utf8_to_sega_sjis(text) : tt_utf8_to_8859(text)));
                  code_w.put_u8(0);
                  break;
                case Version::PC_NTE:
                case Version::PC_V2:
                case Version::BB_V4:
                  code_w.write(bin ? text : tt_utf8_to_utf16(text));
                  code_w.put_u16(0);
                  break;
                default:
                  throw std::logic_error("invalid game version");
              }
            };

            if (use_args) {
              auto label_it = labels_by_name.find(arg);
              if (arg.empty()) {
                throw std::runtime_error("argument is empty");
              } else if (label_it != labels_by_name.end()) {
                code_w.put_u8(0x4B); // arg_pushw
                code_w.put_u16l(label_it->second->index);
              } else if ((arg[0] == 'r') || (arg[0] == 'f') || ((arg[0] == '(') && (arg.back() == ')'))) {
                // If the corresponding argument is a REG, REG_SET_FIXED, or REG_TUPLE_FIXED, push the register number,
                // not the register's value, since it's an out-param
                switch (arg_def.type) {
                  case Type::R_REG:
                  case Type::W_REG:
                  case Type::RW_REG:
                  case Type::R_REG32:
                  case Type::W_REG32:
                  case Type::RW_REG32: {
                    code_w.put_u8(0x4A); // arg_pushb
                    auto reg = parse_reg(arg);
                    reg->offsets.emplace(code_w.size());
                    code_w.put_u8(reg->number);
                    break;
                  }
                  case Type::REG_SET_FIXED:
                  case Type::REG32_SET_FIXED:
                  case Type::R_REG_TUPLE_FIXED:
                  case Type::R_REG32_TUPLE_FIXED:
                  case Type::W_REG_TUPLE_FIXED:
                  case Type::W_REG32_TUPLE_FIXED: {
                    auto regs = parse_reg_set_fixed(arg, arg_def.effective_reg_count());
                    code_w.put_u8(0x4A); // arg_pushb
                    regs[0]->offsets.emplace(code_w.size());
                    code_w.put_u8(regs[0]->number);
                    break;
                  }
                  default:
                    code_w.put_u8(0x48); // arg_pushr
                    auto reg = parse_reg(arg);
                    reg->offsets.emplace(code_w.size());
                    code_w.put_u8(reg->number);
                }
              } else if ((arg[0] == '@') && ((arg[1] == 'r') || (arg[1] == 'f'))) {
                code_w.put_u8(0x4C); // arg_pusha
                auto reg = parse_reg(arg.substr(1));
                reg->offsets.emplace(code_w.size());
                code_w.put_u8(reg->number);
              } else if ((arg[0] == '@') && labels_by_name.count(arg.substr(1))) {
                code_w.put_u8(0x4D); // arg_pusho
                code_w.put_u16(labels_by_name.at(arg.substr(1))->index);
              } else {
                bool write_as_str = false;
                try {
                  size_t end_offset;
                  uint64_t value = stoll(arg, &end_offset, 0);
                  if (end_offset != arg.size()) {
                    write_as_str = true;
                  } else if (value > 0xFFFF) {
                    code_w.put_u8(0x49); // arg_pushl
                    code_w.put_u32l(value);
                  } else if (value > 0xFF) {
                    code_w.put_u8(0x4B); // arg_pushw
                    code_w.put_u16l(value);
                  } else {
                    code_w.put_u8(0x4A); // arg_pushb
                    code_w.put_u8(value);
                  }
                } catch (const std::exception&) {
                  write_as_str = true;
                }
                if (write_as_str) {
                  if (arg[0] == '\"') {
                    code_w.put_u8(0x4E); // arg_pushs
                    if (arg.starts_with("bin:")) {
                      add_cstr(phosg::parse_data_string(arg.substr(4)), true);
                    } else {
                      add_cstr(phosg::parse_data_string(arg), false);
                    }
                  } else {
                    throw std::runtime_error("invalid argument syntax");
                  }
                }
              }

            } else { // Not use_args
              auto add_label = [&](const std::string& name, bool is32) -> void {
                size_t label_index;
                auto it = labels_by_name.find(name);
                if (it == labels_by_name.end()) {
                  if (strict || !name.starts_with("label")) {
                    throw std::runtime_error("label not defined: " + name);
                  } else {
                    size_t used_chars;
                    label_index = std::stoul(name.substr(5), &used_chars, 16);
                    if (used_chars != name.size() - 5) {
                      throw std::runtime_error("label not defined: " + name);
                    }
                  }
                } else {
                  label_index = it->second->index;
                }

                if (is32) {
                  code_w.put_u32(label_index);
                } else {
                  code_w.put_u16(label_index);
                }
              };
              auto add_reg = [&](std::shared_ptr<RegisterAssigner::Register> reg, bool is32) -> void {
                reg->offsets.emplace(code_w.size());
                if (is32) {
                  code_w.put_u32l(reg->number & 0xFF);
                } else {
                  code_w.put_u8(reg->number);
                }
              };

              auto split_set = [&](std::string_view text) -> std::vector<std::string> {
                if (!text.starts_with("[") || !text.ends_with("]")) {
                  throw std::runtime_error("incorrect syntax for set-valued argument");
                }
                auto values = phosg::split(text.substr(1, text.size() - 2), ',');
                if (values.size() > 0xFF) {
                  throw std::runtime_error("too many labels in set-valued argument");
                }
                for (auto& value : values) {
                  phosg::strip_whitespace(value);
                }
                if (values.size() == 1 && values[0].empty()) {
                  values.clear();
                }
                return values;
              };

              switch (arg_def.type) {
                case Type::LABEL16:
                case Type::LABEL32:
                  add_label(arg, arg_def.type == Type::LABEL32);
                  break;
                case Type::LABEL16_SET: {
                  auto label_names = split_set(arg);
                  code_w.put_u8(label_names.size());
                  for (auto name : label_names) {
                    phosg::strip_trailing_whitespace(name);
                    phosg::strip_leading_whitespace(name);
                    add_label(name, false);
                  }
                  break;
                }
                case Type::R_REG:
                case Type::W_REG:
                case Type::RW_REG:
                case Type::R_REG32:
                case Type::W_REG32:
                case Type::RW_REG32:
                  add_reg(parse_reg(arg), arg_def.is_reg32_type());
                  break;
                case Type::REG_SET_FIXED:
                case Type::REG32_SET_FIXED:
                case Type::R_REG_TUPLE_FIXED:
                case Type::R_REG32_TUPLE_FIXED:
                case Type::W_REG_TUPLE_FIXED:
                case Type::W_REG32_TUPLE_FIXED: {
                  auto regs = parse_reg_set_fixed(arg, arg_def.effective_reg_count());
                  add_reg(regs[0], arg_def.is_reg32_type());
                  break;
                }
                case Type::R_REG_SET: {
                  auto regs = split_set(arg);
                  code_w.put_u8(regs.size());
                  for (auto reg_arg : regs) {
                    phosg::strip_trailing_whitespace(reg_arg);
                    phosg::strip_leading_whitespace(reg_arg);
                    add_reg(parse_reg(reg_arg), false);
                  }
                  break;
                }
                case Type::I8:
                  code_w.put_u8(stoll(arg, nullptr, 0));
                  break;
                case Type::I16:
                  code_w.put_u16l(stoll(arg, nullptr, 0));
                  break;
                case Type::I32:
                  code_w.put_u32l(stoll(arg, nullptr, 0));
                  break;
                case Type::FLOAT32:
                  code_w.put_f32l(std::stof(arg, nullptr));
                  break;
                case Type::CSTRING:
                  if (arg.starts_with("bin:")) {
                    add_cstr(phosg::parse_data_string(arg.substr(4)), true);
                  } else {
                    add_cstr(phosg::parse_data_string(arg), false);
                  }
                  break;
                default:
                  throw std::logic_error("unknown argument type");
              }
            }
          } catch (const std::exception& e) {
            throw std::runtime_error(std::format("(arg {}) {}", z + 1, e.what()));
          }
        }
      }

      if (use_args) {
        if ((opcode_def->opcode & 0xFF00) == 0x0000) {
          code_w.put_u8(opcode_def->opcode);
        } else {
          code_w.put_u16b(opcode_def->opcode);
        }
      }
    });
  }

  // Allow label table to be misaligned on x86 architectures in non-strict mode (some official quests do this)
  if (strict || !is_x86(ret.vmeta.version)) {
    while (code_w.size() & 3) {
      code_w.put_u8(0);
    }
  }

  // Assign all register numbers and patch the code section if needed
  reg_assigner.assign_all();
  for (size_t z = 0; z < 0x100; z++) {
    auto reg = reg_assigner.numbered_regs[z];
    if (!reg) {
      continue;
    }
    for (size_t offset : reg->offsets) {
      code_w.pput_u8(offset, reg->number);
    }
  }

  // Generate label table
  ssize_t label_table_size = labels_by_index.rbegin()->first + 1;
  std::vector<le_uint32_t> label_table;
  label_table.reserve(label_table_size);
  {
    auto it = labels_by_index.begin();
    for (ssize_t z = 0; z < label_table_size; z++) {
      if (it == labels_by_index.end()) {
        throw std::logic_error("function table size exceeds maximum function ID");
      } else if (it->first > z) {
        label_table.emplace_back(0xFFFFFFFF);
      } else if (it->first == z) {
        if (it->second->offset < 0) {
          throw std::runtime_error("label " + it->second->name + " does not have a valid offset");
        }
        label_table.emplace_back(it->second->offset);
        it++;
      } else if (it->first < z) {
        throw std::logic_error("missed label " + it->second->name + " when compiling function table");
      }
    }
  }

  // Generate header
  auto set_basic_header_fields = [&]<typename HeaderT>(HeaderT& header) -> void {
    ret.vmeta.text_offset = sizeof(header);
    ret.vmeta.label_table_offset = ret.vmeta.text_offset + code_w.size();
    ret.vmeta.total_size = ret.vmeta.label_table_offset + label_table.size() * sizeof(label_table[0]);
    header.text_offset = ret.vmeta.text_offset;
    header.label_table_offset = ret.vmeta.label_table_offset;
    header.size = ret.vmeta.total_size;
    header.unknown_a1 = ret.vmeta.header_unknown_a1;
    header.unknown_a2 = ret.vmeta.header_unknown_a2;
  };
  phosg::StringWriter w;
  switch (ret.vmeta.version) {
    case Version::DC_NTE: {
      PSOQuestHeaderDCNTE header;
      set_basic_header_fields(header);
      header.name.encode(ret.vmeta.name, Language::JAPANESE);
      w.put(header);
      break;
    }
    case Version::DC_11_2000: {
      PSOQuestHeaderDC112000 header;
      set_basic_header_fields(header);
      header.name.encode(ret.vmeta.name, ret.vmeta.language);
      header.short_description.encode(ret.vmeta.short_description, ret.vmeta.language);
      header.long_description.encode(ret.vmeta.long_description, ret.vmeta.language);
      break;
    }
    case Version::DC_V1:
    case Version::DC_V2: {
      PSOQuestHeaderDC header;
      set_basic_header_fields(header);
      header.language = ret.vmeta.language;
      header.download_type = ret.gmeta.download_type;
      header.quest_number = ret.gmeta.quest_number;
      header.name.encode(ret.vmeta.name, ret.vmeta.language);
      header.short_description.encode(ret.vmeta.short_description, ret.vmeta.language);
      header.long_description.encode(ret.vmeta.long_description, ret.vmeta.language);
      w.put(header);
      break;
    }
    case Version::PC_NTE:
    case Version::PC_V2: {
      PSOQuestHeaderPC header;
      set_basic_header_fields(header);
      header.language = ret.vmeta.language;
      header.download_type = ret.gmeta.download_type;
      header.quest_number = ret.gmeta.quest_number;
      header.name.encode(ret.vmeta.name, ret.vmeta.language);
      header.short_description.encode(ret.vmeta.short_description, ret.vmeta.language);
      header.long_description.encode(ret.vmeta.long_description, ret.vmeta.language);
      w.put(header);
      break;
    }
    case Version::GC_NTE:
    case Version::GC_V3:
    case Version::GC_EP3_NTE:
    case Version::GC_EP3:
    case Version::XB_V3: {
      PSOQuestHeaderV3 header;
      set_basic_header_fields(header);
      header.language = ret.vmeta.language;
      header.download_type = ret.gmeta.download_type;
      header.quest_number = ret.gmeta.quest_number;
      header.name.encode(ret.vmeta.name, ret.vmeta.language);
      header.short_description.encode(ret.vmeta.short_description, ret.vmeta.language);
      header.long_description.encode(ret.vmeta.long_description, ret.vmeta.language);
      w.put(header);
      break;
    }
    case Version::BB_V4: {
      PSOQuestHeaderBB header;
      set_basic_header_fields(header);
      header.quest_number = ret.gmeta.quest_number;
      header.language = ret.vmeta.language;
      header.download_type = ret.gmeta.download_type;
      if (ret.gmeta.episode == Episode::EP4) {
        header.episode = 2;
      } else if (ret.gmeta.episode == Episode::EP2) {
        header.episode = 1;
      } else {
        header.episode = 0;
      }
      header.max_players = ret.gmeta.max_players;
      header.joinable = ret.gmeta.joinable ? 1 : 0;
      header.unknown_a4 = ret.vmeta.header_unknown_a4;
      header.name.encode(ret.vmeta.name, ret.vmeta.language);
      header.short_description.encode(ret.vmeta.short_description, ret.vmeta.language);
      header.long_description.encode(ret.vmeta.long_description, ret.vmeta.language);
      header.unknown_a5 = ret.vmeta.header_unknown_a5;
      header.solo_unlock_flags.clear(0xFFFF);
      for (size_t z = 0; z < ret.gmeta.solo_unlock_flags.size(); z++) {
        header.solo_unlock_flags[z] = ret.gmeta.solo_unlock_flags[z];
      }
      phosg::StringReader code_r(code_w.str());
      for (size_t z = 0; z < bb_map_designate_args_offsets.size(); z++) {
        code_r.go(bb_map_designate_args_offsets[z]);
        auto& fa = header.floor_assignments[z];
        fa.floor = code_r.get_u8();
        fa.area = code_r.get_u8();
        fa.type = code_r.get_u8();
        fa.layout_var = code_r.get_u8();
        fa.entities_var = code_r.get_u8();
        fa.unused.clear(0);
      }
      for (size_t z = 0; z < ret.gmeta.create_item_mask_entries.size(); z++) {
        header.create_item_mask_entries[z] = ret.gmeta.create_item_mask_entries[z];
      }
      w.put(header);
      break;
    }
    default:
      throw std::logic_error("invalid quest version");
  }
  w.write(code_w.str());
  w.write(label_table.data(), label_table.size() * sizeof(label_table[0]));
  ret.data = std::move(w.str());

  // Populate any metadata that wasn't populated during assembly from the compiled script
  populate_quest_metadata_from_script(
      opcode_index,
      ret.gmeta,
      ret.vmeta,
      ret.data.data(),
      ret.data.size(),
      ret.gmeta.quest_number,
      ret.vmeta.version,
      ret.vmeta.language);

  return ret;
}

void populate_quest_metadata_from_script(
    const QuestOpcodeIndex& opcode_index,
    QuestGlobalMetadata& gmeta,
    QuestVariantMetadata& vmeta,
    const void* data,
    size_t size,
    int64_t quest_number,
    Version version,
    Language language) {
  gmeta.quest_number = quest_number;
  vmeta.version = version;
  vmeta.language = language;

  phosg::StringReader r(data, size);
  switch (vmeta.version) {
    case Version::DC_NTE: {
      const auto& header = r.get<PSOQuestHeaderDCNTE>();
      vmeta.header_unknown_a1 = header.unknown_a1;
      vmeta.header_unknown_a2 = header.unknown_a2;
      gmeta.episode = Episode::EP1;
      gmeta.max_players = 4;
      vmeta.name = header.name.decode(language);
      if (gmeta.quest_number < 0) {
        gmeta.quest_number = phosg::fnv1a32(vmeta.name);
      }
      vmeta.text_offset = header.text_offset;
      vmeta.label_table_offset = header.label_table_offset;
      vmeta.total_size = header.size;
      vmeta.language = Language::JAPANESE;
      break;
    }
    case Version::DC_11_2000: {
      const auto& header = r.get<PSOQuestHeaderDC112000>();
      vmeta.header_unknown_a1 = header.unknown_a1;
      vmeta.header_unknown_a2 = header.unknown_a2;
      gmeta.episode = Episode::EP1;
      gmeta.max_players = 4;
      vmeta.language = (language == Language::UNKNOWN) ? Language::JAPANESE : language;
      vmeta.name = header.name.decode(vmeta.language);
      vmeta.short_description = header.short_description.decode(vmeta.language);
      vmeta.long_description = header.long_description.decode(vmeta.language);
      if (gmeta.quest_number < 0) {
        gmeta.quest_number = phosg::fnv1a32(vmeta.name);
      }
      vmeta.text_offset = header.text_offset;
      vmeta.label_table_offset = header.label_table_offset;
      vmeta.total_size = header.size;
      break;
    }
    case Version::DC_V1:
    case Version::DC_V2: {
      const auto& header = r.get<PSOQuestHeaderDC>();
      vmeta.header_unknown_a1 = header.unknown_a1;
      vmeta.header_unknown_a2 = header.unknown_a2;
      gmeta.episode = Episode::EP1;
      gmeta.max_players = 4;
      vmeta.language = (language != Language::UNKNOWN) ? language : ((static_cast<size_t>(header.language) < 5) ? header.language : Language::ENGLISH);
      gmeta.download_type = header.download_type;
      vmeta.name = header.name.decode(vmeta.language);
      vmeta.short_description = header.short_description.decode(vmeta.language);
      vmeta.long_description = header.long_description.decode(vmeta.language);
      if (gmeta.quest_number < 0) {
        gmeta.quest_number = header.quest_number;
      }
      vmeta.text_offset = header.text_offset;
      vmeta.label_table_offset = header.label_table_offset;
      vmeta.total_size = header.size;
      break;
    }
    case Version::PC_NTE:
    case Version::PC_V2: {
      const auto& header = r.get<PSOQuestHeaderPC>();
      vmeta.header_unknown_a1 = header.unknown_a1;
      vmeta.header_unknown_a2 = header.unknown_a2;
      gmeta.episode = Episode::EP1;
      gmeta.max_players = 4;
      if (gmeta.quest_number < 0) {
        gmeta.quest_number = header.quest_number;
      }
      vmeta.language = (language != Language::UNKNOWN) ? language : ((static_cast<size_t>(header.language) < 8) ? header.language : Language::ENGLISH);
      gmeta.download_type = header.download_type;
      vmeta.name = header.name.decode(vmeta.language);
      vmeta.short_description = header.short_description.decode(vmeta.language);
      vmeta.long_description = header.long_description.decode(vmeta.language);
      vmeta.text_offset = header.text_offset;
      vmeta.label_table_offset = header.label_table_offset;
      vmeta.total_size = header.size;
      break;
    }
    case Version::GC_NTE:
    case Version::GC_V3:
    case Version::GC_EP3_NTE:
    case Version::GC_EP3:
    case Version::XB_V3: {
      // Note: This codepath handles Episode 3 quest scripts, which are not the same as Episode 3 maps and download
      // quests. Quest scripts (handled here) are only used offline in story mode, but can be disassembled with
      // disassemble_quest_script, hence we need to be able to parse them.
      const auto& header = r.get<PSOQuestHeaderV3>();
      vmeta.header_unknown_a1 = header.unknown_a1;
      vmeta.header_unknown_a2 = header.unknown_a2;
      gmeta.episode = Episode::EP1;
      gmeta.max_players = 4;
      if (gmeta.quest_number < 0) {
        gmeta.quest_number = header.quest_number;
      }
      vmeta.language = (language != Language::UNKNOWN) ? language : ((static_cast<size_t>(header.language) < 5) ? header.language : Language::ENGLISH);
      gmeta.download_type = header.download_type;
      vmeta.name = header.name.decode(vmeta.language);
      vmeta.short_description = header.short_description.decode(vmeta.language);
      vmeta.long_description = header.long_description.decode(vmeta.language);
      vmeta.text_offset = header.text_offset;
      vmeta.label_table_offset = header.label_table_offset;
      vmeta.total_size = header.size;
      break;
    }
    case Version::BB_V4: {
      const auto& header = r.get<PSOQuestHeaderBBBase>();
      vmeta.header_unknown_a1 = header.unknown_a1;
      vmeta.header_unknown_a2 = header.unknown_a2;
      vmeta.header_unknown_a4 = header.unknown_a4;
      vmeta.language = (language != Language::UNKNOWN) ? language : ((static_cast<size_t>(header.language) < 8) ? header.language : Language::ENGLISH);
      gmeta.download_type = header.download_type;
      gmeta.episode = episode_for_quest_episode_number(header.episode);
      gmeta.joinable |= header.joinable;
      gmeta.max_players = header.max_players ? header.max_players : 4;
      if (gmeta.quest_number < 0) {
        gmeta.quest_number = header.quest_number;
      }
      vmeta.name = header.name.decode(vmeta.language);
      vmeta.short_description = header.short_description.decode(vmeta.language);
      vmeta.long_description = header.long_description.decode(vmeta.language);
      // Quests saved with Qedit may not have the full header, so only parse the full header if the code and function
      // table offsets don't point to space within it
      if ((header.text_offset >= sizeof(PSOQuestHeaderBB)) &&
          (header.label_table_offset >= sizeof(PSOQuestHeaderBB))) {
        r.go(0);
        const auto& header = r.get<PSOQuestHeaderBB>();
        vmeta.header_unknown_a5 = header.unknown_a5;
        // Only populate solo_unlock_flags and create_iutem_mask_entries if they aren't already populated (they may be
        // if we just assembled a .bin.txt file to produce this script, for example)
        if (gmeta.solo_unlock_flags.empty()) {
          for (size_t z = 0; z < header.solo_unlock_flags.size(); z++) {
            uint16_t flag = header.solo_unlock_flags[z];
            if (flag != 0xFFFF) {
              gmeta.solo_unlock_flags.emplace_back(flag);
            }
          }
        }
        if (gmeta.create_item_mask_entries.empty()) {
          for (size_t z = 0; z < header.create_item_mask_entries.size(); z++) {
            const auto& item = header.create_item_mask_entries[z];
            if (!item.is_valid()) {
              break;
            }
            gmeta.create_item_mask_entries.emplace_back(item);
          }
        }
      }
      vmeta.text_offset = header.text_offset;
      vmeta.label_table_offset = header.label_table_offset;
      vmeta.total_size = header.size;
      break;
    }
    default:
      throw std::logic_error("invalid quest version");
  }

  const auto& opcodes = opcode_index.by_opcode_for_version(vmeta.version);
  bool version_has_args = F_HAS_ARGS & v_flag(vmeta.version);

  struct RegisterFile {
    // All registers are initially zero
    size_t current_checkpoint = 1;
    struct Register {
      size_t checkpoint = 1;
      uint32_t known_value = 0;
      bool written = false;
    };
    std::array<Register, 0x100> regs;

    std::string str() const {
      std::string ret = "[";
      for (size_t z = 0; z < this->regs.size(); z++) {
        if (this->is_valid(z) && this->regs[z].written) {
          if (ret.size() > 1) {
            ret += ",";
          }
          ret += std::format("r{}={}", z, this->get(z));
        }
      }
      ret += "]";
      return ret;
    }

    uint32_t get(size_t which) const {
      const auto& reg = this->regs[which & 0xFF];
      if (reg.checkpoint >= this->current_checkpoint) {
        return reg.known_value;
      }
      throw std::runtime_error(std::format("value for r{} not known", which));
    }
    inline void set(size_t which, uint32_t value) {
      auto& reg = this->regs[which & 0xFF];
      reg.known_value = value;
      reg.checkpoint = this->current_checkpoint;
      reg.written = true;
    }
    inline void invalidate(size_t which) {
      this->regs[which & 0xFF].checkpoint = this->current_checkpoint - 1;
    }
    inline void invalidate_sequence(size_t first, size_t count) {
      if (count > 0x100) {
        throw std::runtime_error("invalid count in invalidate_sequence");
      }
      for (size_t z = 0; z < count; z++) {
        this->invalidate(first + z);
      }
    }
    inline void invalidate_all() {
      this->current_checkpoint++;
    }
    inline bool is_valid(size_t which) const {
      return this->regs[which & 0xFF].checkpoint >= this->current_checkpoint;
    }
  };

  auto get_label_offset = [&](size_t label) -> uint32_t {
    return vmeta.text_offset + r.pget_u32l(vmeta.label_table_offset + 4 * label);
  };

  std::shared_ptr<BattleRules> battle_rules;
  auto get_battle_rules = [&]() -> BattleRules* {
    if (!battle_rules) {
      throw std::runtime_error("battle rule setup opcode executes before clear_ba_rules");
    }
    return battle_rules.get();
  };

  // The set_episode opcode and floor remapping opcodes should always be in the first function (0), so we simulate
  // that. But battle and challenge quests can also have setup opcodes in the floor handlers, so we have to simulate
  // those too.
  std::deque<uint32_t> pending_fn_offsets{get_label_offset(0)};
  std::unordered_set<uint32_t> done_fn_offsets;
  gmeta.assign_default_floors();
  while (!pending_fn_offsets.empty()) {
    uint32_t start_offset = pending_fn_offsets.front();
    pending_fn_offsets.pop_front();
    if (!done_fn_offsets.emplace(start_offset).second) {
      continue;
    }
    // phosg::fwrite_fmt(stderr, "Trace: examining function starting at {:X}\n", start_offset - code_offset);

    std::vector<uint32_t> args_list;
    RegisterFile regs;
    r.go(start_offset);
    try {
      while (!r.eof()) {
        uint16_t opcode = r.get_u8();
        if ((opcode & 0xFE) == 0xF8) {
          opcode = (opcode << 8) | r.get_u8();
        }

        const QuestOpcodeIndex::OpcodeDefinition* def = nullptr;
        try {
          def = opcodes.at(opcode);
        } catch (const std::out_of_range&) {
        }
        if (def == nullptr) {
          throw std::runtime_error(std::format("unknown quest opcode {:04X}", opcode));
        }
        // phosg::fwrite_fmt(stderr, "... Trace: {:08X} -> {:04X} {} with {}\n", r.where() - (opcode > 0x100 ? 2 : 1) - code_offset, opcode, def->name, regs.str());

        bool default_args = false;
        bool use_args = version_has_args && (def->flags & F_ARGS);

        auto get_single_int32_arg = [&]() -> uint32_t {
          if (use_args) {
            if (args_list.size() != 1) {
              throw std::runtime_error(std::format("incorrect argument count to {}", def->names.front()));
            }
            return args_list[0];
          } else {
            return r.get_u32l();
          }
        };

        auto simulate_arithmetic_opcode = [&](bool is_imm, auto fn) {
          uint8_t reg = r.get_u8();
          uint32_t value;
          if (is_imm) {
            value = r.get_u32l();
          } else {
            uint8_t src_reg = r.get_u8();
            if (regs.is_valid(src_reg)) {
              value = regs.get(src_reg);
            } else {
              regs.invalidate(reg);
              return;
            }
          }
          if (regs.is_valid(reg)) {
            regs.set(reg, fn(regs.get(reg), value));
          }
        };

        switch (opcode) {
          case 0x0000: // nop
            break;

          case 0x0001: // ret
          case 0x0002: // sync
            // We stop analyzing at sync because all of the opcodes we care about must happen on the first frame the
            // thread runs (either in the start label or the floor handler).
            r.go(r.size());
            break;

          case 0x0006: // va_end
            regs.invalidate_sequence(1, 7);
            break;

          case 0x0007: // va_call
            r.skip(2);
            regs.invalidate_all();
            break;

          case 0x0008: { // let
            uint8_t a = r.get_u8();
            regs.set(a, regs.get(r.get_u8()));
            break;
          }
          case 0x0009: { // leti
            uint8_t a = r.get_u8();
            regs.set(a, r.get_u32l());
            break;
          }
          case 0x000A: { // leta (v1/v2); letb (v3/v4)
            uint8_t a = r.get_u8();
            if (is_v1_or_v2(vmeta.version)) { // leta
              regs.invalidate(a);
              r.skip(1);
            } else { // letb
              regs.set(a, r.get_u8());
            }
            break;
          }
          case 0x000B: { // letw
            uint8_t a = r.get_u8();
            regs.set(a, r.get_u16l());
            break;
          }
          case 0x000C: // leta (v3/v4)
            regs.invalidate(r.get_u8());
            r.skip(1);
            break;
          case 0x000D: // leto
            regs.invalidate(r.get_u8());
            r.skip(2);
            break;

          case 0x0010: // set
            regs.set(r.get_u8(), 1);
            break;
          case 0x0011: // clear
            regs.set(r.get_u8(), 0);
            break;
          case 0x0012: { // rev
            uint8_t a = r.get_u8();
            if (regs.is_valid(a)) {
              regs.set(a, !regs.get(a));
            }
            break;
          }

          case 0x0018: // add
          case 0x0019: // addi
            simulate_arithmetic_opcode(opcode & 1, [](uint32_t a, uint32_t b) -> uint32_t { return a + b; });
            break;
          case 0x001A: // sub
          case 0x001B: // subi
            simulate_arithmetic_opcode(opcode & 1, [](uint32_t a, uint32_t b) -> uint32_t { return a - b; });
            break;
          case 0x001C: // mul
          case 0x001D: // muli
            simulate_arithmetic_opcode(opcode & 1, [](uint32_t a, uint32_t b) -> uint32_t { return a * b; });
            break;
          case 0x001E: // div
          case 0x001F: // divi
            simulate_arithmetic_opcode(opcode & 1, [](uint32_t a, uint32_t b) -> uint32_t { return a / b; });
            break;
          case 0x0020: // and
          case 0x0021: // andi
            simulate_arithmetic_opcode(opcode & 1, [](uint32_t a, uint32_t b) -> uint32_t { return a & b; });
            break;
          case 0x0022: // or
          case 0x0023: // ori
            simulate_arithmetic_opcode(opcode & 1, [](uint32_t a, uint32_t b) -> uint32_t { return a | b; });
            break;
          case 0x0024: // xor
          case 0x0025: // xori
            simulate_arithmetic_opcode(opcode & 1, [](uint32_t a, uint32_t b) -> uint32_t { return a ^ b; });
            break;
          case 0x0026: // mod
          case 0x00E9: // mod2
            simulate_arithmetic_opcode((opcode & 1) ^ (opcode >> 7), [](uint32_t a, uint32_t b) -> uint32_t { return static_cast<int32_t>(a) % static_cast<int32_t>(b); });
            break;
          case 0x0027: // modi
          case 0x00EA: // modi2
            simulate_arithmetic_opcode((opcode & 1) ^ (opcode >> 7), [](uint32_t a, uint32_t b) -> uint32_t { return a % b; });
            break;

          case 0x0028: { // jmp
            uint32_t offset = get_label_offset(r.get_u16l());
            if (!done_fn_offsets.emplace(offset).second) {
              r.go(r.size());
            } else {
              r.go(offset);
            }
            break;
          }
          case 0x0029: // call
            r.skip(2);
            regs.invalidate_all();
            break;

          case 0x002C: // jmp_eq
          case 0x002E: // jmp_ne
          case 0x0030: // ujmp_gt
          case 0x0032: // jmp_gt
          case 0x0034: // ujmp_lt
          case 0x0036: // jmp_lt
          case 0x0038: // ujmp_ge
          case 0x003A: // jmp_ge
          case 0x003C: // ujmp_le
          case 0x003E: // jmp_le
            // TODO: We can simulate these if the reg values are known
            r.skip(4); // 2x R_REG, LABEL16
            break;
          case 0x002D: // jmpi_eq
          case 0x002F: // jmpi_ne
          case 0x0031: // ujmpi_gt
          case 0x0033: // jmpi_gt
          case 0x0035: // ujmpi_lt
          case 0x0037: // jmpi_lt
          case 0x0039: // ujmpi_ge
          case 0x003B: // jmpi_ge
          case 0x003D: // ujmpi_le
          case 0x003F: // jmpi_le
            // TODO: We can simulate these if the reg value is known
            r.skip(7); // R_REG, I32, LABEL16
            break;

          case 0x0040: // switch_jmp
          case 0x0041: { // switch_call
            r.get_u8();
            r.skip(2 * r.get_u8());
            if (opcode == 0x0041) {
              regs.invalidate_all();
            }
            break;
          }

          case 0x0045: { // stack_popm
            uint8_t a = r.get_u8();
            regs.invalidate_sequence(a, r.get_u32l());
            break;
          }

          case 0x0048: // arg_pushr
            args_list.emplace_back(regs.get(r.get_u8()));
            break;
          case 0x0049: // arg_pushl
            args_list.emplace_back(r.get_u32l());
            break;
          case 0x004A: // arg_pushb
            args_list.emplace_back(r.get_u8());
            break;
          case 0x004B: // arg_pushw
            args_list.emplace_back(r.get_u16l());
            break;
          case 0x004C: // arg_pusha
            r.skip(1);
            break;
          case 0x004D: // arg_pusho
            args_list.emplace_back(get_label_offset(r.get_u16l()));
            break;
          case 0x004E: // arg_pushs
            args_list.emplace_back(r.where());
            if (uses_utf16(vmeta.version)) {
              while (r.get_u16l()) {
              }
            } else {
              while (r.get_u8()) {
              }
            }
            break;

          case 0x0095: { // set_floor_handler
            // We have to follow these because battle quests define rules in the floor handler, not in the start label
            if (use_args) {
              if (args_list.size() != 2) {
                throw std::runtime_error("incorrect argument count for set_floor_handler");
              }
              pending_fn_offsets.emplace_back(get_label_offset(args_list[1]));
            } else {
              r.skip(4); // Floor number
              pending_fn_offsets.emplace_back(get_label_offset(r.get_u16l()));
            }
            break;
          }

          case 0x00C4: { // map_designate
            uint8_t base_reg = r.get_u8();
            uint32_t floor = regs.get(base_reg);
            if (floor < gmeta.floor_assignments.size()) {
              auto& fa = gmeta.floor_assignments[floor];
              fa.area = floor;
              fa.type = regs.get(base_reg + 1);
              fa.layout_var = regs.get(base_reg + 2);
              fa.entities_var = 0;
            }
            // phosg::fwrite_fmt(stderr, ">>> Trace: map_designate fa[{}]={}\n", floor, floor);
            break;
          }

          case 0xF80D: { // map_designate_ex
            uint8_t base_reg = r.get_u8();
            uint32_t floor = regs.get(base_reg);
            if (floor < gmeta.floor_assignments.size()) {
              auto& fa = gmeta.floor_assignments[floor];
              fa.area = regs.get(base_reg + 1);
              fa.type = regs.get(base_reg + 2);
              fa.layout_var = regs.get(base_reg + 3);
              fa.entities_var = regs.get(base_reg + 4);
            }
            // phosg::fwrite_fmt(stderr, ">>> Trace: map_designate_ex fa[{}]={}\n", floor, area);
            break;
          }

          case 0xF811: // clear_ba_rules
            battle_rules = std::make_shared<BattleRules>();
            gmeta.battle_rules = battle_rules;
            break;

          case 0xF812: // ba_set_tech_disk_mode
            switch (get_single_int32_arg()) {
              case 0:
                get_battle_rules()->tech_disk_mode = BattleRules::TechDiskMode::FORBID_ALL;
                break;
              case 1:
                get_battle_rules()->tech_disk_mode = BattleRules::TechDiskMode::ALLOW;
                break;
              case 2:
                get_battle_rules()->tech_disk_mode = BattleRules::TechDiskMode::LIMIT_LEVEL;
                break;
              default:
                throw std::runtime_error("invalid battle tech disk mode");
            }
            break;

          case 0xF813: // ba_set_weapon_and_armor_mode
            switch (get_single_int32_arg()) {
              case 0:
                get_battle_rules()->weapon_and_armor_mode = BattleRules::WeaponAndArmorMode::FORBID_ALL;
                break;
              case 1:
                get_battle_rules()->weapon_and_armor_mode = BattleRules::WeaponAndArmorMode::ALLOW;
                break;
              case 2:
                get_battle_rules()->weapon_and_armor_mode = BattleRules::WeaponAndArmorMode::CLEAR_AND_ALLOW;
                break;
              case 3:
                get_battle_rules()->weapon_and_armor_mode = BattleRules::WeaponAndArmorMode::FORBID_RARES;
                break;
              default:
                throw std::runtime_error("invalid battle weapon and armor mode");
            }
            break;

          case 0xF814: // ba_set_forbid_mags
            switch (get_single_int32_arg()) {
              case 0:
                get_battle_rules()->mag_mode = BattleRules::MagMode::FORBID_ALL;
                break;
              case 1:
                get_battle_rules()->mag_mode = BattleRules::MagMode::ALLOW;
                break;
              default:
                throw std::runtime_error("invalid battle mag mode");
            }
            break;

          case 0xF815: // ba_set_tool_mode
            switch (get_single_int32_arg()) {
              case 0:
                get_battle_rules()->tool_mode = BattleRules::ToolMode::FORBID_ALL;
                break;
              case 1:
                get_battle_rules()->tool_mode = BattleRules::ToolMode::ALLOW;
                break;
              case 2:
                get_battle_rules()->tool_mode = BattleRules::ToolMode::CLEAR_AND_ALLOW;
                break;
              default:
                throw std::runtime_error("invalid battle tool mode");
            }
            break;

          case 0xF816: // ba_set_trap_mode
            switch (get_single_int32_arg()) {
              case 0:
                get_battle_rules()->trap_mode = BattleRules::TrapMode::DEFAULT;
                break;
              case 1:
                get_battle_rules()->trap_mode = BattleRules::TrapMode::ALL_PLAYERS;
                break;
              default:
                throw std::runtime_error("invalid battle trap mode");
            }
            break;

          case 0xF817: // ba_set_unused_F817
            get_battle_rules()->unused_F817 = get_single_int32_arg();
            break;

          case 0xF818: // ba_set_respawn
            switch (get_single_int32_arg()) {
              case 0:
                get_battle_rules()->respawn_mode = BattleRules::RespawnMode::FORBID;
                break;
              case 1:
                get_battle_rules()->respawn_mode = BattleRules::RespawnMode::ALLOW;
                break;
              case 2:
                get_battle_rules()->respawn_mode = BattleRules::RespawnMode::LIMIT_LIVES;
                break;
              default:
                throw std::runtime_error("invalid battle tech disk mode");
            }
            break;

          case 0xF819: // ba_set_replace_char
            get_battle_rules()->replace_char = get_single_int32_arg();
            break;

          case 0xF81A: // ba_dropwep
            get_battle_rules()->drop_weapon = get_single_int32_arg();
            break;

          case 0xF81B: // ba_teams
            get_battle_rules()->is_teams = get_single_int32_arg();
            break;

          case 0xF81D: // ba_death_lvl_up
            get_battle_rules()->death_level_up = get_single_int32_arg();
            break;

          case 0xF81E: // ba_set_meseta_drop_mode
            switch (get_single_int32_arg()) {
              case 0:
                get_battle_rules()->meseta_mode = BattleRules::MesetaMode::ALLOW;
                break;
              case 1:
                get_battle_rules()->meseta_mode = BattleRules::MesetaMode::FORBID_ALL;
                break;
              case 2:
                get_battle_rules()->meseta_mode = BattleRules::MesetaMode::CLEAR_AND_ALLOW;
                break;
              default:
                throw std::runtime_error("invalid battle meseta mode");
            }
            break;

          case 0xF820: // cmode_stage
            gmeta.challenge_stage_number = get_single_int32_arg();
            // phosg::fwrite_fmt(stderr, ">>> Trace: meta.challenge_stage_number = {}\n", meta.challenge_stage_number);
            break;

          case 0xF823: // set_cmode_char_template
            gmeta.challenge_template_index = get_single_int32_arg();
            // phosg::fwrite_fmt(stderr, ">>> Trace: meta.challenge_template_index = {}\n", meta.challenge_template_index);
            break;

          case 0xF824: // set_cmode_difficulty
            gmeta.challenge_difficulty = static_cast<Difficulty>(get_single_int32_arg());
            if (static_cast<size_t>(gmeta.challenge_difficulty) > 3) {
              throw std::runtime_error("invalid challenge mode difficulty");
            }
            // phosg::fwrite_fmt(stderr, ">>> Trace: meta.challenge_difficulty = {}\n", meta.challenge_difficulty);
            break;

          case 0xF825: { // exp_multiplication
            uint8_t a = r.get_u8();
            gmeta.challenge_exp_multiplier = static_cast<float>(regs.get(a)) + static_cast<float>(regs.get(a + 1)) / static_cast<float>(regs.get(a + 2));
            // phosg::fwrite_fmt(stderr, ">>> Trace: meta.challenge_exp_multiplier = {}\n", meta.challenge_exp_multiplier);
            break;
          }

          case 0xF851: { // ba_set_trap_count
            uint8_t a = r.get_u8();
            // Why did they do this? Why not just make the indexes the same?
            std::array<size_t, 4> trap_types = {0, 2, 3, 1};
            get_battle_rules()->trap_counts.at(trap_types.at(regs.get(a))) = regs.get(a + 1);
            break;
          }

          case 0xF852: // ba_hide_target_reticle
            get_battle_rules()->hide_target_reticle = get_single_int32_arg();
            break;

          case 0xF85E: // ba_enable_sonar
            get_battle_rules()->enable_sonar = get_single_int32_arg();
            break;

          case 0xF85F: // ba_sonar_count
            get_battle_rules()->sonar_count = get_single_int32_arg();
            break;

          case 0xF86B: // ba_set_box_drop_area
            get_battle_rules()->box_drop_area = regs.get(r.get_u8());
            break;

          case 0xF86F: // ba_set_lives
            get_battle_rules()->lives = get_single_int32_arg();
            break;

          case 0xF870: // ba_set_max_tech_level
            get_battle_rules()->max_tech_level = get_single_int32_arg();
            break;

          case 0xF871: // ba_set_char_level
            get_battle_rules()->char_level = get_single_int32_arg();
            break;

          case 0xF872: // ba_set_time_limit
            get_battle_rules()->time_limit = get_single_int32_arg();
            break;

          case 0xF88C: // get_game_version
            if (is_v1_or_v2(vmeta.version)) {
              regs.set(r.get_u8(), 2);
            } else if (is_gc(vmeta.version)) {
              regs.set(r.get_u8(), 3);
            } else {
              regs.set(r.get_u8(), 4);
            }
            break;

          case 0xF89E: // ba_forbid_scape_dolls
            get_battle_rules()->forbid_scape_dolls = get_single_int32_arg();
            break;

          case 0xF8A8: // ba_death_tech_level_up
            get_battle_rules()->death_tech_level_up = get_single_int32_arg();
            break;

          case 0xF8BC: // set_episode
            switch (r.get_u32l()) {
              case 0:
                gmeta.episode = Episode::EP1;
                break;
              case 1:
                gmeta.episode = Episode::EP2;
                break;
              case 2:
                if (!is_v4(vmeta.version)) {
                  throw std::runtime_error("invalid argument to set_episode");
                }
                gmeta.episode = Episode::EP4;
                break;
              default:
                throw std::runtime_error("invalid argument to set_episode");
            }
            gmeta.assign_default_floors();
            break;

          case 0xF932: // set_episode2
            // This takes a register as an argument, so we can't handle it here
            throw std::runtime_error("quest uses set_episode2");

          case 0xF951: { // bb_map_designate
            uint8_t floor = r.get_u8();
            if (floor < gmeta.floor_assignments.size()) {
              auto& fa = gmeta.floor_assignments[floor];
              if (fa.floor != floor) {
                throw std::logic_error("FloorAssignment\'s floor field is incorrect");
              }
              fa.area = r.get_u8();
              fa.type = r.get_u8();
              fa.layout_var = r.get_u8();
              fa.entities_var = r.get_u8();
              // phosg::fwrite_fmt(stderr, ">>> Trace: bb_map_designate fa[{}]={}\n", floor, meta.area_for_floor.at(floor));
            } else {
              // Maybe we should throw in this case?
              r.skip(4);
            }
            break;
          }

          default:
            // phosg::fwrite_fmt(stderr, "Trace: unhandled opcode at {:X}: {:04X} ({})\n", r.where() - code_offset, opcode, def->name);
            default_args = true;
        }

        if (default_args) {
          // Read and skip all immediate args, and invalidate any registers
          for (size_t arg_index = 0; arg_index < def->args.size(); arg_index++) {
            const auto& arg = def->args[arg_index];

            using Type = QuestOpcodeIndex::OpcodeDefinition::Argument::Type;
            switch (arg.type) {
              case Type::W_REG:
              case Type::W_REG32:
              case Type::RW_REG:
              case Type::RW_REG32: {
                uint32_t reg = use_args ? args_list.at(arg_index) : (arg.is_reg32_type() ? r.get_u32l() : r.get_u8());
                regs.invalidate(reg);
                break;
              }
              case Type::W_REG_TUPLE_FIXED:
              case Type::W_REG32_TUPLE_FIXED: {
                uint32_t reg = use_args ? args_list.at(arg_index) : (arg.is_reg32_type() ? r.get_u32l() : r.get_u8());
                regs.invalidate_sequence(reg, arg.effective_reg_count());
                break;
              }
              case Type::REG_SET_FIXED:
              case Type::REG32_SET_FIXED: {
                uint32_t reg = use_args ? args_list.at(arg_index) : (arg.is_reg32_type() ? r.get_u32l() : r.get_u8());
                // Only invalidate the registers that are modified
                for (const auto& sub_arg : arg.sub_args) {
                  if (sub_arg.is_output_arg()) {
                    regs.invalidate(reg);
                  }
                  reg++;
                }
                break;
              }
              case Type::I8:
              case Type::R_REG:
              case Type::R_REG_TUPLE_FIXED:
                r.skip(use_args ? 0 : 1);
                break;
              case Type::I16:
              case Type::LABEL16:
                r.skip(use_args ? 0 : 2);
                break;
              case Type::I32:
              case Type::FLOAT32:
              case Type::R_REG32:
              case Type::R_REG32_TUPLE_FIXED:
              case Type::LABEL32:
                r.skip(use_args ? 0 : 4);
                break;
              case Type::LABEL16_SET:
                if (use_args) {
                  throw std::logic_error("LABEL16_SET cannot be encoded with F_ARGS");
                }
                r.skip(r.get_u8() * 2);
                break;
              case Type::R_REG_SET:
                if (use_args) {
                  throw std::logic_error("R_REG_SET cannot be encoded with F_ARGS");
                }
                r.skip(r.get_u8());
                break;
              case Type::CSTRING:
                if (!use_args) {
                  if (uses_utf16(vmeta.version)) {
                    while (r.get_u16l()) {
                    }
                  } else {
                    while (r.get_u8()) {
                    }
                  }
                }
                break;
              default:
                throw std::logic_error("invalid argument type");
            }
          }
        }

        if (!(def->flags & F_PUSH_ARG)) {
          args_list.clear();
        }
      }
    } catch (const std::runtime_error& e) {
      // phosg::fwrite_fmt(stderr, "!!! Trace: function skipped: {}\n", e.what());
    }
  }
}

template <>
const char* phosg::name_for_enum<Arg::Type>(Arg::Type v) {
  switch (v) {
    case Arg::Type::LABEL16:
      return "LABEL16";
    case Arg::Type::LABEL16_SET:
      return "LABEL16_SET";
    case Arg::Type::LABEL32:
      return "LABEL32";
    case Arg::Type::R_REG:
      return "R_REG";
    case Arg::Type::W_REG:
      return "W_REG";
    case Arg::Type::RW_REG:
      return "RW_REG";
    case Arg::Type::R_REG_SET:
      return "R_REG_SET";
    case Arg::Type::R_REG32:
      return "R_REG32";
    case Arg::Type::W_REG32:
      return "W_REG32";
    case Arg::Type::RW_REG32:
      return "RW_REG32";
    case Arg::Type::REG_SET_FIXED:
      return "REG_SET_FIXED";
    case Arg::Type::REG32_SET_FIXED:
      return "REG32_SET_FIXED";
    case Arg::Type::R_REG_TUPLE_FIXED:
      return "R_REG_TUPLE_FIXED";
    case Arg::Type::R_REG32_TUPLE_FIXED:
      return "R_REG32_TUPLE_FIXED";
    case Arg::Type::W_REG_TUPLE_FIXED:
      return "W_REG_TUPLE_FIXED";
    case Arg::Type::W_REG32_TUPLE_FIXED:
      return "W_REG32_TUPLE_FIXED";
    case Arg::Type::I8:
      return "I8";
    case Arg::Type::I16:
      return "I16";
    case Arg::Type::I32:
      return "I32";
    case Arg::Type::FLOAT32:
      return "FLOAT32";
    case Arg::Type::CSTRING:
      return "CSTRING";
    default:
      throw std::runtime_error("Unknown argument type name");
  }
}

template <>
Arg::Type phosg::enum_for_name<Arg::Type>(const char* name) {
  if (!strcmp(name, "LABEL16")) {
    return Arg::Type::LABEL16;
  } else if (!strcmp(name, "LABEL16_SET")) {
    return Arg::Type::LABEL16_SET;
  } else if (!strcmp(name, "LABEL32")) {
    return Arg::Type::LABEL32;
  } else if (!strcmp(name, "R_REG")) {
    return Arg::Type::R_REG;
  } else if (!strcmp(name, "W_REG")) {
    return Arg::Type::W_REG;
  } else if (!strcmp(name, "RW_REG")) {
    return Arg::Type::RW_REG;
  } else if (!strcmp(name, "R_REG_SET")) {
    return Arg::Type::R_REG_SET;
  } else if (!strcmp(name, "R_REG32")) {
    return Arg::Type::R_REG32;
  } else if (!strcmp(name, "W_REG32")) {
    return Arg::Type::W_REG32;
  } else if (!strcmp(name, "RW_REG32")) {
    return Arg::Type::RW_REG32;
  } else if (!strcmp(name, "REG_SET_FIXED")) {
    return Arg::Type::REG_SET_FIXED;
  } else if (!strcmp(name, "REG32_SET_FIXED")) {
    return Arg::Type::REG32_SET_FIXED;
  } else if (!strcmp(name, "R_REG_TUPLE_FIXED")) {
    return Arg::Type::R_REG_TUPLE_FIXED;
  } else if (!strcmp(name, "R_REG32_TUPLE_FIXED")) {
    return Arg::Type::R_REG32_TUPLE_FIXED;
  } else if (!strcmp(name, "W_REG_TUPLE_FIXED")) {
    return Arg::Type::W_REG_TUPLE_FIXED;
  } else if (!strcmp(name, "W_REG32_TUPLE_FIXED")) {
    return Arg::Type::W_REG32_TUPLE_FIXED;
  } else if (!strcmp(name, "I8")) {
    return Arg::Type::I8;
  } else if (!strcmp(name, "I16")) {
    return Arg::Type::I16;
  } else if (!strcmp(name, "I32")) {
    return Arg::Type::I32;
  } else if (!strcmp(name, "FLOAT32")) {
    return Arg::Type::FLOAT32;
  } else if (!strcmp(name, "CSTRING")) {
    return Arg::Type::CSTRING;
  } else {
    throw std::runtime_error("Unknown argument type name");
  }
}

template <>
const char* phosg::name_for_enum<Arg::DataType>(Arg::DataType v) {
  switch (v) {
    case Arg::DataType::NONE:
      return "NONE";
    case Arg::DataType::FLOAT:
      return "FLOAT";
    case Arg::DataType::SCRIPT:
      return "SCRIPT";
    case Arg::DataType::DATA:
      return "DATA";
    case Arg::DataType::CSTRING:
      return "CSTRING";
    case Arg::DataType::PLAYER_STATS:
      return "PLAYER_STATS";
    case Arg::DataType::PLAYER_VISUAL_CONFIG:
      return "PLAYER_VISUAL_CONFIG";
    case Arg::DataType::RESIST_DATA:
      return "RESIST_DATA";
    case Arg::DataType::ATTACK_DATA:
      return "ATTACK_DATA";
    case Arg::DataType::MOVEMENT_DATA:
      return "MOVEMENT_DATA";
    case Arg::DataType::IMAGE_DATA:
      return "IMAGE_DATA";
    case Arg::DataType::VECTOR4F_LIST:
      return "VECTOR4F_LIST";
    default:
      throw std::runtime_error("Invalid argument data type");
  }
}

template <>
Arg::DataType phosg::enum_for_name<Arg::DataType>(const char* name) {
  if (!strcmp(name, "NONE")) {
    return Arg::DataType::NONE;
  } else if (!strcmp(name, "FLOAT")) {
    return Arg::DataType::FLOAT;
  } else if (!strcmp(name, "SCRIPT")) {
    return Arg::DataType::SCRIPT;
  } else if (!strcmp(name, "DATA")) {
    return Arg::DataType::DATA;
  } else if (!strcmp(name, "CSTRING")) {
    return Arg::DataType::CSTRING;
  } else if (!strcmp(name, "PLAYER_STATS")) {
    return Arg::DataType::PLAYER_STATS;
  } else if (!strcmp(name, "PLAYER_VISUAL_CONFIG")) {
    return Arg::DataType::PLAYER_VISUAL_CONFIG;
  } else if (!strcmp(name, "RESIST_DATA")) {
    return Arg::DataType::RESIST_DATA;
  } else if (!strcmp(name, "ATTACK_DATA")) {
    return Arg::DataType::ATTACK_DATA;
  } else if (!strcmp(name, "MOVEMENT_DATA")) {
    return Arg::DataType::MOVEMENT_DATA;
  } else if (!strcmp(name, "IMAGE_DATA")) {
    return Arg::DataType::IMAGE_DATA;
  } else if (!strcmp(name, "VECTOR4F_LIST")) {
    return Arg::DataType::VECTOR4F_LIST;
  } else {
    throw std::runtime_error("Unknown argument data type name");
  }
}
