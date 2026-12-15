// Headless Super Mario Galaxy 2 (USA SB4E01 / Europe SB4P01 / Japan SB4J01)
// Wii disc extractor & setup helper for RecompLauncher. Writes strictly under
// --data (<recompdata>), emits `progress <0-1> <text>` lines, and prints
// `wrong-input game <reason>` on an invalid disc/folder.

#include "moderngekko/game.hpp"
#include "smg2_controls.hpp"
#include "smg2_module_image.hpp"
#include "smg2_module_profile.hpp"

#include "DiscIO/DiscExtractor.h"
#include "DiscIO/Filesystem.h"
#include "DiscIO/Volume.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace
{
bool IsSupportedDiscId(std::string_view disc_id)
{
  return disc_id == "SB4E01" || disc_id == "SB4P01" || disc_id == "SB4J01";
}

std::string_view RegionLabelForDiscId(std::string_view disc_id)
{
  if (disc_id == "SB4P01")
    return "Europe";
  if (disc_id == "SB4J01")
    return "Japan";
  return "USA";
}

// Retail Revolution SDK OSThread::SelectThread idle spin loop fallbacks;
// overridden dynamically by DetectSdkIdlePc().
// Verified identical (0x805BCCB0) across retail USA (SB4E01), Europe (SB4P01),
// and Japan (SB4J01).
std::uint32_t DefaultIdlePcForDiscId(std::string_view disc_id)
{
  if (disc_id == "SB4E01" || disc_id == "SB4P01" || disc_id == "SB4J01")
    return 0x805BCCB0u;
  return 0u;
}

void EmitProgress(double fraction, std::string_view message)
{
  const double clamped = std::clamp(fraction, 0.0, 1.0);
  std::cout << "progress " << std::fixed << std::setprecision(3) << clamped << ' ' << message
            << '\n'
            << std::flush;
}

void EmitWrongInput(std::string_view reason)
{
  std::cout << "wrong-input game " << reason << '\n' << std::flush;
  std::cerr << reason << '\n';
}

std::uint32_t ReadBE32(const std::vector<std::uint8_t>& buf, std::size_t off)
{
  return (static_cast<std::uint32_t>(buf[off]) << 24) |
         (static_cast<std::uint32_t>(buf[off + 1]) << 16) |
         (static_cast<std::uint32_t>(buf[off + 2]) << 8) |
         static_cast<std::uint32_t>(buf[off + 3]);
}

bool IsBranchLink(std::uint32_t w)
{
  return (w >> 26) == 18u && (w & 3u) == 1u;
}

std::optional<std::uint32_t> BranchTarget(std::uint32_t w, std::uint32_t pc)
{
  const std::uint32_t op = w >> 26;
  if (op == 18u && (w & 2u) == 0u)
  {
    std::int32_t li = static_cast<std::int32_t>(w & 0x03FFFFFCu);
    if (li & 0x02000000)
      li -= 0x04000000;
    return static_cast<std::uint32_t>(static_cast<std::int64_t>(pc) + li);
  }
  if (op == 16u && (w & 2u) == 0u)
  {
    std::int32_t bd = static_cast<std::int32_t>(w & 0xFFFCu);
    if (bd & 0x8000)
      bd -= 0x10000;
    return static_cast<std::uint32_t>(static_cast<std::int64_t>(pc) + bd);
  }
  return std::nullopt;
}

std::optional<std::uint32_t> DetectSdkIdlePc(const fs::path& main_dol)
{
  std::ifstream in(main_dol, std::ios::binary);
  if (!in)
    return std::nullopt;
  std::vector<std::uint8_t> dol((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
  if (dol.size() < 0x100)
    return std::nullopt;

  for (std::size_t sec = 0; sec < 7; ++sec)
  {
    const std::uint32_t off = ReadBE32(dol, sec * 4);
    const std::uint32_t addr = ReadBE32(dol, 0x48 + sec * 4);
    const std::uint32_t size = ReadBE32(dol, 0x90 + sec * 4);
    if (size < 16 || static_cast<std::size_t>(off) + size > dol.size())
      continue;
    const std::size_t count = size / 4;
    for (std::size_t i = 2; i + 1 < count; ++i)
    {
      const std::uint32_t w2 = ReadBE32(dol, off + i * 4);
      const std::uint32_t pc = addr + static_cast<std::uint32_t>(i * 4);
      if ((w2 >> 26) != 16u || (w2 & 1u) != 0u || ((w2 >> 21) & 31u) != 12u)
        continue;
      const auto target = BranchTarget(w2, pc);
      if (!target)
        continue;

      // Pattern 1 (3-instruction r13-relative, with optional nop alignment padding):
      //   bl OSEnableInterrupts; [nop]; loop: lwz rX, off(r13); cmplwi/cmpwi rX, 0; beq loop; bl OSDisableInterrupts
      if (*target == pc - 8u && i >= 3)
      {
        const std::uint32_t w0 = ReadBE32(dol, off + (i - 2) * 4);
        const std::uint32_t w1 = ReadBE32(dol, off + (i - 1) * 4);
        const std::uint32_t prev1 = ReadBE32(dol, off + (i - 3) * 4);
        const bool prev_bl = IsBranchLink(prev1) ||
                             (prev1 == 0x60000000u && i >= 4 &&
                              IsBranchLink(ReadBE32(dol, off + (i - 4) * 4)));
        const std::uint32_t next = ReadBE32(dol, off + (i + 1) * 4);
        const bool lwz_r13 = (w0 >> 26) == 32u && ((w0 >> 16) & 31u) == 13u;
        const bool cmp_zero = ((w1 >> 26) == 10u || (w1 >> 26) == 11u) && (w1 & 0xFFFFu) == 0u &&
                              ((w1 >> 16) & 31u) == ((w0 >> 21) & 31u);
        if (lwz_r13 && cmp_zero && prev_bl && IsBranchLink(next))
          return *target;
      }

      // Pattern 2 (4-instruction lis + lwz, with optional nop alignment padding):
      //   bl OSEnableInterrupts; [nop]; loop: lis rA, hi; lwz rX, lo(rA); cmplwi/cmpwi rX, 0; beq loop; bl OSDisableInterrupts
      if (*target == pc - 12u && i >= 4)
      {
        const std::uint32_t w_lis = ReadBE32(dol, off + (i - 3) * 4);
        const std::uint32_t w0 = ReadBE32(dol, off + (i - 2) * 4);
        const std::uint32_t w1 = ReadBE32(dol, off + (i - 1) * 4);
        const std::uint32_t prev1 = ReadBE32(dol, off + (i - 4) * 4);
        const bool prev_bl = IsBranchLink(prev1) ||
                             (prev1 == 0x60000000u && i >= 5 &&
                              IsBranchLink(ReadBE32(dol, off + (i - 5) * 4)));
        const std::uint32_t next = ReadBE32(dol, off + (i + 1) * 4);
        const bool lis_lwz = (w_lis >> 26) == 15u && (w0 >> 26) == 32u &&
                             ((w0 >> 16) & 31u) == ((w_lis >> 21) & 31u);
        const bool cmp_zero = ((w1 >> 26) == 10u || (w1 >> 26) == 11u) && (w1 & 0xFFFFu) == 0u &&
                              ((w1 >> 16) & 31u) == ((w0 >> 21) & 31u);
        if (lis_lwz && cmp_zero && prev_bl && IsBranchLink(next))
          return *target;
      }
    }
  }
  return std::nullopt;
}

void EnsureDataDirectories(const fs::path& data_dir)
{
  std::error_code ec;
  fs::create_directories(data_dir / "Cache" / "Shaders", ec);
  fs::create_directories(data_dir / "Mods", ec);
  fs::create_directories(data_dir / "Logs", ec);
  fs::create_directories(data_dir / "GameSettings", ec);
  fs::create_directories(data_dir / "Config", ec);
}

void EnsureWiiDolphinIni(const fs::path& data_dir)
{
  const fs::path dolphin_ini = data_dir / "Config" / "Dolphin.ini";
  std::error_code ec;
  if (fs::is_regular_file(dolphin_ini, ec))
    return;
  fs::create_directories(dolphin_ini.parent_path(), ec);
  std::ofstream out(dolphin_ini, std::ios::trunc);
  if (!out)
    return;
  out << "[Core]\n"
         "CPUThread = True\n"
         "WiiSDCard = False\n"
         "FastDiscSpeed = False\n"
         "EmulationSpeed = 1.0\n"
         "SyncOnSkipIdle = True\n"
         "PrecisionFrameTiming = True\n"
         "AudioFillGaps = True\n"
         "AudioPreservePitch = False\n"
         "AudioBufferSize = 100\n"
         "[DSP]\n"
         "DSPThread = True\n"
         "[Display]\n"
         "KeepWindowOnTop = False\n";
}

void EnsureDefaultControllerConfig(const fs::path& data_dir)
{
  if (smg2::controls::HasCurrentSmg2Profile(data_dir, std::nullopt, std::nullopt))
    return;
  const auto pads = smg2::controls::ProbeConnectedGamepads();
  smg2::controls::WriteWiimoteConfig(data_dir, smg2::controls::Preset::Auto, pads, true);
}

void WriteGameSettings(const fs::path& data_dir, const fs::path& main_dol,
                       std::string_view disc_id)
{
  const auto detected = DetectSdkIdlePc(main_dol);
  const std::uint32_t idle_pc = detected.value_or(DefaultIdlePcForDiscId(disc_id));
  const fs::path ini_path = data_dir / "GameSettings" / (std::string(disc_id) + ".ini");
  std::ofstream out(ini_path, std::ios::trunc);
  if (!out)
    return;
  out << "# " << disc_id << " - Super Mario Galaxy 2 (" << RegionLabelForDiscId(disc_id) << ")\n"
      << "[Core]\n";
  if (idle_pc != 0x80000000u && idle_pc != 0u)
  {
    out << "StaticRecompIdlePC = 0x" << std::uppercase << std::hex << std::setw(8)
        << std::setfill('0') << idle_pc << "\n";
  }
  out << "CPUThread = True\n"
      << "FastDiscSpeed = False\n"
      << "EmulationSpeed = 1.0\n"
      << "SyncOnSkipIdle = True\n"
      << "PrecisionFrameTiming = True\n"
      << "AudioFillGaps = True\n"
      << "AudioPreservePitch = False\n"
      << "AudioBufferSize = 100\n\n"
      << "[Video_Settings]\n"
      << "BackendMultithreading = True\n"
      << "ShaderCompilerThreads = 2\n"
      << "ShaderPrecompilerThreads = -1\n"
      << "FastDepthCalc = True\n\n"
      << "[Video_Hacks]\n"
      << "EFBAccessEnable = True\n"
      << "EFBAccessDeferInvalidation = True\n"
      << "EFBAccessTileSize = 0\n"
      << "EFBEmulateFormatChanges = False\n"
      << "EFBToTextureEnable = True\n"
      << "XFBToTextureEnable = True\n"
      << "DeferEFBCopies = True\n"
      << "ImmediateXFBEnable = False\n\n"
      << "[Video_Enhancements]\n"
      << "ArbitraryMipmapDetection = True\n\n"
      << "[Video_Stereoscopy]\n"
      << "StereoConvergence = 929\n";
}

std::optional<std::string> InspectExtractedSmg2DiscId(const fs::path& game_dir)
{
  if (!fs::is_regular_file(game_dir / "sys" / "main.dol") ||
      !fs::is_regular_file(game_dir / "sys" / "boot.bin"))
    return std::nullopt;
  const auto inspected = moderngekko::InspectGame(game_dir);
  if (!inspected || !IsSupportedDiscId(inspected.metadata->disc_id))
    return std::nullopt;
  return inspected.metadata->disc_id;
}

bool CopyExtractedFolder(const fs::path& src, const fs::path& staging, std::string* error)
{
  std::error_code ec;
  std::vector<fs::path> files;
  for (const auto& entry : fs::recursive_directory_iterator(src, ec))
  {
    if (ec)
    {
      *error = "failed to scan source folder: " + ec.message();
      return false;
    }
    if (entry.is_regular_file(ec))
      files.push_back(entry.path());
  }
  const std::size_t total = std::max<std::size_t>(1, files.size());
  for (std::size_t i = 0; i < files.size(); ++i)
  {
    const fs::path rel = fs::relative(files[i], src, ec);
    const fs::path dst = staging / rel;
    fs::create_directories(dst.parent_path(), ec);
    fs::copy_file(files[i], dst, fs::copy_options::overwrite_existing, ec);
    if (ec)
    {
      *error = "failed to copy " + rel.string() + ": " + ec.message();
      return false;
    }
    if ((i + 1) % 25 == 0 || i + 1 == files.size())
    {
      const double frac = 0.05 + 0.65 * (static_cast<double>(i + 1) / static_cast<double>(total));
      EmitProgress(frac, "Copying " + rel.filename().string());
    }
  }
  return true;
}

fs::path ExecutableDirectory(const char* argv0)
{
  std::error_code ec;
#if defined(_WIN32)
  wchar_t buf[MAX_PATH * 4]{};
  const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
  if (len > 0 && len < std::size(buf))
    return fs::path(buf).parent_path();
#elif defined(__linux__)
  const fs::path proc_exe = fs::read_symlink("/proc/self/exe", ec);
  if (!ec)
    return proc_exe.parent_path();
  ec.clear();
#endif
  const fs::path exe = fs::weakly_canonical(argv0, ec);
  return ec ? fs::current_path() : exe.parent_path();
}

std::string ModuleLibraryName(std::string_view disc_id)
{
#if defined(_WIN32)
  return "g" + std::string(disc_id) + "_recomp.dll";
#elif defined(__APPLE__)
  return "g" + std::string(disc_id) + "_recomp.dylib";
#else
  return "g" + std::string(disc_id) + "_recomp.so";
#endif
}

std::optional<fs::path> FindToolExecutable(const char* base_name)
{
  std::error_code ec;
#if defined(_WIN32)
  const std::string exe_name = std::string(base_name) + ".exe";
  const char sep = ';';
#else
  const std::string exe_name = base_name;
  const char sep = ':';
#endif
  if (const char* path_env = std::getenv("PATH"))
  {
    std::string_view remaining(path_env);
    while (!remaining.empty())
    {
      const std::size_t pos = remaining.find(sep);
      const std::string_view part =
          (pos == std::string_view::npos) ? remaining : remaining.substr(0, pos);
      if (!part.empty())
      {
        const fs::path candidate = fs::path(part) / exe_name;
        if (fs::is_regular_file(candidate, ec))
          return candidate;
      }
      if (pos == std::string_view::npos)
        break;
      remaining.remove_prefix(pos + 1);
    }
  }
#if defined(_WIN32)
  std::vector<fs::path> extra_dirs;
  if (const char* profile = std::getenv("USERPROFILE"))
  {
    const fs::path home(profile);
    extra_dirs.push_back(home / "scoop" / "apps" / "llvm" / "current" / "bin");
    extra_dirs.push_back(home / "scoop" / "shims");
  }
  extra_dirs.push_back(R"(C:\Program Files\LLVM\bin)");
  extra_dirs.push_back(R"(C:\Program Files\CMake\bin)");
  for (const auto& dir : extra_dirs)
  {
    const fs::path candidate = dir / exe_name;
    if (fs::is_regular_file(candidate, ec))
      return candidate;
  }
#else
  for (const char* dir : {"/usr/bin", "/usr/local/bin", "/opt/homebrew/bin"})
  {
    const fs::path candidate = fs::path(dir) / exe_name;
    if (fs::is_regular_file(candidate, ec))
      return candidate;
  }
#endif
  return std::nullopt;
}

void SetEnvVar(const char* name, const std::string& value)
{
#if defined(_WIN32)
  _putenv_s(name, value.c_str());
#else
  setenv(name, value.c_str(), 1);
#endif
}

void AppendLogLine(const fs::path& log_file, std::string_view message)
{
  std::ofstream out(log_file, std::ios::app);
  if (out)
    out << message << '\n';
}

bool ParseHexU32(std::string_view text, std::size_t& pos, std::uint32_t& out)
{
  if (pos + 2 <= text.size() && text[pos] == '0' &&
      (text[pos + 1] == 'x' || text[pos + 1] == 'X'))
    pos += 2;
  std::uint32_t val = 0;
  std::size_t digits = 0;
  while (pos < text.size())
  {
    const char c = text[pos];
    std::uint32_t d = 0;
    if (c >= '0' && c <= '9')
      d = static_cast<std::uint32_t>(c - '0');
    else if (c >= 'a' && c <= 'f')
      d = static_cast<std::uint32_t>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F')
      d = static_cast<std::uint32_t>(c - 'A' + 10);
    else
      break;
    val = (val << 4) | d;
    ++pos;
    ++digits;
  }
  if (digits == 0)
    return false;
  if (pos < text.size() && (text[pos] == 'u' || text[pos] == 'U'))
    ++pos;
  out = val;
  return true;
}

void SkipWhitespace(std::string_view text, std::size_t& pos)
{
  while (pos < text.size() &&
         (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\r' || text[pos] == '\n'))
  {
    ++pos;
  }
}

std::uint64_t Fnv1a64(const std::uint8_t* data, std::size_t size)
{
  std::uint64_t h = 0xCBF29CE484222325ULL;
  constexpr std::uint64_t prime = 0x100000001B3ULL;
  for (std::size_t i = 0; i < size; ++i)
  {
    h ^= static_cast<std::uint64_t>(data[i]);
    h *= prime;
  }
  return h;
}

bool GenerateModuleTables(const fs::path& generated_h, const fs::path& smc_txt,
                          const fs::path& dol_path, const fs::path& out_path,
                          std::string* error)
{
  std::string header;
  {
    std::ifstream in(generated_h, std::ios::binary);
    if (!in)
    {
      if (error)
        *error = "cannot read " + generated_h.string();
      return false;
    }
    header.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  }

  std::set<std::pair<std::uint32_t, std::uint32_t>> code_range_set;
  {
    constexpr std::string_view kPat = "address >= 0x";
    std::size_t pos = 0;
    while ((pos = header.find(kPat, pos)) != std::string::npos)
    {
      std::size_t p = pos + kPat.size();
      std::uint32_t start = 0;
      if (ParseHexU32(header, p, start))
      {
        constexpr std::string_view kMid = " && address < 0x";
        if (std::string_view(header).substr(p, kMid.size()) == kMid)
        {
          p += kMid.size();
          std::uint32_t end = 0;
          if (ParseHexU32(header, p, end) && start < end)
            code_range_set.emplace(start, end);
        }
      }
      pos += kPat.size();
    }
  }
  {
    constexpr std::string_view kPat = "address - 0x";
    std::size_t pos = 0;
    while ((pos = header.find(kPat, pos)) != std::string::npos)
    {
      std::size_t p = pos + kPat.size();
      std::uint32_t base = 0;
      if (ParseHexU32(header, p, base))
      {
        SkipWhitespace(header, p);
        if (p < header.size() && header[p] == ';')
        {
          ++p;
          SkipWhitespace(header, p);
          if (std::string_view(header).substr(p, 2) == "if")
          {
            p += 2;
            SkipWhitespace(header, p);
            if (p < header.size() && header[p] == '(')
            {
              ++p;
              SkipWhitespace(header, p);
              if (std::string_view(header).substr(p, 6) == "offset")
              {
                p += 6;
                SkipWhitespace(header, p);
                if (p < header.size() && header[p] == '<')
                {
                  ++p;
                  SkipWhitespace(header, p);
                  std::uint32_t span = 0;
                  if (ParseHexU32(header, p, span) && span > 0)
                    code_range_set.emplace(base, base + span);
                }
              }
            }
          }
        }
      }
      pos += kPat.size();
    }
  }
  if (code_range_set.empty())
  {
    if (error)
      *error = "no coverage ranges found in " + generated_h.string();
    return false;
  }
  std::vector<std::pair<std::uint32_t, std::uint32_t>> code_ranges(
      code_range_set.begin(), code_range_set.end());

  std::set<std::uint32_t> func_addr_set;
  {
    constexpr std::string_view kPat = "void func_";
    std::size_t pos = 0;
    while ((pos = header.find(kPat, pos)) != std::string::npos)
    {
      std::size_t p = pos + kPat.size();
      std::uint32_t addr = 0;
      if (p + 8 <= header.size() && ParseHexU32(header, p, addr))
      {
        if (p == pos + kPat.size() + 8 &&
            (std::string_view(header).substr(p, 15) == "(CPUState* ctx)" ||
             std::string_view(header).substr(p, 15) == "(CPUState *ctx)"))
        {
          func_addr_set.insert(addr);
        }
      }
      pos += kPat.size();
    }
  }
  if (func_addr_set.empty())
  {
    if (error)
      *error = "no func_ declarations found in " + generated_h.string();
    return false;
  }
  std::vector<std::uint32_t> func_addrs(func_addr_set.begin(), func_addr_set.end());

  std::vector<std::pair<std::uint32_t, std::uint32_t>> chunk_ranges;
  chunk_ranges.reserve(func_addrs.size());
  for (std::size_t i = 0; i < func_addrs.size(); ++i)
  {
    const std::uint32_t addr = func_addrs[i];
    const auto it = std::find_if(code_ranges.begin(), code_ranges.end(),
                                 [addr](const auto& r) { return r.first <= addr && addr < r.second; });
    if (it == code_ranges.end())
    {
      if (error)
        *error = "func outside all code ranges";
      return false;
    }
    std::uint32_t end = it->second;
    if (i + 1 < func_addrs.size() && it->first <= func_addrs[i + 1] &&
        func_addrs[i + 1] < it->second)
    {
      end = func_addrs[i + 1];
    }
    chunk_ranges.emplace_back(addr, end);
  }

  std::vector<std::pair<std::uint32_t, std::uint32_t>> smc_ranges;
  if (std::ifstream smc_in(smc_txt); smc_in)
  {
    std::string line;
    while (std::getline(smc_in, line))
    {
      std::size_t p = 0;
      SkipWhitespace(line, p);
      std::uint32_t start = 0;
      if (!ParseHexU32(line, p, start))
        continue;
      if (p < line.size() && line[p] == '-')
      {
        ++p;
        std::uint32_t end_incl = 0;
        if (ParseHexU32(line, p, end_incl))
          smc_ranges.emplace_back(start, end_incl + 4u);
      }
    }
    std::sort(smc_ranges.begin(), smc_ranges.end());
  }

  std::vector<std::uint8_t> dol;
  {
    std::ifstream in(dol_path, std::ios::binary);
    if (!in)
    {
      if (error)
        *error = "cannot read " + dol_path.string();
      return false;
    }
    dol.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  }
  if (dol.size() < 0x100)
  {
    if (error)
      *error = "invalid main.dol";
    return false;
  }

  struct DolSection
  {
    std::uint32_t addr;
    std::uint32_t size;
    std::uint32_t file_off;
  };
  std::vector<DolSection> sections;
  for (std::size_t i = 0; i < 18; ++i)
  {
    const std::uint32_t file_off = ReadBE32(dol, i * 4);
    const std::uint32_t addr = ReadBE32(dol, 0x48 + i * 4);
    const std::uint32_t size = ReadBE32(dol, 0x90 + i * 4);
    if (file_off && addr && size)
      sections.push_back({addr, size, file_off});
  }

  std::ofstream out(out_path, std::ios::trunc);
  if (!out)
  {
    if (error)
      *error = "cannot write " + out_path.string();
    return false;
  }

  const auto hex32 = [](std::uint32_t v) {
    std::ostringstream os;
    os << "0x" << std::uppercase << std::hex << std::setw(8) << std::setfill('0') << v << "u";
    return os.str();
  };
  const auto hex64 = [](std::uint64_t v) {
    std::ostringstream os;
    os << "0x" << std::uppercase << std::hex << std::setw(16) << std::setfill('0') << v << "u";
    return os.str();
  };

  out << "// Generated by SMG2RecompPrepare — do not edit.\n";
  out << "static const StaticRecompRange s_code_ranges[] = {\n";
  for (const auto& [a, b] : code_ranges)
    out << "    {" << hex32(a) << ", " << hex32(b) << "},\n";
  out << "};\n";
  out << "#define MODULE_CODE_RANGE_COUNT " << code_ranges.size() << "u\n";

  out << "static const StaticRecompRange s_smc_ranges[] = {\n";
  if (!smc_ranges.empty())
  {
    for (const auto& [a, b] : smc_ranges)
      out << "    {" << hex32(a) << ", " << hex32(b) << "},\n";
  }
  else
  {
    out << "    {0u, 0u}, /* C and MSVC do not support zero-sized arrays. */\n";
  }
  out << "};\n";
  out << "#define MODULE_SMC_RANGE_COUNT " << smc_ranges.size() << "u\n";

  out << "static const StaticRecompRange s_chunk_ranges[] = {\n";
  for (const auto& [a, b] : chunk_ranges)
    out << "    {" << hex32(a) << ", " << hex32(b) << "},\n";
  out << "};\n";
  out << "#define MODULE_CHUNK_RANGE_COUNT " << chunk_ranges.size() << "u\n";

  out << "static const u64 s_chunk_hashes[] = {\n";
  for (const auto& [a, b] : chunk_ranges)
  {
    bool hashed = false;
    for (const DolSection& sec : sections)
    {
      const std::uint64_t sec_end = static_cast<std::uint64_t>(sec.addr) + sec.size;
      if (sec.addr <= a && b <= sec_end)
      {
        const std::size_t lo = static_cast<std::size_t>(sec.file_off) + (a - sec.addr);
        const std::size_t len = static_cast<std::size_t>(b - a);
        if (lo + len <= dol.size())
        {
          out << "    " << hex64(Fnv1a64(dol.data() + lo, len)) << ",\n";
          hashed = true;
          break;
        }
      }
    }
    if (!hashed)
    {
      if (error)
        *error = "chunk range not inside one DOL section";
      return false;
    }
  }
  out << "};\n";
  return true;
}

bool RunLoggedCommand(const std::string& cmd_line, const fs::path& work_dir,
                      const fs::path& log_file, bool append_log)
{
#if defined(_WIN32)
  std::wstring wcmd(cmd_line.begin(), cmd_line.end());
  std::wstring wlog = log_file.wstring();
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE hlog = CreateFileW(wlog.c_str(), append_log ? FILE_APPEND_DATA : GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                            append_log ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                            nullptr);
  if (hlog != INVALID_HANDLE_VALUE && append_log)
    SetFilePointer(hlog, 0, nullptr, FILE_END);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  if (hlog != INVALID_HANDLE_VALUE)
  {
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hlog;
    si.hStdError = hlog;
  }
  PROCESS_INFORMATION pi{};
  DWORD exit_code = 1;
  if (CreateProcessW(nullptr, wcmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                     work_dir.wstring().c_str(), &si, &pi))
  {
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
  }
  if (hlog != INVALID_HANDLE_VALUE)
    CloseHandle(hlog);
  return exit_code == 0;
#else
  const std::string redir = append_log ? " >> " : " > ";
  const std::string full = "cd \"" + work_dir.string() + "\" && " + cmd_line + redir + "\"" +
                           log_file.string() + "\" 2>&1";
  return std::system(full.c_str()) == 0;
#endif
}

// Native static-recompilation during Easy Setup using bundled dolrecomp,
// recomp-sdk/, and an auto-cached Zig 0.14.0 C compiler (no external Clang,
// CMake, Ninja, Python, or Visual Studio required). Requires a valid native
// module build to succeed; running without a module is refused. (The
// cpu_interpreter*.c sources linked below are per-instruction helpers the
// generated code calls, not an interpreter loop. At runtime, code the module
// does not cover still runs on RecompCore's Dolphin JIT/interpreter.)
std::optional<fs::path> EnsurePortableZig(const fs::path& data_dir, const fs::path& log_file)
{
  constexpr const char* kZigVersion = "0.14.0";
#if defined(_WIN32)
#if defined(_M_ARM64) || defined(__aarch64__)
  const std::string archive_name = std::string("zig-windows-aarch64-") + kZigVersion;
#else
  const std::string archive_name = std::string("zig-windows-x86_64-") + kZigVersion;
#endif
  const std::string ext = ".zip";
  const std::string zig_bin = "zig.exe";
#elif defined(__APPLE__)
#if defined(__aarch64__) || defined(__arm64__)
  const std::string archive_name = std::string("zig-macos-aarch64-") + kZigVersion;
#else
  const std::string archive_name = std::string("zig-macos-x86_64-") + kZigVersion;
#endif
  const std::string ext = ".tar.xz";
  const std::string zig_bin = "zig";
#else
#if defined(__aarch64__) || defined(_M_ARM64)
  const std::string archive_name = std::string("zig-linux-aarch64-") + kZigVersion;
#else
  const std::string archive_name = std::string("zig-linux-x86_64-") + kZigVersion;
#endif
  const std::string ext = ".tar.xz";
  const std::string zig_bin = "zig";
#endif

  std::error_code ec;
  const fs::path zig_cache_dir = data_dir / "Cache" / "zig";
  const fs::path cached_zig = zig_cache_dir / archive_name / zig_bin;
  if (fs::is_regular_file(cached_zig, ec))
    return cached_zig;

  if (const auto system_zig = FindToolExecutable("zig"))
    return system_zig;

  auto curl_exe = FindToolExecutable("curl");
  auto tar_exe = FindToolExecutable("tar");
#if defined(_WIN32)
  if (!curl_exe && fs::is_regular_file("C:/Windows/System32/curl.exe", ec))
    curl_exe = fs::path("C:/Windows/System32/curl.exe");
  if (!tar_exe && fs::is_regular_file("C:/Windows/System32/tar.exe", ec))
    tar_exe = fs::path("C:/Windows/System32/tar.exe");
#endif
  if (!curl_exe || !tar_exe)
  {
    AppendLogLine(log_file, "portable-zig: curl or tar not found; skipping Zig download.");
    return std::nullopt;
  }

  fs::create_directories(zig_cache_dir, ec);
  const fs::path part_file = zig_cache_dir / (archive_name + ext + ".part");
  const fs::path archive_file = zig_cache_dir / (archive_name + ext);
  fs::remove(part_file, ec);
  fs::remove(archive_file, ec);

  const std::string url =
      std::string("https://ziglang.org/download/") + kZigVersion + "/" + archive_name + ext;

  EmitProgress(0.76, "Downloading portable C compiler (Zig 0.14.0)...");
  const std::string dl_cmd = "\"" + curl_exe->string() +
                             "\" -fsSL --retry 2 --connect-timeout 15 -o \"" +
                             part_file.string() + "\" \"" + url + "\"";
  if (!RunLoggedCommand(dl_cmd, zig_cache_dir, log_file, true) ||
      !fs::is_regular_file(part_file, ec))
  {
    AppendLogLine(log_file, "portable-zig: failed to download " + url);
    fs::remove(part_file, ec);
    return std::nullopt;
  }

  fs::rename(part_file, archive_file, ec);
  if (ec)
  {
    AppendLogLine(log_file, "portable-zig: failed to rename archive: " + ec.message());
    fs::remove(part_file, ec);
    return std::nullopt;
  }

  EmitProgress(0.79, "Extracting portable C compiler...");
  const std::string extract_cmd = "\"" + tar_exe->string() + "\" -xf \"" +
                                  archive_file.string() + "\" -C \"" +
                                  zig_cache_dir.string() + "\"";
  const bool extracted = RunLoggedCommand(extract_cmd, zig_cache_dir, log_file, true);
  fs::remove(archive_file, ec);
  if (!extracted || !fs::is_regular_file(cached_zig, ec))
  {
    AppendLogLine(log_file, "portable-zig: extraction failed.");
    return std::nullopt;
  }

  return cached_zig;
}

std::string ReadTrimmedFile(const fs::path& path)
{
  std::ifstream in(path);
  if (!in)
    return {};
  std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  while (!text.empty() &&
         (text.back() == '\n' || text.back() == '\r' || text.back() == ' ' || text.back() == '\t'))
  {
    text.pop_back();
  }
  return text;
}

std::size_t PatchIdleLoopEarlyReturn(const fs::path& chunks_dir, std::uint32_t idle_pc)
{
  if (idle_pc == 0u || idle_pc == 0x80000000u)
    return 0;

  std::ostringstream oss;
  oss << std::uppercase << std::hex << std::setw(8) << std::setfill('0') << idle_pc;
  const std::string hex_pc = oss.str();

  const std::string needle =
      "            if (ctx->downcount <= -(s64)DOLRECOMP_C_LOOP_CYCLE_BUDGET) {\n"
      "                ctx->pc = 0x" + hex_pc + "u;\n"
      "                return;\n"
      "            }\n"
      "            goto label_" + hex_pc + ";\n";
  const std::string replacement =
      "            ctx->pc = 0x" + hex_pc + "u;\n"
      "            return;\n";

  std::size_t patched = 0;
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(chunks_dir, ec))
  {
    if (ec || !entry.is_regular_file(ec) || entry.path().extension() != ".c")
      continue;

    std::string text;
    {
      std::ifstream in(entry.path());
      if (!in)
        continue;
      text.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }

    std::size_t pos = 0;
    std::size_t file_hits = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos)
    {
      text.replace(pos, needle.size(), replacement);
      pos += replacement.size();
      ++file_hits;
    }

    if (file_hits > 0)
    {
      std::ofstream out(entry.path(), std::ios::trunc);
      if (out)
      {
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (out.good())
          patched += file_hits;
      }
    }
  }
  return patched;
}

// Writes the DOL that gets lifted: main.dol plus the exception handlers and the
// Home Menu module (see smg2_module_image.hpp).
bool WriteModuleImage(const fs::path& game_dir, std::string_view disc_id, const fs::path& out_path,
                      std::string* error)
{
  const auto read = [](const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return smg2::Bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  };
  const fs::path module_data = game_dir / "files" / "ModuleData";
  smg2::Bytes image;
  if (!smg2::BuildModuleImage(disc_id, read(game_dir / "sys" / "main.dol"),
                              read(module_data / "HomeButtonMenuWrapperRSO.rso"),
                              read(module_data / "product.sel"), &image, error))
    return false;
  std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(image.data()),
            static_cast<std::streamsize>(image.size()));
  if (!out.flush())
  {
    *error = "cannot write " + out_path.string();
    return false;
  }
  return true;
}

bool BuildStaticModule(const fs::path& exe_dir, const fs::path& data_dir,
                       const fs::path& game_dir, std::string_view disc_id,
                       bool skip_recomp, bool force, std::string* error)
{
  if (skip_recomp)
    return true;

  constexpr std::string_view kNativeBuildProfile = smg2::kNativeModuleBuildProfile;
  std::error_code ec;
  const std::string disc_id_str(disc_id);
  const std::string mod_name = ModuleLibraryName(disc_id_str);
  const fs::path dest_dir = data_dir / "StaticRecompModules";
  const fs::path dest_mod = dest_dir / mod_name;
  const fs::path stamp_file = dest_dir / ("g" + disc_id_str + "_recomp.stamp");
  if (!force)
  {
    if (fs::is_regular_file(exe_dir / mod_name, ec))
      return true;
    if (fs::is_regular_file(dest_mod, ec) && ReadTrimmedFile(stamp_file) == kNativeBuildProfile)
      return true;
  }

  const fs::path log_file = data_dir / "Logs" / "static_recomp_build.log";
  auto fail = [&](std::string_view reason) {
    if (error)
      *error = std::string(reason) + " (see " + log_file.string() + ")";
    return false;
  };

#if defined(_WIN32)
  const fs::path dolrecomp_exe = exe_dir / "dolrecomp.exe";
#else
  const fs::path dolrecomp_exe = exe_dir / "dolrecomp";
#endif
  const fs::path sdk_root = exe_dir / "recomp-sdk";
  const fs::path tpl_dir = sdk_root / "module-template";
  const fs::path gx_dir = sdk_root / "GXRuntime";
  const fs::path abi_dir = sdk_root / "StaticRecomp";
  if (!fs::is_regular_file(dolrecomp_exe, ec) || !fs::is_directory(tpl_dir, ec) ||
      !fs::is_directory(gx_dir, ec) || !fs::is_directory(abi_dir, ec))
    return fail("missing bundled dolrecomp or recomp-sdk files");

  const fs::path recomp_tmp = data_dir / "Cache" / "recomp";
  const fs::path gen_root = recomp_tmp / "gen";
  const fs::path build_dir = recomp_tmp / "build";
  const fs::path obj_dir = build_dir / "obj";
  fs::remove_all(recomp_tmp, ec);
  fs::create_directories(gen_root, ec);
  fs::create_directories(obj_dir, ec);
  fs::create_directories(dest_dir, ec);
  fs::create_directories(log_file.parent_path(), ec);

  const unsigned int hw = std::thread::hardware_concurrency();
  const std::size_t num_workers = std::clamp<std::size_t>(hw ? hw : 4, 1, 16);

  const fs::path image_path = recomp_tmp / "image.dol";
  std::string image_err;
  if (!WriteModuleImage(game_dir, disc_id, image_path, &image_err))
  {
    AppendLogLine(log_file, image_err);
    return fail(image_err);
  }
  const std::string dol_str = image_path.string();
  const std::string jobs_str = std::to_string(num_workers);

  SetEnvVar("DOLRECOMP_C_CHUNK_INSTRUCTIONS", "2048");
  // Chunks of the original DOL text (sections 0 and 1) call each other
  // directly; the Home Menu and vector code in later slots still go through
  // the dispatcher, which checks that the code is loaded.
  SetEnvVar("DOLRECOMP_C_DIRECT_CALLS", "0,1");
  EmitProgress(0.72, "Lifting Super Mario Galaxy 2 DOL to C (DolRecomp Broadway)...");
  const std::string c_lift_cmd = "\"" + dolrecomp_exe.string() +
                                 "\" --backend=c --cpu broadway -j" + jobs_str + " \"" +
                                 dol_str + "\" " + disc_id_str + " \"" + gen_root.string() + "\"";
  if (!RunLoggedCommand(c_lift_cmd, exe_dir, log_file, false))
    return fail("dolrecomp DOL-to-C lift failed");

  fs::path gen_dir = gen_root / (disc_id_str + "_generated");
  std::string stem = disc_id_str;
  if (!fs::is_regular_file(gen_dir / (stem + ".h"), ec) &&
      fs::is_regular_file(gen_root / "generated" / "generated.h", ec))
  {
    gen_dir = gen_root / "generated";
    stem = "generated";
  }
  const fs::path emitted_header = gen_dir / (stem + ".h");
  if (!fs::is_regular_file(emitted_header, ec))
  {
    AppendLogLine(log_file, "missing emitted header: " + emitted_header.string());
    return fail("missing emitted generated header");
  }
  const fs::path normalized_header = gen_dir / "generated.h";
  if (emitted_header != normalized_header)
  {
    fs::copy_file(emitted_header, normalized_header, fs::copy_options::overwrite_existing, ec);
    if (ec)
    {
      AppendLogLine(log_file, "failed to copy generated.h: " + ec.message());
      return fail("failed to copy generated.h");
    }
  }

  const fs::path gen_dol = gen_dir / "main.dol";
  fs::copy_file(image_path, gen_dol, fs::copy_options::overwrite_existing, ec);
  if (ec)
  {
    AppendLogLine(log_file, "failed to copy main.dol: " + ec.message());
    return fail("failed to copy main.dol");
  }

  const fs::path emitted_smc = gen_dir / (stem + "_smc.txt");
  const fs::path normalized_smc = gen_dir / "generated_smc.txt";
  if (fs::is_regular_file(emitted_smc, ec))
  {
    if (emitted_smc != normalized_smc)
      fs::copy_file(emitted_smc, normalized_smc, fs::copy_options::overwrite_existing, ec);
  }
  else
  {
    std::ofstream{normalized_smc};
  }

  const std::uint32_t idle_pc =
      DetectSdkIdlePc(game_dir / "sys" / "main.dol").value_or(DefaultIdlePcForDiscId(disc_id_str));
  const std::size_t patched_idle_sites = PatchIdleLoopEarlyReturn(gen_dir / "chunks", idle_pc);
  {
    std::ostringstream oss;
    oss << "idle-loop early-return patched: " << patched_idle_sites << " site(s) for 0x"
        << std::uppercase << std::hex << std::setw(8) << std::setfill('0') << idle_pc;
    AppendLogLine(log_file, oss.str());
  }

  std::string table_err;
  if (!GenerateModuleTables(normalized_header, normalized_smc, gen_dol,
                            build_dir / "module_tables.inc", &table_err))
  {
    AppendLogLine(log_file, "GenerateModuleTables failed: " + table_err);
    return fail("GenerateModuleTables failed: " + table_err);
  }

  const auto zig_exe = EnsurePortableZig(data_dir, log_file);
  if (!zig_exe)
    return fail("portable C compiler (Zig 0.14.0) unavailable; check internet connection");

  const fs::path zig_local_cache = data_dir / "Cache" / "zig-cache";
  fs::create_directories(zig_local_cache, ec);
  SetEnvVar("ZIG_GLOBAL_CACHE_DIR", zig_local_cache.string());
  SetEnvVar("ZIG_LOCAL_CACHE_DIR", zig_local_cache.string());

  bool have_v3 = false;
  if (std::ifstream hdr_in(normalized_header); hdr_in)
  {
    const std::string hdr((std::istreambuf_iterator<char>(hdr_in)),
                          std::istreambuf_iterator<char>());
    have_v3 = hdr.find("dolrecomp_call__x86_64_v3") != std::string::npos;
  }

  std::vector<fs::path> sources;
  sources.push_back(tpl_dir / "module_export.c");
  for (const char* gx_src : {
           "cpu.c",
           "cpu_exception.c",
           "cpu_interpreter.c",
           "cpu_interpreter_table.c",
           "cpu_interpreter_float.c",
           "cpu_interpreter_integer.c",
       })
  {
    sources.push_back(gx_dir / "src" / "core" / gx_src);
  }

  std::vector<fs::path> chunk_sources;
  for (const auto& entry : fs::directory_iterator(gen_dir / "chunks", ec))
  {
    if (!ec && entry.is_regular_file(ec) && entry.path().extension() == ".c")
      chunk_sources.push_back(entry.path());
  }
  std::sort(chunk_sources.begin(), chunk_sources.end());
  sources.insert(sources.end(), chunk_sources.begin(), chunk_sources.end());
  if (chunk_sources.empty())
  {
    AppendLogLine(log_file, "no generated chunk C files found");
    return fail("no generated chunk C files found");
  }

  std::string base_flags =
      "-std=c11 -O2 -flto=thin -g0 -fomit-frame-pointer -fno-sanitize=undefined "
      "-ffp-contract=off -fno-fast-math -fvisibility=hidden "
      "-DDOLRECOMP_C_LOOP_CYCLE_BUDGET=2048 -DDOLRECOMP_C_MAX_CALL_DEPTH=64";
#if !defined(_WIN32)
  base_flags += " -fPIC";
#endif
#if defined(_WIN32)
  base_flags += " -DMODULE_GAME_ID=\\\"" + disc_id_str + "\\\" -DDOLRECOMP_CPU_HEADER=\\\"core/cpu.h\\\"";
#else
  base_flags += " '-DMODULE_GAME_ID=\"" + disc_id_str + "\"' '-DDOLRECOMP_CPU_HEADER=\"core/cpu.h\"'";
#endif
  if (have_v3)
    base_flags += " -DDOLRECOMP_MODULE_HAVE_X86_64_V3=1";
  base_flags += " -I\"" + gen_dir.generic_string() + "\"";
  base_flags += " -I\"" + (gx_dir / "include").generic_string() + "\"";
  base_flags += " -I\"" + abi_dir.generic_string() + "\"";
  base_flags += " -I\"" + build_dir.generic_string() + "\"";

  const std::size_t total = sources.size();
  std::vector<fs::path> objects(total);
  for (std::size_t i = 0; i < total; ++i)
  {
    std::ostringstream name;
    name << "obj_" << std::setw(4) << std::setfill('0') << i << ".o";
    objects[i] = obj_dir / name.str();
  }

  EmitProgress(0.80, "Compiling Super Mario Galaxy 2 natively (0/" + std::to_string(total) + ")...");

  std::atomic<std::size_t> next_index{0};
  std::atomic<std::size_t> completed{0};
  std::atomic<bool> failed{false};
  std::mutex io_mutex;

  auto worker = [&]() {
    while (!failed.load(std::memory_order_relaxed))
    {
      const std::size_t idx = next_index.fetch_add(1, std::memory_order_relaxed);
      if (idx >= total)
        return;

      const fs::path job_log = obj_dir / ("job_" + std::to_string(idx) + ".log");
      const std::string cmd = "\"" + zig_exe->string() + "\" cc " + base_flags +
                              " -c \"" + sources[idx].generic_string() + "\" -o \"" +
                              objects[idx].generic_string() + "\"";
      if (!RunLoggedCommand(cmd, build_dir, job_log, false))
      {
        failed.store(true, std::memory_order_relaxed);
        std::lock_guard lock(io_mutex);
        AppendLogLine(log_file, "compile failed: " + sources[idx].string());
        if (std::ifstream jin(job_log); jin)
        {
          std::string line;
          while (std::getline(jin, line))
            AppendLogLine(log_file, "  " + line);
        }
        return;
      }
      std::error_code job_ec;
      fs::remove(job_log, job_ec);

      const std::size_t done = completed.fetch_add(1, std::memory_order_relaxed) + 1;
      if (done % 25 == 0 || done == total)
      {
        const double frac = 0.80 + 0.15 * (static_cast<double>(done) / static_cast<double>(total));
        std::lock_guard lock(io_mutex);
        EmitProgress(frac, "Compiling Super Mario Galaxy 2 natively (" + std::to_string(done) + "/" +
                               std::to_string(total) + ")...");
      }
    }
  };

  std::vector<std::thread> threads;
  threads.reserve(num_workers);
  for (std::size_t t = 0; t < num_workers; ++t)
    threads.emplace_back(worker);
  for (std::thread& t : threads)
    t.join();

  if (failed.load())
    return fail("C compilation failed for generated static-recomp objects");

  const fs::path rsp_file = build_dir / "objects.rsp";
  {
    std::ofstream rsp(rsp_file, std::ios::trunc);
    if (!rsp)
    {
      AppendLogLine(log_file, "cannot write objects.rsp");
      return fail("cannot write objects.rsp");
    }
    for (const fs::path& obj : objects)
      rsp << '"' << obj.generic_string() << "\"\n";
  }

  EmitProgress(0.96, "Linking Super Mario Galaxy 2 native module...");
  const fs::path built_mod = build_dir / mod_name;
  std::string link_cmd = "\"" + zig_exe->string() + "\" cc -shared -O2 -flto=thin @\"" +
                         rsp_file.generic_string() + "\" -o \"" +
                         built_mod.generic_string() + "\"";
#if defined(__linux__)
  link_cmd += " -Wl,--version-script=\"" + (tpl_dir / "module.exports").generic_string() + "\" -lm";
#elif defined(__APPLE__)
  link_cmd += " -lm";
#endif
  if (!RunLoggedCommand(link_cmd, build_dir, log_file, true))
    return fail("native module link failed");

  if (!fs::is_regular_file(built_mod, ec))
    return fail("linked native module missing");

  fs::copy_file(built_mod, dest_mod, fs::copy_options::overwrite_existing, ec);
  if (ec || !fs::is_regular_file(dest_mod, ec))
    return fail("failed to copy linked native module into StaticRecompModules");

  {
    std::ofstream stamp_out(stamp_file, std::ios::trunc);
    if (stamp_out)
      stamp_out << kNativeBuildProfile << '\n';
  }
  fs::remove_all(recomp_tmp, ec);
  EmitProgress(0.98, "Native static-recomp module ready");
  return true;
}

void PrintUsage()
{
  std::cerr << "usage: SMG2RecompPrepare --data <recompdata-dir> [--game=<disc-or-folder>] "
               "[--force] [--skip-recomp]\n"
               "       SMG2RecompPrepare --emit-module-image <game-dir> <out.dol>\n";
}
}  // namespace

int main(int argc, char** argv)
{
  const fs::path exe_dir = ExecutableDirectory(argv[0]);
  fs::path data_dir;
  fs::path source_path;
  bool force = false;
  bool skip_recomp = false;

  if (argc == 4 && std::string_view(argv[1]) == "--emit-module-image")
  {
    std::string image_error;
    std::string disc_id(6, '\0');
    std::ifstream boot(fs::path(argv[2]) / "sys" / "boot.bin", std::ios::binary);
    if (!boot.read(disc_id.data(), 6) || !IsSupportedDiscId(disc_id))
      image_error = "not a Super Mario Galaxy 2 folder";
    if (!image_error.empty() || !WriteModuleImage(argv[2], disc_id, argv[3], &image_error))
    {
      std::cerr << image_error << '\n';
      return 1;
    }
    return 0;
  }

  if (const char* env_data = std::getenv("RECOMPLAUNCHER_DATA"); env_data && *env_data)
    data_dir = env_data;

  for (int i = 1; i < argc; ++i)
  {
    const std::string_view arg(argv[i]);
    if (arg == "--data" && i + 1 < argc)
      data_dir = argv[++i];
    else if (arg.starts_with("--data="))
      data_dir = std::string(arg.substr(7));
    else if (arg == "--game" && i + 1 < argc)
      source_path = argv[++i];
    else if (arg.starts_with("--game="))
      source_path = std::string(arg.substr(7));
    else if (arg == "--force")
      force = true;
    else if (arg == "--skip-recomp")
      skip_recomp = true;
    else if (arg == "--help" || arg == "-h")
    {
      PrintUsage();
      return 0;
    }
    else
    {
      std::cerr << "unknown option: " << arg << '\n';
      PrintUsage();
      return 2;
    }
  }

  if (data_dir.empty())
  {
    std::cerr << "--data <dir> (or RECOMPLAUNCHER_DATA) is required\n";
    return 2;
  }

  std::error_code ec;
  if (const fs::path abs_data = fs::absolute(data_dir, ec); !ec)
    data_dir = abs_data;
  ec.clear();
  EnsureDataDirectories(data_dir);

  const fs::path game_dir = data_dir / "Game";
  const fs::path staging_dir = data_dir / "Game.extracting";
  fs::remove_all(staging_dir, ec);
  ec.clear();

  // Re-runs after an update (keeps_copy=true) may omit --game.
  if (!force && source_path.empty())
  {
    if (const auto existing_disc_id = InspectExtractedSmg2DiscId(game_dir))
    {
      WriteGameSettings(data_dir, game_dir / "sys" / "main.dol", *existing_disc_id);
      EnsureWiiDolphinIni(data_dir);
      EnsureDefaultControllerConfig(data_dir);
      std::string build_err;
      if (!BuildStaticModule(exe_dir, data_dir, game_dir, *existing_disc_id, skip_recomp, false, &build_err))
      {
        std::cerr << "Native static recompilation failed: " << build_err << '\n';
        return 1;
      }
      EmitProgress(1.0, "Already set up");
      return 0;
    }
  }

  if (source_path.empty())
  {
    EmitWrongInput(
        "No Super Mario Galaxy 2 (USA SB4E01 / Europe SB4P01 / Japan SB4J01) Wii disc image or "
        "extracted folder was provided.");
    return 1;
  }

  if (!fs::exists(source_path, ec))
  {
    EmitWrongInput("Selected game file or folder does not exist.");
    return 1;
  }

  if (!force)
  {
    if (const auto existing_disc_id = InspectExtractedSmg2DiscId(game_dir))
    {
      WriteGameSettings(data_dir, game_dir / "sys" / "main.dol", *existing_disc_id);
      EnsureWiiDolphinIni(data_dir);
      EnsureDefaultControllerConfig(data_dir);
      std::string build_err;
      if (!BuildStaticModule(exe_dir, data_dir, game_dir, *existing_disc_id, skip_recomp, false, &build_err))
      {
        std::cerr << "Native static recompilation failed: " << build_err << '\n';
        return 1;
      }
      EmitProgress(1.0, "Already set up");
      return 0;
    }
  }

  EmitProgress(0.01, "Opening " + source_path.filename().string());

  if (fs::is_directory(source_path, ec))
  {
    if (!InspectExtractedSmg2DiscId(source_path))
    {
      EmitWrongInput(
          "Selected folder is not an extracted Super Mario Galaxy 2 (USA SB4E01 / Europe SB4P01 / "
          "Japan SB4J01) copy.");
      return 1;
    }
    fs::create_directories(staging_dir, ec);
    std::string copy_err;
    if (!CopyExtractedFolder(source_path, staging_dir, &copy_err))
    {
      fs::remove_all(staging_dir, ec);
      std::cerr << copy_err << '\n';
      return 1;
    }
  }
  else
  {
    std::unique_ptr<DiscIO::Volume> volume = DiscIO::CreateVolume(source_path.string());
    if (!volume)
    {
      EmitWrongInput("Could not read Wii disc image. Provide a valid .iso, .rvz, .wbfs, or .wia.");
      return 1;
    }
    const DiscIO::Partition partition = volume->GetGamePartition();
    const std::string disc_id = volume->GetGameID(partition);
    if (!IsSupportedDiscId(disc_id))
    {
      EmitWrongInput(
          "Expected Super Mario Galaxy 2 (USA SB4E01 / Europe SB4P01 / Japan SB4J01), but this "
          "disc is " +
          (disc_id.empty() ? std::string("unknown") : disc_id) + ".");
      return 1;
    }
    const DiscIO::FileSystem* filesystem = volume->GetFileSystem(partition);
    if (!filesystem || !filesystem->IsValid())
    {
      EmitWrongInput("Disc image has an invalid or corrupted Wii game partition filesystem.");
      return 1;
    }

    fs::create_directories(staging_dir / "files", ec);
    if (ec)
    {
      std::cerr << "Could not create extraction directory: " << ec.message() << '\n';
      return 1;
    }

    EmitProgress(0.04, "Extracting Wii system files (main.dol, boot.bin, fst.bin)");
    if (!DiscIO::ExportSystemData(*volume, partition, staging_dir.string()))
    {
      fs::remove_all(staging_dir, ec);
      std::cerr << "Failed while extracting Wii system files (sys/).\n";
      return 1;
    }

    const std::uint32_t total = std::max<std::uint32_t>(1, filesystem->GetRoot().GetTotalChildren());
    std::uint32_t completed = 0;
    EmitProgress(0.06, "Extracting Super Mario Galaxy 2 game files");
    DiscIO::ExportDirectory(
        *volume, partition, filesystem->GetRoot(), true, "", (staging_dir / "files").string(),
        [&](const std::string& rel_path)
        {
          ++completed;
          if (completed % 25 == 0 || completed >= total)
          {
            const double frac =
                0.06 + 0.64 * (static_cast<double>(completed) / static_cast<double>(total));
            EmitProgress(frac, "Extracting " + rel_path);
          }
          return false;
        });
  }

  EmitProgress(0.72, "Verifying extracted files");
  const auto verified_disc_id = InspectExtractedSmg2DiscId(staging_dir);
  if (!verified_disc_id)
  {
    fs::remove_all(staging_dir, ec);
    EmitWrongInput(
        "Extracted files failed Super Mario Galaxy 2 (SB4E01 / SB4P01 / SB4J01) validation.");
    return 1;
  }

  fs::remove_all(game_dir, ec);
  ec.clear();
  fs::rename(staging_dir, game_dir, ec);
  if (ec)
  {
    fs::remove_all(staging_dir, ec);
    std::cerr << "Could not finalize extracted game folder: " << ec.message() << '\n';
    return 1;
  }

  WriteGameSettings(data_dir, game_dir / "sys" / "main.dol", *verified_disc_id);
  EnsureWiiDolphinIni(data_dir);
  EnsureDefaultControllerConfig(data_dir);
  std::string build_err;
  if (!BuildStaticModule(exe_dir, data_dir, game_dir, *verified_disc_id, skip_recomp, force, &build_err))
  {
    std::cerr << "Native static recompilation failed: " << build_err << '\n';
    return 1;
  }
  EmitProgress(1.0, "Super Mario Galaxy 2 ready");
  return 0;
}
