// =============================================================================
// debug/guest_stack.cpp -- see guest_stack.h
// =============================================================================
#include "debug/guest_stack.h"

#include <algorithm>
#include <atomic>
#include <cstdio>

#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "guest_memory.h"

#if defined(__linux__)
#include <sys/uio.h>
#include <unistd.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace guest_stack {
namespace {
std::atomic<uint8_t*> g_membase{nullptr};

// The game's code (0x820B0000-0x824D0000, docs/findings/01): return addresses outside it are
// garbage in a frame, not a caller.
constexpr uint32_t kCodeStart = 0x820B0000;
constexpr uint32_t kCodeEnd = 0x824D0000;
}  // namespace

void SetMembase(uint8_t* base) { g_membase = base; }

bool SafeRead(uint32_t guest_address, void* out, size_t n) {
#if defined(__linux__)
  uint8_t* base = g_membase.load();
  if (!base || guest_address < 0x1000 || guest_address + n < guest_address) return false;
  iovec local{out, n};
  iovec remote{GuestPtr(base, guest_address), n};
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == ssize_t(n);
#elif defined(_WIN32)
  uint8_t* base = g_membase.load();
  if (!base || guest_address < 0x1000 || guest_address + n < guest_address) return false;
  SIZE_T got = 0;
  return ReadProcessMemory(GetCurrentProcess(), GuestPtr(base, guest_address), out, n, &got) && got == n;
#else
  (void)guest_address, (void)out, (void)n;
  return false;
#endif
}

bool SafeRead32(uint32_t guest_address, uint32_t* value) {
  uint8_t b[4];
  if (!SafeRead(guest_address, b, 4)) return false;
  *value = uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3];
  return true;
}

int Callers(uint32_t r1, uint32_t* out, int max) {
  int n = 0;
  uint32_t sp = r1;
  // 64 frames at most, and a chain must go UP the stack (frames below are
  // newer): anything else is a broken chain, stop there.
  for (int frame = 0; frame < 64 && n < max; ++frame) {
    uint32_t chain = 0, lr = 0;
    if (!SafeRead32(sp, &chain) || chain <= sp || chain - sp > 0x100000) break;
    if (SafeRead32(chain - 8, &lr) && lr >= kCodeStart && lr < kCodeEnd) out[n++] = lr;
    sp = chain;
  }
  return n;
}

uint32_t FunctionContaining(uint32_t guest_address) {
  // The generated table (crash_mom_init.cpp) is sorted by guest address and
  // ends with { 0, nullptr }.
  static const size_t count = [] {
    size_t n = 0;
    while (PPCFuncMappings[n].host) ++n;
    return n;
  }();
  const PPCFuncMapping* begin = PPCFuncMappings;
  const PPCFuncMapping* it = std::upper_bound(
      begin, begin + count, guest_address,
      [](uint32_t a, const PPCFuncMapping& m) { return a < m.guest; });
  if (it == begin || guest_address < kCodeStart || guest_address >= kCodeEnd) return 0;
  return uint32_t((it - 1)->guest);
}

uint32_t FunctionAtHost(const void* host) {
  for (const PPCFuncMapping* m = PPCFuncMappings; m->host; ++m) {
    if (reinterpret_cast<const void*>(m->host) == host) return uint32_t(m->guest);
  }
  return 0;
}

void Report(const PPCContext& ctx, void (*line)(const char* text)) {
  char text[256];
  const uint32_t r[32] = {
      ctx.r0.u32,  ctx.r1.u32,  ctx.r2.u32,  ctx.r3.u32,  ctx.r4.u32,  ctx.r5.u32,  ctx.r6.u32,  ctx.r7.u32,
      ctx.r8.u32,  ctx.r9.u32,  ctx.r10.u32, ctx.r11.u32, ctx.r12.u32, ctx.r13.u32, ctx.r14.u32, ctx.r15.u32,
      ctx.r16.u32, ctx.r17.u32, ctx.r18.u32, ctx.r19.u32, ctx.r20.u32, ctx.r21.u32, ctx.r22.u32, ctx.r23.u32,
      ctx.r24.u32, ctx.r25.u32, ctx.r26.u32, ctx.r27.u32, ctx.r28.u32, ctx.r29.u32, ctx.r30.u32, ctx.r31.u32};
  std::snprintf(text, sizeof(text), "Game registers (lr %08X  ctr %08X):\n", uint32_t(ctx.lr), ctx.ctr.u32);
  line(text);
  for (int i = 0; i < 32; i += 8) {
    int n = 0;
    for (int k = i; k < i + 8; ++k) {
      n += std::snprintf(text + n, sizeof(text) - size_t(n), "  r%-2d %08X", k, r[k]);
    }
    std::snprintf(text + n, sizeof(text) - size_t(n), "\n");
    line(text);
  }
  uint32_t callers[24];
  const int count = Callers(ctx.r1.u32, callers, 24);
  line("Game call stack (return addresses, innermost first; lr = the last call made):\n");
  for (int i = 0; i < count; ++i) {
    const uint32_t fn = FunctionContaining(callers[i]);
    if (fn) {
      std::snprintf(text, sizeof(text), "  #%-2d %08X  (sub_%08X+0x%X)\n", i, callers[i], fn, callers[i] - fn);
    } else {
      std::snprintf(text, sizeof(text), "  #%-2d %08X\n", i, callers[i]);
    }
    line(text);
  }
  line("What the registers point at (64 bytes each, as the game sees them):\n");
  for (int i = 0; i < 32; ++i) {
    // (r1 = the stack, r13 = the game's thread block; code and small numbers
    // are no objects; an address already shown isn't shown again.)
    if (i == 1 || i == 13 || r[i] < 0x10000 || (r[i] >= kCodeStart && r[i] < kCodeEnd)) continue;
    bool shown = false;
    for (int k = 0; k < i; ++k) shown = shown || (k != 1 && k != 13 && r[k] == r[i]);
    uint8_t b[64];
    if (shown || !SafeRead(r[i], b, sizeof(b))) continue;
    int n = std::snprintf(text, sizeof(text), "  r%-2d %08X:", i, r[i]);
    for (int k = 0; k < 64; k += 4) {
      n += std::snprintf(text + n, sizeof(text) - size_t(n), " %02X%02X%02X%02X", b[k], b[k + 1], b[k + 2], b[k + 3]);
    }
    std::snprintf(text + n, sizeof(text) - size_t(n), "\n");
    line(text);
  }
}

}  // namespace guest_stack
