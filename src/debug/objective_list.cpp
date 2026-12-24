// See objective_list.h. Reads only; a script may step on while it is read.
#include "debug/objective_list.h"

#include <algorithm>
#include <vector>

#include <fmt/format.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "guest_memory.h"
#include "world/objective_steps.h"

namespace objective_list {
namespace {

uint32_t Read(uint32_t a) {
  if (!guest_memory::Readable(a, 4)) return 0;
  const uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

std::string NameOfStep(uint32_t step) {
  if (!step) return "finished";
  const char* name = objective_steps::NameOf(Read(step));
  return name ? name : fmt::format("vtable {:08X}", Read(step));
}

// A step in words: its class, then its own data (+8..), and what is inside a
// boolean / a branch.
void Describe(uint32_t step, uint32_t current, int depth, std::string& out, int& n) {
  for (int i = 0; step && i < 256; ++i, step = Read(step + 4)) {
    out += fmt::format("{}{}{:3} {:08X} {}", std::string(size_t(depth) * 4, ' '), step == current ? "=>" : "  ", n++, step,
                       NameOfStep(step));
    for (uint32_t w = 8; w < 0x28; w += 4) out += fmt::format(" {:08X}", Read(step + w));
    out += '\n';
    const uint32_t vt = Read(step);
    if (vt == objective_steps::kIfThenElse) {
      Describe(Read(step + 0x10), Read(step + 0x18), depth + 1, out, n);
      out += fmt::format("{}    else\n", std::string(size_t(depth) * 4, ' '));
      Describe(Read(step + 0x14), Read(step + 0x18), depth + 1, out, n);
    }
    const char* name = objective_steps::NameOf(vt);
    if (name && std::string_view(name).starts_with("CBoolean")) {
      for (uint32_t w : {8u, 12u}) {
        const uint32_t inner = Read(step + w);
        if (inner >= 0x40000000 && objective_steps::NameOf(Read(inner))) {
          out += fmt::format("{}       {:08X} {}", std::string(size_t(depth) * 4, ' '), inner, NameOfStep(inner));
          for (uint32_t k = 8; k < 0x28; k += 4) out += fmt::format(" {:08X}", Read(inner + k));
          out += '\n';
        }
      }
    }
  }
}

}  // namespace

std::string Report(const std::string& filter) {
  const uint32_t manager = Read(Read(0x8259B190) + 68);
  if (Read(manager) != objective_steps::kManagerVtable) return "no level scripts now\n";
  std::vector<std::pair<std::string, std::string>> lines;
  const uint32_t alone = Read(manager + 0x68);
  auto add = [&](uint32_t objective, const char* where) {
    if (Read(objective) != objective_steps::kObjectiveVtable) return;
    const std::string name = fmt::format("{:08X}{:08X}", Read(objective + 8), Read(objective + 12));
    if (!filter.empty() && name.rfind(filter, 0) != 0) return;
    const uint32_t current = Read(objective + 0x14);
    int at = 0, count = 0;
    for (uint32_t s = Read(objective + 0x10); s && count < 256; s = Read(s + 4), ++count) {
      if (s == current) at = count;
    }
    std::string text = fmt::format("{} {:08X} {} step {}/{} {} flags {:02X}\n", name, objective, where,
                                   current ? std::to_string(at) : "-", count, NameOfStep(current),
                                   Read(objective + 0x1C) >> 24);
    if (!filter.empty()) {
      int n = 0;
      Describe(Read(objective + 0x10), current, 0, text, n);
    }
    lines.emplace_back(name, text);
  };
  if (alone) add(alone, "ALONE");
  for (const auto& [list, where] : {std::pair{0x30u, "run"}, std::pair{0x70u, "started"}}) {
    const uint32_t begin = Read(manager + list), end = Read(manager + list + 4);
    for (uint32_t a = begin; a && a < end && a < begin + 4 * 2048; a += 4) add(Read(a), where);
  }
  std::sort(lines.begin(), lines.end());
  std::string out;
  for (const auto& [name, text] : lines) out += text;
  return out.empty() ? "none\n" : out;
}

}  // namespace objective_list
