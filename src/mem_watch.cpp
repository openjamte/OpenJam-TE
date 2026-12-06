// NBA JAM: On Fire Edition - which code reads a stretch of guest memory (a research tool).
//
// NBAJAM_MEM_WATCH="ms|guest-hex-address|bytes|seconds": at ms after start, make the pages
// holding that stretch guard pages for so many seconds. Each touch stops the reading thread
// once; the handler notes where the code was (the recompiled function, by the PDB beside the
// executable) and whether the touch was inside the stretch, single-steps the instruction, and
// puts the guard back. At the end it logs the reading functions and how often each read,
// per second of the watch - enough to tell "read every frame" from "read once at load".

#include "mem_watch.h"

#include <windows.h>
#include <dbghelp.h>

#include <atomic>
#include <cstring>
#include <chrono>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <set>

#include <rex/logging.h>

#include "guest_base.h"
#include "host.h"
#include "live_tweaks.h"

#pragma comment(lib, "dbghelp.lib")

namespace {

uintptr_t g_lo = 0, g_hi = 0;          // host addresses of the watched pages
uintptr_t g_want_lo = 0, g_want_hi = 0;   // the stretch asked about
std::atomic<bool> g_on{false};
std::mutex g_lock;
std::map<uintptr_t, uint64_t> g_hits;   // code address -> touches inside the stretch
// the callers too: (stack of code addresses, offset read within the stretch) -> touches
std::map<std::pair<std::vector<uintptr_t>, uint32_t>, uint64_t> g_stacks;
std::map<std::pair<std::vector<uintptr_t>, uint32_t>, std::pair<uint64_t, uint64_t>> g_when;   // first, last ms
bool g_want_stacks = false;
bool g_writes_only = false;   // NBAJAM_MEM_WATCH_WRITES=1
std::atomic<uint64_t> g_page_touches{0};
thread_local bool t_rearm = false;

bool Arm() {
  DWORD old;
  return VirtualProtect(reinterpret_cast<void*>(g_lo), g_hi - g_lo, PAGE_READWRITE | PAGE_GUARD, &old) != 0;
}

LONG CALLBACK Handler(EXCEPTION_POINTERS* e) {
  const DWORD code = e->ExceptionRecord->ExceptionCode;
  if (code == STATUS_GUARD_PAGE_VIOLATION) {
    // ours whenever it's in the watched pages - also just after the watch ends, when a touch
    // can still meet a guard set a moment before (then it just isn't put back)
    const uintptr_t at = uintptr_t(e->ExceptionRecord->ExceptionInformation[1]);
    if (at < g_lo || at >= g_hi) return EXCEPTION_CONTINUE_SEARCH;
    g_page_touches++;
    const bool write = e->ExceptionRecord->ExceptionInformation[0] == 1;
    if (at >= g_want_lo && at < g_want_hi && (write || !g_writes_only)) {
      std::lock_guard<std::mutex> g(g_lock);
      g_hits[uintptr_t(e->ContextRecord->Rip)]++;
      if (g_want_stacks && g_stacks.size() < 400) {
        CONTEXT c = *e->ContextRecord;
        STACKFRAME64 f{};
        f.AddrPC.Offset = c.Rip; f.AddrPC.Mode = AddrModeFlat;
        f.AddrFrame.Offset = c.Rbp; f.AddrFrame.Mode = AddrModeFlat;
        f.AddrStack.Offset = c.Rsp; f.AddrStack.Mode = AddrModeFlat;
        std::vector<uintptr_t> frames;
        for (int i = 0; i < 28; ++i) {
          if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), GetCurrentThread(), &f, &c, nullptr,
                           SymFunctionTableAccess64, SymGetModuleBase64, nullptr) || !f.AddrPC.Offset)
            break;
          frames.push_back(uintptr_t(f.AddrPC.Offset));
        }
        const auto key = std::make_pair(frames, uint32_t(at - g_want_lo));
        g_stacks[key]++;
        const uint64_t now = NbaNowMs();
        auto w = g_when.find(key);
        if (w == g_when.end()) g_when[key] = {now, now}; else w->second.second = now;
      }
    }
    t_rearm = true;
    e->ContextRecord->EFlags |= 0x100;   // one instruction, then put the guard back
    return EXCEPTION_CONTINUE_EXECUTION;
  }
  if (code == EXCEPTION_SINGLE_STEP && t_rearm) {
    t_rearm = false;
    if (g_on.load()) Arm();
    return EXCEPTION_CONTINUE_EXECUTION;
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

std::string Symbol(uintptr_t pc) {
  alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256] = {};
  auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
  sym->SizeOfStruct = sizeof(SYMBOL_INFO);
  sym->MaxNameLen = 255;
  DWORD64 disp = 0;
  if (SymFromAddr(GetCurrentProcess(), pc, &disp, sym)) {
    char out[320];
    std::snprintf(out, sizeof(out), "%s+0x%llx", sym->Name, static_cast<unsigned long long>(disp));
    return out;
  }
  char out[32];
  std::snprintf(out, sizeof(out), "0x%llx", static_cast<unsigned long long>(pc));
  return out;
}

}  // namespace

namespace {
// Watch `guest` + len for secs, from now (any thread).
void Begin(uint32_t guest, unsigned long long len, unsigned long long secs) {
  SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
  static bool sym = false;
  if (!sym) { SymInitialize(GetCurrentProcess(), nullptr, TRUE); sym = true; }
  g_want_stacks = NbaEnvOn("NBAJAM_MEM_WATCH_STACKS");
  g_writes_only = NbaEnvOn("NBAJAM_MEM_WATCH_WRITES");
  const uintptr_t base = reinterpret_cast<uintptr_t>(NbaGuestBase());
  g_want_lo = base + guest;
  g_want_hi = g_want_lo + len;
  g_lo = g_want_lo & ~uintptr_t(0xFFF);
  g_hi = (g_want_hi + 0xFFF) & ~uintptr_t(0xFFF);
  static void* veh = AddVectoredExceptionHandler(1, Handler);
  (void)veh;
  g_on = true;
  const bool armed = Arm();
  REXLOG_INFO("mem watch: watching 0x{:08X} + {} for {} s from clock {:.1f} s (guard {}{})", guest, len, secs,
              NbaNowMs() / 1000.0, armed ? "set" : "FAILED",
              g_writes_only ? ", writes only" : "");
  std::thread([secs] {
    std::this_thread::sleep_for(std::chrono::seconds(secs));
    g_on = false;
    DWORD old;
    VirtualProtect(reinterpret_cast<void*>(g_lo), g_hi - g_lo, PAGE_READWRITE, &old);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    std::lock_guard<std::mutex> g(g_lock);
    REXLOG_INFO("mem watch: {} touches of the pages; {} place(s) inside the stretch:", g_page_touches.load(),
                g_hits.size());
    for (const auto& [pc, n] : g_hits)
      REXLOG_INFO("mem watch:   {} x{} ({:.1f}/s)", Symbol(pc), n, double(n) / double(secs));
    for (const auto& [key, n] : g_stacks) {
      std::string chain;
      for (uintptr_t pc : key.first) {
        std::string sym = Symbol(pc);
        const size_t plus = sym.find('+');
        chain += " < " + (plus == std::string::npos ? sym : sym.substr(0, plus));
      }
      const auto w = g_when[key];
      REXLOG_INFO("mem watch: offset {:#x} x{} at {:.1f}-{:.1f} s:{}", key.second, n, w.first / 1000.0, w.second / 1000.0, chain);
    }
  }).detach();
}
}  // namespace

void NbaMemWatchBuilt(uint32_t obj, const std::string& name) {
  // NBAJAM_DUMP_PLAYER="record_name|ms|bytes|path": that player's object, so long after it's
  // set up, to a file (comparing runs with different ratings)
  {
    // ("all" for every player, with NAME in the path replaced by each one's name)
    static std::atomic<bool> dumped{false};
    static std::mutex names_lock;
    static std::set<std::string> done_names;
    static const std::string dump = NbaEnv("NBAJAM_DUMP_PLAYER");
    char who[96] = {}, path[400] = {};
    unsigned long long ms = 0, bytes = 0;
    bool go = false;
    if (std::sscanf(dump.c_str(), "%95[a-z_]|%llu|%llu|%399[^|]", who, &ms, &bytes, path) == 4) {
      if (std::string(who) == "all") {
        std::lock_guard<std::mutex> g(names_lock);
        go = done_names.insert(name).second;
      } else {
        go = name == who && !dumped.exchange(true);
      }
    }
    if (go) {
      std::string out = path;
      const size_t at = out.find("NAME");
      if (at != std::string::npos) out.replace(at, 4, name);
      // NBAJAM_DUMP_AGAIN="n|ms": n more dumps, ms apart (out.1, out.2, ...)
      std::thread([obj, ms, bytes, out] {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        int again = 0;
        unsigned long long gap = 0;
        std::sscanf(NbaEnv("NBAJAM_DUMP_AGAIN").c_str(), "%d|%llu", &again, &gap);
        for (int k = 0; k <= again; ++k) {
          if (k) std::this_thread::sleep_for(std::chrono::milliseconds(gap));
          const std::string to = k ? out + "." + std::to_string(k) : out;
          FILE* f = std::fopen(to.c_str(), "wb");
          if (!f) return;
          std::fwrite(reinterpret_cast<uint8_t*>(NbaGuestBase()) + obj, 1, bytes, f);
          std::fclose(f);
          REXLOG_INFO("mem watch: dumped 0x{:08X} + {} to {}", obj, bytes, to);
        }
      }).detach();
    }
  }
  // NBAJAM_MEM_WATCH="built:record_name|hexoffset|bytes|seconds": from the moment that player's
  // object is set up at match start
  static std::atomic<bool> done{false};
  static const std::string spec = NbaEnv("NBAJAM_MEM_WATCH");
  if (done.load() || spec.rfind("built:", 0) != 0) return;
  char who[96] = {};
  unsigned int off = 0;
  unsigned long long len = 0, secs = 0;
  if (std::sscanf(spec.c_str(), "built:%95[a-z_]|%x|%llu|%llu", who, &off, &len, &secs) != 4) return;
  if (name != who || done.exchange(true)) return;
  REXLOG_INFO("mem watch: {} built at 0x{:08X}", name, obj);
  Begin(obj + off, len, secs);
}

void NbaMemWatchStart() {
  static bool once = false;
  if (once) return;
  once = true;
  const std::string spec = NbaEnv("NBAJAM_MEM_WATCH");
  if (spec.empty() || spec.rfind("built:", 0) == 0) return;
  // ms|guest-hex|bytes|seconds, or ms|player:record_name+hexoffset|bytes|seconds
  unsigned long long ms = 0, len = 0, secs = 0;
  unsigned int guest = 0;
  std::string player;
  unsigned int player_off = 0;
  char who[96] = {};
  unsigned int deref_off = 0xFFFFFFFFu;   // player:name+off>off2: the pointer at obj+off, then +off2
  if (std::sscanf(spec.c_str(), "%llu|player:%95[a-z_]+%x>%x|%llu|%llu", &ms, who, &player_off, &deref_off, &len,
                  &secs) == 6) {
    player = who;
  } else if (std::sscanf(spec.c_str(), "%llu|player:%95[a-z_]+%x|%llu|%llu", &ms, who, &player_off, &len, &secs) == 5) {
    player = who;
  } else if (std::sscanf(spec.c_str(), "%llu|%x|%llu|%llu", &ms, &guest, &len, &secs) != 4) {
    REXLOG_WARN("mem watch: bad NBAJAM_MEM_WATCH '{}'", spec);
    return;
  }
  std::thread([=]() mutable {
    const uint64_t t0 = NbaNowMs();
    while (NbaNowMs() - t0 < ms) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (!player.empty()) {   // wait for that player's object
      uint32_t obj = 0;
      for (int i = 0; i < 600 && !(obj = NbaLivePlayerObject(player)); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      if (!obj) { REXLOG_WARN("mem watch: no player {}", player); return; }
      guest = obj + player_off;
      if (deref_off != 0xFFFFFFFFu) {
        uint32_t ptr = 0;
        std::memcpy(&ptr, reinterpret_cast<uint8_t*>(NbaGuestBase()) + guest, 4);
        guest = __builtin_bswap32(ptr) + deref_off;
      }
      REXLOG_INFO("mem watch: {} is at 0x{:08X}", player, obj);
    }
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    g_want_stacks = NbaEnvOn("NBAJAM_MEM_WATCH_STACKS");
    const uintptr_t base = reinterpret_cast<uintptr_t>(NbaGuestBase());
    g_want_lo = base + guest;
    g_want_hi = g_want_lo + len;
    g_lo = g_want_lo & ~uintptr_t(0xFFF);
    g_hi = (g_want_hi + 0xFFF) & ~uintptr_t(0xFFF);
    void* veh = AddVectoredExceptionHandler(1, Handler);
    g_on = true;
    const bool armed = Arm();
    REXLOG_INFO("mem watch: watching 0x{:08X} + {} for {} s from clock {:.1f} s (guard {})", guest, len, secs,
                NbaNowMs() / 1000.0,
                armed ? "set" : "FAILED " + std::to_string(GetLastError()));
    std::this_thread::sleep_for(std::chrono::seconds(secs));
    g_on = false;
    DWORD old;
    VirtualProtect(reinterpret_cast<void*>(g_lo), g_hi - g_lo, PAGE_READWRITE, &old);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    RemoveVectoredExceptionHandler(veh);
    std::lock_guard<std::mutex> g(g_lock);
    REXLOG_INFO("mem watch: {} touches of the pages; {} reading place(s) inside the stretch:",
                g_page_touches.load(), g_hits.size());
    for (const auto& [pc, n] : g_hits)
      REXLOG_INFO("mem watch:   {} x{} ({:.1f}/s)", Symbol(pc), n, double(n) / double(secs));
    for (const auto& [key, n] : g_stacks) {
      std::string chain;
      for (uintptr_t pc : key.first) {
        std::string sym = Symbol(pc);
        const size_t plus = sym.find('+');
        chain += " < " + (plus == std::string::npos ? sym : sym.substr(0, plus));
      }
      const auto w = g_when[key];
      REXLOG_INFO("mem watch: offset {:#x} x{} at {:.1f}-{:.1f} s:{}", key.second, n, w.first / 1000.0, w.second / 1000.0, chain);
    }
  }).detach();
}
