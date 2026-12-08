// crackdown - ReXGlue Recompiled Project

#include "crackdown_app.h"

#if defined(CRACKDOWN_PGO_GENERATE)
#include <chrono>
#include <thread>

// Instrumented (PGO generate) builds: the game can leave through ExitProcess/TerminateProcess, which skips the
// profile runtime's exit hook, so the counters are written every 30 s instead (each write is a full profile).
extern "C" int __llvm_profile_write_file(void);
namespace {
const bool g_pgo_flush_started = [] {
  std::thread([] {
    for (;;) {
      std::this_thread::sleep_for(std::chrono::seconds(30));
      __llvm_profile_write_file();
    }
  }).detach();
  return true;
}();
}  // namespace
#endif

REX_DEFINE_APP(crackdown, CrackdownApp::Create)
