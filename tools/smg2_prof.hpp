// In-process sampling profiler for the runner (diagnostics, off by default).
//
// SMG2_PROF=<path prefix>: once <prefix>.go exists (or at once with
// SMG2_PROF_NOW=1), every thread of the process is suspended about once per
// millisecond, its stack is walked with the x64 unwind tables and resumed.
// Sampling stops when <prefix>.stop appears or at Stop(). Output:
//   <prefix>.bin      records: u16 slot, u16 depth, u32 cycles since the
//                     thread's previous sample, u64 rip[depth]
//   <prefix>.threads  slot tid cycles kernel_ms user_ms name
//   <prefix>.modules  base size path
//   <prefix>.info     wall seconds, sample count, frames (callback) at start/stop
// SMG2_PROF_NOSAMPLE=1 writes only the per-thread times (no suspends).
#pragma once

#if defined(_WIN32)

#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace smg2::prof {

namespace detail {
// Walks the suspended thread's stack. Kept free of C++ objects with
// destructors so it can use SEH; nothing here allocates or takes locks other
// than the unwind table lookup.
inline int WalkStack(CONTEXT* ctx, std::uint64_t* out, int max_depth) {
  int n = 0;
  __try {
    out[n++] = ctx->Rip;
    while (n < max_depth) {
      DWORD64 image = 0;
      PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(ctx->Rip, &image, nullptr);
      if (!fe) {
        // Leaf or code without unwind data (JIT): assume a bare return address.
        ctx->Rip = *reinterpret_cast<DWORD64*>(ctx->Rsp);
        ctx->Rsp += 8;
      } else {
        void* handler_data = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx->Rip, fe, ctx, &handler_data,
                         &establisher, nullptr);
      }
      if (ctx->Rip == 0)
        break;
      out[n++] = ctx->Rip;
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  return n;
}
}  // namespace detail

class Sampler {
public:
  ~Sampler() { Stop(); }

  // frames: optional counter sampled at start/stop (for ms/frame).
  void Start(std::function<std::uint64_t()> frames) {
    const char* p = std::getenv("SMG2_PROF");
    if (!p || !*p || thread_.joinable())
      return;
    prefix_ = p;
    frames_ = std::move(frames);
    // Not zeroed: pages are only touched as samples are written.
    cap_ = std::size_t(48) << 20;  // u64 words
    buf_.reset(new std::uint64_t[cap_]);
    thread_ = std::thread([this] { Run(); });
  }

  void Stop() {
    if (!thread_.joinable())
      return;
    stop_.store(true);
    thread_.join();
  }

private:
  struct Slot {
    DWORD tid = 0;
    HANDLE h = nullptr;
    ULONG64 cycles_start = 0;
    ULONG64 cycles_last = 0;
    FILETIME k0{}, u0{};
    std::string name;
    bool seen = false;
    bool dead = false;
    bool always = false;
  };

  static bool Exists(const std::string& path) {
    std::error_code ec;
    return std::filesystem::exists(path, ec);
  }

  static std::string ThreadName(HANDLE h) {
    PWSTR w = nullptr;
    std::string out;
    if (SUCCEEDED(GetThreadDescription(h, &w)) && w) {
      char tmp[256];
      const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, tmp, sizeof(tmp), nullptr, nullptr);
      if (n > 0)
        out.assign(tmp, n - 1);
      LocalFree(w);
    }
    return out;
  }

  static bool IsMain(const std::string& n) {
    return n.find("CPU") != std::string::npos || n.find("Video") != std::string::npos ||
           n.find("gxlive") != std::string::npos || n.find("Emuthread") != std::string::npos;
  }

  void RefreshThreads() {
    const DWORD self = GetCurrentThreadId();
    const DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
      return;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    for (auto& s : slots_)
      s.seen = false;
    if (Thread32First(snap, &te)) {
      do {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self)
          continue;
        bool known = false;
        for (auto& s : slots_) {
          if (s.tid == te.th32ThreadID && !s.dead) {
            s.seen = true;
            known = true;
            if (s.name.empty()) {
              s.name = ThreadName(s.h);
              s.always = IsMain(s.name);
            }
            break;
          }
        }
        if (known)
          continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                  THREAD_QUERY_INFORMATION,
                              FALSE, te.th32ThreadID);
        if (!h)
          continue;
        Slot s;
        s.tid = te.th32ThreadID;
        s.h = h;
        QueryThreadCycleTime(h, &s.cycles_start);
        s.cycles_last = s.cycles_start;
        FILETIME c, e;
        GetThreadTimes(h, &c, &e, &s.k0, &s.u0);
        s.name = ThreadName(h);
        s.always = IsMain(s.name);
        s.seen = true;
        slots_.push_back(std::move(s));
      } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    for (auto& s : slots_)
      if (!s.seen)
        s.dead = true;
  }

  void Run() {
    const bool now = std::getenv("SMG2_PROF_NOW") != nullptr;
    // SMG2_PROF_NOSAMPLE=1: only per-thread CPU/kernel time over the window.
    const bool nosample = std::getenv("SMG2_PROF_NOSAMPLE") != nullptr;
    const std::string go = prefix_ + ".go", stopf = prefix_ + ".stop";
    while (!stop_.load() && !now && !Exists(go))
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (stop_.load())
      return;
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
    const std::uint64_t f0 = frames_ ? frames_() : 0;
    const auto t0 = std::chrono::steady_clock::now();
    RefreshThreads();
    auto last_refresh = t0;
    auto last_stop_check = t0;
    std::size_t pos = 0;
    std::uint64_t samples = 0;
    std::uint64_t rips[64];
    constexpr int kMaxDepth = 48;
    while (!stop_.load()) {
      if (timer) {
        LARGE_INTEGER due;
        due.QuadPart = -10000;  // 1 ms
        SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
        WaitForSingleObject(timer, 20);
      } else {
        Sleep(1);
      }
      const auto t = std::chrono::steady_clock::now();
      if (t - last_refresh > std::chrono::milliseconds(500)) {
        RefreshThreads();
        last_refresh = t;
      }
      if (t - last_stop_check > std::chrono::milliseconds(200)) {
        last_stop_check = t;
        if (Exists(stopf))
          break;
      }
      for (std::size_t i = 0; i < slots_.size() && !nosample; ++i) {
        Slot& s = slots_[i];
        if (s.dead)
          continue;
        if (pos + 2 + kMaxDepth >= cap_)
          break;
        ULONG64 cyc = 0;
        QueryThreadCycleTime(s.h, &cyc);
        const std::uint64_t dc = cyc - s.cycles_last;
        s.cycles_last = cyc;
        // Threads that did not run since the last sample are only sampled if
        // they are one of the main threads (to see where they wait).
        if (dc == 0 && !s.always)
          continue;
        if (SuspendThread(s.h) == static_cast<DWORD>(-1)) {
          s.dead = true;
          continue;
        }
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        int depth = 0;
        if (GetThreadContext(s.h, &ctx))
          depth = detail::WalkStack(&ctx, rips, kMaxDepth);
        ResumeThread(s.h);
        const std::uint32_t dc32 =
            dc > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<std::uint32_t>(dc);
        buf_[pos++] = std::uint64_t(i) | (std::uint64_t(depth) << 16) | (std::uint64_t(dc32) << 32);
        std::memcpy(&buf_[pos], rips, sizeof(std::uint64_t) * depth);
        pos += depth;
        ++samples;
      }
    }
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const std::uint64_t f1 = frames_ ? frames_() : 0;
    if (timer)
      CloseHandle(timer);
    Write(pos, samples, secs, f0, f1);
  }

  void Write(std::size_t pos, std::uint64_t samples, double secs, std::uint64_t f0,
             std::uint64_t f1) {
    if (std::FILE* f = std::fopen((prefix_ + ".bin").c_str(), "wb")) {
      std::fwrite(buf_.get(), sizeof(std::uint64_t), pos, f);
      std::fclose(f);
    }
    if (std::FILE* f = std::fopen((prefix_ + ".threads").c_str(), "w")) {
      for (std::size_t i = 0; i < slots_.size(); ++i) {
        const Slot& s = slots_[i];
        ULONG64 cyc = 0;
        QueryThreadCycleTime(s.h, &cyc);
        FILETIME c, e, k, u;
        double kms = 0, ums = 0;
        if (GetThreadTimes(s.h, &c, &e, &k, &u)) {
          auto ms = [](FILETIME a, FILETIME b) {
            const ULONGLONG x = (ULONGLONG(a.dwHighDateTime) << 32) | a.dwLowDateTime;
            const ULONGLONG y = (ULONGLONG(b.dwHighDateTime) << 32) | b.dwLowDateTime;
            return double(x - y) / 10000.0;
          };
          kms = ms(k, s.k0);
          ums = ms(u, s.u0);
        }
        std::fprintf(f, "%zu %lu %llu %.1f %.1f %s\n", i, s.tid,
                     static_cast<unsigned long long>(cyc - s.cycles_start), kms, ums,
                     s.name.empty() ? "-" : s.name.c_str());
      }
      std::fclose(f);
    }
    if (std::FILE* f = std::fopen((prefix_ + ".modules").c_str(), "w")) {
      HMODULE mods[1024];
      DWORD needed = 0;
      if (EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) {
        for (DWORD i = 0; i < needed / sizeof(HMODULE) && i < 1024; ++i) {
          MODULEINFO mi{};
          char path[MAX_PATH * 2] = {};
          GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof(mi));
          wchar_t wpath[MAX_PATH] = {};
          GetModuleFileNameW(mods[i], wpath, MAX_PATH);
          WideCharToMultiByte(CP_UTF8, 0, wpath, -1, path, sizeof(path), nullptr, nullptr);
          std::fprintf(f, "%llx %lx %s\n",
                       static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(mi.lpBaseOfDll)),
                       mi.SizeOfImage, path);
        }
      }
      std::fclose(f);
    }
    if (std::FILE* f = std::fopen((prefix_ + ".info").c_str(), "w")) {
      std::fprintf(f, "secs %.3f\nsamples %llu\nframes0 %llu\nframes1 %llu\n", secs,
                   static_cast<unsigned long long>(samples), static_cast<unsigned long long>(f0),
                   static_cast<unsigned long long>(f1));
      std::fclose(f);
    }
    for (auto& s : slots_)
      if (s.h)
        CloseHandle(s.h);
    slots_.clear();
    buf_.reset();
  }

  std::string prefix_;
  std::function<std::uint64_t()> frames_;
  std::unique_ptr<std::uint64_t[]> buf_;
  std::size_t cap_ = 0;
  std::vector<Slot> slots_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

}  // namespace smg2::prof

#endif  // _WIN32
