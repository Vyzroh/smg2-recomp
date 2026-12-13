// Headless Super Mario Galaxy 2 (USA SB4E01 / Europe SB4P01 / Japan SB4J01)
// Wii disc extractor & setup helper for RecompLauncher. Writes strictly under
// --data (<recompdata>), emits `progress <0-1> <text>` lines, and prints
// `wrong-input game <reason>` on an invalid disc/folder.

#include "moderngekko/game.hpp"
#include "smg2_controls.hpp"

#include "DiscIO/DiscExtractor.h"
#include "DiscIO/Filesystem.h"
#include "DiscIO/Volume.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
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
         "AudioPreservePitch = True\n"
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
      << "AudioPreservePitch = True\n\n"
      << "[Video_Settings]\n"
      << "BackendMultithreading = True\n"
      << "ShaderCompilerThreads = -1\n"
      << "ShaderPrecompilerThreads = -1\n"
      << "FastDepthCalc = True\n\n"
      << "[Video_Hacks]\n"
      << "EFBAccessEnable = True\n"
      << "EFBAccessDeferInvalidation = True\n"
      << "EFBAccessTileSize = 64\n"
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
#endif
  return std::nullopt;
}

bool RunLoggedCommand(const std::string& command, const fs::path& cwd, const fs::path& log_file,
                      bool append)
{
  const fs::path prev = fs::current_path();
  std::error_code ec;
  fs::current_path(cwd, ec);
  const char* redir = append ? " >> \"" : " > \"";
  const std::string full = command + redir + log_file.string() + "\" 2>&1";
#if defined(_WIN32)
  const int rc = std::system(("\"" + full + "\"").c_str());
#else
  const int rc = std::system(full.c_str());
#endif
  fs::current_path(prev, ec);
  return rc == 0;
}

// Optional native static-recomp module builder for RecompLauncher releases:
// When dolrecomp + recomp-sdk/ + Clang + CMake + Ninja are present, lifts
// sys/main.dol (Wii Broadway) and builds g<DISC_ID>_recomp into
// {data}/StaticRecompModules/. Otherwise silently skips and the runner uses JIT64.
void TryBuildStaticModule(const fs::path& exe_dir, const fs::path& data_dir,
                          const fs::path& game_dir, std::string_view disc_id, bool skip_recomp)
{
  if (skip_recomp)
    return;
  std::error_code ec;
  const std::string disc_id_str(disc_id);
  const std::string mod_name = ModuleLibraryName(disc_id_str);
  const fs::path dest_dir = data_dir / "StaticRecompModules";
  const fs::path dest_mod = dest_dir / mod_name;
  if (fs::is_regular_file(dest_mod, ec) || fs::is_regular_file(exe_dir / mod_name, ec))
    return;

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
    return;

  const auto clang_exe = FindToolExecutable("clang");
  const auto cmake_exe = FindToolExecutable("cmake");
  const auto ninja_exe = FindToolExecutable("ninja");
  if (!clang_exe || !cmake_exe || !ninja_exe)
    return;

  const fs::path gen_root = data_dir / "Cache" / "recomp" / "gen";
  const fs::path build_dir = data_dir / "Cache" / "recomp" / "build";
  const fs::path log_file = data_dir / "Logs" / "static_recomp_build.log";
  fs::remove_all(gen_root, ec);
  fs::remove_all(build_dir, ec);
  fs::create_directories(gen_root, ec);
  fs::create_directories(build_dir, ec);
  fs::create_directories(dest_dir, ec);
  fs::create_directories(log_file.parent_path(), ec);

  const char* cur_path = std::getenv("PATH");
#if defined(_WIN32)
  const std::string new_path = clang_exe->parent_path().string() + ";" +
                               cmake_exe->parent_path().string() + ";" +
                               ninja_exe->parent_path().string() + ";" + exe_dir.string() +
                               (cur_path ? (std::string(";") + cur_path) : "");
  _putenv_s("PATH", new_path.c_str());
#else
  const std::string new_path = clang_exe->parent_path().string() + ":" +
                               cmake_exe->parent_path().string() + ":" +
                               ninja_exe->parent_path().string() + ":" + exe_dir.string() +
                               (cur_path ? (std::string(":") + cur_path) : "");
  setenv("PATH", new_path.c_str(), 1);
#endif

  EmitProgress(0.75, "Lifting Super Mario Galaxy 2 DOL to C (DolRecomp Broadway)...");
  const std::string lift_cmd = "\"" + dolrecomp_exe.string() +
                               "\" --backend=c --cpu broadway \"" +
                               (game_dir / "sys" / "main.dol").string() + "\" " + disc_id_str +
                               " \"" + gen_root.string() + "\"";
  if (!RunLoggedCommand(lift_cmd, exe_dir, log_file, false))
    return;

  fs::path generated = gen_root / (disc_id_str + "_generated");
  std::string stem = disc_id_str;
  if (!fs::is_regular_file(generated / (stem + ".h"), ec) &&
      fs::is_regular_file(gen_root / "generated" / "generated.h", ec))
  {
    generated = gen_root / "generated";
    stem = "generated";
  }
  const fs::path emitted_header = generated / (stem + ".h");
  if (!fs::is_regular_file(emitted_header, ec))
    return;
  if (emitted_header.filename() != "generated.h")
    fs::copy_file(emitted_header, generated / "generated.h", fs::copy_options::overwrite_existing,
                  ec);
  fs::copy_file(game_dir / "sys" / "main.dol", generated / "main.dol",
                fs::copy_options::overwrite_existing, ec);
  const fs::path emitted_smc = generated / (stem + "_smc.txt");
  const fs::path normalized_smc = generated / "generated_smc.txt";
  if (fs::is_regular_file(emitted_smc, ec))
  {
    if (emitted_smc != normalized_smc)
      fs::copy_file(emitted_smc, normalized_smc, fs::copy_options::overwrite_existing, ec);
  }
  else
  {
    std::ofstream{normalized_smc};
  }

  EmitProgress(0.82, "Compiling Super Mario Galaxy 2 natively with Clang (-O2)...");
  const std::string cfg_cmd =
      "\"" + cmake_exe->string() + "\" -E env CMAKE_NINJA_FORCE_RESPONSE_FILE=1 \"" +
      cmake_exe->string() + "\" -S \"" + tpl_dir.string() + "\" -B \"" + build_dir.string() +
      "\" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=\"" +
      clang_exe->generic_string() + "\" -DGAME_ID=" + disc_id_str + " -DGENERATED_DIR=\"" +
      generated.generic_string() + "\" -DGXRUNTIME_DIR=\"" + gx_dir.generic_string() +
      "\" -DCHASSIS_ABI_DIR=\"" + abi_dir.generic_string() + "\" -DRECOMPCORE_MODULE_OPT_LEVEL=2";
  if (!RunLoggedCommand(cfg_cmd, exe_dir, log_file, true))
    return;

  const std::string build_cmd =
      "\"" + cmake_exe->string() + "\" --build \"" + build_dir.string() + "\"";
  if (!RunLoggedCommand(build_cmd, exe_dir, log_file, true))
    return;

  const fs::path built_mod = build_dir / mod_name;
  if (fs::is_regular_file(built_mod, ec))
  {
    fs::copy_file(built_mod, dest_mod, fs::copy_options::overwrite_existing, ec);
    if (!ec)
      EmitProgress(0.98, "Native static-recomp module ready");
  }
}

void PrintUsage()
{
  std::cerr << "usage: SMG2RecompPrepare --data <recompdata-dir> [--game=<disc-or-folder>] "
               "[--force] [--skip-recomp]\n";
}
}  // namespace

int main(int argc, char** argv)
{
  const fs::path exe_dir = ExecutableDirectory(argv[0]);
  fs::path data_dir;
  fs::path source_path;
  bool force = false;
  bool skip_recomp = false;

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
      TryBuildStaticModule(exe_dir, data_dir, game_dir, *existing_disc_id, skip_recomp);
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
      TryBuildStaticModule(exe_dir, data_dir, game_dir, *existing_disc_id, skip_recomp);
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
  TryBuildStaticModule(exe_dir, data_dir, game_dir, *verified_disc_id, skip_recomp);
  EmitProgress(1.0, "Super Mario Galaxy 2 ready");
  return 0;
}
