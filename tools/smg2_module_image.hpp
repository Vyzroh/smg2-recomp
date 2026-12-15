// SPDX-License-Identifier: GPL-3.0-or-later
// Builds the DOL image that gets recompiled. main.dol alone does not hold all
// the code the game runs: at boot it copies exception handlers into low memory
// and links HomeButtonMenuWrapperRSO.rso into the heap. Both are rebuilt here
// from the user's own files, at the addresses the game puts them, and added as
// extra text sections so they are lifted, hashed and dispatched like the rest.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace smg2
{
using Bytes = std::vector<std::uint8_t>;

namespace image_detail
{
inline std::uint32_t Read32(const Bytes& b, std::size_t at)
{
  if (at + 4 > b.size())
    return 0;
  return (std::uint32_t{b[at]} << 24) | (std::uint32_t{b[at + 1]} << 16) |
         (std::uint32_t{b[at + 2]} << 8) | b[at + 3];
}

inline void Write16(Bytes& b, std::size_t at, std::uint32_t v)
{
  b[at] = static_cast<std::uint8_t>(v >> 8);
  b[at + 1] = static_cast<std::uint8_t>(v);
}

inline void Write32(Bytes& b, std::size_t at, std::uint32_t v)
{
  Write16(b, at, v >> 16);
  Write16(b, at + 2, v);
}

inline std::string ReadString(const Bytes& b, std::size_t at)
{
  std::string s;
  while (at < b.size() && b[at] != 0)
    s.push_back(static_cast<char>(b[at++]));
  return s;
}

// Finds a run of instruction words that must appear exactly once.
template <std::size_t N>
std::optional<std::size_t> FindUnique(const Bytes& b, const std::array<std::uint32_t, N>& words)
{
  std::optional<std::size_t> found;
  for (std::size_t at = 0; at + N * 4 <= b.size(); at += 4)
  {
    std::size_t i = 0;
    while (i < N && Read32(b, at + i * 4) == words[i])
      ++i;
    if (i != N)
      continue;
    if (found)
      return std::nullopt;
    found = at;
  }
  return found;
}
}  // namespace image_detail

// Where the game's heap places the Home Menu module. The allocation happens
// early in boot, so it is the same on every run of one disc.
struct HomeMenuPlacement
{
  std::string_view disc_id;
  std::uint32_t base;
  std::uint32_t bss;
};

inline constexpr std::array<HomeMenuPlacement, 3> kHomeMenuPlacements{{
    {"SB4E01", 0x80D92B00u, 0x80DEE3A0u},
    {"SB4P01", 0x80D981C0u, 0x80DF3A80u},
    {"SB4J01", 0x80D92380u, 0x80DEDCE0u},
}};

struct ModuleSection
{
  std::uint32_t address;
  Bytes code;
};

// OSExceptionInit copies one template per vector and patches the exception
// number into it; the system call vector has its own short handler. Only the
// vectors a healthy game takes are built. The rest mean the game itself crashed.
inline bool BuildExceptionVectors(const Bytes& dol, std::vector<ModuleSection>* sections,
                                  std::string* error)
{
  using namespace image_detail;
  constexpr std::size_t kTemplateSize = 0x98;
  constexpr std::size_t kExceptionNumberOffset = 0x68;
  constexpr std::array<std::uint32_t, 4> kTemplate{0x7C9043A6u, 0x808000C0u, 0x9064000Cu,
                                                   0x7C7042A6u};
  constexpr std::array<std::uint32_t, 7> kSystemCall{0x7D30FAA6u, 0x612A0008u, 0x7D50FBA6u,
                                                     0x4C00012Cu, 0x7C0004ACu, 0x7D30FBA6u,
                                                     0x4C000064u};
  const auto common = FindUnique(dol, kTemplate);
  const auto system_call = FindUnique(dol, kSystemCall);
  if (!common || !system_call || *common + kTemplateSize > dol.size() ||
      (Read32(dol, *common + kExceptionNumberOffset) & 0xFFFF0000u) != 0x38600000u)
  {
    *error = "exception handler templates not found in main.dol";
    return false;
  }

  constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 3> kVectors{{
      {0x80000500u, 4u},  // external interrupt
      {0x80000800u, 7u},  // floating point unavailable
      {0x80000900u, 8u},  // decrementer
  }};
  for (const auto& [address, number] : kVectors)
  {
    Bytes code(dol.begin() + *common, dol.begin() + *common + kTemplateSize);
    Write32(code, kExceptionNumberOffset, 0x38600000u | number);
    sections->push_back({address, std::move(code)});
  }
  sections->push_back(
      {0x80000C00u, Bytes(dol.begin() + *system_call,
                          dol.begin() + *system_call + kSystemCall.size() * 4)});
  return true;
}

// Links the RSO text the way the game's RSO loader does: internal relocations
// against its own sections, external ones by name against product.sel, the
// export table of main.dol.
inline bool LinkHomeMenu(const Bytes& dol, const Bytes& rso, const Bytes& sel,
                         const HomeMenuPlacement& place, std::vector<ModuleSection>* sections,
                         std::string* error)
{
  using namespace image_detail;
  const auto fail = [&](const char* why) {
    *error = std::string("cannot link the Home Menu module: ") + why;
    return false;
  };
  if (rso.size() < 0x58 || sel.size() < 0x58)
    return fail("truncated file");

  struct Section
  {
    std::uint32_t offset;
    std::uint32_t size;
    std::uint32_t address;
  };
  const std::uint32_t section_count = Read32(rso, 0x08);
  const std::uint32_t section_table = Read32(rso, 0x0C);
  if (section_count > 64)
    return fail("bad section table");
  std::vector<Section> rso_sections(section_count);
  for (std::size_t i = 0; i < rso_sections.size(); ++i)
  {
    Section& s = rso_sections[i];
    s.offset = Read32(rso, section_table + i * 8) & ~1u;
    s.size = Read32(rso, section_table + i * 8 + 4);
    s.address = s.offset ? place.base + s.offset : (s.size ? place.bss : 0u);
  }
  if (rso_sections.size() < 2 || rso_sections[1].offset == 0 || (rso_sections[1].size & 3u) != 0 ||
      std::size_t{rso_sections[1].offset} + rso_sections[1].size > rso.size())
    return fail("bad text section");
  const Section text = rso_sections[1];

  // product.sel stores addresses relative to the main.dol section they are in.
  const std::array<std::uint32_t, 3> dol_sections{0u, Read32(dol, 0x48), Read32(dol, 0x4C)};
  std::map<std::string, std::uint32_t> exports;
  const std::uint32_t export_table = Read32(sel, 0x40);
  const std::uint32_t export_names = Read32(sel, 0x48);
  for (std::uint32_t i = 0; i < Read32(sel, 0x44) / 16; ++i)
  {
    const std::size_t at = std::size_t{export_table} + i * 16;
    const std::uint32_t section = Read32(sel, at + 8);
    if (section == 1 || section == 2)
      exports[ReadString(sel, export_names + Read32(sel, at))] =
          dol_sections[section] + Read32(sel, at + 4);
  }

  Bytes linked = rso;
  const auto relocate = [&](std::uint32_t offset, std::uint32_t type, std::uint32_t value) {
    if (offset < text.offset || offset >= text.offset + text.size)
      return true;  // data is linked by the game, in its own memory
    if (std::size_t{offset} + 4 > linked.size())
      return false;
    switch (type)
    {
    case 1:  // ADDR32
      Write32(linked, offset, value);
      return true;
    case 4:  // ADDR16_LO
      Write16(linked, offset, value);
      return true;
    case 5:  // ADDR16_HI
      Write16(linked, offset, value >> 16);
      return true;
    case 6:  // ADDR16_HA
      Write16(linked, offset, (value + 0x8000u) >> 16);
      return true;
    case 10:  // REL24
      Write32(linked, offset,
              (Read32(linked, offset) & ~0x03FFFFFCu) |
                  ((value - (place.base + offset)) & 0x03FFFFFCu));
      return true;
    default:
      return false;
    }
  };

  const auto relocate_table = [&](std::size_t header, const auto& resolve) {
    const std::uint32_t table = Read32(rso, header);
    const std::uint32_t count = Read32(rso, header + 4) / 12;
    for (std::uint32_t i = 0; i < count; ++i)
    {
      const std::size_t at = std::size_t{table} + i * 12;
      const std::uint32_t info = Read32(rso, at + 4);
      const std::optional<std::uint32_t> symbol = resolve(info >> 8);
      if (!symbol || !relocate(Read32(rso, at), info & 0xFFu, *symbol + Read32(rso, at + 8)))
        return false;
    }
    return true;
  };
  if (!relocate_table(0x30, [&](std::uint32_t index) -> std::optional<std::uint32_t> {
        if (index >= rso_sections.size())
          return std::nullopt;
        return rso_sections[index].address;
      }))
    return fail("bad internal relocation");

  const std::uint32_t import_table = Read32(rso, 0x4C);
  const std::uint32_t import_names = Read32(rso, 0x54);
  if (!relocate_table(0x38, [&](std::uint32_t index) -> std::optional<std::uint32_t> {
        const auto it = exports.find(
            ReadString(rso, std::size_t{import_names} +
                                Read32(rso, std::size_t{import_table} + std::size_t{index} * 12)));
        if (it == exports.end())
          return std::nullopt;
        return it->second;
      }))
    return fail("unresolved import");

  sections->push_back({place.base + text.offset,
                       Bytes(linked.begin() + text.offset,
                             linked.begin() + text.offset + text.size)});
  return true;
}

// Appends the sections to main.dol in its unused text slots.
inline bool AppendTextSections(Bytes* dol, std::vector<ModuleSection> sections, std::string* error)
{
  using namespace image_detail;
  constexpr std::size_t kTextSlots = 7;
  std::size_t slot = 0;
  for (const ModuleSection& section : sections)
  {
    while (slot < kTextSlots && Read32(*dol, 0x90 + slot * 4) != 0)
      ++slot;
    if (slot == kTextSlots)
    {
      *error = "no free text section left in main.dol";
      return false;
    }
    dol->resize((dol->size() + 31) & ~std::size_t{31});
    Write32(*dol, slot * 4, static_cast<std::uint32_t>(dol->size()));
    Write32(*dol, 0x48 + slot * 4, section.address);
    Write32(*dol, 0x90 + slot * 4, static_cast<std::uint32_t>(section.code.size()));
    dol->insert(dol->end(), section.code.begin(), section.code.end());
  }
  return true;
}

// Returns false only when the result would not cover what the game runs.
inline bool BuildModuleImage(std::string_view disc_id, Bytes dol, const Bytes& home_menu_rso,
                             const Bytes& product_sel, Bytes* image, std::string* error)
{
  if (dol.size() < 0x100)
  {
    *error = "invalid main.dol";
    return false;
  }
  std::vector<ModuleSection> sections;
  if (!BuildExceptionVectors(dol, &sections, error))
    return false;
  const auto place = std::find_if(kHomeMenuPlacements.begin(), kHomeMenuPlacements.end(),
                                  [&](const auto& p) { return p.disc_id == disc_id; });
  if (place == kHomeMenuPlacements.end())
  {
    *error = "no Home Menu module address for disc " + std::string(disc_id);
    return false;
  }
  if (!LinkHomeMenu(dol, home_menu_rso, product_sel, *place, &sections, error) ||
      !AppendTextSections(&dol, std::move(sections), error))
    return false;
  *image = std::move(dol);
  return true;
}
}  // namespace smg2
