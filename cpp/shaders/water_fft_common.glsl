// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0

#ifndef WATER_FFT_COMMON_GLSL
#define WATER_FFT_COMMON_GLSL

#define WATER_FFT_N 512u
#define WATER_FFT_LOG2_N 9
#define WATER_FFT_PI 3.14159265358979
#define WATER_FFT_GRAVITY 9.81

#define WATER_FFT_K_SPAN 250.0

const int WATER_FFT_MODE_SPECTRUM = 0;
const int WATER_FFT_MODE_BUTTERFLY = 1;
const int WATER_FFT_MODE_BITREVERSE_Y = 2;
const int WATER_FFT_MODE_FINALIZE = 3;
const int WATER_FFT_MODE_CLASSIC_ENH_SLOPE = 10;
const int WATER_FFT_MODE_CLASSIC_ENH_JAC = 11;

layout(push_constant) uniform WaterFftPush
{
    int sourceLayer;
    int destinationLayer;
    int stageLength;
    int mode;
    int axis;
    int detailSourceLayer;
    float timeSeconds;
    float windSpeed;
    float rainStrength;
    float spectrumScale;
    float visualScale;
    float choppiness;
    float texelWorldSize;
    float detailTexelWorldSize;
    float detailVisualScale;
    float minWaveRadius;
    // 2026-11-21 统一风场：Phillips 谱的风向单位向量（世界 XZ）。
    // 与 camera_ubo.glsl 的 windParams.x 同源（宿主同一角度 cos/sin 出来）；
    // 长度 <0.5（旧 DLL 没填）⇒ waterFftPhillips 回落出厂 (0.7071,0.7071)。
    float windDirX;
    float windDirY;
    int waveShape;
    int reserved0;
} fftPush;
// 8 位位反转（LOG2_N 固定为 8；N 改动时这里要同步）
uint waterFftBitReverse(uint value)
{
    uint result = 0u;
    for(int bit = 0; bit < WATER_FFT_LOG2_N; ++bit)
    {
        result = (result << 1u) | (value & 1u);
        value >>= 1u;
    }
    return result;
}

vec2 waterFftComplexMul(vec2 a, vec2 b)
{
    return vec2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x);
}

// 存储索引 → 格点索引（有符号波数索引 m ∈ [-N/2, N/2)）
//
// ★ 2026-10-03 修正（"水面还是平的"的两个真因之一）：这里**必须是环绕**（wrap），
// 而**不是**简单的 "索引 - N/2"。原因：N/2 平移只等于给空间场乘一个 (-1)^(x+z)
// 的棋盘相位因子，于是每一个设计好的长波都被搬到 Nyquist 附近 ⇒ 输出退化成噪点。
// 用 python/numpy 复刻整条链实测：旧的 "减 N/2" 写法输出谱重心 |fx|=53/64（Nyquist），
// 改成环绕后重心 11/64（长波）。同一份数值实验也顺便证明了位反转 + 蝶形链与直接
// 求和 DFT 逐位一致（相对误差 ~1e-15）。
vec2 waterFftGridIndex(uvec2 store)
{
    const int n = int(WATER_FFT_N);
    int x = int(store.x);
    int z = int(store.y);
    x = (x < (n >> 1)) ? x : x - n;
    z = (z < (n >> 1)) ? z : z - n;
    return vec2(float(x), float(z));
}

// 格点索引 → 物理波数。Tessendorf.glsl 的 GetWaveFieldCoord：k = m·(L/N)，
// L=250、N=1024、**不含 2π**。⚠ 波数步长固定为 L/1024，
// **与本站 FFT 分辨率 WATER_FFT_N 无关**：若误用 K_SPAN/WATER_FFT_N(=512) 步长会粗 4×，
// 丢掉承载主要能量的低频波（k≈0.43 的 ~5 格涌浪），水面会近乎全平。
// 再按 (10/period) 缩放：宿主把世界平铺周期 P 经 texelWorldSize = P/N 传进来
//（⇒ P = texelWorldSize·N），固定 10 格；缩放后 k = κ·(2500/(1024·2π))
// 与 P 无关，物理谱一致 —— 改平铺周期只改世界域大小/重复感，不改波尺寸。
vec2 waterFftWaveVector(vec2 gridIndex)
{
    const float tilePeriod = max(fftPush.texelWorldSize * float(WATER_FFT_N), 1.0e-3);
    return gridIndex * (WATER_FFT_K_SPAN / 1024.0) * (10.0 / tilePeriod);
}

// 确定性高斯对（谱的实虚部）：Box-Muller，按格点索引稳定 ⇒ 每帧同一组随机相位
vec2 waterFftGaussianPair(vec2 gridIndex)
{
    float unit1 = fract(sin(dot(gridIndex, vec2(12.9898, 78.233))) * 43758.5453);
    float unit2 = fract(sin(dot(gridIndex, vec2(39.3468, 11.1351))) * 24634.6345);
    float radius = sqrt(max(-2.0 * log(max(unit1, 1.0e-6)), 0.0));
    float angle = 2.0 * WATER_FFT_PI * unit2;
    return vec2(radius * cos(angle), radius * sin(angle));
}

// Phillips 谱：返回 h0(k)（复数振幅）。
// **2026-10-17 **：严格照 Tessendorf.glsl
//   ComputePhilipsSpectrum：A = 5500e-9·(1+3·rain)，V = 4+rain，g = 9.80665，
//   L = V²/g，wind = normalize(vec2(1,1))，P = A/k⁴·exp(−1/(k²L²))·(k̂·ŵ)²。
//   ComputeInitialWaveAmplitudes：h0 = (1/√2)(ξr + iξi)·√P。
// gauss 由调用方传入 —— 对 ±k 复用同一组 rand（ComputeWaveAmplitudes）。
vec2 waterFftPhillips(vec2 gridIndex, vec2 gauss)
{
    vec2 waveVector = waterFftWaveVector(gridIndex);
    float amplitude = length(waveVector);
    if(amplitude < 1.0e-6)
    {
        return vec2(0.0);
    }

    // 2026-11-21 统一风场：风向改由宿主 push 下发（与云/雾同一 windParams.x 角度）。
    // 出厂 = Tessendorf 原档 normalize(vec2(1,1))；|push| < 0.5（旧 DLL）逐位回落。
    // 两级 cascade 本就共用这一个谱函数 ⇒ 同向约束天然满足（见 water_wave_field.glsl
    // 顶部"两级必须同向才是同一片海"的注释）。谱形/权重不动（铁律 4）。
    vec2 wind = vec2(fftPush.windDirX, fftPush.windDirY);
    if(dot(wind, wind) < 0.25)
    {
        wind = vec2(0.70710678, 0.70710678);
    }
    const float gravity = 9.80665;
    float spectrumA = 5500.0e-9 * (1.0 + 3.0 * fftPush.rainStrength);
    float windVelocity = 4.0 + fftPush.rainStrength;
    float largestWave = (windVelocity * windVelocity) / gravity;
    float alignment = dot(waveVector / amplitude, wind);
    float spectrum = spectrumA /
        (amplitude * amplitude * amplitude * amplitude) *
        exp(-1.0 / ((amplitude * largestWave) * (amplitude * largestWave))) *
        (alignment * alignment);

    return inversesqrt(2.0) * gauss * sqrt(max(spectrum, 0.0));
}

// 演化后的频谱 h̃(k,t)（第 1 趟写入的就是它）：
//   h̃ = h0(k)·e^{iωt} + conj(h0(−k))·e^{−iωt}，ω = √(g|k|)。
// ComputeWaveAmplitudes：±k 复用同一组 gauss。
vec2 waterFftEvolvedSpectrum(vec2 gridIndex)
{
    if(length(gridIndex) < fftPush.minWaveRadius)
    {
        return vec2(0.0);
    }

    vec2 waveVector = waterFftWaveVector(gridIndex);
    float omega = sqrt(9.80665 * length(waveVector));

    vec2 gauss = waterFftGaussianPair(gridIndex);
    vec2 positive = waterFftPhillips(gridIndex, gauss);
    vec2 negative = waterFftPhillips(-gridIndex, gauss);

    float cosine = cos(omega * fftPush.timeSeconds);
    float sine = sin(omega * fftPush.timeSeconds);

    vec2 forwardPhase = vec2(cosine, sine);
    vec2 backwardPhase = vec2(cosine, -sine);
    vec2 negativeConjugate = vec2(negative.x, -negative.y);

    return waterFftComplexMul(positive, forwardPhase) +
           waterFftComplexMul(negativeConjugate, backwardPhase);
}

vec2 waterFftWindDir()
{
    vec2 wind = vec2(fftPush.windDirX, fftPush.windDirY);
    if(dot(wind, wind) < 0.25)
    {
        return vec2(0.70710678, 0.70710678);
    }
    return normalize(wind);
}

// ===========================================================================
// WaveShape 1: HPWater Liquid-Glass Smooth Waves (32m base / 16m detail, zero grit)
// WaveShape 2: JONSWAP + TMA Physical Ocean/Lake Spectrum (32m base / 16m detail)
// ===========================================================================
vec2 waterFftHpLiquidH0(vec2 gridIndex, float tilePeriod, bool isDetail, vec2 gauss)
{
    const float mR = length(gridIndex);
    if(mR < 1.0e-4)
    {
        return vec2(0.0);
    }

    const float rain = clamp(fftPush.rainStrength, 0.0, 1.0);
    const float lambda = tilePeriod / mR;
    const float kPhys = (2.0 * WATER_FFT_PI) / max(lambda, 1.0e-4);

    // Smooth log-normal liquid-glass bands:
    // Base (32m): rounded rolling swells ~5.5m, clean cutoff below 1.8m.
    // Detail (16m): glossy liquid cells ~1.65m (ideal honeycomb caustic lenses!),
    //               strict cutoff below 0.82m -> zero sandpaper/plastic-wrap grit.
    float band;
    float cut;
    float gain;
    if(!isDetail)
    {
        const float u = log(max(lambda, 1.0e-4) / 4.8) / 0.56;
        band = exp(-u * u);
        cut = exp(-pow(1.6 / max(lambda, 1.0e-4), 4.0));
        // 标定：经 amp(0.65..1.0) * totalGain(0.62) * styleScale(0.8..1.0) 后可见法线 RMS ~11°..18°
        gain = 0.0110 * (1.0 + 1.4 * rain);
    }
    else
    {
        const float u = log(max(lambda, 1.0e-4) / 1.40) / 0.50;
        band = exp(-u * u);
        cut = exp(-pow(0.58 / max(lambda, 1.0e-4), 4.0));
        gain = 0.0042 * (1.0 + 1.5 * rain);
    }

    const vec2 wind = waterFftWindDir();
    const float cosT = dot(gridIndex / mR, wind);
    const float align2 = cosT * cosT;
    // Soft wind stretch + natural cross-wave curvature for crisp rounded cells
    const float dirSpread = (0.42 + 0.58 * align2) * ((cosT >= 0.0) ? 1.18 : 0.55);
    const float dk = (2.0 * WATER_FFT_PI) / max(tilePeriod, 1.0e-3);
    const float spectrum = (band * cut * dirSpread / max(kPhys * kPhys, 1.0e-4)) * (dk * dk) * gain;
    return inversesqrt(2.0) * gauss * sqrt(max(spectrum, 0.0));
}

vec2 waterFftJonswapTmaH0(vec2 gridIndex, float tilePeriod, bool isDetail, vec2 gauss)
{
    const float mR = length(gridIndex);
    if(mR < 1.0e-4)
    {
        return vec2(0.0);
    }

    const float g = 9.80665;
    const float rain = clamp(fftPush.rainStrength, 0.0, 1.0);
    const float lambda = tilePeriod / mR;
    const float kPhys = (2.0 * WATER_FFT_PI) / max(lambda, 1.0e-4);

    // Finite-depth (h = 12m) TMA gravity-capillary dispersion
    const float h = 12.0;
    const float kh = min(kPhys * h, 20.0);
    const float th = tanh(kh);
    const float cap = 0.000074 * (kPhys * kPhys) / g;
    const float omega = sqrt(g * kPhys * th * (1.0 + cap));

    // Peak wavelength ~6.4m on 32m tile (scales with rain)
    const float lamP = 6.4 * (1.0 + 0.18 * rain);
    const float kp = (2.0 * WATER_FFT_PI) / lamP;
    const float omegaP = sqrt(g * kp * tanh(min(kp * h, 20.0)));

    // JONSWAP peak enhancement (gamma = 3.3)
    const float sigma = (omega <= omegaP) ? 0.07 : 0.09;
    const float dOm = (omega - omegaP) / max(sigma * omegaP, 1.0e-4);
    const float peakExp = exp(-0.5 * dOm * dOm);
    const float gamma = 3.3;
    const float alpha = 0.0081 * (1.0 + 1.8 * rain);
    const float ratio = omegaP / max(omega, 1.0e-4);
    const float ratio2 = ratio * ratio;
    const float om2 = omega * omega;
    float sOmega = (alpha * g * g / max(om2 * om2 * omega, 1.0e-6)) *
        exp(-1.25 * ratio2 * ratio2) * pow(gamma, peakExp);

    // TMA Kitaigorodskii shallow-water factor
    const float wh = omega * sqrt(h / g);
    float phi = 1.0;
    if(wh <= 1.0)
    {
        phi = 0.5 * wh * wh;
    }
    else if(wh < 2.0)
    {
        const float t = 2.0 - wh;
        phi = 1.0 - 0.5 * t * t;
    }
    sOmega *= phi;

    // Discrete 2D k-space Jacobian: S(k) = S(omega) * (domega/dk) / k * dk^2
    const float dk = (2.0 * WATER_FFT_PI) / max(tilePeriod, 1.0e-3);
    const float dwdK = 0.5 * omega / max(kPhys, 1.0e-4);

    // Hasselmann-Mitsuyasu directional spreading + cross-swell
    const vec2 wind = waterFftWindDir();
    const float cosT = dot(gridIndex / mR, wind);
    const float cosHalf = sqrt(max(0.5 * (1.0 + cosT), 0.0));
    const float highFrac = clamp((2.2 - lambda) / 1.6, 0.0, 1.0);
    const float sExp = mix(4.2, 1.4, highFrac);
    const float crossBase = max(1.0 - cosHalf * cosHalf, 0.0);
    const float dirSpread = pow(max(cosHalf, 1.0e-4), 2.0 * sExp) * 1.45 +
        0.16 * (crossBase * crossBase);

    const float minLambda = isDetail ? 0.55 : 1.20;
    const float microDamp = exp(-pow(minLambda / max(lambda, 1.0e-4), 3.2));
    const float rFrac = mR / (float(WATER_FFT_N) * 0.5);
    const float nyqRoll = exp(-pow(rFrac / 0.68, 4.0));
    const float cal = isDetail ? 12.0 : 6.2;

    const float spectrum = sOmega * (dwdK / max(kPhys, 1.0e-4)) * (dk * dk) *
        dirSpread * microDamp * nyqRoll * cal;
    return inversesqrt(2.0) * gauss * sqrt(max(spectrum, 0.0));
}

vec2 waterFftClassicEnhancedEvolvedH(vec2 gridIndex)
{
    if(length(gridIndex) < fftPush.minWaveRadius)
    {
        return vec2(0.0);
    }

    const bool isDetail = (fftPush.minWaveRadius > 0.5);
    const float tilePeriod = max(fftPush.texelWorldSize * float(WATER_FFT_N), 1.0e-3);
    const vec2 gauss = waterFftGaussianPair(gridIndex);

    const float kPhys = length(gridIndex) * ((2.0 * WATER_FFT_PI) / tilePeriod);
    const float th = tanh(min(kPhys * 12.0, 20.0));
    const float cap = 0.000074 * (kPhys * kPhys) / 9.80665;
    float omega = sqrt(9.80665 * kPhys * th * (1.0 + cap));

    vec2 pos;
    vec2 neg;
    if(fftPush.waveShape == 2)
    {
        pos = waterFftJonswapTmaH0(gridIndex, tilePeriod, isDetail, gauss);
        neg = waterFftJonswapTmaH0(-gridIndex, tilePeriod, isDetail, gauss);
    }
    else
    {
        omega *= 0.78;
        pos = waterFftHpLiquidH0(gridIndex, tilePeriod, isDetail, gauss);
        neg = waterFftHpLiquidH0(-gridIndex, tilePeriod, isDetail, gauss);
    }

    const float phase = omega * fftPush.timeSeconds;
    const float c = cos(phase);
    const float s = sin(phase);
    return waterFftComplexMul(pos, vec2(c, -s)) +
           waterFftComplexMul(vec2(neg.x, -neg.y), vec2(c, s));
}

vec2 waterFftClassicEnhancedPackedSpectrum(vec2 gridIndex, bool jacobianPass)
{
    const float tilePeriod = max(fftPush.texelWorldSize * float(WATER_FFT_N), 1.0e-3);
    const vec2 kPhys = gridIndex * ((2.0 * WATER_FFT_PI) / tilePeriod);
    const float k = length(kPhys);
    if(k < 1.0e-6)
    {
        return vec2(0.0);
    }

    const vec2 h = waterFftClassicEnhancedEvolvedH(gridIndex);
    if(!jacobianPass)
    {
        // Pack exact slopes: Sx + i * Sz
        return vec2(
            -kPhys.x * h.y - kPhys.y * h.x,
             kPhys.x * h.x - kPhys.y * h.y
        );
    }
    // Pack horizontal Jacobian: Jxx + i * Jzz where Jxx = -(kx^2 / k)*h, Jzz = -(kz^2 / k)*h
    const float cxx = -(kPhys.x * kPhys.x) / k;
    const float czz = -(kPhys.y * kPhys.y) / k;
    return vec2(
        cxx * h.x - czz * h.y,
        cxx * h.y + czz * h.x
    );
}

#endif
