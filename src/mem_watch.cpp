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
#include <chrono>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <rex/logging.h>

#include "guest_base.h"
#include "host.h"

#pragma comment(lib, "dbghelp.lib")

namespace {

uintptr_t g_lo = 0, g_hi = 0;          // host addresses of the watched pages
uintptr_t g_want_lo = 0, g_want_hi = 0;   // the stretch asked about
std::atomic<bool> g_on{false};
std::mutex g_lock;
std::map<uintptr_t, uint64_t> g_hits;   // code address -> touches inside the stretch
// the callers too: (stack of code addresses, offset read within the stretch) -> touches
std::map<std::pair<std::vector<uintptr_t>, uint32_t>, uint64_t> g_stacks;
bool g_want_stacks = false;
std::atomic<uint64_t> g_page_touches{0};
thread_local bool t_rearm = false;

bool Arm() {
  DWORD old;
  return VirtualProtect(reinterpret_cast<void*>(g_lo), g_hi - g_lo, PAGE_READWRITE | PAGE_GUARD, &old) != 0;
}

LONG CALLBACK Handler(EXCEPTION_POINTERS* e) {
  const DWORD code = e->ExceptionRecord->ExceptionCode;
  if (code == STATUS_GUARD_PAGE_VIOLATION && g_on.load()) {
    const uintptr_t at = uintptr_t(e->ExceptionRecord->ExceptionInformation[1]);
    if (at < g_lo || at >= g_hi) return EXCEPTION_CONTINUE_SEARCH;
    g_page_touches++;
    if (at >= g_want_lo && at < g_want_hi) {
      std::lock_guard<std::mutex> g(g_lock);
      g_hits[uintptr_t(e->ContextRecord->Rip)]++;
      if (g_want_stacks && g_stacks.size() < 400) {
        CONTEXT c = *e->ContextRecord;
        STACKFRAME64 f{};
        f.AddrPC.Offset = c.Rip; f.AddrPC.Mode = AddrModeFlat;
        f.AddrFrame.Offset = c.Rbp; f.AddrFrame.Mode = AddrModeFlat;
        f.AddrStack.Offset = c.Rsp; f.AddrStack.Mode = AddrModeFlat;
        std::vector<uintptr_t> frames;
        for (int i = 0; i < 20; ++i) {
          if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), GetCurrentThread(), &f, &c, nullptr,
                           SymFunctionTableAccess64, SymGetModuleBase64, nullptr) || !f.AddrPC.Offset)
            break;
          frames.push_back(uintptr_t(f.AddrPC.Offset));
        }
        g_stacks[{frames, uint32_t(at - g_want_lo)}]++;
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

void NbaMemWatchStart() {
  static bool once = false;
  if (once) return;
  once = true;
  const std::string spec = NbaEnv("NBAJAM_MEM_WATCH");
  if (spec.empty()) return;
  unsigned long long ms = 0, len = 0, secs = 0;
  unsigned int guest = 0;
  if (std::sscanf(spec.c_str(), "%llu|%x|%llu|%llu", &ms, &guest, &len, &secs) != 4) {
    REXLOG_WARN("mem watch: bad NBAJAM_MEM_WATCH '{}'", spec);
    return;
  }
  std::thread([=] {
    const uint64_t t0 = NbaNowMs();
    while (NbaNowMs() - t0 < ms) std::this_thread::sleep_for(std::chrono::milliseconds(100));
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
    REXLOG_INFO("mem watch: watching 0x{:08X} + {} for {} s (guard {})", guest, len, secs,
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
      REXLOG_INFO("mem watch: offset {:3} x{}:{}", key.second, n, chain);
    }
  }).detach();
}
