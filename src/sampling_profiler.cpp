// Sampling profiler for the benchmark (crackdown_bench_profile): while the benchmark records, a host thread suspends
// the main (frame) thread and every other busy thread of the process about every 2 ms, unwinds their stacks with the
// Windows x64 unwinder and resumes them. At the end the samples are symbolized from the PDB (dbghelp) and, per thread,
// the CPU time and the top functions by self time (leaf) and inclusive time are written to <bench_out>.profile.txt.
// Needs no installed tools and no elevation. Nothing is allocated while a target is suspended (it may hold the heap
// lock).

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// after windows.h
#include <dbghelp.h>
#include <mmsystem.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <chrono>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/func.h>

#include "guest_image.h"

#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "winmm.lib")

REXCVAR_DEFINE_BOOL(crackdown_bench_profile, false, "Crackdown",
                    "Testing: sample the busy threads' stacks while the benchmark records (writes <out>.profile.txt)");

namespace crackdown {
namespace {

constexpr int kMaxDepth = 32;
constexpr size_t kMaxSamplesPerThread = 60000;
constexpr size_t kMaxThreads = 16;
constexpr double kBusyThreshold = 0.03;  // share of one core over the calibration window

struct Sample {
  uint8_t depth;
  int64_t ns;  // steady_clock time of the sample
  uint64_t pc[kMaxDepth];
};

struct Target {
  DWORD tid = 0;
  HANDLE handle = nullptr;
  bool main = false;
  std::string name;
  uint64_t cpu_start = 0, cpu_end = 0;
  std::vector<Sample> samples;
  size_t count = 0;
};

std::vector<std::unique_ptr<Target>> g_targets;
std::atomic<bool> g_run{false};
std::thread g_thread;
DWORD g_main_tid = 0;
std::chrono::steady_clock::time_point g_t0, g_t1;
// Slow frames reported by the benchmark (steady_clock ns, start and end); main thread only.
std::vector<std::pair<int64_t, int64_t>> g_spikes;

uint64_t ThreadCpu(HANDLE h) {
  FILETIME c, e, k, u;
  if (!GetThreadTimes(h, &c, &e, &k, &u)) return 0;
  return (uint64_t(k.dwHighDateTime) << 32 | k.dwLowDateTime) + (uint64_t(u.dwHighDateTime) << 32 | u.dwLowDateTime);
}

std::string ThreadName(HANDLE h) {
  PWSTR w = nullptr;
  std::string out;
  if (SUCCEEDED(GetThreadDescription(h, &w)) && w) {
    for (const wchar_t* p = w; *p; ++p) out += (*p < 128) ? char(*p) : '?';
    LocalFree(w);
  }
  return out;
}

// Walks the suspended thread's stack into pc[]; returns the depth. A thread caught mid-prolog or on a stack the
// unwinder cannot read faults inside RtlVirtualUnwind or the frameless step (seen once in a bench run: a read at
// 0x338 in ntdll). SEH ends the walk at that frame instead of taking the game down. Plain data only, so __try is
// allowed here.
int WalkStack(CONTEXT* c, uint64_t* pc) {
  int d = 0;
  __try {
    for (; d < kMaxDepth && c->Rip; ++d) {
      pc[d] = c->Rip;
      DWORD64 image_base = 0;
      PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(c->Rip, &image_base, nullptr);
      if (!fn) {
        if (!c->Rsp || (c->Rsp & 7)) { ++d; break; }
        c->Rip = *reinterpret_cast<const DWORD64*>(c->Rsp);
        c->Rsp += 8;
        continue;
      }
      void* handler_data = nullptr;
      DWORD64 establisher = 0;
      RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, c->Rip, fn, c, &handler_data, &establisher, nullptr);
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return d < kMaxDepth ? d + 1 : d;  // pc[d] was written before the fault
  }
  return d;
}

void SampleOnce(Target& t) {
  if (t.count >= t.samples.size()) return;
  if (SuspendThread(t.handle) == DWORD(-1)) return;
  CONTEXT c{};
  c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
  if (GetThreadContext(t.handle, &c)) {
    Sample& s = t.samples[t.count];
    s.ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    s.depth = uint8_t(WalkStack(&c, s.pc));
    ++t.count;
  }
  ResumeThread(t.handle);
}

// All threads of this process except the sampler, with their CPU time so far.
std::vector<std::unique_ptr<Target>> ListThreads() {
  std::vector<std::unique_ptr<Target>> out;
  const DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snap == INVALID_HANDLE_VALUE) return out;
  THREADENTRY32 te{};
  te.dwSize = sizeof(te);
  for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
    if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
    if (!h) continue;
    auto t = std::make_unique<Target>();
    t->tid = te.th32ThreadID;
    t->handle = h;
    t->main = te.th32ThreadID == g_main_tid;
    t->name = ThreadName(h);
    t->cpu_start = ThreadCpu(h);
    out.push_back(std::move(t));
  }
  CloseHandle(snap);
  return out;
}

void SamplerMain() {
  timeBeginPeriod(1);
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  // Calibrate: which threads are busy?
  auto all = ListThreads();
  const auto c0 = std::chrono::steady_clock::now();
  for (int i = 0; i < 20 && g_run.load(); ++i) Sleep(100);
  const double window = std::chrono::duration<double>(std::chrono::steady_clock::now() - c0).count() * 1e7;
  std::vector<std::pair<double, size_t>> busy;
  for (size_t i = 0; i < all.size(); ++i) {
    const double share = double(ThreadCpu(all[i]->handle) - all[i]->cpu_start) / window;
    if (all[i]->main || share >= kBusyThreshold) busy.push_back({all[i]->main ? 1e9 : share, i});
  }
  std::sort(busy.rbegin(), busy.rend());
  if (busy.size() > kMaxThreads) busy.resize(kMaxThreads);
  for (auto& [share, i] : busy) {
    all[i]->samples.resize(kMaxSamplesPerThread);
    all[i]->cpu_start = ThreadCpu(all[i]->handle);
    g_targets.push_back(std::move(all[i]));
  }
  for (auto& t : all) {
    if (t && t->handle) CloseHandle(t->handle);
  }
  g_t0 = std::chrono::steady_clock::now();
  while (g_run.load(std::memory_order_relaxed)) {
    for (auto& t : g_targets) SampleOnce(*t);
    Sleep(2);
  }
  g_t1 = std::chrono::steady_clock::now();
  for (auto& t : g_targets) t->cpu_end = ThreadCpu(t->handle);
  timeEndPeriod(1);
}

bool IsWait(const std::string& n) {
  return n.find("Wait") != std::string::npos || n.find("Sleep") != std::string::npos ||
         n.find("Delay") != std::string::npos || n.rfind("NtRemoveIoCompletion", 0) == 0 ||
         n.rfind("ZwRemoveIoCompletion", 0) == 0 || n.find("SwitchToThread") != std::string::npos ||
         n.rfind("NtYield", 0) == 0;
}

}  // namespace

void ProfilerStart() {
  if (!REXCVAR_GET(crackdown_bench_profile) || g_run.load()) return;
  g_main_tid = GetCurrentThreadId();
  g_run = true;
  g_thread = std::thread(SamplerMain);
  REXLOG_INFO("[PROFILE] sampling");
}

// A slow frame (start and end as steady_clock times): its samples also go into the "during slow frames" tables.
void ProfilerSpike(std::chrono::steady_clock::time_point start, std::chrono::steady_clock::time_point end) {
  if (!g_run.load(std::memory_order_relaxed) || g_spikes.size() >= 4096) return;
  using std::chrono::duration_cast;
  using std::chrono::nanoseconds;
  g_spikes.emplace_back(duration_cast<nanoseconds>(start.time_since_epoch()).count(),
                        duration_cast<nanoseconds>(end.time_since_epoch()).count());
}

void ProfilerStop(const std::string& out_path) {
  if (!g_run.exchange(false)) return;
  g_thread.join();
  HANDLE process = GetCurrentProcess();
  SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
  SymInitialize(process, nullptr, TRUE);
  std::unordered_map<uint64_t, std::string> name_cache;
  // Recompiled guest functions are named from the image's own host -> guest table, so a build without a PDB (the
  // Release config) still profiles by guest function.
  std::vector<std::pair<uintptr_t, uint32_t>> guest_fns;
  for (const PPCFuncMapping* m = crackdown::SelectedGuest().image->func_mappings; m && m->guest != 0; ++m) {
    guest_fns.emplace_back(reinterpret_cast<uintptr_t>(m->host), uint32_t(m->guest));
  }
  std::sort(guest_fns.begin(), guest_fns.end());
  auto name_of = [&](uint64_t pc) -> const std::string& {
    auto it = name_cache.find(pc);
    if (it != name_cache.end()) return it->second;
    if (!guest_fns.empty() && pc >= guest_fns.front().first && pc < guest_fns.back().first + 0x40000) {
      auto g = std::upper_bound(guest_fns.begin(), guest_fns.end(), std::pair<uintptr_t, uint32_t>(uintptr_t(pc), ~0u));
      if (g != guest_fns.begin()) {
        --g;
        char buf[32];
        std::snprintf(buf, sizeof(buf), "guest sub_%08X", g->second);
        return name_cache.emplace(pc, buf).first->second;
      }
    }
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
    auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    DWORD64 disp = 0;
    std::string name;
    if (SymFromAddr(process, pc, &disp, sym)) {
      name = sym->Name;
    } else {
      HMODULE mod = nullptr;
      char path[MAX_PATH] = "?";
      if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             reinterpret_cast<LPCSTR>(pc), &mod)) {
        GetModuleFileNameA(mod, path, MAX_PATH);
      }
      const char* slash = std::strrchr(path, '\\');
      name = std::string("[") + (slash ? slash + 1 : path) + "]";
    }
    return name_cache.emplace(pc, std::move(name)).first->second;
  };
  auto top = [](const std::unordered_map<std::string, uint64_t>& m, size_t k) {
    std::vector<std::pair<std::string, uint64_t>> v(m.begin(), m.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
    if (v.size() > k) v.resize(k);
    return v;
  };
  const double wall = std::chrono::duration<double>(g_t1 - g_t0).count();
  FILE* f = std::fopen(out_path.c_str(), "wb");
  if (f) {
    std::fprintf(f, "wall=%.1fs, threads sampled=%zu, ~500 Hz each\n", wall, g_targets.size());
    std::fprintf(f, "\n== threads (CPU = share of one core) ==\n");
    for (auto& t : g_targets) {
      std::fprintf(f, "tid %6lu  cpu %5.1f%%  samples %6zu  %s%s\n", t->tid,
                   100.0 * double(t->cpu_end - t->cpu_start) / (wall * 1e7), t->count, t->main ? "[MAIN] " : "",
                   t->name.c_str());
    }
  }
  for (auto& tp : g_targets) {
    Target& t = *tp;
    std::unordered_map<std::string, uint64_t> self, incl, guest;
    size_t busy = 0;
    for (size_t i = 0; i < t.count; ++i) {
      const Sample& s = t.samples[i];
      if (!s.depth) continue;
      const std::string& leaf = name_of(s.pc[0]);
      ++self[leaf];
      if (IsWait(leaf)) continue;  // inclusive and guest tables count running samples only
      ++busy;
      std::unordered_set<std::string> seen;
      bool guest_found = false;
      for (int d = 0; d < s.depth; ++d) {
        const std::string& nm = name_of(s.pc[d]);
        if (seen.insert(nm).second) ++incl[nm];
        if (!guest_found && nm.find("sub_") != std::string::npos) {
          guest_found = true;
          ++guest[nm];
        }
      }
    }
    if (!f) continue;
    std::fprintf(f, "\n\n######## tid %lu %s%s: %zu samples, %zu running ########\n", t.tid, t.main ? "[MAIN] " : "",
                 t.name.c_str(), t.count, busy);
    std::fprintf(f, "\n-- self (leaf, all samples) --\n");
    for (auto& [nm, c] : top(self, 40)) std::fprintf(f, "%6.2f%%  %s\n", 100.0 * c / std::max<size_t>(1, t.count), nm.c_str());
    std::fprintf(f, "\n-- innermost guest function (running samples) --\n");
    for (auto& [nm, c] : top(guest, 40)) std::fprintf(f, "%6.2f%%  %s\n", 100.0 * c / std::max<size_t>(1, busy), nm.c_str());
    std::fprintf(f, "\n-- inclusive (running samples) --\n");
    for (auto& [nm, c] : top(incl, 60)) std::fprintf(f, "%6.2f%%  %s\n", 100.0 * c / std::max<size_t>(1, busy), nm.c_str());

    // The same thread during the benchmark's slow frames only, waits included: what it ran or waited on then.
    if (g_spikes.empty()) continue;
    std::unordered_map<std::string, uint64_t> spike_self, spike_incl;
    size_t in_spike = 0;
    for (size_t i = 0; i < t.count; ++i) {
      const Sample& s = t.samples[i];
      if (!s.depth) continue;
      auto it = std::upper_bound(g_spikes.begin(), g_spikes.end(), std::pair<int64_t, int64_t>(s.ns, INT64_MAX));
      if (it == g_spikes.begin() || s.ns > std::prev(it)->second) continue;
      ++in_spike;
      ++spike_self[name_of(s.pc[0])];
      std::unordered_set<std::string> seen;
      for (int d = 0; d < s.depth; ++d) {
        const std::string& nm = name_of(s.pc[d]);
        if (seen.insert(nm).second) ++spike_incl[nm];
      }
    }
    std::fprintf(f, "\n-- during slow frames (%zu frames, %zu samples): self --\n", g_spikes.size(), in_spike);
    for (auto& [nm, c] : top(spike_self, 30)) std::fprintf(f, "%6.2f%%  %s\n", 100.0 * c / std::max<size_t>(1, in_spike), nm.c_str());
    std::fprintf(f, "\n-- during slow frames: inclusive (waits included) --\n");
    for (auto& [nm, c] : top(spike_incl, 60)) std::fprintf(f, "%6.2f%%  %s\n", 100.0 * c / std::max<size_t>(1, in_spike), nm.c_str());
  }
  g_spikes.clear();
  if (f) std::fclose(f);
  SymCleanup(process);
  REXLOG_INFO("[PROFILE] {} threads -> {}", g_targets.size(), out_path);
  for (auto& t : g_targets) CloseHandle(t->handle);
  g_targets.clear();
}

}  // namespace crackdown

#else
#include <chrono>
#include <string>
namespace crackdown {
void ProfilerStart() {}
void ProfilerStop(const std::string&) {}
void ProfilerSpike(std::chrono::steady_clock::time_point, std::chrono::steady_clock::time_point) {}
}  // namespace crackdown
#endif
