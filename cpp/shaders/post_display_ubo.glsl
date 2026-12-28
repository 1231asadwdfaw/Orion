// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// post_display_ubo.glsl —— PostDisplayUbo（std140，binding 5）的唯一定义。
//
// 消费者：rr_display_post.comp（显示变换 + 胶片颗粒）与 rr_camera_fx.comp
// （景深 / 运动模糊 / 色差 / 热浪 / 雨镜 / 光晕 / 污渍）。两个 pass 用同一个
// 宿主缓冲（g_postDisplayUboBuffer），绑定也统一在 binding 5。
// 与 C++ PostDisplayUbo 逐字节对应（OrionInternal.h，496 B）。
// 本文件不含 #version / local_size / main()；调用方需开启
// GL_GOOGLE_include_directive。

layout(binding = 5, set = 0, std140) uniform PostDisplayBlock
{
    vec4 exposureParams;    // x manualEV        y gainR        z gainG        w gainB
    vec4 wbColumn0;         // 白平衡 3×3 列主序（xyz），w = fusedLensFlareSunUv.x
    vec4 wbColumn1;         // w = fusedLensFlareSunUv.y
    vec4 wbColumn2;         // w = fusedLensFlareBaseFade（>0 时在 Display-Post 融合光晕）
    vec4 tonemapParams;     // x contrast        y saturation   z displayGamma w contrastCurve (0 legacy, 1 bounded)
    vec4 outputParams;      // x HDR 参考白 nit  y HDR 峰值 nit z 色域压缩    w 抖动倍率
    vec4 gradeBlackWhite;   // x blackPoint      y whitePoint   z gradeContrast w gradePivot
    vec4 gradeLift;         // x liftR           y liftG        z liftB        w todSunEl
    vec4 gradeGamma;        // x gammaR          y gammaG       z gammaB       w todEveningW
    vec4 gradeGain;         // x gainR           y gainG        z gainB        w todRain
    vec4 gradeSplitTone;    // x shadowHue       y shadowStrength z highlightHue w highlightStrength
    vec4 gradeAtmosA;       // x vibrance        y fade         z vignette     w vignetteRadius
    vec4 gradeAtmosB;       // x hueRotate       y tintGreen    z TOD flag or negative dry-overcast weight, w fusedBloomScale
    // 2026-12-06 原版视觉效果（Frame.cpp 逐帧填写）
    mat4 viewFxProjInverse; // 本帧投影逆矩阵（= CameraUBO.projInverse）
    vec4 viewFxFog;         // x 模式(0 无/1 岩浆/2 细雪/3 失明·黑暗) y 起点(格) z 终点(格) w 不透明度
    vec4 viewFxFogColor;    // rgb 原版雾色（显示码值） w 出水水膜剩余秒数
    vec4 viewFxLight;       // x 黑暗脉动        y Boss 压暗    zw 本帧 DLSS 抖动（渲染像素）
    // 2026-12-06 镜头与后处理效果
    mat4 viewFxViewInverse; // 本帧 viewInverse（相机 → 世界）
    mat4 viewFxPrevViewProj;// 上一帧 P·V（相机运动模糊重投影）
    vec4 camFxDof;          // x 景深 0..1  y 运动模糊 0..1  z 色差 0..1  w 热浪 0..1
    vec4 camFxLens;         // x 雨镜 0..1  y 光晕 0..1      z 污渍 0..1  w 胶片颗粒 0..1
    vec4 camFxAux;          // x 环境热浪因子   y 帧序号   z 时间(s)   w 自动对焦距离(m)
} post;
