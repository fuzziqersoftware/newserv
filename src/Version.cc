#include "Version.hh"

#include <strings.h>

#include <stdexcept>

#include "Client.hh"

template <>
const char* phosg::name_for_enum<Version>(Version v) {
  switch (v) {
    case Version::PC_PATCH:
      return "PC_PATCH";
    case Version::BB_PATCH:
      return "BB_PATCH";
    case Version::DC_NTE:
      return "DC_NTE";
    case Version::DC_11_2000:
      return "DC_11_2000";
    case Version::DC_V1:
      return "DC_V1";
    case Version::DC_V2:
      return "DC_V2";
    case Version::PC_NTE:
      return "PC_NTE";
    case Version::PC_V2:
      return "PC_V2";
    case Version::GC_NTE:
      return "GC_NTE";
    case Version::GC_V3:
      return "GC_V3";
    case Version::GC_EP3_NTE:
      return "GC_EP3_NTE";
    case Version::GC_EP3:
      return "GC_EP3";
    case Version::XB_V3:
      return "XB_V3";
    case Version::BB_V4:
      return "BB_V4";
    default:
      throw std::runtime_error("unknown version");
  }
}

template <>
Version phosg::enum_for_name<Version>(const char* name) {
  if (!strcmp(name, "PC_PATCH") || !strcmp(name, "pc-patch") || !strcasecmp(name, "patch")) {
    return Version::PC_PATCH;
  } else if (!strcmp(name, "BB_PATCH") || !strcmp(name, "bb-patch")) {
    return Version::BB_PATCH;
  } else if (!strcmp(name, "DC_NTE") || !strcmp(name, "dc-nte")) {
    return Version::DC_NTE;
  } else if (!strcmp(name, "DC_11_2000") || !strcmp(name, "dc-11-2000")) {
    return Version::DC_11_2000;
  } else if (!strcmp(name, "DC_V1") || !strcmp(name, "dc-v1") || !strcmp(name, "v1")) {
    return Version::DC_V1;
  } else if (!strcmp(name, "DC_V2") || !strcmp(name, "dc-v2") || !strcasecmp(name, "dc") || !strcasecmp(name, "v2")) {
    return Version::DC_V2;
  } else if (!strcmp(name, "PC_NTE") || !strcmp(name, "pc-nte")) {
    return Version::PC_NTE;
  } else if (!strcmp(name, "PC_V2") || !strcmp(name, "pc-v2") || !strcasecmp(name, "pc")) {
    return Version::PC_V2;
  } else if (!strcmp(name, "GC_NTE") || !strcmp(name, "gc-nte")) {
    return Version::GC_NTE;
  } else if (!strcmp(name, "GC_V3") || !strcmp(name, "gc-v3") || !strcasecmp(name, "gc") || !strcasecmp(name, "v3")) {
    return Version::GC_V3;
  } else if (!strcmp(name, "GC_EP3_NTE") || !strcmp(name, "gc-ep3-nte") || !strcmp(name, "ep3-nte")) {
    return Version::GC_EP3_NTE;
  } else if (!strcmp(name, "GC_EP3") || !strcmp(name, "gc-ep3") || !strcmp(name, "ep3")) {
    return Version::GC_EP3;
  } else if (!strcmp(name, "XB_V3") || !strcmp(name, "xb-v3") || !strcasecmp(name, "xb")) {
    return Version::XB_V3;
  } else if (!strcmp(name, "BB_V4") || !strcmp(name, "bb-v4") || !strcasecmp(name, "bb") || !strcasecmp(name, "v4")) {
    return Version::BB_V4;
  } else if (!strcmp(name, "UNKNOWN")) {
    return Version::UNKNOWN;
  } else {
    throw std::invalid_argument("incorrect version name");
  }
}

template <>
const char* phosg::name_for_enum<ServerBehavior>(ServerBehavior behavior) {
  switch (behavior) {
    case ServerBehavior::PC_CONSOLE_DETECT:
      return "pc_console_detect";
    case ServerBehavior::GAME_SERVER:
      return "game_server";
    case ServerBehavior::PATCH_SERVER_PC:
      return "patch_server_pc";
    case ServerBehavior::PATCH_SERVER_BB:
      return "patch_server_bb";
  }
  throw std::logic_error("invalid server behavior");
}

template <>
ServerBehavior phosg::enum_for_name<ServerBehavior>(const char* name) {
  if (!strcasecmp(name, "pc_console_detect")) {
    return ServerBehavior::PC_CONSOLE_DETECT;
  } else if (!strcasecmp(name, "game_server") || !strcasecmp(name, "game")) {
    return ServerBehavior::GAME_SERVER;
  } else if (!strcasecmp(name, "patch_server_pc") || !strcasecmp(name, "patch_pc")) {
    return ServerBehavior::PATCH_SERVER_PC;
  } else if (!strcasecmp(name, "patch_server_bb") || !strcasecmp(name, "patch_bb")) {
    return ServerBehavior::PATCH_SERVER_BB;
  } else {
    throw std::invalid_argument(std::format("incorrect server behavior name: {}", name));
  }
}

uint32_t default_sub_version_for_version(Version version) {
  switch (version) {
    case Version::DC_NTE:
      return 0x20;
    case Version::DC_11_2000:
      return 0x21;
    case Version::DC_V1:
      return 0x21;
    case Version::DC_V2:
      return 0x26;
    case Version::PC_NTE:
      return 0x28;
    case Version::PC_V2:
      return 0x29;
    case Version::GC_NTE:
    case Version::GC_V3:
    case Version::XB_V3:
      return 0x30;
    case Version::GC_EP3_NTE:
    case Version::GC_EP3:
      return 0x40;
    case Version::BB_V4:
      return 0x41;
    default:
      return 0x00;
  }
}

SpecificVersion default_specific_version_for_version(Version version, int64_t sub_version, uint64_t client_flags) {
  // For versions that don't support send_function_call by default, we need to set the specific_version based on
  // sub_version. Fortunately, all versions that share sub_version values also support send_function_call, so for those
  // versions we get the specific_version later by sending VersionDetect.
  switch (version) {
    case Version::DC_NTE:
      return SpecificVersion::DC_NTE;
    case Version::DC_11_2000:
      return SpecificVersion::DC_11_2000_PROTOTYPE;
    case Version::DC_V1:
      switch (sub_version) {
        case 0x20:
          return SpecificVersion::DC_V1_JP; // 1OJ1 and 1OJ2 use 0x20 also, but are detected without sub_version
        case 0x21:
          return SpecificVersion::DC_V1_US;
        case 0x22:
        case 0x23:
          if (client_flags & static_cast<uint64_t>(Client::Flag::RECEIVED_SHORT_LOGIN_DC)) {
            return SpecificVersion::DC_12_2000_PROTOTYPE; // 1OJ3
          } else {
            return SpecificVersion::DC_V1_EU_INDETERMINATE; // 1OPF or 1OJ4 (01/2001)
          }
        default:
          return SpecificVersion::DC_V1_INDETERMINATE;
      }
    case Version::DC_V2:
      return SpecificVersion::DC_V2_INDETERMINATE; // Need to send VersionDetect
    case Version::PC_NTE:
      return SpecificVersion::PC_V2_NTE;
    case Version::PC_V2:
      return SpecificVersion::PC_V2_INDETERMINATE; // Need to send checksum command
    case Version::GC_NTE:
      return SpecificVersion::GC_NTE;
    case Version::GC_V3:
      switch (sub_version) {
        case 0x32: // GC Ep1&2 EU 50Hz
        case 0x33: // GC Ep1&2 EU 60Hz
          return SpecificVersion::GC_V3_EU;
        case 0x36: // GC Ep1&2 US v1.2 (Plus)
        case 0x3A: // GC Ep1&2 US v1.2 (Plus) GMK edition (Return to Ragol)
          return SpecificVersion::GC_V3_US_12;
        case 0x34: // GC Ep1&2 JP v1.3
          return SpecificVersion::GC_V3_JP_13;
        case 0x35: // GC Ep1&2 JP v1.4 (Plus)
          return SpecificVersion::GC_V3_JP_14;
        case 0x39: // GC Ep1&2 JP v1.5 (Plus)
          return SpecificVersion::GC_V3_JP_15;
        case -1: // Initial check (before sub_version recognition)
        case 0x30: // GC Ep1&2 GameJam demo, GC Ep1&2 Trial Edition, GC Ep1&2 JP v1.2, at least one version of PSO XB
        case 0x31: // GC Ep1&2 US v1.0, GC US v1.1, XB US
        default:
          return SpecificVersion::GC_V3_INDETERMINATE; // Need to send VersionDetect
      }
      throw std::logic_error("this should be impossible");
    case Version::GC_EP3_NTE:
      return SpecificVersion::GC_EP3_NTE;
    case Version::GC_EP3:
      switch (sub_version) {
        case 0x41: // GC Ep3 US
          return SpecificVersion::GC_EP3_US;
        case 0x42: // GC Ep3 EU 50Hz
        case 0x43: // GC Ep3 EU 60Hz
          return SpecificVersion::GC_EP3_EU;
        case -1: // Initial check (before sub_version recognition)
        case 0x40: // GC Ep3 trial and GC Ep3 JP
        default:
          return SpecificVersion::GC_EP3_JP_INDETERMINATE; // Can determine version from verson in 61 command later
      }
    case Version::XB_V3:
      return SpecificVersion::XB_V3_INDETERMINATE; // Need to send VersionDetect
    case Version::BB_V4:
      return SpecificVersion::BB_V4_INDETERMINATE; // We should be able to determine version from initial login
    default:
      return SpecificVersion::INDETERMINATE;
  }
}

bool specific_version_is_indeterminate(SpecificVersion specific_version) {
  return ((static_cast<uint32_t>(specific_version) & 0x000000FF) == 0);
}

bool specific_version_is_dc(SpecificVersion specific_version) {
  uint8_t major_version = static_cast<uint32_t>(specific_version) >> 24;
  if (major_version < 0x31 || major_version > 0x32) {
    return false;
  }
  return !specific_version_is_pc_v2(specific_version);
}

bool specific_version_is_pc_v2(SpecificVersion specific_version) {
  // All v1 and v2 specific_versions are DC except these, which are PC
  return ((static_cast<uint32_t>(specific_version) & 0xFFFF0000) ==
      static_cast<uint32_t>(SpecificVersion::PC_V2_INDETERMINATE));
}

bool specific_version_is_gc(SpecificVersion specific_version) {
  // GC specific_versions are 3___
  return ((static_cast<uint32_t>(specific_version) & 0xFF000000) == 0x33000000);
}

bool specific_version_is_xb(SpecificVersion specific_version) {
  // XB specific_versions are 4O__
  return ((static_cast<uint32_t>(specific_version) & 0xFF000000) == 0x34000000);
}

bool specific_version_is_bb(SpecificVersion specific_version) {
  // BB specific_versions are 5XXX, where X is an encoding of the revision number
  return ((static_cast<uint32_t>(specific_version) & 0xFF000000) == 0x35000000);
}

SpecificVersion specific_version_for_bb_version_string(const std::string& version_string) {
  // Basic algorithm: take all numeric characters from the version string and ignore everything else. Treat that as a
  // decimal integer, then base36-encode it into the low 3 bytes of specific_version.
  uint64_t version = 0;
  for (char ch : version_string) {
    if (isdigit(ch)) {
      version = (version * 10) + (ch - '0');
    }
  }
  uint8_t shift = 0;
  uint32_t specific_version = 0;
  while (version) {
    if (shift > 16) {
      throw std::runtime_error("invalid version string");
    }
    uint8_t ch = (version % 36) + '0';
    version /= 36;
    if (ch > '9') {
      ch += 7;
    }
    specific_version |= (ch << shift);
    shift += 8;
  }
  if (!(specific_version & 0x00FF0000)) {
    specific_version |= 0x00300000;
  }
  if (!(specific_version & 0x0000FF00)) {
    specific_version |= 0x00003000;
  }
  if (!(specific_version & 0x000000FF)) {
    specific_version |= 0x00000030;
  }
  return static_cast<SpecificVersion>(0x35000000 | specific_version);
}

SpecificVersion specific_version_for_str(const std::string& s) {
  switch (s.size()) {
    case 0:
      return static_cast<SpecificVersion>(0);
    case 1:
      return static_cast<SpecificVersion>(s[0] << 24);
    case 2:
      return static_cast<SpecificVersion>((s[0] << 24) | (s[1] << 16));
    case 3:
      return static_cast<SpecificVersion>((s[0] << 24) | (s[1] << 16) | (s[2] << 8));
    case 4:
      return static_cast<SpecificVersion>((s[0] << 24) | (s[1] << 16) | (s[2] << 8) | s[3]);
    default:
      throw std::runtime_error("Invalid specific_version string");
  }
}

std::string str_for_specific_version(SpecificVersion specific_version) {
  std::string ret;
  for (size_t z = 0; z < 4; z++) {
    char ch = static_cast<uint32_t>(specific_version) >> (24 - (z << 3));
    ret.push_back(isalnum(ch) ? ch : '_');
  }
  return ret;
}

const std::vector<SpecificVersion>& specific_version_order() {
  static const std::vector<SpecificVersion> ret{
      SpecificVersion::ANY_SH4,
      SpecificVersion::ANY_PPC,
      SpecificVersion::ANY_X86,
      SpecificVersion::DC_NTE,
      SpecificVersion::DC_11_2000_PROTOTYPE,
      SpecificVersion::DC_12_2000_PROTOTYPE,
      SpecificVersion::DC_01_2001_PROTOTYPE,
      SpecificVersion::DC_V1_JP,
      SpecificVersion::DC_V1_US,
      SpecificVersion::DC_V1_EU,
      SpecificVersion::DC_V2_06_08_2001_PROTOTYPE,
      SpecificVersion::DC_V2_22_08_2001_PROTOTYPE,
      SpecificVersion::DC_V2_JP,
      SpecificVersion::DC_V2_US,
      SpecificVersion::DC_V2_EU,
      SpecificVersion::PC_V2_NTE,
      SpecificVersion::PC_V2_COMMON,
      SpecificVersion::PC_V2_FINAL,
      SpecificVersion::GC_NTE,
      SpecificVersion::GC_GAMEJAM,
      SpecificVersion::GC_V3_JP_12,
      SpecificVersion::GC_V3_JP_13,
      SpecificVersion::GC_V3_JP_14,
      SpecificVersion::GC_V3_JP_15,
      SpecificVersion::GC_V3_US_10,
      SpecificVersion::GC_V3_US_11,
      SpecificVersion::GC_V3_US_12,
      SpecificVersion::GC_V3_EU,
      SpecificVersion::GC_EP3_NTE,
      SpecificVersion::GC_EP3_JP,
      SpecificVersion::GC_EP3_US,
      SpecificVersion::GC_EP3_EU,
      SpecificVersion::XB_V3_BETA,
      SpecificVersion::XB_V3_JP_DISC,
      SpecificVersion::XB_V3_JP_TU,
      SpecificVersion::XB_V3_US_DISC,
      SpecificVersion::XB_V3_US_TU,
      SpecificVersion::XB_V3_EU_DISC,
      SpecificVersion::XB_V3_EU_TU,
      SpecificVersion::BB_V4_1_24_3,
      SpecificVersion::BB_V4_1_25_11,
      SpecificVersion::BB_V4_1_25_13,
  };
  return ret;
}

const char* file_path_token_for_version(Version version) {
  switch (version) {
    case Version::PC_PATCH:
      return "pc-patch";
    case Version::BB_PATCH:
      return "bb-patch";
    case Version::DC_NTE:
      return "dc-nte";
    case Version::DC_11_2000:
      return "dc-11-2000";
    case Version::DC_V1:
      return "dc-v1";
    case Version::DC_V2:
      return "dc-v2";
    case Version::PC_NTE:
      return "pc-nte";
    case Version::PC_V2:
      return "pc-v2";
    case Version::GC_NTE:
      return "gc-nte";
    case Version::GC_V3:
      return "gc-v3";
    case Version::GC_EP3_NTE:
      return "gc-ep3-nte";
    case Version::GC_EP3:
      return "gc-ep3";
    case Version::XB_V3:
      return "xb-v3";
    case Version::BB_V4:
      return "bb-v4";
    default:
      throw std::runtime_error("invalid game version");
  }
}

uint64_t generate_random_hardware_id(Version version) {
  switch (version) {
    case Version::DC_NTE:
    case Version::DC_11_2000:
    case Version::DC_V1:
    case Version::DC_V2:
      return phosg::random_object<uint64_t>() & 0x0000FFFFFFFFFFFF;
    case Version::PC_NTE:
    case Version::PC_V2:
      return 0x0000FFFFFFFFFFFF;
    case Version::GC_NTE:
      // On GC NTE, the low byte is uninitialized memory from the TProtocol constructor's stack
      return phosg::random_object<uint8_t>();
    case Version::GC_V3:
    case Version::GC_EP3_NTE:
    case Version::GC_EP3:
    case Version::XB_V3:
    case Version::BB_V4:
      return 0;
    default:
      throw std::runtime_error("invalid game version");
  }
}
