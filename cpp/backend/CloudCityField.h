// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace cloud_city {
// Fine district lighting and a wider atmospheric halo, in world coordinates.
// Layout matches the private tail of volumetric_clouds_v5.comp's camera block.
struct Field {
  float origins[4]{};
  uint32_t rgb[32 * 32 + 16 * 16]{};
};
static_assert(sizeof(Field) == 5136);

template<int N, int Radius, class Lights>
void buildLayer(const Lights &lights, double x, double z, float cell,
                float sigma, float knee, float *origin, uint32_t *pixels) {
  origin[0] = float(std::floor(x / cell)) - (N / 2 - 1);
  origin[1] = float(std::floor(z / cell)) - (N / 2 - 1);
  float flux[N][N][3]{}, temp[N][N][3]{};
  for (const auto &l : lights) {
    float u = l.posX / cell - origin[0], v = l.posZ / cell - origin[1];
    if (!(u > -1 && u < N && v > -1 && v < N)) continue;
    float rgb[] = {l.fluxR, l.fluxG, l.fluxB};
    float peak = std::max({rgb[0], rgb[1], rgb[2], 120.f});
    int ix = int(std::floor(u)), iz = int(std::floor(v));
    for (int j = std::max(0, iz); j <= std::min(N-1, iz+1); ++j)
      for (int i = std::max(0, ix); i <= std::min(N-1, ix+1); ++i) {
        float w = (1 - std::abs(u-i)) * (1 - std::abs(v-j)) * (120.f / peak);
        for (int c = 0; c < 3; ++c)
          flux[j][i][c] += w * std::max(0.f, rgb[c]);
      }
  }

  // Separable Gaussian, evaluated only when the LOD light list changes.
  float kernel[Radius + 1], sum = 0;
  for (int d = 0; d <= Radius; ++d) {
    kernel[d] = std::exp(-float(d*d) / (2*sigma*sigma));
    sum += kernel[d] * (d ? 2.f : 1.f);
  }
  for (float &k : kernel) k /= sum;
  for (int y = 0; y < N; ++y)
    for (int i = 0; i < N; ++i)
      for (int j = std::max(0, i-Radius); j <= std::min(N-1, i+Radius); ++j)
        for (int c = 0; c < 3; ++c)
          temp[y][i][c] += kernel[std::abs(i-j)] * flux[y][j][c];

  for (int y = 0; y < N; ++y)
    for (int i = 0; i < N; ++i) {
      float rgb[3]{};
      for (int j = std::max(0, y-Radius); j <= std::min(N-1, y+Radius); ++j)
        for (int c = 0; c < 3; ++c)
          rgb[c] += kernel[std::abs(y-j)] * temp[j][i][c];
      // Shared compression preserves hue. Square-root encoding retains dim tails.
      float scale = 1.f / (knee + std::max({rgb[0], rgb[1], rgb[2]}));
      uint32_t packed = 0;
      for (int c = 0; c < 3; ++c)
        packed |= uint32_t(255.f * std::sqrt(rgb[c] * scale) + .5f) << (8*c);
      pixels[y*N+i] = packed;
    }
}

template<class Lights>
Field build(const Lights &lights, double x, double z) {
  Field field;
  buildLayer<32, 3>(lights, x, z, 512.f, 1.1f, 3800.f, field.origins, field.rgb);
  buildLayer<16, 6>(lights, x, z, 2048.f, 2.f, 44000.f, field.origins+2, field.rgb+1024);
  return field;
}
} // namespace cloud_city
