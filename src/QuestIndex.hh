#pragma once

#include <stdint.h>

#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "CommonItemSet.hh"
#include "ItemParameterTable.hh"
#include "Map.hh"
#include "PlayerSubordinates.hh"
#include "QuestMetadata.hh"
#include "QuestScript.hh"
#include "RareItemSet.hh"
#include "StaticGameData.hh"
#include "TeamIndex.hh"

enum class QuestFormat {
  BIN_DAT = 0,
  BIN_DAT_UNCOMPRESSED,
  BIN_DAT_GCI,
  BIN_DAT_VMS,
  BIN_DAT_DLQ,
  QST,
};

enum class QuestMenuType {
  NORMAL = 0,
  BATTLE = 1,
  CHALLENGE = 2,
  SOLO = 3,
  GOVERNMENT = 4,
  DOWNLOAD = 5,
  // 7 can't be used as a menu type (it enables the per-episode filter)
};

// This structure is only used while indexing quests; in the final QuestIndex, none of these are referenced - they are
// used to populate the Quest::Variant structs and then deleted.
struct QuestFile {
  enum class Type {
    UNKNOWN = 0,
    BIN,
    DAT,
    PVR,
    JSON,
  };
  enum class Encoding {
    UNKNOWN = 0,
    NONE,
    PRS,
    TEXT,
    GCI,
    VMS,
    DLQ,
  };
  Type type = Type::UNKNOWN;
  Encoding encoding = Encoding::UNKNOWN;
  std::filesystem::path source_path;
  std::filesystem::path collection_path;
  int64_t filename_quest_number = -1;
  Version filename_version = Version::UNKNOWN;
  Language filename_language = Language::UNKNOWN;

  std::shared_ptr<std::string> data; // Always present for BIN, DAT, PVR, and JSON; null for UNKNOWN
  std::unique_ptr<QuestGlobalMetadata> gmeta; // Non-null if type is BIN
  std::unique_ptr<QuestVariantMetadata> vmeta; // Non-null if type is BIN
  std::shared_ptr<MapFile> map_file; // Non-null if type is DAT
  phosg::JSON json; // Non-null if type is JSON

  QuestFile() = default;
  QuestFile(
      const std::filesystem::path& source_path,
      std::string&& data,
      const QuestOpcodeIndex& opcode_index,
      Version override_version = Version::UNKNOWN,
      Language override_language = Language::UNKNOWN);

  void ensure_compressed();
  void ensure_decompressed();

  void print_info(FILE* stream) const;
};

struct Quest {
  std::string collection_name;
  QuestGlobalMetadata gmeta;
  mutable std::shared_ptr<const SuperMap> supermap;

  struct Variant {
    std::filesystem::path bin_source_path;
    std::shared_ptr<const std::string> bin_data;
    QuestVariantMetadata vmeta;

    std::filesystem::path dat_source_path;
    std::shared_ptr<const std::string> dat_data;
    std::shared_ptr<const MapFile> map_file;

    std::filesystem::path pvr_source_path;
    std::shared_ptr<const std::string> pvr_data;

    bool is_dlq_encoded = false;

    inline bool is_valid() const {
      return (this->bin_data && this->dat_data && this->map_file);
    }

    inline std::shared_ptr<const std::string> decompressed_dat_data() const {
      return this->map_file->get_quest_data();
    }

    void set_bin_file(const QuestFile& qf);
    void set_dat_file(const QuestFile& qf);
    void set_pvr_file(const QuestFile& qf);
  };
  std::array<std::array<std::unique_ptr<Variant>, NUM_NON_PATCH_VERSIONS>, 8> variants;

  phosg::JSON json_contents;
  std::filesystem::path json_source_path;

  template <typename FnT>
    requires(std::is_invocable_r_v<void, FnT, Variant&>)
  void for_variants(Version v, Language l, const FnT& fn) {
    if ((v == Version::UNKNOWN) && (l == Language::UNKNOWN)) { // Applies to everything
      for (auto& lang_variants : this->variants) {
        for (auto& variant : lang_variants) {
          if (!variant) {
            variant = std::make_unique<Variant>();
          }
          fn(*variant);
        }
      }
    } else if (v == Version::UNKNOWN) { // Applies to specific language, all versions
      for (auto& variant : this->variants.at(static_cast<size_t>(l))) {
        if (!variant) {
          variant = std::make_unique<Variant>();
        }
        fn(*variant);
      }
    } else if (l == Language::UNKNOWN) { // Applies to specific version, all languages
      for (auto& lang_variants : this->variants) {
        auto& variant = lang_variants.at(static_cast<size_t>(v) - NUM_PATCH_VERSIONS);
        if (!variant) {
          variant = std::make_unique<Variant>();
        }
        fn(*variant);
      }
    } else { // Applies to specific language and version
      auto& variant = this->variants.at(static_cast<size_t>(l)).at(static_cast<size_t>(v) - NUM_PATCH_VERSIONS);
      if (!variant) {
        variant = std::make_unique<Variant>();
      }
      fn(*variant);
    }
  };

  Quest(
      uint32_t category_id,
      const std::string& collection_name,
      const std::vector<std::shared_ptr<QuestFile>>& files,
      phosg::JSON quest_json);
  Quest(const Quest&) = delete;
  Quest(Quest&&) = delete;
  Quest& operator=(const Quest&) = delete;
  Quest& operator=(Quest&&) = delete;

  void print_info(FILE* stream) const;
  phosg::JSON json() const;

  void add_file(std::shared_ptr<QuestFile> file);
  void assert_valid() const;

  std::shared_ptr<const SuperMap> get_supermap(int64_t random_seed) const;

  Variant* get_variant(Version v, Language l);
  const Variant* get_variant(Version v, Language l) const;
  Variant* find_variant(Version v, Language l, bool allow_language_fallback = true);
  const Variant* find_variant(Version v, Language l, bool allow_language_fallback = true) const;

  std::string encode_qst(const Variant& var) const;

  inline std::string client_bin_filename() const {
    return std::format("quest{}.bin", this->gmeta.quest_number);
  }
  inline std::string client_dat_filename() const {
    return std::format("quest{}.dat", this->gmeta.quest_number);
  }
  inline std::string client_pvr_filename() const {
    return std::format("quest{}.pvr", this->gmeta.quest_number);
  }
  inline std::string client_xb_filename(Language language) const {
    char lang_ch = static_cast<char>(tolower(char_for_language(language)));
    return std::format("quest{}_{:c}.dat", this->gmeta.quest_number, lang_ch);
  }
};

struct QuestIndex {
  struct Category {
    uint32_t category_id = 0;
    uint16_t enabled_flags = 0;
    std::string name;
    std::string description;
    std::filesystem::path root_path;
    std::map<uint32_t, std::shared_ptr<Quest>> quests_by_number;

    Category() = default;
    Category(std::filesystem::path root_path, const phosg::JSON& json);
    phosg::JSON json() const;

    [[nodiscard]] inline bool check_flag(QuestMenuType menu_type) const {
      return this->enabled_flags & (1 << static_cast<uint8_t>(menu_type));
    }
    [[nodiscard]] inline bool enable_episode_filter() const {
      return this->enabled_flags & 0x080;
    }
    [[nodiscard]] inline bool use_ep2_icon() const {
      return this->enabled_flags & 0x100;
    }
  };

  std::shared_ptr<const QuestOpcodeIndex> opcode_index;
  std::string root_directory;

  std::map<uint32_t, std::shared_ptr<Category>> categories;
  std::map<uint32_t, std::shared_ptr<Quest>> quests_by_number;

  QuestIndex(
      std::shared_ptr<const QuestOpcodeIndex> opcode_index,
      const std::string& directory,
      std::unordered_map<std::string, Category>&& global_categories);
  phosg::JSON json() const;

  std::shared_ptr<const Quest> get(uint32_t quest_number) const;

  enum class IncludeState {
    HIDDEN = 0,
    AVAILABLE,
    DISABLED,
  };
  using IncludeCondition = std::function<IncludeState(std::shared_ptr<const Quest>)>;

  std::vector<std::shared_ptr<const Category>> filter_categories(
      QuestMenuType menu_type,
      Episode episode,
      uint16_t version_flags,
      IncludeCondition include_condition = nullptr) const;
  std::vector<std::pair<QuestIndex::IncludeState, std::shared_ptr<const Quest>>> filter(
      Episode episode,
      uint16_t version_flags,
      uint32_t category_id,
      IncludeCondition include_condition = nullptr,
      size_t limit = 0) const;

  void check_all_variants(size_t num_threads = 1, bool allow_commit = false) const;

  void import_shell() const;
};

std::string encode_download_quest_data(
    const std::string& compressed_data, size_t decompressed_size = 0, int64_t encryption_seed = -1);
Quest::Variant create_download_quest_variant(
    const Quest::Variant& var, Language override_language = Language::UNKNOWN, int64_t encryption_seed = -1);

std::string encode_qst_file(
    const std::unordered_map<std::string, std::shared_ptr<const std::string>>& files,
    const std::string& name,
    uint32_t quest_number,
    const std::string& xb_filename,
    Version version,
    bool is_dlq_encoded,
    bool has_pvr);

std::string decode_gci_data(
    const std::string& data, ssize_t find_seed_num_threads = -1, int64_t known_seed = -1, bool skip_checksum = false);
std::string decode_vms_data(
    const std::string& data, ssize_t find_seed_num_threads = -1, int64_t known_seed = -1, bool skip_checksum = false);
std::string decode_dlq_data(const std::string& data);
std::unordered_map<std::string, std::string> decode_qst_data(const std::string& data);
