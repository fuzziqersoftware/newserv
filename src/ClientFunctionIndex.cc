#include "ClientFunctionIndex.hh"

#include <stdio.h>
#include <string.h>

#include <filesystem>
#include <phosg/Filesystem.hh>
#include <phosg/Hash.hh>
#include <phosg/Time.hh>
#include <stdexcept>

#include <resource_file/Emulators/PPC32Emulator.hh>
#include <resource_file/Emulators/SH4Emulator.hh>
#include <resource_file/Emulators/X86Emulator.hh>

#include "CommandFormats.hh"
#include "CommonFileFormats.hh"
#include "Compression.hh"
#include "Loggers.hh"

using Arch = ClientFunctionIndex::Function::Architecture;

const char* name_for_architecture(Arch arch) {
  switch (arch) {
    case Arch::SH4:
      return "SH-4";
    case Arch::POWERPC:
      return "PowerPC";
    case Arch::X86:
      return "x86";
    default:
      throw std::logic_error("invalid architecture");
  }
}

SpecificVersion specific_version_for_architecture(Arch arch) {
  switch (arch) {
    case Arch::SH4:
      return SpecificVersion::ANY_SH4;
    case Arch::POWERPC:
      return SpecificVersion::ANY_PPC;
    case Arch::X86:
      return SpecificVersion::ANY_X86;
    default:
      throw std::logic_error("invalid architecture");
  }
}

Arch architecture_for_specific_version(SpecificVersion specific_version) {
  if (specific_version == SpecificVersion::ANY_SH4) {
    return Arch::SH4;
  } else if (specific_version == SpecificVersion::ANY_PPC) {
    return Arch::POWERPC;
  } else if (specific_version == SpecificVersion::ANY_X86) {
    return Arch::X86;
  } else if (specific_version_is_dc(specific_version)) {
    return Arch::SH4;
  } else if (specific_version_is_gc(specific_version)) {
    return Arch::POWERPC;
  } else {
    return Arch::X86;
  }
}

static inline std::string cache_key(const std::string& name, SpecificVersion specific_version) {
  return std::format("{}-{}", name, str_for_specific_version(specific_version));
}

template <typename T>
const T& get_with_sv_fallback(
    const std::unordered_map<std::string, T>& index, const std::string& name, SpecificVersion specific_version) {
  try {
    return index.at(cache_key(name, specific_version));
  } catch (const std::out_of_range&) {
  }
  SpecificVersion arch_specific_version = specific_version_for_architecture(architecture_for_specific_version(
      specific_version));
  if (arch_specific_version != specific_version) {
    try {
      return index.at(cache_key(name, arch_specific_version));
    } catch (const std::out_of_range&) {
    }
  }
  return index.at(name);
}

template <bool BE>
std::string ClientFunctionIndex::Function::generate_client_command_t(
    const std::unordered_map<std::string, uint32_t>& label_writes,
    const void* suffix_data,
    size_t suffix_size,
    uint32_t override_relocations_offset) const {
  using FooterT = RELFileFooterT<BE>;

  FooterT footer;
  footer.num_relocations = this->relocation_deltas.size();
  footer.unused1.clear(0);
  footer.root_offset = this->entrypoint_offset_offset;
  footer.unused2.clear(0);

  phosg::StringWriter w;
  if (!label_writes.empty()) {
    std::string modified_code = this->code;
    for (const auto& it : label_writes) {
      size_t offset = this->label_offsets.at(it.first);
      if (offset > modified_code.size() - 4) {
        throw std::runtime_error("label out of range");
      }
      *reinterpret_cast<U32T<FooterT::IsBE>*>(modified_code.data() + offset) = it.second;
    }
    w.write(modified_code);
  } else {
    w.write(this->code);
  }
  if (suffix_size) {
    w.write(suffix_data, suffix_size);
  }
  while (w.size() & 3) {
    w.put_u8(0);
  }

  footer.relocations_offset = w.size();

  // Always write at least 4 bytes even if there are no relocations
  if (this->relocation_deltas.empty()) {
    w.put_u32(0);
  }

  if (override_relocations_offset) {
    footer.relocations_offset = override_relocations_offset;
  } else {
    for (uint16_t delta : this->relocation_deltas) {
      w.put<U16T<FooterT::IsBE>>(delta);
    }
    if (this->relocation_deltas.size() & 1) {
      w.put_u16(0);
    }
  }

  w.put(footer);
  return std::move(w.str());
}

std::string ClientFunctionIndex::Function::generate_client_command(
    const std::unordered_map<std::string, uint32_t>& label_writes,
    const void* suffix_data,
    size_t suffix_size,
    uint32_t override_relocations_offset) const {
  if (this->is_big_endian()) {
    return this->generate_client_command_t<true>(label_writes, suffix_data, suffix_size, override_relocations_offset);
  } else if ((this->arch == Architecture::X86) || (this->arch == Architecture::SH4)) {
    return this->generate_client_command_t<false>(label_writes, suffix_data, suffix_size, override_relocations_offset);
  } else {
    throw std::logic_error("invalid architecture");
  }
}

std::unordered_map<SpecificVersion, std::string> ClientFunctionIndex::preprocess_function_code(
    const std::string& text) {
  std::unordered_set<SpecificVersion> all_specific_versions;
  struct Line {
    std::string text;
    std::unordered_map<SpecificVersion, size_t> new_specific_versions; // Nonempty iff line is a .versions directive
    bool enable_all_versions = false;
  };

  std::vector<Line> lines;
  for (auto& line_text : phosg::split(text, '\n')) {
    auto& line = lines.emplace_back();
    line.text = std::move(line_text);

    std::string stripped_line = line.text;
    phosg::strip_whitespace(stripped_line);

    if (stripped_line == ".all_versions") {
      line.enable_all_versions = true;
    } else if (stripped_line.starts_with(".versions ")) {
      for (auto& vers_token : phosg::split(stripped_line.substr(10), ' ')) {
        phosg::strip_whitespace(vers_token);
        if (!vers_token.empty()) {
          SpecificVersion specific_version = specific_version_for_str(vers_token);
          size_t version_index = line.new_specific_versions.size();
          all_specific_versions.emplace(specific_version);
          line.new_specific_versions.emplace(specific_version, version_index);
        }
      }
    }
  }

  static const std::string empty_str = "";

  std::unordered_map<SpecificVersion, std::string> ret;
  for (SpecificVersion specific_version : all_specific_versions) {
    std::deque<std::string> version_lines;
    bool include_current_line = true;
    size_t current_vers_index = all_specific_versions.size();
    for (size_t line_znum = 0; line_znum < lines.size(); line_znum++) {
      const auto& line = lines[line_znum];

      if (line.enable_all_versions) {
        include_current_line = true;
        current_vers_index = all_specific_versions.size();
        version_lines.emplace_back(empty_str);

      } else if (!line.new_specific_versions.empty()) {
        auto it = line.new_specific_versions.find(specific_version);
        if (it == line.new_specific_versions.end()) {
          include_current_line = false;
          current_vers_index = all_specific_versions.size();
        } else {
          include_current_line = true;
          current_vers_index = it->second;
        }
        version_lines.emplace_back(empty_str);

      } else if (!include_current_line) {
        version_lines.emplace_back(empty_str);

      } else {
        std::string line_text = line.text;
        size_t vers_offset = line_text.find("<VERS ");
        while (vers_offset != std::string::npos) {
          size_t end_offset = line_text.find('>', vers_offset + 6);
          if (end_offset == std::string::npos) {
            throw std::runtime_error(std::format("(version {}) (line {}) unterminated <VERS> replacement",
                str_for_specific_version(specific_version), line_znum + 1));
          }
          auto tokens = phosg::split(line_text.substr(vers_offset + 6, end_offset - vers_offset - 6), ' ');
          if (current_vers_index >= tokens.size()) {
            throw std::runtime_error(std::format("(version {}) (line {}) invalid <VERS> replacement",
                str_for_specific_version(specific_version), line_znum + 1));
          }
          line_text = line_text.substr(0, vers_offset) + tokens[current_vers_index] + line_text.substr(end_offset + 1);
          vers_offset = line_text.find("<VERS ");
        }
        version_lines.emplace_back(std::move(line_text));
      }
    }

    ret.emplace(specific_version, phosg::join(version_lines, "\n"));
  }

  return ret;
}

ClientFunctionIndex::ClientFunctionIndex(const std::string& root_dir, bool raise_on_any_failure) {
  std::map<std::string, std::string> source_files;
  std::function<void(const std::string&)> add_directory = [&](const std::string& dir) -> void {
    for (const auto& item : std::filesystem::directory_iterator(dir)) {
      std::string item_name = item.path().filename().string();
      std::string item_path = dir.ends_with("/") ? (dir + item_name) : (dir + "/" + item_name);
      if (std::filesystem::is_directory(item_path)) {
        add_directory(item_path);
      } else if (item_path.ends_with(".s") && std::filesystem::is_regular_file(item_path)) {
        client_functions_log.debug_f("Adding {} from {}", item_name, item_path);
        if (!source_files.emplace(item_name, phosg::load_file(item_path)).second) {
          throw std::runtime_error(std::format("Duplicate source filename: {}", item_name));
        }
      } else if (item_path.ends_with(".bin") && std::filesystem::is_regular_file(item_path)) {
        client_functions_log.debug_f("Adding {} from {}", item_name, item_path);
        if (!source_files.emplace(item_name, phosg::load_file(item_path)).second) {
          throw std::runtime_error(std::format("Duplicate binary filename: {}", item_name));
        }
      } else {
        client_functions_log.debug_f("Ignoring {}", item_path);
      }
    }
  };
  add_directory(root_dir);

  client_functions_log.debug_f("Compiling {} source files", source_files.size());
  std::unordered_map<std::string, std::string> include_cache;
  uint32_t last_menu_item_id = 0;
  for (const auto& [source_filename, source] : source_files) {
    if (!source_filename.ends_with(".s")) {
      client_functions_log.debug_f("Skipping root compile for {} because it is not a .s file", source_filename);
      continue;
    }
    if (source_filename.ends_with(".inc.s")) {
      client_functions_log.debug_f("Skipping root compile for {} because it is an include", source_filename);
      continue;
    }

    std::unordered_map<SpecificVersion, std::string> preprocessed;
    try {
      preprocessed = this->preprocess_function_code(source);
    } catch (const std::exception& e) {
      if (raise_on_any_failure) {
        throw std::runtime_error(std::format("({} preprocessing) {}", source_filename, e.what()));
      }
      client_functions_log.warning_f("Failed to preprocess file {}: {}", source_filename, e.what());
      continue;
    }

    for (const auto& [specific_version, source] : preprocessed) {
      std::shared_ptr<Function> fn = std::make_shared<Function>();
      fn->short_name = source_filename.substr(0, source_filename.size() - 2);
      fn->specific_version = specific_version;
      fn->menu_item_id = ++last_menu_item_id;
      fn->arch = architecture_for_specific_version(fn->specific_version);

      try {
        std::unordered_set<std::string> get_include_stack;
        std::function<std::string(const std::string&, SpecificVersion)> get_include_for_sv = [&include_cache, &source_files, &get_include_stack, &get_include_for_sv](const std::string& name, SpecificVersion specific_version) -> std::string {
          try {
            return get_with_sv_fallback(include_cache, name, specific_version);
          } catch (const std::out_of_range&) {
          }
          if (client_functions_log.should_log(phosg::LogLevel::L_DEBUG)) {
            client_functions_log.debug_f("({}) Include {}-{} needs to be compiled",
                get_include_stack.size(), name, str_for_specific_version(specific_version));
          }

          auto it = source_files.find(name + ".inc.s");
          if (it != source_files.end()) {
            if (!get_include_stack.emplace(name).second) {
              throw std::runtime_error("Mutual recursion between includes: " + name);
            }
            auto preprocessed = ClientFunctionIndex::preprocess_function_code(it->second);
            for (const auto& [include_specific_version, include_source] : preprocessed) {
              ResourceDASM::AssembleResult ret;
              auto get_include = std::bind(get_include_for_sv, std::placeholders::_1, include_specific_version);
              switch (architecture_for_specific_version(include_specific_version)) {
                case Arch::POWERPC:
                  ret = ResourceDASM::PPC32Emulator::assemble(include_source, get_include);
                  break;
                case Arch::X86:
                  ret = ResourceDASM::X86Emulator::assemble(include_source, get_include);
                  break;
                case Arch::SH4:
                  ret = ResourceDASM::SH4Emulator::assemble(include_source, get_include);
                  break;
                default:
                  throw std::runtime_error("unknown architecture");
              }
              if (client_functions_log.should_log(phosg::LogLevel::L_DEBUG)) {
                client_functions_log.debug_f("({}) Compiled include {}-{}",
                    get_include_stack.size(), name, str_for_specific_version(include_specific_version));
              }
              include_cache.emplace(cache_key(name, include_specific_version), std::move(ret.code));
            }
            get_include_stack.erase(name);

          } else {
            it = source_files.find(name + ".inc.bin");
            if (it != source_files.end()) {
              include_cache.emplace(name, it->second).first->second;
              client_functions_log.debug_f("({}) Cached binary include {}", get_include_stack.size(), name);
            }
          }

          try {
            return get_with_sv_fallback(include_cache, name, specific_version);
          } catch (const std::out_of_range&) {
          }
          throw std::runtime_error(std::format(
              "Data not found for include {} ({})", name, str_for_specific_version(specific_version)));
        };

        try {
          ResourceDASM::AssembleResult assembled;
          auto get_include = std::bind(get_include_for_sv, std::placeholders::_1, specific_version);
          switch (fn->arch) {
            case Arch::POWERPC:
              assembled = ResourceDASM::PPC32Emulator::assemble(source, get_include);
              break;
            case Arch::X86:
              assembled = ResourceDASM::X86Emulator::assemble(source, get_include);
              break;
            case Arch::SH4:
              assembled = ResourceDASM::SH4Emulator::assemble(source, get_include);
              break;
            default:
              throw std::runtime_error("invalid architecture");
          }

          fn->code = std::move(assembled.code);
          fn->label_offsets = std::move(assembled.label_offsets);
          for (const auto& [key, value] : assembled.metadata_keys) {
            if (key == "visibility") {
              if (value == "hidden") {
                fn->visibility = Function::Visibility::DEBUG_ONLY;
              } else if (value == "cheat") {
                fn->visibility = Function::Visibility::CHAT_COMMAND_ONLY_WITH_CHEAT_MODE;
              } else if (value == "chat") {
                fn->visibility = Function::Visibility::CHAT_COMMAND_ONLY;
              } else if (value == "menu") {
                fn->visibility = Function::Visibility::PATCHES_MENU_ONLY;
              } else if (value == "all") {
                fn->visibility = Function::Visibility::PATCHES_MENU_AND_CHAT_COMMAND;
              } else {
                throw std::runtime_error("Invalid visibility value");
              }
            } else if (key == "key") {
              fn->short_name = value;
            } else if (key == "name") {
              fn->long_name = value;
            } else if (key == "description") {
              fn->description = value;
            } else if (key == "client_flag") {
              fn->client_flag = stoull(value, nullptr, 0);
            } else if (key == "show_return_value") {
              fn->show_return_value = true;
            } else {
              throw std::runtime_error("unknown metadata key: " + key);
            }
          }

          try {
            fn->entrypoint_offset_offset = fn->label_offsets.at("entry_ptr");
          } catch (const std::out_of_range&) {
            throw std::runtime_error("code does not contain entry_ptr label");
          }

          std::set<uint32_t> reloc_indexes;
          for (const auto& it : fn->label_offsets) {
            if (it.first.starts_with("reloc")) {
              reloc_indexes.emplace(it.second / 4);
            }
          }
          uint32_t prev_index = 0;
          for (const auto& it : reloc_indexes) {
            uint32_t delta = it - prev_index;
            if (delta > 0xFFFF) {
              throw std::runtime_error("relocation delta too far away");
            }
            fn->relocation_deltas.emplace_back(delta);
            prev_index = it;
          }

        } catch (const std::exception& e) {
          if (raise_on_any_failure) {
            throw;
          }
          client_functions_log.warning_f("Failed to compile function {} ({}): {}",
              fn->short_name, str_for_specific_version(specific_version), e.what());
        }

        auto key = cache_key(fn->short_name, specific_version);
        if (!this->all_functions.emplace(key, fn).second) {
          throw std::runtime_error("Duplicate function key: " + key);
        }
        this->functions_by_specific_version[specific_version].emplace(key, fn);
        this->functions_by_menu_item_id.emplace(fn->menu_item_id, fn);

        client_functions_log.debug_f("Compiled function {} ({}; {}; {})",
            fn->short_name, str_for_specific_version(fn->specific_version), name_for_architecture(fn->arch),
            phosg::name_for_enum(fn->visibility));
      } catch (const std::exception& e) {
        throw std::runtime_error(std::format(
            "({}-{}) {}", fn->short_name, str_for_specific_version(specific_version), e.what()));
      }
    }
  }
}

std::shared_ptr<const Menu> ClientFunctionIndex::patch_switches_menu(
    SpecificVersion specific_version,
    const std::unordered_set<std::string>& server_auto_patches_enabled,
    const std::unordered_set<std::string>& client_auto_patches_enabled) const {
  auto ret = std::make_shared<Menu>(MenuID::PATCH_SWITCHES, "Patches");
  ret->items.emplace_back(PatchesMenuItemID::GO_BACK, "Go back", "Return to the\nmain menu", 0);

  auto map_it = this->functions_by_specific_version.find(specific_version);
  if (map_it != this->functions_by_specific_version.end()) {
    for (auto [name, fn] : map_it->second) {
      if (fn->appears_in_patches_menu() && !server_auto_patches_enabled.count(fn->short_name)) {
        std::string item_text;
        item_text.push_back(client_auto_patches_enabled.count(fn->short_name) ? '*' : '-');
        item_text += fn->long_name.empty() ? fn->short_name : fn->long_name;
        ret->items.emplace_back(
            fn->menu_item_id, item_text, fn->description, MenuItem::Flag::REQUIRES_SEND_FUNCTION_CALL_RUNS_CODE);
      }
    }
  }
  return ret;
}

bool ClientFunctionIndex::patch_menu_empty(SpecificVersion specific_version) const {
  uint32_t mask = specific_version_is_indeterminate(specific_version) ? 0xFF000000 : 0xFFFFFFFF;
  SpecificVersion key = mask_specific_version(specific_version, mask);
  auto it = this->functions_by_specific_version.lower_bound(key);
  return ((it == this->functions_by_specific_version.end()) || (mask_specific_version(it->first, mask) != key));
}

std::shared_ptr<const ClientFunctionIndex::Function> ClientFunctionIndex::get(
    const std::string& name, SpecificVersion specific_version) const {
  return get_with_sv_fallback(this->all_functions, name, specific_version);
}

std::shared_ptr<const ClientFunctionIndex::Function> ClientFunctionIndex::get(
    const std::string& name, Arch arch) const {
  return get_with_sv_fallback(this->all_functions, name, specific_version_for_architecture(arch));
}

std::shared_ptr<const ClientFunctionIndex::Function> ClientFunctionIndex::get(const std::string& name) const {
  return this->all_functions.at(name);
}

std::shared_ptr<const ClientFunctionIndex::Function> ClientFunctionIndex::get_by_menu_item_id(
    uint32_t menu_item_id) const {
  return this->functions_by_menu_item_id.at(menu_item_id);
}

void ClientFunctionIndex::print_version_table(FILE* stream) const {
  const auto& specific_version_order = ::specific_version_order();
  std::set<SpecificVersion> known_specific_versions{specific_version_order.begin(), specific_version_order.end()};

  std::map<std::string, std::set<SpecificVersion>> functions_present;
  std::set<SpecificVersion> extra_specific_versions;
  size_t name_chars = 0;
  for (const auto& [_, fn] : this->all_functions) {
    functions_present[fn->short_name].emplace(fn->specific_version);
    if (!known_specific_versions.count(fn->specific_version)) {
      extra_specific_versions.emplace(fn->specific_version);
    }
    name_chars = std::max<size_t>(name_chars, fn->short_name.size());
  }

  if (!extra_specific_versions.empty()) {
    phosg::fwrite_fmt(stream, "Warning: some specific_versions are not in the canonical set\n");
  }

  phosg::fwrite_fmt(stream, "{:{}}", "", name_chars);
  for (SpecificVersion specific_version : specific_version_order) {
    phosg::fwrite_fmt(stream, " {}", str_for_specific_version(specific_version));
  }
  for (SpecificVersion specific_version : extra_specific_versions) {
    phosg::fwrite_fmt(stream, " {}", str_for_specific_version(specific_version));
  }
  fputc('\n', stream);

  for (const auto& [short_name, specific_versions] : functions_present) {
    phosg::fwrite_fmt(stream, "{:<{}}", short_name, name_chars);
    for (SpecificVersion specific_version : specific_version_order) {
      phosg::fwritex(stream, specific_versions.count(specific_version) ? " ****" : "     ");
    }
    for (SpecificVersion specific_version : extra_specific_versions) {
      phosg::fwritex(stream, specific_versions.count(specific_version) ? " ****" : "     ");
    }
    fputc('\n', stream);
  }
}

SpecificVersion specific_version_for_gc_header_checksum(uint32_t header_checksum) {
  static const std::unordered_map<uint32_t, SpecificVersion> checksum_to_specific_version{
      {0x5E4EFC66, SpecificVersion::GC_NTE},
      {0x3ECF9AA9, SpecificVersion::GC_V3_JP_12},
      {0x49C8AA3F, SpecificVersion::GC_V3_JP_13},
      {0xD7AC3F9C, SpecificVersion::GC_V3_JP_14},
      {0xA0AB0F0A, SpecificVersion::GC_V3_JP_15},
      {0x52916C54, SpecificVersion::GC_V3_US_10},
      {0x25965CC2, SpecificVersion::GC_V3_US_11},
      {0xBC9F0D78, SpecificVersion::GC_V3_US_12},
      {0xFA9174A6, SpecificVersion::GC_V3_EU},
      {0x2A5A3E86, SpecificVersion::GC_EP3_NTE},
      {0xA4D53965, SpecificVersion::GC_EP3_JP},
      {0x2685AEB4, SpecificVersion::GC_EP3_US},
      {0x8E85B646, SpecificVersion::GC_EP3_EU},
  };
  return checksum_to_specific_version.at(header_checksum);
}

template <>
const char* phosg::name_for_enum<ClientFunctionIndex::Function::Visibility>(
    ClientFunctionIndex::Function::Visibility vis) {
  switch (vis) {
    case ClientFunctionIndex::Function::Visibility::DEBUG_ONLY:
      return "DEBUG_ONLY";
    case ClientFunctionIndex::Function::Visibility::CHAT_COMMAND_ONLY_WITH_CHEAT_MODE:
      return "CHAT_COMMAND_ONLY_WITH_CHEAT_MODE";
    case ClientFunctionIndex::Function::Visibility::CHAT_COMMAND_ONLY:
      return "CHAT_COMMAND_ONLY";
    case ClientFunctionIndex::Function::Visibility::PATCHES_MENU_ONLY:
      return "PATCHES_MENU_ONLY";
    case ClientFunctionIndex::Function::Visibility::PATCHES_MENU_AND_CHAT_COMMAND:
      return "PATCHES_MENU_AND_CHAT_COMMAND";
    default:
      throw std::logic_error("Invalid client function visibility");
  }
}
