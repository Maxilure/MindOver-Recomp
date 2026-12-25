// =============================================================================
// native/guest_picture.cpp -- see guest_picture.h
// =============================================================================
#include "guest_picture.h"

#include <cstring>

#include <rex/graphics/xenos.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../guest_memory.h"

namespace native {

bool MakeGuestPicture(uint32_t width, uint32_t height, const uint8_t* rgba, GuestTexture* out) {
  using namespace rex::graphics;
  auto* memory = rex::system::kernel_memory();
  const uint32_t row = (width * 4 + 255) & ~255u;  // linear rows: 256-byte aligned (xenos.h)
  const uint32_t address = memory ? memory->SystemHeapAlloc(row * height, 0x1000) : 0;
  if (!address) return false;
  uint8_t* to = GuestPtr(memory->virtual_membase(), address);
  for (uint32_t y = 0; y < height; ++y) std::memcpy(to + size_t(y) * row, rgba + size_t(y) * width * 4, size_t(width) * 4);
  xenos::xe_gpu_texture_fetch_t f{};
  f.type = xenos::FetchConstantType::kTexture;
  f.clamp_x = f.clamp_y = f.clamp_z = xenos::ClampMode::kClampToEdge;
  f.pitch = (row / 4) >> 5;  // texels / 32
  f.tiled = 0;
  f.format = xenos::TextureFormat::k_8_8_8_8;
  f.endianness = xenos::Endian::kNone;  // bytes R G B A as written
  f.base_address = address >> 12;
  f.size_2d.width = width - 1;
  f.size_2d.height = height - 1;
  f.swizzle = 0 | (1 << 3) | (2 << 6) | (3 << 9);  // X Y Z W = R G B A
  f.mip_min_level = 0;
  f.mip_max_level = 0;
  f.dimension = xenos::DataDimension::k2DOrStacked;
  out->fetch = {f.dword_0, f.dword_1, f.dword_2, f.dword_3, f.dword_4, f.dword_5};
  return true;
}

}  // namespace native
