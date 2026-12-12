#pragma once

#include <functional>
#include <memory>
#include <phosg/Encoding.hh>
#include <string>
#include <vector>

#include "Text.hh"
#include "Types.hh"

class Client;

template <typename IntT>
struct SavedChoiceSearchConfigT {
  struct Entry {
    IntT parent_choice_id = 0;
    IntT choice_id = 0;
  } __attribute__((packed));
  parray<Entry, 5> entries;

  int32_t get_setting(uint16_t parent_choice_id) const {
    for (size_t z = 0; z < this->entries.size(); z++) {
      if (this->entries[z].parent_choice_id == parent_choice_id) {
        return this->entries[z].choice_id;
      }
    }
    return -1;
  }

  template <typename ToIntT>
  operator SavedChoiceSearchConfigT<ToIntT>() const {
    SavedChoiceSearchConfigT<ToIntT> ret;
    for (size_t z = 0; z < this->entries.size(); z++) {
      auto& ret_e = ret.entries[z];
      const auto& this_e = this->entries[z];
      ret_e.parent_choice_id = this_e.parent_choice_id;
      ret_e.choice_id = this_e.choice_id;
    }
    return ret;
  }
} __attribute__((packed));
using ProtoChoiceSearchConfig = SavedChoiceSearchConfigT<le_uint16_t>;
using SavedChoiceSearchConfig = SavedChoiceSearchConfigT<le_uint32_t>;
using SavedChoiceSearchConfigBE = SavedChoiceSearchConfigT<be_uint32_t>;
check_struct_size(ProtoChoiceSearchConfig, 0x14);
check_struct_size(SavedChoiceSearchConfig, 0x28);
check_struct_size(SavedChoiceSearchConfigBE, 0x28);

struct ChoiceSearchCategory {
  struct Choice {
    uint16_t id;
    const char* name;
  };

  uint16_t id;
  const char* name;
  std::vector<Choice> choices;
  std::function<bool(std::shared_ptr<Client> searcher_c, std::shared_ptr<Client> target_c, uint16_t choice_id)> client_matches;
};

extern const std::vector<ChoiceSearchCategory> CHOICE_SEARCH_CATEGORIES;
