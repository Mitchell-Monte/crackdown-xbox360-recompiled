// Automated benchmark: once the auto-start menu script (crackdown_test_autocoop) has reached the world, the local pad
// runs, strafes, spins the camera, jumps and fires with lock-on; after a warm-up the main-loop frame times are
// recorded for crackdown_bench_seconds, written to crackdown_bench_out (summary) and <out>.csv (per frame), and the
// process exits. Off unless crackdown_bench_seconds > 0.

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <rex/cvar.h>
#include <rex/logging.h>

REXCVAR_DEFINE_INT32(crackdown_bench_seconds, 0, "Crackdown",
                     "Testing: automated benchmark length in seconds once in the world (0 off; needs "
                     "crackdown_test_autocoop to reach the world)");
REXCVAR_DEFINE_INT32(crackdown_bench_warmup, 20, "Crackdown", "Testing: benchmark warm-up seconds before recording");
REXCVAR_DEFINE_STRING(crackdown_bench_out, "bench_result.txt", "Crackdown", "Testing: benchmark summary file");
REXCVAR_DEFINE_INT32(crackdown_bench_teleport_every, 20, "Crackdown", "Testing: repeat the bench teleport every N seconds (0 once)");
REXCVAR_DEFINE_STRING(crackdown_bench_teleport, "", "Crackdown",
                      "Testing: x,y,z the player is moved to when the benchmark starts (empty: stay)");

#if defined(CRACKDOWN_PGO_GENERATE)
extern "C" int __llvm_profile_write_file(void);
#endif

namespace crackdown {
bool AutoCoopFinished();
bool CoopPlayerPosition(int player, float out[3]);
void ProfilerStart();
void ProfilerStop(const std::string& out_path);
void ProfilerSpike(std::chrono::steady_clock::time_point start, std::chrono::steady_clock::time_point end);

namespace {

using Clock = std::chrono::steady_clock;

struct Sample {
  double interval_ms;  // since the previous frame began
  double work_ms;      // this frame's main-loop body (pacing wait excluded)
};

bool g_started = false;
Clock::time_point g_start;
Clock::time_point g_last_frame;
std::vector<Sample> g_samples;
bool g_done = false;
int g_pos_logged = -1;

void LogPosition(const char* when) {
  float p[3];
  if (CoopPlayerPosition(0, p)) {
    REXLOG_INFO("[BENCH] player at {}: {:.1f} {:.1f} {:.1f}", when, p[0], p[1], p[2]);
  } else {
    REXLOG_INFO("[BENCH] player at {}: n/a", when);
  }
}

double Seconds(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double>(b - a).count(); }

void StoreBE16(uint8_t* base, uint32_t addr, uint16_t value) {
  value = std::byteswap(value);
  std::memcpy(base + addr, &value, sizeof(value));
}

double Percentile(std::vector<double> v, double p) {
  if (v.empty()) return 0;
  std::sort(v.begin(), v.end());
  const size_t i = std::min(v.size() - 1, size_t(p * double(v.size() - 1) + 0.5));
  return v[i];
}

void Finish() {
  g_done = true;
  const std::string out = REXCVAR_GET(crackdown_bench_out);
  ProfilerStop(out + ".profile.txt");
  std::vector<double> iv, wk;
  double total = 0;
  for (const Sample& s : g_samples) {
    iv.push_back(s.interval_ms);
    wk.push_back(s.work_ms);
    total += s.interval_ms;
  }
  const double avg_fps = total > 0 ? 1000.0 * double(iv.size()) / total : 0;
  // 1% low: the average FPS of the slowest 1% of frames.
  std::vector<double> sorted = iv;
  std::sort(sorted.rbegin(), sorted.rend());
  const size_t n1 = std::max<size_t>(1, sorted.size() / 100);
  double worst = 0;
  for (size_t i = 0; i < n1 && i < sorted.size(); ++i) worst += sorted[i];
  const double low1 = worst > 0 ? 1000.0 * double(n1) / worst : 0;
  size_t over16 = 0, over33 = 0, over50 = 0;
  for (double v : iv) {
    over16 += v > 16.67;
    over33 += v > 33.34;
    over50 += v > 50.0;
  }
  if (FILE* f = std::fopen(out.c_str(), "wb")) {
    std::fprintf(f,
                 "frames=%zu\nseconds=%.2f\navg_fps=%.2f\nlow1_fps=%.2f\nframe_ms_p50=%.3f\nframe_ms_p99=%.3f\n"
                 "frame_ms_max=%.3f\nwork_ms_avg=%.3f\nwork_ms_p50=%.3f\nwork_ms_p99=%.3f\nspikes_over_16_7ms=%zu\n"
                 "spikes_over_33_3ms=%zu\nspikes_over_50ms=%zu\n",
                 iv.size(), total / 1000.0, avg_fps, low1, Percentile(iv, 0.5), Percentile(iv, 0.99),
                 sorted.empty() ? 0.0 : sorted.front(),
                 wk.empty() ? 0.0 : [&] { double s = 0; for (double v : wk) s += v; return s / double(wk.size()); }(),
                 Percentile(wk, 0.5), Percentile(wk, 0.99), over16, over33, over50);
    std::fclose(f);
  }
  if (FILE* f = std::fopen((out + ".csv").c_str(), "wb")) {
    std::fprintf(f, "interval_ms,work_ms\n");
    for (const Sample& s : g_samples) std::fprintf(f, "%.3f,%.3f\n", s.interval_ms, s.work_ms);
    std::fclose(f);
  }
  REXLOG_INFO("[BENCH] done: {} frames, avg {:.2f} FPS, 1% low {:.2f} FPS -> {}", iv.size(), avg_fps, low1, out);
#if defined(CRACKDOWN_PGO_GENERATE)
  __llvm_profile_write_file();
#endif
#if defined(_WIN32)
  // An instrumented GPU plugin (CRACKDOWN_GPU_PGO=generate) exports its profile flush; TerminateProcess skips it.
  for (const char* name : {"rexgpu-xenos.dll", "rexgpu-xenosrd.dll"}) {
    if (HMODULE gpu = GetModuleHandleA(name)) {
      if (auto flush = reinterpret_cast<int (*)()>(GetProcAddress(gpu, "rexgpu_pgo_flush"))) {
        REXLOG_INFO("[BENCH] GPU plugin profile flush: {}", flush());
      }
    }
  }
  TerminateProcess(GetCurrentProcess(), 0);
#else
  std::_Exit(0);
#endif
}

}  // namespace

// Once per benchmark, right after it starts: the teleport target, taken by the retail checksum step (it has a guest
// context to call the character's SetPosition with).
bool BenchTakeTeleport(float out[3]) {
  static int last = -1;
  if (!g_started || g_done) return false;
  const int every = REXCVAR_GET(crackdown_bench_teleport_every);
  const int slot = every > 0 ? int(Seconds(g_start, Clock::now()) / every) : 0;
  if (slot == last) return false;
  last = slot;
  const std::string s = REXCVAR_GET(crackdown_bench_teleport);
  return !s.empty() && std::sscanf(s.c_str(), "%f,%f,%f", &out[0], &out[1], &out[2]) == 3;
}

bool BenchRunning() { return REXCVAR_GET(crackdown_bench_seconds) > 0 && g_started && !g_done; }

// Called from the main loop with the time the frame's body took.
void BenchFrame(double work_ms) {
  if (REXCVAR_GET(crackdown_bench_seconds) <= 0 || g_done) return;
  const Clock::time_point now = Clock::now();
  if (!g_started) {
    if (!AutoCoopFinished()) return;
    g_started = true;
    g_start = now;
    g_last_frame = now;
    REXLOG_INFO("[BENCH] in the world: warm-up {} s, then {} s recorded", REXCVAR_GET(crackdown_bench_warmup),
                REXCVAR_GET(crackdown_bench_seconds));
    return;
  }
  const double t = Seconds(g_start, now);
  const double interval = Seconds(g_last_frame, now) * 1000.0;
  const Clock::time_point frame_start = g_last_frame;
  g_last_frame = now;
  const double warm = REXCVAR_GET(crackdown_bench_warmup);
  if (int(t / 15.0) != g_pos_logged) {
    g_pos_logged = int(t / 15.0);
    LogPosition(std::to_string(int(t)).c_str());
  }
  if (t < warm) return;
  if (g_samples.empty()) {
    g_samples.reserve(20000);
    ProfilerStart();
  }
  g_samples.push_back({interval, work_ms});
  if (interval > 40.0) ProfilerSpike(frame_start, now);
  if (t >= warm + REXCVAR_GET(crackdown_bench_seconds)) Finish();
}

// The scripted pad while the benchmark runs: time-based so it plays the same at any frame rate.
void BenchInput(uint8_t* base, uint32_t state) {
  if (!BenchRunning()) return;
  const double t = Seconds(g_start, Clock::now());
  const uint32_t g = state + 4;  // XINPUT_GAMEPAD inside the state
  // Deterministic as possible: stand at the teleport spot (re-teleported every crackdown_bench_teleport_every s), spin
  // the camera at full speed, alternating direction every 6 s with a slow pitch sweep, jump every 2.5 s, no weapons
  // (explosions and fleeing traffic made runs differ by +-30%).
  StoreBE16(base, g, std::fmod(t, 2.5) < 0.12 ? 0x1000 : 0);  // A: jump
  base[g + 2] = 0;
  base[g + 3] = 0;
  StoreBE16(base, g + 4, 0);
  StoreBE16(base, g + 6, 0);
  StoreBE16(base, g + 8, uint16_t(int16_t(std::fmod(t, 12.0) < 6.0 ? 32000 : -32000)));
  StoreBE16(base, g + 10, uint16_t(int16_t(std::sin(t * 0.8) * 9000.0)));
}

}  // namespace crackdown
