/*
 *  (c) 2026, wilddolphin2025
 *  For WebRTCsays.ai project
 */
#include "signaling_log.h"

#include <cstdio>
#include <mutex>

#if defined(__APPLE__)
#include <os/log.h>
#endif

namespace {
// Leaked on purpose: no exit-time destructor.
std::mutex& Mu() {
  static std::mutex* mu = new std::mutex;
  return *mu;
}
DirectSignalingLogCallback g_cb = nullptr;
void* g_ctx = nullptr;
}  // namespace

extern "C" void DirectSetSignalingLogCallback(DirectSignalingLogCallback callback,
                                              void* ctx) {
  std::lock_guard<std::mutex> lock(Mu());
  g_cb = callback;
  g_ctx = ctx;
}

extern "C" void DirectPublicLog(const char* text) {
  if (!text) return;
#if defined(__APPLE__)
  static os_log_t log = os_log_create("ai.cetacall.direct", "ice");
  os_log(log, "%{public}s", text);
#endif
  std::fprintf(stderr, "[diag] %s\n", text);
  DirectSignalingLog("diag", text);
}

void DirectSignalingLog(const char* event, const std::string& text) {
  DirectSignalingLogCallback cb;
  void* ctx;
  {
    std::lock_guard<std::mutex> lock(Mu());
    cb = g_cb;
    ctx = g_ctx;
  }
  if (cb) cb(ctx, event, text.c_str());
}
