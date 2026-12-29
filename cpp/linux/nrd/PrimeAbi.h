#pragma once
#include <cstdint>
// RTest native/nrd/prime_nrd_bridge.cpp, ABI 8 (NRD 4.17.3).
// Only the public wire records are needed. Never pass a 4.18 SDK struct here.
namespace prime {
struct PrimeNrdContext;
struct PrimeNrdCreateDesc {
  uint32_t width;
  uint32_t height;
  uint32_t denoiserKind;
};

struct PrimeNrdTextureInfo {
  uint32_t format;
  uint32_t downsampleFactor;
};

struct PrimeNrdPipelineRangeInfo {
  uint32_t descriptorType;
  uint32_t descriptorsNum;
};

struct PrimeNrdPipelineInfo {
  uint64_t spirvAddress;
  uint64_t spirvSize;
  uint64_t rangesAddress;
  uint32_t rangesNum;
  uint32_t hasConstantData;
  char shaderIdentifier[256];
};

struct PrimeNrdDescription {
  uint32_t abiVersion;
  uint32_t nrdVersion;
  uint32_t samplerOffset;
  uint32_t textureOffset;
  uint32_t constantBufferOffset;
  uint32_t storageTextureOffset;
  uint32_t constantBufferRegisterIndex;
  uint32_t samplersBaseRegisterIndex;
  uint32_t resourcesBaseRegisterIndex;
  uint32_t constantBufferMaxDataSize;
  uint64_t samplersAddress;
  uint32_t samplersNum;
  uint32_t pipelinesNum;
  uint64_t pipelinesAddress;
  uint32_t permanentPoolSize;
  uint32_t transientPoolSize;
  uint64_t permanentPoolAddress;
  uint64_t transientPoolAddress;
  uint32_t setsMaxNum;
  uint32_t constantBufferAndSamplersSpaceIndex;
  uint32_t resourcesSpaceIndex;
  uint32_t reserved;
  char shaderEntryPoint[32];
};

struct PrimeNrdTuning {
  uint32_t hitDistanceReconstructionMode;
  float diffusePrepassBlurRadius;
  float specularPrepassBlurRadius;
  float minHitDistanceWeight;
  float minBlurRadius;
  float maxBlurRadius;
  float lobeAngleFraction;
  float roughnessFraction;
  float planeDistanceSensitivity;
  float fastHistoryClampingSigmaScale;
  float fireflySuppressorMinRelativeScale;
  float disocclusionThreshold;
  uint32_t maxAccumulatedFrameNum;
  uint32_t maxFastAccumulatedFrameNum;
  uint32_t historyFixFrameNum;
  uint32_t enableAntiFirefly;
  uint32_t usePrepassOnlyForSpecularMotionEstimation;
  uint32_t historyFixPixelStride;
  float convergenceScale;
  float convergenceBase;
  float convergencePercent;
  bool operator==(const PrimeNrdTuning &) const = default;
};
static_assert(sizeof(PrimeNrdTuning) == 84);

struct PrimeNrdFrameSettings {
  float viewToClip[16];
  float viewToClipPrev[16];
  float worldToView[16];
  float worldToViewPrev[16];
  float cameraJitter[2];
  float cameraJitterPrev[2];
  uint32_t width;
  uint32_t height;
  uint32_t previousWidth;
  uint32_t previousHeight;
  uint32_t frameIndex;
  uint32_t restart;
  float timeDeltaMilliseconds;
  float denoisingRange;
  uint32_t enableValidation;
};

struct PrimeNrdResourceInfo {
  uint32_t descriptorType;
  uint32_t resourceType;
  uint32_t indexInPool;
  uint32_t reserved;
};

struct PrimeNrdDispatchInfo {
  uint64_t nameAddress;
  uint64_t resourcesAddress;
  uint64_t constantDataAddress;
  uint32_t resourcesNum;
  uint32_t constantDataSize;
  uint32_t pipelineIndex;
  uint32_t gridWidth;
  uint32_t gridHeight;
  uint32_t reserved;
};

struct PrimeNrdDispatchList {
  uint64_t dispatchesAddress;
  uint32_t dispatchesNum;
  uint32_t reserved;
};

static_assert(sizeof(PrimeNrdCreateDesc) == 12);
static_assert(sizeof(PrimeNrdTextureInfo) == 8);
static_assert(sizeof(PrimeNrdPipelineRangeInfo) == 8);
static_assert(sizeof(PrimeNrdPipelineInfo) == 288);
static_assert(sizeof(PrimeNrdDescription) == 136);
static_assert(sizeof(PrimeNrdFrameSettings) == 308);
static_assert(sizeof(PrimeNrdResourceInfo) == 16);
static_assert(sizeof(PrimeNrdDispatchInfo) == 48);
static_assert(sizeof(PrimeNrdDispatchList) == 16);

} // namespace prime
