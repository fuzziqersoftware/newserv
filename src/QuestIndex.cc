#include "QuestIndex.hh"

#include <algorithm>
#include <filesystem>
#include <limits>
#include <mutex>
#include <phosg/Encoding.hh>
#include <phosg/Filesystem.hh>
#include <phosg/Hash.hh>
#include <phosg/Random.hh>
#include <phosg/Strings.hh>
#include <phosg/Tools.hh>
#include <string>
#include <unordered_map>

#include "CommandFormats.hh"
#include "Compression.hh"
#include "Loggers.hh"
#include "PSOEncryption.hh"
#include "QuestScript.hh"
#include "SaveFileFormats.hh"
#include "Text.hh"

QuestFile::QuestFile(
    const std::filesystem::path& source_path,
    std::string&& data,
    const QuestOpcodeIndex& opcode_index,
    Version override_version,
    Language override_language)
    : source_path(source_path), filename_version(override_version), filename_language(override_language) {
  std::string collection_path_str = phosg::tolower(this->source_path.string());

  if (collection_path_str.ends_with(".dec")) {
    collection_path_str.resize(collection_path_str.size() - 4);
  }

  if (collection_path_str.ends_with(".txt")) {
    this->encoding = Encoding::TEXT;
    collection_path_str.resize(collection_path_str.size() - 4);
  } else if (collection_path_str.ends_with(".gci")) {
    this->encoding = Encoding::GCI;
    collection_path_str.resize(collection_path_str.size() - 4);
  } else if (collection_path_str.ends_with(".vms")) {
    this->encoding = Encoding::VMS;
    collection_path_str.resize(collection_path_str.size() - 4);
  } else if (collection_path_str.ends_with(".dlq")) {
    this->encoding = Encoding::DLQ;
    collection_path_str.resize(collection_path_str.size() - 4);
  }

  Encoding default_encoding = Encoding::PRS;
  if (collection_path_str.ends_with(".bin")) {
    this->type = Type::BIN;
    collection_path_str.resize(collection_path_str.size() - 4);
  } else if (collection_path_str.ends_with(".bind")) {
    if (this->encoding != Encoding::UNKNOWN) {
      throw std::runtime_error("Invalid combination of file type and encoding: " + this->source_path.string());
    }
    this->type = Type::BIN;
    this->encoding = Encoding::NONE;
    collection_path_str.resize(collection_path_str.size() - 5);
  } else if (collection_path_str.ends_with(".dat")) {
    this->type = Type::DAT;
    collection_path_str.resize(collection_path_str.size() - 4);
  } else if (collection_path_str.ends_with(".datd")) {
    if (this->encoding != Encoding::UNKNOWN) {
      throw std::runtime_error("Invalid combination of file type and encoding: " + this->source_path.string());
    }
    this->type = Type::DAT;
    this->encoding = Encoding::NONE;
    collection_path_str.resize(collection_path_str.size() - 5);
  } else if (collection_path_str.ends_with(".pvr")) {
    this->type = Type::PVR;
    this->encoding = Encoding::NONE;
    collection_path_str.resize(collection_path_str.size() - 4);
  } else if (collection_path_str.ends_with(".json")) {
    default_encoding = Encoding::NONE;
    this->type = Type::JSON;
    collection_path_str.resize(collection_path_str.size() - 5);
  } else {
    this->encoding = Encoding::NONE;
    this->type = Type::UNKNOWN;
    return; // Nothing to parse/decode
  }
  if (this->encoding == Encoding::UNKNOWN) {
    this->encoding = default_encoding;
  }

  std::array<std::string, 8> language_suffixes{"-j", "-e", "-g", "-f", "-s", "-b", "-t", "-k"};
  std::array<std::string, NUM_NON_PATCH_VERSIONS> version_suffixes{
      // NTE 11/2k  DC_V1  DC_V2  PC_NTE  PC_V2  GC_NTE  GC_V3  GC3NTE   GC_EP3  XB_V3  BB_V4
      "-dn", "-dp", "-d1", "-dc", "-pcn", "-pc", "-gcn", "-gc", "-gc3t", "-gc3", "-xb", "-bb"};
  static_assert(NUM_NON_PATCH_VERSIONS == 12, "Don't forget to update the quest version collection_path_str tokens");

  // Language suffix always comes last, so parse it first
  if (this->filename_language == Language::UNKNOWN) {
    for (size_t z = 0; z < language_suffixes.size(); z++) {
      if (collection_path_str.ends_with(language_suffixes[z])) {
        this->filename_language = static_cast<Language>(z);
        collection_path_str.resize(collection_path_str.size() - language_suffixes[z].size());
        break;
      }
    }
  }
  if (this->filename_version == Version::UNKNOWN) {
    for (size_t z = 0; z < version_suffixes.size(); z++) {
      if (collection_path_str.ends_with(version_suffixes[z])) {
        this->filename_version = static_cast<Version>(z + NUM_PATCH_VERSIONS);
        collection_path_str.resize(collection_path_str.size() - version_suffixes[z].size());
        break;
      }
    }
  }

  this->collection_path = collection_path_str;

  auto collection_name = this->collection_path.filename().string();
  size_t first_numeric = collection_name.find_first_of("0123456789");
  this->filename_quest_number = (first_numeric == std::string::npos)
      ? phosg::fnv1a32(collection_name)
      : strtoll(collection_name.c_str() + first_numeric, nullptr, 10);

  // Decode the encoding (or, in the case of TEXT, assemble the script). At least one of this->compressed and
  // this->decompressed must be populated by this logic; gmeta and vmeta may also be populated if available here
  std::unique_ptr<QuestGlobalMetadata> gmeta;
  std::unique_ptr<QuestVariantMetadata> vmeta;
  switch (this->encoding) {
    case Encoding::NONE:
    case Encoding::PRS:
      break;
    case Encoding::TEXT: {
      if (this->type != Type::BIN) {
        throw std::runtime_error("Only scripts may be encoded in text format");
      }
      std::string include_dir{this->source_path.parent_path().string()};
      auto assembled = std::make_shared<AssembledQuestScript>(assemble_quest_script(
          opcode_index,
          data,
          {include_dir, "system/quests/includes"},
          {include_dir, "system/quests/includes", "system/client-functions/System"}));
      data = std::move(assembled->data);
      gmeta = std::make_unique<QuestGlobalMetadata>(std::move(assembled->gmeta));
      vmeta = std::make_unique<QuestVariantMetadata>(std::move(assembled->vmeta));
      this->encoding = Encoding::NONE;
      break;
    }
    case Encoding::GCI:
      data = decode_gci_data(data);
      this->encoding = Encoding::PRS;
      break;
    case Encoding::VMS:
      data = decode_vms_data(data);
      this->encoding = Encoding::PRS;
      break;
    case Encoding::DLQ:
      data = decode_dlq_data(data);
      this->encoding = Encoding::PRS;
      break;
    default:
      throw std::logic_error("Invalid quest file encoding");
  }

  // Work around client quest download bug (see 13 description in CommandFormats.hh for details)
  if (((data.size() & 0x3FF) == 0) &&
      (this->encoding == Encoding::PRS) &&
      ((this->type == Type::BIN) || (this->type == Type::DAT) || (this->type == Type::PVR))) {
    data.push_back(0);
  }
  this->data = std::make_shared<std::string>(std::move(data));

  switch (this->type) {
    case Type::PVR:
      this->ensure_compressed();
      break;
    case Type::BIN: {
      // If the quest was assembled, the metadata should already be available; if not, compute it from the script data
      if (!gmeta || !vmeta) {
        std::string temp_decompressed;
        const std::string* effective_decompressed;
        if (this->encoding == Encoding::PRS) {
          temp_decompressed = prs_decompress(*this->data);
          effective_decompressed = &temp_decompressed;
        } else {
          effective_decompressed = this->data.get();
        }
        gmeta = std::make_unique<QuestGlobalMetadata>();
        vmeta = std::make_unique<QuestVariantMetadata>();
        populate_quest_metadata_from_script(
            opcode_index,
            *gmeta,
            *vmeta,
            effective_decompressed->data(),
            effective_decompressed->size(),
            this->filename_quest_number,
            this->filename_version,
            this->filename_language);
      }
      this->ensure_compressed();
      break;
    }
    case Type::DAT: {
      std::shared_ptr<const std::string> decompressed = (this->encoding == Encoding::PRS)
          ? std::make_shared<std::string>(prs_decompress(*this->data))
          : this->data;
      this->map_file = std::make_shared<MapFile>(decompressed);
      this->ensure_compressed();
      break;
    }
    case Type::JSON:
      this->ensure_decompressed();
      this->json = phosg::JSON::parse(*this->data);
      break;
    default:
      throw std::logic_error("Invalid quest file type");
  }
  this->gmeta = std::move(gmeta);
  this->vmeta = std::move(vmeta);
}

void QuestFile::ensure_compressed() {
  if (this->encoding == Encoding::NONE) {
    auto new_data = prs_compress_optimal(*this->data);
    if (((new_data.size() & 0x3FF) == 0) &&
        ((this->type == Type::BIN) || (this->type == Type::DAT) || (this->type == Type::PVR))) {
      new_data.push_back(0);
    }
    this->data = std::make_shared<std::string>(std::move(new_data));
    this->encoding = Encoding::PRS;
  } else if (this->encoding != Encoding::PRS) {
    throw std::logic_error("Quest file data was not decoded prior to commit");
  }
}

void QuestFile::ensure_decompressed() {
  if (this->encoding == Encoding::PRS) {
    auto new_data = prs_decompress(*this->data);
    this->data = std::make_shared<std::string>(std::move(new_data));
    this->encoding = Encoding::NONE;
  } else if (this->encoding != Encoding::NONE) {
    throw std::logic_error("Quest file data was not decoded prior to commit");
  }
}

void QuestFile::print_info(FILE* stream) const {
  size_t decompressed_size;
  if (this->encoding == Encoding::PRS) {
    decompressed_size = prs_decompress_size(*this->data);
  } else if (this->encoding == Encoding::NONE) {
    decompressed_size = this->data->size();
  } else {
    throw std::runtime_error("QuestFile encoding is not NONE or PRS after construction");
  }
  phosg::fwrite_fmt(stream, "Source: {}\n", this->source_path.string());
  phosg::fwrite_fmt(stream, "Collection: {}\n", this->collection_path.string());
  phosg::fwrite_fmt(stream, "Filename quest number: {}\n", this->filename_quest_number);
  phosg::fwrite_fmt(stream, "Filename version: {}\n", phosg::name_for_enum(this->filename_version));
  phosg::fwrite_fmt(stream, "Filename language: {}\n", phosg::name_for_enum(this->filename_language));
  phosg::fwrite_fmt(stream, "Decompressed size: {} ({})\n", decompressed_size, phosg::format_size(decompressed_size));
  if (this->type == QuestFile::Type::BIN) {
    phosg::fwrite_fmt(stream, "Name: {}\n", this->vmeta->name);
  }
}

void Quest::Variant::set_bin_file(const QuestFile& qf) {
  if (!qf.data) {
    throw std::logic_error("Cannot add bin file with no data");
  }
  if (!qf.vmeta) {
    throw std::logic_error("Cannot add bin file with no vmeta");
  }
  if (this->bin_data) {
    throw std::runtime_error("Multiple bin files added to the same quest variant");
  }
  this->bin_source_path = qf.source_path;
  this->bin_data = qf.data;
  this->vmeta = *qf.vmeta;
}

void Quest::Variant::set_dat_file(const QuestFile& qf) {
  if (!qf.data) {
    throw std::logic_error("Cannot add dat file with no data");
  }
  if (!qf.map_file) {
    throw std::logic_error("Cannot add dat file with no map file");
  }
  if (this->dat_data) {
    throw std::runtime_error("Multiple dat files added to the same quest variant");
  }
  this->dat_source_path = qf.source_path;
  this->dat_data = qf.data;
  this->map_file = qf.map_file;
}

void Quest::Variant::set_pvr_file(const QuestFile& qf) {
  if (!qf.data) {
    throw std::logic_error("Cannot add pvr file with no data");
  }
  if (this->pvr_data) {
    throw std::runtime_error("Multiple pvr files added to the same quest variant");
  }
  this->pvr_source_path = qf.source_path;
  this->pvr_data = qf.data;
}

Quest::Quest(
    uint32_t category_id,
    const std::string& collection_name,
    const std::vector<std::shared_ptr<QuestFile>>& files,
    phosg::JSON quest_json)
    : collection_name(collection_name), json_contents(quest_json) {
  for (const auto& file : files) {
    this->add_file(file);
  }
  this->gmeta.category_id = category_id;
  this->assert_valid();
}

phosg::JSON Quest::json() const {
  auto variants_json = phosg::JSON::list();
  for (const auto& lang_variants : this->variants) {
    for (const auto& variant : lang_variants) {
      if (variant && variant->is_valid()) {
        auto var_json = phosg::JSON::dict({
            {"VariantMetadata", variant->vmeta.json()},
            {"ScriptSourcePath", variant->bin_source_path.string()},
            {"MapSourcePath", variant->dat_source_path.string()},
        });
        if (variant->pvr_data) {
          var_json.emplace("ImageSourcePath", variant->pvr_source_path.string());
        }
        variants_json.emplace_back(std::move(var_json));
      }
    }
  }
  return phosg::JSON::dict({{"Metadata", this->gmeta.json()}, {"Versions", std::move(variants_json)}});
}

void Quest::print_info(FILE* stream) const {
  phosg::fwrite_fmt(stream, "Quest {}\n", this->gmeta.quest_number);

  for (Language l : ALL_LANGUAGES) {
    for (Version v : ALL_NON_PATCH_VERSIONS) {
      const auto* var = this->get_variant(v, l);
      if (var && var->bin_data) {
        phosg::fwrite_fmt(stream, "  Name ({}, {}): {}\n",
            phosg::name_for_enum(l), phosg::name_for_enum(v), var->vmeta.name);
      }
    }
  }

  bool any_variant_has_pvr_file = false;

  phosg::fwrite_fmt(stream, "Variants present:\n");
  phosg::fwrite_fmt(stream, "  {:<10}      ", this->gmeta.quest_number);
  for (Language l : ALL_LANGUAGES) {
    phosg::fwrite_fmt(stream, "  --------{:c}--------", char_for_language(l));
  }
  fputc('\n', stream);
  for (Version v : ALL_NON_PATCH_VERSIONS) {
    phosg::fwrite_fmt(stream, "  BIN {:<10}  ", phosg::name_for_enum(v));
    for (Language l : ALL_LANGUAGES) {
      const auto* var = this->get_variant(v, l);
      if (var) {
        any_variant_has_pvr_file = any_variant_has_pvr_file || var->pvr_data;
        phosg::fwrite_fmt(stream, "  {: <17}", var->bin_source_path.filename().string());
      } else {
        phosg::fwrite_fmt(stream, "                   ");
      }
    }
    fputc('\n', stream);
  }
  for (Version v : ALL_NON_PATCH_VERSIONS) {
    phosg::fwrite_fmt(stream, "  DAT {:<10}  ", phosg::name_for_enum(v));
    for (Language l : ALL_LANGUAGES) {
      const auto* var = this->get_variant(v, l);
      if (var) {
        phosg::fwrite_fmt(stream, "  {: <17}", var->dat_source_path.filename().string());
      } else {
        phosg::fwrite_fmt(stream, "                   ");
      }
    }
    fputc('\n', stream);
  }
  if (any_variant_has_pvr_file) {
    for (Version v : ALL_NON_PATCH_VERSIONS) {
      phosg::fwrite_fmt(stream, "  PVR {:<10}  ", phosg::name_for_enum(v));
      for (Language l : ALL_LANGUAGES) {
        const auto* var = this->get_variant(v, l);
        if (var) {
          phosg::fwrite_fmt(stream, "  {: <17}", var->pvr_source_path.filename().string());
        } else {
          phosg::fwrite_fmt(stream, "                   ");
        }
      }
      fputc('\n', stream);
    }
  }
}

void Quest::add_file(std::shared_ptr<QuestFile> file) {
  switch (file->type) {
    case QuestFile::Type::UNKNOWN:
      throw std::logic_error("Unknown file type passed to Quest constructor");
    case QuestFile::Type::BIN:
      if (!file->gmeta || !file->vmeta) {
        throw std::logic_error("Indexed bin file does not have both gmeta and vmeta");
      }
      static_game_data_log.debug_f("Adding BIN file {} ({})", file->source_path.string(), file->vmeta->name);
      if (this->gmeta.quest_number < 0) {
        this->gmeta = *file->gmeta;
        this->gmeta.apply_json_overrides(this->json_contents);
        // TODO: Are any other gmeta validity checks needed here?
        if (this->gmeta.allowed_drop_modes &&
            !(this->gmeta.allowed_drop_modes & (1 << static_cast<size_t>(this->gmeta.default_drop_mode)))) {
          throw std::runtime_error("default drop mode is not allowed");
        }
      } else {
        file->gmeta->apply_json_overrides(this->json_contents);
        this->gmeta.merge_bb_fields_from(*file->gmeta);
        this->gmeta.assert_compatible(*file->gmeta);
      }
      file->vmeta->apply_json_overrides(this->json_contents);
      this->for_variants(file->filename_version, file->filename_language,
          [&](Variant& v) -> void { v.set_bin_file(*file); });
      break;
    case QuestFile::Type::DAT:
      if (!file->map_file) {
        throw std::logic_error("Indexed dat file does not have parsed map");
      }
      static_game_data_log.debug_f("Adding DAT file {}", file->source_path.string());
      this->for_variants(file->filename_version, file->filename_language,
          [&](Variant& v) -> void { v.set_dat_file(*file); });
      break;
    case QuestFile::Type::PVR:
      static_game_data_log.debug_f("Adding PVR file {}", file->source_path.string());
      this->for_variants(file->filename_version, file->filename_language,
          [&](Variant& v) -> void { v.set_pvr_file(*file); });
      break;
    default:
      throw std::logic_error("Invalid quest file type");
  }
}

void Quest::assert_valid() const {
  if (!this->find_variant(Version::UNKNOWN, Language::UNKNOWN)) {
    throw std::logic_error("Quest has no valid variants");
  }
  if (this->gmeta.category_id == 0xFFFFFFFF) {
    throw std::runtime_error("Quest category ID is not set");
  }
  if (this->gmeta.quest_number < 0) {
    throw std::runtime_error("Quest number is not set");
  }

  switch (this->gmeta.episode) {
    case Episode::EP1:
      break;
    case Episode::EP2:
      for (Version v : ALL_NON_PATCH_VERSIONS) {
        if (is_v1_or_v2(v) && this->find_variant(v, Language::UNKNOWN)) {
          throw std::runtime_error("v1 or v2 quest specifies Episode 2");
        }
      }
      break;
    case Episode::EP3:
      for (Version v : ALL_NON_PATCH_VERSIONS) {
        if (!is_ep3(v) && this->find_variant(v, Language::UNKNOWN)) {
          throw std::runtime_error("non-Ep3 quest specifies Episode 3");
        }
      }
      break;
    case Episode::EP4:
      for (Version v : ALL_NON_PATCH_VERSIONS) {
        if (!is_v4(v) && this->find_variant(v, Language::UNKNOWN)) {
          throw std::runtime_error("non-v4 quest specifies Episode 4");
        }
      }
      break;
    case Episode::NONE:
      throw std::runtime_error("episode is not set");
    default:
      throw std::runtime_error("episode is not valid");
  }
}

std::shared_ptr<const SuperMap> Quest::get_supermap(int64_t random_seed) const {
  if (this->supermap) {
    return this->supermap;
  }

  bool save_to_cache = true;
  bool any_map_file_present = false;
  std::array<std::shared_ptr<const MapFile>, NUM_VERSIONS> map_files;
  for (Version v : ALL_NON_PATCH_VERSIONS) {
    const auto* var = this->find_variant(v, Language::ENGLISH);
    if (var && var->map_file) {
      auto& map_file_slot = map_files.at(static_cast<size_t>(v));
      if (var->map_file->has_random_sections()) {
        if (random_seed < 0) {
          return nullptr;
        }
        save_to_cache = false;
        map_file_slot = var->map_file->materialize_random_sections(random_seed);
      } else {
        map_file_slot = var->map_file;
      }
      any_map_file_present = true;
    }
  }
  if (!any_map_file_present) {
    return nullptr;
  }

  auto supermap = std::make_shared<SuperMap>(map_files, this->gmeta.get_floor_to_area());
  if (save_to_cache) {
    this->supermap = supermap;
  }
  return supermap;
}

Quest::Variant* Quest::get_variant(Version v, Language l) {
  return this->variants.at(static_cast<size_t>(l)).at(static_cast<size_t>(v) - NUM_PATCH_VERSIONS).get();
}

const Quest::Variant* Quest::get_variant(Version v, Language l) const {
  return const_cast<Quest*>(this)->get_variant(v, l);
}

Quest::Variant* Quest::find_variant(Version v, Language l, bool allow_language_fallback) {
  if (v == Version::UNKNOWN) {
    for (Version v : ALL_NON_PATCH_VERSIONS) {
      Variant* ret = this->find_variant(v, l, allow_language_fallback);
      if (ret) {
        return ret;
      }
    }

  } else { // Find any valid variant with the specified version (and language, if language isn't UNKNOWN)
    // Return the requested variant if it exists
    if (l != Language::UNKNOWN) {
      auto* requested_var = this->get_variant(v, l);
      if (requested_var && requested_var->is_valid()) {
        return requested_var;
      }
    }

    if (allow_language_fallback) {
      // Return the English variant if it exists
      if (l != Language::ENGLISH) {
        auto* default_var = this->get_variant(v, Language::ENGLISH);
        if (default_var && default_var->is_valid()) {
          return default_var;
        }
      }
      // Return the first available language
      for (Language l : ALL_LANGUAGES) {
        auto* var = this->get_variant(v, l);
        if (var && var->is_valid()) {
          return var;
        }
      }
    }
  }

  return nullptr;
}

const Quest::Variant* Quest::find_variant(Version v, Language l, bool allow_language_fallback) const {
  return const_cast<Quest*>(this)->find_variant(v, l, allow_language_fallback);
}

QuestIndex::Category::Category(std::filesystem::path root_path, const phosg::JSON& json) : root_path(root_path) {
  this->category_id = json.get_int("CategoryID");
  this->enabled_flags = json.get_int("Flags");
  this->name = json.get_string("Name");
  this->description = json.get_string("Description", "");
}

phosg::JSON QuestIndex::Category::json() const {
  auto quests_json = phosg::JSON::list();
  for (const auto& [_, q] : this->quests_by_number) {
    quests_json.emplace_back(q->json());
  }
  return phosg::JSON::dict({
      {"CategoryID", this->category_id},
      {"Flags", this->enabled_flags},
      {"Name", this->name},
      {"Description", this->description},
      {"RootPath", this->root_path.string()},
      {"Quests", std::move(quests_json)},
  });
}

QuestIndex::QuestIndex(
    std::shared_ptr<const QuestOpcodeIndex> opcode_index,
    const std::string& root_directory,
    std::unordered_map<std::string, Category>&& global_categories)
    : opcode_index(opcode_index),
      root_directory(root_directory) {

  std::deque<std::filesystem::path> pending_dirs;
  pending_dirs.emplace_back(root_directory);
  while (!pending_dirs.empty()) {
    std::filesystem::path dir = std::move(pending_dirs.front());
    pending_dirs.pop_front();

    std::shared_ptr<Category> cat;
    auto category_json_path = dir / "category.json";
    if (std::filesystem::exists(category_json_path)) {
      static_game_data_log.debug_f("Adding directory {} as a quest category", dir.string());
      cat = std::make_shared<Category>(dir, phosg::JSON::parse(phosg::load_file(category_json_path.string())));
    } else if (auto it = global_categories.find(dir.filename().string()); it != global_categories.end()) {
      static_game_data_log.debug_f("Adding directory {} as a quest category configured in config.json", dir.string());
      cat = std::make_shared<Category>(dir, std::move(it->second));
    } else {
      static_game_data_log.debug_f("Adding directory {} as a container", dir.string());
    }

    if (!cat) {
      for (const auto& item : std::filesystem::directory_iterator(dir)) {
        if (item.is_directory()) {
          static_game_data_log.debug_f("Enqueueing directory {}", item.path().string());
          pending_dirs.emplace_back(item.path());
        }
      }

    } else {
      if (!this->categories.emplace(cat->category_id, cat).second) {
        throw std::runtime_error(std::format("Duplicate quest category ID: {}", cat->category_id));
      }

      // Parse all the relevant files, collecting them by quest_filename_token
      struct CategoryFiles {
        std::vector<std::shared_ptr<QuestFile>> quest_files;
        phosg::JSON json;
      };
      std::map<std::string, CategoryFiles> cat_files; // {quest_filename_token: files}
      auto add_file = [&cat_files](QuestFile&& qf) -> void {
        if (qf.type == QuestFile::Type::UNKNOWN) {
          return; // Don't (implicitly) create a collection by calling operator[] on map_files below
        }
        const std::string& collection_name = qf.collection_path.filename().string();
        auto& this_cat_files = cat_files[qf.collection_path.filename().string()];
        if (qf.type == QuestFile::Type::JSON) {
          if (!this_cat_files.json.is_null()) {
            throw std::runtime_error("Multiple JSON files were indexed for " + collection_name);
          }
          this_cat_files.json = std::move(qf.json);
        } else {
          this_cat_files.quest_files.emplace_back(std::make_shared<QuestFile>(std::move(qf)));
        }
      };

      static const std::unordered_set<std::string> ignore_filenames{"category.json", ".DS_Store"};
      std::deque<std::filesystem::path> pending_dirs;
      pending_dirs.emplace_back(cat->root_path);
      while (!pending_dirs.empty()) {
        std::filesystem::path dir = std::move(pending_dirs.front());
        pending_dirs.pop_front();
        for (const auto& item : std::filesystem::directory_iterator(dir)) {
          if (ignore_filenames.contains(item.path().filename().string())) {
            continue;
          } else if (item.is_directory()) {
            pending_dirs.emplace_back(item);
          } else if (phosg::tolower(item.path().filename().string()).ends_with(".qst")) {
            for (auto& [internal_filename, data] : decode_qst_data(phosg::load_file(item.path().string()))) {
              // Replace .qst with .bin, .dat, etc. from the internal filename
              std::filesystem::path internal_path = internal_filename;
              std::filesystem::path effective_path = item.path();
              effective_path.replace_extension(internal_path.extension());
              add_file(QuestFile{effective_path, std::move(data), *this->opcode_index});
            }
          } else {
            add_file(QuestFile{item.path(), phosg::load_file(item.path().string()), *this->opcode_index});
          }
        }
      }

      // For each quest, create a new Quest object and put all the files in place appropriately
      for (auto& [collection_name, this_cat_files] : cat_files) {
        const auto& [quest_files, quest_json] = this_cat_files;
        auto q = std::make_shared<Quest>(cat->category_id, collection_name, quest_files, quest_json);

        if (static_game_data_log.should_log(phosg::LogLevel::L_DEBUG)) {
          std::string variants_str;
          for (Version v : ALL_NON_PATCH_VERSIONS) {
            std::string langs_str;
            for (Language l : ALL_LANGUAGES) {
              if (q->find_variant(v, l, false)) {
                langs_str.push_back(char_for_language(l));
              }
            }
            if (!langs_str.empty()) {
              variants_str += std::format("{}{}:{}", (variants_str.empty() ? "" : ","), phosg::name_for_enum(v), langs_str);
            }
          }
          static_game_data_log.debug_f("Indexing quest {} (category {}, collection {}, variants {})",
              q->gmeta.quest_number, cat->name, q->collection_name, variants_str);
        }

        auto cat_emplace_ret = cat->quests_by_number.emplace(q->gmeta.quest_number, q);
        if (!cat_emplace_ret.second) {
          throw std::runtime_error(std::format("Multiple quests (in category {}) have number {}: collections {} and {}",
              cat->name, q->gmeta.quest_number, cat_emplace_ret.first->second->collection_name, q->collection_name));
        }
        auto this_emplace_ret = this->quests_by_number.emplace(q->gmeta.quest_number, q);
        if (!this_emplace_ret.second) {
          auto existing_cat = this->categories.at(this_emplace_ret.first->second->gmeta.category_id);
          throw std::runtime_error(std::format(
              "Multiple quests have number {}: collections {} (category {}) and {} (category {})",
              q->gmeta.quest_number, this_emplace_ret.first->second->collection_name, existing_cat->name,
              q->collection_name, cat->name));
        }
      }
    }
  };
}

phosg::JSON QuestIndex::json() const {
  auto categories_json = phosg::JSON::dict();
  for (const auto& [_, cat] : this->categories) {
    categories_json.emplace(cat->name, cat->json());
  }
  return phosg::JSON::dict({{"Directory", this->root_directory}, {"Categories", std::move(categories_json)}});
}

std::shared_ptr<const Quest> QuestIndex::get(uint32_t quest_number) const {
  try {
    return this->quests_by_number.at(quest_number);
  } catch (const std::out_of_range&) {
    return nullptr;
  }
}

std::vector<std::shared_ptr<const QuestIndex::Category>> QuestIndex::filter_categories(
    QuestMenuType menu_type, Episode episode, uint16_t version_flags, IncludeCondition include_condition) const {
  std::vector<std::shared_ptr<const Category>> ret;
  for (const auto& [category_id, cat] : this->categories) {
    if (cat->check_flag(menu_type) && !this->filter(episode, version_flags, category_id, include_condition, 1).empty()) {
      ret.emplace_back(cat);
    }
  }
  return ret;
}

std::vector<std::pair<QuestIndex::IncludeState, std::shared_ptr<const Quest>>> QuestIndex::filter(
    Episode episode,
    uint16_t version_flags,
    uint32_t category_id,
    IncludeCondition include_condition,
    size_t limit) const {
  auto cat = this->categories.at(category_id);
  Episode effective_episode = cat->enable_episode_filter() ? episode : Episode::NONE;

  std::vector<std::pair<IncludeState, std::shared_ptr<const Quest>>> ret;
  for (const auto& [_, q] : cat->quests_by_number) {
    if ((effective_episode != Episode::NONE) && (q->gmeta.episode != effective_episode)) {
      continue;
    }
    bool all_required_versions_present = true;
    for (size_t v_s = 0; v_s < NUM_VERSIONS; v_s++) {
      if ((version_flags & (1 << v_s)) && !q->find_variant(static_cast<Version>(v_s), Language::UNKNOWN)) {
        all_required_versions_present = false;
        break;
      }
    }
    if (!all_required_versions_present) {
      continue;
    }
    IncludeState state = include_condition ? include_condition(q) : IncludeState::AVAILABLE;
    if (state == IncludeState::HIDDEN) {
      continue;
    }
    ret.emplace_back(make_pair(state, q));
    if (limit && (ret.size() >= limit)) {
      break;
    }
  }
  return ret;
}

void QuestIndex::check_all_variants(size_t num_threads, bool allow_commit) const {
  std::atomic<uint64_t> script_time = 0, map_time = 0;
  std::mutex output_lock;
  auto check_variant = [&](const std::pair<std::shared_ptr<const Quest>, const Quest::Variant*> it, size_t) -> void {
    const auto& [q, var] = it;

    uint64_t start_time = phosg::now();
    auto dat = prs_decompress(*var->dat_data);
    auto serialized = var->map_file->serialize();
    if (dat != serialized) {
      std::lock_guard g(output_lock);
      static_game_data_log.info_f("... DISASSEMBLY:");
      phosg::fwritex(stdout, var->map_file->disassemble(false, var->vmeta.version));
      static_game_data_log.info_f("... BINDIFF:");
      phosg::print_binary_diff(
          stdout, dat.data(), dat.size(), serialized.data(), serialized.size(), isatty(fileno(stdout)));
      static_game_data_log.info_f("... {} {} {}: MAP FAILED",
          phosg::name_for_enum(var->vmeta.version),
          phosg::name_for_enum(var->vmeta.language),
          var->dat_source_path.string());
      throw std::runtime_error("re-serialized map file differs from original");
    }
    uint64_t end_time = phosg::now();
    map_time += (end_time - start_time);
    {
      std::lock_guard g(output_lock);
      static_game_data_log.info_f("... {} {} {}: MAP OK ({})",
          phosg::name_for_enum(var->vmeta.version),
          phosg::name_for_enum(var->vmeta.language),
          var->dat_source_path.string(),
          phosg::format_duration(end_time - start_time));
    }

    start_time = phosg::now();
    auto bin = prs_decompress(*var->bin_data);
    auto disassembled = disassemble_quest_script(
        *this->opcode_index,
        bin.data(),
        bin.size(),
        var->vmeta.version,
        var->vmeta.language,
        var->map_file,
        false,
        false);
    auto reassembly = disassemble_quest_script(
        *this->opcode_index,
        bin.data(),
        bin.size(),
        var->vmeta.version,
        var->vmeta.language,
        var->map_file,
        true,
        false);
    AssembledQuestScript assembled;
    try {
      // The script should assemble without includes, since disassembly should never produce an include
      assembled = assemble_quest_script(*this->opcode_index, reassembly, {}, {}, false);
      assembled.gmeta.apply_json_overrides(q->json_contents);
      assembled.vmeta.apply_json_overrides(q->json_contents);
      if (assembled.data != bin) {
        throw std::runtime_error("Reassembled quest script does not match original");
      }
      // Don't check quest number, since we override it based on the filename
      if (assembled.vmeta.version != var->vmeta.version) {
        throw std::runtime_error(std::format("Reassembled quest version ({}) does not match original ({})",
            phosg::name_for_enum(assembled.vmeta.version), phosg::name_for_enum(var->vmeta.version)));
      }
      if (assembled.vmeta.language != var->vmeta.language) {
        throw std::runtime_error(std::format("Reassembled quest language ({}) does not match original ({})",
            phosg::name_for_enum(assembled.vmeta.language), phosg::name_for_enum(var->vmeta.language)));
      }
      if (assembled.gmeta.episode != q->gmeta.episode) {
        throw std::runtime_error(std::format("Reassembled quest episode ({}) does not match original ({})",
            phosg::name_for_enum(assembled.gmeta.episode), phosg::name_for_enum(q->gmeta.episode)));
      }
      if (assembled.gmeta.joinable != q->gmeta.joinable) {
        throw std::runtime_error(std::format("Reassembled quest joinable ({}) does not match original ({})",
            assembled.gmeta.joinable, q->gmeta.joinable));
      }
      if (assembled.gmeta.max_players != q->gmeta.max_players) {
        throw std::runtime_error(std::format("Reassembled quest max_players ({}) does not match original ({})",
            assembled.gmeta.max_players, q->gmeta.max_players));
      }
      if (assembled.vmeta.name != var->vmeta.name) {
        throw std::runtime_error(std::format("Reassembled quest name ({}) does not match original ({})",
            assembled.vmeta.name, var->vmeta.name));
      }
      if (assembled.vmeta.short_description != var->vmeta.short_description) {
        throw std::runtime_error(std::format("Reassembled quest short description ({}) does not match original ({})",
            assembled.vmeta.short_description, var->vmeta.short_description));
      }
      if (assembled.vmeta.long_description != var->vmeta.long_description) {
        throw std::runtime_error(std::format("Reassembled quest long description ({}) does not match original ({})",
            assembled.vmeta.long_description, var->vmeta.long_description));
      }
    } catch (const std::exception& e) {
      std::lock_guard g(output_lock);
      static_game_data_log.error_f("================ DISASSEMBLY:");
      phosg::fwritex(stderr, disassembled);
      static_game_data_log.error_f("================ REASSEMBLY:");
      phosg::fwritex(stderr, reassembly);
      if (!assembled.data.empty()) {
        static_game_data_log.error_f("================ BINDIFF:");
        phosg::print_binary_diff(stderr, bin.data(), bin.size(), assembled.data.data(), assembled.data.size(), isatty(fileno(stderr)), 3, 0);
      }
      static_game_data_log.info_f("... {} {} {}: SCRIPT FAILED ({})",
          phosg::name_for_enum(var->vmeta.version),
          phosg::name_for_enum(var->vmeta.language),
          var->bin_source_path.string(),
          e.what());
      if (!assembled.data.empty() && allow_commit) {
        if (var->bin_source_path.filename().string().ends_with(".bin") &&
            phosg::prompt_yes_no(std::format("Commit this change to {}?", var->bin_source_path.string()))) {
          auto compressed = prs_compress_optimal(assembled.data);
          phosg::save_file(var->bin_source_path.string(), compressed);
          static_game_data_log.info_f(
              "Wrote file {} ({})", var->bin_source_path.string(), phosg::format_size(compressed.size()));
        } else {
          throw;
        }
      } else {
        throw;
      }
    }
    end_time = phosg::now();
    script_time += (end_time - start_time);
    std::lock_guard g(output_lock);
    static_game_data_log.info_f("... {} {} {} SCRIPT OK ({})",
        phosg::name_for_enum(var->vmeta.version),
        phosg::name_for_enum(var->vmeta.language),
        var->bin_source_path.string(),
        phosg::format_duration(end_time - start_time));
  };

  if (num_threads == 1) {
    for (const auto& [_, q] : this->quests_by_number) {
      for (const auto& lang_variants : q->variants) {
        for (const auto& variant : lang_variants) {
          if (variant && variant->is_valid()) {
            check_variant(std::make_pair(q, variant.get()), 0);
          }
        }
      }
    }

  } else {
    std::vector<std::pair<std::shared_ptr<const Quest>, const Quest::Variant*>> all_vars;
    for (const auto& [_, q] : this->quests_by_number) {
      for (const auto& lang_variants : q->variants) {
        for (const auto& variant : lang_variants) {
          if (variant && variant->is_valid()) {
            all_vars.emplace_back(std::make_pair(q, variant.get()));
          }
        }
      }
    }

    // Sort them in decreasing order of bin file size, so the slowest ones are run first (this packs the work
    // into the threads' timelines more efficiently)
    std::sort(all_vars.begin(), all_vars.end(), [](const auto& a, const auto& b) -> bool {
      return a.second->bin_data->size() > b.second->bin_data->size();
    });
    static_game_data_log.info_f("... {} variants to check", all_vars.size());

    phosg::parallel_range(all_vars, check_variant, num_threads);
  }

  if (script_time > 0) {
    static_game_data_log.info_f("... SCRIPT CHECKS: {}", phosg::format_duration(script_time));
  }
  if (map_time > 0) {
    static_game_data_log.info_f("... MAP CHECKS: {}", phosg::format_duration(map_time));
  }
}

static size_t difference_score(std::string_view a, std::string_view b) {
  size_t shared_size = std::min<size_t>(a.size(), b.size());
  size_t ret = 0;
  for (size_t z = 0; z < shared_size; z++) {
    ret += (a[z] != b[z]);
  }
  return ret + (a.size() - shared_size) + (b.size() - shared_size);
}

void QuestIndex::import_shell() const {
  for (;;) {
    auto cmd = phosg::fgets(stdin);
    phosg::strip_whitespace(cmd);
    auto tokens = phosg::split(cmd, ' ');

    if (tokens.empty() || tokens[0].empty()) {
      break;
    }
    try {
      if ((tokens[0] == "check") || (tokens[0] == "check-diff")) {
        if (tokens.size() != 4) {
          throw std::runtime_error("Incorrect argument count");
        }

        auto qf_data = prs_decompress(phosg::load_file(tokens[3]));
        auto qf_version = phosg::enum_for_name<Version>(tokens[1]);
        auto qf_language = phosg::enum_for_name<Language>(tokens[2]);

        struct Match {
          Quest* q = nullptr;
          Quest::Variant* var = nullptr;
          size_t score = std::numeric_limits<std::size_t>::max();
        };
        Match m;

        auto check_variant = [&m, &tokens, &qf_data](std::shared_ptr<Quest> q, Version v, Language l) -> void {
          auto* var = q->get_variant(v, l);
          if (var) {
            std::string decompressed_data;
            const std::string* source_data = nullptr;
            if (tokens[3].ends_with(".bin") || tokens[3].ends_with(".bin.dec")) {
              if (var->bin_data) {
                decompressed_data = prs_decompress(*var->bin_data);
                source_data = &decompressed_data;
              }
            } else if (tokens[3].ends_with(".dat") || tokens[3].ends_with(".dat.dec")) {
              if (var->map_file) {
                source_data = var->map_file->get_quest_data().get();
              }
            } else if (tokens[3].ends_with(".pvr")) {
              if (var->pvr_data) {
                decompressed_data = prs_decompress(*var->pvr_data);
                source_data = &decompressed_data;
              }
            } else {
              throw std::runtime_error("Invalid file type");
            }
            if (source_data) {
              size_t score = difference_score(*source_data, qf_data);
              if (score < m.score) {
                m = Match{.q = q.get(), .var = var, .score = score};
              }
            }
          }
        };

        for (const auto& [_, cat] : this->categories) {
          for (const auto& [_, q] : cat->quests_by_number) {
            if ((qf_version == Version::UNKNOWN) && (qf_language == Language::UNKNOWN)) {
              for (Version v : ALL_NON_PATCH_VERSIONS) {
                for (Language l : ALL_LANGUAGES) {
                  check_variant(q, v, l);
                }
              }
            } else if (qf_version == Version::UNKNOWN) {
              for (Version v : ALL_NON_PATCH_VERSIONS) {
                check_variant(q, v, qf_language);
              }
            } else if (qf_language == Language::UNKNOWN) {
              for (Language l : ALL_LANGUAGES) {
                check_variant(q, qf_version, l);
              }
            } else {
              check_variant(q, qf_version, qf_language);
            }
          }
        }
        if (m.q) {
          phosg::fwrite_fmt(stdout, "{} -> {}/{} {} {} (score={})\n",
              tokens[3],
              this->categories.at(m.q->gmeta.category_id)->root_path.string(),
              m.q->collection_name,
              phosg::name_for_enum(m.var->vmeta.version),
              phosg::name_for_enum(m.var->vmeta.language),
              m.score);
          if (tokens[0] == "check-diff") {
            if ((tokens[3].ends_with(".bin") || tokens[3].ends_with(".bin.dec")) && m.var->bin_data) {
              auto var_data = prs_decompress(*m.var->bin_data);
              auto var_res = disassemble_quest_script(
                  *this->opcode_index,
                  var_data.data(),
                  var_data.size(),
                  m.var->vmeta.version,
                  m.var->vmeta.language,
                  nullptr,
                  true);
              auto qf_res = disassemble_quest_script(
                  *this->opcode_index,
                  qf_data.data(),
                  qf_data.size(),
                  (qf_version == Version::UNKNOWN) ? m.var->vmeta.version : qf_version,
                  (qf_language == Language::UNKNOWN) ? m.var->vmeta.language : qf_language,
                  nullptr,
                  true);
              phosg::print_text_diff(stdout, var_res, qf_res, true, 3);

            } else if (tokens[3].ends_with(".dat") && m.var->map_file) {
              MapFile qf_map(std::make_shared<std::string>(qf_data));
              auto var_map_data = m.var->map_file->disassemble(true, m.var->vmeta.version);
              auto qf_map_data = qf_map.disassemble(true, (qf_version == Version::UNKNOWN) ? m.var->vmeta.version : qf_version);
              phosg::print_text_diff(stdout, var_map_data, qf_map_data, true, 3);
            }
          }
        } else {
          phosg::fwrite_fmt(stdout, "No match found\n");
        }
      } else {
        throw std::runtime_error("Invalid command");
      }
    } catch (const std::exception& e) {
      phosg::fwrite_fmt(stderr, "FAILED: {}\n", e.what());
    }
  }
}

struct PSODownloadQuestHeader {
  le_uint32_t size;
  le_uint32_t encryption_seed;
} __packed_ws__(PSODownloadQuestHeader, 8);

std::string encode_download_quest_data(
    const std::string& compressed_data, size_t decompressed_size, int64_t encryption_seed) {
  // Download quest files are like normal (PRS-compressed) quest files, but they are encrypted with PSO V2 encryption
  // (even on V3 / PSO GC), and a small header (PSODownloadQuestHeader) is prepended to the encrypted data.

  if (encryption_seed < 0) {
    encryption_seed = phosg::random_object<uint32_t>();
  }
  if (decompressed_size == 0) {
    decompressed_size = prs_decompress_size(compressed_data);
  }

  std::string data(8, '\0');
  auto* header = reinterpret_cast<PSODownloadQuestHeader*>(data.data());
  header->size = decompressed_size;
  header->encryption_seed = encryption_seed;
  data += compressed_data;

  // Add extra bytes if necessary so encryption won't fail; the data size must be a multiple of 4 for PSO V2 encryption
  size_t original_size = data.size();
  data.resize((data.size() + 3) & (~3));

  PSOV2Encryption encr(encryption_seed);
  encr.encrypt(data.data() + sizeof(PSODownloadQuestHeader), data.size() - sizeof(PSODownloadQuestHeader));
  data.resize(original_size);

  return data;
}

Quest::Variant create_download_quest_variant(
    const Quest::Variant& var, Language override_language, int64_t encryption_seed) {
  // The download flag needs to be set in the bin header, or else the client will ignore it when scanning for download
  // quests in an offline game. To set this flag, we need to decompress the quest's .bin file, set the flag, then
  // recompress it again.
  std::string decompressed_bin = prs_decompress(*var.bin_data);
  switch (var.vmeta.version) {
    case Version::DC_NTE:
      check_size_t<PSOQuestHeaderDCNTE>(decompressed_bin, 0xFFFFFFFF);
      // There are no language or download_type fields in this version, so we don't write anything here
      break;
    case Version::DC_11_2000:
      check_size_t<PSOQuestHeaderDC112000>(decompressed_bin, 0xFFFFFFFF);
      // There are no language or download_type fields in this version, so we don't write anything here
      break;
    case Version::DC_V1:
    case Version::DC_V2: {
      auto& header = check_size_t<PSOQuestHeaderDC>(decompressed_bin, 0xFFFFFFFF);
      if (override_language != Language::UNKNOWN) {
        header.language = override_language;
      }
      header.download_type = 0;
      break;
    }
    case Version::PC_NTE:
    case Version::PC_V2: {
      auto& header = check_size_t<PSOQuestHeaderPC>(decompressed_bin, 0xFFFFFFFF);
      if (override_language != Language::UNKNOWN) {
        header.language = override_language;
      }
      header.download_type = 0;
      break;
    }
    case Version::GC_NTE:
    case Version::GC_V3:
    case Version::XB_V3: {
      auto& header = check_size_t<PSOQuestHeaderV3>(decompressed_bin, 0xFFFFFFFF);
      if (override_language != Language::UNKNOWN) {
        header.language = override_language;
      }
      header.download_type = 0;
      break;
    }
    case Version::BB_V4: {
      auto& header = check_size_t<PSOQuestHeaderBBBase>(decompressed_bin, 0xFFFFFFFF);
      if (override_language != Language::UNKNOWN) {
        header.language = override_language;
      }
      header.download_type = 0;
      break;
    }
    default:
      throw std::invalid_argument("Unknown game version");
  }

  std::string compressed_bin = prs_compress_optimal(decompressed_bin);

  return Quest::Variant{
      .bin_source_path = var.bin_source_path,
      .bin_data = std::make_shared<std::string>(encode_download_quest_data(
          compressed_bin, decompressed_bin.size(), encryption_seed)),
      .vmeta = var.vmeta,
      .dat_source_path = var.dat_source_path,
      .dat_data = std::make_shared<std::string>(encode_download_quest_data(
          *var.dat_data, var.decompressed_dat_data()->size(), encryption_seed)),
      .map_file = var.map_file,
      // The client does not expect the pvr file to be encrypted, unlike the above
      .pvr_source_path = var.pvr_source_path,
      .pvr_data = var.pvr_data,
      .is_dlq_encoded = true,
  };
}

template <typename HeaderT>
void add_qst_command_header(phosg::StringWriter& w, uint8_t command, uint8_t flag, uint16_t size) {
  HeaderT header;
  header.command = command;
  header.flag = flag;
  header.size = sizeof(HeaderT) + size;
  w.put(header);
}

template <typename HeaderT, typename CmdT>
void add_qst_open_file_command_t(
    phosg::StringWriter& w,
    const std::string& name,
    const std::string& filename,
    const std::string&,
    uint32_t,
    size_t file_size,
    bool is_download,
    bool has_pvr) {
  add_qst_command_header<HeaderT>(w, is_download ? 0xA6 : 0x44, 0x00, sizeof(CmdT));
  CmdT cmd;
  cmd.name.assign_raw("PSO/" + name);
  cmd.filename.encode(filename);
  cmd.type = has_pvr ? 1 : 0;
  cmd.file_size = file_size;
  // TODO: It'd be nice to have something like w.emplace(...) to avoid copying the structs into the StringWriter.
  w.put(cmd);
}

template <>
void add_qst_open_file_command_t<PSOCommandHeaderDCV3, S_OpenFile_XB_44_A6>(
    phosg::StringWriter& w,
    const std::string& name,
    const std::string& filename,
    const std::string& xb_filename,
    uint32_t quest_number,
    size_t file_size,
    bool is_download,
    bool has_pvr) {
  add_qst_command_header<PSOCommandHeaderDCV3>(w, is_download ? 0xA6 : 0x44, 0x00, sizeof(S_OpenFile_XB_44_A6));
  S_OpenFile_XB_44_A6 cmd;
  cmd.name.assign_raw("PSO/" + name);
  cmd.filename.encode(filename);
  cmd.type = has_pvr ? 1 : 0;
  cmd.file_size = file_size;
  cmd.xb_filename.encode(xb_filename);
  cmd.content_meta = 0x30000000 | quest_number;
  w.put(cmd);
}

template <typename HeaderT>
void add_qst_write_file_commands_t(
    phosg::StringWriter& w,
    const std::string& filename,
    const std::string& data,
    bool is_download,
    bool bb_alignment) {
  for (size_t z = 0; z < data.size(); z += 0x400) {
    size_t chunk_size = std::min<size_t>(data.size() - z, 0x400);
    add_qst_command_header<HeaderT>(w, is_download ? 0xA7 : 0x13, z >> 10, sizeof(S_WriteFile_13_A7));
    S_WriteFile_13_A7 cmd;
    cmd.filename.encode(filename);
    memcpy(cmd.data.data(), &data[z], chunk_size);
    cmd.data_size = chunk_size;
    w.put(cmd);
    // On BB, the write file command size is a multiple of 4 but not a multiple of 8; in QST format the implicit extra
    // 4 bytes are apparently stored in the file.
    if (bb_alignment) {
      w.put_u32(0);
    }
  }
}

std::string encode_qst_file(
    const std::unordered_map<std::string, std::shared_ptr<const std::string>>& files,
    const std::string& name,
    uint32_t quest_number,
    const std::string& xb_filename,
    Version version,
    bool is_dlq_encoded,
    bool has_pvr) {
  phosg::StringWriter w;

  // Some tools expect both open file commands at the beginning, hence this unfortunate abstraction-breaking.
  switch (version) {
    case Version::DC_NTE: // DC NTE doesn't support quests, but we support encoding QST files anyway
    case Version::DC_11_2000:
    case Version::DC_V1:
    case Version::DC_V2:
      for (const auto& it : files) {
        add_qst_open_file_command_t<PSOCommandHeaderDCV3, S_OpenFile_DC_44_A6>(
            w, name, it.first, xb_filename, quest_number, it.second->size(), is_dlq_encoded, has_pvr);
      }
      for (const auto& it : files) {
        add_qst_write_file_commands_t<PSOCommandHeaderDCV3>(w, it.first, *it.second, is_dlq_encoded, false);
      }
      break;
    case Version::PC_NTE:
    case Version::PC_V2:
      for (const auto& it : files) {
        add_qst_open_file_command_t<PSOCommandHeaderPC, S_OpenFile_PC_GC_44_A6>(
            w, name, it.first, xb_filename, quest_number, it.second->size(), is_dlq_encoded, has_pvr);
      }
      for (const auto& it : files) {
        add_qst_write_file_commands_t<PSOCommandHeaderPC>(w, it.first, *it.second, is_dlq_encoded, false);
      }
      break;
    case Version::GC_NTE:
    case Version::GC_V3:
    case Version::GC_EP3_NTE:
    case Version::GC_EP3:
      for (const auto& it : files) {
        add_qst_open_file_command_t<PSOCommandHeaderDCV3, S_OpenFile_PC_GC_44_A6>(
            w, name, it.first, xb_filename, quest_number, it.second->size(), is_dlq_encoded, has_pvr);
      }
      for (const auto& it : files) {
        add_qst_write_file_commands_t<PSOCommandHeaderDCV3>(w, it.first, *it.second, is_dlq_encoded, false);
      }
      break;
    case Version::XB_V3:
      for (const auto& it : files) {
        add_qst_open_file_command_t<PSOCommandHeaderDCV3, S_OpenFile_XB_44_A6>(
            w, name, it.first, xb_filename, quest_number, it.second->size(), is_dlq_encoded, has_pvr);
      }
      for (const auto& it : files) {
        add_qst_write_file_commands_t<PSOCommandHeaderDCV3>(w, it.first, *it.second, is_dlq_encoded, false);
      }
      break;
    case Version::BB_V4:
      for (const auto& it : files) {
        add_qst_open_file_command_t<PSOCommandHeaderBB, S_OpenFile_BB_44_A6>(
            w, name, it.first, xb_filename, quest_number, it.second->size(), is_dlq_encoded, has_pvr);
      }
      for (const auto& it : files) {
        add_qst_write_file_commands_t<PSOCommandHeaderBB>(w, it.first, *it.second, is_dlq_encoded, true);
      }
      break;
    default:
      throw std::logic_error("invalid game version");
  }

  return std::move(w.str());
}

template <bool BE>
struct PSOMemCardDLQFileEncryptedHeaderT {
  U32T<BE> round2_seed;
  // To compute checksum, set checksum to zero, then compute the CRC32 of the entire data section, including this
  // header struct (but not the unencrypted header struct).
  U32T<BE> checksum;
  le_uint32_t decompressed_size;
  le_uint32_t round3_seed;
  // Data follows here.
} __packed_ws_be__(PSOMemCardDLQFileEncryptedHeaderT, 0x10);
using PSOVMSDLQFileEncryptedHeader = PSOMemCardDLQFileEncryptedHeaderT<false>;
using PSOGCIDLQFileEncryptedHeader = PSOMemCardDLQFileEncryptedHeaderT<true>;

template <bool BE>
std::string decrypt_download_quest_data_section(
    const void* data_section, size_t size, uint32_t seed, bool skip_checksum = false, bool is_ep3_trial = false) {
  std::string decrypted = decrypt_data_section<BE>(data_section, size, seed);

  size_t orig_size = decrypted.size();
  decrypted.resize((decrypted.size() + 3) & (~3));

  // Other PSO save files have the round 2 seed at the end, not at the beginning. Presumably this is because the
  // system, character, and Guild Card files are a constant size, but download quest files can vary in size.
  using HeaderT = PSOMemCardDLQFileEncryptedHeaderT<BE>;
  auto* header = reinterpret_cast<HeaderT*>(decrypted.data());
  PSOV2Encryption round2_crypt(header->round2_seed);
  round2_crypt.encrypt_t<BE>(decrypted.data() + 4, (decrypted.size() - 4));

  if (is_ep3_trial) {
    phosg::StringReader r(decrypted);
    r.skip(16);
    if (r.readx(15) != "SONICTEAM,SEGA.") {
      throw std::runtime_error("Episode 3 GCI file is not a quest");
    }
    r.skip(9);

    // Some Ep3 trial download quests don't have a stop opcode in the PRS stream; it seems the client just
    // automatically stops when the correct amount of data has been produced. To handle this, we allow the PRS stream
    // to be unterminated here.
    size_t decompressed_size = prs_decompress_size(
        r.getv(r.remaining(), false), r.remaining(), sizeof(Episode3::MapDefinitionTrial), true);
    if (decompressed_size < sizeof(Episode3::MapDefinitionTrial)) {
      throw std::runtime_error(std::format(
          "decompressed size ({}) does not match expected size ({})",
          decompressed_size, sizeof(Episode3::MapDefinitionTrial)));
    }
    return decrypted.substr(0x28);

  } else {
    if (header->decompressed_size & 0xFFF00000) {
      throw std::runtime_error(std::format("decompressed_size too large ({:08X})", header->decompressed_size));
    }

    if (!skip_checksum) {
      uint32_t expected_crc = header->checksum;
      header->checksum = 0;
      uint32_t actual_crc = phosg::crc32(decrypted.data(), orig_size);
      header->checksum = expected_crc;
      if (expected_crc != actual_crc && expected_crc != phosg::bswap32(actual_crc)) {
        throw std::runtime_error(std::format(
            "incorrect decrypted data section checksum: expected {:08X}; received {:08X}", expected_crc, actual_crc));
      }
    }

    // Unlike the above rounds, round 3 is always little-endian (it corresponds to the round of encryption done on the
    // server before sending the file to the client in the first place)
    PSOV2Encryption(header->round3_seed).decrypt(decrypted.data() + sizeof(HeaderT), decrypted.size() - sizeof(HeaderT));
    decrypted.resize(orig_size);

    // Some download quest GCI files have decompressed_size fields that are 8 bytes smaller than the actual
    // decompressed size of the data. They seem to work fine, so we accept both cases as correct.
    size_t decompressed_size = prs_decompress_size(
        decrypted.data() + sizeof(HeaderT), decrypted.size() - sizeof(HeaderT));
    size_t expected_decompressed_size = header->decompressed_size;
    if ((decompressed_size != expected_decompressed_size) && (decompressed_size != expected_decompressed_size - 8)) {
      throw std::runtime_error(std::format(
          "decompressed size ({}) does not match expected size ({})", decompressed_size, expected_decompressed_size));
    }

    return decrypted.substr(sizeof(HeaderT));
  }
}

template <bool BE>
std::string find_seed_and_decrypt_download_quest_data_section(
    const void* data_section, size_t size, bool skip_checksum, bool is_ep3_trial, size_t num_threads) {
  std::mutex result_lock;
  std::string result;
  uint64_t result_seed = phosg::parallel_blocks<uint64_t>([&](uint64_t seed, size_t) {
    try {
      std::string ret = decrypt_download_quest_data_section<BE>(data_section, size, seed, skip_checksum, is_ep3_trial);
      std::lock_guard g(result_lock);
      result = std::move(ret);
      return true;
    } catch (const std::runtime_error& e) {
      return false;
    }
  },
      0, 0x100000000, 0x1000, num_threads);

  if (!result.empty() && (result_seed < 0x100000000)) {
    static_game_data_log.info_f("Found seed {:08X}", result_seed);
    return result;
  } else {
    throw std::runtime_error("no seed found");
  }
}

std::string decode_gci_data(
    const std::string& data, ssize_t find_seed_num_threads, int64_t known_seed, bool skip_checksum) {
  phosg::StringReader r(data);
  const auto& header = r.get<PSOGCIFileHeader>();
  header.check();

  if (header.is_ep12()) {
    const auto& dlq_header = r.get<PSOGCIDLQFileEncryptedHeader>(false);
    // Unencrypted GCI files appear to always have zeroes in these fields. Encrypted GCI files are highly unlikely to
    // have zeroes in ALL of these fields, so assume it's encrypted if any of them are nonzero.
    if (dlq_header.round2_seed || dlq_header.checksum || dlq_header.round3_seed) {
      if (known_seed >= 0) {
        return decrypt_download_quest_data_section<true>(
            r.getv(header.data_size), header.data_size, known_seed, skip_checksum, false);

      } else if (header.embedded_seed != 0) {
        return decrypt_download_quest_data_section<true>(
            r.getv(header.data_size), header.data_size, header.embedded_seed, skip_checksum, false);

      } else {
        if (find_seed_num_threads < 0) {
          throw std::runtime_error("file is encrypted");
        }
        if (find_seed_num_threads == 0) {
          find_seed_num_threads = std::thread::hardware_concurrency();
        }
        return find_seed_and_decrypt_download_quest_data_section<true>(
            r.getv(header.data_size), header.data_size, skip_checksum, false, find_seed_num_threads);
      }

    } else { // Unencrypted GCI format
      r.skip(sizeof(PSOGCIDLQFileEncryptedHeader));
      std::string compressed_data{r.readx(header.data_size - sizeof(PSOGCIDLQFileEncryptedHeader))};
      size_t decompressed_bytes = prs_decompress_size(compressed_data);

      size_t expected_decompressed_bytes = dlq_header.decompressed_size - 8;
      if (decompressed_bytes < expected_decompressed_bytes) {
        throw std::runtime_error(std::format(
            "GCI decompressed data is smaller than expected size (have 0x{:X} bytes, expected 0x{:X} bytes)",
            decompressed_bytes, expected_decompressed_bytes));
      }

      return compressed_data;
    }

  } else if (header.is_ep3()) {
    if (header.is_nte()) {
      if (known_seed >= 0) {
        return decrypt_download_quest_data_section<true>(
            r.getv(header.data_size), header.data_size, known_seed, true, true);
      } else {
        if (find_seed_num_threads < 0) {
          throw std::runtime_error("file is encrypted");
        }
        if (find_seed_num_threads == 0) {
          find_seed_num_threads = std::thread::hardware_concurrency();
        }
        return find_seed_and_decrypt_download_quest_data_section<true>(
            r.getv(header.data_size), header.data_size, true, true, find_seed_num_threads);
      }

    } else {
      // The first 0x10 bytes in the data segment appear to be unused. In most files I've seen, the last half of it (8
      // bytes) are duplicates of the first 8 bytes of the unscrambled, compressed data, though this is the result of
      // an uninitialized memory bug when the client encodes the file and not an actual constraint on what should be in
      // these 8 bytes.
      r.skip(16);
      // The game treats this field as a 16-byte string (including the \0). The 8 bytes after it appear to be
      // completely unused.
      if (r.readx(15) != "SONICTEAM,SEGA.") {
        throw std::runtime_error("Episode 3 GCI file is not a quest");
      }
      r.skip(9);

      std::string decrypted{r.readx(header.data_size - 40)};

      // For some reason, Sega decided not to encrypt Episode 3 quest files in the same way as Episodes 1&2 quest files
      // (see above). Instead, they just wrote a fairly trivial XOR loop over the first 0x100 bytes, leaving the
      // remaining bytes completely unencrypted (but still compressed).
      size_t unscramble_size = std::min<size_t>(0x100, data.size());
      decrypt_trivial_gci_data(decrypted.data(), unscramble_size, 0);

      size_t decompressed_size = prs_decompress_size(decrypted);
      if (decompressed_size != sizeof(Episode3::MapDefinition)) {
        throw std::runtime_error(std::format(
            "decompressed quest is 0x{:X} bytes; expected 0x{:X} bytes",
            decompressed_size, sizeof(Episode3::MapDefinition)));
      }
      return decrypted;
    }

  } else {
    throw std::runtime_error("unknown game name in GCI header");
  }
}

std::string decrypt_vms_v1_data_section(const void* data_section, size_t size) {
  phosg::StringReader r(data_section, size);
  uint32_t expected_decompressed_size = r.get_u32l();
  uint32_t seed = r.get_u32l();

  std::string data{r.read(r.remaining())};

  size_t orig_size = data.size();
  data.resize((orig_size + 3) & (~3));
  PSOV2Encryption(seed).decrypt(data.data(), data.size());
  data.resize(orig_size);

  size_t actual_decompressed_size = prs_decompress_size(data);
  if (actual_decompressed_size != expected_decompressed_size) {
    throw std::runtime_error(std::format(
        "decompressed size ({}) does not match size in header ({})",
        actual_decompressed_size, expected_decompressed_size));
  }

  return data;
}

std::string decode_vms_data(
    const std::string& data, ssize_t find_seed_num_threads, int64_t known_seed, bool skip_checksum) {
  phosg::StringReader r(data);
  const auto& header = r.get<PSOVMSFileHeader>();
  if (!header.checksum_correct()) {
    throw std::runtime_error("VMS file unencrypted header checksum is incorrect");
  }
  r.skip(header.num_icons * 0x200);

  const void* data_section = r.getv(header.data_size);
  try {
    return decrypt_vms_v1_data_section(data_section, header.data_size);
  } catch (const std::exception& e) {
  }

  if (known_seed >= 0) {
    return decrypt_download_quest_data_section<false>(data_section, header.data_size, known_seed);

  } else {
    if (find_seed_num_threads < 0) {
      throw std::runtime_error("file is encrypted");
    }
    if (find_seed_num_threads == 0) {
      find_seed_num_threads = std::thread::hardware_concurrency();
    }
    return find_seed_and_decrypt_download_quest_data_section<false>(
        data_section, header.data_size, skip_checksum, 0, find_seed_num_threads);
  }
}

std::string decode_dlq_data(const std::string& data) {
  phosg::StringReader r(data);
  uint32_t decompressed_size = r.get_u32l();
  uint32_t key = r.get_u32l();

  // The compressed data size does not need to be a multiple of 4, but the V2 encryption (which is used for all
  // download quests, even in V3) requires the data size to be a multiple of 4. We'll just temporarily stick a few
  // bytes on the end, then throw them away later if needed.
  std::string decrypted{r.read(r.remaining())};
  PSOV2Encryption encr(key);
  size_t original_size = decrypted.size();
  decrypted.resize((decrypted.size() + 3) & (~3));
  encr.decrypt(decrypted);
  decrypted.resize(original_size);

  if (prs_decompress_size(decrypted) != decompressed_size) {
    throw std::runtime_error("decompressed size does not match size in header");
  }

  return decrypted;
}

template <typename HeaderT, typename OpenFileT>
static std::unordered_map<std::string, std::string> decode_qst_data_t(const std::string& data) {
  phosg::StringReader r(data);

  struct File {
    struct Block {
      uint32_t index = 0;
      const void* data = nullptr;
      size_t size = 0;
    };
    std::deque<Block> blocks;
    size_t total_size = 0;
  };
  std::unordered_map<std::string, File> files;

  QuestFormat subformat = QuestFormat::QST; // Stand-in for unknown
  bool assemble_in_order = true;
  while (!r.eof()) {
    // Handle BB's implicit 8-byte command alignment
    static constexpr size_t alignment = sizeof(HeaderT);
    size_t next_command_offset = (r.where() + (alignment - 1)) & ~(alignment - 1);
    r.go(next_command_offset);
    if (r.eof()) {
      break;
    }

    const auto& header = r.get<HeaderT>();

    if (header.command == 0x44 || header.command == 0x13) {
      if (subformat == QuestFormat::QST) {
        subformat = QuestFormat::BIN_DAT;
      } else if (subformat != QuestFormat::BIN_DAT) {
        throw std::runtime_error("QST file contains mixed download and non-download commands");
      }
    } else if (header.command == 0xA6 || header.command == 0xA7) {
      if (subformat == QuestFormat::QST) {
        subformat = QuestFormat::BIN_DAT_DLQ;
      } else if (subformat != QuestFormat::BIN_DAT_DLQ) {
        throw std::runtime_error("QST file contains mixed download and non-download commands");
      }
    }

    if (header.command == 0x44 || header.command == 0xA6) {
      if (header.size != sizeof(HeaderT) + sizeof(OpenFileT)) {
        throw std::runtime_error("qst open file command has incorrect size");
      }
      const auto& cmd = r.get<OpenFileT>();
      std::string internal_filename = cmd.filename.decode();
      if (!files.emplace(internal_filename, File{{}, cmd.file_size}).second) {
        throw std::runtime_error("qst opens the same file multiple times: " + internal_filename);
      }

    } else if (header.command == 0x13 || header.command == 0xA7) {
      // We have to allow larger commands here, because it seems some tools encoded QST files with BB's extra 4 padding
      // bytes included in the command size.
      if (header.size < sizeof(HeaderT) + sizeof(S_WriteFile_13_A7)) {
        throw std::runtime_error("qst write file command has incorrect size");
      }
      const auto& cmd = r.get<S_WriteFile_13_A7>();
      std::string filename = cmd.filename.decode();
      if (cmd.data_size > 0x400) {
        throw std::runtime_error(std::format(
            "qst chunk {}:{:02X} has invalid size {:08X}", filename, header.flag, cmd.data_size));
      }

      auto& file = files.at(filename);
      size_t offset = header.flag * 0x400;
      if (offset + cmd.data_size > file.total_size) {
        throw std::runtime_error(std::format("qst chunk {}:{:02X} extends beyond end of file", filename, header.flag));
      }
      auto& block = file.blocks.emplace_back();
      block.index = header.flag;
      block.data = cmd.data.data();
      block.size = cmd.data_size;

      if (header.flag) {
        assemble_in_order = false;
      }

    } else {
      throw std::runtime_error("invalid command in qst file");
    }
  }

  // QST is an unfortunately underspecified format, and there are technically many versions of it out there (though I'm
  // sure no one has ever thought much about this). Here we handle one of the format's quirks, in which some QST files
  // have all zeroes for chunk indexes, so we just assume in that case that the chunks are in the correct order in the
  // source file.
  std::unordered_map<std::string, std::string> ret;
  for (const auto& [name, file] : files) {
    std::string& assembled_file = ret.emplace(name, "").first->second;
    if (assemble_in_order) {
      static_game_data_log.warning_f(
          "QST file entry {} is missing block indexes; assuming blocks are assembled in order", name);
      for (const auto& block : file.blocks) {
        assembled_file.append(reinterpret_cast<const char*>(block.data), block.size);
      }
    } else {
      assembled_file.resize(file.total_size, 0x00);
      for (const auto& block : file.blocks) {
        memcpy(assembled_file.data() + block.index * 0x400, block.data, block.size);
      }
    }
  }

  if (subformat == QuestFormat::BIN_DAT_DLQ) {
    for (auto& [filename, data] : ret) {
      if (filename.ends_with(".bin") || filename.ends_with(".dat")) {
        data = decode_dlq_data(data);
      }
    }
  }

  return ret;
}

std::unordered_map<std::string, std::string> decode_qst_data(const std::string& data) {
  // QST files start with an open file command, but the format differs depending on the PSO version that the qst file
  // is for. We can detect the format from the first 4 bytes in the file:
  // - BB:    58 00 44 00 or 58 00 A6 00
  // - PC:    3C 00 44 ?? or 3C 00 A6 ??
  // - DC/GC: 44 ?? 3C 00 or A6 ?? 3C 00
  // - XB:    44 ?? 54 00 or A6 ?? 54 00
  phosg::StringReader r(data);
  uint32_t signature = r.get_u32b();
  if ((signature == 0x58004400) || (signature == 0x5800A600)) {
    return decode_qst_data_t<PSOCommandHeaderBB, S_OpenFile_BB_44_A6>(data);
  } else if (((signature & 0xFFFFFF00) == 0x3C004400) || ((signature & 0xFFFFFF00) == 0x3C00A600)) {
    return decode_qst_data_t<PSOCommandHeaderPC, S_OpenFile_PC_GC_44_A6>(data);
  } else if (((signature & 0xFF00FFFF) == 0x44003C00) || ((signature & 0xFF00FFFF) == 0xA6003C00)) {
    // In PSO DC, the type field is only one byte, but in V3 it's two bytes and the filename was shifted over by one
    // byte. To detect this, we check if the V3 type field has a reasonable value, and if not, we assume the file is
    // for PSO DC.
    if (r.pget_u16l(sizeof(PSOCommandHeaderDCV3) + offsetof(S_OpenFile_PC_GC_44_A6, type)) > 3) {
      return decode_qst_data_t<PSOCommandHeaderDCV3, S_OpenFile_DC_44_A6>(data);
    } else {
      return decode_qst_data_t<PSOCommandHeaderDCV3, S_OpenFile_PC_GC_44_A6>(data);
    }
  } else if (((signature & 0xFF00FFFF) == 0x44005400) || ((signature & 0xFF00FFFF) == 0xA6005400)) {
    return decode_qst_data_t<PSOCommandHeaderDCV3, S_OpenFile_XB_44_A6>(data);
  } else {
    throw std::runtime_error("invalid qst file format");
  }
}

std::string Quest::encode_qst(const Variant& var) const {
  std::unordered_map<std::string, std::shared_ptr<const std::string>> files;
  files.emplace(std::format("quest{}.bin", this->gmeta.quest_number), var.bin_data);
  files.emplace(std::format("quest{}.dat", this->gmeta.quest_number), var.dat_data);
  if (var.pvr_data) {
    files.emplace(std::format("quest{}.pvr", this->gmeta.quest_number), var.pvr_data);
  }
  char lang_ch = tolower(char_for_language(var.vmeta.language));
  return encode_qst_file(
      files,
      var.vmeta.name,
      this->gmeta.quest_number,
      std::format("quest{}_{:c}.dat", this->gmeta.quest_number, lang_ch), // xb_filename
      var.vmeta.version,
      var.is_dlq_encoded,
      !!var.pvr_data);
}
