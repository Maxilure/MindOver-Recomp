// decomp/skinning_simd.inc -- several vertices at once (included TWICE by
// skinning.cpp, "SEVERAL VERTICES AT ONCE" there): once for CPUs with FMA (8
// floats), once for CPUs with AVX only (4 doubles holding float values).
// The includer defines, in its own namespace:
//   SIMD_FN / SIMD_INLINE   the instruction sets this copy may use
//   V, Half                 a register of kLanes values / of 4 floats
//   Join4 / Join8           4-float pieces -> V;  Madd, Mul, Add, Sub, ...

// 16 big-endian bytes = 4 floats, and back.
SIMD_INLINE __m128 Row(const uint8_t* p) {
  const __m128i swap = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
  return _mm_castsi128_ps(_mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)), swap));
}
SIMD_INLINE void StoreRow(uint8_t* p, __m128 v) {
  const __m128i swap = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(p), _mm_shuffle_epi8(_mm_castps_si128(v), swap));
}
// Three floats per vertex for 4 vertices, 12 bytes apart = 48 contiguous
// bytes: a = x0 y0 z0 x1, b = y1 z1 x2 y2, c = z2 x3 y3 z3, split into x y z by
// two blends and a shuffle each; StoreFour = the same backwards.
SIMD_INLINE void LoadFour(const uint8_t* p, __m128& x, __m128& y, __m128& z) {
  const __m128 a = Row(p), b = Row(p + 16), c = Row(p + 32);
  const __m128 nx = _mm_blend_ps(_mm_blend_ps(a, b, 0x4), c, 0x2);  // a0 c1 b2 a3
  const __m128 ny = _mm_blend_ps(_mm_blend_ps(a, b, 0x9), c, 0x4);  // b0 a1 c2 b3
  const __m128 nz = _mm_blend_ps(_mm_blend_ps(a, b, 0x2), c, 0x9);  // c0 b1 a2 c3
  x = _mm_shuffle_ps(nx, nx, _MM_SHUFFLE(1, 2, 3, 0));  // a0 a3 b2 c1
  y = _mm_shuffle_ps(ny, ny, _MM_SHUFFLE(2, 3, 0, 1));  // a1 b0 b3 c2
  z = _mm_shuffle_ps(nz, nz, _MM_SHUFFLE(3, 0, 1, 2));  // a2 b1 c0 c3
}
SIMD_INLINE void StoreFour(uint8_t* p, __m128 x, __m128 y, __m128 z) {
  const __m128 nx = _mm_shuffle_ps(x, x, _MM_SHUFFLE(1, 2, 3, 0));  // x0 x3 x2 x1
  const __m128 ny = _mm_shuffle_ps(y, y, _MM_SHUFFLE(2, 3, 0, 1));  // y1 y0 y3 y2
  const __m128 nz = _mm_shuffle_ps(z, z, _MM_SHUFFLE(3, 0, 1, 2));  // z2 z1 z0 z3
  StoreRow(p, _mm_blend_ps(_mm_blend_ps(nx, ny, 0x2), nz, 0x4));       // x0 y0 z0 x1
  StoreRow(p + 16, _mm_blend_ps(_mm_blend_ps(ny, nz, 0x2), nx, 0x4));  // y1 z1 x2 y2
  StoreRow(p + 32, _mm_blend_ps(_mm_blend_ps(nz, nx, 0x2), ny, 0x4));  // z2 x3 y3 z3
}

struct Vec {
  V x, y, z;
};
SIMD_INLINE Vec Load3(const uint8_t* p) {
  __m128 x[2], y[2], z[2];
  for (int h = 0; h < kLanes / 4; ++h) LoadFour(p + 48 * h, x[h], y[h], z[h]);
  return {Join(x), Join(y), Join(z)};
}
SIMD_INLINE void Store3(uint8_t* p, const Vec& v) {
  for (int h = 0; h < kLanes / 4; ++h) StoreFour(p + 48 * h, Part(v.x, h), Part(v.y, h), Part(v.z, h));
}

// m[k] = element k of each lane's matrix, from the piece's converted bones.
struct Matrices {
  V m[16];
};
SIMD_INLINE void Gather(const float* const bone[kLanes], Matrices& out) {
  for (int r = 0; r < 4; ++r) {
    __m128 c0[2], c1[2], c2[2], c3[2];
    for (int h = 0; h < kLanes / 4; ++h) {
      __m128 a = _mm_load_ps(bone[4 * h] + 4 * r), b = _mm_load_ps(bone[4 * h + 1] + 4 * r);
      __m128 c = _mm_load_ps(bone[4 * h + 2] + 4 * r), d = _mm_load_ps(bone[4 * h + 3] + 4 * r);
      _MM_TRANSPOSE4_PS(a, b, c, d);
      c0[h] = a, c1[h] = b, c2[h] = c, c3[h] = d;
    }
    out.m[4 * r + 0] = Join(c0);
    out.m[4 * r + 1] = Join(c1);
    out.m[4 * r + 2] = Join(c2);
    out.m[4 * r + 3] = Join(c3);
  }
}

// Direction(): x = fma(in.x, m0, fma(in.z, m8, in.y * m4)), y with m1 m9 m5, z m2 m10 m6.
SIMD_INLINE void Directions(const Matrices& M, const uint8_t* in, uint8_t* out) {
  const V* m = M.m;
  const Vec v = Load3(in);
  Store3(out, {Madd(v.x, m[0], Madd(v.z, m[8], Mul(v.y, m[4]))), Madd(v.x, m[1], Madd(v.z, m[9], Mul(v.y, m[5]))),
               Madd(v.x, m[2], Madd(v.z, m[10], Mul(v.y, m[6])))});
}
// Transform(), TransformBlendAB() and TransformBlendC(): the same products and
// the same fusing pairs in all three, only spelled in another order.
SIMD_INLINE Vec Moved(const Matrices& M, const Vec& p) {
  const V* m = M.m;
  const V x = Madd(p.x, m[0], Madd(m[4], p.y, Mul(m[8], p.z)));
  const V y = Madd(m[9], p.z, Madd(m[1], p.x, Mul(m[5], p.y)));
  const V z = Madd(m[10], p.z, Madd(m[2], p.x, Mul(m[6], p.y)));
  return {Add(x, m[12]), Add(y, m[13]), Add(z, m[14])};
}

SIMD_FN void Skin(uint8_t* base, uint32_t record, uint32_t matrices_object, uint32_t palette_object,
                  uint32_t box_out) {
  float min[3], max[3];
  StartBox(base, min, max);
  const Io io = ReadIo(base, record, matrices_object, palette_object);
  uint32_t i = 0;
  if (io.count >= uint32_t(kLanes) && !SkinOverlaps(io)) {
    // THE BONES, converted once each (a piece has a few dozen, its vertices
    // name them over and over): by palette slot, when a vertex first asks.
    alignas(32) float bones[256][16];
    uint64_t have[4] = {};
    const auto bone = [&](uint8_t slot) SIMD_FN -> const float* {
      uint64_t& word = have[slot >> 6];
      const uint64_t bit = uint64_t(1) << (slot & 63);
      if (!(word & bit)) {
        word |= bit;
        const uint8_t* p = io.Bone(slot).p;
        for (int r = 0; r < 4; ++r) _mm_store_ps(bones[slot] + 4 * r, Row(p + 16 * r));
      }
      return bones[slot];
    };
    const V one = Splat(1.0f);
    V low[3] = {Splat(min[0]), Splat(min[1]), Splat(min[2])}, high[3] = {Splat(max[0]), Splat(max[1]), Splat(max[2])};
    for (; i + kLanes <= io.count; i += kLanes) {
      const size_t v = size_t(i) * 12;
      const uint8_t* s = io.slots + 4 * size_t(i);
      const float* b0[kLanes];
      for (int l = 0; l < kLanes; ++l) b0[l] = bone(s[4 * l]);
      Matrices m;
      Gather(b0, m);
      if (io.nrm_in) Directions(m, io.nrm_in + v, io.nrm_out + v);
      if (io.bin_in) Directions(m, io.bin_in + v, io.bin_out + v);
      if (io.tan_in) Directions(m, io.tan_in + v, io.tan_out + v);
      const Vec p = Load3(io.pos_in + v);
      const Vec w = io.weights ? Load3(io.weights + v) : Vec{one, one, one};
      const Vec t = Moved(m, p);
      Vec o{Mul(t.x, w.x), Mul(t.y, w.x), Mul(t.z, w.x)};
      const V blend = NotEqual(w.x, one);  // (not a number blends too, like fcmpu + beq)
      if (const int mask = Mask(blend)) {
        // Bones 1-3 of the blending lanes (bone 0 stands in for the others:
        // their results are thrown away, and their slots may hold anything).
        const V w3 = Sub(one, Add(Add(w.z, w.y), w.x));
        const V* const weight[3] = {&w.y, &w.z, &w3};
        Vec sum = o;
        for (int k = 0; k < 3; ++k) {
          const float* bk[kLanes];
          for (int l = 0; l < kLanes; ++l) bk[l] = (mask >> l & 1) ? bone(s[4 * l + 1 + k]) : b0[l];
          Gather(bk, m);
          const Vec q = Moved(m, p);
          sum = {Madd(q.x, *weight[k], sum.x), Madd(q.y, *weight[k], sum.y), Madd(q.z, *weight[k], sum.z)};
        }
        o = {Choose(o.x, sum.x, blend), Choose(o.y, sum.y, blend), Choose(o.z, sum.z, blend)};
      }
      // The box: max / min with the new value first = a NaN keeps the old bound.
      const V* const c[3] = {&o.x, &o.y, &o.z};
      for (int k = 0; k < 3; ++k) {
        high[k] = Max(*c[k], high[k]);
        low[k] = Min(*c[k], low[k]);
      }
      Store3(io.pos_out + v, o);
    }
    for (int k = 0; k < 3; ++k) {
      for (int h = 0; h < kLanes / 4; ++h) {
        alignas(16) float lo[4], hi[4];
        _mm_store_ps(lo, Part(low[k], h));
        _mm_store_ps(hi, Part(high[k], h));
        for (int l = 0; l < 4; ++l) {
          min[k] = lo[l] < min[k] ? lo[l] : min[k];
          max[k] = hi[l] > max[k] ? hi[l] : max[k];
        }
      }
    }
  }
  for (; i < io.count; ++i) Vertex(io, i, min, max);
  StoreBox(base, box_out, min, max);
}
