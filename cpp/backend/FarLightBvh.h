// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#pragma once
// CPU-side Compressed 8-Wide Light BVH (CWBVH-8 quantized AABBs + flux + maxRadius).
// Included by FarVoxelRt.cpp after FarNightLightGpu is defined.
//
// Combines:
//   - Cache-linear in-place 8-bin flux-weighted SAOH binary BVH (single-pass 3-axis binning)
//   - Greedy wide collapse into 8-wide nodes with HPG'17 8-bit local plane quantization
//   - Per-child conservative max cutoff radius (uint16 in 0.25m units) for zero-bias pruning
//   - Depth-first contiguous leaf light reordering for single-cacheline leaf evaluation

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace far_light_bvh {

static constexpr uint32_t kMaxLeafLights = 4u;
static constexpr uint32_t kMaxLightBvhNodes = 49152u;
static constexpr uint32_t kSahBins = 8u;

struct alignas(16) FarLightBvhNode8Gpu {
  // hdr0 (16 B): quantized frame origin + packed exponents & internal mask
  float originX;
  float originY;
  float originZ;
  uint32_t expImask; // [0..7]=ex, [8..15]=ey, [16..23]=ez, [24..31]=imask

  // hdr1 (16 B): contiguous child/light base indices + per-child 8-bit meta
  //   empty:    meta == 0
  //   internal: (imask & (1<<c)) != 0, childIdx = childBaseIdx + (meta - 1)
  //   leaf:     (imask & (1<<c)) == 0 && meta != 0,
  //             count = meta >> 5 (1..4), first = lightBaseIdx + (meta & 31)
  uint32_t childBaseIdx;
  uint32_t lightBaseIdx;
  uint32_t meta0; // slots 0..3
  uint32_t meta1; // slots 4..7

  // qX, qY, qZ (48 B = 3 x uvec4): 8-bit conservative child AABB planes
  uint32_t qLoX0, qLoX1, qHiX0, qHiX1;
  uint32_t qLoY0, qLoY1, qHiY0, qHiY1;
  uint32_t qLoZ0, qLoZ1, qHiZ0, qHiZ1;

  // flux0, flux1 (32 B = 2 x vec4): float32 per-child total luminance flux
  float flux[8];

  // maxRPacked (16 B = 1 x uvec4): 8 x uint16 in 0.25m units (ceil(maxR * 4))
  uint32_t maxRPacked[4];
};
static_assert(sizeof(FarLightBvhNode8Gpu) == 128u,
              "FarLightBvhNode8Gpu must be exactly 128 bytes");

struct Aabb {
  float minX, minY, minZ;
  float maxX, maxY, maxZ;

  static Aabb empty() {
    constexpr float inf = std::numeric_limits<float>::max();
    return {inf, inf, inf, -inf, -inf, -inf};
  }
  inline void grow(float x, float y, float z) {
    if (x < minX) minX = x;
    if (y < minY) minY = y;
    if (z < minZ) minZ = z;
    if (x > maxX) maxX = x;
    if (y > maxY) maxY = y;
    if (z > maxZ) maxZ = z;
  }
  inline void grow(const Aabb &o) {
    if (o.minX < minX) minX = o.minX;
    if (o.minY < minY) minY = o.minY;
    if (o.minZ < minZ) minZ = o.minZ;
    if (o.maxX > maxX) maxX = o.maxX;
    if (o.maxY > maxY) maxY = o.maxY;
    if (o.maxZ > maxZ) maxZ = o.maxZ;
  }
  inline float halfArea() const {
    const float dx = (maxX > minX ? maxX - minX : 0.0f) + 1.0f;
    const float dy = (maxY > minY ? maxY - minY : 0.0f) + 1.0f;
    const float dz = (maxZ > minZ ? maxZ - minZ : 0.0f) + 1.0f;
    return dx * dy + dy * dz + dz * dx;
  }
};

struct Prim {
  float x, y, z;
  float radius;
  float flux;
  uint32_t origIdx;
};

struct BinNode {
  Aabb box;
  float flux;
  float maxR;
  uint32_t first; // index into prims_[] (leaf) or left child (internal)
  uint32_t count; // > 0 => leaf, 0 => internal (right = first + 1)
};

class Builder {
  std::vector<Prim> prims_;
  std::vector<BinNode> binNodes_;

  struct BuildRange {
    uint32_t nodeIdx;
    uint32_t first;
    uint32_t count;
  };
  std::vector<BuildRange> buildStack_;

  struct CollapseTask {
    uint32_t wideIdx;
    uint32_t binIdx;
    uint32_t depth;
  };
  std::vector<CollapseTask> collapseQueue_;

  static inline uint8_t computeGridExponent(float pMin, float pMax, float &outScale) {
    const float extent = pMax - pMin;
    if (extent <= 1.0e-6f) {
      outScale = 9.53674316e-7f; // 2^-20
      return 107u;               // 127 - 20
    }
    const float step = extent * (1.0f / 255.0f);
    uint32_t bits = 0u;
    std::memcpy(&bits, &step, 4u);
    int32_t biased = static_cast<int32_t>((bits >> 23u) & 0xFFu);
    if ((bits & 0x007FFFFFu) != 0u) ++biased; // ceil(log2(step))
    biased = std::clamp(biased, 7, 247);
    uint32_t scaleBits = static_cast<uint32_t>(biased) << 23u;
    float scale = 0.0f;
    std::memcpy(&scale, &scaleBits, 4u);
    while (biased < 254 && pMin + 255.0f * scale < pMax) {
      ++biased;
      scale *= 2.0f;
    }
    outScale = scale;
    return static_cast<uint8_t>(biased);
  }

  static inline uint8_t quantizeLo(float v, float pMin, float scale, float invScale) {
    const float f = (v - pMin) * invScale;
    int32_t q = (f <= 0.0f) ? 0 : ((f >= 255.0f) ? 255 : static_cast<int32_t>(f));
    while (q > 0 && pMin + static_cast<float>(q) * scale > v) --q;
    return static_cast<uint8_t>(q);
  }

  static inline uint8_t quantizeHi(float v, float pMin, float scale, float invScale) {
    const float f = (v - pMin) * invScale;
    int32_t q = (f <= 0.0f) ? 0 : ((f >= 255.0f) ? 255 : static_cast<int32_t>(f));
    while (q < 255 && pMin + static_cast<float>(q) * scale < v) ++q;
    return static_cast<uint8_t>(q);
  }

  void collectLeaves(uint32_t binIdx,
                     const std::vector<FarNightLightGpu> &srcLights,
                     std::vector<FarNightLightGpu> &outLights,
                     uint32_t maxEmit, uint32_t &emitted) const {
    const BinNode &bn = binNodes_[binIdx];
    if (bn.count > 0u) {
      for (uint32_t k = 0u; k < bn.count && emitted < maxEmit; ++k) {
        outLights.push_back(srcLights[prims_[bn.first + k].origIdx]);
        ++emitted;
      }
      return;
    }
    collectLeaves(bn.first, srcLights, outLights, maxEmit, emitted);
    collectLeaves(bn.first + 1u, srcLights, outLights, maxEmit, emitted);
  }

public:
  uint32_t build(const std::vector<FarNightLightGpu> &srcLights,
                 uint32_t lightCount,
                 std::vector<FarLightBvhNode8Gpu> &outNodes,
                 std::vector<FarNightLightGpu> &outOrderedLights,
                 uint32_t &outLeafCount, uint32_t &outMaxDepth) {
    outNodes.clear();
    outOrderedLights.clear();
    outLeafCount = 0u;
    outMaxDepth = 0u;
    if (lightCount == 0u) {
      return 0u;
    }

    prims_.resize(lightCount);
    Aabb rootBox = Aabb::empty();
    float rootFlux = 0.0f;
    float rootMaxR = 8.0f;
    for (uint32_t i = 0u; i < lightCount; ++i) {
      const FarNightLightGpu &lt = srcLights[i];
      const float flux =
          std::max(lt.fluxR * 0.2126f + lt.fluxG * 0.7152f + lt.fluxB * 0.0722f,
                   1.0e-5f);
      const float rad = std::max(lt.radius, 8.0f);
      prims_[i] = {lt.posX, lt.posY, lt.posZ, rad, flux, i};
      rootBox.grow(lt.posX, lt.posY, lt.posZ);
      rootFlux += flux;
      if (rad > rootMaxR) rootMaxR = rad;
    }

    // 1) Cache-linear in-place 8-bin flux-weighted SAOH binary BVH build
    binNodes_.clear();
    binNodes_.reserve(std::min<size_t>(size_t(lightCount) * 2u, 262144u));
    binNodes_.push_back({rootBox, rootFlux, rootMaxR, 0u, lightCount});

    buildStack_.clear();
    buildStack_.push_back({0u, 0u, lightCount});

    struct Bin {
      Aabb box;
      float flux;
      uint32_t count;
    };

    Prim *const primData = prims_.data();

    while (!buildStack_.empty()) {
      const BuildRange range = buildStack_.back();
      buildStack_.pop_back();

      if (range.count <= kMaxLeafLights) {
        binNodes_[range.nodeIdx].first = range.first;
        binNodes_[range.nodeIdx].count = range.count;
        continue;
      }

      const Aabb box = binNodes_[range.nodeIdx].box;
      const float extX = box.maxX - box.minX;
      const float extY = box.maxY - box.minY;
      const float extZ = box.maxZ - box.minZ;

      const uint32_t endIdx = range.first + range.count;
      int bestAxis = -1;
      float splitCoord = 0.0f;

      if (range.count <= 32u) {
        // Fast midpoint split on longest axis for small subtrees
        if (extX >= extY && extX >= extZ && extX > 1.0e-4f) {
          bestAxis = 0;
          splitCoord = 0.5f * (box.minX + box.maxX);
        } else if (extY >= extZ && extY > 1.0e-4f) {
          bestAxis = 1;
          splitCoord = 0.5f * (box.minY + box.maxY);
        } else if (extZ > 1.0e-4f) {
          bestAxis = 2;
          splitCoord = 0.5f * (box.minZ + box.maxZ);
        }
      } else {
        // 8-bin flux-weighted SAOH: 3 axes for large upper nodes (>128), longest axis for mid nodes
        const bool allAxes = (range.count > 128u);
        const int longestAxis =
            (extX >= extY && extX >= extZ) ? 0 : ((extY >= extZ) ? 1 : 2);
        const int axisStart = allAxes ? 0 : longestAxis;
        const int axisEnd = allAxes ? 3 : (longestAxis + 1);
        const float exts[3] = {extX, extY, extZ};
        const float mins[3] = {box.minX, box.minY, box.minZ};

        Bin bins[3][kSahBins];
        for (int a = axisStart; a < axisEnd; ++a) {
          for (uint32_t b = 0u; b < kSahBins; ++b) {
            bins[a][b].box = Aabb::empty();
            bins[a][b].flux = 0.0f;
            bins[a][b].count = 0u;
          }
        }
        const float sx = (allAxes || longestAxis == 0) && extX > 1.0e-4f
                             ? (static_cast<float>(kSahBins) / extX) : 0.0f;
        const float sy = (allAxes || longestAxis == 1) && extY > 1.0e-4f
                             ? (static_cast<float>(kSahBins) / extY) : 0.0f;
        const float sz = (allAxes || longestAxis == 2) && extZ > 1.0e-4f
                             ? (static_cast<float>(kSahBins) / extZ) : 0.0f;
        const float minX = box.minX, minY = box.minY, minZ = box.minZ;

        for (uint32_t i = range.first; i < endIdx; ++i) {
          const Prim &p = primData[i];
          if (sx > 0.0f) {
            int bx = static_cast<int>((p.x - minX) * sx);
            if (bx < 0) bx = 0;
            else if (bx >= static_cast<int>(kSahBins)) bx = static_cast<int>(kSahBins) - 1;
            Bin &bn = bins[0][bx];
            bn.box.grow(p.x, p.y, p.z);
            bn.flux += p.flux;
            ++bn.count;
          }
          if (sy > 0.0f) {
            int by = static_cast<int>((p.y - minY) * sy);
            if (by < 0) by = 0;
            else if (by >= static_cast<int>(kSahBins)) by = static_cast<int>(kSahBins) - 1;
            Bin &bn = bins[1][by];
            bn.box.grow(p.x, p.y, p.z);
            bn.flux += p.flux;
            ++bn.count;
          }
          if (sz > 0.0f) {
            int bz = static_cast<int>((p.z - minZ) * sz);
            if (bz < 0) bz = 0;
            else if (bz >= static_cast<int>(kSahBins)) bz = static_cast<int>(kSahBins) - 1;
            Bin &bn = bins[2][bz];
            bn.box.grow(p.x, p.y, p.z);
            bn.flux += p.flux;
            ++bn.count;
          }
        }

        float bestCost = std::numeric_limits<float>::max();
        uint32_t bestSplitBin = 1u;

        for (int axis = axisStart; axis < axisEnd; ++axis) {
          if (exts[axis] <= 1.0e-4f) continue;
          float rightArea[kSahBins - 1u];
          float rightFlux[kSahBins - 1u];
          uint32_t rightCount[kSahBins - 1u];
          Aabb rBox = Aabb::empty();
          float rFlux = 0.0f;
          uint32_t rCnt = 0u;
          for (int b = static_cast<int>(kSahBins) - 1; b >= 1; --b) {
            const Bin &bn = bins[axis][b];
            if (bn.count > 0u) {
              rBox.grow(bn.box);
              rFlux += bn.flux;
              rCnt += bn.count;
            }
            rightArea[b - 1] = (rCnt > 0u) ? rBox.halfArea() : 0.0f;
            rightFlux[b - 1] = rFlux;
            rightCount[b - 1] = rCnt;
          }

          Aabb lBox = Aabb::empty();
          float lFlux = 0.0f;
          uint32_t lCnt = 0u;
          for (uint32_t b = 0u; b < kSahBins - 1u; ++b) {
            const Bin &bn = bins[axis][b];
            if (bn.count > 0u) {
              lBox.grow(bn.box);
              lFlux += bn.flux;
              lCnt += bn.count;
            }
            if (lCnt == 0u || rightCount[b] == 0u) continue;
            const float cost = lFlux * lBox.halfArea() + rightFlux[b] * rightArea[b];
            if (cost < bestCost) {
              bestCost = cost;
              bestAxis = axis;
              bestSplitBin = b + 1u;
            }
          }
        }
        if (bestAxis >= 0) {
          splitCoord = mins[bestAxis] +
                       exts[bestAxis] * (static_cast<float>(bestSplitBin) /
                                         static_cast<float>(kSahBins));
        }
      }

      // In-place Hoare partition (copy by value to avoid aliasing!) while accumulating child AABBs
      uint32_t mid = range.first;
      Aabb lBox = Aabb::empty(), rBox = Aabb::empty();
      float lFlux = 0.0f, rFlux = 0.0f;
      float lMaxR = 8.0f, rMaxR = 8.0f;

      if (bestAxis >= 0) {
        uint32_t i = range.first;
        uint32_t j = endIdx - 1u;
        while (i <= j) {
          const Prim p = primData[i];
          const float coord = (bestAxis == 0) ? p.x : ((bestAxis == 1) ? p.y : p.z);
          if (coord < splitCoord) {
            lBox.grow(p.x, p.y, p.z);
            lFlux += p.flux;
            if (p.radius > lMaxR) lMaxR = p.radius;
            ++i;
          } else {
            rBox.grow(p.x, p.y, p.z);
            rFlux += p.flux;
            if (p.radius > rMaxR) rMaxR = p.radius;
            if (i != j) {
              primData[i] = primData[j];
              primData[j] = p;
            }
            if (j == 0u) break;
            --j;
          }
        }
        mid = i;
      }

      if (mid == range.first || mid == endIdx) {
        mid = range.first + (range.count >> 1u);
        lBox = Aabb::empty(); rBox = Aabb::empty();
        lFlux = rFlux = 0.0f;
        lMaxR = rMaxR = 8.0f;
        for (uint32_t i = range.first; i < mid; ++i) {
          const Prim &p = primData[i];
          lBox.grow(p.x, p.y, p.z);
          lFlux += p.flux;
          if (p.radius > lMaxR) lMaxR = p.radius;
        }
        for (uint32_t i = mid; i < endIdx; ++i) {
          const Prim &p = primData[i];
          rBox.grow(p.x, p.y, p.z);
          rFlux += p.flux;
          if (p.radius > rMaxR) rMaxR = p.radius;
        }
      }

      const uint32_t leftIdx = static_cast<uint32_t>(binNodes_.size());
      const uint32_t leftCount = mid - range.first;
      const uint32_t rightCount = endIdx - mid;
      binNodes_.push_back({lBox, lFlux, lMaxR, range.first, leftCount});
      binNodes_.push_back({rBox, rFlux, rMaxR, mid, rightCount});
      binNodes_[range.nodeIdx].first = leftIdx;
      binNodes_[range.nodeIdx].count = 0u;

      if (rightCount > kMaxLeafLights) {
        buildStack_.push_back({leftIdx + 1u, mid, rightCount});
      }
      if (leftCount > kMaxLeafLights) {
        buildStack_.push_back({leftIdx, range.first, leftCount});
      }
    }

    // 2) Collapse Binary BVH -> Compressed 8-Wide CWBVH (128 B/node)
    outNodes.reserve(std::min<uint32_t>(kMaxLightBvhNodes, lightCount / 3u + 64u));
    outOrderedLights.reserve(lightCount);
    outNodes.push_back({});

    collapseQueue_.clear();
    collapseQueue_.push_back({0u, 0u, 1u});

    size_t qHead = 0u;
    while (qHead < collapseQueue_.size()) {
      const CollapseTask task = collapseQueue_[qHead++];
      if (task.depth > outMaxDepth) outMaxDepth = task.depth;

      uint32_t slots[8];
      uint32_t slotCount = 0u;
      const BinNode &rootBn = binNodes_[task.binIdx];
      if (rootBn.count > 0u) {
        slots[slotCount++] = task.binIdx;
      } else {
        slots[slotCount++] = rootBn.first;
        slots[slotCount++] = rootBn.first + 1u;
        while (slotCount < 8u) {
          int bestSlot = -1;
          float bestScore = -1.0f;
          for (uint32_t s = 0u; s < slotCount; ++s) {
            const BinNode &cb = binNodes_[slots[s]];
            if (cb.count == 0u) {
              const float score = cb.flux * cb.box.halfArea();
              if (score > bestScore) {
                bestScore = score;
                bestSlot = static_cast<int>(s);
              }
            }
          }
          if (bestSlot < 0) break;
          const uint32_t expandIdx = slots[bestSlot];
          slots[bestSlot] = binNodes_[expandIdx].first;
          slots[slotCount++] = binNodes_[expandIdx].first + 1u;
        }
      }

      const Aabb &pBox = rootBn.box;
      float scaleX = 1.0f, scaleY = 1.0f, scaleZ = 1.0f;
      const uint8_t ex = computeGridExponent(pBox.minX, pBox.maxX, scaleX);
      const uint8_t ey = computeGridExponent(pBox.minY, pBox.maxY, scaleY);
      const uint8_t ez = computeGridExponent(pBox.minZ, pBox.maxZ, scaleZ);
      const float invScaleX = 1.0f / scaleX;
      const float invScaleY = 1.0f / scaleY;
      const float invScaleZ = 1.0f / scaleZ;

      uint32_t internalCount = 0u;
      const bool canAllocateChildren =
          (outNodes.size() + 8u <= kMaxLightBvhNodes);
      for (uint32_t s = 0u; s < slotCount; ++s) {
        if (canAllocateChildren && binNodes_[slots[s]].count == 0u) {
          ++internalCount;
        }
      }
      const uint32_t childBaseIdx = static_cast<uint32_t>(outNodes.size());
      if (internalCount > 0u) {
        outNodes.resize(outNodes.size() + internalCount);
      }
      const uint32_t lightBaseIdx = static_cast<uint32_t>(outOrderedLights.size());

      FarLightBvhNode8Gpu dst{};
      dst.originX = pBox.minX;
      dst.originY = pBox.minY;
      dst.originZ = pBox.minZ;
      dst.childBaseIdx = childBaseIdx;
      dst.lightBaseIdx = lightBaseIdx;

      uint8_t imask = 0u;
      uint32_t nextInternal = 0u;
      uint32_t nextLightOff = 0u;

      auto putByte = [](uint32_t &w0, uint32_t &w1, uint32_t slot, uint8_t val) {
        if (slot < 4u) {
          w0 |= static_cast<uint32_t>(val) << (slot * 8u);
        } else {
          w1 |= static_cast<uint32_t>(val) << ((slot - 4u) * 8u);
        }
      };

      for (uint32_t s = 0u; s < slotCount; ++s) {
        const BinNode &cb = binNodes_[slots[s]];
        putByte(dst.qLoX0, dst.qLoX1, s, quantizeLo(cb.box.minX, pBox.minX, scaleX, invScaleX));
        putByte(dst.qHiX0, dst.qHiX1, s, quantizeHi(cb.box.maxX, pBox.minX, scaleX, invScaleX));
        putByte(dst.qLoY0, dst.qLoY1, s, quantizeLo(cb.box.minY, pBox.minY, scaleY, invScaleY));
        putByte(dst.qHiY0, dst.qHiY1, s, quantizeHi(cb.box.maxY, pBox.minY, scaleY, invScaleY));
        putByte(dst.qLoZ0, dst.qLoZ1, s, quantizeLo(cb.box.minZ, pBox.minZ, scaleZ, invScaleZ));
        putByte(dst.qHiZ0, dst.qHiZ1, s, quantizeHi(cb.box.maxZ, pBox.minZ, scaleZ, invScaleZ));

        dst.flux[s] = cb.flux;
        const uint32_t rQuant = static_cast<uint32_t>(
            std::clamp(std::ceil(cb.maxR * 4.0f), 1.0f, 65535.0f));
        dst.maxRPacked[s >> 1u] |= (rQuant << ((s & 1u) * 16u));

        if (canAllocateChildren && cb.count == 0u) {
          imask |= static_cast<uint8_t>(1u << s);
          const uint8_t meta = static_cast<uint8_t>(1u + nextInternal);
          putByte(dst.meta0, dst.meta1, s, meta);
          collapseQueue_.push_back({childBaseIdx + nextInternal, slots[s], task.depth + 1u});
          ++nextInternal;
        } else {
          uint32_t emitted = 0u;
          const uint32_t maxEmit = (nextLightOff <= 31u) ? kMaxLeafLights : 0u;
          if (maxEmit > 0u) {
            collectLeaves(slots[s], srcLights, outOrderedLights, maxEmit, emitted);
          }
          if (emitted > 0u) {
            const uint8_t meta = static_cast<uint8_t>((emitted << 5u) |
                                                      (nextLightOff & 31u));
            putByte(dst.meta0, dst.meta1, s, meta);
            nextLightOff += emitted;
            ++outLeafCount;
          }
        }
      }

      dst.expImask = static_cast<uint32_t>(ex) |
                     (static_cast<uint32_t>(ey) << 8u) |
                     (static_cast<uint32_t>(ez) << 16u) |
                     (static_cast<uint32_t>(imask) << 24u);
      outNodes[task.wideIdx] = dst;
    }

    return static_cast<uint32_t>(outNodes.size());
  }
};

} // namespace far_light_bvh
