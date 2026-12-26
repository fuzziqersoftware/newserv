#pragma once

#include <inttypes.h>

#include <array>
#include <phosg/Types.hh>
#include <resource_file/ResourceTypes.hh>
#include <string>
#include <vector>

enum class Version {
  PC_PATCH = 0,
  BB_PATCH = 1,
  DC_NTE = 2,
  DC_11_2000 = 3,
  DC_V1 = 4,
  DC_V2 = 5,
  PC_NTE = 6,
  PC_V2 = 7,
  GC_NTE = 8,
  GC_V3 = 9,
  GC_EP3_NTE = 10,
  GC_EP3 = 11,
  XB_V3 = 12,
  BB_V4 = 13,
  UNKNOWN = 15,
};

constexpr std::array<Version, 14> ALL_VERSIONS = {
    Version::PC_PATCH,
    Version::BB_PATCH,
    Version::DC_NTE,
    Version::DC_11_2000,
    Version::DC_V1,
    Version::DC_V2,
    Version::PC_NTE,
    Version::PC_V2,
    Version::GC_NTE,
    Version::GC_V3,
    Version::GC_EP3_NTE,
    Version::GC_EP3,
    Version::XB_V3,
    Version::BB_V4,
};
constexpr std::array<Version, 12> ALL_NON_PATCH_VERSIONS = {
    Version::DC_NTE,
    Version::DC_11_2000,
    Version::DC_V1,
    Version::DC_V2,
    Version::PC_NTE,
    Version::PC_V2,
    Version::GC_NTE,
    Version::GC_V3,
    Version::GC_EP3_NTE,
    Version::GC_EP3,
    Version::XB_V3,
    Version::BB_V4,
};
constexpr std::array<Version, 10> ALL_ARPG_SEMANTIC_VERSIONS = {
    Version::DC_NTE,
    Version::DC_11_2000,
    Version::DC_V1,
    Version::DC_V2,
    Version::PC_NTE,
    Version::PC_V2,
    Version::GC_NTE,
    Version::GC_V3,
    Version::XB_V3,
    Version::BB_V4,
};

constexpr size_t NUM_VERSIONS = ALL_VERSIONS.size();
constexpr size_t NUM_PATCH_VERSIONS = static_cast<size_t>(Version::BB_PATCH) + 1;
constexpr size_t NUM_NON_PATCH_VERSIONS = NUM_VERSIONS - NUM_PATCH_VERSIONS;

static_assert(NUM_NON_PATCH_VERSIONS == 12, "Don't forget to update VersionNameColors in config.json");

template <>
const char* phosg::name_for_enum<Version>(Version v);
template <>
Version phosg::enum_for_name<Version>(const char* name);

constexpr bool is_any_nte(Version version) {
  return (version == Version::DC_NTE) ||
      (version == Version::DC_11_2000) ||
      (version == Version::PC_NTE) ||
      (version == Version::GC_NTE) ||
      (version == Version::GC_EP3_NTE);
}

constexpr bool is_patch(Version version) {
  return (version == Version::PC_PATCH) || (version == Version::BB_PATCH);
}
constexpr bool is_pre_v1(Version version) {
  return (version == Version::DC_NTE) || (version == Version::DC_11_2000);
}
constexpr bool is_v1(Version version) {
  return (version == Version::DC_NTE) || (version == Version::DC_11_2000) || (version == Version::DC_V1);
}
constexpr bool is_v2(Version version) {
  return (version == Version::DC_V2) || (version == Version::PC_NTE) || (version == Version::PC_V2) || (version == Version::GC_NTE);
}
constexpr bool is_v1_or_v2(Version version) {
  return is_v1(version) || is_v2(version);
}
constexpr bool is_v3(Version version) {
  return (version == Version::GC_V3) ||
      (version == Version::GC_EP3_NTE) ||
      (version == Version::GC_EP3) ||
      (version == Version::XB_V3);
}
constexpr bool is_v4(Version version) {
  return (version == Version::BB_V4);
}

constexpr bool is_ep3(Version version) {
  return (version == Version::GC_EP3_NTE) || (version == Version::GC_EP3);
}

constexpr bool is_dc(Version version) {
  return (version == Version::DC_NTE) ||
      (version == Version::DC_11_2000) ||
      (version == Version::DC_V1) ||
      (version == Version::DC_V2);
}
constexpr bool is_gc(Version version) {
  return (version == Version::GC_NTE) ||
      (version == Version::GC_V3) ||
      (version == Version::GC_EP3_NTE) ||
      (version == Version::GC_EP3);
}

constexpr bool is_sh4(Version version) {
  return (version == Version::DC_NTE) ||
      (version == Version::DC_11_2000) ||
      (version == Version::DC_V1) ||
      (version == Version::DC_V2);
}
constexpr bool is_x86(Version version) {
  return (version == Version::PC_PATCH) ||
      (version == Version::BB_PATCH) ||
      (version == Version::PC_NTE) ||
      (version == Version::PC_V2) ||
      (version == Version::XB_V3) ||
      (version == Version::BB_V4);
}
constexpr bool is_ppc(Version version) {
  return (version == Version::GC_NTE) ||
      (version == Version::GC_V3) ||
      (version == Version::GC_EP3_NTE) ||
      (version == Version::GC_EP3);
}

constexpr bool is_big_endian(Version version) {
  return (version == Version::GC_NTE) ||
      (version == Version::GC_V3) ||
      (version == Version::GC_EP3_NTE) ||
      (version == Version::GC_EP3);
}
constexpr bool uses_v2_encryption(Version version) {
  return (version == Version::PC_PATCH) ||
      (version == Version::BB_PATCH) ||
      (version == Version::DC_NTE) ||
      (version == Version::DC_V1) ||
      (version == Version::DC_V2) ||
      (version == Version::PC_NTE) ||
      (version == Version::PC_V2) ||
      (version == Version::GC_NTE);
}
constexpr bool uses_v3_encryption(Version version) {
  return (version == Version::GC_V3) ||
      (version == Version::GC_EP3_NTE) ||
      (version == Version::GC_EP3) ||
      (version == Version::XB_V3);
}
constexpr bool uses_v4_encryption(Version version) {
  return (version == Version::BB_V4);
}

constexpr bool uses_utf16(Version version) {
  return (version == Version::PC_PATCH) ||
      (version == Version::BB_PATCH) ||
      (version == Version::PC_NTE) ||
      (version == Version::PC_V2) ||
      (version == Version::BB_V4);
}

enum class SpecificVersion : uint32_t {
  ANY_SH4 = ResourceDASM::resource_type("SH4\0"),
  ANY_PPC = ResourceDASM::resource_type("PPC\0"),
  ANY_X86 = ResourceDASM::resource_type("X86\0"),

  DC_NTE = ResourceDASM::resource_type("1OJ1"),
  DC_11_2000_PROTOTYPE = ResourceDASM::resource_type("1OJ2"),
  DC_12_2000_PROTOTYPE = ResourceDASM::resource_type("1OJ3"),
  DC_01_2001_PROTOTYPE = ResourceDASM::resource_type("1OJ4"),
  DC_V1_JP = ResourceDASM::resource_type("1OJF"),
  DC_V1_US = ResourceDASM::resource_type("1OEF"),
  DC_V1_EU = ResourceDASM::resource_type("1OPF"),
  DC_V1_EU_INDETERMINATE = ResourceDASM::resource_type("1OP\0"),
  DC_V1_INDETERMINATE = ResourceDASM::resource_type("1O\0\0"),
  DC_V2_06_08_2001_PROTOTYPE = ResourceDASM::resource_type("2OJ4"),
  DC_V2_22_08_2001_PROTOTYPE = ResourceDASM::resource_type("2OJ5"),
  DC_V2_JP = ResourceDASM::resource_type("2OJF"),
  DC_V2_US = ResourceDASM::resource_type("2OEF"),
  DC_V2_EU = ResourceDASM::resource_type("2OPF"),
  DC_V2_INDETERMINATE = ResourceDASM::resource_type("2O\0\0"),
  PC_V2_INDETERMINATE = ResourceDASM::resource_type("2W\0\0"),
  PC_V2_NTE = ResourceDASM::resource_type("2W00"),
  PC_V2_COMMON = ResourceDASM::resource_type("2W23"),
  PC_V2_FINAL = ResourceDASM::resource_type("2W35"),
  GC_NTE = ResourceDASM::resource_type("3OJT"),
  GC_GAMEJAM = ResourceDASM::resource_type("3OJD"),
  GC_V3_JP_12 = ResourceDASM::resource_type("3OJ2"),
  GC_V3_JP_13 = ResourceDASM::resource_type("3OJ3"),
  GC_V3_JP_14 = ResourceDASM::resource_type("3OJ4"),
  GC_V3_JP_15 = ResourceDASM::resource_type("3OJ5"),
  GC_V3_US_10 = ResourceDASM::resource_type("3OE0"),
  GC_V3_US_11 = ResourceDASM::resource_type("3OE1"),
  GC_V3_US_12 = ResourceDASM::resource_type("3OE2"),
  GC_V3_EU = ResourceDASM::resource_type("3OP0"),
  GC_V3_INDETERMINATE = ResourceDASM::resource_type("3O\0\0"),
  GC_EP3_JP_INDETERMINATE = ResourceDASM::resource_type("3SJ\0"),
  GC_EP3_NTE = ResourceDASM::resource_type("3SJT"),
  GC_EP3_JP = ResourceDASM::resource_type("3SJ0"),
  GC_EP3_US = ResourceDASM::resource_type("3SE0"),
  GC_EP3_EU = ResourceDASM::resource_type("3SP0"),
  XB_V3_BETA = ResourceDASM::resource_type("4OJB"),
  XB_V3_JP_DISC = ResourceDASM::resource_type("4OJD"),
  XB_V3_JP_TU = ResourceDASM::resource_type("4OJU"),
  XB_V3_US_DISC = ResourceDASM::resource_type("4OED"),
  XB_V3_US_TU = ResourceDASM::resource_type("4OEU"),
  XB_V3_EU_DISC = ResourceDASM::resource_type("4OPD"),
  XB_V3_EU_TU = ResourceDASM::resource_type("4OPU"),
  XB_V3_INDETERMINATE = ResourceDASM::resource_type("4O\0\0"),
  BB_V4_1_24_3 = ResourceDASM::resource_type("50YJ"),
  BB_V4_1_25_11 = ResourceDASM::resource_type("59NJ"),
  BB_V4_1_25_13 = ResourceDASM::resource_type("59NL"),
  BB_V4_INDETERMINATE = ResourceDASM::resource_type("5\0\0\0"),
  INDETERMINATE = ResourceDASM::resource_type("\0\0\0\0"),
};

constexpr SpecificVersion mask_specific_version(SpecificVersion sv, uint32_t mask) {
  return static_cast<SpecificVersion>(static_cast<uint32_t>(sv) & mask);
}

uint32_t default_sub_version_for_version(Version version);
SpecificVersion default_specific_version_for_version(Version version, int64_t sub_version, uint64_t client_flags);
bool specific_version_is_indeterminate(SpecificVersion specific_version);
bool specific_version_is_dc(SpecificVersion specific_version);
bool specific_version_is_pc_v2(SpecificVersion specific_version);
bool specific_version_is_gc(SpecificVersion specific_version);
bool specific_version_is_xb(SpecificVersion specific_version);
bool specific_version_is_bb(SpecificVersion specific_version);

SpecificVersion specific_version_for_bb_version_string(const std::string& version_string);

SpecificVersion specific_version_for_str(const std::string& s);
std::string str_for_specific_version(SpecificVersion specific_version);

const std::vector<SpecificVersion>& specific_version_order();

enum class ServerBehavior {
  PC_CONSOLE_DETECT = 0,
  GAME_SERVER,
  PATCH_SERVER_PC,
  PATCH_SERVER_BB,
};

template <>
const char* phosg::name_for_enum<ServerBehavior>(ServerBehavior behavior);
template <>
ServerBehavior phosg::enum_for_name<ServerBehavior>(const char* name);

const char* file_path_token_for_version(Version version);

uint64_t generate_random_hardware_id(Version version);
