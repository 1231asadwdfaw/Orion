// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Orion backend — Frame 模块。
// 2026-11-01 规范化拆分：本文件由单文件 VulkanCore.cpp 机械拆出，
// 函数体保持逐字不变；共享声明见 OrionInternal.h。

#include "OrionInternal.h"
VkDeviceAddress cloudLodAuditFrame(VkCommandBuffer);
#include "LavaFlow.h"
#include "TrackingHooks.h"
#include "EndBelt.h"
#include "CloudStorm.h"

// Both JNI calls execute consecutively on the render thread. Consume once,
// so a clear-weather frame cannot inherit a stale flash.
static thread_local cloud_storm::Event pendingCloudStorm;
extern "C" JNIEXPORT jfloat JNICALL Java_com_example_vulkan_NativeVulkan_setCloudStorm(
    JNIEnv*, jclass, jint kind, jint seed, jfloat age, jfloat x, jfloat y, jfloat z,
    jfloat fx, jfloat fz) {
  pendingCloudStorm={kind,seed,age,x,y,z,fx,fz};
  float preview[4][4];
  cloud_storm::pack(preview,pendingCloudStorm,0,0,g_cloudLightningStrength.load(),1,1,1);
  return std::min(1.f,preview[2][0]);
}

#include <filesystem>

// 2026-11-14：卡死探针 —— 当前帧录制阶段（0=帧外 2=几何重建前 3=几何重建后）。
// 定义放在文件作用域，绝不能插进 `extern "C"` 与 JNIEXPORT 之间（会把函数
// 变成 C++ 链接，导出名带修饰，JNI 解析失败）。
std::atomic<int> g_rtFramePhase{0};

// ============================================================================
// 2026-11-09：CameraUBO 派生矩阵（把 raygen 里的 4 次 mat4 inverse() 搬到 CPU）
//
// raygen 每个像素原本要算 inverse(viewInverse)、inverse(projInverse)、
// inverse(prevViewInverse*prevProjInverse)、inverse(viewInverse*projInverse)
// 四个 4x4 求逆。它们只依赖相机矩阵，是**帧常量**，每像素重算等于把同一份
// 结果算 200 万遍，还会给那个 8000 行的 megakernel 添 4 个 16 寄存器的中间量。
//
// 存储约定与 GLSL mat4 一致：列主序，元素索引 [col * 4 + row]。
// 自检：orionMat4SelfCheck() 会在第一帧打印 V * V⁻¹ 与单位阵的最大偏差，
// 约定写错时这里会立刻报错，而不是让运动矢量静默错位成整屏鬼影。
// ============================================================================
static void orionMulMat4(const float *a, const float *b, float *out) {
  for (int c = 0; c < 4; ++c) {
    for (int r = 0; r < 4; ++r) {
      double sum = 0.0;
      for (int k = 0; k < 4; ++k) {
        sum += static_cast<double>(a[k * 4 + r]) *
               static_cast<double>(b[c * 4 + k]);
      }
      out[c * 4 + r] = static_cast<float>(sum);
    }
  }
}

// 列主序 4x4 求逆（Gauss-Jordan + 部分主元）。返回 false 表示奇异。
static bool orionInvertMat4(const float *m, float *out) {
  double a[4][8];
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) {
      a[r][c] = static_cast<double>(m[c * 4 + r]);
    }
    for (int c = 0; c < 4; ++c) {
      a[r][4 + c] = (r == c) ? 1.0 : 0.0;
    }
  }

  for (int col = 0; col < 4; ++col) {
    int pivot = col;
    double best = std::fabs(a[col][col]);
    for (int r = col + 1; r < 4; ++r) {
      const double candidate = std::fabs(a[r][col]);
      if (candidate > best) {
        best = candidate;
        pivot = r;
      }
    }
    if (best < 1.0e-12) {
      return false;
    }
    if (pivot != col) {
      for (int c = 0; c < 8; ++c) {
        const double tmp = a[col][c];
        a[col][c] = a[pivot][c];
        a[pivot][c] = tmp;
      }
    }
    const double invPivot = 1.0 / a[col][col];
    for (int c = 0; c < 8; ++c) {
      a[col][c] *= invPivot;
    }
    for (int r = 0; r < 4; ++r) {
      if (r == col)
        continue;
      const double factor = a[r][col];
      if (factor == 0.0)
        continue;
      for (int c = 0; c < 8; ++c) {
        a[r][c] -= factor * a[col][c];
      }
    }
  }

  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) {
      out[c * 4 + r] = static_cast<float>(a[r][4 + c]);
    }
  }
  return true;
}

// 首帧一次性自检：m * m⁻¹ 应为单位阵。
static void orionMat4SelfCheck(const float *forward, const float *inverse) {
  static bool done = false;
  if (done)
    return;
  done = true;

  float product[16];
  orionMulMat4(forward, inverse, product);

  float maxError = 0.0f;
  for (int i = 0; i < 16; ++i) {
    const float expected = ((i % 5) == 0) ? 1.0f : 0.0f;
    maxError = std::max(maxError, std::fabs(product[i] - expected));
  }

  std::fprintf(
      stderr, "[RT CAMMAT] self-check m*m^-1 maxErr=%.3e (expect < 1e-4) %s\n",
      static_cast<double>(maxError), (maxError < 1.0e-4f) ? "OK" : "MISMATCH");
  std::fflush(stderr);
}

// Publish both corners together. Fifteen bits per coordinate represent
// the inclusive [0,16384] atlas grid. Bias keeps the two floats normalized.
static std::atomic<uint64_t> endStoneRegion{0};
extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_updateEndStoneRegion(
    JNIEnv *, jclass, jfloat u0, jfloat v0, jfloat u1, jfloat v1) {
  auto corner = [](float u, float v) {
    auto grid = [](float x) {
      return uint32_t(std::clamp(x, 0.0f, 1.0f) * 16384.0f + 0.5f);
    };
    return 0x08000000u + grid(u) + (grid(v) << 15);
  };
  endStoneRegion.store(uint64_t(corner(u0,v0)) | (uint64_t(corner(u1,v1)) << 32));
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_updateCameraWithWeather(
    JNIEnv *env, jclass clazz, jfloatArray viewInvArray,
    jfloatArray projInvArray, jint frameCount, jfloat cameraNear,
    jfloat cameraFar, jfloat cameraFov, jfloat overworldTimePhase, jfloat lunarOrbitPhase,
    jfloat precipitation, jfloat thunderLevel, jfloat liquidRain, jfloat snowfall,
    jfloat weatherWind, jfloat presetCoverage, jfloat presetWeight,
    jfloat mistWeight, jfloat overcast, jfloat dimensionCode, jfloat playerX,
    jfloat playerY, jfloat playerZ, jfloat playerVelocityX,
    jfloat playerVelocityY, jfloat playerVelocityZ, jfloat playerInWater,
    jfloat waterSurfaceY, jfloat cameraInWater) {
  // 2026-11-14：GPU 卡死看门狗心跳（见 OrionInternal.h 的探针说明）。
  rtHangHeartbeatTick();

  if (!g_cameraUboMapped) {
    pendingCloudStorm={};
    return;
  }
  sharcProbeTick();

  sharcStatsTick();

#ifndef RTX_CAMERA_UBO_SERIALIZE
#define RTX_CAMERA_UBO_SERIALIZE 0
#endif
#if RTX_CAMERA_UBO_SERIALIZE
  if (g_device != VK_NULL_HANDLE) {
    vkDeviceWaitIdle(g_device);
  }
#endif

  CameraUBO *ubo = static_cast<CameraUBO *>(g_cameraUboMapped);

  float nextViewInverse[16]{};
  float nextProjInverse[16]{};

  env->GetFloatArrayRegion(viewInvArray, 0, 16, nextViewInverse);

  env->GetFloatArrayRegion(projInvArray, 0, 16, nextProjInverse);

  const int32_t nextFrame = static_cast<int32_t>(frameCount);

  const bool cameraHistoryValid =
      g_cameraHistoryValid && g_hasPrevCameraInverse;

  // 2026-12-11 RR 画质包: 单帧唯一抖动快照。本帧在 updateCamera 算一次，
  // 写入 cloudLightParams.xy，并缓存为下一帧的 historyPrevJitterX/Y；
  // Streamline / NRD / NativeLod / 全部 GLSL 均消费同一对 float，零分裂。
  float curJx = 0.0f;
  float curJy = 0.0f;
  GetDLSSFrameJitter(static_cast<uint32_t>(std::max(nextFrame, 0)), curJx,
                     curJy);
  static float s_prevAppliedJitterX = 0.0f;
  static float s_prevAppliedJitterY = 0.0f;
  static bool s_hasPrevAppliedJitter = false;

  if (cameraHistoryValid) {
    std::memcpy(ubo->prevViewInverse, g_prevCameraViewInverse,
                sizeof(ubo->prevViewInverse));

    std::memcpy(ubo->prevProjInverse, g_prevCameraProjInverse,
                sizeof(ubo->prevProjInverse));

    if (s_hasPrevAppliedJitter) {
      ubo->historyPrevJitterX = s_prevAppliedJitterX;
      ubo->historyPrevJitterY = s_prevAppliedJitterY;
    } else {
      GetDLSSFrameJitter(static_cast<uint32_t>(std::max(g_lastCameraFrame, 0)),
                         ubo->historyPrevJitterX, ubo->historyPrevJitterY);
    }
  } else {
    std::memcpy(ubo->prevViewInverse, nextViewInverse,
                sizeof(ubo->prevViewInverse));

    std::memcpy(ubo->prevProjInverse, nextProjInverse,
                sizeof(ubo->prevProjInverse));

    ubo->historyPrevJitterX = curJx;
    ubo->historyPrevJitterY = curJy;
  }

  s_prevAppliedJitterX = curJx;
  s_prevAppliedJitterY = curJy;
  s_hasPrevAppliedJitter = true;

  std::memcpy(ubo->viewInverse, nextViewInverse, sizeof(ubo->viewInverse));

  std::memcpy(ubo->projInverse, nextProjInverse, sizeof(ubo->projInverse));

  // 2026-12-29 ReSTIR PT Enhanced: CPU FP64 camera position delta (curr - prev)
  // so Temporal Pass shifts camera-relative x2PosRel cleanly without FP32 drift.
  {
    const double curCamX = static_cast<double>(ubo->viewInverse[12]);
    const double curCamY = static_cast<double>(ubo->viewInverse[13]);
    const double curCamZ = static_cast<double>(ubo->viewInverse[14]);
    const double prevCamX = static_cast<double>(ubo->prevViewInverse[12]);
    const double prevCamY = static_cast<double>(ubo->prevViewInverse[13]);
    const double prevCamZ = static_cast<double>(ubo->prevViewInverse[14]);
    if (g_hasPrevCameraInverse) {
      g_restirPtDeltaCamPos[0] = static_cast<float>(curCamX - prevCamX);
      g_restirPtDeltaCamPos[1] = static_cast<float>(curCamY - prevCamY);
      g_restirPtDeltaCamPos[2] = static_cast<float>(curCamZ - prevCamZ);
    } else {
      g_restirPtDeltaCamPos[0] = 0.0f;
      g_restirPtDeltaCamPos[1] = 0.0f;
      g_restirPtDeltaCamPos[2] = 0.0f;
    }
    g_restirPtPrevCamPos[0] = curCamX;
    g_restirPtPrevCamPos[1] = curCamY;
    g_restirPtPrevCamPos[2] = curCamZ;
    g_restirPtPrevCamValid = true;
  }

  // ★★★ 2026-09-29：把"本帧收到的矩阵"存为快照，供下一次调用当 prev 使用。
  //     注意顺序：必须在 prevViewInverse / prevProjInverse
  //     已经按快照写完**之后**， 再由本帧值覆盖快照，否则 prev
  //     会变成当帧值（正是要修的那个 bug）。
  std::memcpy(g_prevCameraViewInverse, nextViewInverse,
              sizeof(g_prevCameraViewInverse));

  std::memcpy(g_prevCameraProjInverse, nextProjInverse,
              sizeof(g_prevCameraProjInverse));

  g_hasPrevCameraInverse = true;

  // 派生矩阵：viewMatrix / projectionMatrix / viewProj / prevViewProj。
  // 全部由本帧已经写进 UBO 的四个逆矩阵推出，取值与 raygen 里原来的
  // inverse(...) 一致（只差 float 舍入），因此不改变 MV / 深度的数学含义。
  {
    float curView[16];
    float curProj[16];
    float prevView[16];
    float prevProj[16];

    const bool invertOk = orionInvertMat4(ubo->viewInverse, curView) &&
                          orionInvertMat4(ubo->projInverse, curProj) &&
                          orionInvertMat4(ubo->prevViewInverse, prevView) &&
                          orionInvertMat4(ubo->prevProjInverse, prevProj);

    if (invertOk) {
      std::memcpy(ubo->viewMatrix, curView, sizeof(ubo->viewMatrix));
      std::memcpy(ubo->projectionMatrix, curProj,
                  sizeof(ubo->projectionMatrix));

      // 正变换：prevViewProj = P_prev * V_prev
      //   （inverse(V⁻¹ * P⁻¹) = P * V，与原 shader 表达式同值）
      orionMulMat4(curProj, curView, ubo->viewProj);
      orionMulMat4(prevProj, prevView, ubo->prevViewProj);

      orionMat4SelfCheck(curView, ubo->viewInverse);
    } else {
      static bool singularReported = false;
      if (!singularReported) {
        singularReported = true;
        std::fprintf(stderr, "[RT CAMMAT] matrix inversion failed (singular); "
                             "keeping previous derived matrices\n");
        std::fflush(stderr);
      }
    }
  }

#ifndef RTX_CAMERA_PREV_MATRIX_PROBE
#define RTX_CAMERA_PREV_MATRIX_PROBE 0
#endif
#if RTX_CAMERA_PREV_MATRIX_PROBE
  {
    static int32_t probeLastFrameCount = -1;
    static int32_t probeLastLogFrame = -1000000;
    static uint32_t probeCalls = 0u;
    static uint32_t probeRepeatCalls = 0u;
    static uint32_t probeRotFrames = 0u;
    static uint32_t probeRotPrevEqCur = 0u;

    probeCalls++;
    if (probeLastFrameCount == nextFrame)
      probeRepeatCalls++;

    const bool prevEqCurView =
        std::memcmp(ubo->prevViewInverse, ubo->viewInverse,
                    sizeof(ubo->viewInverse)) == 0;

    const bool prevEqCurProj =
        std::memcmp(ubo->prevProjInverse, ubo->projInverse,
                    sizeof(ubo->projInverse)) == 0;

    const float posDx = ubo->viewInverse[12] - ubo->prevViewInverse[12];
    const float posDy = ubo->viewInverse[13] - ubo->prevViewInverse[13];
    const float posDz = ubo->viewInverse[14] - ubo->prevViewInverse[14];
    const float posDelta =
        std::sqrt(posDx * posDx + posDy * posDy + posDz * posDz);

    const float curFx = -ubo->viewInverse[8];
    const float curFy = -ubo->viewInverse[9];
    const float curFz = -ubo->viewInverse[10];
    const float prevFx = -ubo->prevViewInverse[8];
    const float prevFy = -ubo->prevViewInverse[9];
    const float prevFz = -ubo->prevViewInverse[10];

    float rotDot = curFx * prevFx + curFy * prevFy + curFz * prevFz;
    rotDot = std::max(-1.0f, std::min(1.0f, rotDot));

    const float rotDeg = std::acos(rotDot) * 57.29577951f;
    const bool rotating = rotDeg > 0.02f || posDelta > 1.0e-4f;

    if (rotating) {
      probeRotFrames++;
      if (prevEqCurView || prevEqCurProj)
        probeRotPrevEqCur++;
    }

    if (nextFrame - probeLastLogFrame >= 30 ||
        (rotating && probeRotFrames == 1u)) {
      probeLastLogFrame = nextFrame;

      char probeBuf[512];
      std::snprintf(
          probeBuf, sizeof(probeBuf),
          "[RT CAMPROBE] frame=%d calls=%u repeats=%u historyValid=%d | "
          "prevEqCurView=%d prevEqCurProj=%d | rotDeg=%.4f posDelta=%.5f | "
          "mvZeroWhileRotating=%d | rotFrames=%u rotWithPrevEqCur=%u",
          nextFrame, probeCalls, probeRepeatCalls, cameraHistoryValid ? 1 : 0,
          prevEqCurView ? 1 : 0, prevEqCurProj ? 1 : 0, rotDeg, posDelta,
          (rotating && (prevEqCurView || prevEqCurProj)) ? 1 : 0,
          probeRotFrames, probeRotPrevEqCur);

      RTLog(std::string(probeBuf));
    }

    probeLastFrameCount = nextFrame;
  }
#endif

  ubo->vertexBufferAddrLo =
      static_cast<uint32_t>(g_testVertexDeviceAddress & 0xFFFFFFFF);
  ubo->vertexBufferAddrHi =
      static_cast<uint32_t>(g_testVertexDeviceAddress >> 32);

  ubo->frameCount = static_cast<uint32_t>(frameCount);

  const float waterWaveTimeSeconds =
      std::chrono::duration<float>(std::chrono::steady_clock::now() -
                                   g_waterWaveEpoch)
          .count();
  {
    static float s_prevCloudTimeSeconds = -1.0f;
    const float cloudDt =
        (s_prevCloudTimeSeconds >= 0.0f)
            ? std::clamp(waterWaveTimeSeconds - s_prevCloudTimeSeconds, 0.0f,
                         0.10f)
            : 0.0167f;
    s_prevCloudTimeSeconds = waterWaveTimeSeconds;
    g_cloudFrameDeltaSec.store(cloudDt, std::memory_order_relaxed);
  }
  {
    // 2026-12-11 RR 画质包: 直接写入上方算好的单帧唯一抖动快照，供
    // populateCloudLightParams 下发至 CameraUBO.cloudLightParams.xy。
    g_cloudCurDlssJitterX.store(curJx, std::memory_order_relaxed);
    g_cloudCurDlssJitterY.store(curJy, std::memory_order_relaxed);
  }
  std::memcpy(&ubo->padding, &waterWaveTimeSeconds,
              sizeof(waterWaveTimeSeconds));

  ubo->historyReadIndex = (static_cast<uint32_t>(frameCount) + 1u) & 1u;

  ubo->historyValid = cameraHistoryValid ? 1u : 0u;

  {
    const float giMaxDistance = giRayMaxDistanceEffective();
    uint32_t giMaxBits = 0u;
    std::memcpy(&giMaxBits, &giMaxDistance, sizeof(giMaxBits));
    ubo->historyPadding0 = giMaxBits;
    g_perfL10GiMaxForLog.store(giMaxDistance, std::memory_order_relaxed);
  }

  g_perfL10PomForLog.store(g_pomDepth.load(), std::memory_order_relaxed);
  const float localLightIntensityLane = g_localLightIntensity.load() + 1.0f;
  std::memcpy(&ubo->historyPadding1, &localLightIntensityLane,
              sizeof(localLightIntensityLane));
  ubo->localLightProfileB[0 * 4 + 2] =
      g_localLightShapeShadow.load(std::memory_order_relaxed) ? 1.0f : 0.0f;
  ubo->perfAoNearSamples = g_perfAoNearSamples.load();
  ubo->perfAoMidSamples = g_perfAoMidSamples.load();
  ubo->perfSerAb[0] = g_perfL10SerToggle;
  ubo->perfSerAb[1] = g_perfL10SerVisToggle;
  ubo->perfSerAb[2] = g_perfL10SerRadToggle;
  ubo->perfSerAb[3] = g_perfL10SerPrimToggle;

  // 2026-11-16：可见性射线 inline ray query 可选臂闸门（ORION_VIS_QUERY，4
  // 位掩码）。
  //   bit0 = AO 点位 / bit1 = 水面太阳点位 / bit2 =
  //   水体入口太阳点位；2026-11-23 起默认 7 = 三处全走内联 rayQueryEXT 省
  //   SBT/hit-shader 调度；回退：ORION_VIS_QUERY=0 退回 traceRayEXT。
  static const uint32_t visQueryMask = []() {
    const char *raw = std::getenv("ORION_VIS_QUERY");
    const long parsed = raw ? std::strtol(raw, nullptr, 10) : 7L;
    if (parsed < 0L)
      return 0u;
    return static_cast<uint32_t>(parsed) & 0x7u;
  }();
  ubo->visQueryAb[0] = (visQueryMask & 0x1u) != 0u ? 1u : 0u;
  ubo->visQueryAb[1] = (visQueryMask & 0x2u) != 0u ? 1u : 0u;
  ubo->visQueryAb[2] = (visQueryMask & 0x4u) != 0u ? 1u : 0u;
  {
    static const float secondaryMipBias = []() -> float {
      const char *raw = std::getenv("ORION_SECONDARY_MIP_BIAS");

      if (raw == nullptr || raw[0] == '\0') {
        return 0.0f;
      }

      const float parsed = static_cast<float>(std::atof(raw));

      return parsed < 0.0f ? 0.0f : (parsed > 3.0f ? 3.0f : parsed);
    }();

    uint32_t biasBits = 0u;
    std::memcpy(&biasBits, &secondaryMipBias, sizeof(biasBits));
    ubo->visQueryAb[3] = biasBits;
  }

  // 2026-11-17 P2 跨腿材质复用闸门（ORION_MAT_REUSE_LEGS /
  // ORION_MAT_REUSE_ASSERT）。 2026-11-17 晚已定案：**默认开**（Settings.cpp 的
  // matReuseLegsEnabled() 在不设 env 时返回 true），即生产路径上 SUN
  // 腿解析一次、LOC/I 腿读回灌，ev_primary 3→1。
  // 反向对照：ORION_MAT_REUSE_LEGS=0/f/F 回到三条腿各自原地解析的逐位旧行为。
  // env 只读一次，改完重启客户端生效。lane0 再与三腿/四腿模式相与：③ 两腿模式
  // 没有 SUN(A) 生产者，复用臂不生效，中转缓冲也不分配。⑤ 四腿模式生产者 =
  // SUNA。
  ubo->matReuseAb[0] =
      (matReuseLegsEnabled() && (k2FourSplitEnabled() || k2ThreeSplitEnabled()))
          ? 1u
          : 0u;
  ubo->matReuseAb[1] = matReuseAssertEnabled() ? 1u : 0u;
  // [2] = 本地光 NEE 可见性跨腿缓存开关（binding 95），[3] = 本帧标记。
  // 后者让记录天然带帧号：读到上一帧的记录会因标记不符直接退回自己打射线。
  ubo->matReuseAb[2] = localNeeVisCacheEnabled() ? 1u : 0u;
  ubo->matReuseAb[3] =
      static_cast<uint32_t>(static_cast<int32_t>(frameCount) + 1);
  ubo->dhFarFieldParams[0] = dhTexturesAvailable() ? 1.0f : 0.0f;
  ubo->dhFarFieldParams[1] = dhFarFieldMatrixAvailable() ? 1.0f : 0.0f;
  ubo->dhFarFieldParams[2] = g_dhFarFieldNear;
  ubo->dhFarFieldParams[3] = g_dhFarFieldFar;

  for (int dhMatrixIndex = 0; dhMatrixIndex < 16; ++dhMatrixIndex) {
    ubo->dhFarFieldInvMvp[dhMatrixIndex] = g_dhFarFieldInvMvp[dhMatrixIndex];
    ubo->dhFarFieldMvp[dhMatrixIndex] = g_dhFarFieldMvp[dhMatrixIndex];
  }

  ubo->dhFarFieldLight[0] = g_dhFarFieldMode;
  // 2026-11-30（天空"远处地形剪影"单帧闪现根因修复）：mode=14（rasterLod）
  // 在光栅资源未创建时必须强制关 —— binding 96/97 描述符只在
  // createDhLodRasterResources（g_dhRasterLodEnabled）里写入，旗标关闭时
  // 这两个槽是**未定义描述符**；而 Java 侧 TerrainTakeover=B 会推 mode=14，
  // 打破了"rasterLod 关 ⇒ mode≠14"的前提 ⇒ rgen 对 miss 像素采样未定义
  // 图像，垃圾深度偶尔过 dhLodRasterDepthIsGeometry 门，把描述符槽里陈旧
  // 句柄所指的另一张渲染目标内容当"远处地形剪影"画进天空（单帧闪现，
  // 形状随被别名图像逐帧变化）。回退：ORION_DH_RASTER_MODE_UNREADY_SKIP=0。
  if (g_dhFarFieldMode == 14.0f &&
      (g_dhLodRasterColorImage == VK_NULL_HANDLE ||
       g_dhLodRasterDepthImage == VK_NULL_HANDLE)) {
    static const bool dhRasterModeUnreadySkip = []() {
      const char *raw = std::getenv("ORION_DH_RASTER_MODE_UNREADY_SKIP");
      return !(raw != nullptr && raw[0] == '0');
    }();
    if (dhRasterModeUnreadySkip) {
      ubo->dhFarFieldLight[0] = -1.0f;
    }
  }
  ubo->dhFarFieldLight[1] = g_dhFarFieldStrength;
  ubo->dhFarFieldLight[2] = g_dhFarFieldGain;
  ubo->dhFarFieldLight[3] = g_dhFarFieldVariant;
  if (orionBuiltinLodActive()) {
    ubo->dhFarFieldLight[0] = 16.0f;
    ubo->dhFarFieldLight[1] = 1.0f;
    ubo->dhFarFieldLight[2] = 1.0f;
  }

  const float farShadowExtent = sunShadowFarExtent();
  ubo->sunShadowFarParams[0] = farShadowExtent;
  ubo->sunShadowFarParams[1] = farShadowExtent;
  ubo->sunShadowFarParams[2] =
      1.0f / static_cast<float>(SUN_SHADOW_FAR_RESOLUTION);
  ubo->sunShadowFarParams[3] =
      (g_sunShadowFarAvailable.load() && sunShadowFarEnabled()) ? 1.0f : 0.0f;

  ubo->perfGiBounces = g_perfGiBounces.load();
  ubo->perfSunShadowSamples = g_perfSunShadowSamples.load();
  ubo->perfLocalLightRisCandidates = g_perfLocalLightRisCandidates.load();
  ubo->perfLocalLightAreaSamples = g_perfLocalLightAreaSamples.load();
  ubo->perfWaterReflectionInterval = g_perfWaterReflectionInterval.load();
  ubo->perfGlossyFullDistance = g_perfGlossyFullDistance.load();

  ubo->cameraNear = static_cast<float>(cameraNear);

  ubo->cameraFar = static_cast<float>(cameraFar);

  ubo->cameraFov = static_cast<float>(cameraFov);

  {
    static const float ambientFloor = []() -> float {
      const char *raw = std::getenv("ORION_AMBIENT_FLOOR");

      if (raw != nullptr && raw[0] != '\0') {
        const float requested = static_cast<float>(std::atof(raw));
        return requested > 0.0f ? requested : 0.0f;
      }

      return 0.0f;
    }();

    const float requestedAmbient = g_noDirectLightAmbient.load();

    float ambient =
        requestedAmbient > ambientFloor ? requestedAmbient : ambientFloor;

    // 2026-12-06 原版夜视（含潮涌能量的水下视野）：原版在 lightmap
    // 里把环境色抬到 max(ambient, nightVisionColor ×
    // intensity)，暗处等同满光照。RT 不走 lightmap，
    // 对应物就是这条全局环境底光（getSurfaceAmbientBase，近场 / DH 远场共用，
    // 不随天空可见度衰减 ⇒ 洞穴里同样生效）。着色器侧 clamp 到 [0,1]。
    // 回退：kVanillaNightVisionAmbient 改 0。
    constexpr float kVanillaNightVisionAmbient = 0.5f;
    const float nightVision =
        std::clamp(g_viewFxNightVision.load(), 0.0f, 1.0f);
    if (nightVision > 0.0f && kVanillaNightVisionAmbient > ambient) {
      ambient += (kVanillaNightVisionAmbient - ambient) * nightVision;
    }

    ubo->cameraParamsPadding = ambient;
  }

  ubo->historyParamsPadding0 = g_pomDepth.load();

  ubo->pomParams[0] = g_pomSharp.load();

  ubo->sssParams[0] = g_sssMode.load();

  // 2026-11-11 太阳可见度滤波的可调量（Shadow.cpp 的 rt_sunvis_filter.comp）。
  // .y = 光源角半径(rad) / .z = 半分辨率核半径上限(px) / .w = 深度拒绝比例。
  // ⚠ `.y == 0` 是 rgen 侧的**关闭开关**（sunVisibilityFilterActive =
  // cam.sssParams.y > 1e-6）：滤波 pass 没开时必须写 0，否则 raygen 会走
  // "只打 1 条射线 + 读没人写的 history 图"的路径 ⇒ 影子整片错乱。
  // 全部来自 ORION_SUNVIS_* 环境变量（函数内部静态缓存，每帧只读常量）。
  // 2026-11-12：`.y` 现在是**随机太阳盘采样**的孔径（Caustica 的 RR-only
  // 路径用它，见 rgen_main_body.glsl 的随机方向段），所以**始终**写真实值；
  // `.z/.w` 只有屏幕空间滤波（已停用）用，仍按开关写 0。
  const bool sunVisOn = sunVisEnabled();

  ubo->sssParams[1] = sunVisAperture();
  ubo->sssParams[2] = sunVisOn ? sunVisMaxRadius() : 0.0f;
  ubo->sssParams[3] = sunVisOn ? sunVisDepthTolerance() : 0.0f;

  ubo->giHalfParams[0] =
      (giHalfEnabled() && g_giHalfView != VK_NULL_HANDLE) ? 1.0f : 0.0f;
  ubo->giHalfParams[1] =
      (giHalfEnabled() && giHalfRotateEnabled()) ? 1.0f : 0.0f;
  ubo->giHalfParams[2] = giNoPomEnabled() ? 1.0f : 0.0f;
  ubo->giHalfParams[3] = glossyRoughLodEnabled() ? 1.0f : 0.0f;

  // 2026-11-09：次级射线（反射/水体/玻璃后）跳过 POM。
  // 依据：material_resolve.glsl 只要 materialId<=0.5 且带法线数据就调
  // traceParallax()，判据里**没有射线用途**；glossy 一条路径最多 18 步，
  // 每步一次 POM ⇒ 单像素上限约 18 x 288 次随机 texelFetch。
  // 开门方式与 GI 那条一致：置 state bit17，命中侧走既有早退分支。
  ubo->pomSecondaryParams[0] = pomSecondarySkipEnabled() ? 1.0f : 0.0f;

  // 2026-11-13：雾光学（x=平流雾涡流强度，yzw=波长透射权重）
  ubo->fogOpticsParams[0] = g_fogCurlStrength.load();
  ubo->fogOpticsParams[1] = g_fogTintR.load();
  ubo->fogOpticsParams[2] = g_fogTintG.load();
  ubo->fogOpticsParams[3] = g_fogTintB.load();
  // 2026-11-13：玻璃光学焦散总开关已删除（用户要求整体回退焦散）；
  // glassCausticParams 字段保留占位（无读者）。
  // y：glossy 反射层数按粗糙度/距离收敛（rgen_glossy.glsl 消费）
  ubo->pomSecondaryParams[1] = glossyStepLodEnabled() ? 1.0f : 0.0f;
  // z：远场材质 LOD 起始距离（0=关）；w：次级射线最小材质（1=跳过 _n）
  ubo->pomSecondaryParams[2] = matFarLodDistance();
  ubo->pomSecondaryParams[3] = matSecondaryMinimalEnabled() ? 1.0f : 0.0f;

  // 2026-11-02 屏幕空间降级链。x = SSPT 射程（0..12 区块，0 = 关），
  // y = SSR 射程上限（0 = 关；硬性下限 12 由 ss_hybrid.comp 逐像素判）。
  ubo->ssHybridParams[0] = std::clamp(g_ssptChunks.load(), 0.0f, 12.0f);
  ubo->ssHybridParams[1] = std::clamp(g_ssrChunks.load(), 0.0f, 64.0f);
  // z = RT 光泽射线开关（1 = 开）。rgen 读到 < 0.5 就整段跳过那条 GGX
  // 反射射线，镜面交给 SSR/SSPT —— 见 rt_test.rgen 的对应门控。
  ubo->ssHybridParams[2] = g_ssRtGlossy.load() > 0.5f ? 1.0f : 0.0f;
  // w = SSR 区块下限（2026-11-15「性能模式」用；0 ⇒ 着色器回落到 12）。
  ubo->ssHybridParams[3] = std::clamp(g_ssrFloorChunks.load(), 0.0f, 64.0f);

  // 2026-11-15「性能模式」分档：x = RT 射程(6 区块)，y = 弹射分界(4 区块)，
  // z = 开关。非性能模式 x 写 0（着色器据此走旧判据）。
  {
    const bool perfMode = g_performanceMode.load() != 0u;

    ubo->perfBandParams[0] =
        perfMode ? std::clamp(g_perfRtBandChunks.load(), 0.0f, 32.0f) : 0.0f;
    // y：弹射分界。环境变量优先（ORION_GI_BOUNCE_BAND，A/B 用：设 32 ≈
    // 关闭分档），否则用 UI 值。
    const float bandOverride = giBounceBandChunksOverride();
    ubo->perfBandParams[1] = std::clamp(
        bandOverride >= 0.0f ? bandOverride : g_perfBounceBandChunks.load(),
        0.0f, 32.0f);
    ubo->perfBandParams[2] = perfMode ? 1.0f : 0.0f;
    // w：远场贴图降档起点（格，0=关）。material_resolve.glsl 消费
    // （2026-11-15：8 区块以外材质贴图按距离抬 mip，默认 128）。
    ubo->perfBandParams[3] = matTexFarLodDistance();
  }

  ubo->giRayParams[0] = static_cast<float>(giNearRateLevel());
  // 2026-11-04 A1：y = GI 时域重投影开关（rgen_gi_temporal.glsl 读 >0.5）。
  // y/z/w 此前恒 0，借 y 不动 UBO 布局；ORION_GI_TEMPORAL=0 回旧路径。
  ubo->giRayParams[1] = giTemporalEnabled() ? 1.0f : 0.0f;
  // z：GI 可见性门控（太阳全遮蔽 + 局部光 cell 无灯 ⇒ 不发 GI 射线）
  ubo->giRayParams[2] = giVisibilityGateEnabled() ? 1.0f : 0.0f;
  // w：glossy 反射链的俄罗斯轮盘（rgen_glossy.glsl 消费）
  ubo->giRayParams[3] = glossyRrEnabled() ? 1.0f : 0.0f;

  populateHpParams(ubo);

  const int directLightModeCurrent = directLightMode();

  static int previousDirectLightMode = directLightModeCurrent;

  if (directLightModeCurrent != previousDirectLightMode) {
    previousDirectLightMode = directLightModeCurrent;
    g_sparseRateHistoryReset.store(true, std::memory_order_relaxed);
  }

  const bool spatialPassWillRun =
      directLightModeCurrent >= 1 &&
      g_vptRestirSpatialPipeline != VK_NULL_HANDLE &&
      k2DirectIndirectSplitEnabled();
  g_vptRestirSpatialActiveFrame = spatialPassWillRun;
  ubo->sparseParams[0] =
      spatialPassWillRun ? 2.0f : static_cast<float>(directLightModeCurrent);
  const float sparseRateForMask = sparseSamplingRateEffective();

  g_sparseEffectiveRate.store(sparseRateForMask, std::memory_order_relaxed);
  g_sparseEffectiveFrameIndex.store(static_cast<uint32_t>(nextFrame),
                                    std::memory_order_relaxed);

  ubo->sparseParams[1] = sparseRateForMask * 100.0f;
  ubo->sparseParams[2] = static_cast<float>(rtxdiReuseInactiveEnabled());

  // 2026-11-02：诊断。稀疏 A/B 需要先确认三件事有没有真的传进来 ——
  // 请求率、折算后的有效率、以及非活跃像素是否进 reservoir
  // tail（sparseParams.z）。 不能用 static 打一次：第一帧时 RTLog 到 Java
  // logger 的通道还没接好，那条会丢； 改成每 300 帧（约 5 秒）刷一条，用
  // Flushed 保证落盘。只读 env / 已缓存开关。
  if ((static_cast<uint32_t>(nextFrame) % 300u) == 0u) {
    RTLog(std::string("[SPARSE-DIAG] frame=") + std::to_string(nextFrame) +
          " request=" + std::to_string(sparseRatePercent()) +
          "% effective=" + std::to_string(sparseRateForMask) +
          " inactiveReuse=" + std::to_string(rtxdiReuseInactiveEnabled()) +
          " perfTs=" + std::to_string(perfTimestampsEnabled() ? 1 : 0) +
          " dlssRR=" + std::to_string(g_dlssRRReady ? 1 : 0) +
          " directLightMode=" + std::to_string(directLightModeCurrent));
  }
  ubo->sparseParams[3] =
      g_sparseHistoryValid.load(std::memory_order_relaxed) ? 1.0f : 0.0f;

  // The world clock survives reloads, sleep and time commands. One phase
  // drives the visible disk, atmospheric scattering and direct moonlight.
  ubo->sssParams[2] = lunarOrbitPhase;
  double endDays = 0.0;

  double sunPhaseForThisDimension = overworldTimePhase;
  if (std::fabs(dimensionCode - 3.0f) < 0.25f) {
    // The End has no moon. JNI sends integer world days in its phase slot.
    // Match the original session-local epoch, including on existing saves.
    const double now = double(lunarOrbitPhase) + double(overworldTimePhase);
    static const double firstEndVisit = now;
    ubo->sssParams[2] = 0.0f;
    // Keep the tracking orbit, planet, moon and rings on one clock.
    // iceSurface advances weather at 11 times this rate.
    endDays = (now - firstEndVisit) * (3.0 / 44.0);
    const bool endHistory = cameraHistoryValid &&
        std::fabs(ubo->weatherParams[2] - 3.0f) < 0.25f;
    const float previousTime = ubo->galaxyParams[1];
    float previousPole[3]{}, previousMeridian[3]{};
    std::memcpy(previousPole, &ubo->endPhoto[3][1], sizeof(previousPole));
    std::memcpy(previousMeridian, &ubo->endPhoto[4][1], sizeof(previousMeridian));
    sunPhaseForThisDimension = EndBelt::update(endDays,
        ubo->endSun, ubo->endBody, ubo->endPhoto);
    // Saturn and Neptune use only .x for point flux in iceSpace().
    // Preserve the preceding orientation for primary sky motion vectors.
    const double elapsed = std::remainder(endDays * 1200.0 - previousTime, 4800.0);
    const bool continuous = endHistory && std::fabs(elapsed) < 0.25;
    std::memcpy(&ubo->endPhoto[5][1], continuous ? previousPole : &ubo->endPhoto[3][1], sizeof(previousPole));
    std::memcpy(&ubo->endPhoto[7][1], continuous ? previousMeridian : &ubo->endPhoto[4][1], sizeof(previousMeridian));
  }
  ubo->historyParamsPadding1 = std::clamp(
      static_cast<float>(sunPhaseForThisDimension), 0.0f, 0.99999994f);
  ubo->playerX = static_cast<float>(playerX);
  ubo->playerY = static_cast<float>(playerY);
  ubo->playerZ = static_cast<float>(playerZ);
  ubo->playerInWater =
      playerInWater > 1.5f ? 2.0f : (playerInWater > 0.5f ? 1.0f : 0.0f);
  ubo->playerVelocityX = static_cast<float>(playerVelocityX);
  ubo->playerVelocityY = static_cast<float>(playerVelocityY);
  ubo->playerVelocityZ = static_cast<float>(playerVelocityZ);
  ubo->playerHorizontalSpeed =
      std::sqrt(ubo->playerVelocityX * ubo->playerVelocityX +
                ubo->playerVelocityZ * ubo->playerVelocityZ);

  const bool nowInWater = ubo->playerInWater > 0.5f;
  const bool nearbyWaterSurfaceOk =
      waterSurfaceY > -500.0 &&
      std::fabs(ubo->playerY - static_cast<float>(waterSurfaceY)) <= 32.0f;
  if (nowInWater || !g_waterSimPlayerStateValid || nearbyWaterSurfaceOk) {
    g_waterSimLastSurfaceY = static_cast<float>(waterSurfaceY);
  }

  // 2026-11-16：近水探针值每帧都记（水里 = 真水柱顶面；岸上 = 96 格
  // 探针结果或 playerY-1000 哨兵），供焦散图近水门使用。
  g_waterNearbySurfaceY = static_cast<float>(waterSurfaceY);

  if (g_waterSimPlayerStateValid && nowInWater != g_waterSimPlayerWasInWater &&
      g_waterSimLastSurfaceY > -500.0f &&
      std::fabs(ubo->playerY - g_waterSimLastSurfaceY) <= 2.5f) {
    const float eventSpeed =
        std::sqrt(ubo->playerVelocityX * ubo->playerVelocityX +
                  ubo->playerVelocityY * ubo->playerVelocityY +
                  ubo->playerVelocityZ * ubo->playerVelocityZ);
    g_waterSimPendingImpulse = true;
    g_waterSimPendingImpulseX = ubo->playerX;
    g_waterSimPendingImpulseZ = ubo->playerZ;
    g_waterSimPendingImpulseStrength =
        (nowInWater ? 1.0f : -1.0f) *
        (0.42f + 0.05f * std::min(eventSpeed, 8.0f));
    g_waterSimKeepAliveSeconds = 8.0f;
  }

  g_waterSimPlayerStateValid = true;
  g_waterSimPlayerWasInWater = nowInWater;

  bool maskValidSnapshot = false;
  float maskOriginXSnapshot = 0.0f;
  float maskOriginZSnapshot = 0.0f;
  {
    std::lock_guard<std::mutex> guard(g_waterSimMaskMutex);
    maskValidSnapshot = g_waterSimMaskValid;
    maskOriginXSnapshot = g_waterSimMaskOriginX;
    maskOriginZSnapshot = g_waterSimMaskOriginZ;
  }
  const bool nearbyWaterActive = maskValidSnapshot && nearbyWaterSurfaceOk;

  ubo->waterSurfaceY = g_waterSimLastSurfaceY;
  ubo->waterSimOriginX = g_waterSimOriginX;
  ubo->waterSimOriginZ = g_waterSimOriginZ;
  ubo->waterSimTexelWorldSize = WATER_SIM_TEXEL_WORLD_SIZE;
  ubo->waterSimReadLayer = g_waterSimReadLayer;
  ubo->waterSimEnabled =
      (g_waterSimOriginValid &&
       (nowInWater || nearbyWaterActive || g_waterSimPendingImpulse ||
        g_waterSimKeepAliveSeconds > 0.0f || waterWindStrength() > 0.0f))
          ? 1u
          : 0u;
  ubo->waterSimImpulsePending = g_waterSimPendingImpulse ? 1u : 0u;
  // 2026-11-22 Round 2: publish 48x48 water biome+mask window via dead
  // glassCausticParams lane.
  ubo->glassCausticParams[0] = maskOriginXSnapshot;
  ubo->glassCausticParams[1] = maskOriginZSnapshot;
  ubo->glassCausticParams[2] = 1.0f / static_cast<float>(WATER_SIM_MASK_EXTENT);
  // 0.25 keeps only the regional biome grid live in flight. The existing
  // >= 0.5 tests still require a nearby surface for tint, wakes and shore.
  ubo->glassCausticParams[3] = !maskValidSnapshot ? 0.0f :
      ((nowInWater || nearbyWaterSurfaceOk) ? 1.0f : 0.25f);
  const bool camInWaterNow = cameraInWater > 0.5f;
  const float underwaterSkyFactor =
      camInWaterNow ? std::clamp(cameraInWater - 1.0f, 0.0f, 1.0f) : 1.0f;
  ubo->cameraInWater = camInWaterNow ? 1u : 0u;
  g_cameraInWater.store(ubo->cameraInWater, std::memory_order_relaxed);
  // 2026-11-21 车道改写：GLSL vec4 waterSimImpulse 原装玩家入水脉冲
  // （着色端零读者 —— sim 侧走 push 常量不经此路），改载群系水色
  // (R, G, B, valid)。2026-11-21 顾问轮1（F6）：C++ 字段同步改名为
  // waterBiomeTintR/G/B/Valid（布局零变化），语义见 rt_test.rgen
  // waterBiomeTint() 注释。玩家入水脉冲量走 Water.cpp push
  // （g_waterSimPendingImpulse*）。
  ubo->waterBiomeTintR = g_waterBiomeTintR.load();
  ubo->waterBiomeTintG = g_waterBiomeTintG.load();
  ubo->waterBiomeTintB = g_waterBiomeTintB.load();
  ubo->waterBiomeTintValid = g_waterBiomeTintValid.load() ? 1.0f : 0.0f;

  ubo->weatherParams[0] = std::clamp(static_cast<float>(precipitation), 0.0f, 1.0f);
  populateCirrusParams(ubo->highCloudParams);
  populateCloudCityLights(ubo->cityLights, ubo->frameCount);
  ubo->surfacePrecipitation[0] = std::clamp(liquidRain, 0.0f, 1.0f);
  ubo->surfacePrecipitation[1] = std::clamp(snowfall, 0.0f, 1.0f);
  ubo->surfacePrecipitation[2] = ubo->surfacePrecipitation[3] = 0.0f;
  g_waterWeatherRain.store(ubo->surfacePrecipitation[0]);
  ubo->weatherParams[1] =
      std::clamp(static_cast<float>(thunderLevel), 0.0f, 1.0f);
  ubo->weatherParams[2] = static_cast<float>(dimensionCode);
  ubo->weatherParams[3] =
      std::clamp(g_cloudSunForwardScattering.load(), 0.0f, 1.0f);

  ubo->auroraParams[0] = std::clamp(g_auroraStrength.load(), 0.0f, 1.0f);
  ubo->auroraParams[1] = std::clamp(g_auroraBrightness.load(), 0.0f, 3.0f);
  ubo->auroraParams[2] = std::clamp(g_auroraFlowSpeed.load(), 0.0f, 4.0f);
  ubo->auroraParams[3] = 0.0f;

  ubo->rtSampleParams[0] = std::clamp(g_perfRtSpp.load(), 0.5f, 4.0f);

  g_perfL10SppForLog.store(ubo->rtSampleParams[0], std::memory_order_relaxed);
  ubo->rtSampleParams[1] = g_giRoulette.load() != 0u ? 1.0f : 0.0f;
  // First-bounce guiding uses the split full-resolution GI trace only.
  ubo->rtSampleParams[2] = ubo->giHalfParams[0] == 0.0f ? static_cast<float>(g_pathGuiding.load()) : 0.0f;
  ubo->rtSampleParams[3] =
      waterAdaptiveEnabled() ? static_cast<float>(smoothedGpuFrameMs()) : 0.0f;

  static std::atomic<int> auroraGateLogs{0};
  if (ubo->auroraParams[0] > 0.01f && auroraGateLogs.load() < 3) {
    auroraGateLogs.fetch_add(1);
    fprintf(stderr,
            "[RTX-AURORA] gate: strength=%.3f dim=%.2f rain=%.2f phase=%.4f\n",
            ubo->auroraParams[0], ubo->weatherParams[2], ubo->weatherParams[0],
            static_cast<float>(overworldTimePhase));
    fflush(stderr);
  }

  const float requestedDimension = static_cast<float>(dimensionCode);
  constexpr float anchorDistance = 8192.0f;
  const float anchorDeltaX = static_cast<float>(playerX) - g_cloudWorldAnchorX;
  const float anchorDeltaZ = static_cast<float>(playerZ) - g_cloudWorldAnchorZ;
  if (!g_cloudWorldAnchorValid ||
      requestedDimension != g_cloudWorldAnchorDimension ||
      anchorDeltaX * anchorDeltaX + anchorDeltaZ * anchorDeltaZ >
          anchorDistance * anchorDistance) {
    g_cloudWorldAnchorX =
        std::floor(static_cast<float>(playerX) / 2048.0f) * 2048.0f;
    g_cloudWorldAnchorZ =
        std::floor(static_cast<float>(playerZ) / 2048.0f) * 2048.0f;
    g_cloudWorldAnchorDimension = requestedDimension;
    g_cloudWorldAnchorValid = true;
    g_volumetricCloudHistoryNeedsClear.store(true);
  }
  populateCloudParams(ubo->cloudParams);
  // The End has no atmosphere. Override only the frame copy so returning
  // to another dimension restores the user's fog settings immediately.
  if (std::fabs(dimensionCode - 3.0f) < 0.25f) {
    ubo->cloudParams[28] = 0.0f; // cloudParams7.x: froxel and analytic fog
    ubo->cloudParams[29] = 0.0f; // cloudParams7.y: base extinction
  }
  populateSkyParams(ubo->skyParams);
  populateSkyModelParams(ubo->skyModelParams);
  populateUeCloudParams(ubo->ueCloudA, ubo->ueCloudB);
  // Negative thickness tags the Yunjing layout. Override only this frame,
  // so every pass (including composite) agrees and legacy settings survive.
  if (ubo->skyModelParams[0] > 0.5f && ubo->ueCloudB[3] <= -300.0f &&
      ubo->ueCloudB[3] >= -12000.0f) {
    ubo->cloudParams[1] = -ubo->ueCloudB[3];
  }
  populateAtmoParams(ubo->atmoParams0, ubo->atmoParams1, ubo->atmoParams2);
  applyTimeOfDayAtmoProfile(ubo->atmoParams0, ubo->atmoParams1,
                            static_cast<float>(overworldTimePhase),
                            ubo->weatherParams[0], ubo->weatherParams[2]);
  populateMoonParams(ubo->moonParams);
  populateFogMoodParams(ubo->fogMoodParams);
  ubo->fogMoodParams[2] = underwaterSkyFactor;
  {
    const bool hasWaterSectionsInit =
        !g_tlasWaterSectionCountValid.load(std::memory_order_relaxed) ||
        g_tlasWaterSectionCount.load(std::memory_order_relaxed) > 0u;
    ubo->fogMoodParams[3] = hasWaterSectionsInit ? 1.0f : 0.0f;
  }
  populateWindParams(ubo->windParams);
  populateGalaxyParams(ubo->galaxyParams);
  if (std::fabs(dimensionCode - 3.0f) < 0.25f) {
    // The retired galaxy yaw/mix lanes are unused in the End sky.
    const uint64_t rect = endStoneRegion.load();
    std::memcpy(&ubo->galaxyParams[2], &rect, sizeof(rect));
    const double radius = std::asin(695700.0 / (149597870.7 * ubo->endPhoto[6][3]));
    ubo->skyParams[2] = float(radius * 360.0 / 3.141592653589793);
    ubo->sssParams[1] = float(std::tan(radius));
    // Stable simulation time. Flow, veil and storm periods divide 4800 s.
    ubo->galaxyParams[1] = float((endDays - 4.0 * std::floor(endDays / 4.0)) * 1200.0);
    ubo->galaxyParams[0] = float(std::remainder(endDays / 25.38, 1.0) * 6.28318530718);
  }
  populateGodRayParams(ubo->godRayParams);
  populateGroundMistParams(ubo->godRayParams + 4);

  // ClientWeather advances once before camera effects and both particle paths.
  // Coverage is preweighted so the live user slider still works in world mode.
  ubo->skyModelParams[1] = 0.0f;
  if (dimensionCode == 1.0f) {
    ubo->windParams[1] = std::clamp(weatherWind, 0.0f, 2.5f);
    if (presetWeight > 0.0f) {
      // The retired dust preset argument now carries dry overcast. Keep the
      // dust channel zero. skyParams1.z was constant 1 and is hashed by Sky.cpp.
      if (overcast > 0.0f) {
        const float amount = std::clamp(overcast, 0.0f, 1.0f);
        const float sunY = solarLatitudeCos() * std::sin(overworldTimePhase * 6.28318530718f);
        const float x = std::clamp((sunY + 0.06f) / 0.06f, 0.0f, 1.0f);
        const float daylight = amount * x * x * (3.0f - 2.0f * x);
        ubo->skyParams[6] = 1.0f - amount;
        // The disk multiplier is shared by the moon. Release it after sunset.
        ubo->skyParams[0] *= 1.0f - daylight;
        ubo->skyParams[4] *= 1.0f - 0.86f * daylight;
        // Keep the legacy LUT enable lane >= 1. The sky hash includes this lane.
        const float mist = std::clamp(mistWeight, 0.0f, amount);
        ubo->skyParams[5] = 1.0f + mist;
        ubo->atmoParams1[1] *= 1.0f + 0.12f * mist * x * x * (3.0f - 2.0f * x);
      }
      ubo->cloudParams[2] = std::clamp(
          ubo->cloudParams[2] * (1.0f - presetWeight) + presetCoverage, 0.0f, 1.0f);

    }
  }

  // 2026-11-20（根因修复）：volumetric_light.comp 的入口判据是
  //     if(cam.godRayParams0.x < 0.5 || |dimension-1| >= 0.25) → 写中性值
  // 而这个 .x 车道**从未被写入过**（本仓库只写过 godRayParams0.z = 湿度包络），
  // 于是它恒为 0 ⇒ 每个像素都写 rgb=0 / a=1，整条老链在"运行但不出画面"。
  // GPU 回读实证：[GODRAY PROBE] rgb mean=0.000000 a mean=1.000000。
  // 这里补上真正的开关（与 C++ 的 g_godRayEnabled 同源），放在 populate 之后。
  ubo->godRayParams[0] = g_godRayEnabled.load() ? 1.0f : 0.0f;
  {
    static uint32_t gateProbeCounter = 0u;
    if ((gateProbeCounter++ % 300u) == 0u) {
      RTLog(std::string("[GODRAY GATE] master=") +
            std::to_string(ubo->godRayParams[0]) +
            " dimension=" + std::to_string(ubo->weatherParams[2]) +
            " godRayParams0z=" + std::to_string(ubo->godRayParams[2]));
    }
  }

  // 2026-11-13：湿度时间包络（约 3 秒时间常数）→ godRayParams0.z（空闲车道）。
  // 目的：雨停/开始时，"雾顶硬边"与"平流雾出现"不要在一帧内跳变。
  // 必须写在 populateGodRayParams 之后（那个函数会把 [2] 清 0）。
  {
    const float rainTarget =
        std::min(std::max(ubo->weatherParams[0], 0.0f), 1.0f);
    float envelope = g_fogWetnessEnvelope.load();
    envelope += (rainTarget - envelope) * 0.00554f; // τ≈3s @60fps
    g_fogWetnessEnvelope.store(envelope);
    ubo->godRayParams[2] = envelope;
  }
  populateRainWallParams(ubo->rainWallParams);
  populateWaterStyleParams(ubo->waterStyleParams);
  populateCloudMsParams(ubo->cloudMsParams);
  populateCloudMarchParams(ubo->cloudMarchParams);
  populateWaterParams(ubo->waterParams);
  populateCloudPhiParams(ubo->cloudPhiParams);
  populateCloudLightParams(ubo->cloudLightParams);
  populateCloudShapeParams(ubo->cloudShapeParams);
  populateCloudMoonParams(ubo->cloudMoonParams);
  populateCloudShape2Params(ubo->cloudShape2Params);
  populateCloudAmbientParams(ubo->cloudAmbientParams);
  populateCloudMsParams2(ubo->cloudMsParams2);
  populateCloudLightParams2(ubo->cloudLightParams2);
  populateCloudProfileParams(ubo->cloudProfileParams);
  populateCloudDetailParams(ubo->cloudDetailParams);
  populateFogExtrasParams(ubo->fogExtrasParams);
  populateCloudTemporalParams(ubo->cloudTemporalParams);
  populateCloudAerialParams(ubo->cloudAerialParams);

#if 0
    {
        const bool foamPublished =
            g_waterFoamAvailable.load() &&
            g_waterFoamLayoutReady &&
            g_waterFoamOriginValid;
        ubo->pomParams[1] = foamPublished ? g_waterFoamOriginX : 0.0f;
        ubo->pomParams[2] = foamPublished ? g_waterFoamOriginZ : 0.0f;
        ubo->pomParams[3] =
            foamPublished ? WATER_FOAM_TEXEL_WORLD_SIZE : 0.0f;
        ubo->cloudAerialParams[3] = foamPublished
            ? static_cast<float>(g_waterFoamReadLayer)
            : 0.0f;
    }
#endif

  populateCloudSkyHueParams(ubo->cloudSkyHueParams);
  cloud_storm::pack(ubo->storm,pendingCloudStorm,ubo->cloudParams[0],ubo->cloudParams[1],
                    ubo->cloudSkyHueParams[1],ubo->weatherParams[0],ubo->weatherParams[1],ubo->weatherParams[2]);
  if(ubo->storm[0][3]>0.f){
    static thread_local int loggedSeed=-1;
    if(loggedSeed!=pendingCloudStorm.seed){
      loggedSeed=pendingCloudStorm.seed;
      RTLog("[CLOUD V14] thunder kind="+std::to_string(pendingCloudStorm.kind)+
            " seed="+std::to_string(loggedSeed)+" level="+std::to_string(ubo->weatherParams[1]));
    }
  }
  pendingCloudStorm={};
  populateCloudPhysicsParams(ubo->cloudPhysicsParams);
  populateCloudDensityRandParams(ubo->cloudDensityRandParams);
  // Only xy are used by cloud noise. zw carry conservative world Y limits.
  orionWorldHeight(ubo->cloudDensityRandParams[2], ubo->cloudDensityRandParams[3]);

  {
    const uint64_t sharcAddresses[4] = {
        g_sharcHashEntriesAddress, g_sharcAccumulationAddress,
        g_sharcResolvedAddress, g_sharcLockAddress};

    for (uint32_t sharcIndex = 0u; sharcIndex < 4u; ++sharcIndex) {
      ubo->sharcBuffersLo[sharcIndex] =
          static_cast<uint32_t>(sharcAddresses[sharcIndex] & 0xFFFFFFFFull);
      ubo->sharcBuffersHi[sharcIndex] =
          static_cast<uint32_t>(sharcAddresses[sharcIndex] >> 32u);
    }

    const float sharcSceneScaleValue = sharcSceneScale();

    const float sharcRadianceScaleValue = 1000.0f;
    uint32_t sharcSceneScaleBits = 0u;
    uint32_t sharcRadianceScaleBits = 0u;
    std::memcpy(&sharcSceneScaleBits, &sharcSceneScaleValue, sizeof(uint32_t));
    std::memcpy(&sharcRadianceScaleBits, &sharcRadianceScaleValue,
                sizeof(uint32_t));

    ubo->sharcCacheParams[0] = g_sharcBuffersReady ? sharcSceneScaleBits : 0u;
    ubo->sharcCacheParams[1] =
        g_sharcBuffersReady ? g_sharcEntryCountResolved : 0u;
    ubo->sharcCacheParams[2] =
        g_sharcBuffersReady ? sharcRadianceScaleBits : 0u;
    uint32_t lane = sharcModeLane();
    static const bool adaptive = [] {
      const char* value = std::getenv("ORION_SHARC_ADAPTIVE");
      return !value || value[0] != '0';
    }();
    static uint32_t stableFrames = 0, lastFrame = 0, lastLane = 0;
    static uint64_t lastTerrain = 0;
    static float lastSun = 0, lastRain = 0, lastThunder = 0, lastDimension = 0;
    const uint32_t base = (lane >> 8u) & 255u;
    if (adaptive && base >= 2u && base < 8u && (lane & 255u) >= 3u) {
      bool stable = ubo->historyValid && lastFrame + 1u == ubo->frameCount &&
          lane == lastLane && lastTerrain == g_terrainBlasMutationSerial &&
          std::fabs(ubo->historyParamsPadding1 - lastSun) < 0.0005f &&
          std::fabs(ubo->weatherParams[0] - lastRain) < 0.001f &&
          std::fabs(ubo->weatherParams[1] - lastThunder) < 0.001f &&
          ubo->weatherParams[2] == lastDimension &&
          std::fabs(ubo->projInverse[5] - ubo->prevProjInverse[5]) < 0.0001f;
      for (int i = 0; i < 15 && stable; ++i)
        stable = std::fabs(ubo->viewInverse[i] - ubo->prevViewInverse[i]) <
                 (i < 12 ? 0.0001f : 0.0005f);
      stableFrames = stable ? std::min(60u, stableFrames + 1u) : 0u;
      lastFrame = ubo->frameCount;
      lastLane = lane;
      lastTerrain = g_terrainBlasMutationSerial;
      lastSun = ubo->historyParamsPadding1;
      lastRain = ubo->weatherParams[0];
      lastThunder = ubo->weatherParams[1];
      lastDimension = ubo->weatherParams[2];
      const uint32_t extra = stableFrames >= 60u ? 2u : stableFrames >= 20u ? 1u : 0u;
      lane = (lane & ~0xff00u) | (std::min(8u, base + extra) << 8u);
    } else {
      stableFrames = lastLane = 0u;
    }
    ubo->sharcCacheParams[3] = lane;
  }
  populateWaterWaveParams(ubo->waterWaveParams);
  populateWaterWaveShapeParams(ubo->waterWaveShapeParams);
  populateWaterSssParams(ubo->waterSssParams);
  populateWaterFftParams(ubo->waterFftParams);

  g_cameraHistoryValid = true;
  g_lastCameraFrame = nextFrame;

  g_sparseHistoryValid.store(true, std::memory_order_relaxed);
}

// ============================================================
// 2026-11-04 阶段 0：确定性抓帧哈希（重构回归安全网）
//
// 为什么需要：现有 benchmark 只记帧时间，回答不了"画面有没有变"。
// 拆 rgen / 折叠 traceRay 这类重构必须能判定行为是否逐位一致，否则
// 一旦画面出问题，无法区分"重构引入的 bug"和噪声。
//
// 读哪张图：g_rtOutputImage —— 它是 DLSS-RR 的**输入**、渲染分辨率的
// HDR 结果（rgba16f）。因此不受超分、补帧、swapchain/present 路径影响，
// 正是重构最直接的作用对象。
//
// 用法：ORION_CAPTURE_HASH=<帧号> 启动客户端。到达该帧时读回图像，
// 对原始字节算 FNV-1a 64，写一行到 rt_debug.log：
//   [CAPTURE] frame=N hash=0x... w=.. h=.. nonzero=..
// 改前/改后各跑一次，比对同一帧号的 hash 即可判定逐位一致。
//
// 为什么在帧首读：主 command buffer 此刻还在录制、未提交，直接往里插
// copy 会读到半成品。帧首单独提交一个 cb 并 waitIdle，拿到的是上一帧
// 已完成的最终结果 —— 固定帧号下同样可复现。
// ============================================================
static void orionCaptureDeterministicFrameHash() {
  static bool parseDone = false;
  static long targetFrame = -1;

  if (!parseDone) {
    parseDone = true;

    const char *env = std::getenv("ORION_CAPTURE_HASH");

    if (env != nullptr && env[0] != '\0') {
      targetFrame = std::atol(env);
    }
  }

  if (targetFrame < 0)
    return;

  if (static_cast<long>(g_perfL10FrameSerial) != targetFrame)
    return;

  if (g_rtOutputImage == VK_NULL_HANDLE)
    return;

  if (g_rtOutputWidth == 0u || g_rtOutputHeight == 0u)
    return;

  if (g_rtOutputLayout == VK_IMAGE_LAYOUT_UNDEFINED)
    return;

  // rgba16f = 8 字节/像素
  const VkDeviceSize imageBytes = static_cast<VkDeviceSize>(g_rtOutputWidth) *
                                  static_cast<VkDeviceSize>(g_rtOutputHeight) *
                                  8ull;

  VkBuffer buffer = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;

  VkBufferCreateInfo bufferInfo{};
  bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  bufferInfo.size = imageBytes;
  bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

  if (vkCreateBuffer(g_device, &bufferInfo, nullptr, &buffer) != VK_SUCCESS) {
    RTLogFlushed("[CAPTURE] buffer create failed");

    return;
  }

  VkMemoryRequirements req{};
  vkGetBufferMemoryRequirements(g_device, buffer, &req);

  VkMemoryAllocateInfo allocInfo{};
  allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  allocInfo.allocationSize = req.size;
  allocInfo.memoryTypeIndex =
      findMemoryType(g_physicalDevice, req.memoryTypeBits,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);

  if (allocInfo.memoryTypeIndex == 0xFFFFFFFFu ||
      vkAllocateMemory(g_device, &allocInfo, nullptr, &memory) != VK_SUCCESS) {
    vkDestroyBuffer(g_device, buffer, nullptr);

    RTLogFlushed("[CAPTURE] memory allocate failed");

    return;
  }

  vkBindBufferMemory(g_device, buffer, memory, 0u);

  VkCommandBufferAllocateInfo cmdAlloc{};
  cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  cmdAlloc.commandPool = g_rtCommandPool;
  cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cmdAlloc.commandBufferCount = 1u;

  if (vkAllocateCommandBuffers(g_device, &cmdAlloc, &cmd) != VK_SUCCESS) {
    vkFreeMemory(g_device, memory, nullptr);
    vkDestroyBuffer(g_device, buffer, nullptr);

    RTLogFlushed("[CAPTURE] command buffer allocate failed");

    return;
  }

  VkCommandBufferBeginInfo beginInfo{};
  beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

  vkBeginCommandBuffer(cmd, &beginInfo);

  VkImageMemoryBarrier toTransfer{};
  toTransfer.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  toTransfer.oldLayout = g_rtOutputLayout;
  toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  toTransfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  toTransfer.image = g_rtOutputImage;
  toTransfer.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  toTransfer.subresourceRange.levelCount = 1u;
  toTransfer.subresourceRange.layerCount = 1u;
  toTransfer.srcAccessMask =
      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                       nullptr, 1u, &toTransfer);

  VkBufferImageCopy region{};
  region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  region.imageSubresource.layerCount = 1u;
  region.imageExtent.width = g_rtOutputWidth;
  region.imageExtent.height = g_rtOutputHeight;
  region.imageExtent.depth = 1u;

  vkCmdCopyImageToBuffer(cmd, g_rtOutputImage,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1u,
                         &region);

  VkImageMemoryBarrier toRead = toTransfer;
  toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  toRead.newLayout = g_rtOutputLayout;
  toRead.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0u, 0u, nullptr, 0u,
                       nullptr, 1u, &toRead);

  vkEndCommandBuffer(cmd);

  VkSubmitInfo submit{};
  submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit.commandBufferCount = 1u;
  submit.pCommandBuffers = &cmd;

  if (vkQueueSubmit(g_queue, 1u, &submit, VK_NULL_HANDLE) == VK_SUCCESS) {
    vkQueueWaitIdle(g_queue);

    void *mapped = nullptr;

    if (vkMapMemory(g_device, memory, 0u, VK_WHOLE_SIZE, 0u, &mapped) ==
        VK_SUCCESS) {
      const uint8_t *bytes = static_cast<const uint8_t *>(mapped);

      uint64_t hash = 14695981039346656037ull;
      size_t nonZero = 0u;

      for (VkDeviceSize i = 0u; i < imageBytes; ++i) {
        const uint8_t byte = bytes[i];

        if (byte != 0u)
          ++nonZero;

        hash ^= byte;
        hash *= 1099511628211ull;
      }

      char line[256];

      std::snprintf(line, sizeof(line),
                    "[CAPTURE] frame=%ld hash=0x%016llx w=%u h=%u "
                    "nonzero=%zu bytes=%llu",
                    targetFrame, static_cast<unsigned long long>(hash),
                    g_rtOutputWidth, g_rtOutputHeight, nonZero,
                    static_cast<unsigned long long>(imageBytes));

      RTLogFlushed(std::string(line));

      vkUnmapMemory(g_device, memory);
    }
  }

  vkFreeCommandBuffers(g_device, g_rtCommandPool, 1u, &cmd);
  vkFreeMemory(g_device, memory, nullptr);
  vkDestroyBuffer(g_device, buffer, nullptr);
}

// ============================================================
// 2026-11-30 天空剪影闪烁探针（诊断用，默认零开销）
//
// 目的：判定"远处地形剪影在天空闪烁"伪影到底落在哪一侧——
//   · 原始 RT 输出（g_rtOutputImage，DLSS 的输入）里就有 ⇒ 输入侧
//     （TLAS/BLAS/实例竞态等幽灵几何，DLSS 无辜）；
//   · 原始输出干净 ⇒ DLSS-SR 时域侧（重投影/无效深度处理）。
// 深度图（g_dlssDepthImage，R32）一并低频采样，用于核对该帧的
// depth 是否也出现幽灵几何（输入侧时 depth 会同步出现）。
//
// 用法：ORION_RT_PROBE=1 启动客户端。游戏内在 run 目录放一个
// rt_probe_trigger 文件（PowerShell: New-Item run\rt_probe_trigger），
// 下一帧起连续 ORION_RT_PROBE_FRAMES（默认 300）帧逐帧读回
// g_rtOutputImage 写入 run\rt_probe\color_<serial>.bin（rgba16f 裸字节），
// 每 8 帧加写 depth_<serial>.bin（R32 裸字节）。抓完打印
// [RT-PROBE] done，分析在 _tmp 侧用 Python 完成。
// 复用 ORION_CAPTURE_HASH 的帧首 one-shot submit + waitIdle 模式。
// ============================================================
// ---- RT-PROBE 跨函数共享状态（帧首探针 + trace-done 帧内快照两处使用）----
static bool s_rtProbeArmed = false;
static bool s_rtProbeArmDone = false;
static uint32_t s_rtProbeFramesRemaining = 0u;
static uint32_t s_rtProbeFramesTotal = 300u;
static uint32_t s_rtProbePollCount = 0u;
// 自动模式：无需触发文件，定时开窗（ORION_RT_PROBE_AUTO=1 时启用）。
static bool s_rtProbeAuto = false;
static uint32_t s_rtProbeAutoWindows = 0u;
static uint32_t s_rtProbeAutoMaxWindows = 3u; // ORION_RT_PROBE_WINDOWS
static uint32_t s_rtProbeAutoIntervalPolls =
    1200u; // 每 poll=1 帧 ⇒ ~20s(60fps)/5s(230fps)/窗
static VkBuffer s_rtProbeMidBuffer = VK_NULL_HANDLE;
static VkDeviceMemory s_rtProbeMidMemory = VK_NULL_HANDLE;
static void *s_rtProbeMidMapped = nullptr;

// 2026-11-30：帧内快照 —— 在 frame:trace-done（RT 腿之后、全部后期 pass 之前）
// 把 g_rtOutputImage 拷进常驻 HOST_VISIBLE 缓冲。帧首探针把它作为
// mid_<serial>.bin 落盘，与帧末 color_<serial>.bin 对比：坏值已在 mid = RT
// 侧（K1/compose）， 只在帧末 = 后期链（雾 apply / NRD /
// 远带）。仅探针窗口内零几条屏障+一次 copy。
static void rtProbeRecordMidFrameCopy(VkCommandBuffer cmd) {
  if (!s_rtProbeArmed || s_rtProbeFramesRemaining == 0u ||
      cmd == VK_NULL_HANDLE || g_rtOutputImage == VK_NULL_HANDLE ||
      g_rtOutputWidth == 0u || g_rtOutputHeight == 0u) {
    return;
  }

  if (s_rtProbeMidBuffer == VK_NULL_HANDLE) {
    const VkDeviceSize midBytes = static_cast<VkDeviceSize>(g_rtOutputWidth) *
                                  static_cast<VkDeviceSize>(g_rtOutputHeight) *
                                  8ull;

    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = midBytes;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    if (vkCreateBuffer(g_device, &bufferInfo, nullptr, &s_rtProbeMidBuffer) !=
        VK_SUCCESS) {
      return;
    }

    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(g_device, s_rtProbeMidBuffer, &req);

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = req.size;
    allocInfo.memoryTypeIndex =
        findMemoryType(g_physicalDevice, req.memoryTypeBits,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                           VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (allocInfo.memoryTypeIndex == 0xFFFFFFFFu) {
      allocInfo.memoryTypeIndex =
          findMemoryType(g_physicalDevice, req.memoryTypeBits,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }

    if (allocInfo.memoryTypeIndex == 0xFFFFFFFFu ||
        vkAllocateMemory(g_device, &allocInfo, nullptr, &s_rtProbeMidMemory) !=
            VK_SUCCESS ||
        vkBindBufferMemory(g_device, s_rtProbeMidBuffer, s_rtProbeMidMemory,
                           0u) != VK_SUCCESS ||
        vkMapMemory(g_device, s_rtProbeMidMemory, 0u, VK_WHOLE_SIZE, 0u,
                    &s_rtProbeMidMapped) != VK_SUCCESS) {
      if (s_rtProbeMidMemory != VK_NULL_HANDLE) {
        vkFreeMemory(g_device, s_rtProbeMidMemory, nullptr);
        s_rtProbeMidMemory = VK_NULL_HANDLE;
      }
      vkDestroyBuffer(g_device, s_rtProbeMidBuffer, nullptr);
      s_rtProbeMidBuffer = VK_NULL_HANDLE;
      s_rtProbeMidMapped = nullptr;
      return;
    }
  }

  VkImageMemoryBarrier toSrc{};
  toSrc.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  toSrc.oldLayout = g_rtOutputLayout;
  toSrc.newLayout = g_rtOutputLayout;
  toSrc.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  toSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  toSrc.image = g_rtOutputImage;
  toSrc.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  toSrc.subresourceRange.levelCount = 1u;
  toSrc.subresourceRange.layerCount = 1u;
  toSrc.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

  vkCmdPipelineBarrier(cmd,
                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                       nullptr, 1u, &toSrc);

  VkBufferImageCopy region{};
  region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  region.imageSubresource.layerCount = 1u;
  region.imageExtent.width = g_rtOutputWidth;
  region.imageExtent.height = g_rtOutputHeight;
  region.imageExtent.depth = 1u;

  vkCmdCopyImageToBuffer(cmd, g_rtOutputImage, g_rtOutputLayout,
                         s_rtProbeMidBuffer, 1u, &region);

  VkImageMemoryBarrier back = toSrc;
  back.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  back.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       0u, 0u, nullptr, 0u, nullptr, 1u, &back);
}

static void orionRtProbeFrameStartPoll() {
  static bool armDone = false;
  static bool &armed = s_rtProbeArmed;
  static uint32_t &framesRemaining = s_rtProbeFramesRemaining;
  static uint32_t &framesTotal = s_rtProbeFramesTotal;
  static uint32_t &pollCount = s_rtProbePollCount;

  if (!armDone) {
    armDone = true;

    const char *env = std::getenv("ORION_RT_PROBE");
    armed = env != nullptr && env[0] != '\0' && env[0] != '0';

    const char *envAuto = std::getenv("ORION_RT_PROBE_AUTO");
    s_rtProbeAuto =
        armed && envAuto != nullptr && envAuto[0] != '\0' && envAuto[0] != '0';

    const char *envWindows = std::getenv("ORION_RT_PROBE_WINDOWS");
    if (envWindows != nullptr && envWindows[0] != '\0') {
      const long parsedW = std::atol(envWindows);
      if (parsedW > 0 && parsedW <= 20) {
        s_rtProbeAutoMaxWindows = static_cast<uint32_t>(parsedW);
      }
    }

    const char *envFrames = std::getenv("ORION_RT_PROBE_FRAMES");
    if (envFrames != nullptr && envFrames[0] != '\0') {
      const long parsed = std::atol(envFrames);
      if (parsed > 0 && parsed <= 2000) {
        framesTotal = static_cast<uint32_t>(parsed);
      }
    }
  }

  if (!armed)
    return;

  if (framesRemaining == 0u) {
    // 自动模式（ORION_RT_PROBE_AUTO=1）：无需触发文件，每 pollInterval 帧
    // 自动开一窗（artifact 周期 ~1.2s，任意窗口必含坏帧）。手动模式照旧。
    if (s_rtProbeAuto) {
      if (s_rtProbeAutoWindows >= s_rtProbeAutoMaxWindows)
        return;
      if ((pollCount++ % s_rtProbeAutoIntervalPolls) != 0u)
        return;
      ++s_rtProbeAutoWindows;
    } else {
      // 每 30 帧查一次触发文件；命中即删除并开窗。
      if ((pollCount++ % 30u) != 0u)
        return;

      std::ifstream trigger(ResolveRTXRuntimePath("rt_probe_trigger").c_str());
      if (!trigger.good())
        return;
      trigger.close();
      std::remove(ResolveRTXRuntimePath("rt_probe_trigger").c_str());
    }

    framesRemaining = framesTotal;
    std::error_code probeFsEc;
    std::filesystem::create_directories(ResolveRTXRuntimePath("rt_probe"),
                                        probeFsEc);
    RTLogFlushed("[RT-PROBE] ON frames=" + std::to_string(framesTotal) +
                 " dir=" + (probeFsEc ? "FAIL" : "ok"));
    return;
  }

  if (g_rtOutputImage == VK_NULL_HANDLE || g_rtOutputWidth == 0u ||
      g_rtOutputHeight == 0u || g_rtOutputLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
    // 2026-11-30：无效帧（菜单/加载）不消耗窗口预算，保留待进世界后再开窗。
    static bool s_rtProbeInvalidLogged = false;
    if (!s_rtProbeInvalidLogged) {
      s_rtProbeInvalidLogged = true;
      RTLogFlushed("[RT-PROBE] rtOutput 未就绪，窗口预算保留");
    }
    return;
  }

  const uint32_t dumpSerial = framesTotal - framesRemaining;
  --framesRemaining;

  // 深度图每 8 帧采一次；布局未就绪则跳过。
  bool dumpDepth = (dumpSerial % 8u) == 0u &&
                   g_dlssDepthImage != VK_NULL_HANDLE &&
                   g_dlssDepthWidth == g_rtOutputWidth &&
                   g_dlssDepthHeight == g_rtOutputHeight &&
                   g_dlssDepthLayout != VK_IMAGE_LAYOUT_UNDEFINED;

  // 2026-11-30 云链取证：云解析图/云深度图每 4 帧采一次（坏帧嫌疑 =
  // volumetric_cloud_composite 的 bandWeight 轮廓线 + 陈旧云内容）。
  bool dumpCloud =
      (dumpSerial % 16u) == 0u &&
      g_volumetricCloudResolvedImage != VK_NULL_HANDLE &&
      g_volumetricCloudDepthImage != VK_NULL_HANDLE &&
      g_volumetricCloudWidth > 0u && g_volumetricCloudHeight > 0u &&
      g_volumetricCloudResolvedLayout != VK_IMAGE_LAYOUT_UNDEFINED &&
      g_volumetricCloudDepthLayout != VK_IMAGE_LAYOUT_UNDEFINED;

  const VkDeviceSize colorBytes = static_cast<VkDeviceSize>(g_rtOutputWidth) *
                                  static_cast<VkDeviceSize>(g_rtOutputHeight) *
                                  8ull;
  const VkDeviceSize depthBytes = static_cast<VkDeviceSize>(g_rtOutputWidth) *
                                  static_cast<VkDeviceSize>(g_rtOutputHeight) *
                                  4ull;
  const VkDeviceSize cloudBytes =
      static_cast<VkDeviceSize>(g_volumetricCloudWidth) *
      static_cast<VkDeviceSize>(g_volumetricCloudHeight) * 8ull;
  const VkDeviceSize cloudDepthBytes =
      static_cast<VkDeviceSize>(g_volumetricCloudWidth) *
      static_cast<VkDeviceSize>(g_volumetricCloudHeight) * 4ull;

  VkBuffer colorBuffer = VK_NULL_HANDLE;
  VkDeviceMemory colorMemory = VK_NULL_HANDLE;
  VkBuffer depthBuffer = VK_NULL_HANDLE;
  VkDeviceMemory depthMemory = VK_NULL_HANDLE;
  VkBuffer cloudBuffer = VK_NULL_HANDLE;
  VkDeviceMemory cloudMemory = VK_NULL_HANDLE;
  VkBuffer cloudDepthBuffer = VK_NULL_HANDLE;
  VkDeviceMemory cloudDepthMemory = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;

  auto createReadbackBuffer = [](VkDeviceSize bytes, VkBuffer *outBuffer,
                                 VkDeviceMemory *outMemory) -> bool {
    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = bytes;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    if (vkCreateBuffer(g_device, &bufferInfo, nullptr, outBuffer) !=
        VK_SUCCESS) {
      return false;
    }

    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(g_device, *outBuffer, &req);

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = req.size;
    allocInfo.memoryTypeIndex =
        findMemoryType(g_physicalDevice, req.memoryTypeBits,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                           VK_MEMORY_PROPERTY_HOST_CACHED_BIT);

    if (allocInfo.memoryTypeIndex == 0xFFFFFFFFu) {
      allocInfo.memoryTypeIndex =
          findMemoryType(g_physicalDevice, req.memoryTypeBits,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }

    if (allocInfo.memoryTypeIndex == 0xFFFFFFFFu ||
        vkAllocateMemory(g_device, &allocInfo, nullptr, outMemory) !=
            VK_SUCCESS) {
      vkDestroyBuffer(g_device, *outBuffer, nullptr);
      *outBuffer = VK_NULL_HANDLE;
      return false;
    }

    vkBindBufferMemory(g_device, *outBuffer, *outMemory, 0u);
    return true;
  };

  if (!createReadbackBuffer(colorBytes, &colorBuffer, &colorMemory)) {
    RTLogFlushed("[RT-PROBE] color buffer create failed");
    return;
  }

  if (dumpDepth &&
      !createReadbackBuffer(depthBytes, &depthBuffer, &depthMemory)) {
    dumpDepth = false;
  }

  if (dumpCloud &&
      (!createReadbackBuffer(cloudBytes, &cloudBuffer, &cloudMemory) ||
       !createReadbackBuffer(cloudDepthBytes, &cloudDepthBuffer,
                             &cloudDepthMemory))) {
    dumpCloud = false;
  }

  VkCommandBufferAllocateInfo cmdAlloc{};
  cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  cmdAlloc.commandPool = g_rtCommandPool;
  cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cmdAlloc.commandBufferCount = 1u;

  if (vkAllocateCommandBuffers(g_device, &cmdAlloc, &cmd) != VK_SUCCESS) {
    RTLogFlushed("[RT-PROBE] cmd alloc failed");
    vkFreeMemory(g_device, colorMemory, nullptr);
    vkDestroyBuffer(g_device, colorBuffer, nullptr);
    if (depthBuffer != VK_NULL_HANDLE) {
      vkFreeMemory(g_device, depthMemory, nullptr);
      vkDestroyBuffer(g_device, depthBuffer, nullptr);
    }
    if (cloudBuffer != VK_NULL_HANDLE) {
      vkFreeMemory(g_device, cloudMemory, nullptr);
      vkDestroyBuffer(g_device, cloudBuffer, nullptr);
    }
    if (cloudDepthBuffer != VK_NULL_HANDLE) {
      vkFreeMemory(g_device, cloudDepthMemory, nullptr);
      vkDestroyBuffer(g_device, cloudDepthBuffer, nullptr);
    }
    return;
  }

  VkCommandBufferBeginInfo beginInfo{};
  beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(cmd, &beginInfo);

  auto recordImageCopy = [](VkCommandBuffer cmd, VkImage image,
                            VkImageLayout trackedLayout, VkBuffer buffer,
                            uint32_t width, uint32_t height) {
    VkImageMemoryBarrier toTransfer{};
    toTransfer.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toTransfer.oldLayout = trackedLayout;
    toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    toTransfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toTransfer.image = image;
    toTransfer.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    toTransfer.subresourceRange.levelCount = 1u;
    toTransfer.subresourceRange.layerCount = 1u;
    toTransfer.srcAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                         nullptr, 1u, &toTransfer);

    VkBufferImageCopy region{};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1u;
    region.imageExtent.width = width;
    region.imageExtent.height = height;
    region.imageExtent.depth = 1u;

    vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           buffer, 1u, &region);

    VkImageMemoryBarrier toRead = toTransfer;
    toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    toRead.newLayout = trackedLayout;
    toRead.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    toRead.dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0u, 0u, nullptr,
                         0u, nullptr, 1u, &toRead);
  };

  recordImageCopy(cmd, g_rtOutputImage, g_rtOutputLayout, colorBuffer,
                  g_rtOutputWidth, g_rtOutputHeight);

  if (dumpDepth) {
    recordImageCopy(cmd, g_dlssDepthImage, g_dlssDepthLayout, depthBuffer,
                    g_rtOutputWidth, g_rtOutputHeight);
  }

  if (dumpCloud) {
    recordImageCopy(cmd, currentCloudResolvedImage(),
                    g_volumetricCloudResolvedLayout, cloudBuffer,
                    g_volumetricCloudWidth, g_volumetricCloudHeight);
    recordImageCopy(cmd, g_volumetricCloudDepthImage,
                    g_volumetricCloudDepthLayout, cloudDepthBuffer,
                    g_volumetricCloudWidth, g_volumetricCloudHeight);
  }

  vkEndCommandBuffer(cmd);

  VkSubmitInfo submit{};
  submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit.commandBufferCount = 1u;
  submit.pCommandBuffers = &cmd;

  bool written = false;

  if (vkQueueSubmit(g_queue, 1u, &submit, VK_NULL_HANDLE) == VK_SUCCESS) {
    vkQueueWaitIdle(g_queue);

    const std::string colorName =
        "rt_probe\\color_" + std::to_string(dumpSerial) + ".bin";

    std::ofstream out(ResolveRTXRuntimePath(colorName.c_str()).c_str(),
                      std::ios::binary);

    if (out.good()) {
      void *mapped = nullptr;
      if (vkMapMemory(g_device, colorMemory, 0u, VK_WHOLE_SIZE, 0u, &mapped) ==
          VK_SUCCESS) {
        out.write(static_cast<const char *>(mapped),
                  static_cast<std::streamsize>(colorBytes));
        vkUnmapMemory(g_device, colorMemory);
        written = true;
      }
    }

    // 帧内快照（trace-done 时刻的图像，= 上一帧 RT 腿刚结束时）。
    if (s_rtProbeMidMapped != nullptr) {
      const std::string midName =
          "rt_probe\\mid_" + std::to_string(dumpSerial) + ".bin";
      std::ofstream outMid(ResolveRTXRuntimePath(midName.c_str()).c_str(),
                           std::ios::binary);
      if (outMid.good()) {
        outMid.write(static_cast<const char *>(s_rtProbeMidMapped),
                     static_cast<std::streamsize>(colorBytes));
      }
    }

    if (dumpDepth) {
      const std::string depthName =
          "rt_probe\\depth_" + std::to_string(dumpSerial) + ".bin";

      std::ofstream outDepth(ResolveRTXRuntimePath(depthName.c_str()).c_str(),
                             std::ios::binary);

      if (outDepth.good()) {
        void *mapped = nullptr;
        if (vkMapMemory(g_device, depthMemory, 0u, VK_WHOLE_SIZE, 0u,
                        &mapped) == VK_SUCCESS) {
          outDepth.write(static_cast<const char *>(mapped),
                         static_cast<std::streamsize>(depthBytes));
          vkUnmapMemory(g_device, depthMemory);
        }
      }
    }
    if (dumpCloud && cloudBuffer != VK_NULL_HANDLE) {
      const std::string cloudName =
          "rt_probe\\cloud_" + std::to_string(dumpSerial) + ".bin";
      std::ofstream outCloud(ResolveRTXRuntimePath(cloudName.c_str()).c_str(),
                             std::ios::binary);
      if (outCloud.good()) {
        void *mapped = nullptr;
        if (vkMapMemory(g_device, cloudMemory, 0u, VK_WHOLE_SIZE, 0u,
                        &mapped) == VK_SUCCESS) {
          outCloud.write(static_cast<const char *>(mapped),
                         static_cast<std::streamsize>(cloudBytes));
          vkUnmapMemory(g_device, cloudMemory);
        }
      }
      if (cloudDepthBuffer != VK_NULL_HANDLE) {
        const std::string cloudZName =
            "rt_probe\\cloudz_" + std::to_string(dumpSerial) + ".bin";
        std::ofstream outCloudZ(
            ResolveRTXRuntimePath(cloudZName.c_str()).c_str(),
            std::ios::binary);
        if (outCloudZ.good()) {
          void *mapped = nullptr;
          if (vkMapMemory(g_device, cloudDepthMemory, 0u, VK_WHOLE_SIZE, 0u,
                          &mapped) == VK_SUCCESS) {
            outCloudZ.write(static_cast<const char *>(mapped),
                            static_cast<std::streamsize>(cloudDepthBytes));
            vkUnmapMemory(g_device, cloudDepthMemory);
          }
        }
      }
    }
  }

  vkFreeCommandBuffers(g_device, g_rtCommandPool, 1u, &cmd);
  vkFreeMemory(g_device, colorMemory, nullptr);
  vkDestroyBuffer(g_device, colorBuffer, nullptr);
  if (depthBuffer != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, depthMemory, nullptr);
    vkDestroyBuffer(g_device, depthBuffer, nullptr);
  }
  if (cloudBuffer != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, cloudMemory, nullptr);
    vkDestroyBuffer(g_device, cloudBuffer, nullptr);
  }
  if (cloudDepthBuffer != VK_NULL_HANDLE) {
    vkFreeMemory(g_device, cloudDepthMemory, nullptr);
    vkDestroyBuffer(g_device, cloudDepthBuffer, nullptr);
  }

  if (!written) {
    RTLogFlushed("[RT-PROBE] frame " + std::to_string(dumpSerial) +
                 " 写盘失败");
  }

  if (framesRemaining == 0u) {
    RTLogFlushed("[RT-PROBE] done serial=" + std::to_string(framesTotal) +
                 " w=" + std::to_string(g_rtOutputWidth) +
                 " h=" + std::to_string(g_rtOutputHeight) +
                 " (color rgba16f / depth R32)");
  }
}

// 2026-11-14：阶段标记的**定义**必须放在 extern "C" 之外。
// 之前误插到 `extern "C"` 与 JNIEXPORT 函数之间，把 C 链接抢走 ⇒ 导出名变成
// C++ 修饰名（?Java_...@@YAX...）⇒ JNI 解析不到 ⇒ UnsatisfiedLinkError，
// 游戏起不来。
std::atomic<bool> g_slOutputFreshThisFrame{false};

extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_recordFrameCommand(
    JNIEnv *env, jclass clazz, jlong commandBufferHandle,
    jlong targetImageHandle, jint width, jint height,
    jboolean targetIsMainRenderTarget) {
  const LeakProbeScope leakProbeScope;

  RTXMarkPhase("frame:begin");

  // 2026-11-07a：帧间隔探针。
  // [PERF L10 CPU] 的 avgMs 是帧间隔，workAvgMs 才是我方工作量；上一局二者
  // 是 17.77 vs 6.03 ⇒ 三分之二不在我们的代码里。这里直接量"两次进入
  // recordFrameCommand 的间隔"，与 workAvgMs 相减即可定位剩余部分属于
  // Java 侧逻辑、驱动提交还是呈现等待。
  {
    static std::chrono::steady_clock::time_point sGapPrev{};
    static double sGapSum = 0.0;
    static double sGapMax = 0.0;
    static uint32_t sGapCount = 0u;

    const auto gapNow = std::chrono::steady_clock::now();

    if (sGapPrev.time_since_epoch().count() != 0) {
      const double gapMs =
          std::chrono::duration<double, std::milli>(gapNow - sGapPrev).count();

      sGapSum += gapMs;

      if (gapMs > sGapMax) {
        sGapMax = gapMs;
      }

      if (++sGapCount >= 120u) {
        RTLog("[FRAME GAP] n=" + std::to_string(sGapCount) + " avg=" +
              std::to_string(sGapSum / static_cast<double>(sGapCount)) +
              " max=" + std::to_string(sGapMax));

        sGapSum = 0.0;
        sGapMax = 0.0;
        sGapCount = 0u;
      }
    }

    sGapPrev = gapNow;
  }

  RTXHeartbeatTick();

  applyRenderThreadPriorityOnce();
  RTXMarkPhase("frame:prio");

  orionCaptureDeterministicFrameHash();
  RTXMarkPhase("frame:hash");

  orionRtProbeFrameStartPoll();
  RTXMarkPhase("frame:rtprobe");

  perfL10CpuPhaseBeginFrame();
  RTXMarkPhase("frame:phaseCpu");

  const bool rtBootReady = pollRtBootUploadOnRenderThread();
  maybePersistSharedPipelineCache();
  RTXMarkPhase("frame:persist");

  // 2026-11-02 P1：SPV 热重载（默认关，ORION_RT_PIPE_HOT_RELOAD=1 开启）。
  // 放在帧首、任何 RT pass 录制之前：重建会 vkDeviceWaitIdle 并重建 SBT，
  // 必须发生在这一帧的 command buffer 开始录制之前，否则 SBT 会在帧中途被换掉。
  pollRtPipelineHotReload();
  RTXMarkPhase("frame:hotreload");

  ensurePbrAtlasSampler();
  RTXMarkPhase("frame:atlas");

  bool forceSyncWorldResetPublish = false;
  if (g_worldResetPendingDescriptorSync.exchange(false,
                                                 std::memory_order_acq_rel)) {
    PERF_L10_TIME_STALL("worldResetDeviceIdle", FGDeviceWaitIdle(g_device));
    for (uint32_t slot = 0u; slot < ENTITY_RT_TEXTURE_SLOT_COUNT; ++slot) {
      g_entityTextureViews[slot] = VK_NULL_HANDLE;
      g_entityTextureSamplers[slot] = VK_NULL_HANDLE;
      g_entityNormalViews[slot] = VK_NULL_HANDLE;
      g_entityNormalSamplers[slot] = VK_NULL_HANDLE;
      g_entitySpecularViews[slot] = VK_NULL_HANDLE;
      g_entitySpecularSamplers[slot] = VK_NULL_HANDLE;
    }
    for (uint32_t slot = 0u; slot < PARTICLE_RT_TEXTURE_SLOT_COUNT; ++slot) {
      g_particleTextureViews[slot] = VK_NULL_HANDLE;
      g_particleTextureSamplers[slot] = VK_NULL_HANDLE;
    }
    g_entityTexturesDirty = true;
    g_entityPbrTexturesDirty = true;
    g_particleTexturesDirty = true;
    forceSyncWorldResetPublish = true;
  }

  const bool publishPbrAtlases =
      g_pbrAtlasesDirty && g_normalAtlasView != VK_NULL_HANDLE &&
      g_specularAtlasView != VK_NULL_HANDLE && g_atlasSampler != VK_NULL_HANDLE;

  const VkSampler pbrAtlasSampler =
      g_pbrAtlasSampler != VK_NULL_HANDLE ? g_pbrAtlasSampler : g_atlasSampler;
  const bool publishAlbedoAtlas = g_atlasDirty &&
                                  g_atlasImageView != VK_NULL_HANDLE &&
                                  g_atlasSampler != VK_NULL_HANDLE;

  const bool dynamicTextureBindingsBlocked =
      g_dynamicTextureBindingsNeedAtlasRefresh &&
      !g_dynamicTextureBindingsCanPublish;
  const bool publishEntityTextures =
      (g_entityTexturesDirty || (g_dynamicTextureBindingsNeedAtlasRefresh &&
                                 g_dynamicTextureBindingsCanPublish)) &&
      !dynamicTextureBindingsBlocked && g_atlasImageView != VK_NULL_HANDLE &&
      g_atlasSampler != VK_NULL_HANDLE;
  const bool publishEntityPbrTextures =
      (g_entityPbrTexturesDirty || (g_dynamicTextureBindingsNeedAtlasRefresh &&
                                    g_dynamicTextureBindingsCanPublish)) &&
      !dynamicTextureBindingsBlocked &&
      g_entityPbrFallbackView != VK_NULL_HANDLE &&
      g_entityPbrFallbackSampler != VK_NULL_HANDLE;
  const bool publishParticleTextures =
      (g_particleTexturesDirty || (g_dynamicTextureBindingsNeedAtlasRefresh &&
                                   g_dynamicTextureBindingsCanPublish)) &&
      !dynamicTextureBindingsBlocked && g_atlasImageView != VK_NULL_HANDLE &&
      g_atlasSampler != VK_NULL_HANDLE;
  const bool publishRainStreakTexture =
      (g_rainStreakTextureDirty || (g_dynamicTextureBindingsNeedAtlasRefresh &&
                                    g_dynamicTextureBindingsCanPublish)) &&
      !dynamicTextureBindingsBlocked && g_atlasImageView != VK_NULL_HANDLE &&
      g_atlasSampler != VK_NULL_HANDLE;
  const bool publishStarMapTexture =
      g_starMapTextureView != VK_NULL_HANDLE &&
      g_starMapTextureSampler != VK_NULL_HANDLE &&
      (g_starMapTextureDirty || (g_dynamicTextureBindingsNeedAtlasRefresh &&
                                 g_dynamicTextureBindingsCanPublish)) &&
      !dynamicTextureBindingsBlocked;
  const bool publishEndSkyAtlasTexture =
      g_endSkyAtlasView != VK_NULL_HANDLE &&
      g_endSkyAtlasSampler != VK_NULL_HANDLE &&
      (g_endSkyAtlasDirty || (g_dynamicTextureBindingsNeedAtlasRefresh &&
                              g_dynamicTextureBindingsCanPublish)) &&
      !dynamicTextureBindingsBlocked;

  const bool reloadTexturePublish = publishPbrAtlases || publishAlbedoAtlas ||
                                    (g_dynamicTextureBindingsNeedAtlasRefresh &&
                                     g_dynamicTextureBindingsCanPublish);

  const bool churnTexturePublish =
      publishEntityTextures || publishEntityPbrTextures ||
      publishParticleTextures || publishRainStreakTexture ||
      publishStarMapTexture || publishEndSkyAtlasTexture;

  const bool texturePublishDue =
      forceSyncWorldResetPublish || reloadTexturePublish ||
      g_perfL10FrameSerial >= g_perfL10NextTexturePublishFrame;

  if ((reloadTexturePublish || churnTexturePublish) && texturePublishDue &&
      g_rayTracingDescriptorSet == VK_NULL_HANDLE) {
    RTLogFlushed(
        "[RT DESCRIPTOR] atlas publish deferred: dstSet is VK_NULL_HANDLE "
        "(dirty flags kept for the next frame)");
  }

  if ((reloadTexturePublish || churnTexturePublish) && texturePublishDue &&
      g_rayTracingDescriptorSet != VK_NULL_HANDLE) {
    if (churnTexturePublish) {
      g_perfL10NextTexturePublishFrame =
          g_perfL10FrameSerial + PERF_L10_TEXTURE_PUBLISH_MIN_FRAME_INTERVAL;
    }

    static const bool logTexturePublish = []() {
      const char *raw = std::getenv("RTX_LOG_TEXPUB");
      return raw != nullptr && raw[0] != '\0' && raw[0] != '0';
    }();

    if (logTexturePublish) {
      std::stringstream publishLog;
      publishLog << "[PERF L10 TEXPUB]"
                 << " frame=" << g_perfL10FrameSerial
                 << " kind=" << (reloadTexturePublish ? "reload" : "churn")
                 << " ring=" << (g_rtDescriptorRingLastPublishUsedRing ? 1 : 0)
                 << " pbr=" << (publishPbrAtlases ? 1 : 0)
                 << " albedo=" << (publishAlbedoAtlas ? 1 : 0)
                 << " entity=" << (publishEntityTextures ? 1 : 0)
                 << " entitypbr=" << (publishEntityPbrTextures ? 1 : 0)
                 << " particle=" << (publishParticleTextures ? 1 : 0)
                 << " rain=" << (publishRainStreakTexture ? 1 : 0)
                 << " star=" << (publishStarMapTexture ? 1 : 0)
                 << " endsky=" << (publishEndSkyAtlasTexture ? 1 : 0);

      RTLog(publishLog.str());
    }

    bool useRingRotation = false;
    uint32_t nextRingSlot = g_rtDescriptorRingLiveIndex;
    VkDescriptorSet targetDescriptorSet = g_rayTracingDescriptorSet;
    VkDescriptorSet oldDescriptorSet = g_rayTracingDescriptorSet;
    if (!forceSyncWorldResetPublish && !reloadTexturePublish &&
        churnTexturePublish && g_rtDescriptorRingReady &&
        g_rtDescriptorRingLiveIndex < RT_DESCRIPTOR_RING_SIZE &&
        g_rtDescriptorRingLastUsedFrame[g_rtDescriptorRingLiveIndex] !=
            UINT64_MAX &&
        g_tlas != VK_NULL_HANDLE && g_atlasImageView != VK_NULL_HANDLE &&
        g_atlasSampler != VK_NULL_HANDLE &&
        g_entityPbrFallbackView != VK_NULL_HANDLE &&
        g_entityPbrFallbackSampler != VK_NULL_HANDLE) {
      const uint32_t candidate =
          (g_rtDescriptorRingLiveIndex + 1u) % RT_DESCRIPTOR_RING_SIZE;
      const uint64_t lastUsed = g_rtDescriptorRingLastUsedFrame[candidate];
      const bool slotSafe = (lastUsed == UINT64_MAX) ||
                            (g_perfL10FrameSerial >=
                             lastUsed + RT_DESCRIPTOR_RING_SAFE_FRAME_GAP);
      if (candidate != g_rtDescriptorRingLiveIndex &&
          g_rtDescriptorRingSets[candidate] != VK_NULL_HANDLE && slotSafe) {
        useRingRotation = true;
        nextRingSlot = candidate;
        targetDescriptorSet = g_rtDescriptorRingSets[candidate];
      }
    }
    g_rtDescriptorRingLastPublishUsedRing = useRingRotation;

    if (!useRingRotation && !forceSyncWorldResetPublish &&
        (reloadTexturePublish || churnTexturePublish)) {
      PERF_L10_TIME_STALL("atlasPublishDeviceIdle", FGDeviceWaitIdle(g_device));
    }

    VkWriteDescriptorSetAccelerationStructureKHR ringTlasInfo{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    VkDescriptorImageInfo normalInfo{};
    VkDescriptorImageInfo specularInfo{};
    VkDescriptorImageInfo atlasInfo{};
    static thread_local VkDescriptorImageInfo entityInfos[ENTITY_RT_TEXTURE_SLOT_COUNT]{};
    static thread_local VkDescriptorImageInfo entityNormalInfos[ENTITY_RT_TEXTURE_SLOT_COUNT]{};
    static thread_local VkDescriptorImageInfo entitySpecularInfos[ENTITY_RT_TEXTURE_SLOT_COUNT]{};
    VkDescriptorImageInfo particleInfos[PARTICLE_RT_TEXTURE_SLOT_COUNT]{};
    VkDescriptorImageInfo rainStreakInfo{};
    VkDescriptorImageInfo starMapInfo{};
    VkDescriptorImageInfo endSkyAtlasInfo{};
    VkWriteDescriptorSet writes[16]{};
    uint32_t writeCount = 0u;

    if (useRingRotation) {
      ringTlasInfo.accelerationStructureCount = 1u;
      ringTlasInfo.pAccelerationStructures = &g_tlas;
      VkWriteDescriptorSet &tlasWrite = writes[writeCount++];
      tlasWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      tlasWrite.pNext = &ringTlasInfo;
      tlasWrite.dstSet = targetDescriptorSet;
      tlasWrite.dstBinding = 0u;
      tlasWrite.descriptorCount = 1u;
      tlasWrite.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    }

    if (publishAlbedoAtlas) {
      atlasInfo.imageView = g_atlasImageView;
      atlasInfo.sampler = g_atlasSampler;
      atlasInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      VkWriteDescriptorSet &write = writes[writeCount++];
      write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      write.dstSet = g_rayTracingDescriptorSet;
      write.dstBinding = 3;
      write.descriptorCount = 1;
      write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      write.pImageInfo = &atlasInfo;
    }

    if (publishPbrAtlases) {
      normalInfo.imageView = g_normalAtlasView;
      normalInfo.sampler = pbrAtlasSampler;
      normalInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      VkWriteDescriptorSet &normalWrite = writes[writeCount++];
      normalWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      normalWrite.dstSet = g_rayTracingDescriptorSet;
      normalWrite.dstBinding = 4;
      normalWrite.descriptorCount = 1;
      normalWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      normalWrite.pImageInfo = &normalInfo;

      specularInfo.imageView = g_specularAtlasView;
      specularInfo.sampler = pbrAtlasSampler;
      specularInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      VkWriteDescriptorSet &specularWrite = writes[writeCount++];
      specularWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      specularWrite.dstSet = g_rayTracingDescriptorSet;
      specularWrite.dstBinding = 5;
      specularWrite.descriptorCount = 1;
      specularWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      specularWrite.pImageInfo = &specularInfo;
    }

    if (publishEntityTextures || useRingRotation) {
      for (uint32_t slot = 0u; slot < ENTITY_RT_TEXTURE_SLOT_COUNT; ++slot) {
        entityInfos[slot].imageView =
            g_entityTextureViews[slot] != VK_NULL_HANDLE
                ? g_entityTextureViews[slot]
                : g_atlasImageView;
        entityInfos[slot].sampler =
            g_entityTextureSamplers[slot] != VK_NULL_HANDLE
                ? g_entityTextureSamplers[slot]
                : g_atlasSampler;
        entityInfos[slot].imageLayout =
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      }

      VkWriteDescriptorSet &entityWrite = writes[writeCount++];
      entityWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      entityWrite.dstSet = g_rayTracingDescriptorSet;
      entityWrite.dstBinding = 36;
      entityWrite.descriptorCount = ENTITY_RT_TEXTURE_SLOT_COUNT;
      entityWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      entityWrite.pImageInfo = entityInfos;
    }

    if (publishEntityPbrTextures || useRingRotation) {
      for (uint32_t slot = 0u; slot < ENTITY_RT_TEXTURE_SLOT_COUNT; ++slot) {
        const bool hasNormal = g_entityNormalViews[slot] != VK_NULL_HANDLE &&
                               g_entityNormalSamplers[slot] != VK_NULL_HANDLE;
        entityNormalInfos[slot].imageView =
            hasNormal ? g_entityNormalViews[slot] : g_entityPbrFallbackView;
        entityNormalInfos[slot].sampler = hasNormal
                                              ? g_entityNormalSamplers[slot]
                                              : g_entityPbrFallbackSampler;
        entityNormalInfos[slot].imageLayout =
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        const bool hasSpecular =
            g_entitySpecularViews[slot] != VK_NULL_HANDLE &&
            g_entitySpecularSamplers[slot] != VK_NULL_HANDLE;
        entitySpecularInfos[slot].imageView =
            hasSpecular ? g_entitySpecularViews[slot] : g_entityPbrFallbackView;
        entitySpecularInfos[slot].sampler = hasSpecular
                                                ? g_entitySpecularSamplers[slot]
                                                : g_entityPbrFallbackSampler;
        entitySpecularInfos[slot].imageLayout =
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      }

      VkWriteDescriptorSet &entityNormalWrite = writes[writeCount++];
      entityNormalWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      entityNormalWrite.dstSet = g_rayTracingDescriptorSet;
      entityNormalWrite.dstBinding = 63;
      entityNormalWrite.descriptorCount = ENTITY_RT_TEXTURE_SLOT_COUNT;
      entityNormalWrite.descriptorType =
          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      entityNormalWrite.pImageInfo = entityNormalInfos;

      VkWriteDescriptorSet &entitySpecularWrite = writes[writeCount++];
      entitySpecularWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      entitySpecularWrite.dstSet = g_rayTracingDescriptorSet;
      entitySpecularWrite.dstBinding = 64;
      entitySpecularWrite.descriptorCount = ENTITY_RT_TEXTURE_SLOT_COUNT;
      entitySpecularWrite.descriptorType =
          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      entitySpecularWrite.pImageInfo = entitySpecularInfos;
    }

    if (publishParticleTextures || useRingRotation) {
      for (uint32_t slot = 0u; slot < PARTICLE_RT_TEXTURE_SLOT_COUNT; ++slot) {
        particleInfos[slot].imageView =
            g_particleTextureViews[slot] != VK_NULL_HANDLE
                ? g_particleTextureViews[slot]
                : g_atlasImageView;
        particleInfos[slot].sampler =
            g_particleTextureSamplers[slot] != VK_NULL_HANDLE
                ? g_particleTextureSamplers[slot]
                : g_atlasSampler;
        particleInfos[slot].imageLayout =
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      }
      VkWriteDescriptorSet &particleWrite = writes[writeCount++];
      particleWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      particleWrite.dstSet = g_rayTracingDescriptorSet;
      particleWrite.dstBinding = 37;
      particleWrite.descriptorCount = PARTICLE_RT_TEXTURE_SLOT_COUNT;
      particleWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      particleWrite.pImageInfo = particleInfos;
    }

    if (publishRainStreakTexture) {
      rainStreakInfo.imageView = g_rainStreakTextureView != VK_NULL_HANDLE
                                     ? g_rainStreakTextureView
                                     : g_atlasImageView;
      rainStreakInfo.sampler = g_rainStreakTextureSampler != VK_NULL_HANDLE
                                   ? g_rainStreakTextureSampler
                                   : g_atlasSampler;
      rainStreakInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      VkWriteDescriptorSet &rainStreakWrite = writes[writeCount++];
      rainStreakWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      rainStreakWrite.dstSet = g_rayTracingDescriptorSet;
      rainStreakWrite.dstBinding = 40;
      rainStreakWrite.descriptorCount = 1;
      rainStreakWrite.descriptorType =
          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      rainStreakWrite.pImageInfo = &rainStreakInfo;
    }

    if (publishStarMapTexture) {
      starMapInfo.imageView = g_starMapTextureView;
      starMapInfo.sampler = g_starMapTextureSampler;
      starMapInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      VkWriteDescriptorSet &starMapWrite = writes[writeCount++];
      starMapWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      starMapWrite.dstSet = g_rayTracingDescriptorSet;
      starMapWrite.dstBinding = 44;
      starMapWrite.descriptorCount = 1;
      starMapWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      starMapWrite.pImageInfo = &starMapInfo;
    }

    if (publishEndSkyAtlasTexture) {
      endSkyAtlasInfo.imageView = g_endSkyAtlasView;
      endSkyAtlasInfo.sampler = g_endSkyAtlasSampler;
      endSkyAtlasInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      VkWriteDescriptorSet &endSkyWrite = writes[writeCount++];
      endSkyWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      endSkyWrite.dstSet = g_rayTracingDescriptorSet;
      endSkyWrite.dstBinding = 60;
      endSkyWrite.descriptorCount = 1;
      endSkyWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      endSkyWrite.pImageInfo = &endSkyAtlasInfo;
    }

    for (uint32_t i = 0u; i < writeCount; ++i) {
      writes[i].dstSet = targetDescriptorSet;
    }

    if (logTexturePublish) {
      std::stringstream paramLog;
      paramLog << "[RT DESCRIPTOR] publish dstSet=0x" << std::hex
               << (unsigned long long)targetDescriptorSet << std::dec
               << " ring=" << (useRingRotation ? 1 : 0)
               << " writes=" << writeCount;

      for (uint32_t i = 0u; i < writeCount; ++i) {
        paramLog << " | b" << writes[i].dstBinding
                 << " n=" << writes[i].descriptorCount;

        if (writes[i].pImageInfo != nullptr) {
          paramLog << " iv=0x" << std::hex
                   << (unsigned long long)writes[i].pImageInfo[0].imageView
                   << " s=0x"
                   << (unsigned long long)writes[i].pImageInfo[0].sampler
                   << std::dec;
        }
      }

      RTLogFlushed(paramLog.str());
    }

    if (useRingRotation) {
      bool writtenNow[RT_DESCRIPTOR_MAX_BINDINGS] = {};
      for (uint32_t i = 0u; i < writeCount; ++i) {
        if (writes[i].dstBinding < RT_DESCRIPTOR_MAX_BINDINGS) {
          writtenNow[writes[i].dstBinding] = true;
        }
      }
      VkCopyDescriptorSet copies[RT_DESCRIPTOR_MAX_BINDINGS]{};
      uint32_t copyCount = 0u;
      for (uint32_t b = 0u; b < RT_DESCRIPTOR_MAX_BINDINGS; ++b) {
        if (b == 0u) {
          continue;
        }
        const uint32_t count = g_rtDescriptorWrittenBindingCount[b];
        if (count > 0u && !writtenNow[b]) {
          copies[copyCount].sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
          copies[copyCount].srcSet = oldDescriptorSet;
          copies[copyCount].srcBinding = b;
          copies[copyCount].srcArrayElement = 0u;
          copies[copyCount].dstSet = targetDescriptorSet;
          copies[copyCount].dstBinding = b;
          copies[copyCount].dstArrayElement = 0u;
          copies[copyCount].descriptorCount = count;
          ++copyCount;
        }
      }
      g_rayTracingDescriptorSet = targetDescriptorSet;
      g_rtDescriptorRingLiveIndex = nextRingSlot;
      if (g_tlas != VK_NULL_HANDLE) {
        g_tlasDescriptorHandle = g_tlas;
      }
      vkUpdateDescriptorSets(g_device, writeCount, writes, copyCount, copies);
    } else {
      vkUpdateDescriptorSets(g_device, writeCount, writes, 0u, nullptr);
    }
    if (publishAlbedoAtlas) {
      g_atlasDirty = false;
    }
    if (publishPbrAtlases) {
      g_pbrAtlasesDirty = false;
    }
    if (publishEntityTextures) {
      g_entityTexturesDirty = false;
    }
    if (publishEntityPbrTextures) {
      g_entityPbrTexturesDirty = false;
    }
    if (publishParticleTextures) {
      g_particleTexturesDirty = false;
    }
    if (publishRainStreakTexture) {
      g_rainStreakTextureDirty = false;
    }
    if (publishStarMapTexture) {
      g_starMapTextureDirty = false;
      updateSkyAtmosphereStarMapDescriptor();
    }
    if (publishEndSkyAtlasTexture) {
      g_endSkyAtlasDirty = false;
      updateSkyAtmosphereEndSkyAtlasDescriptor();
    }

    if (publishEntityTextures && publishParticleTextures &&
        publishRainStreakTexture) {
      g_dynamicTextureBindingsNeedAtlasRefresh = false;
      g_dynamicTextureBindingsCanPublish = false;
    }

    if (logTexturePublish) {
      RTLog(
          std::string(
              "[RT DESCRIPTOR] Published pending atlas descriptor bindings.") +
          (g_rtDescriptorRingLastPublishUsedRing ? " ring=1" : " ring=0"));
    }
  }

  if (g_rtDescriptorRingReady &&
      g_rtDescriptorRingLiveIndex < RT_DESCRIPTOR_RING_SIZE) {
    g_rtDescriptorRingLastUsedFrame[g_rtDescriptorRingLiveIndex] =
        g_perfL10FrameSerial;
  }

  ensureDhTextureDescriptors();
  ensureSunShadowFarDescriptor();
  ensureSunShadowNearDescriptor();

  perfL10CpuPhaseAdvance(PERF_L10_CPU_P_GEOMETRY);

  const auto rtxGeometryPhaseBegin = std::chrono::steady_clock::now();
  double rtxGeometryRebuildMs = 0.0;

  logFrameEntryHeartbeat();

  if (!g_isInWorld) {
    logFrameSkip("notInWorld", "");
    return;
  }

  // Keep the entire frame behind the same upload-completion snapshot.
  if (!rtBootReady) {
    logFrameSkip("pipelinesCompiling", "");
    return;
  }

  ++g_perfL10FrameSerial;

  tickVramProbe();

  updatePerfL10AblationStage();

  {
    CameraUBO *ablateUbo = static_cast<CameraUBO *>(g_cameraUboMapped);
    ablateUbo->perfAblationStage[0] = perfL10AblationStage();
    ablateUbo->perfAblationStage[1] = g_motionDebugView.load();
    ablateUbo->perfAblationStage[2] =
        (g_denoiserMode.load() == DENOISER_MODE_NRD)
            ? 1u
            : g_motionVectorsEnabled.load();
    {
      static const auto cloudClockOrigin = std::chrono::steady_clock::now();
      const float clockSeconds =
          std::chrono::duration<float>(std::chrono::steady_clock::now() -
                                       cloudClockOrigin)
              .count();
      uint32_t clockBits = 0u;
      std::memcpy(&clockBits, &clockSeconds, sizeof(clockBits));
      ablateUbo->padding = clockBits;
    }
    static const uint32_t surfaceDebugLane = [] {
      {
        std::ifstream marker(ResolveRTXRuntimePath("surface_terms.flag"));

        if (marker.good()) {
          RTLog("[SURFACE DBG] lane 1 = 光照项分解 (surface_terms.flag)");
          return 1u;
        }
      }

      {
        std::ifstream marker(ResolveRTXRuntimePath("surface_shadowvis.flag"));

        if (marker.good()) {
          RTLog("[SURFACE DBG] lane 2 = 太阳影透过率 (surface_shadowvis.flag)");
          return 2u;
        }
      }

      {
        std::ifstream marker(ResolveRTXRuntimePath("surface_pom.flag"));

        if (marker.good()) {
          RTLog("[SURFACE DBG] lane 3 = 浮雕自阴影链 (surface_pom.flag)");
          return 3u;
        }
      }

      {
        std::ifstream marker(ResolveRTXRuntimePath("surface_relief.flag"));

        if (marker.good()) {
          RTLog("[SURFACE DBG] lane 4 = 浮雕法线细节 (surface_relief.flag)");
          return 4u;
        }
      }

      {
        std::ifstream marker(ResolveRTXRuntimePath("glass_layer_first.flag"));

        if (marker.good()) {
          RTLog("[GLASS DBG] lane 5 = 选层钉第一层 (glass_layer_first.flag)");
          return 5u;
        }
      }

      {
        std::ifstream marker(ResolveRTXRuntimePath("glass_layer_last.flag"));

        if (marker.good()) {
          RTLog("[GLASS DBG] lane 6 = 选层钉最后一层 (glass_layer_last.flag)");
          return 6u;
        }
      }

      {
        std::ifstream marker(ResolveRTXRuntimePath("glass_write_probe.flag"));

        if (marker.good()) {
          RTLog(
              "[GLASS DBG] lane 7 = 无条件写 74 号图 (glass_write_probe.flag)");
          return 7u;
        }
      }

      {
        std::ifstream marker(ResolveRTXRuntimePath("glass_kill_local.flag"));

        if (marker.good()) {
          RTLog("[GLASS DBG] lane 8 = 只杀 localEntityIrradiance "
                "(glass_kill_local.flag)");
          return 8u;
        }
      }

      {
        std::ifstream marker(ResolveRTXRuntimePath("glass_kill_direct.flag"));

        if (marker.good()) {
          RTLog("[GLASS DBG] lane 9 = 只杀 directAndEmission "
                "(glass_kill_direct.flag)");
          return 9u;
        }
      }

      {
        std::ifstream marker(ResolveRTXRuntimePath("glass_kill_ambient.flag"));

        if (marker.good()) {
          RTLog("[GLASS DBG] lane 10 = 只杀 ambientTerm "
                "(glass_kill_ambient.flag)");
          return 10u;
        }
      }

      {
        std::ifstream marker(ResolveRTXRuntimePath("glass_kill_all.flag"));

        if (marker.good()) {
          RTLog("[GLASS DBG] lane 11 = behind 三项全杀 (glass_kill_all.flag)");
          return 11u;
        }
      }

      return 0u;
    }();
    ablateUbo->perfAblationStage[3] = surfaceDebugLane;
    ablateUbo->perfAoNearSamples = g_perfAoNearSamples.load();
    ablateUbo->perfAoMidSamples = g_perfAoMidSamples.load();
    ablateUbo->perfGiBounces = g_perfGiBounces.load();
    ablateUbo->perfSunShadowSamples = g_perfSunShadowSamples.load();
    ablateUbo->perfLocalLightRisCandidates =
        g_perfLocalLightRisCandidates.load();
    ablateUbo->perfLocalLightAreaSamples = g_perfLocalLightAreaSamples.load();
    {
      static uint32_t loggedPerfLaneHash = 0u;
      const uint32_t laneHash = ablateUbo->perfGiBounces * 73856093u ^
                                ablateUbo->perfAoNearSamples * 19349663u ^
                                ablateUbo->perfAoMidSamples * 83492791u ^
                                ablateUbo->perfSunShadowSamples * 2654435761u ^
                                ablateUbo->perfLocalLightRisCandidates;

      if (laneHash != loggedPerfLaneHash) {
        loggedPerfLaneHash = laneHash;

        RTLog("[PERF LANE] giBounces=" +
              std::to_string(ablateUbo->perfGiBounces) +
              " aoNear=" + std::to_string(ablateUbo->perfAoNearSamples) +
              " aoMid=" + std::to_string(ablateUbo->perfAoMidSamples) +
              " sunShadow=" + std::to_string(ablateUbo->perfSunShadowSamples) +
              " risCand=" +
              std::to_string(ablateUbo->perfLocalLightRisCandidates) +
              " areaSamples=" +
              std::to_string(ablateUbo->perfLocalLightAreaSamples));
      }
    }

    ablateUbo->perfWaterReflectionInterval =
        g_perfWaterReflectionInterval.load();
    ablateUbo->perfGlossyFullDistance = g_perfGlossyFullDistance.load();

    ablateUbo->rtSampleParams[3] =
        waterAdaptiveEnabled() ? static_cast<float>(smoothedGpuFrameMs())
                               : 0.0f;
  }

  updatePerfL10SerToggle();

  updatePerfL10SerPathToggles();

  samplePerfL10CpuFrame();

  if (localLightRebuildEnabled() &&
      g_localLightsDirty.load(std::memory_order_acquire)) {
    rebuildLocalLightGpuBuffer();
  }

  bool forceCameraCullRebuild = false;
  if (g_asBuilt && tlasCullMode() >= 2 && g_lastTlasCullValid) {
    const float *vi = g_cameraUboHost.viewInverse;
    const float rawFx = -vi[8];
    const float rawFy = -vi[9];
    const float rawFz = -vi[10];
    const float fLen = std::sqrt(rawFx * rawFx + rawFy * rawFy + rawFz * rawFz);
    if (fLen > 1.0e-6f) {
      const float fx = rawFx / fLen;
      const float fy = rawFy / fLen;
      const float fz = rawFz / fLen;
      const float fwdDot = fx * g_lastTlasCullForward[0] +
                           fy * g_lastTlasCullForward[1] +
                           fz * g_lastTlasCullForward[2];
      const float dx = vi[12] - g_lastTlasCullPos[0];
      const float dy = vi[13] - g_lastTlasCullPos[1];
      const float dz = vi[14] - g_lastTlasCullPos[2];
      const float distSq = dx * dx + dy * dy + dz * dz;
      if (fwdDot < 0.9945f || distSq > 64.0f) {
        g_worldGeometryDirty.store(true, std::memory_order_release);
        g_nextSectionRebuildFrame = 0u;
        forceCameraCullRebuild = true;
      }
    }
  }

  if (g_asBuilt && hasPendingRegionBlasMerges() &&
      !g_worldGeometryDirty.load(std::memory_order_acquire)) {
    g_worldGeometryDirty.store(true, std::memory_order_release);
    g_nextSectionRebuildFrame = 0u;
  }

  if (g_worldGeometryDirty.load(std::memory_order_acquire) ||
      g_handRebuildRequested.load(std::memory_order_acquire) ||
      g_entityRebuildRequested.load(std::memory_order_acquire)) {
    const bool handReq =
        g_handRebuildRequested.exchange(false, std::memory_order_acq_rel);
    const bool entityReq =
        g_entityRebuildRequested.exchange(false, std::memory_order_acq_rel);
    const bool thirdPersonImm = g_thirdPersonImmediateRebuild.exchange(
        false, std::memory_order_acq_rel);
    if (entityReq || handReq) {
      static const uint32_t dynRebuildInterval = []() {
        const char *raw = std::getenv("ORION_DYN_REBUILD_INTERVAL");
        const long parsed = raw ? std::strtol(raw, nullptr, 10) : 1L;
        if (parsed < 1L)
          return 1u;
        if (parsed > 60L)
          return 60u;
        return static_cast<uint32_t>(parsed);
      }();
      static uint64_t lastDynRebuildFrame = 0u;

      const bool dynRebuildDue =
          lastDynRebuildFrame == 0u ||
          g_perfL10FrameSerial >= lastDynRebuildFrame + dynRebuildInterval;

      if (dynRebuildDue || forceCameraCullRebuild || thirdPersonImm) {
        lastDynRebuildFrame = g_perfL10FrameSerial;

        const auto rtxRebuildCallBegin = std::chrono::steady_clock::now();

        g_rtFramePhase.store(2, std::memory_order_relaxed);

        const bool rtxRebuildDone =
            rebuildWorldGeometry(SECTION_REBUILD_MAX_SECTIONS_PER_BATCH, false);

        g_rtFramePhase.store(3, std::memory_order_relaxed);

        rtxGeometryRebuildMs +=
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - rtxRebuildCallBegin)
                .count();

        if (!rtxRebuildDone) {
          if (entityReq) {
            g_entityRebuildRequested.store(true, std::memory_order_release);
          }
          if (handReq) {
            g_handRebuildRequested.store(true, std::memory_order_release);
          }
          if (thirdPersonImm) {
            g_thirdPersonImmediateRebuild.store(true,
                                                std::memory_order_release);
          }
        }
      } else if (handReq) {
        if (entityReq) {
          g_entityRebuildRequested.store(true, std::memory_order_release);
        }

        const auto rtxRebuildCallBegin = std::chrono::steady_clock::now();

        g_rtFramePhase.store(2, std::memory_order_relaxed);

        const bool rtxRebuildDone =
            rebuildWorldGeometry(SECTION_REBUILD_MAX_SECTIONS_PER_BATCH, true);

        g_rtFramePhase.store(3, std::memory_order_relaxed);

        rtxGeometryRebuildMs +=
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - rtxRebuildCallBegin)
                .count();

        if (!rtxRebuildDone) {
          g_handRebuildRequested.store(true, std::memory_order_release);
        }
      } else {
        g_entityRebuildRequested.store(true, std::memory_order_release);
      }
    } else {
      const uint64_t revision =
          g_worldGeometryRevision.load(std::memory_order_acquire);
      if (revision != g_lastObservedSectionRevision) {
        g_lastObservedSectionRevision = revision;
        if (g_firstPendingSectionFrame == 0u) {
          g_firstPendingSectionFrame = g_perfL10FrameSerial;
        }

        const uint64_t quietDeadline =
            g_perfL10FrameSerial + SECTION_REBUILD_QUIET_FRAMES;
        const uint64_t hardDeadline =
            g_firstPendingSectionFrame + SECTION_REBUILD_MAX_DEFERRAL_FRAMES;
        g_nextSectionRebuildFrame = std::min(quietDeadline, hardDeadline);
      }

      const bool firstWorldBatch = !g_asBuilt;
      const bool quietWindowElapsed =
          g_perfL10FrameSerial >= g_nextSectionRebuildFrame;
      const bool hardDeadlineElapsed =
          g_firstPendingSectionFrame != 0u &&
          g_perfL10FrameSerial >=
              g_firstPendingSectionFrame + SECTION_REBUILD_MAX_DEFERRAL_FRAMES;
      if (firstWorldBatch || quietWindowElapsed || hardDeadlineElapsed ||
          (g_sectionRebuildInterrupted &&
           g_perfL10FrameSerial >= g_sectionRebuildContinueFrame)) {
        const auto rtxRebuildCallBegin = std::chrono::steady_clock::now();

        g_rtFramePhase.store(2, std::memory_order_relaxed);

        const bool rtxRebuildDone =
            rebuildWorldGeometry(SECTION_REBUILD_MAX_SECTIONS_PER_BATCH);

        g_rtFramePhase.store(3, std::memory_order_relaxed);

        rtxGeometryRebuildMs +=
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - rtxRebuildCallBegin)
                .count();

        if (rtxRebuildDone) {
          if (g_worldGeometryDirty.load(std::memory_order_acquire)) {
            g_nextSectionRebuildFrame =
                g_perfL10FrameSerial + SECTION_REBUILD_MIN_FRAME_INTERVAL;
          } else {
            g_firstPendingSectionFrame = 0u;
            g_nextSectionRebuildFrame = 0u;
          }
        }
      }
    }
  } else {
    g_firstPendingSectionFrame = 0u;
    g_nextSectionRebuildFrame = 0u;
  }

  VkCommandBuffer cmd = reinterpret_cast<VkCommandBuffer>(commandBufferHandle);

  g_slOutputFreshThisFrame.store(false, std::memory_order_relaxed);

  rtCheckpoint(cmd, "frame:enter");

  if (g_cameraUboBuffer != VK_NULL_HANDLE) {
    // 2026-11-24: lock CameraUBO glassCausticParams & waterSurfaceY to the
    // latest mask staging snapshot right before uploading UBO to the GPU
    // command buffer.
    {
      bool maskValidNow = false;
      float maskOriginXNow = 0.0f;
      float maskOriginZNow = 0.0f;
      {
        std::lock_guard<std::mutex> guard(g_waterSimMaskMutex);
        maskValidNow = g_waterSimMaskValid;
        maskOriginXNow = g_waterSimMaskOriginX;
        maskOriginZNow = g_waterSimMaskOriginZ;
      }
      const bool nowInWaterNow = g_cameraUboHost.playerInWater > 0.5f;
      const bool nearbyWaterSurfaceNow =
          g_waterNearbySurfaceY > -500.0f &&
          std::fabs(g_cameraUboHost.playerY - g_waterNearbySurfaceY) <= 32.0f;
      g_cameraUboHost.waterSurfaceY = g_waterSimLastSurfaceY;
      g_cameraUboHost.glassCausticParams[0] = maskOriginXNow;
      g_cameraUboHost.glassCausticParams[1] = maskOriginZNow;
      g_cameraUboHost.glassCausticParams[2] =
          1.0f / static_cast<float>(WATER_SIM_MASK_EXTENT);
      g_cameraUboHost.glassCausticParams[3] = !maskValidNow ? 0.0f :
          ((nowInWaterNow || nearbyWaterSurfaceNow) ? 1.0f : 0.25f);
      const bool hasWaterSectionsNow =
          !g_tlasWaterSectionCountValid.load(std::memory_order_relaxed) ||
          g_tlasWaterSectionCount.load(std::memory_order_relaxed) > 0u;
      g_cameraUboHost.fogMoodParams[3] = hasWaterSectionsNow ? 1.0f : 0.0f;
    }
    // The camera upload is recorded BEFORE sizing. Never reproject into
    // newly allocated history on the first F11 frame (including height-only
    // changes). Clearing the CPU flag in createRTOutputImage is too late.
    if (width > 0 && height > 0 &&
        (g_dlssOutputWidth != static_cast<uint32_t>(width) ||
         g_dlssOutputHeight != static_cast<uint32_t>(height))) {
      g_cameraUboHost.historyValid = 0u;
      g_cameraUboHost.sparseParams[3] = 0.0f;
    }
    const VkDeviceAddress audit = cloudLodAuditFrame(cmd);
    std::memcpy(g_cameraUboHost.lodFactorAddress + 2, &audit, sizeof(audit));
    const VkDeviceAddress factorAddress = lodFactorAddressForFrame();
    std::memcpy(g_cameraUboHost.lodFactorAddress, &factorAddress, sizeof(factorAddress));
    vkCmdUpdateBuffer(cmd, g_cameraUboBuffer, 0u, sizeof(CameraUBO),
                      &g_cameraUboHost);

    VkBufferMemoryBarrier cameraBarrier{};
    cameraBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    cameraBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    cameraBarrier.dstAccessMask = VK_ACCESS_UNIFORM_READ_BIT;
    cameraBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    cameraBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    cameraBarrier.buffer = g_cameraUboBuffer;
    cameraBarrier.offset = 0u;
    cameraBarrier.size = sizeof(CameraUBO);
    // 2026-11-09：dst 从 ALL_COMMANDS 收到"真正读 CameraUBO 的两个 stage"。
    // 依据：camera_ubo.glsl 的 36 个 include 全是 .comp 与 RT（.rgen/.rchit/
    // .rahit/.rmiss/.rcall），没有任何顶点/片元着色器声明这个块；UBO 也只被
    // RT 描述符集与各 compute 描述符集绑定（Vli.cpp:705、Clouds/Water/Sky/
    // Shadow/Glass/Nrd 的 cameraInfo）。ALL_COMMANDS 会把队列里所有后续工作
    // 串在这条 barrier 后面，而实际依赖只有这两个 stage。
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0u, 0u, nullptr, 1u, &cameraBarrier, 0u, nullptr);
  }

  recordSectionTablesSync(cmd);

  recordDynamicLightUpload(cmd);

  VkImage target = reinterpret_cast<VkImage>(targetImageHandle);

  const bool targetIsMain = targetIsMainRenderTarget == JNI_TRUE;

  if (cmd == VK_NULL_HANDLE || target == VK_NULL_HANDLE) {
    logFrameSkip("nullTarget",
                 std::string("cmdNull=") +
                     ((cmd == VK_NULL_HANDLE) ? "1" : "0") +
                     " targetNull=" + ((target == VK_NULL_HANDLE) ? "1" : "0"));

    return;
  }

  beginPerfL10GpuFrame(cmd);

  beginPerfL10RayStats(cmd);

  // RT 阶段三计数器：与 RayStats 同侧，在 trace 时间戳对之外清零/起槽。
  beginRtStageCounters(cmd);

  {
    const double rtxGeometryPhaseMs =
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - rtxGeometryPhaseBegin)
            .count();

    // 2026-11-09：阈值 15 -> 2 ms。geometry 段在正常游玩中约 3~4.5 ms，
    // 原先只在 >=15 ms 时打印 ⇒ 平时一条都看不到，无法判断这 4.5 ms 里
    // "rebuild（世界几何重建）"与"other（TLAS/上传/裁剪）"各占多少。
    if (rtxGeometryPhaseMs >= 2.0) {
      RTLog("[RT PHASE SLOW] frame=" + std::to_string(g_perfL10FrameSerial) +
            " geometry=" + std::to_string(rtxGeometryPhaseMs) +
            " rebuild=" + std::to_string(rtxGeometryRebuildMs) + " other=" +
            std::to_string(rtxGeometryPhaseMs - rtxGeometryRebuildMs));
    }
  }

  perfL10CpuPhaseAdvance(PERF_L10_CPU_P_VLI);

  {
    ScopedVkDebugLabel vliLabel(cmd, "VLI-LightGrid");
    const auto rtxVliBegin = std::chrono::steady_clock::now();

    // 2026-12-16 Batch 7: Keep VLI CPU staging/uploads & descriptor updates here,
    // defer GPU Compute dispatches into traceK1K2 right alongside K1-Primary RT.
    static constexpr bool kVLI_OVERLAP_K1_PRIMARY_OPT = true;
    const bool overlapVliWithK1 =
        kVLI_OVERLAP_K1_PRIMARY_OPT && k2DirectIndirectSplitEnabled();
    resetDeferredVliAndLightGridCompute();
    recordVLIUpdates(cmd, overlapVliWithK1);
    recordVPTLightGridBuild(cmd, overlapVliWithK1);

    const double rtxVliMs = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - rtxVliBegin)
                                .count();

    if (rtxVliMs >= 8.0) {
      RTLog("[RT VLI SLOW] frame=" + std::to_string(g_perfL10FrameSerial) +
            " vli=" + std::to_string(rtxVliMs) +
            " pending=" + std::to_string(g_vliPendingBacklogForLog) +
            " idx=" + std::to_string(g_vliMsIndex) +
            " alias=" + std::to_string(g_vliMsAlias) +
            " apply=" + std::to_string(g_vliMsApply) +
            " wait=" + std::to_string(g_vliMsLockWait) +
            " gather=" + std::to_string(g_vliMsGather) +
            " pages=" + std::to_string(g_vliGatherPages) +
            " upload=" + std::to_string(g_vliMsUpload) +
            " solve=" + std::to_string(g_vliMsSolve) + " rest=" +
            std::to_string(rtxVliMs - g_vliMsIndex - g_vliMsAlias -
                           g_vliMsApply - g_vliMsLockWait - g_vliMsGather -
                           g_vliMsUpload - g_vliMsSolve));
    }
  }

  writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_VLI);

  perfL10CpuPhaseAdvance(PERF_L10_CPU_P_FAR);

  if (width <= 0 || height <= 0) {
    std::cerr << "[DLSS SIZE] invalid swapchain size " << width << "x" << height
              << std::endl;

    {
      logFrameSkip("ret@50630", "auto");
      return;
    }
  }

  const uint32_t outputWidth = static_cast<uint32_t>(width);

  const uint32_t outputHeight = static_cast<uint32_t>(height);

  writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_FAR);

  perfL10CpuPhaseAdvance(PERF_L10_CPU_P_SETUP);

  static bool rr31BuildProbePrinted = false;

  if (!rr31BuildProbePrinted) {
    fprintf(stderr, "[RR-3.1 BUILD PROBE] NEW DLL ACTIVE output=%ux%u\n",
            outputWidth, outputHeight);

    fflush(stderr);

    RTLog("[RR-3.1 BUILD PROBE] NEW DLL ACTIVE");

    rr31BuildProbePrinted = true;
  }

  // =====================================================
  // 2026-12-05 降噪器选择（设置项「降噪器」）：
  //   0 = DLSS RR（默认） / 1 = NRD（实验） / 2 = 关闭（未降噪）
  //
  // 语义变更：RR/SR 函数不可用**不再**让整帧 return —— 那会把整局退回原版
  // 光栅化（用户 2026-12-05 反馈的「关掉 RR 就全退回原版」）。现在统一落到
  // rawNoDenoise：RT 照常渲染，把渲染分辨率的原始 1-spp 颜色直接 blit 到
  // 显示后处理入口（见下方 rawNoDenoise 分支），既不降噪也不超分。
  // NRD 档目前没有可用的全屏降噪输入（审计结论见 Nrd.cpp 顶部注释与
  // docs/decisions/nrd-tuning.md），同样走未降噪直出并打诊断日志。
  // =====================================================
  const int denoiserMode = g_denoiserMode.load();

  const bool rrFunctionsOk =
      g_dlssRRReady && g_slDLSSDGetOptimalSettings && g_slDLSSDSetOptions;

  const bool srFunctionsOk =
      g_dlssReady && g_slDLSSGetOptimalSettings && g_slDLSSSetOptions;

  const bool requestedSR =
      g_upscalerMode.load() == 1 && denoiserMode == DENOISER_MODE_DLSS_RR;

  const bool useSR = requestedSR && srFunctionsOk;
  const bool useRR =
      !useSR && denoiserMode == DENOISER_MODE_DLSS_RR && rrFunctionsOk;

  // 降噪器非 RR 档，或 RR/SR 函数缺失 ⇒ 未降噪直出（不再 return）。
  // 2026-12-05 Q1-C：NRD 档是独立的「全屏降噪直出」路径，不算 rawNoDenoise。
  // 2026-12-28：OIDN v3 档走独立的 vk_oidn 时域降噪+超分路径（跨卡可用）。
  const bool useOidn3 = (denoiserMode == DENOISER_MODE_OIDN3);
  const bool nrdFullscreenActive = (denoiserMode == DENOISER_MODE_NRD);
  const bool rawNoDenoise = !useSR && !useRR && !nrdFullscreenActive && !useOidn3;

  if (!useOidn3) {
    releaseOidn3RuntimeResources();
  }

  {
    static int lastDenoiserKey = -1;
    const int denoiserKey = denoiserMode * 100 +
                            (useOidn3 ? 3 : (useSR ? 2 : (useRR ? 1 : 0)));
    if (denoiserKey != lastDenoiserKey) {
      lastDenoiserKey = denoiserKey;
      RTLog(std::string("[DENOISER] mode=") + std::to_string(denoiserMode) +
            " useRR=" + (useRR ? "1" : "0") + " useSR=" + (useSR ? "1" : "0") +
            " useOidn3=" + (useOidn3 ? "1" : "0") +
            " rawNoDenoise=" + (rawNoDenoise ? "1" : "0") +
            " rrReady=" + (g_dlssRRReady ? "1" : "0") +
            " rrGetOptimal=" + (g_slDLSSDGetOptimalSettings ? "1" : "0") +
            " rrSetOptions=" + (g_slDLSSDSetOptions ? "1" : "0") +
            " dlssReady=" + (g_dlssReady ? "1" : "0"));

      if (denoiserMode == DENOISER_MODE_NRD) {
        RTLog("[DENOISER] NRD 档当前没有可用的全屏降噪输入"
              "（IN_VIEWZ/IN_NORMAL_ROUGHNESS/IN_DIFF_RADIANCE_HITDIST/IN_MV "
              "与 binding 41 的 ReSTIR DI 空间缓冲在本管线里均无生产者），"
              "本帧按「未降噪」输出；接入方案见 "
              "NRD降噪器接入顾问咨询_2026-12-05.md");
      }
    }
  }

  sl::DLSSDOptions rrOptions{};
  sl::DLSSOptions srOptions{};

  const int customUpscalePct = g_customUpscalePercent.load();
  auto dlssModeForCustomPercent = [](int pct) -> sl::DLSSMode {
    if (pct >= 99)
      return sl::DLSSMode::eDLAA;
    if (pct >= 63)
      return sl::DLSSMode::eMaxQuality;
    if (pct >= 54)
      return sl::DLSSMode::eBalanced;
    if (pct >= 42)
      return sl::DLSSMode::eMaxPerformance;
    return sl::DLSSMode::eUltraPerformance;
  };

  const int rrMode = g_rrMode.load();
  switch (rrMode) {
  case 0: {
    rrOptions.mode = sl::DLSSMode::eMaxPerformance;

    break;
  }

  case 1: {
    rrOptions.mode = sl::DLSSMode::eBalanced;

    break;
  }

  case 2: {
    rrOptions.mode = sl::DLSSMode::eMaxQuality;

    break;
  }

  case 3: {
    rrOptions.mode = sl::DLSSMode::eDLAA;

    break;
  }

  case 4: {
    rrOptions.mode = sl::DLSSMode::eUltraPerformance;

    break;
  }

  default: {
    rrOptions.mode = sl::DLSSMode::eMaxQuality;

    break;
  }
  }

  if (customUpscalePct >= 33 && customUpscalePct <= 100) {
    rrOptions.mode = dlssModeForCustomPercent(customUpscalePct);
  }

  rrOptions.outputWidth = outputWidth;

  rrOptions.outputHeight = outputHeight;

  rrOptions.colorBuffersHDR = sl::Boolean::eTrue;

  rrOptions.normalRoughnessMode = sl::DLSSDNormalRoughnessMode::ePacked;

  rrOptions.alphaUpscalingEnabled = sl::Boolean::eFalse;

  rrOptions.preExposure = 1.0f;

  rrOptions.exposureScale = 1.0f;

  rrOptions.dlaaPreset = sl::DLSSDPreset::ePresetF;
  rrOptions.qualityPreset = sl::DLSSDPreset::ePresetF;
  rrOptions.balancedPreset = sl::DLSSDPreset::ePresetF;
  rrOptions.performancePreset = sl::DLSSDPreset::ePresetF;
  rrOptions.ultraPerformancePreset = sl::DLSSDPreset::ePresetF;
  rrOptions.ultraQualityPreset = sl::DLSSDPreset::ePresetF;

  rrOptions.sharpness = 0.0f;

  const int srMode = g_srMode.load();
  srOptions.mode = (customUpscalePct >= 33 && customUpscalePct <= 100)
                       ? dlssModeForCustomPercent(customUpscalePct)
                       : (srMode == 0   ? sl::DLSSMode::eMaxPerformance
                          : srMode == 1 ? sl::DLSSMode::eBalanced
                          : srMode == 3 ? sl::DLSSMode::eDLAA
                          : srMode == 4 ? sl::DLSSMode::eUltraPerformance
                                        : sl::DLSSMode::eMaxQuality);
  srOptions.outputWidth = outputWidth;
  srOptions.outputHeight = outputHeight;
  srOptions.colorBuffersHDR = sl::Boolean::eTrue;
  srOptions.alphaUpscalingEnabled = sl::Boolean::eFalse;
  srOptions.preExposure = 1.0f;
  srOptions.exposureScale = 1.0f;
  srOptions.sharpness = 0.0f;

  static bool hasCachedRROptimalSettings = false;
  static uint32_t cachedRROutputWidth = 0u;
  static uint32_t cachedRROutputHeight = 0u;
  static int cachedRRMode = -1;
  static int cachedRRCustomPct = -1;
  static VkDevice cachedRRDevice = VK_NULL_HANDLE;
  static PFN_slDLSSDGetOptimalSettings cachedRROptimalFunction = nullptr;
  static sl::DLSSDOptimalSettings cachedRROptimal{};
  static sl::Result cachedRROptimalResult =
      sl::Result::eErrorFeatureNotSupported;

  const bool canQueryRROptimal =
      useRR && g_dlssRRReady && g_slDLSSDGetOptimalSettings != nullptr;
  const bool rrOptimalCacheMiss =
      !hasCachedRROptimalSettings || cachedRROutputWidth != outputWidth ||
      cachedRROutputHeight != outputHeight || cachedRRMode != rrMode ||
      cachedRRCustomPct != customUpscalePct || cachedRRDevice != g_device ||
      cachedRROptimalFunction != g_slDLSSDGetOptimalSettings;

  if (canQueryRROptimal && rrOptimalCacheMiss) {
    cachedRROptimal = {};
    cachedRROptimalResult =
        g_slDLSSDGetOptimalSettings(rrOptions, cachedRROptimal);
    cachedRROutputWidth = outputWidth;
    cachedRROutputHeight = outputHeight;
    cachedRRMode = rrMode;
    cachedRRCustomPct = customUpscalePct;
    cachedRRDevice = g_device;
    cachedRROptimalFunction = g_slDLSSDGetOptimalSettings;
    hasCachedRROptimalSettings = true;
  } else if (!canQueryRROptimal) {
    hasCachedRROptimalSettings = false;
    cachedRROptimal = {};
    cachedRROptimalResult = sl::Result::eErrorFeatureNotSupported;
  }

  static bool hasCachedRRCloudPinSettings = false;
  static uint32_t cachedRRCloudPinOutputWidth = 0u;
  static uint32_t cachedRRCloudPinOutputHeight = 0u;
  static VkDevice cachedRRCloudPinDevice = VK_NULL_HANDLE;
  static PFN_slDLSSDGetOptimalSettings cachedRRCloudPinFunction = nullptr;
  static sl::DLSSDOptimalSettings cachedRRCloudPin{};
  static sl::Result cachedRRCloudPinResult =
      sl::Result::eErrorFeatureNotSupported;

  const bool rrCloudPinCacheMiss =
      !hasCachedRRCloudPinSettings ||
      cachedRRCloudPinOutputWidth != outputWidth ||
      cachedRRCloudPinOutputHeight != outputHeight ||
      cachedRRCloudPinDevice != g_device ||
      cachedRRCloudPinFunction != g_slDLSSDGetOptimalSettings;

  if (canQueryRROptimal && rrCloudPinCacheMiss) {
    sl::DLSSDOptions qualityOptions = rrOptions;
    qualityOptions.mode = sl::DLSSMode::eMaxQuality;
    cachedRRCloudPin = {};
    cachedRRCloudPinResult =
        g_slDLSSDGetOptimalSettings(qualityOptions, cachedRRCloudPin);
    cachedRRCloudPinOutputWidth = outputWidth;
    cachedRRCloudPinOutputHeight = outputHeight;
    cachedRRCloudPinDevice = g_device;
    cachedRRCloudPinFunction = g_slDLSSDGetOptimalSettings;
    hasCachedRRCloudPinSettings = true;
  } else if (!canQueryRROptimal) {
    hasCachedRRCloudPinSettings = false;
    cachedRRCloudPin = {};
    cachedRRCloudPinResult = sl::Result::eErrorFeatureNotSupported;
  }

  static bool hasCachedSROptimalSettings = false;
  static uint32_t cachedSROutputWidth = 0u;
  static uint32_t cachedSROutputHeight = 0u;
  static int cachedSRMode = -1;
  static int cachedSRCustomPct = -1;
  static VkDevice cachedSRDevice = VK_NULL_HANDLE;
  static PFN_slDLSSGetOptimalSettings cachedSROptimalFunction = nullptr;
  static sl::DLSSOptimalSettings cachedSROptimal{};
  static sl::Result cachedSROptimalResult =
      sl::Result::eErrorFeatureNotSupported;
  const bool canQuerySROptimal =
      useSR && g_dlssReady && g_slDLSSGetOptimalSettings;
  const bool srOptimalCacheMiss =
      !hasCachedSROptimalSettings || cachedSROutputWidth != outputWidth ||
      cachedSROutputHeight != outputHeight || cachedSRMode != srMode ||
      cachedSRCustomPct != customUpscalePct || cachedSRDevice != g_device ||
      cachedSROptimalFunction != g_slDLSSGetOptimalSettings;
  if (canQuerySROptimal && srOptimalCacheMiss) {
    cachedSROptimal = {};
    cachedSROptimalResult =
        g_slDLSSGetOptimalSettings(srOptions, cachedSROptimal);
    cachedSROutputWidth = outputWidth;
    cachedSROutputHeight = outputHeight;
    cachedSRMode = srMode;
    cachedSRCustomPct = customUpscalePct;
    cachedSRDevice = g_device;
    cachedSROptimalFunction = g_slDLSSGetOptimalSettings;
    hasCachedSROptimalSettings = true;
  } else if (!canQuerySROptimal) {
    hasCachedSROptimalSettings = false;
    cachedSROptimal = {};
    cachedSROptimalResult = sl::Result::eErrorFeatureNotSupported;
  }

  const sl::DLSSDOptimalSettings &rrOptimal = cachedRROptimal;
  const sl::Result rrOptimalResult = cachedRROptimalResult;

  {
    static int optimalMirrorKey = -1;
    const int optimalMirrorKeyNow =
        (useSR ? 1 : 0) * 10000000 + (canQueryRROptimal ? 1 : 0) * 1000000 +
        (canQuerySROptimal ? 1 : 0) * 100000 + g_rrMode.load() * 1000 +
        g_srMode.load() * 10 + static_cast<int>(outputWidth / 100u);
    if (optimalMirrorKeyNow != optimalMirrorKey) {
      optimalMirrorKey = optimalMirrorKeyNow;
      std::stringstream optimalMirror;
      optimalMirror << "[OPTIMAL]"
                    << " path=" << (useSR ? "SR" : "RR")
                    << " requestedSR=" << (requestedSR ? 1 : 0)
                    << " upscalerMode=" << g_upscalerMode.load()
                    << " dlssReady=" << (g_dlssReady ? 1 : 0)
                    << " rrReady=" << (g_dlssRRReady ? 1 : 0)
                    << " rrMode=" << g_rrMode.load()
                    << " srMode=" << g_srMode.load()
                    << " queryRR=" << (canQueryRROptimal ? 1 : 0)
                    << " querySR=" << (canQuerySROptimal ? 1 : 0)
                    << " rrResult=" << static_cast<int>(rrOptimalResult)
                    << " rrOptimal=" << rrOptimal.optimalRenderWidth << "x"
                    << rrOptimal.optimalRenderHeight
                    << " srResult=" << static_cast<int>(cachedSROptimalResult)
                    << " srOptimal=" << cachedSROptimal.optimalRenderWidth
                    << "x" << cachedSROptimal.optimalRenderHeight
                    << " out=" << outputWidth << "x" << outputHeight;
      RTLog(optimalMirror.str());
    }
  }

  static uint32_t lastRRSizeLogWidth = 0;

  static uint32_t lastRRSizeLogHeight = 0;

  if (lastRRSizeLogWidth != outputWidth ||
      lastRRSizeLogHeight != outputHeight) {
    fprintf(stderr,
            "[RR SIZE]"
            " result=%d"
            " output=%ux%u"
            " rrOptimal=%ux%u"
            " rrMin=%ux%u"
            " rrMax=%ux%u"
            " HDR=1"
            " packedNR=1\n",

            static_cast<int>(rrOptimalResult),

            outputWidth, outputHeight,

            rrOptimal.optimalRenderWidth, rrOptimal.optimalRenderHeight,

            rrOptimal.renderWidthMin, rrOptimal.renderHeightMin,

            rrOptimal.renderWidthMax, rrOptimal.renderHeightMax);

    fflush(stderr);

    lastRRSizeLogWidth = outputWidth;

    lastRRSizeLogHeight = outputHeight;
  }

  if (!g_dlssGFeatureInitialized) {
    g_dlssGFeatureInitialized = true;
    g_dlssGLoadResult = g_dlssGSupported && g_slSetFeatureLoaded
                            ? g_slSetFeatureLoaded(sl::kFeatureDLSS_G, true)
                            : sl::Result::eErrorFeatureNotSupported;

    if (g_dlssGLoadResult == sl::Result::eOk && g_slGetFeatureFunction) {
      void *setOptionsFn = nullptr;
      void *getStateFn = nullptr;
      const sl::Result setOptionsResult = g_slGetFeatureFunction(
          sl::kFeatureDLSS_G, "slDLSSGSetOptions", setOptionsFn);
      const sl::Result getStateResult = g_slGetFeatureFunction(
          sl::kFeatureDLSS_G, "slDLSSGGetState", getStateFn);

      g_slDLSSGSetOptions =
          reinterpret_cast<PFN_slDLSSGSetOptions>(setOptionsFn);
      g_slDLSSGGetState = reinterpret_cast<PFN_slDLSSGGetState>(getStateFn);
      g_dlssGReady = setOptionsResult == sl::Result::eOk &&
                     getStateResult == sl::Result::eOk &&
                     g_slDLSSGSetOptions != nullptr &&
                     g_slDLSSGGetState != nullptr;

      fprintf(stderr,
              "[FG-1 INIT] load=%d setOptions=%d getState=%d ready=%d\n",
              static_cast<int>(g_dlssGLoadResult),
              static_cast<int>(setOptionsResult),
              static_cast<int>(getStateResult), g_dlssGReady ? 1 : 0);

      {
        std::ostringstream fgInitLog;

        fgInitLog << "[FG-1 INIT]"
                  << " load=" << static_cast<int>(g_dlssGLoadResult)
                  << " setOptions=" << static_cast<int>(setOptionsResult)
                  << " getState=" << static_cast<int>(getStateResult)
                  << " ready=" << (g_dlssGReady ? 1 : 0);

        RTLog(fgInitLog.str());
      }
    } else {
      g_dlssGReady = false;
      fprintf(stderr, "[FG-1 INIT] load=%d ready=0\n",
              static_cast<int>(g_dlssGLoadResult));

      {
        std::ostringstream fgInitLog;

        fgInitLog << "[FG-1 INIT]"
                  << " load=" << static_cast<int>(g_dlssGLoadResult)
                  << " ready=0";

        RTLog(fgInitLog.str());
      }
    }
  }
  if (g_dlssGReady && g_slDLSSGGetState &&
      (g_perfL10FrameSerial % 600u) == 0u) {
    sl::DLSSGState state{};

    sl::Result stateResult = g_slDLSSGGetState(g_dlssViewport, state, nullptr);

    if (stateResult == sl::Result::eOk && state.numFramesToGenerateMax >= 1u) {
      g_fgGeneratedMaxSeen.store(state.numFramesToGenerateMax);
    }

    {
      std::ostringstream fgStateLog;

      fgStateLog << "[FG-1 STATE]"
                 << " result=" << static_cast<int>(stateResult)
                 << " status=" << static_cast<unsigned int>(state.status)
                 << " minWidthOrHeight=" << state.minWidthOrHeight
                 << " numFramesToGenerateMax=" << state.numFramesToGenerateMax
                 << " presented=" << state.numFramesActuallyPresented;

      RTLog(fgStateLog.str());
    }
  }

  if (!rawNoDenoise && !nrdFullscreenActive && !useOidn3 &&
      ((!useSR && (rrOptimalResult != sl::Result::eOk ||
                   rrOptimal.optimalRenderWidth == 0 ||
                   rrOptimal.optimalRenderHeight == 0)) ||
       (useSR && (cachedSROptimalResult != sl::Result::eOk ||
                  cachedSROptimal.optimalRenderWidth == 0 ||
                  cachedSROptimal.optimalRenderHeight == 0)))) {
    fprintf(stderr,
            "[RR-5.1] invalid RR optimal sizing"
            " result=%d"
            " render=%ux%u\n",

            static_cast<int>(useSR ? cachedSROptimalResult : rrOptimalResult),

            useSR ? cachedSROptimal.optimalRenderWidth
                  : rrOptimal.optimalRenderWidth,
            useSR ? cachedSROptimal.optimalRenderHeight
                  : rrOptimal.optimalRenderHeight);

    fflush(stderr);

    {
      logFrameSkip("ret@51238", "auto");
      return;
    }
  }

  uint32_t renderWidth =
      useSR ? cachedSROptimal.optimalRenderWidth : rrOptimal.optimalRenderWidth;

  uint32_t renderHeight = useSR ? cachedSROptimal.optimalRenderHeight
                                : rrOptimal.optimalRenderHeight;

  // 2026-12-05 未降噪直出：没有 DLSS 就没有 optimalRenderWidth 可用，
  // 渲染分辨率直接取输出尺寸（1:1，无超分）；「自定义超分」滑条在 33..100
  // 时仍然生效（下方的 customUpscalePct 分支会覆盖这里），用来压未降噪档的
  // 性能开销。RR/SR 档逐位不变。
  // Q1-C：NRD 档当前也走 1:1 原生（Q3-A），NRD 之后直接 blit 到显示分辨率。
  if (useOidn3) {
    computeOidn3RenderSize(outputWidth, outputHeight, rrMode, customUpscalePct,
                           renderWidth, renderHeight);
  } else if (rawNoDenoise || nrdFullscreenActive) {
    renderWidth = outputWidth;
    renderHeight = outputHeight;
  }

  if (!useOidn3 && customUpscalePct >= 33 && customUpscalePct <= 100) {
    const uint32_t minW =
        useSR ? cachedSROptimal.renderWidthMin : rrOptimal.renderWidthMin;
    const uint32_t maxW =
        useSR ? cachedSROptimal.renderWidthMax : rrOptimal.renderWidthMax;
    const uint32_t minH =
        useSR ? cachedSROptimal.renderHeightMin : rrOptimal.renderHeightMin;
    const uint32_t maxH =
        useSR ? cachedSROptimal.renderHeightMax : rrOptimal.renderHeightMax;
    uint32_t customW = static_cast<uint32_t>(std::max<long>(
        1L, std::lround(static_cast<double>(outputWidth) *
                        (static_cast<double>(customUpscalePct) / 100.0))));
    uint32_t customH = static_cast<uint32_t>(std::max<long>(
        1L, std::lround(static_cast<double>(outputHeight) *
                        (static_cast<double>(customUpscalePct) / 100.0))));
    if (customW < outputWidth && customW > 2u) {
      customW &= ~1u;
    }
    if (customH < outputHeight && customH > 2u) {
      customH &= ~1u;
    }
    if (minW > 0u && maxW >= minW) {
      customW = std::clamp(customW, minW, maxW);
    } else {
      customW = std::clamp(customW, 64u, outputWidth);
    }
    if (minH > 0u && maxH >= minH) {
      customH = std::clamp(customH, minH, maxH);
    } else {
      customH = std::clamp(customH, 64u, outputHeight);
    }
    renderWidth = customW;
    renderHeight = customH;
  }

  // =====================================================
  // 2026-11-27 显存准入守卫：「DLSS RR 拉到最高极其容易爆显存」（用户报告）
  //
  // 根因：本管线几乎所有中间量都按**渲染分辨率**逐像素分配，且单像素很重：
  //   K1 landing 80 B×spp + 材质复用 64 B×spp + VPT 直射历史 2×48 B +
  //   RR G-buffer 41 B + 紧凑槽 24 B + GI 时域 2×8 B（玻璃 alpha-blend 已由
  //   Batch AE 回收）
  //   + k2GiTrace/k2Direct 各 8 B + RT 输出/motion/hitOffset/深度 …
  //   ⇒ spp=1 时约 300+144 B/渲染像素（静态估算，见交接文档）。
  // 2122×1129 下 超性能(707×376) → DLAA(2122×1129) 像素数 ×9：约 110 MB → ~1.06
  // GB， 再加 DLSS-RR 自身（实测 UP 114.8 MB，按模型 DLAA ≈ 215
  // MB）。日志里复杂地图 常态 used 5.5~5.9 GB / budget 6.8~7.0 GB，余量只有
  // ~1.1 GB ⇒ 一拉 DLAA 必超。
  //
  // 做法：仅在「请求的渲染尺寸 / 档位 / 输出尺寸」变化时评估一次（不是每帧）：
  //   预计占用 = 当前 used − 当前渲染分辨率估算 − 当前 RR 实测
  //            + 新渲染分辨率估算 + 新 RR 估算
  // 超过 budget − 预留(max(512 MB, 7%)) 就按 DLAA→质量→平衡→性能→超性能
  // 逐档下探，取第一个放得下的档位（都放不下取超性能），并打 [VRAM GUARD]。
  // 不改用户存档里的档位：显存宽裕（换小地图/降分辨率/重进）后再动一次设置即恢复。
  // A/B：-DORION_RR_VRAM_GUARD=0 逐位回到旧行为。
  // =====================================================
#ifndef ORION_RR_VRAM_GUARD
#define ORION_RR_VRAM_GUARD 1
#endif
#if ORION_RR_VRAM_GUARD
  if (useRR && g_dlssRRReady && g_slDLSSDGetOptimalSettings != nullptr) {
    struct RrVramGuardDecision {
      bool valid = false;
      uint32_t outW = 0u;
      uint32_t outH = 0u;
      int rrMode = -1;
      int customPct = -1;
      uint32_t reqW = 0u;
      uint32_t reqH = 0u;
      bool downgraded = false;
      sl::DLSSMode mode = sl::DLSSMode::eOff;
      uint32_t renderW = 0u;
      uint32_t renderH = 0u;
    };
    static uint64_t s_rrVramGuardEpoch = 0u;
    static RrVramGuardDecision s_rrVramGuard{};
    const uint64_t curSlEpochForGuard =
        g_slSessionEpoch.load(std::memory_order_relaxed);
    if (s_rrVramGuardEpoch != curSlEpochForGuard) {
      s_rrVramGuardEpoch = curSlEpochForGuard;
      s_rrVramGuard = RrVramGuardDecision{};
    }

    const bool guardKeyChanged =
        !s_rrVramGuard.valid || s_rrVramGuard.outW != outputWidth ||
        s_rrVramGuard.outH != outputHeight || s_rrVramGuard.rrMode != rrMode ||
        s_rrVramGuard.customPct != customUpscalePct ||
        s_rrVramGuard.reqW != renderWidth || s_rrVramGuard.reqH != renderHeight;

    if (guardKeyChanged) {
      s_rrVramGuard = RrVramGuardDecision{};
      s_rrVramGuard.valid = true;
      s_rrVramGuard.outW = outputWidth;
      s_rrVramGuard.outH = outputHeight;
      s_rrVramGuard.rrMode = rrMode;
      s_rrVramGuard.customPct = customUpscalePct;
      s_rrVramGuard.reqW = renderWidth;
      s_rrVramGuard.reqH = renderHeight;

      VramBudgetSample vram{};
      if (queryVramBudget(vram) && vram.budgetMb > 0.0) {
        const float sppNow = std::clamp(g_perfRtSpp.load(), 0.5f, 4.0f);
        const double slots =
            static_cast<double>(std::max(1, static_cast<int>(sppNow + 0.5f)));
        const double bytesPerRenderPixel = 300.0 + 96.0 * slots;
        const double outPixels = static_cast<double>(outputWidth) *
                                 static_cast<double>(outputHeight);

        // DLSS-RR 自身显存模型：≈ 10 MB + 43 B ×（输入像素 + 输出像素）
        // （由 854×480 UP = 29.2 MB 与 2122×1129 UP = 114.8 MB 两点拟合）。
        auto rrModelMb = [&](double inPixels) -> double {
          return 10.0 + 43.0 * (inPixels + outPixels) / 1048576.0;
        };

        const double curPixels = (g_rtOutputImage != VK_NULL_HANDLE)
                                     ? static_cast<double>(g_rtOutputWidth) *
                                           static_cast<double>(g_rtOutputHeight)
                                     : 0.0;
        const double curRenderMb = curPixels * bytesPerRenderPixel / 1048576.0;
        const double curRrMeasuredMb =
            static_cast<double>(g_slVramDlssdBytes.load()) / 1048576.0;
        const double curRrMb = curPixels > 0.0 ? curRrMeasuredMb : 0.0;
        // 用实测校准模型（实测缺失时按 1.0），钳到 0.5..3 防异常值。
        const double rrCalib =
            (curPixels > 0.0 && curRrMeasuredMb > 1.0)
                ? std::clamp(curRrMeasuredMb / rrModelMb(curPixels), 0.5, 3.0)
                : 1.0;

        const double baseMb =
            std::max(0.0, vram.usedMb - curRenderMb - curRrMb);
        const double reserveMb = std::max(512.0, vram.budgetMb * 0.07);
        const double limitMb = vram.budgetMb - reserveMb;

        auto projectedMb = [&](uint32_t w, uint32_t h) -> double {
          const double px = static_cast<double>(w) * static_cast<double>(h);
          return baseMb + px * bytesPerRenderPixel / 1048576.0 +
                 rrModelMb(px) * rrCalib;
        };

        const double requestedMb = projectedMb(renderWidth, renderHeight);
        if (requestedMb > limitMb) {
          const sl::DLSSMode ladder[] = {
              sl::DLSSMode::eDLAA, sl::DLSSMode::eMaxQuality,
              sl::DLSSMode::eBalanced, sl::DLSSMode::eMaxPerformance,
              sl::DLSSMode::eUltraPerformance};
          int start = 0;
          for (int i = 0; i < 5; ++i) {
            if (ladder[i] == rrOptions.mode) {
              start = i + 1;
              break;
            }
          }

          sl::DLSSMode chosenMode = rrOptions.mode;
          uint32_t chosenW = renderWidth;
          uint32_t chosenH = renderHeight;
          double chosenMb = requestedMb;
          bool found = false;
          for (int i = start; i < 5 && !found; ++i) {
            sl::DLSSDOptions probe = rrOptions;
            probe.mode = ladder[i];
            sl::DLSSDOptimalSettings probeOptimal{};
            if (g_slDLSSDGetOptimalSettings(probe, probeOptimal) !=
                    sl::Result::eOk ||
                probeOptimal.optimalRenderWidth == 0u ||
                probeOptimal.optimalRenderHeight == 0u) {
              continue;
            }
            chosenMode = ladder[i];
            chosenW = probeOptimal.optimalRenderWidth;
            chosenH = probeOptimal.optimalRenderHeight;
            chosenMb = projectedMb(chosenW, chosenH);
            // 循环跑完仍放不下时停在最后一个有效档（超性能）。
            found = chosenMb <= limitMb;
          }

          if (chosenMode != rrOptions.mode) {
            s_rrVramGuard.downgraded = true;
            s_rrVramGuard.mode = chosenMode;
            s_rrVramGuard.renderW = chosenW;
            s_rrVramGuard.renderH = chosenH;
          }

          std::ostringstream guardLog;
          guardLog << "[VRAM GUARD] RR request " << renderWidth << "x"
                   << renderHeight
                   << " mode=" << static_cast<int>(rrOptions.mode)
                   << " projected=" << static_cast<int>(requestedMb) << "MB"
                   << " limit=" << static_cast<int>(limitMb) << "MB"
                   << " (used=" << static_cast<int>(vram.usedMb)
                   << " budget=" << static_cast<int>(vram.budgetMb)
                   << " curRender=" << static_cast<int>(curRenderMb)
                   << " curRR=" << static_cast<int>(curRrMb)
                   << " B/px=" << static_cast<int>(bytesPerRenderPixel)
                   << ") -> "
                   << (s_rrVramGuard.downgraded ? "downgrade " : "keep ")
                   << chosenW << "x" << chosenH
                   << " mode=" << static_cast<int>(chosenMode)
                   << " projected=" << static_cast<int>(chosenMb) << "MB"
                   << (found ? "" : " (still over, smallest tier)");
          RTLog(guardLog.str());
        }
      }
    }

    if (s_rrVramGuard.downgraded) {
      rrOptions.mode = s_rrVramGuard.mode;
      renderWidth = s_rrVramGuard.renderW;
      renderHeight = s_rrVramGuard.renderH;
    }
  }
#endif

  // =====================================================
  // 2026-11-27 切档/改尺寸时立即归还旧的 DLSS 特性显存。
  //
  // 旧代码只对 DLSS-G 调 slFreeResources；DLSS-RR / DLSS-SR 换档、改输出尺寸、
  // RR↔SR 互切时，旧 NGX 特性由插件延迟回收，新特性又同帧创建 ⇒ 切换瞬间
  // 新旧两份 + 新渲染分辨率资源同时在显存里，正是"一拉就爆"的峰值。
  // 这里在**有效渲染配置**变化的那一帧先 WaitIdle、再释放上一配置所属特性，
  // 下一次 Evaluate 由 Streamline 按新 options 惰性重建。逐帧无成本。
  // A/B：-DORION_RR_FREE_ON_RESIZE=0。
  // =====================================================
#ifndef ORION_RR_FREE_ON_RESIZE
#define ORION_RR_FREE_ON_RESIZE 1
#endif
#if ORION_RR_FREE_ON_RESIZE
  if (!rawNoDenoise && !nrdFullscreenActive && !useOidn3 && g_slInitialized) {
    static uint64_t s_upscaleCfgEpoch = 0u;
    static bool s_upscaleCfgValid = false;
    static bool s_upscaleCfgSR = false;
    static int s_upscaleCfgMode = -1;
    static uint32_t s_upscaleCfgOutW = 0u;
    static uint32_t s_upscaleCfgOutH = 0u;
    static uint32_t s_upscaleCfgRenderW = 0u;
    static uint32_t s_upscaleCfgRenderH = 0u;

    const uint64_t curSlEpochForCfg =
        g_slSessionEpoch.load(std::memory_order_relaxed);
    if (s_upscaleCfgEpoch != curSlEpochForCfg) {
      s_upscaleCfgEpoch = curSlEpochForCfg;
      s_upscaleCfgValid = false;
    }

    const int cfgModeNow =
        static_cast<int>(useSR ? srOptions.mode : rrOptions.mode);
    const bool cfgChanged =
        s_upscaleCfgValid &&
        (s_upscaleCfgSR != useSR || s_upscaleCfgMode != cfgModeNow ||
         s_upscaleCfgOutW != outputWidth || s_upscaleCfgOutH != outputHeight ||
         s_upscaleCfgRenderW != renderWidth ||
         s_upscaleCfgRenderH != renderHeight);

    const bool prevFeatureReady =
        s_upscaleCfgSR ? g_dlssReady : g_dlssRRReady;
    if (cfgChanged && g_slFreeResources != nullptr && prevFeatureReady) {
      FGDeviceWaitIdle(g_device);
      const sl::Feature previousFeature =
          s_upscaleCfgSR ? sl::kFeatureDLSS : sl::kFeatureDLSS_RR;
      const sl::Result freeResult =
          g_slFreeResources(previousFeature, g_dlssViewport);
      RTLog(std::string("[UPSCALER FREE] ") + (s_upscaleCfgSR ? "SR" : "RR") +
            " mode=" + std::to_string(s_upscaleCfgMode) +
            " render=" + std::to_string(s_upscaleCfgRenderW) + "x" +
            std::to_string(s_upscaleCfgRenderH) + " -> " +
            (useSR ? "SR" : "RR") + " mode=" + std::to_string(cfgModeNow) +
            " render=" + std::to_string(renderWidth) + "x" +
            std::to_string(renderHeight) +
            " result=" + std::to_string(static_cast<int>(freeResult)));
    }

    s_upscaleCfgValid = true;
    s_upscaleCfgSR = useSR;
    s_upscaleCfgMode = cfgModeNow;
    s_upscaleCfgOutW = outputWidth;
    s_upscaleCfgOutH = outputHeight;
    s_upscaleCfgRenderW = renderWidth;
    s_upscaleCfgRenderH = renderHeight;
  }
#endif

  static bool rr53Printed = false;

  if (!rr53Printed) {
    fprintf(stderr, "[DLSS-5.3]"
                    " runtimeSizing=selected"
                    " SRQuery=enabled\n");

    fflush(stderr);

    rr53Printed = true;
  }

  {
    static uint64_t sizingMirrorKey = UINT64_MAX;
    const uint64_t sizingMirrorKeyNow =
        (static_cast<uint64_t>(useOidn3 ? 2 : (useSR ? 1 : 0)) << 48) |
        (static_cast<uint64_t>(customUpscalePct & 0xFF) << 40) |
        (static_cast<uint64_t>(g_rrMode.load() & 0xF) << 36) |
        (static_cast<uint64_t>(g_srMode.load() & 0xF) << 32) |
        (static_cast<uint64_t>(renderWidth & 0xFFFF) << 16) |
        static_cast<uint64_t>(renderHeight & 0xFFFF);
    if (sizingMirrorKeyNow != sizingMirrorKey) {
      sizingMirrorKey = sizingMirrorKeyNow;
      std::stringstream sizingMirror;
      sizingMirror << "[SIZING]"
                   << " path=" << (useOidn3 ? "OIDN3" : (useSR ? "SR" : "RR"))
                   << " rrMode=" << g_rrMode.load()
                   << " srMode=" << g_srMode.load()
                   << " customPct=" << customUpscalePct
                   << " render=" << renderWidth << "x" << renderHeight
                   << " output=" << outputWidth << "x" << outputHeight
                   << " rrOptimal=" << rrOptimal.optimalRenderWidth << "x"
                   << rrOptimal.optimalRenderHeight
                   << " rrResult=" << static_cast<int>(rrOptimalResult)
                   << " srResult=" << static_cast<int>(cachedSROptimalResult);
      RTLog(sizingMirror.str());
    }
  }

  static uint32_t rr51LastWidth = 0;
  static uint32_t rr51LastHeight = 0;

  if (rr51LastWidth != renderWidth || rr51LastHeight != renderHeight) {
    fprintf(stderr,
            "[DLSS-5.1]"
            " activeSizing=%s"
            " render=%ux%u"
            " output=%ux%u\n",

            useOidn3 ? "OIDN3" : (useSR ? "SR" : "RR"), renderWidth, renderHeight,

            outputWidth, outputHeight);

    fflush(stderr);

    rr51LastWidth = renderWidth;

    rr51LastHeight = renderHeight;
  }

  if (g_rtOutputImage == VK_NULL_HANDLE || g_rtOutputWidth != renderWidth ||
      g_rtOutputHeight != renderHeight) {
    // Internal sizing can also change independently of the window (RR/SR).
    // Order the replacement upload after the earlier camera upload/VLI users.
    if (g_cameraUboBuffer && (g_cameraUboHost.historyValid ||
                             g_cameraUboHost.sparseParams[3] != 0.0f)) {
      g_cameraUboHost.historyValid = 0u;
      g_cameraUboHost.sparseParams[3] = 0.0f;
      VkMemoryBarrier before{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      before.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT;
      before.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before,
                           0, nullptr, 0, nullptr);
      vkCmdUpdateBuffer(cmd, g_cameraUboBuffer, 0u, sizeof(CameraUBO), &g_cameraUboHost);
      VkMemoryBarrier after{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      after.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      after.dstAccessMask = VK_ACCESS_UNIFORM_READ_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &after,
                           0, nullptr, 0, nullptr);
    }
    createRTOutputImage(renderWidth, renderHeight);
  }

  if (g_rrDiffuseAlbedoImage == VK_NULL_HANDLE ||

      g_rrSpecularAlbedoImage == VK_NULL_HANDLE ||

      g_rrNormalRoughnessImage == VK_NULL_HANDLE ||

      g_rrSpecularHitDistanceImage == VK_NULL_HANDLE ||

      g_rrSpecularMotionImage == VK_NULL_HANDLE ||
      g_rrPsrDepthImage == VK_NULL_HANDLE || g_rrPsrMotionImage == VK_NULL_HANDLE ||

      g_rrStableRadianceImage == VK_NULL_HANDLE ||

      g_rrGBufferWidth != renderWidth ||

      g_rrGBufferHeight != renderHeight) {
    createRRGBufferImages(renderWidth, renderHeight);
  }

  // 2026-11-02 屏幕空间降级链（SSR + SSPT）：两条滑条都为 0 时此调用
  // 立刻返回，不建任何图 / 管线（默认关闭 ⇒ 零代价）。
  createSSHybridResources(renderWidth, renderHeight);

  createGiHalfImage(renderWidth, renderHeight);

  // 2026-11-04 A1：GI 时域重投影历史（binding 86/87）。始终创建：
  // rgen 描述符布局含 86/87，且关断走 giRayParams.y，资源很小可忽略。
  createGiTemporalImages(renderWidth, renderHeight);

  createGlassAlphaBlendImages(renderWidth, renderHeight);

  createVPTDirectHistoryBuffers(renderWidth, renderHeight);

  if (g_dlssOutputImage == VK_NULL_HANDLE || g_dlssOutputWidth != outputWidth ||
      g_dlssOutputHeight != outputHeight) {
    createDLSSOutputImage(outputWidth, outputHeight);
  }

  if (g_motionImage == VK_NULL_HANDLE || g_motionWidth != renderWidth ||
      g_motionHeight != renderHeight) {
    createMotionImage(renderWidth, renderHeight);
  }

  // 2026-11-21 P0-1：主命中世界位移旁路槽，与 motion 图同分辨率、同重建时机。
  if (g_hitOffsetImage == VK_NULL_HANDLE || g_hitOffsetWidth != renderWidth ||
      g_hitOffsetHeight != renderHeight) {
    createHitOffsetImage(renderWidth, renderHeight);
  }

  // 2026-11-11 太阳可见度滤波的资源（ORION_SUNVIS=1 才建；内部自门控）。
  // 必须在描述符集存在之后、本帧录制之前：它要往 binding 90/91 写视图。
  createSunVisResources(renderWidth, renderHeight);

  // 2026-11-19 DH LOD「G-buffer 光栅」的资源（rasterLod 旗标开启才建；
  // 内部自门控）。输出图 + compute 管线 + 记录流 SSBO + binding 96/97
  // 视图。与上面同约：描述符集已存在、本帧录制之前。实现见 Lod.cpp。
  createDhLodRasterResources(renderWidth, renderHeight);
  createOrionLodResources(renderWidth, renderHeight);

  if (g_dlssDepthImage == VK_NULL_HANDLE || g_dlssDepthWidth != renderWidth ||
      g_dlssDepthHeight != renderHeight) {
    createDLSSDepthImage(renderWidth, renderHeight);
  }

  ensureNRDResources(renderWidth, renderHeight);

  if (nrdFullscreenActive) {
    ensureNRDFullscreenResources(renderWidth, renderHeight);
  }

  if (g_dlssDepthLayout != VK_IMAGE_LAYOUT_GENERAL) {
    VkImageMemoryBarrier depthToGeneral{};

    depthToGeneral.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;

    depthToGeneral.oldLayout = g_dlssDepthLayout;

    depthToGeneral.newLayout = VK_IMAGE_LAYOUT_GENERAL;

    depthToGeneral.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

    depthToGeneral.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

    depthToGeneral.srcAccessMask = 0;

    depthToGeneral.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;

    depthToGeneral.image = g_dlssDepthImage;

    depthToGeneral.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

    depthToGeneral.subresourceRange.baseMipLevel = 0;
    depthToGeneral.subresourceRange.levelCount = 1;

    depthToGeneral.subresourceRange.baseArrayLayer = 0;
    depthToGeneral.subresourceRange.layerCount = 1;

    vkCmdPipelineBarrier(cmd,

                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,

                         VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,

                         0,

                         0, nullptr,

                         0, nullptr,

                         1, &depthToGeneral);

    g_dlssDepthLayout = VK_IMAGE_LAYOUT_GENERAL;

    std::cerr << "[DLSS DEPTH LAYOUT]"
              << " GENERAL before trace" << std::endl;
  }

  {
    bool motionTransitionedFromUndefined = false;
    if (g_motionImage != VK_NULL_HANDLE &&
        g_motionLayout != VK_IMAGE_LAYOUT_GENERAL) {
      VkImageMemoryBarrier motionToGeneral{};
      motionToGeneral.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      motionToGeneral.oldLayout = g_motionLayout;
      motionToGeneral.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      motionToGeneral.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      motionToGeneral.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      motionToGeneral.srcAccessMask = 0;
      motionToGeneral.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT |
                                      VK_ACCESS_SHADER_WRITE_BIT |
                                      VK_ACCESS_SHADER_READ_BIT;
      motionToGeneral.image = g_motionImage;
      motionToGeneral.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      motionToGeneral.subresourceRange.baseMipLevel = 0;
      motionToGeneral.subresourceRange.levelCount = 1;
      motionToGeneral.subresourceRange.baseArrayLayer = 0;
      motionToGeneral.subresourceRange.layerCount = 1;

      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT |
                               VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &motionToGeneral);

      g_motionLayout = VK_IMAGE_LAYOUT_GENERAL;
      motionTransitionedFromUndefined = true;
    }

    if (g_hitOffsetImage != VK_NULL_HANDLE &&
        g_hitOffsetLayout != VK_IMAGE_LAYOUT_GENERAL) {
      VkImageMemoryBarrier hitOffsetToGeneral{};
      hitOffsetToGeneral.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      hitOffsetToGeneral.oldLayout = g_hitOffsetLayout;
      hitOffsetToGeneral.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      hitOffsetToGeneral.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      hitOffsetToGeneral.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      hitOffsetToGeneral.srcAccessMask = 0;
      hitOffsetToGeneral.dstAccessMask =
          VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
      hitOffsetToGeneral.image = g_hitOffsetImage;
      hitOffsetToGeneral.subresourceRange.aspectMask =
          VK_IMAGE_ASPECT_COLOR_BIT;
      hitOffsetToGeneral.subresourceRange.baseMipLevel = 0;
      hitOffsetToGeneral.subresourceRange.levelCount = 1;
      hitOffsetToGeneral.subresourceRange.baseArrayLayer = 0;
      hitOffsetToGeneral.subresourceRange.layerCount = 1;

      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, 0, 0,
                           nullptr, 0, nullptr, 1, &hitOffsetToGeneral);

      g_hitOffsetLayout = VK_IMAGE_LAYOUT_GENERAL;
    }

    static VkImage motionImageClearedFor = VK_NULL_HANDLE;
    const bool needsMotionClear = (g_motionImage != VK_NULL_HANDLE) &&
                                  (motionImageClearedFor != g_motionImage ||
                                   motionTransitionedFromUndefined);

    if (needsMotionClear) {
      VkClearColorValue motionZero{};
      motionZero.float32[0] = 0.0f;
      motionZero.float32[1] = 0.0f;
      motionZero.float32[2] = 0.0f;
      motionZero.float32[3] = 0.0f;

      VkImageSubresourceRange motionRange{};
      motionRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      motionRange.baseMipLevel = 0;
      motionRange.levelCount = 1;
      motionRange.baseArrayLayer = 0;
      motionRange.layerCount = 1;

      vkCmdClearColorImage(cmd, g_motionImage, VK_IMAGE_LAYOUT_GENERAL,
                           &motionZero, 1, &motionRange);

      VkImageMemoryBarrier motionClearToTrace{};
      motionClearToTrace.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      motionClearToTrace.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      motionClearToTrace.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      motionClearToTrace.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      motionClearToTrace.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      motionClearToTrace.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      motionClearToTrace.dstAccessMask =
          VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
      motionClearToTrace.image = g_motionImage;
      motionClearToTrace.subresourceRange = motionRange;

      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &motionClearToTrace);

      motionImageClearedFor = g_motionImage;
    }
  }

  // Replacing bindings 92/100 after K1 has bound the shared descriptor
  // set invalidates the recorded commands. DeviceWaitIdle cannot protect
  // commands still being recorded. Allocate before the first RT dispatch.
  if (!prepareK1K2FrameResources(renderWidth, renderHeight)) {
    logFrameSkip("resize", "K1/K2 resources do not match render extent");
    return;
  }

  VkImageMemoryBarrier rrGuideBarriers[12]{};

  uint32_t rrGuideBarrierCount = 0;

  auto prepareRRGuideForRayGen = [&](VkImage image, VkImageLayout &layout) {
    if (layout == VK_IMAGE_LAYOUT_GENERAL) return;

    VkImageMemoryBarrier &b = rrGuideBarriers[rrGuideBarrierCount++];

    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;

    b.oldLayout = layout;
    layout = VK_IMAGE_LAYOUT_GENERAL;
    b.newLayout = layout;

    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

    b.srcAccessMask = 0;

    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

    b.image = image;

    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

    b.subresourceRange.baseMipLevel = 0;
    b.subresourceRange.levelCount = 1;

    b.subresourceRange.baseArrayLayer = 0;
    b.subresourceRange.layerCount = 1;
  };

  if (!useSR) {
    prepareRRGuideForRayGen(g_rrDiffuseAlbedoImage, g_rrDiffuseAlbedoLayout);

    prepareRRGuideForRayGen(g_rrSpecularAlbedoImage, g_rrSpecularAlbedoLayout);

    prepareRRGuideForRayGen(g_rrNormalRoughnessImage,
                            g_rrNormalRoughnessLayout);

    prepareRRGuideForRayGen(g_rrSpecularHitDistanceImage,
                            g_rrSpecularHitDistanceLayout);

    prepareRRGuideForRayGen(g_rrSpecularMotionImage, g_rrSpecularMotionLayout);
  }

  prepareRRGuideForRayGen(g_rrStableRadianceImage, g_rrStableRadianceLayout);

  if (k2DirectIndirectSplitEnabled()) {
    prepareRRGuideForRayGen(g_k2DirectImage, g_k2DirectLayout);
    if (g_k2LocalDirectImage != VK_NULL_HANDLE) {
      prepareRRGuideForRayGen(g_k2LocalDirectImage, g_k2LocalDirectLayout);
    }
    prepareRRGuideForRayGen(g_k2GiTraceImage, g_k2GiTraceLayout);
  }
  if (rrGuideBarrierCount > 0) {
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, rrGuideBarrierCount, rrGuideBarriers);
    RTLog("[RT RESIZE] prepared " + std::to_string(renderWidth) + "x" +
          std::to_string(renderHeight) + " before K1, transitions=" +
          std::to_string(rrGuideBarrierCount) + " history=" +
          std::to_string(g_cameraUboHost.historyValid));
  }

  VkImageMemoryBarrier barrier{};

  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;

  barrier.oldLayout = g_rtOutputLayout;

  barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;

  barrier.srcAccessMask = 0;

  barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;

  barrier.image = g_rtOutputImage;

  barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

  barrier.subresourceRange.baseMipLevel = 0;
  barrier.subresourceRange.levelCount = 1;

  barrier.subresourceRange.baseArrayLayer = 0;
  barrier.subresourceRange.layerCount = 1;

  if (g_rtOutputLayout != VK_IMAGE_LAYOUT_GENERAL) {

    VkImageMemoryBarrier barrier{};

    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;

    barrier.oldLayout = g_rtOutputLayout;

    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;

    barrier.srcAccessMask = 0;

    barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;

    barrier.image = g_rtOutputImage;

    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = 1;

    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = 1;

    vkCmdPipelineBarrier(

        cmd,

        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,

        VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,

        0,

        0, nullptr,

        0, nullptr,

        1, &barrier);

    std::cerr << "[RT OUTPUT LAYOUT] " << (int)g_rtOutputLayout
              << " -> GENERAL before trace" << std::endl;

    g_rtOutputLayout = VK_IMAGE_LAYOUT_GENERAL;
  }

  static bool printedHandle = false;

  if (!printedHandle) {

    printedHandle = true;
  }

  recordDhTextureBarrier(cmd);

  prepareVPTDirectHistoryBuffers(cmd);

  // 2026-11-04 A1：GI 时域历史 clear + 帧内屏障（needsClear 只在重建帧为真）。
  prepareGiTemporalHistoryImages(cmd);

  writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_SETUP);

  perfL10CpuPhaseAdvance(PERF_L10_CPU_P_WATER);

  // 2026-12-17: Evaluate zero-stall async visibility readback before water
  // passes so g_sceneSkipWaterThisFrame can gate FFT/caustics on the same frame.
  updateSceneVisibilityCullBeforeFrame();

  recordWaterSimulation(cmd);

  writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_WSIM);

  recordWaterFftUpdate(cmd);

  writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_WFFT);

  // 2026-11-09：这里原本还有三个恒不录制的分支 —— recordWaterFoam 的 #if 0
  // 死块、kWATER_CAUSTIC_PASS_ENABLED（OrionInternal.h 里恒 false）包住的
  // recordWaterCaustics，以及它们隔出的两个空 timestamp scope（WCAUS / CAUS）。
  // 全部删除：真实在跑的是 recordWaterCausticMap（water_caustic_map.comp）。
  recordWaterCausticMap(cmd);
  recordWaterVolumeLut(cmd);
  LavaFlow::record(cmd);

  perfL10CpuPhaseAdvance(PERF_L10_CPU_P_RT);

  writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_CLOUDPIPE);
  const auto rtPhaseT0 = std::chrono::steady_clock::now();
  auto rtPhaseMark = rtPhaseT0;
  double rtSpikeCloudPipe = 0.0, rtSpikeSkyPipe = 0.0, rtSpikeShadowFar = 0.0;
  double rtSpikeSharc = 0.0, rtSpikeBind = 0.0, rtSpikeSky = 0.0;
  double rtSpikeTrace = 0.0, rtSpikeSharcResolve = 0.0;
  auto rtMark = [&rtPhaseMark]() {
    const auto now = std::chrono::steady_clock::now();
    const double ms =
        std::chrono::duration<double, std::milli>(now - rtPhaseMark).count();
    rtPhaseMark = now;
    return ms;
  };
  {
    // 2026-11-13 "远云脱离RR"开关退役（开启档把云合成写进 RR 的输入图，
    // 关回旧档时污染持久历史导致黑屏，见 recordCloudComposite 删除说明）。
    // 云固定在 render 分辨率渲染、RR 之前合成（旧档）。
    uint32_t cloudPassWidth = renderWidth;
    uint32_t cloudPassHeight = renderHeight;
    const uint32_t cloudQuality = g_cloudQuality.load();
    const uint32_t cloudDownscale =
        cloudQuality == 0u ? 4u : (cloudQuality == 2u ? 1u : 2u);
    cloudPassWidth = std::max(1u, cloudPassWidth / cloudDownscale);
    cloudPassHeight = std::max(1u, cloudPassHeight / cloudDownscale);

    const uint32_t cloudFloorPercent = g_cloudResFloorPercent.load();
    if (cloudFloorPercent > 0u && g_dlssOutputWidth > 0u &&
        g_dlssOutputHeight > 0u) {
      // 2026-12-10 Round 2A 回归回退：实机验证当 DLSS-RR Ultra Performance
      // (707x400) 叠加 cloudTemporalMode=2 (1/4 march) 时，把云缓冲强钳到
      // renderWidth x renderHeight 会把 march 压到 354x200 导致云明显发糊。
      // 必须严格尊重用户 UI 的 cloudResFloorPercent 下限设置。
      const uint32_t floorWidth =
          (g_dlssOutputWidth * cloudFloorPercent + 99u) / 100u;
      const uint32_t floorHeight =
          (g_dlssOutputHeight * cloudFloorPercent + 99u) / 100u;
      cloudPassWidth =
          std::min(std::max(cloudPassWidth, floorWidth), g_dlssOutputWidth);
      cloudPassHeight =
          std::min(std::max(cloudPassHeight, floorHeight), g_dlssOutputHeight);
    } else if (cloudFarBandSplitActive()) {
      static const double s_fraction = []() -> double {
        const char *raw = std::getenv("ORION_CLOUD_FARBAND_RES");

        if (raw == nullptr) {
          // Default 0.50 of display res: razor-sharp under DLSS RR Ultra
          // Performance while staying fast via empty-space skipping and leaner
          // light marching.
          return 0.50;
        }

        const double value = std::atof(raw);

        return (value > 0.0 && value <= 1.0) ? value : 0.0;
      }();

      if (s_fraction > 0.0 && g_dlssOutputWidth > 0u &&
          g_dlssOutputHeight > 0u) {
        const uint32_t targetWidth = static_cast<uint32_t>(
            static_cast<double>(g_dlssOutputWidth) * s_fraction + 0.5);
        const uint32_t targetHeight = static_cast<uint32_t>(
            static_cast<double>(g_dlssOutputHeight) * s_fraction + 0.5);

        cloudPassWidth = std::max(cloudPassWidth, targetWidth);
        cloudPassHeight = std::max(cloudPassHeight, targetHeight);
      }
    }

    createVolumetricCloudPipeline(cloudPassWidth, cloudPassHeight);
  }
  rtSpikeCloudPipe = rtMark();
  createSkyAtmospherePipeline();
  rtSpikeSkyPipe = rtMark();

  // (updateSceneVisibilityCullBeforeFrame already evaluated before water passes above.)

  {
    ScopedVkDebugLabel cloudPrepassLabel(cmd, "Clouds-Prepass-RT");
    prepareCloudPrepassForRt(cmd);
  }

  writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_RTPIPE);

  recordSunShadowFarMap(cmd);
  rtSpikeShadowFar = rtMark();

  writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_SFAR);

  // ===================================================================
  // 2026-11-19 DH LOD「G-buffer 光栅」每帧派发（rasterLod，默认关）。
  // 位置 = RT 主派发（traceK1K2）之前、与 recordSunShadowFarMap 同一
  // 「rgen 之前」段：K1 mode=14 在本帧 rgen 里读这两张图，同一
  // command buffer 内的 dispatch -> barrier -> trace 顺序即同步。
  // 旗标关闭时内部首行短路，不录任何命令，行为与改前逐位一致。
  // 2026-12-16 Batch 6: 全室内/地下 0 天空且 0 玻璃水像素时自动跳过 LOD 光栅化。
  // ===================================================================
  ensureLodFogBuffer();
  // Invalidate before any LOD early-out. Don't reuse another world's shadows.
  if (g_lodFogShadowBuffer) {
    VkBufferMemoryBarrier bar{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    bar.buffer = g_lodFogShadowBuffer;
    bar.size = VK_WHOLE_SIZE;
    bar.srcQueueFamilyIndex = bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        0,0,nullptr,1,&bar,0,nullptr);
    vkCmdFillBuffer(cmd, g_lodFogShadowBuffer, 0, 16, 0);
    // Terrain availability is independent of sunlight.
    vkCmdFillBuffer(cmd, g_lodFogShadowBuffer, (12u + 256u*256u)*4u, 4, 0);
    bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0,0,nullptr,1,&bar,0,nullptr);
  }
  if (!g_sceneSkipLodThisFrame) {
    recordDhLodRasterPass(cmd);
    recordOrionLodPass(cmd);
  }
  syncCloudLodDepth(orionCloudDepthView());

  recordSharcZeroFillIfNeeded(cmd);
  if (!k2DirectIndirectSplitEnabled()) {
    recordSharcUpdate(cmd, renderWidth, renderHeight);
  }
  rtCheckpoint(cmd, "frame:post-sharc-update");
  rtSpikeSharc = rtMark();

  writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_SHARCUP);

  // K1/K2 multi-dispatch is the sole RT path and binds its own pipelines/sets.
  rtSpikeBind = rtMark();

  auto trace = getCmdTraceRays();

  if (!trace) {
    logFrameSkip("noTraceRays", "getCmdTraceRays returned null");

    return;
  }

  setPerfL10GpuRenderSize(renderWidth, renderHeight);
  rtCheckpoint(cmd, "frame:sky-atmo");
  {
    ScopedVkDebugLabel skyLabel(cmd, "Sky-Atmosphere");
    recordSkyAtmosphere(cmd, true);
  }

  prepareVolumeRestirOverlapped(cmd, renderWidth, renderHeight);
  rtSpikeSky = rtMark();

  writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_SKY);

  // Both passes can republish bindings on resize. Finish them before
  // the optional half-resolution GI dispatch binds the same RT set.
  {
    ScopedVkDebugLabel sparseMaskLabel(cmd, "Sparse-Mask");
    recordSparseActiveMask(cmd, renderWidth, renderHeight);
  }

  recordGlassAlphaBlendPrepare(cmd);

  rtCheckpoint(cmd, "frame:gi-half");
  recordGiHalfPass(cmd, renderWidth, renderHeight);
  writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_GI);

  // 2026-11-05 B：K1(主视线)→landing→K2(传输) 多发拆分管线 = 唯一 RT 路径
  // （2026-11-16 主管线退役定案：6-stage 主单体创建点全 #if 0，单发 fallback
  // 随之消失——traceK1K2 失败=腿创建失败，整局无 RT 属既有口径）。
  rtCheckpoint(cmd, "frame:trace-start");
  {
    ScopedVkDebugLabel rtK1K2Label(cmd, "RT-K1K2");
    if (!traceK1K2(cmd, renderWidth, renderHeight)) {
      resetDeferredVliAndLightGridCompute();
    }
    flushDeferredCloudPrepassForRt(cmd);
    flushDeferredAerialLutBarrier(cmd);
    finishDeferredVolumeRestirIfNeeded(cmd);
    recordFarVoxelRtDeferredTrace(cmd, true);
  }
  rtCheckpoint(cmd, "frame:trace-done");
  rtProbeRecordMidFrameCopy(cmd);
  rtSpikeTrace = rtMark();
  writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_TRACE);

  // 2026-11-11 太阳可见度滤波（ORION_SUNVIS=1，默认关）：上一步的 raygen 已经把
  // (可见度, 遮挡距离, 线性 viewZ) 写进 binding 90，这里在半分辨率上按遮挡距离
  // 做变半径加权平均 → binding 91 的 ping-pong，供**下一帧** raygen
  // 重投影采样。 关闭时立刻返回，不录任何命令。
  recordSunVisFilter(cmd);

  recordGlassAlphaBlend(cmd, renderWidth, renderHeight);

  rtCheckpoint(cmd, "frame:sharc-resolve");
  if (!k2DirectIndirectSplitEnabled()) {
    recordSharcResolve(cmd);
  }
  rtCheckpoint(cmd, "frame:post-sharc-resolve");
  rtSpikeSharcResolve = rtMark();

  // 2026-11-02 屏幕空间降级链（SSR + SSPT）。挂点在这里的理由：
  //   · 本帧 rgen 已写完颜色 / 深度 / guide / 分项 G-buffer；
  //   · 玻璃 alpha-blend 已在本帧颜色上合成（2716）⇒ 拷贝的基准色是最终色；
  //   · 还没进 NRD / DLSS ⇒ 屏幕空间的偏差仍能被降噪与 RR 吃掉。
  // 默认关闭时本调用立刻返回，不录任何命令。
  recordSSHybridPass(cmd, renderWidth, renderHeight);

  if (!g_sceneSkipLodThisFrame) {
    recordOrionLodNeuralRadiance(cmd, renderWidth, renderHeight);
  }

  rtCheckpoint(cmd, "frame:post-sshybrid");

  {
    const auto rtPhaseEnd = std::chrono::steady_clock::now();
    const double rtPhaseTotal =
        std::chrono::duration<double, std::milli>(rtPhaseEnd - rtPhaseT0)
            .count();
    if (rtPhaseTotal > 25.0) {
      char rtSpikeBuffer[320];
      std::snprintf(
          rtSpikeBuffer, sizeof(rtSpikeBuffer),
          "[RT SPIKE] total=%.1fms cloudPipe=%.1f skyPipe=%.1f shadowFar=%.1f "
          "sharc=%.1f bind=%.1f sky=%.1f trace=%.1f sharcResolve=%.1f "
          "render=%ux%u",
          rtPhaseTotal, rtSpikeCloudPipe, rtSpikeSkyPipe, rtSpikeShadowFar,
          rtSpikeSharc, rtSpikeBind, rtSpikeSky, rtSpikeTrace,
          rtSpikeSharcResolve, renderWidth, renderHeight);
      RTLog(std::string(rtSpikeBuffer));
    }
  }

  writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_RT);

  perfL10CpuPhaseAdvance(PERF_L10_CPU_P_CLOUD);

  endPerfL10RayStats(cmd);

  // RT 阶段三计数器：帧尾把设备缓冲拷进 ring staging（trace 边界之后）。
  endRtStageCounters(cmd);

#if NRD_LOCAL_DI_CONFIDENCE
  if (kNrdLocalDiEnabled) {
    g_nrdConfidenceViewThisFrame =
        recordDiConfidence(cmd, renderWidth, renderHeight);
  } else {
    g_nrdConfidenceViewThisFrame = VK_NULL_HANDLE;
  }
#endif

  // 2026-11-09：这里原本是 if(g_directAtrousEnabled){ recordDirectAtrous(...)
  // }。 该标志在 State.cpp 里被初始化为 false，全工程没有任何赋值点 ⇒
  // 分支恒不执行， 已删除（recordDirectAtrous 的定义保留，供将来重接 NRD
  // 时使用）。

  if (kNrdLocalDiEnabled && !g_directAtrousReady && g_nrdReady) {
    recordNRDLocalDenoiser(cmd, renderWidth, renderHeight);
  }

#if NRD_LOCAL_DI_CONFIDENCE
  if (kNrdLocalDiEnabled && g_nrdConfidenceViewThisFrame != VK_NULL_HANDLE) {
    g_diConfidenceParity ^= 1u;
  }
#endif

  // 2026-12-05：composite 读 binding 41（ReSTIR DI 空间缓冲，C++ 侧从未绑定）
  // 与 NRD 的 OUT 图；缺生产者时绝不能 dispatch，见 Nrd.cpp 的「NRD 审计」。
  if (kNrdLocalDiEnabled && kNrdInputsHaveProducers &&
      (g_nrdReady || g_directAtrousReady)) {
    if (g_nrdCompositePipeline != VK_NULL_HANDLE) {
      VkImageMemoryBarrier colourForNRD{};
      colourForNRD.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      colourForNRD.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      colourForNRD.dstAccessMask =
          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      colourForNRD.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      colourForNRD.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      colourForNRD.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      colourForNRD.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      colourForNRD.image = g_rtOutputImage;
      colourForNRD.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      colourForNRD.subresourceRange.baseMipLevel = 0u;
      colourForNRD.subresourceRange.levelCount = 1u;
      colourForNRD.subresourceRange.baseArrayLayer = 0u;
      colourForNRD.subresourceRange.layerCount = 1u;

      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                           0, nullptr, 1, &colourForNRD);

      if (g_nrdMvProbeImage != VK_NULL_HANDLE) {
        VkImageMemoryBarrier mvProbeForComposite{};
        mvProbeForComposite.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        mvProbeForComposite.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mvProbeForComposite.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        mvProbeForComposite.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        mvProbeForComposite.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        mvProbeForComposite.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        mvProbeForComposite.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        mvProbeForComposite.image = g_nrdMvProbeImage;
        mvProbeForComposite.subresourceRange.aspectMask =
            VK_IMAGE_ASPECT_COLOR_BIT;
        mvProbeForComposite.subresourceRange.baseMipLevel = 0u;
        mvProbeForComposite.subresourceRange.levelCount = 1u;
        mvProbeForComposite.subresourceRange.baseArrayLayer = 0u;
        mvProbeForComposite.subresourceRange.layerCount = 1u;

        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &mvProbeForComposite);
      }

      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                        g_nrdCompositePipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                              g_nrdCompositePipelineLayout, 0u, 1u,
                              &g_rayTracingDescriptorSet, 0u, nullptr);

      NRDCompositePushConstants compositePush{};
      compositePush.width = renderWidth;
      compositePush.height = renderHeight;
      vkCmdPushConstants(cmd, g_nrdCompositePipelineLayout,
                         VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(compositePush),
                         &compositePush);
      vkCmdDispatch(cmd, (renderWidth + 7u) / 8u, (renderHeight + 7u) / 8u, 1u);

      VkImageMemoryBarrier colourAfterNRD{};
      colourAfterNRD.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      colourAfterNRD.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      colourAfterNRD.dstAccessMask =
          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      colourAfterNRD.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      colourAfterNRD.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      colourAfterNRD.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      colourAfterNRD.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      colourAfterNRD.image = g_rtOutputImage;
      colourAfterNRD.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      colourAfterNRD.subresourceRange.baseMipLevel = 0u;
      colourAfterNRD.subresourceRange.levelCount = 1u;
      colourAfterNRD.subresourceRange.baseArrayLayer = 0u;
      colourAfterNRD.subresourceRange.layerCount = 1u;

      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &colourAfterNRD);
    }
  }

  // 2026-11-02：屏幕空间降级链的"上一帧最终色"快照。放在 NRD composite
  // 之后 ⇒ 下一帧 SSR/SSPT 拿到的辐射源是降噪过的色，不是 1spp 噪声。
  // 体积云在 2915 之后才合成，所以历史色里不含云（已知、可接受：
  // 云的贡献在反射里本来就被 RR 当低置信度处理）。
  rtCheckpoint(cmd, "frame:post-nrd");

  recordSSHybridHistoryCopy(cmd);

  rtCheckpoint(cmd, "frame:post-ssh-copy");

  const bool volumeWritten = recordVolumetricClouds(cmd);
  // Report actual recorded work separately from the underwater god-ray gate.
  const unsigned volumeState = (volRestirEnabled() ? 1u : 0u) |
      (g_localLightGpuCount ? 2u : 0u) | (volumeWritten ? 4u : 0u);
  static unsigned lastVolumeState = ~0u;
  if (volumeState != lastVolumeState) {
    lastVolumeState = volumeState;
    RTLog("[VOL RESTIR STATE] enabled=" + std::to_string(volumeState & 1u) +
          " lights=" + std::to_string(g_localLightGpuCount) +
          " gridCells=" + std::to_string(g_localLightGridCellCount) +
          " compositeRecorded=" + std::to_string(volumeWritten ? 1 : 0));
  }

  rtCheckpoint(cmd, "frame:post-clouds");

  writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_CLOUD);

  perfL10CpuPhaseAdvance(PERF_L10_CPU_P_DLSS);

  // =====================================================
  // 2026-12-05 Q1-C：NRD 全屏降噪（REBLUR_DIFFUSE_SPECULAR）。
  // 在 slInputBarriers 之前执行：RT 腿刚写完 g_rtOutputImage / guides，
  // prepare 解调 → NRD dispatch → composite 重调回 g_rtOutputImage；
  // 随后 5251 起的 slInputBarriers 会把最终色交给下面的 blit。
  // =====================================================
  if (nrdFullscreenActive && g_nrdFullscreenReady) {
    ScopedVkDebugLabel nrdFullscreenLabel(cmd, "NRD-FULLSCREEN");
    recordNRDFullscreenPrepare(cmd, renderWidth, renderHeight);
    recordNRDFullscreenDenoiser(cmd, renderWidth, renderHeight);
    recordNRDFullscreenComposite(cmd, renderWidth, renderHeight);
  }

  // 2026-12-10 RR 优化包: 消除 RR/Raw/NRD 路径上的双层冗余 slInputBarriers：
  //   · rawNoDenoise / nrdFullscreenActive 紧随其后的 rawBefore 已覆盖同步；
  //   · useRR 由 recordRRGuideRelax 合并为单次进入 + 单次出图屏障（若未跑则兜底）；
  //   · useSR 仅同步 SR 实际读取的 3 张图（color / depth / motion）。
  if (!rawNoDenoise && !nrdFullscreenActive && useSR) {
    VkImageMemoryBarrier srInputBarriers[3]{};
    auto setupSRReadBarrier = [](VkImageMemoryBarrier &b, VkImage image) {
      b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
      b.image = image;
      b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    };
    setupSRReadBarrier(srInputBarriers[0], g_rtOutputImage);
    setupSRReadBarrier(srInputBarriers[1], g_dlssDepthImage);
    setupSRReadBarrier(srInputBarriers[2], g_motionImage);
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0u, 0u, nullptr, 0u, nullptr, 3u, srInputBarriers);
  }

  const bool dlssOutputAlreadyGeneral =
      (g_dlssOutputLayout == VK_IMAGE_LAYOUT_GENERAL);
  VkImageMemoryBarrier dlssLayoutBarriers[3]{};
  uint32_t dlssLayoutBarrierCount = 0;

  if (g_dlssOutputLayout != VK_IMAGE_LAYOUT_GENERAL) {
    VkImageMemoryBarrier &b = dlssLayoutBarriers[dlssLayoutBarrierCount++];

    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;

    b.oldLayout = g_dlssOutputLayout;

    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;

    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

    b.srcAccessMask = 0;

    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;

    b.image = g_dlssOutputImage;

    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

    b.subresourceRange.baseMipLevel = 0;

    b.subresourceRange.levelCount = 1;

    b.subresourceRange.baseArrayLayer = 0;

    b.subresourceRange.layerCount = 1;

    std::cerr << "[DLSS OUTPUT LAYOUT]"
              << " " << (int)g_dlssOutputLayout << " -> GENERAL before Evaluate"
              << std::endl;
  }
  if (g_dlssDepthLayout != VK_IMAGE_LAYOUT_GENERAL) {
    VkImageMemoryBarrier &b = dlssLayoutBarriers[dlssLayoutBarrierCount++];

    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;

    b.oldLayout = g_dlssDepthLayout;

    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;

    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

    b.srcAccessMask = 0;

    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;

    b.image = g_dlssDepthImage;

    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

    b.subresourceRange.baseMipLevel = 0;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.baseArrayLayer = 0;
    b.subresourceRange.layerCount = 1;
  }

  if (g_motionLayout != VK_IMAGE_LAYOUT_GENERAL) {
    VkImageMemoryBarrier &b = dlssLayoutBarriers[dlssLayoutBarrierCount++];

    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;

    b.oldLayout = g_motionLayout;

    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;

    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

    b.srcAccessMask = 0;

    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;

    b.image = g_motionImage;

    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

    b.subresourceRange.baseMipLevel = 0;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.baseArrayLayer = 0;
    b.subresourceRange.layerCount = 1;
  }

  if (dlssLayoutBarrierCount > 0) {
    vkCmdPipelineBarrier(cmd,

                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,

                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_TRANSFER_BIT,

                         0,

                         0, nullptr,

                         0, nullptr,

                         dlssLayoutBarrierCount, dlssLayoutBarriers);

    g_dlssOutputLayout = VK_IMAGE_LAYOUT_GENERAL;

    g_dlssDepthLayout = VK_IMAGE_LAYOUT_GENERAL;

    g_motionLayout = VK_IMAGE_LAYOUT_GENERAL;
  }

  // Ensure previous frame's compute/transfer reads from g_dlssOutputImage
  // complete before DLSS writes into it (WAR hazard protection).
  if (dlssOutputAlreadyGeneral && !rawNoDenoise && !nrdFullscreenActive &&
      !useOidn3 && g_dlssOutputImage != VK_NULL_HANDLE) {
    VkImageMemoryBarrier dlssOutWarBarrier{};
    dlssOutWarBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    dlssOutWarBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    dlssOutWarBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    dlssOutWarBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    dlssOutWarBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    dlssOutWarBarrier.srcAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    dlssOutWarBarrier.dstAccessMask =
        VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    dlssOutWarBarrier.image = g_dlssOutputImage;
    dlssOutWarBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u,
                                          1u};
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0u, 0u, nullptr, 0u, nullptr, 1u, &dlssOutWarBarrier);
  }

  // =====================================================
  // 2026-12-05 未降噪直出（降噪器 = 关闭 / NRD，或 RR/SR 函数缺失）：
  // RT 已经把本帧原始 1-spp 颜色写进 g_rtOutputImage（渲染分辨率），上面
  // 5239 起的 slInputBarriers 已经把它从 SHADER_WRITE 交给 TRANSFER 读。
  // 这里只做一次 blit：渲染分辨率 → 显示分辨率（LINEAR，1:1 时等价拷贝），
  // 写进 g_dlssOutputImage —— 之后的远带云合成、自动曝光、显示后处理、
  // FG 掩码全部照旧读这张图，所以整条显示链不需要任何改动。
  // 注意：本档**不**关抖动（primary ray 的 DLSS 抖动仍按 frameCount 走
  // Halton），画面会有亚像素抖动 + 1-spp 噪点，这正是「未降噪」应有的样子；
  // 是否要给未降噪档单独关抖动，见 NRD降噪器接入顾问咨询_2026-12-05.md。
  // =====================================================
  bool runRawBlit = (rawNoDenoise || nrdFullscreenActive);
  bool denoiserOutputFresh = false;
  bool denoiserDispatched = false;

  if (useOidn3) {
    float oidnJitterX = 0.0f;
    float oidnJitterY = 0.0f;
    if (g_cameraUboMapped) {
      const CameraUBO *cameraUbo =
          static_cast<const CameraUBO *>(g_cameraUboMapped);
      oidnJitterX = cameraUbo->cloudLightParams[0];
      oidnJitterY = cameraUbo->cloudLightParams[1];
    } else {
      GetDLSSFrameJitter(
          static_cast<uint32_t>(std::max(g_lastCameraFrame, 0)), oidnJitterX,
          oidnJitterY);
    }

    static uint32_t lastOidnOutW = 0u;
    static uint32_t lastOidnOutH = 0u;
    static uint32_t lastOidnRenW = 0u;
    static uint32_t lastOidnRenH = 0u;
    static int lastOidnMv = -1;
    static int lastOidnLod = -1;
    const int curOidnMv = (g_motionVectorsEnabled.load() != 0u) ? 1 : 0;
    const int curOidnLod = orionBuiltinLodActive() ? 1 : 0;
    const bool oidnSparseReset =
        g_sparseRateHistoryReset.exchange(false, std::memory_order_relaxed);
    const bool oidnReset =
        (lastOidnOutW != outputWidth) || (lastOidnOutH != outputHeight) ||
        (lastOidnRenW != renderWidth) || (lastOidnRenH != renderHeight) ||
        (lastOidnMv != curOidnMv) ||
        (lastOidnLod != -1 && lastOidnLod != curOidnLod) || oidnSparseReset;
    lastOidnOutW = outputWidth;
    lastOidnOutH = outputHeight;
    lastOidnRenW = renderWidth;
    lastOidnRenH = renderHeight;
    lastOidnMv = curOidnMv;
    lastOidnLod = curOidnLod;

    const bool oidnOk = recordOidn3Denoiser(
        cmd, renderWidth, renderHeight, outputWidth, outputHeight, oidnJitterX,
        oidnJitterY, oidnReset);
    if (oidnOk) {
      if (g_rayTracingPipeline != VK_NULL_HANDLE) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                          g_rayTracingPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                                g_rayTracingPipelineLayout, 0, 1,
                                &g_rayTracingDescriptorSet, 0, nullptr);
      }
      g_slOutputFreshThisFrame.store(false, std::memory_order_relaxed);
      g_hasPrevCameraMatrices = false;
      denoiserOutputFresh = true;
      denoiserDispatched = true;
      rtCheckpoint(cmd, "frame:post-oidn3");
    } else {
      runRawBlit = true;
    }
  }

  if (runRawBlit) {
    ScopedVkDebugLabel rawLabel(cmd, "RAW-NO-DENOISE");

    VkImageMemoryBarrier rawBefore[2]{};
    for (uint32_t i = 0u; i < 2u; ++i) {
      rawBefore[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      rawBefore[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      rawBefore[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
      rawBefore[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      rawBefore[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      rawBefore[i].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      rawBefore[i].subresourceRange.baseMipLevel = 0u;
      rawBefore[i].subresourceRange.levelCount = 1u;
      rawBefore[i].subresourceRange.baseArrayLayer = 0u;
      rawBefore[i].subresourceRange.layerCount = 1u;
    }

    rawBefore[0].image = g_rtOutputImage;
    rawBefore[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    rawBefore[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

    rawBefore[1].image = g_dlssOutputImage;
    rawBefore[1].srcAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    rawBefore[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;

    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 2, rawBefore);

    VkImageBlit rawBlit{};
    rawBlit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    rawBlit.srcSubresource.mipLevel = 0u;
    rawBlit.srcSubresource.baseArrayLayer = 0u;
    rawBlit.srcSubresource.layerCount = 1u;
    rawBlit.srcOffsets[0] = VkOffset3D{0, 0, 0};
    rawBlit.srcOffsets[1] =
        VkOffset3D{static_cast<int32_t>(g_rtOutputWidth),
                   static_cast<int32_t>(g_rtOutputHeight), 1};
    rawBlit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    rawBlit.dstSubresource.mipLevel = 0u;
    rawBlit.dstSubresource.baseArrayLayer = 0u;
    rawBlit.dstSubresource.layerCount = 1u;
    rawBlit.dstOffsets[0] = VkOffset3D{0, 0, 0};
    rawBlit.dstOffsets[1] =
        VkOffset3D{static_cast<int32_t>(g_dlssOutputWidth),
                   static_cast<int32_t>(g_dlssOutputHeight), 1};

    vkCmdBlitImage(cmd, g_rtOutputImage, VK_IMAGE_LAYOUT_GENERAL,
                   g_dlssOutputImage, VK_IMAGE_LAYOUT_GENERAL, 1, &rawBlit,
                   VK_FILTER_LINEAR);

    VkImageMemoryBarrier rawAfter[2]{};
    for (uint32_t i = 0u; i < 2u; ++i) {
      rawAfter[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      rawAfter[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      rawAfter[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
      rawAfter[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      rawAfter[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      rawAfter[i].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      rawAfter[i].subresourceRange.baseMipLevel = 0u;
      rawAfter[i].subresourceRange.levelCount = 1u;
      rawAfter[i].subresourceRange.baseArrayLayer = 0u;
      rawAfter[i].subresourceRange.layerCount = 1u;
    }

    rawAfter[0].image = g_rtOutputImage;
    rawAfter[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    rawAfter[0].dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

    rawAfter[1].image = g_dlssOutputImage;
    rawAfter[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    rawAfter[1].dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                         0, 0, nullptr, 0, nullptr, 2, rawAfter);

    g_dlssOutputLayout = VK_IMAGE_LAYOUT_GENERAL;

    // 帧生成吃 RR 输出；本档没有 ⇒ 本帧没有「新鲜 SL 输出」，且清空相机历史以便切回 RR 时强制 reset。
    g_slOutputFreshThisFrame.store(false, std::memory_order_relaxed);
    g_hasPrevCameraMatrices = false;

    {
      static uint32_t lastRawW = 0u;
      static uint32_t lastRawH = 0u;
      if (lastRawW != g_rtOutputWidth || lastRawH != g_rtOutputHeight) {
        lastRawW = g_rtOutputWidth;
        lastRawH = g_rtOutputHeight;
        RTLog(
            "[RAW-NO-DENOISE] blit render=" + std::to_string(g_rtOutputWidth) +
            "x" + std::to_string(g_rtOutputHeight) +
            " -> output=" + std::to_string(g_dlssOutputWidth) + "x" +
            std::to_string(g_dlssOutputHeight) + " (LINEAR, 未降噪/未超分)");
      }
    }

    denoiserOutputFresh = true;
    denoiserDispatched = true;
    rtCheckpoint(cmd, "frame:post-raw");
  } else if (!useOidn3 && (g_dlssRRReady || g_dlssReady)) {
    if (!g_currentSLFrameValid || g_currentSLFrameToken == nullptr) {
      logFrameSkip(
          "slFrameInvalid",
          std::string("valid=") + (g_currentSLFrameValid ? "1" : "0") +
              " tokenNull=" + ((g_currentSLFrameToken == nullptr) ? "1" : "0") +
              " rrReady=" + (g_dlssRRReady ? "1" : "0") +
              " dlssReady=" + (g_dlssReady ? "1" : "0") +
              " idx=" + std::to_string(g_currentSLFrameIndex));

      return;
    }

    sl::FrameToken *frameToken = g_currentSLFrameToken;

    static uint64_t lastDLSSFrameEpoch = 0u;
    static uint32_t lastDLSSFrameIndex = UINT32_MAX;
    const uint64_t curSlEpochForFrame =
        g_slSessionEpoch.load(std::memory_order_relaxed);
    if (lastDLSSFrameEpoch != curSlEpochForFrame) {
      lastDLSSFrameEpoch = curSlEpochForFrame;
      lastDLSSFrameIndex = UINT32_MAX;
    }

    if (lastDLSSFrameIndex == g_currentSLFrameIndex) {
      logFrameSkip("slFrameIndexFrozen",
                   std::string("idx=") + std::to_string(g_currentSLFrameIndex) +
                       " last=" + std::to_string(lastDLSSFrameIndex));

      return;
    }

    lastDLSSFrameIndex = g_currentSLFrameIndex;

    uint32_t dlssJitterFrameIndex = 0u;

    sl::float4x4 currentCameraViewToWorld = {
        sl::float4(1, 0, 0, 0), sl::float4(0, 1, 0, 0), sl::float4(0, 0, 1, 0),
        sl::float4(0, 0, 0, 1)};

    sl::float4x4 currentClipToCameraView = currentCameraViewToWorld;

    sl::float4x4 currentCameraViewToClip = currentCameraViewToWorld;

    sl::float4x4 currentWorldToCameraView = currentCameraViewToWorld;

    if (g_cameraUboMapped) {
      const CameraUBO *cameraUbo =
          static_cast<const CameraUBO *>(g_cameraUboMapped);

      currentCameraViewToWorld =
          JOMLColumnMajorToSLRowMajor(cameraUbo->viewInverse);

      currentClipToCameraView =
          JOMLColumnMajorToSLRowMajor(cameraUbo->projInverse);

      // 2026-12-10 RR 优化包: 直接复用 updateCamera 已按 double 精度求逆好的
      // viewMatrix / projectionMatrix（兼容反胃/传送门非正交变换），省去每帧
      // 两次 4x4 sl::matrixFullInvert。
      const bool hasDerivedProj =
          (std::abs(cameraUbo->projectionMatrix[0]) > 1.0e-6f &&
           std::abs(cameraUbo->projectionMatrix[5]) > 1.0e-6f);
      if (hasDerivedProj) {
        currentCameraViewToClip =
            JOMLColumnMajorToSLRowMajor(cameraUbo->projectionMatrix);
      } else {
        sl::matrixFullInvert(currentCameraViewToClip, currentClipToCameraView);
      }

      const bool hasDerivedView =
          (cameraUbo->viewMatrix[0] * cameraUbo->viewMatrix[0] +
               cameraUbo->viewMatrix[1] * cameraUbo->viewMatrix[1] +
               cameraUbo->viewMatrix[2] * cameraUbo->viewMatrix[2] >
           1.0e-6f);
      if (hasDerivedView) {
        currentWorldToCameraView =
            JOMLColumnMajorToSLRowMajor(cameraUbo->viewMatrix);
      } else {
        sl::matrixFullInvert(currentWorldToCameraView,
                             currentCameraViewToWorld);
      }

      dlssJitterFrameIndex = cameraUbo->frameCount;
    } else {
      sl::matrixFullInvert(currentWorldToCameraView, currentCameraViewToWorld);
    }

    rrOptions.cameraViewToWorld = currentCameraViewToWorld;

    rrOptions.worldToCameraView = currentWorldToCameraView;

    float rrMatrixMaxError = 0.0f;

#if 0
        sl::float4x4 rrMatrixIdentityCheck{};


        sl::matrixMul(
            rrMatrixIdentityCheck,
            rrOptions.worldToCameraView,
            rrOptions.cameraViewToWorld
        );


        const float* rrIdentityValues =
            &rrMatrixIdentityCheck[0].x;


        for(uint32_t i = 0; i < 16; ++i)
        {
            const uint32_t row =
                i / 4;

            const uint32_t column =
                i % 4;


            const float expected =
                row == column
                    ? 1.0f
                    : 0.0f;


            rrMatrixMaxError =
                std::max(
                    rrMatrixMaxError,
                    std::abs(
                        rrIdentityValues[i] -
                        expected
                    )
                );
        }
#endif

    sl::Result rrSetOptionsResult = sl::Result::eErrorFeatureNotSupported;

    if (useSR && g_dlssReady && g_slDLSSSetOptions) {
      rrSetOptionsResult = g_slDLSSSetOptions(g_dlssViewport, srOptions);
    } else if (!useSR && g_dlssRRReady && g_slDLSSDSetOptions) {
      rrSetOptionsResult = g_slDLSSDSetOptions(g_dlssViewport, rrOptions);
    }

    static bool rr32SuccessPrinted = false;

    static bool rr32RealCameraPrinted = false;

    if (rrSetOptionsResult == sl::Result::eOk) {
      static int upscalerLoggedKey = -1;
      const int upscalerKey = (useSR ? 1 : 0) * 100 + g_rrMode.load();
      if (upscalerKey != upscalerLoggedKey) {
        upscalerLoggedKey = upscalerKey;
        std::stringstream ss;
        ss << "[UPSCALER] active=" << (useSR ? "SR" : "RR")
           << " upscalerMode=" << g_upscalerMode.load()
           << " rrMode=" << g_rrMode.load() << " srMode=" << g_srMode.load()
           << " setOptions=eOk"
           << " historyValid=" << g_cameraHistoryValid;
        RTLog(ss.str());
      }

      static bool rr52Printed = false;

      if (!rr52Printed) {
        fprintf(stderr, "[RR-5.2]"
                        " activeSetOptions=RR"
                        " SRSetOptions=disabled\n");

        fflush(stderr);

        rr52Printed = true;
      }
      const float rrCameraMagnitude = std::abs(currentCameraViewToWorld[3].x) +
                                      std::abs(currentCameraViewToWorld[3].y) +
                                      std::abs(currentCameraViewToWorld[3].z);

      if (!rr32RealCameraPrinted && rrCameraMagnitude > 0.001f) {
        fprintf(stderr,
                "[RR-3.2 REAL CAMERA]"
                " inverseError=%.9g"
                " cameraPos=(%.6f,%.6f,%.6f)\n",

                static_cast<double>(rrMatrixMaxError),

                static_cast<double>(currentCameraViewToWorld[3].x),

                static_cast<double>(currentCameraViewToWorld[3].y),

                static_cast<double>(currentCameraViewToWorld[3].z));

        fflush(stderr);

        rr32RealCameraPrinted = true;
      }
      if (!rr32SuccessPrinted) {
        fprintf(stderr,
                "[RR-3.2]"
                " SetOptions=0"
                " inverseError=%.9g"
                " cameraPos=(%.6f,%.6f,%.6f)"
                "\n",

                static_cast<double>(rrMatrixMaxError),

                static_cast<double>(currentCameraViewToWorld[3].x),

                static_cast<double>(currentCameraViewToWorld[3].y),

                static_cast<double>(currentCameraViewToWorld[3].z));

        fflush(stderr);

        rr32SuccessPrinted = true;
      }
    } else {
      fprintf(stderr,
              "[RR-3.2]"
              " SetOptions FAILED"
              " result=%d"
              " inverseError=%.9g"
              "\n",

              static_cast<int>(rrSetOptionsResult),

              static_cast<double>(rrMatrixMaxError));

      fflush(stderr);
    }

    if (rrMatrixMaxError > 1.0e-3f) {
      fprintf(stderr,
              "[RR-3.2]"
              " MATRIX VALIDATION FAILED"
              " inverseError=%.9g"
              "\n",

              static_cast<double>(rrMatrixMaxError));

      fflush(stderr);
    }

    float dlssJitterX = 0.0f;

    float dlssJitterY = 0.0f;

    if (g_cameraUboMapped) {
      const CameraUBO *cameraUbo =
          static_cast<const CameraUBO *>(g_cameraUboMapped);
      dlssJitterX = cameraUbo->cloudLightParams[0];
      dlssJitterY = cameraUbo->cloudLightParams[1];
    } else {
      GetDLSSFrameJitter(dlssJitterFrameIndex, dlssJitterX, dlssJitterY);
    }
    sl::Constants constants{};

    constants.cameraViewToClip = currentCameraViewToClip;

    constants.clipToCameraView = currentClipToCameraView;

    if (g_hasPrevCameraMatrices) {
      sl::float4x4 cameraViewToPrevCameraView{};

      sl::calcCameraToPrevCamera(cameraViewToPrevCameraView,
                                 currentCameraViewToWorld,
                                 g_prevCameraViewToWorld);

      sl::float4x4 clipToPrevCameraView{};

      sl::matrixMul(clipToPrevCameraView, currentClipToCameraView,
                    cameraViewToPrevCameraView);

      sl::matrixMul(constants.clipToPrevClip, clipToPrevCameraView,
                    g_prevCameraViewToClip);

      sl::matrixFullInvert(constants.prevClipToClip, constants.clipToPrevClip);
    } else {
      for (int i = 0; i < 4; i++) {
        constants.clipToPrevClip[i] =
            sl::float4(i == 0 ? 1.0f : 0.0f, i == 1 ? 1.0f : 0.0f,
                       i == 2 ? 1.0f : 0.0f, i == 3 ? 1.0f : 0.0f);

        constants.prevClipToClip[i] = constants.clipToPrevClip[i];
      }
    }

    constants.jitterOffset = sl::float2(-dlssJitterX, -dlssJitterY);
    constants.cameraPinholeOffset = sl::float2(0.0f, 0.0f);

    constants.cameraPos =
        sl::float3(currentCameraViewToWorld[3].x, currentCameraViewToWorld[3].y,
                   currentCameraViewToWorld[3].z);

    constants.cameraRight =
        sl::float3(currentCameraViewToWorld[0].x, currentCameraViewToWorld[0].y,
                   currentCameraViewToWorld[0].z);

    constants.cameraUp =
        sl::float3(currentCameraViewToWorld[1].x, currentCameraViewToWorld[1].y,
                   currentCameraViewToWorld[1].z);

    constants.cameraFwd = sl::float3(-currentCameraViewToWorld[2].x,
                                     -currentCameraViewToWorld[2].y,
                                     -currentCameraViewToWorld[2].z);

    if (g_cameraUboMapped) {
      const CameraUBO *cameraUbo =
          static_cast<const CameraUBO *>(g_cameraUboMapped);

      constants.cameraNear = cameraUbo->cameraNear;

      constants.cameraFar = cameraUbo->cameraFar;

      constants.cameraFOV = cameraUbo->cameraFov;
    }

    constants.cameraAspectRatio = g_rtOutputHeight != 0u
                                      ? static_cast<float>(g_rtOutputWidth) /
                                            static_cast<float>(g_rtOutputHeight)
                                      : static_cast<float>(outputWidth) /
                                            static_cast<float>(outputHeight);

    {
      const uint32_t mvMode = g_mvScaleMode.load();
      const bool haveSize = g_motionWidth > 0u && g_motionHeight > 0u;
      const float invW =
          haveSize ? 1.0f / static_cast<float>(g_motionWidth) : 1.0f;
      const float invH =
          haveSize ? 1.0f / static_cast<float>(g_motionHeight) : 1.0f;

      constants.mvecScale = (mvMode == 2u)
                                ? sl::float2(invW, -invH)
                                : ((mvMode == 3u) ? sl::float2(invW, invH)
                                                  : sl::float2(1.0f, 1.0f));
    }

    constants.depthInverted = sl::Boolean::eTrue;

    const bool mvOutputEnabled = g_motionVectorsEnabled.load() != 0u;

    constants.cameraMotionIncluded =
        mvOutputEnabled ? sl::Boolean::eTrue : sl::Boolean::eFalse;

    constants.motionVectors3D = sl::Boolean::eFalse;

    constants.motionVectorsJittered = sl::Boolean::eFalse;

    constants.motionVectorsDilated = sl::Boolean::eFalse;

    static uint64_t lastResetEpoch = 0u;
    static uint32_t lastResetOutputWidth = 0u;
    static uint32_t lastResetOutputHeight = 0u;
    static uint32_t lastResetRenderWidth = 0u;
    static uint32_t lastResetRenderHeight = 0u;
    static int lastResetUpscalerMode = -1;
    static int lastResetDenoiserMode = -1;
    static int lastResetFeatureMode = -1;
    static int lastResetCustomUpscalePct = -1;
    static int lastResetMvOutput = -1;

    const uint64_t curSlEpochForReset =
        g_slSessionEpoch.load(std::memory_order_relaxed);
    if (lastResetEpoch != curSlEpochForReset) {
      lastResetEpoch = curSlEpochForReset;
      lastResetOutputWidth = 0u;
      lastResetOutputHeight = 0u;
      lastResetRenderWidth = 0u;
      lastResetRenderHeight = 0u;
      lastResetUpscalerMode = -1;
      lastResetDenoiserMode = -1;
      lastResetFeatureMode = -1;
      lastResetCustomUpscalePct = -1;
      lastResetMvOutput = -1;
    }

    const int resetUpscalerMode = g_upscalerMode.load();
    const int resetDenoiserMode = g_denoiserMode.load();
    const int resetFeatureMode =
        static_cast<int>(useSR ? srOptions.mode : rrOptions.mode);
    const int resetMvOutput = mvOutputEnabled ? 1 : 0;

    const bool resetByShapeChange =
        lastResetOutputWidth != outputWidth ||
        lastResetOutputHeight != outputHeight ||
        lastResetRenderWidth != renderWidth ||
        lastResetRenderHeight != renderHeight ||
        lastResetUpscalerMode != resetUpscalerMode ||
        lastResetDenoiserMode != resetDenoiserMode ||
        lastResetFeatureMode != resetFeatureMode ||
        lastResetCustomUpscalePct != customUpscalePct ||
        lastResetMvOutput != resetMvOutput;

    lastResetOutputWidth = outputWidth;
    lastResetOutputHeight = outputHeight;
    lastResetRenderWidth = renderWidth;
    lastResetRenderHeight = renderHeight;
    lastResetUpscalerMode = resetUpscalerMode;
    lastResetDenoiserMode = resetDenoiserMode;
    lastResetFeatureMode = resetFeatureMode;
    lastResetCustomUpscalePct = customUpscalePct;
    lastResetMvOutput = resetMvOutput;

    if (resetByShapeChange) {
      g_fgForceOffFrames.store(2u);
    }

    static int lastResetLodActive = -1;
    const int resetLodActive = orionBuiltinLodActive() ? 1 : 0;
    const bool resetByLodToggle =
        (lastResetLodActive != -1 && lastResetLodActive != resetLodActive);
    lastResetLodActive = resetLodActive;

    const bool sparseRateChanged =
        g_sparseRateHistoryReset.exchange(false, std::memory_order_relaxed);

    constants.reset = (!g_hasPrevCameraMatrices || resetByShapeChange ||
                       sparseRateChanged || resetByLodToggle)
                          ? sl::Boolean::eTrue
                          : sl::Boolean::eFalse;

    sl::Result constantsResult =
        g_slSetConstants(constants, *frameToken, g_dlssViewport);

    if (constantsResult != sl::Result::eOk) {
      fprintf(stderr, "[RR-3.4] SetConstants FAILED result=%d\n",
              static_cast<int>(constantsResult));

      fflush(stderr);

      {
        logFrameSkip("ret@53145", "auto");
        return;
      }
    }

    const bool rr34SizeMatch = g_dlssDepthWidth == g_rtOutputWidth &&
                               g_dlssDepthHeight == g_rtOutputHeight &&
                               g_motionWidth == g_rtOutputWidth &&
                               g_motionHeight == g_rtOutputHeight;

    static bool rr34Printed = false;

    if (!rr34Printed) {
      fprintf(stderr,
              "[RR-3.4]"
              " Constants=0"
              " depth=%ux%u"
              " motion=%ux%u"
              " input=%ux%u"
              " sizeMatch=%d"
              " reversedZ=1"
              " cameraMotionIncluded=1"
              " mvec3D=0"
              " jitteredMV=0"
              " dilatedMV=0"
              " jitter=(%.6f,%.6f)"
              " near=%.6f"
              " far=%.6f"
              " fov=%.6f\n",

              g_dlssDepthWidth, g_dlssDepthHeight,

              g_motionWidth, g_motionHeight,

              g_rtOutputWidth, g_rtOutputHeight,

              rr34SizeMatch ? 1 : 0,

              static_cast<double>(constants.jitterOffset.x),

              static_cast<double>(constants.jitterOffset.y),

              static_cast<double>(constants.cameraNear),

              static_cast<double>(constants.cameraFar),

              static_cast<double>(constants.cameraFOV));

      fflush(stderr);

      rr34Printed = true;
    }
    sl::Resource dlssInput(sl::ResourceType::eTex2d, (void *)g_rtOutputImage,
                           (void *)g_rtOutputMemory, (void *)g_rtOutputView,
                           VK_IMAGE_LAYOUT_GENERAL);

    dlssInput.width = g_rtOutputWidth;

    dlssInput.height = g_rtOutputHeight;

    dlssInput.nativeFormat =
        static_cast<uint32_t>(VK_FORMAT_R16G16B16A16_SFLOAT);

    dlssInput.mipLevels = 1;
    dlssInput.arrayLayers = 1;
    dlssInput.flags = 0;

    dlssInput.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    sl::Resource dlssOutput(sl::ResourceType::eTex2d, (void *)g_dlssOutputImage,
                            (void *)g_dlssOutputMemory,
                            (void *)g_dlssOutputView, VK_IMAGE_LAYOUT_GENERAL);

    dlssOutput.width = g_dlssOutputWidth;

    dlssOutput.height = g_dlssOutputHeight;

    dlssOutput.nativeFormat =
        static_cast<uint32_t>(VK_FORMAT_R16G16B16A16_SFLOAT);

    dlssOutput.mipLevels = 1;
    dlssOutput.arrayLayers = 1;
    dlssOutput.flags = 0;

    dlssOutput.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    const bool usePsrGuides = !useSR && recordRRGuideRelax(cmd);
    sl::Resource dlssDepth(sl::ResourceType::eTex2d,
        (void *)(usePsrGuides ? g_rrPsrDepthImage : g_dlssDepthImage),
        (void *)(usePsrGuides ? g_rrPsrDepthMemory : g_dlssDepthMemory),
        (void *)(usePsrGuides ? g_rrPsrDepthView : g_dlssDepthView),
        VK_IMAGE_LAYOUT_GENERAL);

    dlssDepth.width = g_dlssDepthWidth;

    dlssDepth.height = g_dlssDepthHeight;

    dlssDepth.nativeFormat = static_cast<uint32_t>(VK_FORMAT_R32_SFLOAT);

    dlssDepth.mipLevels = 1;
    dlssDepth.arrayLayers = 1;
    dlssDepth.flags = 0;

    dlssDepth.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    sl::Resource dlssMotion(sl::ResourceType::eTex2d,
        (void *)(usePsrGuides ? g_rrPsrMotionImage : g_motionImage),
        (void *)(usePsrGuides ? g_rrPsrMotionMemory : g_motionMemory),
        (void *)(usePsrGuides ? g_rrPsrMotionView : g_motionView),
        VK_IMAGE_LAYOUT_GENERAL);

    dlssMotion.width = g_motionWidth;

    dlssMotion.height = g_motionHeight;

    dlssMotion.nativeFormat = static_cast<uint32_t>(VK_FORMAT_R16G16_SFLOAT);

    dlssMotion.mipLevels = 1;
    dlssMotion.arrayLayers = 1;
    dlssMotion.flags = 0;

    dlssMotion.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    sl::Resource rrDiffuseAlbedo(
        sl::ResourceType::eTex2d, (void *)g_rrDiffuseAlbedoImage,
        (void *)g_rrDiffuseAlbedoMemory, (void *)g_rrDiffuseAlbedoView,
        VK_IMAGE_LAYOUT_GENERAL);

    rrDiffuseAlbedo.width = g_rrGBufferWidth;

    rrDiffuseAlbedo.height = g_rrGBufferHeight;

    rrDiffuseAlbedo.nativeFormat =
        static_cast<uint32_t>(VK_FORMAT_R16G16B16A16_SFLOAT);

    rrDiffuseAlbedo.mipLevels = 1;
    rrDiffuseAlbedo.arrayLayers = 1;
    rrDiffuseAlbedo.flags = 0;

    rrDiffuseAlbedo.usage =
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    sl::Resource rrSpecularAlbedo(
        sl::ResourceType::eTex2d, (void *)g_rrSpecularAlbedoImage,
        (void *)g_rrSpecularAlbedoMemory, (void *)g_rrSpecularAlbedoView,
        VK_IMAGE_LAYOUT_GENERAL);

    rrSpecularAlbedo.width = g_rrGBufferWidth;

    rrSpecularAlbedo.height = g_rrGBufferHeight;

    rrSpecularAlbedo.nativeFormat =
        static_cast<uint32_t>(VK_FORMAT_R16G16B16A16_SFLOAT);

    rrSpecularAlbedo.mipLevels = 1;
    rrSpecularAlbedo.arrayLayers = 1;
    rrSpecularAlbedo.flags = 0;

    rrSpecularAlbedo.usage =
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    sl::Resource rrNormalRoughness(
        sl::ResourceType::eTex2d, (void *)g_rrNormalRoughnessImage,
        (void *)g_rrNormalRoughnessMemory, (void *)g_rrNormalRoughnessView,
        VK_IMAGE_LAYOUT_GENERAL);

    rrNormalRoughness.width = g_rrGBufferWidth;

    rrNormalRoughness.height = g_rrGBufferHeight;

    rrNormalRoughness.nativeFormat =
        static_cast<uint32_t>(VK_FORMAT_R16G16B16A16_SFLOAT);

    rrNormalRoughness.mipLevels = 1;
    rrNormalRoughness.arrayLayers = 1;
    rrNormalRoughness.flags = 0;

    rrNormalRoughness.usage =
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    sl::Resource rrSpecularHitDistance(
        sl::ResourceType::eTex2d, (void *)g_rrSpecularHitDistanceImage,
        (void *)g_rrSpecularHitDistanceMemory,
        (void *)g_rrSpecularHitDistanceView, VK_IMAGE_LAYOUT_GENERAL);

    rrSpecularHitDistance.width = g_rrGBufferWidth;

    rrSpecularHitDistance.height = g_rrGBufferHeight;

    rrSpecularHitDistance.nativeFormat =
        static_cast<uint32_t>(VK_FORMAT_R32_SFLOAT);

    rrSpecularHitDistance.mipLevels = 1;
    rrSpecularHitDistance.arrayLayers = 1;
    rrSpecularHitDistance.flags = 0;

    rrSpecularHitDistance.usage =
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    sl::Resource rrTransparencyHint(
        sl::ResourceType::eTex2d, (void *)g_rrTransparencyHintImage,
        (void *)g_rrTransparencyHintMemory, (void *)g_rrTransparencyHintView,
        VK_IMAGE_LAYOUT_GENERAL);

    rrTransparencyHint.width = g_rrGBufferWidth;

    rrTransparencyHint.height = g_rrGBufferHeight;

    rrTransparencyHint.nativeFormat = static_cast<uint32_t>(VK_FORMAT_R8_UNORM);

    rrTransparencyHint.mipLevels = 1;
    rrTransparencyHint.arrayLayers = 1;
    rrTransparencyHint.flags = 0;

    rrTransparencyHint.usage =
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    {
      static VkImageView rrHintBoundView = VK_NULL_HANDLE;
      if (rrHintBoundView != g_rrTransparencyHintView) {
        updateRRTransparencyHintRayDescriptor();
        rrHintBoundView = g_rrTransparencyHintView;
      }
    }

    if (g_dlssExposureImage != VK_NULL_HANDLE &&
        g_dlssExposureLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
      VkImageMemoryBarrier expInit{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      expInit.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      expInit.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      expInit.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      expInit.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      expInit.image = g_dlssExposureImage;
      expInit.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      expInit.subresourceRange.levelCount = 1u;
      expInit.subresourceRange.layerCount = 1u;
      expInit.srcAccessMask = 0u;
      expInit.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u,
                           nullptr, 1u, &expInit);

      VkClearColorValue clearOne{};
      clearOne.float32[0] = 1.0f;
      VkImageSubresourceRange clearRange{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u,
                                         1u};
      vkCmdClearColorImage(cmd, g_dlssExposureImage,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearOne, 1u,
                           &clearRange);

      expInit.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      expInit.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      expInit.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      expInit.dstAccessMask =
          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                           nullptr, 0u, nullptr, 1u, &expInit);

      g_dlssExposureLayout = VK_IMAGE_LAYOUT_GENERAL;
    }

    sl::Resource dlssExposure(
        sl::ResourceType::eTex2d, (void *)g_dlssExposureImage,
        (void *)g_dlssExposureMemory, (void *)g_dlssExposureView,
        VK_IMAGE_LAYOUT_GENERAL);
    dlssExposure.width = 1u;
    dlssExposure.height = 1u;
    dlssExposure.nativeFormat = static_cast<uint32_t>(VK_FORMAT_R32_SFLOAT);
    dlssExposure.mipLevels = 1;
    dlssExposure.arrayLayers = 1;
    dlssExposure.flags = 0;
    dlssExposure.usage =
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    sl::Extent exposureExtent{};
    exposureExtent.left = 0;
    exposureExtent.top = 0;
    exposureExtent.width = 1u;
    exposureExtent.height = 1u;

    sl::ResourceTag dlssExposureTag(&dlssExposure, sl::kBufferTypeExposure,
                                    sl::eValidUntilEvaluate, &exposureExtent);

    sl::Resource rrSpecularMotion(
        sl::ResourceType::eTex2d, (void *)g_rrSpecularMotionImage,
        (void *)g_rrSpecularMotionMemory, (void *)g_rrSpecularMotionView,
        VK_IMAGE_LAYOUT_GENERAL);
    rrSpecularMotion.width = g_rrGBufferWidth;
    rrSpecularMotion.height = g_rrGBufferHeight;
    rrSpecularMotion.nativeFormat =
        static_cast<uint32_t>(VK_FORMAT_R16G16_SFLOAT);
    rrSpecularMotion.mipLevels = 1;
    rrSpecularMotion.arrayLayers = 1;
    rrSpecularMotion.flags = 0;
    rrSpecularMotion.usage =
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    sl::Extent inputExtent{};

    inputExtent.left = 0;
    inputExtent.top = 0;

    inputExtent.width = g_rtOutputWidth;

    inputExtent.height = g_rtOutputHeight;

    sl::ResourceTag rrSpecularMotionTag(&rrSpecularMotion,
                                        sl::kBufferTypeSpecularMotionVectors,
                                        sl::eValidUntilEvaluate, &inputExtent);

    sl::ResourceTag motionTag(&dlssMotion, sl::kBufferTypeMotionVectors,
                              sl::eValidUntilEvaluate, &inputExtent);

    sl::ResourceTag depthTag(&dlssDepth, sl::kBufferTypeDepth,
                             sl::eValidUntilEvaluate, &inputExtent);

    sl::ResourceTag rrDiffuseAlbedoTag(&rrDiffuseAlbedo, sl::kBufferTypeAlbedo,
                                       sl::eValidUntilEvaluate, &inputExtent);

    sl::ResourceTag rrSpecularAlbedoTag(&rrSpecularAlbedo,
                                        sl::kBufferTypeSpecularAlbedo,
                                        sl::eValidUntilEvaluate, &inputExtent);

    sl::ResourceTag rrNormalRoughnessTag(&rrNormalRoughness,
                                         sl::kBufferTypeNormalRoughness,
                                         sl::eValidUntilEvaluate, &inputExtent);

    sl::ResourceTag rrSpecularHitDistanceTag(
        &rrSpecularHitDistance, sl::kBufferTypeSpecularHitDistance,
        sl::eValidUntilEvaluate, &inputExtent);

    sl::ResourceTag rrTransparencyHintTag(
        &rrTransparencyHint, sl::kBufferTypeTransparencyHint,
        sl::eValidUntilEvaluate, &inputExtent);

    static bool rr33Printed = false;

    if (!rr33Printed) {
      const bool rrGuideSizesValid = g_rrGBufferWidth == g_rtOutputWidth &&
                                     g_rrGBufferHeight == g_rtOutputHeight;

      fprintf(stderr,
              "[RR-3.3]"
              " guides=%ux%u"
              " input=%ux%u"
              " sizeMatch=%d"
              " tags=Albedo,SpecAlbedo,NormalRoughness,SpecHitDistance\n",

              g_rrGBufferWidth, g_rrGBufferHeight,

              g_rtOutputWidth, g_rtOutputHeight,

              rrGuideSizesValid ? 1 : 0);

      fflush(stderr);

      rr33Printed = true;
    }

    sl::Extent outputExtent{};

    outputExtent.left = 0;
    outputExtent.top = 0;

    outputExtent.width = g_dlssOutputWidth;

    outputExtent.height = g_dlssOutputHeight;

    sl::ResourceTag inputTag(&dlssInput, sl::kBufferTypeScalingInputColor,
                             sl::eValidUntilEvaluate, &inputExtent);

    sl::ResourceTag outputTag(&dlssOutput, sl::kBufferTypeScalingOutputColor,
                              sl::eValidUntilEvaluate, &outputExtent);

    const sl::BaseStructure *inputs[12]{};
    uint32_t inputCount = 0u;
    inputs[inputCount++] = &inputTag;
    inputs[inputCount++] = &outputTag;
    inputs[inputCount++] = &depthTag;
    inputs[inputCount++] = &motionTag;
    if (useSR) {
      inputs[inputCount++] = &g_dlssViewport;
      if (g_dlssExposureImage != VK_NULL_HANDLE &&
          g_dlssExposureLayout == VK_IMAGE_LAYOUT_GENERAL) {
        inputs[inputCount++] = &dlssExposureTag;
      }
    } else {
      inputs[inputCount++] = &rrDiffuseAlbedoTag;
      inputs[inputCount++] = &rrSpecularAlbedoTag;
      inputs[inputCount++] = &rrNormalRoughnessTag;
      const bool hasSpecularMotion =
          g_rrSpecularMotionImage != VK_NULL_HANDLE &&
          g_rrSpecularMotionLayout == VK_IMAGE_LAYOUT_GENERAL;
      if (!hasSpecularMotion) {
        inputs[inputCount++] = &rrSpecularHitDistanceTag;
      }
      inputs[inputCount++] = &g_dlssViewport;
      if (rrTransparencyHintEnabled()) {
        inputs[inputCount++] = &rrTransparencyHintTag;
      }
      if (g_dlssExposureImage != VK_NULL_HANDLE &&
          g_dlssExposureLayout == VK_IMAGE_LAYOUT_GENERAL) {
        inputs[inputCount++] = &dlssExposureTag;
      }
      if (hasSpecularMotion) {
        inputs[inputCount++] = &rrSpecularMotionTag;
      }
    }

    sl::CommandBuffer *slCmd = reinterpret_cast<sl::CommandBuffer *>(cmd);

    if (((!useSR && !g_dlssRRReady) || (useSR && !g_dlssReady)) ||
        !g_slEvaluateFeature || rrSetOptionsResult != sl::Result::eOk) {
      static bool hasLoggedRRSkip = false;
      static int lastRRSkipReady = -1;
      static int lastRRSkipEvaluate = -1;
      static int lastRRSkipSetOptions = std::numeric_limits<int>::min();
      const int ready = g_dlssRRReady ? 1 : 0;
      const int evaluate = g_slEvaluateFeature ? 1 : 0;
      const int setOptions = static_cast<int>(rrSetOptionsResult);
      if (!hasLoggedRRSkip || ready != lastRRSkipReady ||
          evaluate != lastRRSkipEvaluate ||
          setOptions != lastRRSkipSetOptions) {
        fprintf(stderr, "[DLSS-4.1] SKIP ready=%d evaluate=%d setOptions=%d\n",
                ready, evaluate, setOptions);
        hasLoggedRRSkip = true;
        lastRRSkipReady = ready;
        lastRRSkipEvaluate = evaluate;
        lastRRSkipSetOptions = setOptions;
      }

      {
        logFrameSkip("ret@53694", "auto");
        return;
      }
    }


    sl::Result dlssResult = sl::Result::eOk;
    {
      ScopedVkDebugLabel dlssLabel(cmd, useSR ? "DLSS-SR" : "DLSS-RR");
      dlssResult =
          g_slEvaluateFeature(useSR ? sl::kFeatureDLSS : sl::kFeatureDLSS_RR,
                              *frameToken, inputs, inputCount, slCmd);
    }

    static bool hasLoggedRREvaluateResult = false;
    static sl::Result lastRREvaluateResult =
        sl::Result::eErrorFeatureNotSupported;
    if (!hasLoggedRREvaluateResult || dlssResult != lastRREvaluateResult) {
      RTLog("[DLSS-4.1] Evaluate result=" +
            std::to_string(static_cast<int>(dlssResult)) +
            " render=" + std::to_string(g_rtOutputWidth) + "x" +
            std::to_string(g_rtOutputHeight) +
            " output=" + std::to_string(g_dlssOutputWidth) + "x" +
            std::to_string(g_dlssOutputHeight));
      hasLoggedRREvaluateResult = true;
      lastRREvaluateResult = dlssResult;
    }

    if (g_rayTracingPipeline != VK_NULL_HANDLE) {
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                        g_rayTracingPipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR,
                              g_rayTracingPipelineLayout, 0, 1,
                              &g_rayTracingDescriptorSet, 0, nullptr);
    }

    static bool rr42RestorePrinted = false;

    if (!rr42RestorePrinted) {
      fprintf(stderr, "[RR-4.2]"
                      " Vulkan state restored"
                      " pipeline=RT"
                      " descriptors=1\n");

      fflush(stderr);

      rr42RestorePrinted = true;
    }

    const bool outOfVram = dlssResult == sl::Result::eWarnOutOfVRAM;
    const bool dlssEvaluated = (dlssResult == sl::Result::eOk || outOfVram);

    if (dlssResult != sl::Result::eOk) {
      static bool oomWarnPrinted = false;

      if (outOfVram) {
        if (!oomWarnPrinted) {
          oomWarnPrinted = true;

          fprintf(stderr,
                  "[DLSS] VRAM tight (eWarnOutOfVRAM): evaluation completed, "
                  "preserving temporal history\n");

          fflush(stderr);
        }
      } else {
        fprintf(stderr, "[DLSS] Evaluate FAILED result=%d (0x%X)\n",
                static_cast<int>(dlssResult),
                static_cast<unsigned int>(dlssResult));

        logFrameSkip("dlssEvaluateFailed",
                     std::to_string(static_cast<int>(dlssResult)));

        return;
      }
    }

    if (dlssEvaluated) {
      g_slOutputFreshThisFrame.store(true, std::memory_order_relaxed);
      g_prevCameraViewToWorld = currentCameraViewToWorld;
      g_prevCameraViewToClip = currentCameraViewToClip;
      g_hasPrevCameraMatrices = true;
    } else {
      g_slOutputFreshThisFrame.store(false, std::memory_order_relaxed);
      g_hasPrevCameraMatrices = false;
    }

    denoiserOutputFresh = dlssEvaluated;
    denoiserDispatched = true;
    rtCheckpoint(cmd, "frame:post-rr");
  }

  if (denoiserDispatched) {
    // 2026-11-16：远带云在降噪器（DLSS-RR / OIDN v3 / Raw）之后按显示分辨率合成。
    recordCloudFarBandComposite(cmd);
    if (denoiserOutputFresh) recordEndNativeSky(cmd);

    rtCheckpoint(cmd, "frame:cloud-farband");

    writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_DLSS);

    perfL10CpuPhaseAdvance(PERF_L10_CPU_P_POST);

    if (g_dlssOutputLayout != VK_IMAGE_LAYOUT_GENERAL) {
      logFrameSkip("dlssOutputLayout",
                   std::string("layout=") +
                       std::to_string(static_cast<int>(g_dlssOutputLayout)));

      return;
    }

    // HDR10 呈现：HDR 交换链可用即启用。SDR / HDR 共用 g_displayPostPipeline，
    // 由 push.outputEncoding 选择末端编码（0 gamma / 1 PQ Rec.2020）。
    const bool hdrPresentation = hdrOutputActive();

    if (g_displayPostPipeline == VK_NULL_HANDLE ||

        g_displayPostPipelineLayout == VK_NULL_HANDLE ||

        g_displayPostDescriptorSet == VK_NULL_HANDLE) {
      fprintf(stderr, "[POST] display post unavailable\n");

      logFrameSkip(
          "displayPostUnavailable",
          std::string("hdr=") + (hdrPresentation ? "1" : "0") +
              " pipeDefined=" +
              ((g_displayPostPipeline != VK_NULL_HANDLE) ? "1" : "0") +
              " layoutDefined=" +
              ((g_displayPostPipelineLayout != VK_NULL_HANDLE) ? "1" : "0") +
              " descDefined=" +
              ((g_displayPostDescriptorSet != VK_NULL_HANDLE) ? "1" : "0"));

      return;
    }

    if (hdrPresentation != g_hdrPresentationWasActive) {
      // 2026-11-28 步骤0：同步落 rt_debug.log（stderr 只进控制台）。
      char hdrPresentLog[128] = {};

      std::snprintf(hdrPresentLog, sizeof(hdrPresentLog),
                    "[RR-6.6] presentation=%s"
                    " requested=%d surfaceHDR10=%d",

                    hdrPresentation ? "HDR10/PQ" : "SDR/gamma2.2",

                    g_hdrRequested.load() ? 1 : 0,
                    g_hdrSurfaceSupported.load() ? 1 : 0);

      fprintf(stderr, "%s\n", hdrPresentLog);

      fflush(stderr);

      RTLogFlushed(hdrPresentLog);

      g_hdrPresentationWasActive = hdrPresentation;
    }

    VkImageMemoryBarrier rrToSDRPost{};

    rrToSDRPost.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;

    rrToSDRPost.oldLayout = VK_IMAGE_LAYOUT_GENERAL;

    rrToSDRPost.newLayout = VK_IMAGE_LAYOUT_GENERAL;

    rrToSDRPost.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

    rrToSDRPost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

    rrToSDRPost.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;

    rrToSDRPost.dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

    rrToSDRPost.image = g_dlssOutputImage;

    rrToSDRPost.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

    rrToSDRPost.subresourceRange.baseMipLevel = 0;
    rrToSDRPost.subresourceRange.levelCount = 1;

    rrToSDRPost.subresourceRange.baseArrayLayer = 0;
    rrToSDRPost.subresourceRange.layerCount = 1;

    VkImageMemoryBarrier rrStableToPost{};

    rrStableToPost.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    rrStableToPost.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    rrStableToPost.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    rrStableToPost.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    rrStableToPost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    rrStableToPost.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    rrStableToPost.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    rrStableToPost.image = g_rrStableRadianceImage;
    rrStableToPost.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    rrStableToPost.subresourceRange.baseMipLevel = 0;
    rrStableToPost.subresourceRange.levelCount = 1;
    rrStableToPost.subresourceRange.baseArrayLayer = 0;
    rrStableToPost.subresourceRange.layerCount = 1;

    // 2026-11-15：测光 v2 直方图要读反投影深度（天空判定）与云 resolve（区分云/
    // 天空）。两者在 slEvaluate 期间也会被 SL 读写，这里显式再做一次
    // ALL_COMMANDS → COMPUTE 的可见性转换。
    VkImageMemoryBarrier rrDepthToAe{};
    rrDepthToAe.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    rrDepthToAe.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    rrDepthToAe.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    rrDepthToAe.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    rrDepthToAe.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    rrDepthToAe.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    rrDepthToAe.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    rrDepthToAe.image = g_dlssDepthImage;
    rrDepthToAe.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    rrDepthToAe.subresourceRange.baseMipLevel = 0;
    rrDepthToAe.subresourceRange.levelCount = 1;
    rrDepthToAe.subresourceRange.baseArrayLayer = 0;
    rrDepthToAe.subresourceRange.layerCount = 1;

    const bool aeActive = g_aeHistogramPipeline != VK_NULL_HANDLE &&
                          g_aeAdaptPipeline != VK_NULL_HANDLE &&
                          g_aeHistogramSet != VK_NULL_HANDLE &&
                          g_aeAdaptSet != VK_NULL_HANDLE &&
                          g_aeHistogramBuffer != VK_NULL_HANDLE &&
                          g_aeStateBuffer != VK_NULL_HANDLE;

    const bool aeEnabledNow = g_aeEnabled.load();
    static constexpr bool kAE_SKIP_ADAPT_WHEN_OFF = true;
    static bool s_aeOffNeutralized = false;
    static bool s_aeOffLastHdr = false;
    static VkBuffer s_aeOffLastBuf = VK_NULL_HANDLE;
    const bool aeSkipSteadyOff =
        kAE_SKIP_ADAPT_WHEN_OFF && !aeEnabledNow && s_aeOffNeutralized &&
        (s_aeOffLastHdr == hdrPresentation) &&
        (s_aeOffLastBuf == g_aeStateBuffer);
    // 2026-12-11 Perf Round 3 #3: 稳态开启下隔帧更新 AE（偶数帧执行 Adapt + Histogram），
    // g_aeLastTick 自动按 2 帧 dtSec 积分保持完全一致的适应速度，直接减半 AE GPU 耗时与 3 道屏障。
    static bool s_aePrevEnabled = false;
    static bool s_aePrevHdr = false;
    const bool aeSkipAlternateFrame =
        aeEnabledNow && g_aeHasLastTick && s_aePrevEnabled &&
        (s_aePrevHdr == hdrPresentation) &&
        ((g_perfL10FrameSerial & 1u) != 0u);
    s_aePrevEnabled = aeEnabledNow;
    s_aePrevHdr = hdrPresentation;
    const bool aeWillRunThisFrame =
        aeActive && !aeSkipSteadyOff && !aeSkipAlternateFrame;

    VkImageMemoryBarrier rrCloudResolvedToAe = rrDepthToAe;
    rrCloudResolvedToAe.image = currentCloudResolvedImage();

    VkImageMemoryBarrier preDisplayBarriers[4];

    uint32_t preDisplayBarrierCount = 0u;

    preDisplayBarriers[preDisplayBarrierCount++] = rrToSDRPost;

    if (g_rrStableRadianceImage != VK_NULL_HANDLE) {
      preDisplayBarriers[preDisplayBarrierCount++] = rrStableToPost;
    }

    if (g_dlssDepthImage != VK_NULL_HANDLE) {
      preDisplayBarriers[preDisplayBarrierCount++] = rrDepthToAe;
    }

    // 2026-12-17: Only synchronize cloud resolved image for AE on frames where AE actually runs.
    if (aeWillRunThisFrame && g_volumetricCloudResolvedImage != VK_NULL_HANDLE) {
      preDisplayBarriers[preDisplayBarrierCount++] = rrCloudResolvedToAe;
    }

    vkCmdPipelineBarrier(cmd,

                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,

                         0,

                         0, nullptr,

                         0, nullptr,

                         preDisplayBarrierCount, preDisplayBarriers);

    {
      ScopedVkDebugLabel aeLabel(cmd, "AutoExposure");
      if (aeWillRunThisFrame) {
        // 深度/云 resolve 的视图可能在本帧刚重建（窗口缩放、云资源重建），
        // 这里只在句柄变化时重写描述符。
        updateAeHistogramMeteringBindings();

        const std::chrono::steady_clock::time_point aeNow =
            std::chrono::steady_clock::now();

        float aeDtSec = 0.0f;

        if (g_aeHasLastTick) {
          aeDtSec = std::chrono::duration_cast<std::chrono::duration<float>>(
                        aeNow - g_aeLastTick)
                        .count();
        }

        g_aeLastTick = aeNow;

        g_aeHasLastTick = true;

        aeDtSec = aeDtSec < 0.0f ? 0.0f : (aeDtSec > 0.1f ? 0.1f : aeDtSec);

        VkBufferMemoryBarrier aePrevious[2]{};

        for (int i = 0; i < 2; ++i) {
          aePrevious[i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;

          aePrevious[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;

          aePrevious[i].dstAccessMask =
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

          aePrevious[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

          aePrevious[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

          aePrevious[i].offset = 0;

          aePrevious[i].size = VK_WHOLE_SIZE;
        }

        aePrevious[0].buffer = g_aeHistogramBuffer;

        aePrevious[1].buffer = g_aeStateBuffer;

        vkCmdPipelineBarrier(cmd,

                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,

                             0,

                             0, nullptr,

                             2, aePrevious,

                             0, nullptr);

        AePushConstants aePush{};

        aePush.dtSec = aeDtSec;

        // AE 的闭环保留纯测光目标；用户曝光补偿由 shader 在自动结果之后原值相加
        // （不乘 exposureStrength），否则 +1 EV 补偿在 strength=0.3 时只剩 +0.3
        // EV。
        aePush.keyEV =
            AE_DEFAULT_KEY_EV +
            // 2026-11-28：tonemap 显示锚点。AE 的 key 是按 Uchimura
            // 中灰标定的， 切到 ACES2 等曲线后同一条 key 会差一档以上（ACES2
            // 需要 +0.76 EV 才对等）， 之前是靠 autoExposureCompensation=2.0
            // 在出厂默认里手搓，结果多出 1.24 EV 把地表推爆。详见
            // State.cpp::tonemapDisplayAnchorEV。
            tonemapDisplayAnchorEV(g_postTonemapMode.load());

        aePush.minEV = g_aeMinEV;

        // 2026-12-11：主世界昼夜统一平滑收紧 maxEV（DYNAMIC 与默认天空同口径，取消旧 4.2/3.2 暴拉）。
        // 日落（sunEl=+0.04）到黑夜（sunEl=-0.14）之间把 maxEV 从 g_aeMaxEV(2.0) 平滑压低到 1.15，
        // 避免夜晚与暗部被 AE 拉成阴天白天；白天室外 targetEV≈-0.2 完全不受影响。
        aePush.maxEV = g_aeMaxEV;
        const bool aeOverworld =
            std::fabs(g_cameraUboHost.weatherParams[2] - 1.0f) < 0.25f;
        if (aeOverworld) {
          const float phaseFrac =
              g_cameraUboHost.historyParamsPadding1 -
              std::floor(g_cameraUboHost.historyParamsPadding1);
          const float sunEl =
              solarLatitudeCos() * std::sin(phaseFrac * 6.28318530718f);
          const float tNight = std::clamp(
              (0.04f - sunEl) / (0.04f - (-0.14f)), 0.0f, 1.0f);
          const float nightBlend = tNight * tNight * (3.0f - 2.0f * tNight);
          const float nightMaxEV = std::min(g_aeMaxEV, 1.15f);
          aePush.maxEV =
              g_aeMaxEV * (1.0f - nightBlend) + nightMaxEV * nightBlend;
        }

        aePush.adaptUpRate = g_aeAdaptUpRate;

        aePush.adaptDownRate = g_aeAdaptDownRate;

        aePush.trimLow = g_aeTrimLow;

        aePush.trimHigh = g_aeTrimHigh;

        // 2026-11-15：必须与 rr_ae_histogram.comp 的 logMin/logMax 一致，
        // 否则直方图 bin 索引与这里的 binCenter 换算会错位（EV 直接算错）。
        aePush.logMin = AE_LOG2_MIN;

        aePush.logMax = AE_LOG2_MAX;

        aePush.transitionDistance = g_aeTransitionEv;

        aePush.enabled = g_aeEnabled.load() ? 1 : 0;

        aePush.exposureStrength = g_postExposureStrength.load();

        // 复用旧的 manualEV push 槽承载「用户曝光补偿」：不改变 60 B push
        // 布局。 精细分级页的「手动曝光」仍只走
        // PostDisplayUbo.exposureParams.x。
        aePush.manualEV = g_aeCompensationEV.load();

        aePush.displayWhiteScale =
            hdrOutputActive() ? AE_HDR_CLOUD_WHITE_SCALE : 1.0f;

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_aeAdaptPipeline);

        vkCmdBindDescriptorSets(cmd,

                                VK_PIPELINE_BIND_POINT_COMPUTE,

                                g_aeAdaptLayout,

                                0, 1, &g_aeAdaptSet,

                                0, nullptr);

        vkCmdPushConstants(cmd,

                           g_aeAdaptLayout,

                           VK_SHADER_STAGE_COMPUTE_BIT,

                           0,

                           sizeof(AePushConstants),

                           &aePush);

        {
          ScopedVkDebugLabel aeAdaptLabel(cmd, "AE-Adapt");
          vkCmdDispatch(cmd, 1, 1, 1);
        }

        VkBufferMemoryBarrier aePostAdapt[2]{};

        for (int i = 0; i < 2; ++i) {
          aePostAdapt[i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;

          aePostAdapt[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;

          aePostAdapt[i].dstAccessMask =
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

          aePostAdapt[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

          aePostAdapt[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

          aePostAdapt[i].offset = 0;

          aePostAdapt[i].size = VK_WHOLE_SIZE;
        }

        aePostAdapt[0].buffer = g_aeHistogramBuffer;

        aePostAdapt[1].buffer = g_aeStateBuffer;

        // 2026-12-14 Perf Round 2: Merge back-to-back aePostAdapt + expPostBarrier into 1 barrier.
        VkImageMemoryBarrier expPostBarrier{
            VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        uint32_t expBarrierCount = 0u;
        if (g_dlssExposureImage != VK_NULL_HANDLE &&
            g_dlssExposureLayout == VK_IMAGE_LAYOUT_GENERAL) {
          expPostBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
          expPostBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
          expPostBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          expPostBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          expPostBarrier.image = g_dlssExposureImage;
          expPostBarrier.subresourceRange.aspectMask =
              VK_IMAGE_ASPECT_COLOR_BIT;
          expPostBarrier.subresourceRange.levelCount = 1u;
          expPostBarrier.subresourceRange.layerCount = 1u;
          expPostBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
          expPostBarrier.dstAccessMask =
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
          expBarrierCount = 1u;
        }
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0u,
                             0u, nullptr,
                             2u, aePostAdapt,
                             expBarrierCount,
                             expBarrierCount > 0u ? &expPostBarrier : nullptr);

        // 深度/云 resolve 的视图可能在本帧刚重建（窗口缩放、云资源重建），
        // 这里只在句柄变化时重写描述符。
        VkDescriptorSet aeHistSet = currentAeHistogramSet();
        if (g_aeEnabled.load() && aeHistSet != VK_NULL_HANDLE &&
            g_dlssDepthView != VK_NULL_HANDLE &&
            currentCloudResolvedView() != VK_NULL_HANDLE) {
          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            g_aeHistogramPipeline);

          vkCmdBindDescriptorSets(cmd,

                                  VK_PIPELINE_BIND_POINT_COMPUTE,

                                  g_aeHistogramLayout,

                                  0, 1, &aeHistSet,

                                  0, nullptr);

          AeHistogramPushConstants aeHistPush{};

          aeHistPush.logMin = AE_LOG2_MIN;

          aeHistPush.logMax = AE_LOG2_MAX;

          aeHistPush.centerWeight = g_aeCenterWeight;

          aeHistPush.skyWeight = g_aeSkyWeight;

          aeHistPush.cloudWeight = g_aeCloudWeight;

          aeHistPush.skyDepthEps = AE_SKY_DEPTH_EPS;

          vkCmdPushConstants(cmd,

                             g_aeHistogramLayout,

                             VK_SHADER_STAGE_COMPUTE_BIT,

                             0,

                             sizeof(AeHistogramPushConstants),

                             &aeHistPush);

          {
            ScopedVkDebugLabel aeHistLabel(cmd, "AE-Histogram");
            vkCmdDispatch(cmd,

                          (g_dlssOutputWidth + 31) / 32,

                          (g_dlssOutputHeight + 31) / 32,

                          1);
          }
        }

        if (!aeEnabledNow) {
          s_aeOffNeutralized = true;
          s_aeOffLastHdr = hdrPresentation;
          s_aeOffLastBuf = g_aeStateBuffer;
        } else {
          s_aeOffNeutralized = false;
        }

        if (g_aeStateCpu != nullptr && (g_perfL10FrameSerial % 120u) == 0u) {
          std::ostringstream aeStateLog;

          aeStateLog << "[RR-7 STATE]"
                     << " enabled="
                     << (g_aeEnabled.load() ? 1 : 0)
                     // exposureEV = 画面实际施加的
                     // EV（已含自动曝光强度，rr_ae_adapt.comp 写入）
                     << " exposureEV=" << g_aeStateCpu[0]
                     << " strength=" << g_postExposureStrength.load()
                     << " targetEV=" << g_aeStateCpu[1]
                     << " avgLogLuma=" << g_aeStateCpu[2] << " samples="
                     << reinterpret_cast<const uint32_t *>(g_aeStateCpu)[3]
                     << " keyEV="
                     << (AE_DEFAULT_KEY_EV + g_aeCompensationEV.load() +
                         tonemapDisplayAnchorEV(g_postTonemapMode.load()))
                     << " tonemap=" << g_postTonemapMode.load() << " anchorEV="
                     << tonemapDisplayAnchorEV(g_postTonemapMode.load())
                     << " maxEV=" << aePush.maxEV << " log=[" << AE_LOG2_MIN << ","
                     << AE_LOG2_MAX << "]"
                     << " trim=[" << g_aeTrimLow << "," << g_aeTrimHigh << "]"
                     << " cw=" << g_aeCenterWeight << " skyW=" << g_aeSkyWeight
                     << " cloudW=" << g_aeCloudWeight
                     << " transition=" << g_aeTransitionEv;

          RTLog(aeStateLog.str());
        }

        if (!g_aeReported) {
          fprintf(stderr,
                  "[RR-7] auto exposure ACTIVE"
                  " enabled=%d keyEV=%.3f range=[%.2f,%.2f]"
                  " tonemap=%d anchorEV=%+.2f\n",

                  g_aeEnabled.load() ? 1 : 0,
                  double(AE_DEFAULT_KEY_EV + g_aeCompensationEV.load() +
                         tonemapDisplayAnchorEV(g_postTonemapMode.load())),
                  double(g_aeMinEV), double(g_aeMaxEV),
                  g_postTonemapMode.load(),
                  double(tonemapDisplayAnchorEV(g_postTonemapMode.load())));

          fflush(stderr);

          g_aeReported = true;
        }
      }
    }

    // ---- 显示后处理：曝光 → tonemap → 分级 → 输出编码（+ 融合
    // RCAS / 融合 Bloom）---- 锐化开着就写到独立图（RCAS 需要邻域），否则原地改写
    // DLSS 输出。无 CameraFx 时将 Bloom 合成融合进 rr_display_post.comp，省掉全屏读写 pass。
    static constexpr bool kSDR_LTM_OVERLAP_OPT = true;
    const bool neutralDiagActive = colorNeutralDiagnosticActive();
    const float exitRemaining = updateWaterExitFx(g_cameraUboHost);
    const bool canFuseBloomIntoDisplayPost =
        !neutralDiagActive && !cameraFxActive() &&
        (g_displayPostDescriptorSet != VK_NULL_HANDLE);
    // 2026-12-14 Perf Round 2: When CameraFx is off and Bloom is fused, the 1-WG LocalToneMap
    // reads only g_dlssOutputView/g_aeStateBuffer/g_dlssDepthView/PostDisplayUbo (CPU-mapped,
    // filled before submit) and writes g_localTmImage. Launch it before Bloom so it overlaps
    // concurrently with AE-Histogram + Bloom, and fuse LocalTm + Bloom + RCAS into 1 barrier.
    bool localTmRanEarly = false;
    VkImage deferredLocalTmImg = VK_NULL_HANDLE;
    VkImage deferredBloomImg = VK_NULL_HANDLE;
    if (kSDR_LTM_OVERLAP_OPT && canFuseBloomIntoDisplayPost) {
      deferredLocalTmImg =
          recordLocalToneMap(cmd, g_dlssOutputView, false, true);
      localTmRanEarly = true;
    }
    const float fusedBloomScale = recordBloomPass(
        cmd, canFuseBloomIntoDisplayPost,
        kSDR_LTM_OVERLAP_OPT && canFuseBloomIntoDisplayPost, &deferredBloomImg);

    refreshDisplayPostDepthBinding();
    const PostDisplayUbo postSnapshot = snapshotPostDisplayUbo();
    {
      // 数值旋钮 → UBO（持久映射，逐帧覆写）；先更新 UBO 再跑 camera fx、
      // 低分辨率局部色调映射与 display post，保证三者读到本帧最新参数。
      PostDisplayUbo *ubo = acquirePostDisplayUboForWrite();
      if (ubo != nullptr) {
        *ubo = postSnapshot;
        ubo->reserved5 = fusedBloomScale;

        // 2026-12-06 原版视觉效果（环境雾 + 光照图的黑暗 / Boss 压暗）。
        // 不进 snapshotPostDisplayUbo：色彩诊断的中性旁路也要保留这些玩法效果。
        // 深度绑定没就绪的帧整段关雾（着色器只在 mode != 0 时采样 binding 7）。
        const bool depthReady = displayPostDepthBound();
        std::memcpy(ubo->viewFxProjInverse, g_prevCameraProjInverse,
                    sizeof(ubo->viewFxProjInverse));
        ubo->viewFxFogMode =
            depthReady ? static_cast<float>(g_viewFxFogMode.load()) : 0.0f;
        ubo->viewFxFogStart = g_viewFxFogStart.load();
        ubo->viewFxFogEnd = g_viewFxFogEnd.load();
        ubo->viewFxFogAlpha = g_viewFxFogA.load();
        ubo->viewFxFogR = g_viewFxFogR.load();
        ubo->viewFxFogG = g_viewFxFogG.load();
        ubo->viewFxFogB = g_viewFxFogB.load();
        ubo->waterExitRemaining = neutralDiagActive ? 0.0f : exitRemaining;
        ubo->viewFxDarkness = g_viewFxDarkness.load();
        ubo->viewFxBossDarkening = g_viewFxBossDarkening.load();
        ubo->viewFxJitterX =
            g_cloudCurDlssJitterX.load(std::memory_order_relaxed);
        ubo->viewFxJitterY =
            g_cloudCurDlssJitterY.load(std::memory_order_relaxed);

        // 2026-12-06 镜头与后处理效果。g_prevCameraViewInverse /
        // UBO.prevViewProj 在 updateCamera 里已是"本帧 / 上一帧"的语义（见那段快照注释）。
        std::memcpy(ubo->viewFxViewInverse, g_prevCameraViewInverse,
                    sizeof(ubo->viewFxViewInverse));
        if (g_cameraUboMapped != nullptr) {
          const CameraUBO *camUbo =
              static_cast<const CameraUBO *>(g_cameraUboMapped);
          std::memcpy(ubo->viewFxPrevViewProj, camUbo->prevViewProj,
                      sizeof(ubo->viewFxPrevViewProj));
          ubo->camFxAux[1] = static_cast<float>(camUbo->frameCount);
          float clockSeconds = 0.0f;
          std::memcpy(&clockSeconds, &camUbo->padding, sizeof(clockSeconds));
          ubo->camFxAux[2] = clockSeconds;
        } else {
          std::memcpy(ubo->viewFxPrevViewProj, g_prevCameraViewInverse,
                      sizeof(ubo->viewFxPrevViewProj));
          ubo->camFxAux[1] = 0.0f;
          ubo->camFxAux[2] = 0.0f;
        }
        const bool neutralDiag = colorNeutralDiagnosticActive();
        ubo->camFxDof[0] = neutralDiag ? 0.0f : g_camFxDofStrength.load();
        ubo->camFxDof[1] = neutralDiag ? 0.0f : g_camFxMotionBlur.load();
        ubo->camFxDof[2] = neutralDiag ? 0.0f : g_camFxAberration.load();
        ubo->camFxDof[3] = neutralDiag ? 0.0f : g_camFxHeatHaze.load();
        ubo->camFxLens[0] =
            neutralDiag ? 0.0f : (g_camFxWetLens.load() * g_camFxWetFactor.load());
        ubo->camFxLens[1] = neutralDiag ? 0.0f : g_camFxLensFlare.load();
        ubo->camFxLens[2] = neutralDiag ? 0.0f : g_camFxLensDirt.load();
        ubo->camFxLens[3] = neutralDiag ? 0.0f : g_camFxFilmGrain.load();
        ubo->camFxAux[0] = g_camFxHeatFactor.load();
        ubo->camFxAux[3] = g_camFxFocusDistance.load();
      }
    }

    // 2026-12-06 镜头与后处理效果（景深 / 运动模糊 / 色差 / 热浪 / 雨镜 / 光晕
    // / 污渍）。 必须在 bloom 与远带云之后（它们写 g_dlssOutputImage）、display
    // post 之前； 关闭时不建图也不 dispatch，display post 仍读 g_dlssOutputImage。
    if (!neutralDiagActive) {
      ensureCameraFxResources(g_dlssOutputWidth, g_dlssOutputHeight);
    }
    const bool cameraFxRan = !neutralDiagActive && recordCameraFx(cmd);
    bindDisplayPostSourceView(cameraFxRan ? g_cameraFxView : nullptr);

    // 2026-12-13 R2-2: 当仅有 LensFlare 开启而无需多采样 CameraFx 时，
    // 太阳光晕直接融合进 Display-Post（与 Bloom 融合共存，省去 2 趟全屏 RGBA16F Pass）。
    bool fusedFlareActive = false;
    if (PostDisplayUbo *uboFlare = acquirePostDisplayUboForWrite()) {
      float flareSunUvX = -10.0f;
      float flareSunUvY = -10.0f;
      float flareBaseFade = 0.0f;
      if (!neutralDiagActive && !cameraFxRan &&
          g_camFxLensFlare.load() > 0.5f && g_cameraUboMapped != nullptr &&
          displayPostDepthBound()) {
        const CameraUBO *camUbo =
            static_cast<const CameraUBO *>(g_cameraUboMapped);
        if (camUbo->weatherParams[2] < 1.5f) {
          constexpr float kTwoPi = 6.28318530718f;
          const float phase =
              camUbo->historyParamsPadding1 - std::floor(camUbo->historyParamsPadding1);
          const float angle = phase * kTwoPi;
          float sx = std::cos(angle);
          float sy = solarLatitudeCos() * std::sin(angle);
          float sz = solarLatitudeSin() * std::sin(angle);
          const float sLen = std::sqrt(sx * sx + sy * sy + sz * sz);
          if (sLen > 1.0e-6f) {
            sx /= sLen;
            sy /= sLen;
            sz /= sLen;
          }
          if (sy > -0.04f) {
            const float *vm = camUbo->viewMatrix;
            const float *pm = camUbo->projectionMatrix;
            const float vx = vm[0] * sx + vm[4] * sy + vm[8] * sz;
            const float vy = vm[1] * sx + vm[5] * sy + vm[9] * sz;
            const float vz = vm[2] * sx + vm[6] * sy + vm[10] * sz;
            const float cx = pm[0] * vx + pm[4] * vy + pm[8] * vz;
            const float cy = pm[1] * vx + pm[5] * vy + pm[9] * vz;
            const float cw = pm[3] * vx + pm[7] * vy + pm[11] * vz;
            if (cw > 1.0e-6f) {
              const float sunUvX = (cx / cw) * 0.5f + 0.5f;
              const float sunUvY = 0.5f - (cy / cw) * 0.5f;
              auto smoothstep01 = [](float e0, float e1, float x) -> float {
                const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
                return t * t * (3.0f - 2.0f * t);
              };
              const float edgeFade =
                  smoothstep01(-0.20f, 0.05f, sunUvX) *
                  (1.0f - smoothstep01(0.95f, 1.20f, sunUvX)) *
                  smoothstep01(-0.20f, 0.05f, sunUvY) *
                  (1.0f - smoothstep01(0.95f, 1.20f, sunUvY));
              if (edgeFade > 1.0e-3f) {
                const float weatherFade =
                    1.0f - std::clamp(camUbo->weatherParams[0], 0.0f, 1.0f) * 0.85f;
                const float horizonFade = smoothstep01(-0.04f, 0.06f, sy);
                flareSunUvX = sunUvX;
                flareSunUvY = sunUvY;
                flareBaseFade = edgeFade * weatherFade * horizonFade;
              }
            }
          }
        }
      }
      uboFlare->wbColumn0[3] = flareSunUvX;
      uboFlare->wbColumn1[3] = flareSunUvY;
      uboFlare->wbColumn2[3] = flareBaseFade;
      fusedFlareActive = flareBaseFade > 1.0e-4f;
    }

    const float postSharpenStrength =
        neutralDiagActive ? 0.0f : g_postSharpenStrength.load();
    const bool fusedRcas =
        (postSharpenStrength > 0.001f) &&
        ensureRcasOutputImage(g_dlssOutputWidth, g_dlssOutputHeight);
    bindDisplayPostWriteTarget(fusedRcas ? g_rcasOutputView : g_dlssOutputView);

    {
      ScopedVkDebugLabel postLabel(cmd, "Display-Post");
      bakeAces2Lut3DIfNeeded(cmd);

      VkImageMemoryBarrier preDisplayPostBarriers[3]{};
      uint32_t preDisplayPostCount = 0u;
      VkPipelineStageFlags preDisplayPostSrcStage = 0u;

      if (deferredLocalTmImg != VK_NULL_HANDLE) {
        VkImageMemoryBarrier &b = preDisplayPostBarriers[preDisplayPostCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.image = deferredLocalTmImg;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        preDisplayPostSrcStage |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      }
      if (deferredBloomImg != VK_NULL_HANDLE) {
        VkImageMemoryBarrier &b = preDisplayPostBarriers[preDisplayPostCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.image = deferredBloomImg;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        preDisplayPostSrcStage |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      }
      if (fusedRcas) {
        VkImageMemoryBarrier &rcasOutBarrier =
            preDisplayPostBarriers[preDisplayPostCount++];
        rcasOutBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        rcasOutBarrier.oldLayout = g_rcasOutputLayout;
        rcasOutBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        rcasOutBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        rcasOutBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        rcasOutBarrier.srcAccessMask =
            (g_rcasOutputLayout == VK_IMAGE_LAYOUT_UNDEFINED)
                ? 0u
                : (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
        rcasOutBarrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        rcasOutBarrier.image = g_rcasOutputImage;
        rcasOutBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u,
                                           0u, 1u};
        preDisplayPostSrcStage |=
            (g_rcasOutputLayout == VK_IMAGE_LAYOUT_UNDEFINED)
                ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                : (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                   VK_PIPELINE_STAGE_TRANSFER_BIT);
      }
      if (preDisplayPostCount > 0u) {
        vkCmdPipelineBarrier(cmd, preDisplayPostSrcStage,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0u, 0u,
                             nullptr, 0u, nullptr, preDisplayPostCount,
                             preDisplayPostBarriers);
      }

      if (!localTmRanEarly) {
        (void)recordLocalToneMap(
            cmd, cameraFxRan ? g_cameraFxView : g_dlssOutputView,
            neutralDiagActive, false);
      }

      const bool colorCapture =
          beginColorDiagnosticCapture(cmd, postSnapshot, hdrPresentation);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                        g_displayPostPipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                              g_displayPostPipelineLayout, 0, 1,
                              &g_displayPostDescriptorSet, 0, nullptr);

      {
        PostDisplayPush push{};
        push.tonemapMode = static_cast<int32_t>(g_postTonemapMode.load());
        push.outputEncoding = hdrPresentation ? 1 : 0;
        push.sharpness =
            fusedRcas ? std::clamp(postSharpenStrength, 0.0f, 1.0f) : 0.0f;
        push.flags = colorCapture ? 1 : 0;
        if (fusedFlareActive) {
          recordFlareProbe(cmd, push);
          push.flags |= 8;
        }
        vkCmdPushConstants(cmd, g_displayPostPipelineLayout,
                           VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                           static_cast<uint32_t>(sizeof(push)), &push);
      }

      // rr_display_post.comp：16×16 线程组（2026-12-26 §149C 恢复 16×16 RCAS 瓦片并保留 s_postFlags）。
      vkCmdDispatch(cmd, (g_dlssOutputWidth + 15u) / 16u,
                    (g_dlssOutputHeight + 15u) / 16u, 1u);
      if (colorCapture)
        endColorDiagnosticCapture(cmd);
    }

    if (fusedRcas) {
      g_rcasOutputLayout = VK_IMAGE_LAYOUT_GENERAL;
    }
    const bool rcasActive = fusedRcas;
    const VkImage presentSrcImage =
        rcasActive ? g_rcasOutputImage : g_dlssOutputImage;

    writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_SDR);

    static bool rr65PostPrinted = false;

    if (!rr65PostPrinted) {
      fprintf(stderr,
              "[RR-6.5.2]"
              " postTransfer=%s"
              " size=%ux%u\n",

              hdrPresentation ? "ST2084_PQ" : "pow(1/2.2)",

              g_dlssOutputWidth, g_dlssOutputHeight);

      fflush(stderr);

      rr65PostPrinted = true;
    }

    // 2026-12-17 Perf: Direct presentSrcImage -> g_fgHudlessImage (no double Y-flip,
    // no RAW stall on target) and merge 5 barriers into 2 (pre-blit + post-blit).
    const bool recordFgHudless =
        targetIsMain && g_currentSLFrameValid &&
        (g_fgMultiplierRequested.load() >= 2 || !g_fgSnapshotsReleased) &&
        ensureFGUIResources(outputWidth, outputHeight);

    const VkImageLayout targetLayout =
        targetIsMain ? VK_IMAGE_LAYOUT_GENERAL
                     : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

    VkImageMemoryBarrier preBlitBarriers[3]{};
    uint32_t preBlitBarrierCount = 0u;

    preBlitBarriers[preBlitBarrierCount].sType =
        VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    preBlitBarriers[preBlitBarrierCount].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    preBlitBarriers[preBlitBarrierCount].newLayout =
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    preBlitBarriers[preBlitBarrierCount].srcQueueFamilyIndex =
        VK_QUEUE_FAMILY_IGNORED;
    preBlitBarriers[preBlitBarrierCount].dstQueueFamilyIndex =
        VK_QUEUE_FAMILY_IGNORED;
    preBlitBarriers[preBlitBarrierCount].srcAccessMask =
        VK_ACCESS_MEMORY_WRITE_BIT;
    preBlitBarriers[preBlitBarrierCount].dstAccessMask =
        VK_ACCESS_TRANSFER_READ_BIT;
    preBlitBarriers[preBlitBarrierCount].image = presentSrcImage;
    preBlitBarriers[preBlitBarrierCount].subresourceRange = {
        VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    ++preBlitBarrierCount;

    preBlitBarriers[preBlitBarrierCount].sType =
        VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    preBlitBarriers[preBlitBarrierCount].oldLayout = targetLayout;
    preBlitBarriers[preBlitBarrierCount].newLayout = targetLayout;
    preBlitBarriers[preBlitBarrierCount].srcQueueFamilyIndex =
        VK_QUEUE_FAMILY_IGNORED;
    preBlitBarriers[preBlitBarrierCount].dstQueueFamilyIndex =
        VK_QUEUE_FAMILY_IGNORED;
    preBlitBarriers[preBlitBarrierCount].srcAccessMask =
        targetIsMain
            ? (VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT)
            : VK_ACCESS_TRANSFER_WRITE_BIT;
    preBlitBarriers[preBlitBarrierCount].dstAccessMask =
        VK_ACCESS_TRANSFER_WRITE_BIT;
    preBlitBarriers[preBlitBarrierCount].image = target;
    preBlitBarriers[preBlitBarrierCount].subresourceRange = {
        VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    ++preBlitBarrierCount;

    if (recordFgHudless) {
      preBlitBarriers[preBlitBarrierCount].sType =
          VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      preBlitBarriers[preBlitBarrierCount].oldLayout = g_fgHudlessLayout;
      preBlitBarriers[preBlitBarrierCount].newLayout =
          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      preBlitBarriers[preBlitBarrierCount].srcQueueFamilyIndex =
          VK_QUEUE_FAMILY_IGNORED;
      preBlitBarriers[preBlitBarrierCount].dstQueueFamilyIndex =
          VK_QUEUE_FAMILY_IGNORED;
      preBlitBarriers[preBlitBarrierCount].srcAccessMask =
          g_fgHudlessLayout == VK_IMAGE_LAYOUT_UNDEFINED
              ? 0u
              : VK_ACCESS_SHADER_READ_BIT;
      preBlitBarriers[preBlitBarrierCount].dstAccessMask =
          VK_ACCESS_TRANSFER_WRITE_BIT;
      preBlitBarriers[preBlitBarrierCount].image = g_fgHudlessImage;
      preBlitBarriers[preBlitBarrierCount].subresourceRange = {
          VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      ++preBlitBarrierCount;
    }

    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_TRANSFER_BIT |
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, preBlitBarrierCount, preBlitBarriers);

    if (rcasActive) {
      g_rcasOutputLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    } else {
      g_dlssOutputLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    }
    if (recordFgHudless) {
      g_fgHudlessLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    }

    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
    blit.srcOffsets[0] = {0, 0, 0};
    blit.srcOffsets[1] = {static_cast<int32_t>(g_dlssOutputWidth),
                          static_cast<int32_t>(g_dlssOutputHeight), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
    if (targetIsMain) {
      blit.dstOffsets[0] = {0, static_cast<int32_t>(outputHeight), 0};
      blit.dstOffsets[1] = {static_cast<int32_t>(outputWidth), 0, 1};
    } else {
      blit.dstOffsets[0] = {0, 0, 0};
      blit.dstOffsets[1] = {static_cast<int32_t>(outputWidth),
                            static_cast<int32_t>(outputHeight), 1};
    }
    {
      ScopedVkDebugLabel blitLabel(cmd, "Blit-Present");
      vkCmdBlitImage(cmd, presentSrcImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     target, targetLayout, 1, &blit, VK_FILTER_NEAREST);
    }

    writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_BLIT);

    if (recordFgHudless) {
      ScopedVkDebugLabel fgLabel(cmd, "DLSS-FG");
      // Blit directly from presentSrcImage (already right-side-up in
      // TRANSFER_SRC_OPTIMAL) to g_fgHudlessImage: zero barrier after
      // Blit-Present, zero Y-flip, and no intermediate target quantization.
      VkImageBlit hudlessBlit{};
      hudlessBlit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
      hudlessBlit.srcOffsets[0] = {0, 0, 0};
      hudlessBlit.srcOffsets[1] = {static_cast<int32_t>(g_dlssOutputWidth),
                                   static_cast<int32_t>(g_dlssOutputHeight), 1};
      hudlessBlit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
      hudlessBlit.dstOffsets[0] = {0, 0, 0};
      hudlessBlit.dstOffsets[1] = {static_cast<int32_t>(outputWidth),
                                   static_cast<int32_t>(outputHeight), 1};
      vkCmdBlitImage(cmd, presentSrcImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     g_fgHudlessImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                     &hudlessBlit, VK_FILTER_NEAREST);

      writePerfL10GpuBoundary(cmd, PERF_L10_GPU_B_FG);

      g_fgHudlessFrameIndex = g_currentSLFrameIndex;

      static uint32_t lastHudlessWidth = 0;
      static uint32_t lastHudlessHeight = 0;
      if (lastHudlessWidth != outputWidth ||
          lastHudlessHeight != outputHeight) {
        fprintf(stderr, "[FG-4.1 HUDLESS] frame=%u size=%ux%u\n",
                g_currentSLFrameIndex, outputWidth, outputHeight);
        fflush(stderr);
        lastHudlessWidth = outputWidth;
        lastHudlessHeight = outputHeight;
      }
    }

    VkImageMemoryBarrier postBlitBarriers[3]{};
    uint32_t postBlitBarrierCount = 0u;

    postBlitBarriers[postBlitBarrierCount].sType =
        VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    postBlitBarriers[postBlitBarrierCount].oldLayout =
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    postBlitBarriers[postBlitBarrierCount].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    postBlitBarriers[postBlitBarrierCount].srcQueueFamilyIndex =
        VK_QUEUE_FAMILY_IGNORED;
    postBlitBarriers[postBlitBarrierCount].dstQueueFamilyIndex =
        VK_QUEUE_FAMILY_IGNORED;
    postBlitBarriers[postBlitBarrierCount].srcAccessMask =
        VK_ACCESS_TRANSFER_READ_BIT;
    postBlitBarriers[postBlitBarrierCount].dstAccessMask =
        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    postBlitBarriers[postBlitBarrierCount].image = presentSrcImage;
    postBlitBarriers[postBlitBarrierCount].subresourceRange = {
        VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    ++postBlitBarrierCount;

    if (recordFgHudless) {
      postBlitBarriers[postBlitBarrierCount].sType =
          VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      postBlitBarriers[postBlitBarrierCount].oldLayout =
          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      postBlitBarriers[postBlitBarrierCount].newLayout =
          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      postBlitBarriers[postBlitBarrierCount].srcQueueFamilyIndex =
          VK_QUEUE_FAMILY_IGNORED;
      postBlitBarriers[postBlitBarrierCount].dstQueueFamilyIndex =
          VK_QUEUE_FAMILY_IGNORED;
      postBlitBarriers[postBlitBarrierCount].srcAccessMask =
          VK_ACCESS_TRANSFER_WRITE_BIT;
      postBlitBarriers[postBlitBarrierCount].dstAccessMask =
          VK_ACCESS_SHADER_READ_BIT;
      postBlitBarriers[postBlitBarrierCount].image = g_fgHudlessImage;
      postBlitBarriers[postBlitBarrierCount].subresourceRange = {
          VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      ++postBlitBarrierCount;
      g_fgHudlessLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    VkPipelineStageFlags postBlitDstStage =
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    if (targetIsMain) {
      postBlitBarriers[postBlitBarrierCount].sType =
          VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      postBlitBarriers[postBlitBarrierCount].oldLayout =
          VK_IMAGE_LAYOUT_GENERAL;
      postBlitBarriers[postBlitBarrierCount].newLayout =
          VK_IMAGE_LAYOUT_GENERAL;
      postBlitBarriers[postBlitBarrierCount].srcQueueFamilyIndex =
          VK_QUEUE_FAMILY_IGNORED;
      postBlitBarriers[postBlitBarrierCount].dstQueueFamilyIndex =
          VK_QUEUE_FAMILY_IGNORED;
      postBlitBarriers[postBlitBarrierCount].srcAccessMask =
          VK_ACCESS_TRANSFER_WRITE_BIT;
      postBlitBarriers[postBlitBarrierCount].dstAccessMask =
          VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
      postBlitBarriers[postBlitBarrierCount].image = target;
      postBlitBarriers[postBlitBarrierCount].subresourceRange = {
          VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      ++postBlitBarrierCount;
      postBlitDstStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    }

    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, postBlitDstStage,
                         0, 0, nullptr, 0, nullptr, postBlitBarrierCount,
                         postBlitBarriers);

    if (rcasActive) {
      g_rcasOutputLayout = VK_IMAGE_LAYOUT_GENERAL;
    } else {
      g_dlssOutputLayout = VK_IMAGE_LAYOUT_GENERAL;
    }

    rtCheckpoint(cmd, "frame:end");

    logFrameDoneHeartbeat();

    endPerfL10GpuFrame(cmd);

    perfL10CpuPhaseEndFrame();

    finishPerfL10CpuFrame();

    {
      logFrameSkip("ret@55192", "auto");
      return;
    }
  }
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_vulkan_NativeVulkan_testFrame(JNIEnv *, jclass) {}
