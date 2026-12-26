# Orion

> **Orion**（RTX Orion）是一款面向 Minecraft Java 版（Fabric，`minecraft ~26.3`）的 **Vulkan 硬件光追模组与原生路径追踪后端**。它的定位是**高度路径追踪（heavily path-traced）渲染器，而非“100% 纯路径追踪”**：主世界近景几何、材质、局部光与阴影、玻璃、水体、间接光与体积介质以硬件光线追踪为主链，同时保留 Java 资产采集与图集构建、远景/LOD 光栅或专用求交辅助、部分屏幕空间体积合成与 HDR 后处理链。

[简体中文](#zh-top) | [English](#en-top)

> **本文档口径与代码基线（重要）**
>
> - 本 README 由对仓库**实际代码**（剥离注释后的 C++ / Java / GLSL 与构建脚本）逐模块审查后重写，**不以注释、旧 README 或文件名猜测功能是否生效**。所有默认开关数值以 `src/main/resources/rtx-settings.default.json`、Java 配置常量与 C++ 非注释分支为准；所有“默认启用”结论同时核对了**主帧录制调用点、条件编译宏与运行时门控条件**。
> - **当前本地仓库基线**：本地 `HEAD` 与远端 `origin/main` 已同步至提交 `dd7d832`（模组版本 `alpha-0.69`；工程审计基线数据采集于 `db87998`，随后 README 提交为 `21e00f2`、缺失依赖补齐提交为 `dd7d832`）。但**本地工作树存在大量未提交修改和新增未跟踪文件**。因此下文描述的是**本地当前工作树的完整实现**；凡是本地新增、尚未进入 `origin/main` 的内容，均明确标注 **`[本地未提交]`**。注意源码版本差异：本地未提交的 `NativeLod.cpp` 是 7 条神经管线的在线训练版本，而远端 `origin/main`（`dd7d832`）已提交的 `NativeLod.cpp` 仍是 3 条神经管线（`train`/`adam`/`infer`）的版本。远端在 shader 编译与工程规范上的问题，单列于 [工程现状与已知陷阱](#zh-engineering)。
> - 性能实测数据来自项目方在 **RTX 4070 Laptop** 上的既有基准记录（保留原测试口径），并非本次文档重测结果，详见 [性能实测与口径](#zh-perf)。

---

<a id="zh-top"></a>

## 中文目录

- [1. 项目概览与性能实测](#zh-overview)
- [2. 运行环境要求](#zh-requirements)
- [3. 总体架构与运行时加载链路](#zh-architecture)
- [4. Java 侧渲染接管、资产采集与设置 UI](#zh-java)
- [5. 帧调度与 K1 / K2 光追主链](#zh-pipeline)
- [6. 材质系统（PBR 图集、法线/POM、材质解算与内联复用）](#zh-material)
- [7. 加速结构：BLAS、OMM、Region 合并、TLAS 与风场几何](#zh-accel)
- [8. 直接光、VPT 局部光灯格、ReSTIR DI 与稀疏采样](#zh-direct)
- [9. 间接光 GI、多弹射与 SHaRC 辐射缓存](#zh-gi)
- [10. 玻璃、透明链路、玻璃链式遍历与玻璃反射焦散](#zh-glass)
- [11. 水体：FFT 波浪、物理相位、水下神经 3D LUT、水体焦散与雨涟漪](#zh-water)
- [12. 天空、Hillaire 大气散射、月光/星图/天体、卷云与空气透视](#zh-sky)
- [13. 雾、体积光、神经多次散射与 VolReSTIR](#zh-fog)
- [14. 体积云（默认关闭）与云神经地图/多次散射/时域/超分网络](#zh-cloud)
- [15. 内置远景 LOD 与哈希嵌入神经光追重建](#zh-lod)
- [16. 降噪、超分、帧生成：DLSS RR / SR、NRD 真实现状与未降噪输出](#zh-dlss)
- [17. 自动曝光、色调映射（ACES 2.0）、后处理与色彩管理](#zh-post)
- [18. 本地神经模型全表（代码核实：结构、UBO 字节数与默认生效状态）](#zh-nn)
- [19. 关键配置默认值速查表](#zh-defaults)
- [20. 构建、着色器部署与打包分发](#zh-build)
- [21. 工程现状、审计发现与已知陷阱](#zh-engineering)
- [22. 目录结构总览与许可证 / 第三方声明](#zh-layout)

### 中文技术索引

| 领域 | 对应章节 | 核心代码 / 着色器文件 | 默认状态（本地工作树） |
| --- | --- | --- | --- |
| PBR 材质 / 图集 / 法线 | [§6](#zh-material) | `material_resolve.glsl`、`material_resolve_glass.glsl`、`rgen_pbr_eval.glsl`、`rchit_helpers_atlas.glsl` | 启用（主材质在 `rt_test.rchit` 与 K2 内联分支求值） |
| POM 视差遮挡 | [§6](#zh-material) | `rchit_helpers_pom.glsl` | 启用，`pomDepth=0.03`、`pomSharp=True` |
| 金属/电介质/导体 Fresnel、粗糙度 LOD | [§6](#zh-material) | `rgen_pbr_eval.glsl`、`rt_test.rgen` | 启用，`glossyRoughLod=True`、`entityArmorMetal=True` |
| 植被风场 / 真次表面散射 / 熔岩 / 下界地表 | [§6](#zh-material) | `wind_common.glsl`、`rgen_local_sss.glsl`、`lava.glsl`、`nether_surface.glsl` | SSS 默认开（`trueSubsurfaceScattering=True`） |
| K1/K2 分腿与材质 inline/reuse | [§5](#zh-pipeline)、[§6](#zh-material) | `Sharc.cpp`、`rt_test.rgen`、`rt_k2_mat_resolve.comp` | `ORION_K2_SPLIT/SPLIT2/SPLIT3` 默认全开（`k2Four` 四腿模式），材质内联/复用开，callable 组关闭 |
| BLAS / OMM / Region 合并 | [§7](#zh-accel) | `As.cpp`、`Sections.cpp`、`WorldGeometry.cpp` | OMM 链路启用；Region 合并按 VRAM 水位与 4 帧稳定去抖自动构建 |
| 局部光 VPT 灯格 + RIS | [§8](#zh-direct) | `vpt_light_grid_common.glsl`、`rgen_local_lights.glsl`、`rt_test.rgen` | 启用，`localLightRisCandidates=16` |
| ReSTIR DI（时间/空间 reservoir 复用） | [§8](#zh-direct) | `rt_test.rgen`（reservoir tail）、`vpt_restir_spatial.comp`、`vpt_restir_inactive_carry.comp`、`vpt_k2_mega_compact.comp` | **默认关闭**（`directLightMode=0` 且四腿主阶段宏 `VPT_LOCAL_ENABLE_TEMPORAL_RESERVOIR=0`） |
| 稀疏采样掩码 | [§8](#zh-direct) | `Frame.cpp`、`rt_test.rgen` | 启用，`sparseRatePercent=30` |
| SHaRC 辐射缓存 + GI | [§9](#zh-gi) | `Sharc.cpp`、`sharc_ubo.glsl`、`sharc_enable.glsl` | 启用（`indirectMode=1`，低 8 位模式 3 = update+query），默认 2^20 条目，自适应 block |
| 玻璃 / 透明 / 链式命中 | [§10](#zh-glass) | `rt_test.rahit`、`glass_chain_common.glsl`、`material_resolve_glass.glsl` | 启用；专用玻璃 K1 变体 `k1GlassCode` |
| 硬核反射焦散 | [§10](#zh-glass) | `rgen_glass_reflection.glsl`、`Water.cpp` | 默认开，`materialReflectCausticStrength=2.0` |
| 水体 FFT 波浪 | [§11](#zh-water) | `Water.cpp`、`water_wave_field.glsl` | 默认开（`waterFftEnabled=True`），FFT 网格分辨率常量 `WATER_FFT_RESOLUTION=512` |
| 水体焦散（神经 resolve + HPWater 分支） | [§11](#zh-water) | `water_caustic_resolve.comp`、`water_caustic_mlp_common.glsl` | 默认开；默认波形 `waterFftWaveShape=0` 走神经 resolve（`evalWaterCausticMLP4`） |
| 水下体积光学（神经 3D LUT） | [§11](#zh-water) | `water_volume_lut.comp`、`water_volume_mlp_common.glsl` | 默认开；32×32×16 3D LUT 由 `evalWaterVolumeMLP4` 求值 |
| 雨涟漪 / 接地涟漪 | [§11](#zh-water)、[§6](#zh-material) | `rain_impacts.glsl`、`Water.cpp` | 启用，`rainRippleStrength=2.15`、`puddleRippleStrength=6.0` |
| Hillaire 大气 LUT / 动态天空 | [§12](#zh-sky) | `sky_hillaire_lut.glsl`、`sky_atmosphere.comp`、`Sky.cpp` | 启用；默认 `dynamicSkyCloudMode=1` 走 `skyHilEvaluateLightDynamic` 动态精确分支 |
| 高层卷云 | [§12](#zh-sky) | `sky_cirrus_sheet.glsl`（头文件已跟踪，shader 内引用它的改动未提交）、`rt_test.rmiss` 等 | 默认开（`cirrusEnabled=True`），独立设置子页 |
| 体积雾 Froxel + 地形遮挡 | [§13](#zh-fog) | `fog_froxel_light.comp`、`fog_screen_apply.comp` | 默认开（`fogEnabled=True`），4×4×4 线程组、1/4 下采样、深度 36 层 |
| 雾神经多次散射 | [§13](#zh-fog)、[§18](#zh-nn) | `fog_neural_mlp_common.glsl`（`evalFogMLP8`） | **默认开**（`fogNeuralMsStrength=1.5`，`nnBlend` 达 1.0） |
| VolReSTIR 体积光重采样 | [§13](#zh-fog) | `VolRestir.cpp`、`vol_restir*.comp`（6 阶段） | 默认开（`volumetricRestir=1`），与 K2 波次交错执行；有本地光或诊断模式时才激活 |
| 体积云与云神经链 | [§14](#zh-cloud) | `Clouds.cpp`、`cloud_neural_*.comp`、`volumetric_cloud_*.comp` | **默认关**（`cloudEnabled=False`）；开启后 4 个云神经 MLP 参与 |
| 内置 LOD 与在线训练神经光追 | [§15](#zh-lod) | `NativeLod.cpp`、`lod_neural_infer.comp`、`lod_neural_train.comp`、`lod_neural_adam.comp`、`lod_neural_common.glsl` | 配置默认开（`builtinLodEnabled=True`，`builtinLodDistanceChunks=256`，`builtinLodNeuralMode=3`），与 DH 远场互斥；本地工作树源码为 7 条神经管线（`NativeLod.cpp` 改动未提交，7 个 SPV 现已全部入库）；远端 HEAD 源码为 3 条神经管线版且其所需 3 个 SPV 均在库 |
| DLSS Ray Reconstruction | [§16](#zh-dlss) | `Frame.cpp`、`Nrd.cpp`、`PostFx.cpp` | **默认降噪路径**（`denoiserMode=0`），`rrMode=4`（`eUltraPerformance`），全档 Preset F |
| DLSS Super Resolution | [§16](#zh-dlss) | `Frame.cpp` | 默认 `upscalerMode=0` 时不独立走 SR；`upscalerMode=1` 且 `denoiserMode=0` 时启用 |
| NRD 全屏降噪档 | [§16](#zh-dlss) | `Nrd.cpp`、`Frame.cpp`、`RTXSettingsScreen.java` | **名存实亡**：代码与管线存在，但缺全屏降噪输入生产者，UI 标注“暂等同未降噪”，输出等同未降噪 |
| 关闭降噪原始输出 | [§16](#zh-dlss) | `Frame.cpp` | 支持（`denoiserMode=2`），输出未降噪 RT 结果，不回退原版光栅化 |
| 自动曝光（含神经直方图残差） | [§17](#zh-post)、[§18](#zh-nn) | `rr_ae_adapt.comp`、`ae_neural_mlp_common.glsl` | `RR_AE_NEURAL_RESIDUAL=1` 编译开启；AE 分支启用时执行 `evalAeResidualMLP4` |
| 色调映射 / ACES 2.0 / 色彩管理 | [§17](#zh-post) | `post_display_common.glsl`、`PostFx.cpp`（`aces2_bake_lut.comp`、`rr_display_post.comp`、`rr_local_tonemap.comp`） | `postTonemapMode=6`（`aces2DisplayLinear`），默认 SDR（`hdrEnabled=False`） |

### 中文模块文件索引

> 下表按职责列出主要文件。路径均在仓库内存在；标 `[未跟踪]` 的文件仅存在于本地磁盘、未被 Git 跟踪，见 [§21](#zh-engineering)。

#### C++ 原生后端（`cpp/backend/`）

| 文件 | 主要职责（以非注释代码为准） |
| --- | --- |
| `cpp/backend/Frame.cpp` | 主帧录制入口与总调度；相机 UBO 填充（`populateSkyModelParams`、`populateFogExtrasParams`、`populateHpParams` 等）；超分/降噪/未降噪分支选择；`traceK1K2` 调用；帧尾后处理与曝光提交 |
| `cpp/backend/Sharc.cpp` | K1/K2 SBT 构建（模块选择、5/6 组切换）、`traceK1K2` 多腿录制、材质 inline/reuse 与 `g_k2MatResolvePipeline`（`rt_k2_mat_resolve.comp`）调度、SHaRC 缓存参数与更新/查询模式编码（`sharcModeLane`） |
| `cpp/backend/Settings.cpp` | 环境变量与 GUI 覆盖层的开关仲裁（`directLightMode`、`k2DirectIndirectSplitEnabled` 等 `ORION_K2_*` 开关）、`populateSkyModelParams` / `populateFogExtrasParams` 参数填充 |
| `cpp/backend/OrionInternal.h` | 共享 C++ 常量、编译期优化开关（`k*Opt`）、Camera UBO 结构布局及 `static_assert` 偏移断言（如 `skyModelParams` @ 1728、`fogExtrasParams` @ 1376）、Region 槽区常量 |
| `cpp/backend/As.cpp` | 加速结构创建与构建（BLAS/TLAS、Opacity Micromaps 相关管线与构建逻辑） |
| `cpp/backend/Sections.cpp` | 区块/段几何驻留、段级槽位管理、Region 槽位 10 帧最小年龄退休检查（`kRegionSlotMinAgeFrames`） |
| `cpp/backend/WorldGeometry.cpp` | 世界几何管理、Region BLAS 分组与合并构建调度、VRAM 水位构建/淘汰阈值、压缩池与去抖逻辑 |
| `cpp/backend/Geometry.cpp` | 几何上传、顶点/索引缓冲与场景实例脏标记维护 |
| `cpp/backend/FarVoxelRt.cpp` | 远景体素/远场光追辅助与区域光源上限控制（`kMaxRegions=16384`、`kMaxLightsPerRegion=192`） |
| `cpp/backend/NativeLod.cpp` | 内置远景 LOD 光追与神经辐射后端（`orionBuiltinLodActive` 门控；本地未提交工作树代码为 `lod_neural_*` 7 管线创建与 `recordLodDirectCapture` 教师捕获，远端 HEAD 源码为 3 管线 `train/adam/infer` 版本；JNI `setOrionLodNeuralMode`） |
| `cpp/backend/Water.cpp` | FFT 海面/水体模拟（`waterFft*` 参数）、水体焦散波面图与 resolve pass（`recordWaterCausticMap`、`g_waterCausticResolvePipeline`）、水面反射间隔与雨涟漪参数 |
| `cpp/backend/Sky.cpp` | 天空大气 LUT 与参数计算（`skyModelParams` 动态模式分支、`atmoParams0/1/2` 填充、天气驱动大气因子） |
| `cpp/backend/Clouds.cpp` | 体积云与雾相关计算管线创建/录制（`recordCloudNcMap`、`recordCloudNcMsCache` 等云神经 pass、`fog_froxel_composite`、`god_ray_composite` 合成 pass） |
| `cpp/backend/VolRestir.cpp` | VolReSTIR 体积光重采样管线创建与 6 阶段状态机（`recordVolumeRestirWaveStage` 0–5，支持 `kVOL_RESTIR_K2_WAVE_OVERLAP_OPT=true` 与 K2 交错）与屏幕合成 |
| `cpp/backend/Vli.cpp` | VPT 局部光灯格/可见性数据维护、`vpt_restir_spatial.comp`（`g_vptRestirSpatialPipeline`）与 `vpt_restir_inactive_carry.comp` 空间复用管线创建和录制门控 |
| `cpp/backend/Nrd.cpp` | DLSS RR / NRD 管线与描述符管理（含全屏 NRD 合成 `rt_nrd_composite.comp` 与局部 DI NRD 代码；全屏 NRD 输入链未接通） |
| `cpp/backend/PostFx.cpp` | 后处理链录制（`rr_local_tonemap.comp`、`rr_display_post.comp`、`bloom_composite.comp`、ACES2 LUT 烘焙 `aces2_bake_lut.comp`）与色彩管理 UBO |
| `cpp/backend/State.cpp` | 全局原子配置状态与 Vulkan 句柄集中定义（如 `g_directLightModeOverride{0}`） |
| `cpp/backend/Memory.cpp` | 显存分配、UBO/资源镜像上传与同步辅助 |
| `cpp/backend/Platform.cpp` | Windows 运行时路径解析（`GetRTXBackendDirectory`、`ResolveRTXRuntimePath`）、可选外部模块 `RTXMFG.dll` 探测（`LoadMfgUnlockModuleIfPresent`） |
| `cpp/backend/Shaders.cpp` | SPV 二进制加载（`loadSpv` 校验 `0x07230203` magic、记录内容哈希）与非 SPV 资源加载（`loadBinaryFile`） |
| `cpp/backend/JniSettings.cpp` | JNI 设置下发与范围校验（如 `giBounces` 0..8、`directLightMode` override 写入） |
| `cpp/backend/RtPipeline.cpp` | 光线追踪管线与 SBT 通用构建（含 callable 阶段标志位处理） |
| `cpp/CMakeLists.txt` | 原生构建脚本（注意：引用仓库中不存在的 `cpp/tools/precache/main.cpp` 与未跟踪 `cpp/deps/NRD` / `streamline`，不能直接干净 clone 编原生） |

#### Java 前端（编译源集 `src/main/java` + `src/client/java`，共 162 个 `.java`）

| 文件 / 路径 | 主要职责 |
| --- | --- |
| `src/main/java/com/example/ExampleMod.java` | Fabric 主入口（24 行模板级入口） |
| `src/client/java/com/example/client/ExampleModClient.java` | 客户端入口（`fabric.mod.json` 的 `client` entrypoint，约 1.5 KB 引导类） |
| `src/client/java/com/example/vulkan/NativeVulkan.java` | JNI 桥与 native 库加载：把 `natives/windows` 下 `.dll` 平铺释放到 `gameDir`、把 `shaders` 释放到 `gameDir/shaders`，然后 `System.load(gameDir/rtx_backend.dll)`；配置下发 JNI 方法 |
| `src/main/java/com/example/client/config/RTXSettingsConfig.java` | 配置持久化与运行时默认值/范围归一（Gson 字段映射、兼容别名如 `dynamicSkyCloudMode` 兼容 `udsSkyCloudMode`） |
| `src/main/java/com/example/client/config/SkyPreset.java` | 天空预设枚举/定义 `[本地未提交，未跟踪]` |
| `src/client/java/com/example/client/gui/RTXSettingsScreen.java` | 设置界面：Hub 与 6 个主页面 + 8 个高级子页面，控件标签与实际门控状态（如 NRD 文案“NRD（实验，暂等同未降噪）”） |
| `src/client/java/com/example/client/access/PBRAtlasStorage.java` | PBR 图集存储访问接口（真实编译源集内版本；注意 `src/client/access/` 下有同名同包旧副本不参与编译） |
| `src/client/java/com/example/client/mixin/TextureAtlasPBRMixin.java` | 原版纹理图集织入点，挂接 PBR 贴图捕获 |
| `src/client/java/com/example/client/mixin/VulkanRenderPassAtlasHijackMixin.java` | 渲染通道/图集挂接织入点 |
| `src/client/java/com/example/client/AtlasPbrAnimation.java` | PBR 材质动画贴图帧处理 |
| `src/client/java/com/example/client/ItemEquipmentPbr.java` | 物品/装备材质 PBR 属性处理 |
| `src/client/java/com/example/client/TerrainTakeover.java` | 地形渲染接管与光追场景提交衔接 |
| `src/client/java/com/example/client/EntityRtCapture.java` | 实体光追几何/变换采集（体积最大的客户端采集类之一） |
| `src/client/java/com/example/client/ParticleRtCapture.java` | 粒子光追采集 |
| `src/client/java/com/example/client/DynamicLightCapture.java` | 动态光源采集（火把、手持物、方块发光等） |
| `src/client/java/com/example/client/ModLampShapes.java` | 模组灯具形状信息（配合 `mod_lamp.glsl` 灯具解析） |
| `src/client/java/com/example/client/WaterEntityWakes.java` | 实体入水尾迹/扰动输入 |
| `src/client/java/com/example/client/lod/OrionLodBlockAtlas.java` | 远景 LOD 方块材质图集构建 |
| `src/client/java/com/example/client/SkyCycle.java` | 天空昼夜循环辅助 `[本地未提交，未跟踪]` |
| `src/client/java/com/example/client/SkySettings.java` | 天空辅助设置 `[本地未提交，未跟踪]` |
| `src/client/java/com/example/client/RtSubmitCollector.java` | 光追提交收集器 |

#### 核心着色器与头文件（`cpp/shaders/`）

| 文件 | 类型 / 角色 |
| --- | --- |
| `cpp/shaders/rt_test.rgen` | 光追主 raygen 源（含 52 个顶层 include，如 `material_resolve`、`sharc_*`、`vpt_light_grid_common`、`rgen_pbr_eval`、`rgen_local_lights`、`sky_hillaire_lut` 等，以及非注释的 VPT reservoir tail 代码）；变体经宏派生出多个 K1/K2/SHaRC SPV |
| `cpp/shaders/rgen_main_body.glsl` | `rt_test.rgen` 的主函数主体实现（`WaterTransmissionInfo` 等水体透射类型引用位于其约 2914 行（HEAD）/ 3054 行（本地），受宏门控） |
| `cpp/shaders/rgen_trace_state.glsl`、`rgen_trace_helpers.glsl`、`rgen_rng.glsl` | 路径追踪状态机、射线追踪辅助、随机数生成 |
| `cpp/shaders/rt_test.rchit` | 主最近命中着色器（入口文件 507 行；include `material_resolve.glsl`、`rchit_helpers_*`、`glass_tint_common`、`lod_coverage` 等，自身不含 `traceRayEXT` 调用） |
| `cpp/shaders/rt_test.rahit` | 主任意命中/透明度过滤着色器（入口文件约 1,568 行，含 17 处非注释 `ignoreIntersectionEXT`；负责 alpha 裁剪、玻璃过滤、风场位移一致性与 `lod_coverage`） |
| `cpp/shaders/rt_test.rmiss` | Miss 着色器（天空散射 LUT、星图 `star_map_common`、极光 `aurora_common`、卷云 `sky_cirrus_sheet`（部分分支门控）、末地天空 `end_sky_common`） |
| `cpp/shaders/rt_test_material.rcall` | callable 材质着色器源码（编译为 `rt_test_material.spv`；另有 `rt_test_material_stub.rcall`） |
| `cpp/shaders/rt_displaced.rint` | 求交/位移着色器源码（`.rint` 后缀；`ci/check_shaders.py` 的 `STAGE` 表未收录该后缀，导致 CI 直接跳过其编译验证） |

---

<a id="zh-overview"></a>

## 1. 项目概览与性能实测

Orion 将 Minecraft 的地形、实体、方块贴图与光源信息从 Java 侧采集到原生 C++ Vulkan 后端，由 `VK_KHR_ray_tracing_pipeline` 硬件光追管线执行主光追，配合 Opacity Micromaps（OMM）、K1/K2 分腿渲染、SHaRC 路径空间辐射缓存、VPT 局部光灯格、Hillaire 大气散射 LUT、FFT 海面与 VolReSTIR 体积光重采样，并通过 Streamline 接入 DLSS Ray Reconstruction（DLSS RR）、DLSS Super Resolution 与帧生成/Reflex。

**主要实现概览（均已对照非注释代码核实）**：

1. **K1/K2 分腿光追与材质内联**：K1 负责主可见性与专用玻璃追踪，K2 负责直接光/水体/间接光等后续光路。默认环境变量未覆盖时 `ORION_K2_SPLIT`、`ORION_K2_SPLIT2`、`ORION_K2_SPLIT3` 均视为开启（`Settings.cpp` 中 `k2DirectIndirectSplitEnabled` / `k2ThreeSplitEnabled` / `k2FourSplitEnabled` 默认返回 `true`），因此 `k2Four = true`，SBT 装入 `rt_test_k2sunA`、`rt_test_k2water`、`rt_test_k2sunB`、`rt_test_k2loc_nee`、`rt_test_k2loc_glossy`、`rt_test_k2i`（含对应 `_ser` 变体）六个 K2 阶段 raygen 模块；材质求值以 inline/reuse 方式分布在 K2 各腿与专用材质解析 compute（`rt_k2_mat_resolve.comp`）中，**默认不挂 callable 材质组**（`includeMaterialCallable = !k2Split` 为 `false`）。
2. **从材质到光路的完整 PBR 解算**：`material_resolve.glsl`（约 2700 行规模）与 `material_resolve_glass.glsl`（真实存在且被 `glass_chain_common.glsl`、`rchit_helpers_pom.glsl`、`rgen_transparent_primary.glsl` include）分工负责不透明/特殊材质与玻璃介质解算；支持 POM、风场法线/几何同步、真次表面散射、熔岩与下界表面分支、导体/电介质反射与粗糙度 LOD。
3. **OMM 与不透明像素过滤**：`As.cpp`、`Sections.cpp` 中有大量 Opacity Micromap 非注释实现，配合 `rt_test.rahit` 中的 17 处 `ignoreIntersectionEXT` 做透明裁剪/玻璃过滤。
4. **Region BLAS 合并**：在 `WorldGeometry.cpp` 中以 `kRegionShiftXZ=1`、`kRegionShiftY=2`（即区块坐标按 2×4×2 分组，对应 32×64×32 m 空间块）聚合 2–16 个成员段，受 VRAM 水位阈值（构建 0.845、淘汰 0.895）、4 帧稳定去抖、每帧构建上限（8 次 / 22 万三角形）与压缩池约束，槽位最低驻留年龄 10 帧。
5. **SHaRC 间接光缓存默认生效**：默认 `indirectMode=1` 使 SHaRC 低字节模式为 **3（update + query）**；默认哈希条目数 `1 << 20`（`sharcEntryCount()` 默认指数 20，可用环境变量 `ORION_SHARC_ENTRIES` 在 18–24 间调整），并启用稳定帧自适应 block 缩放。
6. **局部光 VPT 灯格 + RIS 默认生效，而 ReSTIR DI 时间/空间复用默认关闭**：代码里同时具备 RIS 候选采样、MIS 双策略以及 ReSTIR reservoir tail / 空间复用管线，但后文会给出证据说明为什么 `directLightMode=0` 下 reservoir 时间复用与空间复用 pass 均不跑。
7. **VolReSTIR 体积光与神经雾多次散射默认开启**：`volumetricRestir=1` 时 VolReSTIR 采用 6 阶段状态机与 K2 光追波次交错执行；雾的 `fogNeuralMsStrength=1.5` 使 `evalFogMLP8` 神经多次散射在默认配置下以 `nnBlend=1.0` 参与太阳多次散射能量计算（有地形/相机可见性门控与 NaN 保护）。
8. **水体 FFT、水下神经 3D LUT 与水体神经焦散默认生效**：`waterFftEnabled=True`（FFT 分辨率常量 `512`），水体焦散在默认波形 `waterFftWaveShape=0` 下走 `evalWaterCausticMLP4` 神经 resolve 分支，而非 HPWater À-trous 分支。
9. **Hillaire 大气散射替代 Bruneton 为主路径**：`sky_atmosphere.comp` 主路径使用 `sky_hillaire_lut.glsl` 的 Transmittance 与 Multi-Scatter LUT，且默认 `dynamicSkyCloudMode=1`（`skyModelParams[0]=1.0`）进入 `dynamicBuildSkyAtmoExact` / `skyHilEvaluateLightDynamic` 动态大气求值。静态大气神经 MLP `evalSkyAtmosphereMLP8` 只在非动态大气分支（`skyModelParams.x <= 0.5`）中编译保留——**默认不运行**。
10. **小型神经网络的执行条件**：代码中共有 9 套 GLSL MLP 权重（对应 10 个前向入口函数，FP16 打包权重）和 1 套 LOD 哈希嵌入 + MLP 神经场，合计 10 套独立参数模型。在默认配置下会执行的有：雾神经多次散射 `evalFogMLP8`、水体体积神经 LUT `evalWaterVolumeMLP4`、水体神经焦散 `evalWaterCausticMLP4`、自动曝光神经残差 `evalAeResidualMLP4`（AE 开启且有有效样本时）；内置 LOD 神经推理在远端 HEAD 的 3 管线代码下所需 3 个 SPV 均已在库（7 个神经 SPV 现也已全部入库；但本地 7 管线版的 `NativeLod.cpp` 改动尚未提交）；云链 4 个 MLP 只在开启体积云（`cloudEnabled=True`，默认关）后执行；天空静态 MLP `evalSkyAtmosphereMLP8` 只在非默认静态大气模式执行。详见 [§18](#zh-nn)。

<a id="zh-perf"></a>

### 性能实测（项目方既有基准口径）

| 项目 | 数值 / 口径 |
| --- | --- |
| 测试平台 | NVIDIA GeForce **RTX 4070 Laptop**（AD106，显存预算 7,180 MB，实测占用约 4,545 MB） |
| 基准场景输出 | 输出分辨率 **2122×1200**、渲染距离 **16 chunks**、**帧生成关闭** |
| 基准帧率 | **220 raw FPS**（未插帧原始帧） |
| 重灯城市整帧均值 | **8.33 ms**（该次记录内部 RT 调度分辨率为 **707×376**） |
| 内部 RT 调度分辨率说明 | 内部 RT 调度分辨率随超分档位/超分比变化（例如 707×376、707×400、1061×600 均有记录），不能把 DLSS 超分后的输出分辨率等同于 RT 射线追踪分辨率 |
| 定位说明 | 数据为特定版本、特定场景与设置下的历史实测记录；版本已演进至 `alpha-0.69`，实际帧率随场景复杂度、光源数量、天气、SHaRC 状态与超分设置变化 |

<a id="zh-requirements"></a>

## 2. 运行环境要求

以 `gradle.properties` 与 `src/main/resources/fabric.mod.json` 的非注释字段为准：

| 项目 | 要求 / 当前配置值 |
| --- | --- |
| Minecraft | `26.3`（`minecraft_version=26.3`，`fabric.mod.json` 声明 `"minecraft": "~26.3"`。注：本地目录名含 `26.2` 仅为历史文件夹名，构建目标已是 `26.3`） |
| Mod Loader | Fabric Loader `>= 0.19.5`（`loader_version=0.19.5`） |
| Java | `>= 25`（`fabric.mod.json` 声明 `"java": ">=25"`；`build.gradle` 中 `JavaCompile` 的 `options.release = 25`） |
| 模组版本 | `alpha-0.69`（`mod_version=alpha-0.69`） |
| 操作系统 / 架构 | Windows x64（原生后端 `rtx_backend.dll` 与 Streamline/DLSS DLL 均位于 `src/main/resources/natives/windows/`） |
| GPU 与驱动 | 支持 Vulkan 硬件光追（`VK_KHR_ray_tracing_pipeline`、`VK_KHR_acceleration_structure`，配合 `VK_KHR_ray_query` / OMM / SER `GL_EXT_shader_invocation_reorder` 等特性）的 NVIDIA RTX 显卡；默认 DLSS RR 路径依赖 NVIDIA Streamline 运行时 |
| 可选集成 | Distant Horizons（`orion.dh.mixins.json` 及 DH 门控插件，提供远场参数 `dhFarFieldParams` 等；`build.gradle` 通过 `libs/DistantHorizonsApi-7.2.0.jar` 或 `cpp/shaders/` 下的 `DistantHorizons-*.jar` fallback 以 `compileOnly` 引用）；Indigo 渲染接口兼容（`orion.indigo.mixins.json` 及门控插件） |

> **关于 `gradle.properties` 本机硬编码路径**：当前仓库把 `org.gradle.java.home=D:/RTX`、`org.gradle.installations.paths=D:/RTX,D:/GTX/jdks/jdk-25.0.4.1` 写进了 `gradle.properties`，且关闭了 JDK toolchain 自动检测。在没有 `D:/RTX` 的机器上直接 `./gradlew` 会因找不到指定 Java 安装而失败；`build.gradle` 还支持通过环境变量 `ORION_JDK26` 指定 JDK 26 编译器（仍以 `--release 25` 产出）。

<a id="zh-architecture"></a>

## 3. 总体架构与运行时加载链路

### 3.1 分层结构

```
Java 客户端（Fabric / Mixin）
 ├─ 入口：ExampleMod（main）/ ExampleModClient（client）
 ├─ 采集：TerrainTakeover、EntityRtCapture、ParticleRtCapture、DynamicLightCapture、
 │        AtlasPbrAnimation / TextureAtlasPBRMixin / PBRAtlasStorage（PBR 图集）
 └─ JNI 桥：src/client/java/com/example/vulkan/NativeVulkan.java
      │  静态初始化释放原生库与 shader，System.load(.../gameDir/rtx_backend.dll)
      ▼
原生 Vulkan 光追后端（cpp/backend/ → rtx_backend.dll）
 ├─ 设备与管线：Device.cpp、RtPipeline.cpp、Shaders.cpp、Sharc.cpp
 ├─ 加速结构与世界：As.cpp、Sections.cpp、WorldGeometry.cpp、Geometry.cpp、FarVoxelRt.cpp
 ├─ 帧录制主链：Frame.cpp → traceK1K2（Sharc.cpp）→ VolRestir 交错阶段 → 云/雾 pass
 ├─ 后处理与降噪：Nrd.cpp（RR / SR / 局部 NRD 代码）、PostFx.cpp（曝光、Tonemap、色彩管理）
 └─ 参数仲裁：Settings.cpp、JniSettings.cpp、State.cpp、OrionInternal.h（CameraUBO）
      ▼
外部运行时
 ├─ NVIDIA Streamline（sl.*.dll）与 DLSS（nvngx_dlss.dll、nvngx_dlssd.dll、nvngx_dlssg.dll 等）
 ├─ 可选外部文件 RTXMFG.dll（不在仓库中，缺失时仅提示 unlock inactive，不影响主流程）
 └─ 随包 Vulkan 运行时资源：gameDir/shaders/*.spv + 顶层 *.r8 / *.rgba8 / uds/*.bin
```

### 3.2 DLL 与着色器在运行时如何落盘与寻址

1. **JAR 内资源**：`src/main/resources/natives/windows/` 下跟踪 **18 个 DLL**（合计约 125.8 MB），包括 `rtx_backend.dll`（7,146,496 B ≈ 7.0 MB）以及 NVIDIA Streamline/DLSS 系列库（其中 `nvngx_dlss.dll` 约 56.2 MB、`nvngx_dlssd.dll` 约 46.1 MB）。JAR 还包含 `src/main/resources/shaders/` 下的运行时着色器与数据文件。
2. **`processResources` 与 `jar` 的过滤规则**：
   - 显式排除 `**/*.bak_*` 与资源根目录重复的 `rtx_backend.dll`（所以仓库里那些 `.spv.bak_pre_...`、`.json.bak_*` 只留在 Git 仓库中，**不会打进最终 JAR**）。
   - `rtxRuntimeShaderFiles` 清单递归过滤规则：文件名不以 `.` 开头、路径不含 `.bak`、不以 `_bak_pre_20261002b` 结尾，扩展名属于 `.spv`、`.bin`、`.rgba8`、`.r8`。
     - 在 **远端 HEAD（`db87998`）** 上：`src/main/resources/shaders` 有 175 个非点文件 `.spv`，加 4 个顶层数据文件与 3 个 UDS `.bin`，共 **182 个运行时清单文件**。
     - 在 **本地工作树** 上：顶层共 194 个 `.spv`（其中点文件 `.rahit.spv` 不入选），入选 **193 个 `.spv`** + 4 个数据文件（`blue_noise_128x128x64.r8`、`cloud_weather_nubis_512.rgba8`、`crest_foam.r8`、`lens_water.rgba8`）+ 3 个 UDS `.bin`（`uds_2d_pack_1024_rgba8.bin` 4 MB、`uds_cells_128x128x128_rgba8.bin` 8 MB、`uds_formation_256x256x128_rgba8.bin` 32 MB）= **200 个运行时清单文件**。
3. **`NativeVulkan` 释放规则**：启动时把 `natives/windows` 下所有 `.dll` **平铺释放到 `gameDir` 根目录**（`gameDir.resolve(fileName)`），把 shader 资源集释放到 **`gameDir/shaders`**，再 `System.load(gameDir/rtx_backend.dll)`。
4. **C++ 侧 `shaders/...` 路径解析**：`Platform.cpp` 的 `ResolveRTXRuntimePath` 将相对路径拼到后端 DLL 所在目录（`GetRTXBackendDirectory()`）后，因此 C++ 里的 `loadSpv("shaders/xxx.spv")` 实际读取的是 `gameDir/shaders/xxx.spv`。
5. **`loadSpv` 与二进制数据加载**：`Shaders.cpp` 的 `loadSpv` 校验 SPIR-V magic `0x07230203` 并记录内容哈希（供管线与计时反查）；蓝噪声等非 SPV 文件通过 `loadBinaryFile` 读取。

<a id="zh-java"></a>

## 4. Java 侧渲染接管、资产采集与设置 UI

### 4.1 源集真相与同名旧副本陷阱

- 参与编译的 Java 文件位于两个源集：
  - `src/main/java`：**4 个** `.java`（其中 `ExampleMod.java`、`mixin/ExampleMixin.java`、`client/config/RTXSettingsConfig.java` 已被 Git 跟踪；`client/config/SkyPreset.java` 是本地新增未跟踪文件 `[本地未提交]`）。
  - `src/client/java`：**158 个** `.java`（其中 155 个已被 Git 跟踪，`SkyCycle.java`、`SkySettings.java` 与 `mixin/TextFeatureRendererMixin.java` 3 个为本地新增未跟踪文件 `[本地未提交]`）。
  - 合计 **162 个参与编译的 Java 文件**（158 个已跟踪 + 4 个未跟踪）。
- 磁盘上 `src` 下共有 **165 个** `.java` 文件：多出来的 3 个是位于 `src/client/access/` 和 `src/client/gui/` 的**同名同包旧副本**，FQCN 与源集内文件完全相同、不在 Loom 源集中、不参与编译：
  - `src/client/access/PBRAtlasStorage.java`
  - `src/client/access/SpriteContentsExtension.java`
  - `src/client/gui/RTXSettingsScreen.java`
  - 修改 UI 或图集逻辑时必须改 `src/client/java/com/example/client/...` 下的真文件，改错目录不会生效。

### 4.2 Mixin 配置与门控插件

`fabric.mod.json` 声明 4 个 Mixin 配置（所有配置引用的类在代码审查中均存在）：

| 配置 | 环境 | 说明 |
| --- | --- | --- |
| `orion.mixins.json` | common（1 个 `mixins` 条目，0 个 `client` 条目） | 通用织入（含 `com.example.mixin.ExampleMixin`） |
| `orion.client.mixins.json` | client | 客户端核心织入（纹理图集、渲染通道、界面、帧循环等） |
| `orion.dh.mixins.json` | client | Distant Horizons 相关织入，配有门控插件（`DhMixinPlugin`），DH 不存在时不加载对应 Mixin |
| `orion.indigo.mixins.json` | client | Indigo 渲染 API 相关织入，配有门控插件（`IndigoMixinPlugin`） |

客户端入口 `ExampleModClient` 串联地形接管（`TerrainTakeover`）、实体/粒子采集（`EntityRtCapture`、`ParticleRtCapture`）、动态光源采集（`DynamicLightCapture`）、PBR 图集动画与捕获（`AtlasPbrAnimation`、`TextureAtlasPBRMixin`、`PBRAtlasStorage`）、帧预算控制（`FrameBudget`）和天气/天空状态同步（`ClientWeather`、`LevelPhaseProbe` 等）。

### 4.3 设置 UI 真实页面结构

`src/client/java/com/example/client/gui/RTXSettingsScreen.java` 中定义了 **1 个 Hub（`PAGE_HUB = -1`）+ 6 个主页面 + 8 个高级子页面**。经代码核对，**8 个高级子页面均通过 `addPageLink(...)` 实际挂载**（旧 README 写“7 子页”不准确）：

| 类别 | 常量与页号 | 界面标题（代码原文） |
| --- | --- | --- |
| Hub | `PAGE_HUB = -1` | 设置主页 / 导航入口 |
| 主页面 | `PAGE_UPSCALER = 0` | “性能与超分” |
| 主页面 | `PAGE_SKY = 2` | “天空与天体” |
| 主页面 | `PAGE_CLOUD = 3` | “体积云” |
| 主页面 | `PAGE_FOG = 4` | “天气与雾” |
| 主页面 | `PAGE_WATER = 6` | “水面与材质” |
| 主页面 | `PAGE_POST = 8` | “后处理” |
| 高级子页面 | `PAGE_ADV_UPSCALER = 20` | “高级性能” |
| 高级子页面 | `PAGE_ADV_SKY = 21` | “大气与月光” |
| 高级子页面 | `PAGE_CIRRUS = 22` | “高层卷云” |
| 高级子页面 | `PAGE_ADV_CLOUD = 23` | “云层动态与细节” |
| 高级子页面 | `PAGE_ADV_FOG = 24` | “雾与雨雪细节” |
| 高级子页面 | `PAGE_ADV_WATER = 25` | “波浪、材质与照明” |
| 高级子页面 | `PAGE_ADV_COLOR_GRADE = 27` | “调色预设与分级” |
| 高级子页面 | `PAGE_ADV_GATES = 28` | “实验与调试” |

降噪选项 UI 原文（`RTXSettingsScreen.java:1020` 附近）为 `DLSS RR` / `NRD（实验，暂等同未降噪）` / `关闭（未降噪原始输出）`——UI 文案本身就已经如实反映了 NRD 档当前的实际输出状态。体积光 ReSTIR 按钮文案为“体积光 ReSTIR”（绑定 `pendingVolumetricRestir`）。

<a id="zh-pipeline"></a>

## 5. 帧调度与 K1 / K2 光追主链

### 5.1 帧录制主链与参数填充

`Frame.cpp` 在帧首填充 `CameraUBO`（结构布局在 `OrionInternal.h` 中用 `offsetof` 静态断言锁死，例如 `fogExtrasParams` 偏移 1376、`skyModelParams` 偏移 1728），调用各参数组填充函数：

- `populateSkyModelParams(ubo->skyModelParams)`（`Settings.cpp`）：`params[0]` 由 `g_dynamicSkyCloudMode == 1` 决定（默认 1.0），`params[1]=0`，`params[2]=g_atmoNightAirglowScale`（默认 1.0），`params[3]=g_skyRainDim`。
- `populateFogExtrasParams(ubo->fogExtrasParams)`：`params[0]` 与 VolReSTIR 开关/云雾描述符就绪状态相关，`params[1]=g_fogGroundAnchorStrength`（默认 1.0），`params[2]=clamp(g_fogNeuralMsStrength, 0, 1.5)`（默认 **1.5**），`params[3]=g_fogTemporalJitterStrength`。
- `populateHpParams`、大气参数 `populateAtmoParams`（Rayleigh 倍数、Mie 密度与 G 各向异性、臭氧倍数、多次散射倍数、空气透视倍数、夜间气辉等）及稀疏采样参数 `sparseParams`。

### 5.2 K1 / K2 光追拓扑与分支

`traceK1K2` 实现在 `Sharc.cpp`，SBT 模块选择体现了真实的分腿架构：

| 分支条件 | SBT 中的 K2 模块 | 材质 callable 组 | 材质处理方式 |
| --- | --- | --- | --- |
| `k2Split=false`（`ORION_K2_SPLIT=0`） | `k2Variant`（`ORION_K2_VARIANT` 环境变量）选 `rt_test_k2_nocall.rgen.spv`（1）或 `rt_test_k2_inline.rgen.spv`（2），否则 `rt_test_k2_ser.rgen.spv` / `rt_test_k2.rgen.spv` | **有**（`groupCount = 6`，最后一组 `VK_SHADER_STAGE_CALLABLE_BIT_KHR`） | 加载 `rt_test_material.spv`（由 `rt_test_material.rcall` 编译）作为 callable 材质模块 |
| `k2Split=true` 且 `k2Three=false`（`ORION_K2_SPLIT2=0`） | 两腿：直接光腿 `rt_test_k2d_ser.rgen.spv` / `rt_test_k2d.rgen.spv`（管线 `g_k2dPipeline`）与间接腿 `rt_test_k2i_ser.rgen.spv` / `rt_test_k2i.rgen.spv`（`g_k2iPipeline`） | 无（`groupCount = 5`） | K2 内联材质（`ORION_K2_MATERIAL_INLINE` 等宏） |
| `k2Three=true` 且 `k2Four=false`（`ORION_K2_SPLIT3=0`） | 三腿：太阳腿 `rt_test_k2sun`（`_ser`）、局部光腿 `rt_test_k2loc`（`_ser`）与间接腿 `rt_test_k2i`（`_ser` / `rt_test_k2i.rgen.spv`） | 无 | 材质 inline/reuse + 材质解析 pass |
| **`k2Four=true`（默认，`ORION_K2_SPLIT` / `ORION_K2_SPLIT2` / `ORION_K2_SPLIT3` 全开）** | **六个 K2 阶段模块装入 SBT：`rt_test_k2sunA`、`rt_test_k2water`、`rt_test_k2sunB`、`rt_test_k2loc_nee`、`rt_test_k2loc_glossy`、`rt_test_k2i`**（索引 `mods[9]`、`mods[17]`、`mods[10]`、`mods[15]`、`mods[16]`、`mods[12]`） | **无**（`includeMaterialCallable=false`） | `ORION_K2_MATERIAL_INLINE` 与 `ORION_K2_CONSUMER_MAT_REUSE_ONLY` 宏编译材质内联/复用，并由 compute pass `rt_k2_mat_resolve.comp`（`g_k2MatResolvePipeline`，在 `Sharc.cpp` K2 录制段约 6584 行处 dispatch）配合 `vpt_k2_mega_compact.comp` 完成材质解析与压缩 |

其他 SBT 常驻模块（非注释 `loadSpv` 字面量证实）：主 raygen K1 系列（`rt_test_k1.rgen`、`rt_test_k1_primary.rgen`、专用玻璃 `rt_test_k1_glass` 对应模块 `k1GlassCode`）、最近命中 `rt_test.rchit`、K1 最近命中 `rt_test_k1.rchit` 与 `rt_test_k1_primary.rchit`、可见性哑命中 `rt_vis_dummy.rchit`、二级 GI 命中 `rt_secondary_gi.rchit`、主 miss `rt_test.rmiss` 与无云 miss `rt_test_nocloud.rmiss`、主任意命中 `rt_test.rahit` 及二级/半透明/二级半透明 `ahit` 系列。

**VolReSTIR 与 K2 的交错调度**：在 `kVOL_RESTIR_K2_WAVE_OVERLAP_OPT = true`（`VolRestir.cpp` 常量）时，K1/玻璃/云雾预处理之后，VolReSTIR 的 6 个阶段（`0` 初始采样 → `1` 时间复用 → `2` 空间复用 → `3` 可见性 → `4` 积分 → `5` 历史拷贝）通过 `recordVolumeRestirWaveStage(cmd, 0..5)` **穿插在 K2 各腿（水体、局部光 `trace-k2loc`、`k2i compose`）之间录制**，以隐藏计算延迟；非交错路径回退到顺序执行完整 `recordVolumeRestir` 链。

**SER（Shader Execution Reordering）**：默认配置 `serEnabled=True`。但注意 `ci/check_shaders.py` 在编译 SPV 时会探测当前工具链是否支持 `GL_EXT_shader_invocation_reorder`（SER）；本地 `check_shaders.py` 检查的是仓库里**预编译好的** SPV 能否从源码复编，而不是运行时直接加载新编源码——运行时始终加载 `gameDir/shaders` 下预编译的 SPV（含 `_ser` 后缀变体）。

<a id="zh-material"></a>

## 6. 材质系统（PBR 图集、法线/POM、材质解算与内联复用）

材质是 Orion 光追链的起点。代码中的材质系统分为 **Java 资产侧捕获与打包**、**命中/求交侧材质参数解算**、**K2 侧材质着色求值与复用** 三层。

### 6.1 Java 侧 PBR 资产捕获与图集

- `TextureAtlasPBRMixin` 织入原版方块/物品纹理图集（TextureAtlas）构建过程，`VulkanRenderPassAtlasHijackMixin` 在渲染通道层面做挂接。
- `src/client/java/com/example/client/access/PBRAtlasStorage.java`（真实编译版本位于 `src/client/java/com/example/client/access/`）持有捕获后的 PBR 贴图集合。原版贴图在资源包提供法线（`_n` / normal）与高光/材质参数（`_s` / specular）贴图时一并纳入图集；`AtlasPbrAnimation.java` 处理动画材质贴图帧，`ItemEquipmentPbr.java` 处理物品/装备（配合默认 `entityArmorMetal=True` 的金属护甲材质规则），`src/client/java/com/example/client/lod/OrionLodBlockAtlas.java` 为远景 LOD 构建方块图集。
- 原生侧通过 `loadSpv` 之外的二进制/纹理通道上传图集，着色器端使用 `rchit_helpers_atlas.glsl`、`glass_atlas_uv.glsl`、`glass_tint_common.glsl` 与 `transparent_profile_common.glsl` 做图集坐标换算、玻璃色调采样与透明材质档案查询。

### 6.2 表面材质解算入口与职责划分

`material_resolve.glsl` 与 `material_resolve_glass.glsl` **都存在且都在使用**，两者分工如下（纠正旧 README 及中间审查笔记中的混淆）：

- **`material_resolve.glsl`**（约 2,748 行）：被 `rt_test.rchit` 直接 `#include` 的主材质解算文件。自身顶层 include `wind_common.glsl`（风场位移/法线）、`lava.glsl`（熔岩自发光/流动材质）、`nether_surface.glsl`（下界特殊地表材质）。它负责从图集 UV、命中属性（`hit_payload.glsl`）和顶点属性还原基础色、法线、粗糙度、金属度、高光 F0、自发光与特殊表面类型标记。
- **`material_resolve_glass.glsl`**：被 `glass_chain_common.glsl`、`rchit_helpers_pom.glsl`、`rgen_transparent_primary.glsl` 三个文件 `#include` 的玻璃介质材质解算头文件，服务玻璃着色、玻璃 POM 辅助与透明主路径，并非孤儿文件。
- **`rgen_pbr_eval.glsl`**：K2 raygen 侧 PBR BRDF 求值头文件（被 `rt_test.rgen` include），在 K2 各腿内联计算微表面漫反射/镜面反射、GGX 相关项与材质参数解调。

### 6.3 POM 视差遮挡贴图

- 实现于 `rchit_helpers_pom.glsl`，由 `rt_test.rchit` 直接 include；`material_resolve_glass.glsl` 也被它引用，使玻璃/透明材质的相关 POM 分支可以共用参数。
- 默认参数（`rtx-settings.default.json`）：`pomDepth = 0.03`（视差深度尺度）、`pomSharp = True`（锐利视差采样模式）。

### 6.4 金属度 / 粗糙度 / 导体与电介质 Fresnel / 高光 LOD

- 在 `material_resolve.glsl`、`rgen_pbr_eval.glsl` 与 `rt_test.rgen` 中处理：非金属电介质走介电 Fresnel 与粗糙度控制镜面瓣，金属按基础色作为 F0 导体反射处理；实体护甲由 `entityArmorMetal=True` 默认赋予金属度规则。
- `glossyRoughLod = True`（默认）：根据射线距离/足迹对高粗糙度或高光材质做粗糙度 LOD 收敛，减少高光闪烁与走样。
- 命中后携带的结构体在 `hit_payload.glsl` 中定义，跨 K1 → K2 传递几何法线/着色法线、切向/位深/材质标识与命中位置等信息；材质去调制（material demodulation）在 SHaRC 查询与 GI 链中用于保留材质细节。

### 6.5 风场几何摇摆与植物材质

- `wind_common.glsl` 被 `rt_test.rahit`、`material_resolve.glsl` 等共同引用，保证 alpha 任意命中裁剪（`ignoreIntersectionEXT`）与材质解算看到的是**同一个风场位移后的位置/法线**（严丝合缝遮挡的前提）。
- `_deploy_stale_spv.py` 构建表中包含“批 4b 植物真几何摇摆：foliage split 顶点逐帧位移 compute”编译目标（独立无描述符、纯 push constant 的 compute pass），把植被顶点动画放在逐帧 compute 中更新，而不只依赖像素级法线扰动。
- 次表面散射：默认 `trueSubsurfaceScattering=True`，K2 侧局部次表面散射实现位于 `rgen_local_sss.glsl`。

### 6.6 发光体、熔岩与模组灯具

- 方块自发光/熔岩：`lava.glsl` 与 `material_resolve.glsl` 中的自发光项参与局部灯与 GI 采样；SHaRC 支持分离自发光（`SHARC_SEPARATE_EMISSIVE` 机制在 `SharcCommon.h` 的 `SharcHitData` 中定义，缓存命中时仍可单独计算材质自发光，改善动态灯光表现）。
- 模组灯具：`mod_lamp.glsl`（被 `rt_test.rgen` include）配合 Java 侧 `ModLampShapes.java` 识别模组灯具几何形状，作为局部光/VPT 灯格的光源候选。

<a id="zh-accel"></a>

## 7. 加速结构：BLAS、OMM、Region 合并、TLAS 与风场几何

### 7.1 BLAS、TLAS 与 Opacity Micromaps（OMM）

- 构建代码位于 `As.cpp` 与 `Sections.cpp`，设备特性启用见 `Device.cpp`（非注释 OMM/micromap 相关引用：`As.cpp` 76 处、`Sections.cpp` 83 处、`OrionInternal.h` 76 处、`WorldGeometry.cpp` 13 处）。
- OMM 在硬件加速结构层表达三角形子图元的不透明/透明/未知状态，把大量 alpha 裁剪几何的过滤成本从软件任意命中降到硬件微图遍历；对仍需精确判断的像素/几何，由 `rt_test.rahit` 的 `ignoreIntersectionEXT`（非注释出现 17 次）继续完成 alpha 测试与玻璃链式过滤。
- 顶点地址槽位（`SECTION_VERTEX_32B=1` 的 32 字节顶点位宽格式）上限为 `SECTION_VERTEX_ADDRESS_SLOT_LIMIT = 1u << 18`（**262,144** 槽），其中 Region 专用槽区起始 `REGION_BLAS_SLOT_BASE = 196,608`，每 Region 占用 `REGION_BLAS_BLOCK_SLOTS = 16` 个槽，因此专用区最多容纳 `REGION_BLAS_MAX_BLOCKS = (262144 - 196608) / 16 = 4,096` 个 Region 块（对应地址槽区间 `[196608, 262143]`）。

### 7.2 Region BLAS 合并引擎（`WorldGeometry.cpp`）

以下常量均直接取自 `WorldGeometry.cpp` 非注释代码：

| 常量 | 代码值 | 作用 |
| --- | --- | --- |
| `kRegionShiftXZ` / `kRegionShiftY` | `1u` / `2u` | 区块坐标按 X/Z 除以 2、Y 除以 4 分组，即每个 Region 覆盖 **2×4×2 个区块段（32×64×32 m）** |
| `kRegionMinMembers` / `kRegionMaxMembers` | `2u` / `16u`（= `REGION_BLAS_BLOCK_SLOTS`） | 每个 Region 合并 **2 到 16** 个成员段；Region 合并引用成员已驻留显存的几何地址（`vertexAddress` 级复用），无需把顶点重新拷贝一份 |
| `kRegionStableDebounceFrames` | `4u` | 段几何稳定 **4 帧** 才触发合并/唤醒构建，避免频繁重建 |
| `kMaxRegionBuildsPerFrame` / `kMaxRegionBuildTrisPerFrame` | `8u` / `220000u` | 每帧最多发起 **8 次** Region BLAS 构建，且总构建三角形数预算 **220,000** |
| `kRegionBlasBuildVramCeiling` / `kRegionBlasEvictVramCeiling` | `0.845` / `0.895` | VRAM 占用比低于 84.5% 才新建 Region BLAS，高于 89.5% 触发淘汰（带迟滞区间防抖动） |
| `kRegionCompactPoolSize` / `kRegionCompactMaxPending` / `kMaxRegionCompactionsPerFrame` | `64u` / `32u` / `8u` | BLAS 压缩（compaction）查询池大小 64、在途上限 32、每帧最多执行 8 次压缩 |
| `kRegionSlotMinAgeFrames`（`Sections.cpp`） | `10u` | Region 槽位退役最低年龄 **10 帧**（`retireFrame + 10 <= 当前帧序号` 才回收），保护在途 GPU 命令 |

该机制将世界数万段几何中的静态邻近段聚合成更少的 Region 实例参与 TLAS（项目历史记录中可将约 2,400+ 实例压到约 350–500，具体数值随场景变化），配合 `contentSerial` 内容序列号校核几何更新。

### 7.3 远景与外部几何源

- `FarVoxelRt.cpp` 提供远景体素/远场光追辅助，定义 `kMaxRegions = 16384`、`kMaxLightsPerRegion = 192`。
- Distant Horizons 集成：`Frame.cpp` 填充 `dhFarFieldParams`（DH 纹理是否可用、远场矩阵是否可用、近远裁剪面）与 `dhFarFieldInvMvp`/`dhFarFieldMvp` 矩阵，以及 `dhFarFieldLight` 远场光照模式/强度参数（默认强度 `0.65`、增益 `1.0`）。`Shadow.cpp` 在 DH 远场模式启用且未走光栅 LOD 时调整阴影分支。
- 注意：`src/main/resources/shaders/dh_lod_raster.comp.spv` 在远端仓库中作为预编译 SPV 存在，但远端 `cpp/shaders` 下**没有对应的 `dh_lod_raster.comp` 源码**（属于历史孤儿产物，CI 的 `check_shaders.py` 也因此报“源码不存在”）。

<a id="zh-direct"></a>

## 8. 直接光、VPT 局部光灯格、ReSTIR DI 与稀疏采样

### 8.1 太阳/月亮阴影与直接光 NEE

- `sun_shadow.glsl`（被 `rt_test.rgen` include）负责太阳光影追踪与采样；`sunShadowSamples = 1`（默认每像素 1 个太阳阴影采样，配合时域/空间复用与降噪器收敛）。
- 太阳能见度在 `rgen_sun_lighting.glsl` 等 K2 模块中计算；VPT 模块在 `Sky.cpp` 中根据 `skyModelParams[0]`（动态天空模式）调整太阳/月亮方向与辐射权重。

### 8.2 局部光采集与 VPT 灯格

- Java 侧 `DynamicLightCapture.java` 采集点光源/方块发光，`ModLampShapes.java` 与 `mod_lamp.glsl` 提供模组灯形状；C++ 侧 `g_localLightGpuCount` 记录 GPU 局部光数量（这个计数也直接门控 VolReSTIR 是否在零局部光时跳过）。
- 空间 VPT 局部光灯格在 `rt_test.rgen` 的 `evaluateVPTRISDirectLightingSingle` 等函数内查询（访问 `vptLightGridBuffer` 头与网格单元索引），并调用 `vpt_light_grid_common.glsl` 的 `vptGridBaseWeight` 与 `vptSourceDirectoryDistWeight` 计算权重。它把世界空间划分为网格单元维护光源候选分布，避免遍历全场所有灯。
- 主要默认参数：`localLightRisCandidates = 16`（写入 `ubo->perfLocalLightRisCandidates`，即 GLSL 侧 `cam.perfSecondary.x`——`camera_ubo.glsl` 中 `uvec4 perfSecondary` 的 4 个分量按偏移依次对应 C++ 的 `perfLocalLightRisCandidates`、`perfLocalLightAreaSamples`、`perfWaterReflectionInterval`、`perfGlossyFullDistance`；`vptRisProposalCount()` 在 `proposalLane != 0` 时返回 `clamp(proposalLane, 2u, 32u)`，为 0 时回退到 `VPT_RIS_PROPOSAL_FLOOR = 16`）、`localLightAreaSamples = 1`、`localLightIntensity = 1.1`、`localLightMaxDistance = 2.0`、`localLightShapeShadow = True`、`dynamicLightIntensity = 1.0`、`noDirectLightAmbient = 0.0032`。
- RIS 与 MIS 双策略（`rt_test.rgen` 非注释代码核实）：
  - 在非时间 reservoir 模式（默认路径）下，`baseBudget = vptRisProposalCount()`（取完整 16 候选预算）。
  - `VPT_RESTIR_INITIAL_OPT = 1` 只在 `temporalMode` 为真时把初始候选数压到 `min(vptRisProposalCount(), 4)`（灯格开启时）或 6。
  - `useMisTwoStrategy` 条件（`useLightGrid`、`gridHasResidual`、`hasDirectory`、`!temporalMode`、`baseBudget >= 2u` 且 donor 选择概率有效）满足时启用两策略 MIS 估计器：按 `VPT_LIGHT_GRID_MIS_GRID_PROPOSALS = 6u` 与 `VPT_LIGHT_GRID_MIS_DIR_PROPOSALS = 2u` 分配灯格提案与方向/目录提案（在 16 预算下为 `misGridProposals = 6`、`misDirProposals = 2`，合计 `loopCount = 8`；远距离 ≥48 m 时 `VPT_LIGHT_GRID_DIST_LOD_R10` 分支减半预算）。
  - 若未走双策略 MIS 且单元内光源数不多（`gridCellCount <= VPT_LIGHT_GRID_EXHAUSTIVE_MAX`，默认 12；间接 bounce 调用为 `VPT_LIGHT_GRID_BOUNCE_EXHAUSTIVE_MAX = 4`）且无残余分布，则进入 `gridExhaustive` 对单元内光源做穷尽遍历。主调用入口在 `rgen_main_body.glsl`（`evaluateVPTRISDirectLightingPrimary` → `rt_test.rgen` 中 `evaluateVPTRISDirectLightingSingle` + `evaluateDynamicLightRISDirect`），其中动态手持/点光源 RIS 由 `evaluateDynamicLightRISDirect` 单独叠加。

### 8.3 ReSTIR DI 的真实代码位置与默认门控（重点纠偏）

仓库里**确实有 ReSTIR DI 模块代码**，但默认配置下其时间 reservoir 复用和空间复用 pass **都不运行**，证据如下：

1. **K2 主腿内的时间 reservoir**（`rt_test.rgen` 约 4248、4550–5615 行）：
   - 核心尾段函数为 `evaluateVPTDirectLightReservoirTail(...)`，参数 `useTemporalReservoir` 由调用点传入。
   - 编译期宏 `VPT_LOCAL_ENABLE_TEMPORAL_RESERVOIR` 在未显式定义时按以下条件展开：若定义了 `ORION_K1_PRIMARY`、`ORION_K2_DIRECT_SUN_STAGE_A`、`ORION_K2_DIRECT_SUN_STAGE_B`、`ORION_K2_INDIRECT_STAGE`、`ORION_K2_LOC_NEE_ONLY` 任一宏，或 `SHARC_UPDATE != 0`，则宏值为 **0**；否则为 1。
   - **默认四腿 K2 的各阶段恰恰带有上述宏**（直接太阳 A/B、间接阶段、局部 NEE 阶段、SHaRC 更新等），因此这些默认腿里 `VPT_LOCAL_ENABLE_TEMPORAL_RESERVOIR` 编译期即为 **0**。
   - 即使在该宏为 1 的变体里，运行条件还要求 `useTemporalReservoir && cam.sparseParams.x >= 0.5`。而 `cam.sparseParams.x`（`ubo->sparseParams[0]`）在 `Frame.cpp` 中赋值为：`spatialPassWillRun ? 2.0f : float(directLightMode)`。
2. **VPT ReSTIR 空间复用 compute pass**（`vpt_restir_spatial.comp` 与 `vpt_restir_inactive_carry.comp`，管线在 `Vli.cpp` 约 4738–4742 行创建；`Frame.cpp` 计算 `spatialPassWillRun`）：
   - `spatialPassWillRun = directLightModeCurrent >= 1 && g_vptRestirSpatialPipeline != VK_NULL_HANDLE && k2DirectIndirectSplitEnabled()`。
   - `directLightMode()` 由 GUI/JNI override（`g_directLightModeOverride`，`State.cpp` 默认 **0**）或环境变量 `ORION_DIRECT_LIGHT_MODE`（默认 **0**）决定，且 `directLightMode` 只归一为 0 或 1 两档（`override > 0 ? 1 : 0`）。
   - **默认 `directLightMode=0` ⇒ `spatialPassWillRun=false`、`sparseParams[0]=0.0`** ⇒ 时间 reservoir 的 `temporalMode` 为 `false`、空间复用 pass 也不执行。
3. **结论**：默认画面中的局部直接光来自 **VPT 灯格 + RIS/MIS 候选采样（预算 16）+ 阴影射线**，并非完整 ReSTIR DI 时空 reservoir 管线。在设置/调试中把 `directLightMode` 设为 `1`（或环境变量 `ORION_DIRECT_LIGHT_MODE=1`）后，非 SHaRC/特定腿内 `VPT_LOCAL_ENABLE_TEMPORAL_RESERVOIR` 为 1 的编译分支（例如非分裂 `ORION_K2_SPLIT=0` 且非上述受限宏的 K2 变体）与时间/空间 `sparseParams.x` 门控才会放开，且 `sparseParams[2]` 同时下发 `rtxdiReuseInactiveEnabled()` 控制非活跃像素历史复用。

### 8.4 稀疏采样（Sparse Rate）

- 默认 `sparseRatePercent = 30`。`Frame.cpp` 计算 `sparseRateEffective()` 并把百分比写入 `ubo->sparseParams[1] = sparseRateForMask * 100.0f`，同时写入 `sparseParams[2] = float(rtxdiReuseInactiveEnabled())` 与 `sparseParams[3]` 历史有效标志（取自原子变量 `g_sparseHistoryValid`），并配合 `g_sparseRateHistoryReset` 原子标志管理稀疏历史重置。
- 配合 `ORION_RMISS_SLIM` 等宏（见 `_deploy_stale_spv.py` 指纹说明）和光追计数器缓冲（Binding 93，`rt_stage_counters.glsl`），稀疏掩码控制每像素/每块实际发射的次级射线数量，降低采样成本。

<a id="zh-gi"></a>

## 9. 间接光 GI、多弹射与 SHaRC 辐射缓存

### 9.1 GI 参数与多弹射

- 默认配置：`indirectMode = 1`（Java 层把非 0 值归一为 1）、`giBounces = 8`（JNI 校验范围 0..8，`State.cpp` 中默认原子值也是 8）、`giNearRate = 2`、`giRoulette = 1`（Russian Roulette 终止路径）、`aoNearSamples = 5`、`aoMidSamples = 0`、`noDirectLightAmbient = 0.0032`。
- 间接光射线由 K2 间接阶段（`ORION_K2_INDIRECT_STAGE` 宏分支、`k2i` 模块）发射，复用 `rgen_receiver_gi.glsl`、`rgen_trace_helpers.glsl`、`rgen_pbr_eval.glsl` 等头文件；`giRoulette` 控制俄罗斯轮盘概率终止以限制无意义长尾路径深度。

### 9.2 SHaRC（Spatial Hash Radiance Cache）实现细节

- C++ 后端实现位于 `Sharc.cpp`；GLSL 侧通过 `sharc_enable.glsl`（开启扩展并预定义宏后 `#include "sharc/SharcGlslHelpers.h"` 与 `#include "sharc/SharcCommon.h"`）与 `sharc_ubo.glsl` 接入缓存。结构体定义在 `cpp/shaders/sharc/SharcCommon.h` 与 `cpp/shaders/sharc/SharcTypes.h`（该目录还带 NVIDIA SHaRC 参考实现的 `NOTICE.txt`），包括 `SharcParameters`、`SharcState`、`SharcHitData`、`SharcRadianceData`、`SharcVoxelData`、`SharcAccumulationData`、`SharcPackedData`、`SharcResolveParameters`。
- **容量与显存结构**：`sharcEntryCount()` 默认指数 `20`，即 `1 << 20 = 1,048,576` 个哈希条目（环境变量 `ORION_SHARC_ENTRIES` 可设 18–24，越界自动钳制）。在 `sharc_ubo.glsl` 的 `sharcBuildParameters()` 中，4 个缓冲地址由 `cam.sharcBuffersLo[0..3]` / `sharcBuffersHi[0..3]` 提供（槽 0 为哈希表、槽 1 为累积缓冲、槽 2 为 resolved 缓冲）：槽 0 是 `RWStructuredBuffer_uint64_t`（每项 8 B 键），槽 1 `SharcAccumulationData` 在 `SHARC_ENABLE_SH_ENCODING=0` 下为 `uint4 data`（16 B/项），槽 2 `SharcPackedData` 为 `float16_t4 radianceData`（8 B）+ 2 个 `uint`（各 4 B）共 16 B/项。解析参数 `sharcBuildResolveParameters()` 设置 `accumulationFrameNum=10u`、`responsiveFrameNum=16u`、`staleFrameNumMax=128u`。
- **模式编码（`sharcModeLane()`）**：返回值的**低 8 位**是 `resolvedMode`（update+query = **3**，仅 update = 4，仅 query = 2，关闭 = **0**），高字节编码 block 参数。`sharcCacheParams[3]` 被写入 UBO 供光追 shader 读取。默认 `indirectMode=1` 走 **update+query → 低字节 3**。
- **更新步长与目标样本数**：`kSharcTargetSamples = 7500.0`（在 `kSharcUpdateStrideR11Opt = true` 下；否则回退 14000.0），更新 block 尺寸由 `sqrt(pixels / targetSamples)` 推导；resolve 奇偶校验常量由 `kSharcResolveParityR11Opt = true` 决定（parity = 3）。
- **自适应 block（在 `Frame.cpp` 写 UBO 段实现，`ORION_SHARC_ADAPTIVE` 默认开启，即环境变量未设或不为 `0`）**：基准 `base = sharcUpdateBlockForResolution(w,h) = clamp(lround(sqrt(w*h / 7500.0)), 2, 8)`。当低字节模式 ≥3（含 update）且 `base` 在 2..7 之间时，检查连续帧 `historyValid`、帧号递增、地形 BLAS 变更序列号 `g_terrainBlasMutationSerial` 不变、太阳/雨/雷强度与维度不变、投影和视图矩阵差值小于阈值（稳定计数 `stableFrames` 封顶 60，任一条件不满足归零）：连续稳定 **20 帧** `extra=+1`、**60 帧** `extra=+2`，将 `min(8, base+extra)` 写入 `sharcCacheParams[3]` 高字节（位运算 `lane & ~0xff00u` 保留低字节模式），在静态画面上减少更新开销。
- **着色数据格式（按宏实际取值核实）**：`SharcCommon.h` 里 `SHARC_ENABLE_SH_ENCODING` 的 `#ifndef` 默认值为 `0`，`sharc_enable.glsl` 与编译变体未把它改成 1，因此默认 `SharcRadianceData` 存储纯 RGB `float3 radiance`（YCoCg 亮度 SH 分支 `luminanceSH`/`chromaL0` 不启用）；同理 `SharcHitData` 中的方向性辐射字段 `radianceDirectionWorld` / `radianceDirectionWeight` 也在 `#if SHARC_ENABLE_SH_ENCODING` 内不编译。而 `sharc_enable.glsl` 在 include 前显式把 `SHARC_MATERIAL_DEMODULATION` 与 `SHARC_SEPARATE_EMISSIVE` 定义为 **1**，覆盖了 `SharcCommon.h` 中的默认值 0，因此 `SharcHitData` **默认包含** `materialDemodulation`（材质去调制因子）和 `emissive`（分离自发光）字段，并定义 `SHARC_ENABLE_FADE_ACCELERATION` 1。

---

<a id="zh-glass"></a>

## 10. 玻璃、透明链路、玻璃链式遍历与玻璃反射焦散

### 10.1 玻璃材质与光学模型

- 玻璃解算核心：`material_resolve_glass.glsl`（被玻璃链、POM 辅助与透明主路径引用），以及一组 `glass_*` 公共头文件：
  - `glass_tint_common.glsl`：玻璃染色/透射色计算（被 `rt_test.rchit`、`rt_test.rahit`、`rt_test.rgen` 共同引用）。
  - `glass_dielectric_common.glsl`：电介质界面 Fresnel、折射率/全内反射（TIR）判断（被 `rt_test.rgen` 与 `rt_test.rahit` include）。
  - `glass_thinwall_common.glsl`：薄壁玻璃近似（单界面薄板法线偏移与透射修正，避免实心块玻璃重复折射导致的发黑）。
  - `glass_chain_common.glsl`：玻璃链式遍历状态与多次界面追踪逻辑。
- 专用玻璃追踪变体：SBT 中加载独立的 K1 玻璃 raygen 模块 `k1GlassCode`（`rt_test_k1_glass` 变体，对应 `rt_test_k1_glass.rgen.spv` / `_ser` 变体），把玻璃追踪与非玻璃主 K1 分离，避免玻璃复杂的透射/全反射递归拖慢普通不透明像素。

### 10.2 透明与任意命中过滤链

- `rt_test.rahit` 负责 alpha 测试与透明裁剪（`ignoreIntersectionEXT` 17 处非注释调用），配合 `transparent_profile_common.glsl` 区分普通透明方块、玻璃、植物与特殊材质档案。
- 除主 `rt_test.rahit` 外，SBT 还加载了 `rt_test_translucent`（半透明 `.rchit`/`.rahit`）、`rt_secondary`（二级 `.rahit`）和 `rt_secondary_translucent`（二级半透明 `.rahit`）模块——**这些 `.rahit.spv` 文件在随包 `shaders` 目录里存在并被 C++ `loadSpv` 加载，但在 `cpp/shaders/` 下没有同名源码**（它们由部署脚本以宏变体编译出来，因此 `ci/check_shaders.py` 按文件名找源码时会误报“源码不存在”，详见 [§21](#zh-engineering)）。
- 注意：`water_foam.comp.spv` 不在随包 SPV 中，且 C++ 里引用它的函数（`recordWaterFoam`）没有任何调用点，因此它**不是现役泡沫管线**（见 §21 未接线项）。

### 10.3 玻璃反射焦散（硬核焦散）

- 默认 `materialReflectCausticStrength = 2.0`（默认开启玻璃反射焦散，而不是 0 关闭）。
- 相关计算在 `rgen_glass_reflection.glsl`、与 C++ `Sharc.cpp` 中的 **`recordTranslucentCausticPass`** 透明焦散通道完成（函数内检查 `strength = g_materialReflectCausticStrength.load()`，若 `strength <= 0.01f` 直接清空时域状态并返回 `false`；其中 `TcHardcoreWaveContext` 硬核解析立方波分支在 `kTC_USE_ANALYTIC_CUBE` 下还要求 `strength >= 1.5f`，默认 2.0 满足条件）。该值也写入 `waterWaveParams[3]`（`Settings.cpp` 中 `std::clamp(..., 0.0f, 2.0f)`）供着色器采样调制。

<a id="zh-water"></a>

## 11. 水体：FFT 波浪、物理相位、水下神经 3D LUT、水体焦散与雨涟漪

水体渲染在 `Water.cpp` 与一组水体头文件/计算着色器中实现。设计目标是保持 Minecraft 水体方块外形不变的前提下，实现接近 RTX Remix / HPWater 参考的平静、低重复度波面、水下光学与焦散。

### 11.1 FFT 波浪模拟与参数

- FFT 计算开关 `waterFftEnabled = True`（默认开启）。FFT 网格分辨率由 C++ 编译期常量 `WATER_FFT_RESOLUTION = 512u`（`OrionInternal.h`）决定——**注意默认配置 JSON 里没有 `waterFftRes` 这个滑条键**，改分辨率需要改 C++ 常量重编后端。
- 波谱相位与外形参数（全部来自 `rtx-settings.default.json` 默认值）：

| 配置键 | 默认值 | 作用 |
| --- | --- | --- |
| `waterFftWaveShape` | `0` | 波形模式（同时决定焦散 resolve 走神经分支还是 HPWater À-trous 分支） |
| `waterFftAmplitude` | `0.5` | 波幅缩放 |
| `waterFftChoppiness` | `3.0` | 波浪水平位移/尖锐度（choppiness） |
| `waterFftDetail` | `0.3` | 细节波权重 |
| `waterFftDetailWeight` | `3.0` | 细节层混合权重 |
| `waterFftSwellWeight` | `2.0` | 涌浪（swell）层权重 |
| `waterFftTilePeriod` | `36.0` | 平铺周期（控制世界空间重复周期长度，降低接缝感） |
| `waterFftWindSpeed` | `2.0` | 风速输入（驱动 Phillips/频谱能量分布与浪级） |
| `waterPhysicalPhase` | `True` | 使用物理相位推进波浪色散关系（替代纯贴图滚动） |
| `waterReflectionInterval` | `1` | 水面反射更新间隔（1 = 每帧更新） |

- 水波位移场 `water_wave_field.glsl` 被 `rt_test.rchit`（法线扰动）和 `rt_test.rgen`（水面追踪）共同 include，保证光追求交的扰动与着色法线使用同一波场。`WaterEntityWakes.java` 提供实体入水尾迹/波纹输入。

### 11.2 水下体积光学与神经 3D LUT（`water_volume_lut.comp`）

- 文件 `water_volume_lut.comp` 计算一个 **32×32×16 的 `rgba16f` 3D LUT**（`layout(local_size_x = 8, local_size_y = 8, local_size_z = 4)`，C++ 以 `4×4×4` 工作组 dispatch，覆盖 32×32×16 体素；shader 内 `gid.x >= 32 || gid.y >= 32 || gid.z >= 16` 边界裁剪）。
- 三个维度分别为：`depthU`（深度归一化坐标，`d = 64.0 * depthU * depthU`，非线性深度映射到约 64 m）、`muV`（视线天顶角余弦，映射 `[0.08, 1.0]`）、`scatterCos`（散射角余弦，映射 `[-1, 1]`）。
- 光学参数由水体色调（`cam.waterBiomeTint` 生物群系色调转线性后与海洋基准色 `vec3(0.0462,0.1835,0.7816)` 对比，推出吸收调制 `baseSigmaA` 与散射调制 `baseSigmaS`）和风格参数 `waterStyleParams0` 驱动；输入 16 维特征（4 组 `vec4`：归一深度/角度/太阳仰角、吸收散射系数比、降雨 `rain` 与相位模式 `cam.waterParams.w`、散射余弦二次/四次项、`log2(1+d)/6`、单次散射反照率比等）。
- 调用 **`evalWaterVolumeMLP4(in0, in1, in2, in3)`**（定义于 `water_volume_mlp_common.glsl`，权重 UBO `waterVolNn`）求神经多次散射，输出 `ms` 后通过 `outVal = mix(vec4(1.0), ms, smoothstep(0.0, 0.08, depthU))` 与单位向量按深度平滑混合（近水面极浅处渐变为透射基准，避免岸线硬跳变）。该 pass 在默认水体启用时执行。

### 11.3 水体焦散：波面光子泼溅/累积与双分支 resolve

水体焦散在 `Water.cpp` 的 `recordWaterCausticMap` 中以两段 compute pass 录制（绑定 `g_waterCausticMapPipeline` 后紧接 `g_waterCausticResolvePipeline`）：

1. **焦散图生成 pass**：把波面聚焦/散焦能量累积到 `g_waterCausticAccumImage`（整数累加缓冲，运行前先清空 uint32(0)），参考深度 `push.params[1]` 在 `causticWaveShape == 0` 时取 `WATER_CAUSTIC_MAP_REFERENCE_DEPTH`、否则取 `2.35`；`push.params[3]` 赋值为 `(causticWaveShape == 0) ? 0.0f : 1.0f`（即 `hpMode` 标志，注意变量 `causticWaveShape` 直接读取 `g_waterFftWaveShape.load()`）。当前激活层数 `kActiveCausticLayers = 1u`。
2. **焦散 resolve pass**（`water_caustic_resolve.comp`，`WATER_CAUSTIC_HP_RESOLVE` 与 `WATER_CAUSTIC_NEURAL_RESOLVE` 在源码顶部均 `#define` 为 `1`）：
   - **HPWater À-trous 分支**（`hpMode == true`，即 `waterFftWaveShape != 0` 时）：按 HPWater 的亮度保边 À-trous 思路计算 8 邻域指数亮度差权重 `exp(-abs(vN - vC) * invSigma)`，与中心 3×3 空间核加权平均，再加 `(vC - ringMean) * 0.28` 恢复细节，防止光斑跨亮丝渗色并平抑光子泼溅颗粒。
   - **默认分支 + 神经焦散 MLP**（`hpMode == false`，**默认 `waterFftWaveShape=0` 时走这里**）：先做紧致 3×3 中心加权（中心权重 8、正交 2、对角 1，总权重 20，除以 `320` 归一化）与非中心周边均值 `ringAvg` 锐化（`sharpAvg + (sharpAvg - ringAvg) * 0.55`）；随后执行 `evalWaterCausticMLP4(in0, in1, in2, in3, sharpW, ridgeBoost, troughScale, hdrScale)`。MLP 输入为对数编码的中心/十字/对角均值/局部极值/局部标准差、梯度方向差、太阳方向分量与山脊曲率 `ridgeCurv`；输出 `sharpW`、`ridgeBoost`、`troughScale`、`hdrScale` 控制锐化混合度（`mix(crossMean, vC, sharpW)` 等），并用 NaN 自检（`sharpW == sharpW`）防止异常权重污染画面。
3. **水体焦散相关参数默认值**：`waterCausticDepthDiffusion = 0.5`、`waterCausticDispersion = 1.0`、`waterCrestBacklit = 2.0`、`waterStyleCausticStrength = 1.15`。

### 11.4 水体风格、水次表面散射与雨涟漪

- 水体风格参数组：`waterStyleDensityScale=2.1`、`waterStyleFineScale=0.65`、`waterStyleMidScale=0.75`、`waterStyleSwellScale=0.95`、`waterStyleTintMix=0.63`、`waterStyleWaveScale=0.8`、`waterStyleWaveSpeed=1.5`。
- 水体次表面散射（波峰透光感）参数：`waterSssStrength=1.0`、`waterSssBoost=2.0`、`waterSssNonlinear=1.0`、`waterSssPhaseG=0.8`。
- 雨涟漪与水滴：着色器 `rain_impacts.glsl`（被 `rt_test.rgen` include）实现雨点撞击水面/地面的涟漪波包，默认 `rainRippleStrength=2.15`、`rainRippleSize=1.0`、`puddleRippleStrength=6.0`；镜头水滴贴图 `lens_water.rgba8` 作为随包数据文件提供。

<a id="zh-sky"></a>

## 12. 天空、Hillaire 大气散射、月光/星图/天体、卷云与空气透视

### 12.1 Hillaire 大气 LUT 主链（`sky_atmosphere.comp`）

Orion 已弃用旧 Bruneton 预计算路线作为大气主链，采用 **Hillaire 2020（Hillaire LUT）** 方案：Transmittance LUT 与 Multi-Scatter LUT 的采样和射线积分逻辑在 `sky_hillaire_lut.glsl` 中实现，`sky_atmosphere.comp` 写出 `skyScatteringOutput` 与 `skyTransmittanceOutput` 两张输出纹理。旧 `precompute_*.comp.spv` 虽仍在 `src/main/resources/shaders` 中留有 6 个旧产物，但 C++ 代码对它们 **0 引用**。

主函数 `sky_atmosphere.comp:278` 的维度与模式分支（全部为非注释代码）：

1. **非主世界分支**：当 `abs(cam.weatherParams.z - 1.0) >= 0.25`（非主世界维度码 1）时：
   - 若维度码接近 `3.0`（末地 End）：调用 `endSkyRadiance(direction, pi / size.y, false)` 生成末地天空辐射，透过率写 `vec4(1.0)`。
   - 其余非主世界维度（如下界维度码 2）：写常数暗色 `vec3(0.015, 0.015, 0.02)`，透过率写 `1.0`。
2. **主世界大气参数**：`skyAtmoFromUbo` 读取 `cam.atmoParams0/1/2`（由 `populateAtmoParams` 写入），太阳方向 `sunDirection()`，月亮黄道位置 `moonEclipticDirectionAt(moonDecalPhase01(cam.historyParams.w, cam.sssParams.z))`。相机海拔 `cameraAltitudeKm = max(y,0)*0.001 + 0.001`，地心半径 `rCamKm = SKY_HIL_BOTTOM_KM + cameraAltitudeKm`。
3. **动态大气模式（默认开启）**：`cam.skyModelParams.x > 0.5`（默认 `dynamicSkyCloudMode=1` → `params[0]=1.0`，成立）时，调用 `dynamicBuildSkyAtmoExact` 根据太阳仰角、云量 `cloudCover`、降雨 `rain`、雷暴 `thunder`、尘埃/沙尘参数 `udwDust` 构建动态大气参数 `dynamicAtmo`，并调用 **`skyHilEvaluateLightDynamic`** 积分（采样 `skyHilTransmittanceLut` 与 `skyHilMultiScatterLut`，步数 `SKY_HIL_MARCH_STEPS`），再乘以 `dynamicOvercastLuminanceFactor` 做阴天亮度衰减，对黄昏/黎明月光做 `dynamicTwMoonSuppress` 抑制。
4. **非动态大气分支（默认不进入）**：`skyModelParams.x <= 0.5` 时走 `skyHilEvaluateLight`（静态参数 LUT 积分），并在 `#if SKY_NEURAL_ATMO_V1` 编译块内调用 `evalSkyAtmosphereMLP8`（基于 `skyNn` UBO，16→32→32→8 网络），输出 `nnSunTint`、`nnMoonCool`、`nnBeltGlow`、`nnAirglowMod`（含完整 NaN 自检回退到中性值 `vec3(1.0)` 等）。**由于默认 `dynamicSkyCloudMode=1`，这个神经大气残差分支默认不执行**。
5. **大气参数默认值**：`atmoRayleighScale=2.0`、`atmoMieDensityScale=2.3`、`atmoMieAnisotropy=0.68`、`atmoOzoneScale=0.85`、`atmoMultiScatterScale=2.0`、`atmoAerialPerspectiveScale=0.95`、`atmoNightAirglowScale=1.0`。

### 12.2 星图、极光、太阳与月亮

- Miss 着色器 `rt_test.rmiss` 引用 `star_map_common.glsl`（星图贴图/恒星查询）、`end_sky_common.glsl`（末地星云/星空带）、`sky_model_common.glsl`、`sky_sun_common.glsl`（太阳圆盘/日晕基准）与 `aurora_common.glsl`（极光带）。`moonDecalPhase01` 计算月相，UI“大气与月光”页（`PAGE_ADV_SKY`）与 `moonParams` 控制月光基准亮度下限 `moonFloor` 与月相衰减。
- 天球 LUT 与空气透视：`clear_sky_aerial.glsl`、`sky_atmosphere` 输出的散射/透过率结果被光追 miss、水面/雾远景融合与空气透视采样，消除远景硬切地平线。

### 12.3 高层卷云（`cirrusEnabled=True` 默认开启）

- 设置子页 `PAGE_CIRRUS = 22`（标题“高层卷云”）对应参数：`cirrusEnabled=True`、`cirrusAltitude=9500.0`（高度 m）、`cirrusCoverageBias=0.0`、`cirrusDensity=1.0`、`cirrusScale=1.0`、`cirrusStretch=1.0`、`cirrusSpeed=1.0`、`cirrusBrightness=1.0`。
- 实现位于 `sky_cirrus_sheet.glsl`（薄层卷云解析/程序噪声薄板）。**工程注意**：`sky_cirrus_sheet.glsl` 在本地磁盘存在，但当前未被 Git 跟踪（见 §21）；`rt_test.rmiss` 中的 include 在非默认宏组合（CI 基础宏下未激活、特定卷云宏下激活）中引入。

<a id="zh-fog"></a>

## 13. 雾、体积光、神经多次散射与 VolReSTIR

雾与体积光分为**体素网格（Froxel）光照 + 神经多次散射**、**屏幕空间体积光柱/远景雾合成** 以及 **VolReSTIR 局部光体积重采样** 三条相互衔接的路径。`fogEnabled=True` 默认开启。

### 13.1 Froxel 雾光照与保守瓦片深度扫描（`fog_froxel_light.comp`）

- 常量：`FOG_FROXEL_DOWNSCALE = 4u`（XY 方向相对屏幕下采样 4 倍）、`FOG_FROXEL_DEPTH = kFogFroxelR11Opt ? 36u : 48u`（`kFogFroxelR11Opt = true`，故**深度层数为 36**）。
- 线程组尺寸 `layout(local_size_x = 4, local_size_y = 4, local_size_z = 4)`（每工作组 64 线程，对应 4×4×1 个体素列的 Z 层切片处理）。`main()` 开头有明确的**保守瓦片深度边界扫描**：同一 `(x,y)` 瓦片中的 4 个 `z` lane 通过无符号步进 `uIdx = lz; uIdx < uTotalTaps; uIdx += 4u` 分摊扫描屏幕深度 `sceneDepth` 子矩形（限制最大 16×16 像素块），统计原始深度最小/最大值（`laneMinRaw`/`laneMaxRaw`）、实体像素平均 UV（`laneSolidUvSum`/`laneSolidCount`）与是否含天空像素（`laneHasSky`）存入共享内存 `sLaneMinRaw[4][4][4]`、`sLaneHasSky[4][4][4]` 等数组，合并为 `sCellHasSky`/`sCellMinRaw` 后 `barrier()` 同步。这一步使 froxel 在深度不连续处（地形边缘、洞口）能按真实几何距离截断/限制积分，保证体积光与地形遮挡边界吻合。
- 散射输入包含各向异性 `anisotropyG`（雾 `g` 值由相位函数计算）、云可见度 `cloudVis`、天空开阔度 `localSkyOpenness`、**几何可见性 `geomVis`**（地形遮挡射线/可见性结果）、太阳透过率/光深 `sunTau`、雾高度带 `hNorm`（`cam.cloudParams7.z/w`）等。

### 13.2 雾神经多次散射（`evalFogMLP8`，默认强生效）

- 在 `fog_froxel_light.comp` 约 1101–1130 行，外层运行时条件为：
  `if (sampleVisibleFromCam && neuralMsStrength > 0.005 && totalScatter > 1.0e-5)`，其中 `neuralMsStrength = clamp(cam.fogExtrasParams.z, 0.0, 1.5)`，而 `fogExtrasParams[2]` 来自 `g_fogNeuralMsStrength`——**JSON 默认 `fogNeuralMsStrength = 1.5`**，C++ 原子初始值也是 `1.5f`。
- 满足条件时调用 **`evalFogMLP8`**（`fog_neural_mlp_common.glsl`，16→32→32→8，权重 UBO `fogNn`），输入 16 维特征：消光光学厚度非线性编码 `1-exp(-sigmaT*80)`、高度带归一 `hNorm`、光源仰角、相位余弦 `(cosTheta*0.5+0.5)`、`anisotropyG`、`cloudVis`、`localSkyOpenness`、`geomVis`、太阳 tau 编码、团簇权重 `clumpWeight`、世界方向 y、太阳仰角与傍晚权重 `eveningW`、降雨 `rain` 与太阳方位侧向余弦 `sunSideCos`。
- 输出三组量：多次散射分布 `fogMs`（`vec4`，含多次散射能量与第 4 通道环境/各向权重）、太阳多次散射色调 `nnSunTint`、环境冷暖偏移 `nnAmbWarmCool`。带有完整 NaN 保护（异常时 `fogMs` 回退为 `vec4(0,0,1,0)`），并按 `nnBlend = clamp(neuralMsStrength, 0.0, 1.0) = 1.0` 将传统太阳多次散射 `legacySunMs` 混合替换为 `neuralSunMs`（`inScatter += mix(legacySunMs, neuralSunMs, nnBlend) * (max(neuralMsStrength, 1.0) * onlineSunMsScale)`）。此外 `fogMs.w` 还参与环境介质权重缩放。
- **结论**：与“只有神经网络文件但不用”相反，雾多次散射 MLP 是默认画面中**实打实满权重参与**的神经模型。

### 13.3 屏幕空间体积光柱与远距神经色调（`fog_screen_apply.comp`）

- 线程组尺寸 `8×8×1`，把 froxel 体积积分结果沿视线复合到屏幕，并在远景/屏幕光柱段做高空与远距衰减。远景光柱段在 `#if FOG_CRISP_SCREEN_SHAFTS && FOG_SCREEN_SHAFT_PERF_OPT && FOG_APPLY_S150_OPT` 三个编译期优化宏同时开启（文件内定义开启）且运行时 `if (s_farNnBlend > 0.0)` 时调用 `evalFogMLP8FarTintPrebiased`（使用预偏置的共享内存权重 `s_farMlpBias0` 等减少重复加载，预计算 `bias` 偏置），另有约 1314、1341 行两处直接调用 `evalFogMLP8` 的路径；全部都有权重平滑与远景天空色 `skyScatteringLut` 采样混合（`skyLutDirectionToUv` 取地平线方向天空色）。
- 地面锚定与薄雾参数：`fogGroundAnchorStrength = 1.0`（高度雾向地表锚定强度），贴地薄雾默认关闭（`fogGroundMistEnabled = False`，参数 `fogGroundMistHeight=1.0`、`fogGroundMistExtinction=0.45`、`fogGroundMistDistance=50.0`、`fogGroundMistSpeed=0.5` 供开启后调节）。`groundAerialStrength=2.0`、`groundAerialOcclusion=0.7` 控制地面空气透视强度与遮挡。

### 13.4 VolReSTIR 体积光重采样（默认开启）

- 入口开关：`volumetricRestir = 1`（UI 按钮“体积光 ReSTIR”，对应 C++ `g_volRestirGuiOverride`；`volRestirEnabled()` 优先返回 override 非 0 值）。
- **零局部光跳过优化**（`kVOL_RESTIR_ZERO_LIGHT_SKIP = true`）：`volRestirHasActiveLights()` 要求 `volRestirEnabled() != 0` 且 `(g_localLightGpuCount > 0u || volDiagMode() != 0u)`。也就是说，当场景中**没有任何局部光源且未开启体积诊断模式**时，VolReSTIR 的重采样和屏幕合成（`recordVolumeRestirScreenComposite`，输出写入 `g_godRayTargetImage`）直接跳过——VolReSTIR 专注于局部光（火把、灯具、熔岩等）体积光贡献的时空重采样，而不是太阳直射光柱的主求解器。
- 6 阶段流水线（对应 `.comp` 文件在 `VolRestir.cpp` 中经 `createStage`/`loadSpv` 创建）：
  1. `vol_restir.comp`：初始重采样候选生成（`recordVolumeRestirInitialStage`）。
  2. `vol_restir_temporal.comp`：时间 reservoir 复用（`recordVolumeRestirTemporalStage`）。
  3. `vol_restir_spatial.comp`：空间邻域 reservoir 复用（`recordVolumeRestirSpatialStage`）。
  4. `vol_restir_visibility.comp`：reservoir 贡献可见性/阴影验证（`recordVolumeRestirVisibilityImpl`）。
  5. `vol_restir_integrate.comp`：体积累分与光能积分（`recordVolumeRestirIntegrateDispatch`）。
  6. 历史拷贝 `recordVolumeRestirShHistoryCopy`（SH 体积辐射历史缓冲拷贝），最终屏幕合成由 `vol_restir_composite.comp`（`g_volRestirCompositePipeline`）完成；公共逻辑在 `vol_restir_common.glsl`。
- 默认 `kVOL_RESTIR_K2_WAVE_OVERLAP_OPT = true` 时，阶段 0–5 如 [§5.2](#zh-pipeline) 所述穿插在 K2 光追各腿之间执行；关闭 overlap 时执行整链顺序版本。`populateFogExtrasParams` 中 `params[0]` 在 VolReSTIR 开启时置 `0.0`（关闭旧的云雾预通道旁路标志，让体积主链走 VolReSTIR）。

<a id="zh-cloud"></a>

## 14. 体积云（默认关闭）与云神经地图/多次散射/时域/超分网络

> **最重要的事实**：默认配置 `cloudEnabled = False`，体积云**默认关闭**。因此本节所述全部云光追/体渲染与云神经 MLP 默认不会出现在画面计算中；只有用户在“体积云”页打开开关后才激活。`dynamicSkyCloudMode = 1` 是**大气散射的动态参数模式**开关，不等于打开了体积云几何体。

开启体积云后，云端由 `Clouds.cpp` 组织完整的多通道链，包含 4 类神经前向推理：

1. **神经天气/覆盖度地图（`cloud_neural_map.comp`）**
   - 录制入口 `recordCloudNcMap`（检查 `createCloudNcMapPass()`，按 `CloudNcMapSignature` 缓存/参数 diff 触发重算，签名含 coverage、clusterBreakup、weatherScale、profileCurve、cloudType、weatherCoupling、rain、morphMode、anvilStrength、waveDeckStrength 等，实现只在参数变化时更新的增量式天气图）。
   - 程序化宏观场 + 形态区域权重 `ncEvalSkyRegimeWeights` 计算基础覆盖度 `baseCov`；在 `if (applyNeural)` 分支内调用 **`evalWeatherMLP3`**（`cloud_weather_mlp_common.glsl`，UBO `wNn`），输入 12+4 维（频率谐波 `sin/cos` 位置编码、`bandFbm`、基础覆盖度与覆盖率参数、区域权重 `reg`），输出 3 通道神经天气残差 `outNeuralRes`（tanh 激活域，带 NaN/Inf 回退 0）。
2. **多次散射缓存与在线残差（`cloud_neural_ms_cache.comp`、`cloud_online_residual.comp`）**
   - `cloud_neural_ms_cache.comp` 的录制入口 `recordCloudNcMsCache` 包含动态云模式描述符同步、在线残差图像清除与屏障转换。
   - `cloud_neural_core.glsl` 中的 `ncExtractNeuralFeatures` 提取 24 个浮点输入特征（`f0..f5` 六组 `vec4`），由 `cloud_neural_mlp_common.glsl` 的 **24→64→64→7** 网络（UBO `nn`，共享于多次散射缓存）求值；在 `cloud_online_residual.comp`（管线 `g_cloudOnlineResidualPipeline`，录制在 `recordCloudNcMsCache` 内）中明确调用 **`evalFroxelMLP7`**，输出 `yPred`（4 通道非负尺度域）与 `yShPred`（残差/球谐相关预测），代码中的分段激活公式对应 softplus（`[0..3]` 分量）、tanh（`[4..5]`）和 sigmoid（`[6]`），用于在线校正多次散射近似误差。参数 `cloudNeuralSrStrength = 1.25` 控制神经超分/残差强度。
3. **追踪与 Bayer 2×2 时域交错采样**
   - 云采用半分辨率/四相位采样（`bayer2x2Offset(cam.frameCount)` 决定当前帧 2×2 子像素偏移），结合 `cloudTemporalParams`（时间模式 `0..2`、帧间隔秒数 `clamp(1e-6, 0.1)`、时域阻尼 `g_cloudTemporalDamp`）控制追踪与历史混合。
4. **神经时域 resolve（`volumetric_cloud_resolve.comp`）**
   - `temporalMode == 2` 时使用共享内存加载 6×6 重叠瓦片（36 线程预取 `cloudCurrent`、YCoCg 转换与 `cloudCurrentDepth`），并通过 `subgroupBallot(needsResolve)` 实现空瓦片快速跳过（所有 lane 无有效深度需求时直接 `storeEmptyResolved` 返回）。
   - 非空像素计算当前帧与重投影历史的 YCoCg 亮度对数差、不透明度差、UV 移动差、包围盒距离与邻域方差等 16 维特征，调用 **`evalCloudResolveMLP4`**（UBO `resNn`，16→24→24→4），输出神经混合权重建议，带 `isnan/isinf` 回退保护（回退常量 `vec4(0.0, 1.4, -1.0, -1.2)`）。
5. **时空神经超分与合成（`volumetric_cloud_composite.comp`）**
   - 合成阶段调用 **`evalCloudStSrMLP10`**（ST-NCSR，时空神经体积云超分重建网络，32→32→32→10，权重 UBO `srNn`，`cloud_sr_mlp_common.glsl`），输入亚像素相位、四邻域/八邻域不透明度差、亮度导数与历史有效性/亮度差/深度差/运动权重等 32 维特征，输出 10 维重建参数（`o0, o1, o2` 三组输出），最终合成到云输出缓冲并叠加 `cloud_weather_nubis_512.rgba8` 等基础天气数据（该 512 天气贴图源自 `weather.bmp`，来源缺口已在 `SOURCE_GAPS.md` 声明）。

<a id="zh-lod"></a>

## 15. 内置远景 LOD 与哈希嵌入神经光追场（含在线训练）

除 Distant Horizons 接口外，Orion 自带**内置远景 LOD 系统**（C++ 实现在 `cpp/backend/NativeLod.cpp`，设置键以 `builtinLod*` 开头）。

### 15.1 内置 LOD 启用条件与模式参数

- 默认配置：`builtinLodEnabled = True`、`builtinLodDistanceChunks = 256`、`builtinLodQuality = 4`、`builtinLodNeuralMode = 3`。
- `orionBuiltinLodActive()`（`NativeLod.cpp`）的非注释返回条件为：`g_lodEnabled.load() && !g_dhRasterLodEnabled && !dhTexturesAvailable()` 且内置 LOD 颜色视图或管线非空。**也就是说内置 LOD 与 Distant Horizons 远场互斥**：当 DH 纹理可用时，内置 LOD 退出，画面远场交给 DH 链路。
- 主帧调用点：`Frame.cpp` 约 4271 行，在 `recordSSHybridPass(cmd, ...)` 之后、当 `!g_sceneSkipLodThisFrame` 时调用 `recordOrionLodNeuralRadiance(cmd, renderWidth, renderHeight)`。
- 神经模式由 JNI `NativeVulkan.setOrionLodNeuralMode` 下发到 `g_lodNeuralMode`（C++ 原子初始值 2，JNI 层 `std::clamp(mode, 0, 3)`，默认 JSON 下发 **3**）。模式为 `0` 或处于神经重置请求 `g_lodNeuralResetRequested` 状态时，教师捕获等功能关闭。

### 15.2 哈希嵌入 + MLP 网络结构（代码常量核实）

`lod_neural_common.glsl` 与 `lod_neural_infer.comp` 定义了模型的具体参数与结构：

- MLP 尺寸：`LOD_NN_IN_DIM = 20`、`LOD_NN_HID_DIM = 24`、`LOD_NN_OUT_DIM = 8`；MLP 权重参数 `LOD_NN_MLP_PARAMS = 1312`（推理时用 `LOD_NN_USE_SHARED_MLP` 把 `nnWeights.w[]` 预载入工作组共享数组 `s_mlpW[1312]` 加速）。
- 两级哈希嵌入编码：每级 `LOD_NN_HASH_LEVEL_SLOTS = 4096`，L0 参数偏移 `1312`、L1 偏移 `9504`，哈希参数区大小 `LOD_NN_HASH_SIZE = 16384`，总可训练参数 `LOD_NN_TOTAL_PARAMS = 17696`（= 1312 个 MLP 参数 + 16384 个哈希特征参数）。
- 数值编码约定：`LOD_NN_OUT_SCALE = 0.75`；直接光增益按对数域编码（区间 `[0.45, 2.4]`，`LOD_NN_DIRECT_LOG_SPAN = 2.0`），解码公式 `clamp(exp((v - 0.5) * 2.0), 0.45, 2.4)`；法线使用八面体编码/解码（`lodNnDecodeOctNormal`）。

### 15.3 这不是纯离线推理：7 条 compute 管线构成 GPU 在线训练闭环

**本地未提交的工作树版本 `NativeLod.cpp`**（非远端 HEAD 的 3 管线版本）在 `ensureOrionLodNeuralResources` 中用 `makeCompPipe` 加 `||` **必须全部成功创建 7 条计算管线**，任何一条失败都会置 `g_lodNnPipelinesFailed = true` 并返回 `false`；随后再单独非致命调用 `makeCompPipe("shaders/lod_direct_audit.comp.spv", g_directAudit)`：

| 管线绑定的 SPV | 在帧函数中的 dispatch 规模 | 职责（由代码调用位置与参数确认） |
| --- | --- | --- |
| `lod_neural_train.comp.spv` | `vkCmdDispatch(..., 32u, 1u, 1u)` | 基于捕获的直接光教师信号计算训练梯度/残差项（源码已跟踪） |
| `lod_neural_refill.comp.spv` | `128u, 1u, 1u` | 哈希表/权重样本回填（**纯二进制 SPV（已提交入库），无源码**） |
| `lod_neural_validate.comp.spv` | 验证阶段 | 训练状态校验（**纯二进制 SPV（已提交入库），无源码**） |
| `lod_neural_validate_ema.comp.spv` | 验证阶段 | EMA 指数滑动平均校验（**纯二进制 SPV（已提交入库），无源码**） |
| `lod_neural_adam.comp.spv` | `(17696 + 255) / 256 = 70` 组 | **Adam 优化器参数更新步**（直接遍历全部 17,696 个参数；源码与 SPV 均已跟踪） |
| `lod_neural_finalize.comp.spv` | `1u, 1u, 1u` | 训练轮次收尾与权重发布（**纯二进制 SPV（已提交入库），无源码**） |
| `lod_neural_infer.comp.spv` | `(renderWidth+7)/8, (renderHeight+7)/8`（8×8 线程组） | 全屏 LOD 像素神经辐射推理（源码与 SPV 已跟踪；本地未提交改动新增 include 头文件 `lod_far_light.glsl`，该头文件现已入库） |

教师信号捕获由 `recordLodDirectCapture` 完成：仅当 `(g_lodNnLogCounter % 16u) == 7u`（每 16 帧一次的采样相位）、`g_directAudit` 管线存在、内置 LOD 激活、`k2DirectIndirectSplitEnabled()` 为真、K2 直接光缓冲与 RR 漫反射/法线粗糙度视图就绪且本帧未跳过 LOD 且不在远场体素夜视 RT 模式时执行（dispatch `128, 1, 1`）。`recordOrionLodNeuralRadiance` 内部还检查 `directAvailable` 与 `g_directCaptured && g_directFrame == frameCount` 决定是否进入本轮训练 dispatch，然后运行推理 pass（`lod_neural_infer.comp`）。

推理 pass 的像素级筛选逻辑（`lod_neural_infer.comp` 非注释代码）：检查像素是否在屏幕范围内，结合 `pc.flags`（如 bit `16`）读取 `ptLandingRecords` 排除已有近景 PT 落点的像素；读取 `orionLodDepthImage`，`lodDist <= 0.5` 视为非 LOD 像素。支持 `probe` 模式（`pc.flags & 2048u`）写回 `nnMeta.seam` 并做四邻域边缘探测（`edgeProbe`），用于接缝与一致性诊断。

### 15.4 本地工作树（7 管线源码）与远端 HEAD（3 管线源码）的真实差异

> 更正说明：本节旧版曾把“本地未提交的 7 管线 `NativeLod.cpp` 代码”与“远端 `origin/main` 当时的 SPV 文件列表”交叉对比，误得出“远端因缺 4 个 SPV 导致神经 LOD 初始化必失败”的结论。经直接核对 `HEAD` 版本源码（`git show HEAD:cpp/backend/NativeLod.cpp` 非注释文本），事实如下：

1. **远端 HEAD 自身的神经 LOD 加载逻辑是 3 管线版**：远端 `origin/main`（`dd7d832`）已提交的 `NativeLod.cpp` 里，`ensureOrionLodNeuralResources` 只要求 `g_lodNnTrainPipeline`、`g_lodNnAdamPipeline`、`g_lodNnInferPipeline` 三条管线及相关权重缓冲就绪（对应 `lod_neural_train.comp.spv`、`lod_neural_adam.comp.spv`、`lod_neural_infer.comp.spv`）。**这 3 个 SPV 一直都被 Git 跟踪**，因此干净克隆远端 `main` 在神经 LOD 的 SPV 资源层面并不缺失（每帧是否执行仍取决于 `builtinLodEnabled`、`orionBuiltinLodActive()` 与 DH 互斥条件及缓冲/视图就绪情况）。
2. **7 管线在线训练链属于本地未提交源码改动**：本节 §15.2–§15.3 描述的 7 管线初始化（新增 `refill`/`validate`/`validate_ema`/`finalize` 四个必需管线）、`recordLodDirectCapture` 教师信号捕获与 `g_directAudit` 调用，来自本地工作树对 `NativeLod.cpp`、`Frame.cpp` 等文件的未提交修改。这些改动**目前尚未 commit / push**；因此远端仓库的 C++ 源码本身仍是 3 管线逻辑。
3. **缺失依赖资源已在 `dd7d832` 补齐入库**：本次已把原先未跟踪的 4 个 LOD 神经 SPV（`lod_neural_refill` / `validate` / `validate_ema` / `finalize` 的 `.comp.spv`）以及 `lod_direct_audit.comp`（源码）和其 `.comp.spv` 提交并推送进 Git（按仓库惯例只跟踪 `src/main/resources/shaders/` 下的 SPV，`cpp/shaders/*.spv` 不入库）。目前 Git 中已跟踪全部 7 个神经 LOD SPV 和 `lod_direct_audit` 全套文件，本机与远端打包都能拿到这些二进制文件。
4. **仍未解决的源码层面限制**：
   - `lod_neural_refill`、`lod_neural_validate`、`lod_neural_validate_ema`、`lod_neural_finalize` 这 4 个 SPV 至今**只有二进制 `.spv`，本地和远端都没有对应的 `.comp` 源码**，无法从源码重新编译验证；以后若改动 `lod_neural_common.glsl` 的缓冲区布局，也无法用源码同步重编这 4 个二进制 SPV。
   - `lod_direct_capture` 在非注释 C++ 中**没有加载引用**（仅在注释里出现），因此 `lod_direct_capture.comp.spv` 未提交。
   - 若希望远端仓库源码真正启用 7 管线在线训练逻辑，需要后续单独审查并提交本地修改的 `NativeLod.cpp`、`Frame.cpp` 等源码文件。

### 15.5 其他远景相关文件说明

- `orion_farfield.dll` 虽在随包 18 个 DLL 中并被释放到 `gameDir`，但当前 `cpp/backend` 非注释代码未检索到对该 DLL 名的加载引用（现役远场由 `NativeLod.cpp` / DH 参数管线和内置 LOD 承担）。
- `src/main/resources/shaders/dh_lod_raster.comp.spv` 为远端仓库里无源码的历史 SPV 残留。

<a id="zh-dlss"></a>

## 16. 降噪、超分、帧生成：DLSS RR / SR、NRD 真实现状与未降噪输出

### 16.1 三种 `denoiserMode` 的真实行为

`Frame.cpp`（约 2892–2940 行）的开关判定逻辑如下（非注释代码直译）：

```text
requestedSR        = (upscalerMode == 1 && denoiserMode == 0)
useSR              = requestedSR && srFunctionsOk
useRR              = !useSR && denoiserMode == 0 && rrFunctionsOk
nrdFullscreenActive= (denoiserMode == 1)
rawNoDenoise       = !useSR && !useRR && !nrdFullscreenActive
```

| `denoiserMode` | 名称 | 默认 | 代码真实行为 |
| --- | --- | --- | --- |
| `0` | `DENOISER_MODE_DLSS_RR` | **是（默认）** | 走 Streamline DLSS Ray Reconstruction（光线重建同时承担降噪与从低内部 RT 分辨率向输出分辨率重建放大）；若 `upscalerMode=1` 且 SR 函数就绪，则切换为 SR（超分）路径 |
| `1` | `DENOISER_MODE_NRD` | 否 | **等同未降噪输出**。`Nrd.cpp` 中确实有 NRD 管线、描述符与 `rt_nrd_composite.comp` / `nrd_composite.comp` 等局部 DI 相关代码，`g_nrdFullscreenReady` 也会被置位；但 `Frame.cpp` 明确检测并打印日志：`NRD 档当前没有可用的全屏降噪输入（IN_VIEWZ/IN_NORMAL_ROUGHNESS/IN_DIFF_RADIANCE_HITDIST/IN_MV 与 binding 41 的 ReSTIR DI 空间缓冲在本管线里均无生产者），本帧按「未降噪」输出`。UI 选项文案也直接写 `NRD（实验，暂等同未降噪）` |
| `2` | `DENOISER_MODE_OFF` | 否 | `rawNoDenoise=true`：关闭降噪器，**直接输出未降噪的光追原始结果**，不会回退到原版光栅化管线 |

### 16.2 DLSS RR 档位、超分比例与 Preset

- 默认 `rrMode = 4`，`Frame.cpp:2942` 的 switch 映射为：
  - `0` → `sl::DLSSMode::eMaxPerformance`
  - `1` → `sl::DLSSMode::eBalanced`
  - `2` → `sl::DLSSMode::eMaxQuality`
  - `3` → `sl::DLSSMode::eDLAA`
  - `4` → **`sl::DLSSMode::eUltraPerformance`（默认）**
  - 其他 → `eMaxQuality`
- 自定义超分百分比 `customUpscalePct` 在 `[33, 100]` 区间时覆盖档位模式，调用 `dlssModeForCustomPercent`（函数在 `Frame.cpp` 约 2930–2940 行）：`>=99` → `eDLAA`、`>=63` → `eMaxQuality`、`>=54` → `eBalanced`、`>=42` → `eMaxPerformance`、其余 → `eUltraPerformance`。
- DLSS 输出选项（非注释代码）：`rrOptions.colorBuffersHDR = eTrue`、`normalRoughnessMode = ePacked`、`alphaUpscalingEnabled = eFalse`、`preExposure = 1.0`、`exposureScale = 1.0`、`sharpness = 0.0`，且所有档位 Preset（`dlaaPreset`、`qualityPreset`、`balancedPreset`、`performancePreset`、`ultraPerformancePreset`、`ultraQualityPreset`）统一设为 **`sl::DLSSDPreset::ePresetF`**。SR 选项 `srOptions.mode` 使用同样的比例映射或 `srMode`（默认 `srMode = 2`）。

### 16.3 帧生成、Reflex 与 Streamline 组件

- 默认配置：`fgMultiplier = 0`（帧生成默认关闭）、`reflexMode = 2`（Reflex 低延迟相关模式）、`slDevPlugins = False`。
- 运行时 Streamline/DLSS DLL 共 18 个随包文件（见 [§3.2](#zh-architecture) 与 [§22](#zh-layout)）：`sl.interposer`、`sl.common`、`sl.dlss`、`sl.dlss_d`（DLSS RR）、`sl.dlss_g`（帧生成）、`sl.reflex`、`sl.pcl`、`sl.deepdvc`、`sl.directsr`、`sl.nis`、`sl.nvperf` 以及对应的 `nvngx_*.dll`（`nvngx_dlss.dll`、`nvngx_dlssd.dll`、`nvngx_dlssg.dll`、`nvngx_deepdvc.dll`）、`NvLowLatencyVk.dll` 等。
- `Platform.cpp` 的 `LoadMfgUnlockModuleIfPresent()` 会在运行时探测外部 `RTXMFG.dll`（多帧生成解锁模块）。该 DLL **不在仓库或 JAR 中**，找不到时只输出 unlock inactive 日志，不影响普通帧生成与 RR。

<a id="zh-post"></a>

## 17. 自动曝光、色调映射（ACES 2.0）、后处理与色彩管理

### 17.1 自动曝光与神经直方图残差（`rr_ae_adapt.comp`）

- 录制在 `PostFx.cpp` 后处理链中。`main()` 首先检查 `ae.enabled`：若为 0，清空直方图 bin 并把曝光相关状态清零/复位，`publishExposure()` 后返回；若开启，遍历 `AE_BIN_COUNT` 个亮度直方图 bin，统计总数、亮部样本权重（`smoothstep(-3, -2, binCenter)`）以及一阶/二阶对数亮度矩（均值与方差/标准差）。
- 非空样本下做**修剪平均**（排除太阳极亮和极暗角部），并在 **`#if RR_AE_NEURAL_RESIDUAL`**（文件内 `#define RR_AE_NEURAL_RESIDUAL 1`）下调用 **`evalAeResidualMLP4`**（`ae_neural_mlp_common.glsl`，UBO `aeNn`，16→16→16→4，1,232 B 权重）：
  - 输入：8 个亮度频段聚合统计（`band0..band7` 合成 `bLo`、`bHi` 两组 `vec4`）、均值/标准差归一值、双峰指数 `bimodalIdx`（衡量暗室高亮灯源与暗部并存的分布形态）、高光尾占比 `highlightTail`、太阳仰角 `sunElev`、降雨 `rain`、是否水下（`cam.waterSimState.w != 0`）、是否为下界/末地（`weatherParams.z`）。
  - 输出 4 维神经残差，用于微调 `aeDeltaKeyEV`、`aeTrimLowShift`/`aeTrimHighShift` 与适应速度倍率 `aeSpeedMul`（在修剪均值基础上修正不同场景曝光偏移）。
- `publishExposure()` 把最终曝光值写入 `dlssExposureImage`（尺寸 1×1 的图像，非计算分支写 `dlssExp = 1.0` 或计算所得值），供 DLSS 超分/RR 使用；配置中自动曝光默认为开启（`autoExposureEnabled = True`），曝光补偿参数 `autoExposureCompensation = 0.5`。
- 注意：`ae.enabled` 是曝光 pass 的内部使能字段，神经残差分支只在 `ae.enabled != 0` 且样本数 `total > 0` 的分支中执行。

### 17.2 色调映射模式全表（`post_display_common.glsl`）

`postTonemap(vec3 exposed)` 依据 `display.tonemapMode` 分支（与 `postTonemapMode` 对应）：

| `tonemapMode` | 函数实现 | 说明 |
| --- | --- | --- |
| `0`（及其他未匹配值） | `wideShoulderRGB(uchimura(exposed), exposed, 0.50, 0.50, 1.0)` | Uchimura 曲线 + 宽肩部保色压缩（兜底默认分支） |
| `1` | `agxEotf(agx(exposed))` | 完整 AgX（含 `agx()` 编码曲线与 EOTF，避免旧版只做 pow 导致发黑的缺陷） |
| `2` | `wideShoulderRGB(khronosPbrNeutral(exposed), exposed, 0.50, 0.46, 1.0)` | Khronos PBR Neutral + 宽肩部高光延伸（保色相） |
| `3` | `wideShoulderRGB(acesFilmic(exposed), exposed, 0.60, 0.619, 0.542)` | ACES Filmic + 宽肩部高光处理 |
| `4` | `uncharted2(exposed)` | Uncharted 2（Hable）色调映射 |
| `5` | `reinhardJodie(exposed)` | Reinhard Jodie 亮度比色调映射 |
| **`6`（默认 `postTonemapMode=6`）** | `aces2DisplayLinear(exposed)` | **ACES 2.0 显示线性映射**（LUT 由 `aces2_bake_lut.comp` 预烘焙，在 `PostFx.cpp` 加载后处理链） |

### 17.3 后处理 pass 链与色彩管理参数

- 在 `PostFx.cpp` 中确认加载/录制的后处理 SPV 包括：
  - `rr_local_tonemap.comp.spv`（局部/分区色调映射）
  - `rr_display_post.comp.spv`（显示主后处理 pass）
  - `bloom_composite.comp.spv`（泛光合成，默认强度 `postBloomStrength = 0.3`）
  - `aces2_bake_lut.comp.spv`（ACES 2.0 LUT 烘焙）
  - 另外还有云雾与光柱合成：`volumetric_cloud_composite.comp`、`fog_froxel_composite.comp`、`god_ray_composite.comp`、`vol_restir_composite.comp`。
- 镜头光斑：参数 `camFxLensFlare = 1.0`（默认启用镜头光斑效果），公共实现 `post_lens_flare_common.glsl`（被 `post_display_common.glsl` 和 `rr_camera_fx.comp` include；该头文件本地存在但未被 Git 跟踪，见 §21）。色彩分级在分级空间 `pow(displayLinear, 1/gamma)` 中进行（对应 UI 子页 `PAGE_ADV_COLOR_GRADE = 27`“调色预设与分级”）。
- 抖动（Dither）：`postDitherScale = 1.05`（减少 8-bit SDR 色带）。
- 色彩管理默认值：`colorManageKelvin = 9000`（色温偏冷 9000K 基准）、`colorManageTint = -0.07`（色调微调）、`gamutCompress = 0`（色域压缩默认关闭）。
- HDR 与亮度标尺：默认 **`hdrEnabled = False`（默认 SDR）**，HDR 开启时的亮度基准参数为 `hdrReferenceWhiteNits = 302.0`（参考白亮度 nits）、`hdrPeakNits = 1000.0`（峰值亮度 nits）。

---

<a id="zh-nn"></a>

## 18. 本地神经模型全表（代码核实：结构、UBO 字节数与默认生效状态）

本仓库包含自训练的微型前向神经网络。下表按**非注释代码**核对，不沿用旧 README 的“11 个现役”口径：

- 权重 UBO 字节数直接由各 `.comp` 中 `uniform` 块的 `uvec4 Wk[N]`、`uvec4 bk[M]` 数组长度计算（每个 `uvec4` = 16 B，打包 8 个 FP16 半精度值），并与前向宏展开的行宽核对。**核对中发现头文件注释有 2 处字节数写多了 16 B**：云天气网络注释写 3,408 B，代码数组实际为 3,392 B；云时域 resolve 注释写 2,224 B，代码数组实际为 2,208 B——本表以代码数组计算值为准。
- 网络权重前向计算普遍采用 `unpackHalf2x16` 解包 FP16 权重做点积（`dotPack8` 每次解 8 个 FP16），不用大局部数组（`ZERO local arrays`），并带有 NaN/Inf 自检回退逻辑。
- 全仓共有 **9 套独立 GLSL MLP 权重网络（10 个前向入口函数）+ 1 套带哈希嵌入与在线训练的 LOD 神经场 = 10 套独立参数模型**。雾网络的 `evalFogMLP8FarTintPrebiased` 与 `evalFogMLP8` 共用同一个 `fogNn` 权重 UBO（前者是面向远景光柱预偏置 `pb0..pb7` 的调用入口变体），因此不重复计为第 10 套 GLSL 网络。

| # | 网络 / 前向函数 | 公共头文件与权重 UBO | 结构（代码核实）与激活 | UBO 字节数（数组求和） | 默认场景是否执行 |
| --- | --- | --- | --- | --- | --- |
| 1 | 雾神经多次散射：`evalFogMLP8` / `evalFogMLP8FarTintPrebiased`（同权重的两个入口） | `fog_neural_mlp_common.glsl`，UBO `fogNn` | `16 → 32 (SiLU) → 32 (+res, SiLU) → 8`，输出多散射分布/太阳色调/环境冷暖 | **3,728 B**（W: 64/128/32，b: 4/4/1） | **默认执行**：`fogNeuralMsStrength=1.5`（`nnBlend=1.0`），满足 `sampleVisibleFromCam` 且散射能量 > 1e-5 时满权重混合神经多次散射；屏幕光柱远景段在对应优化宏与 `s_farNnBlend > 0` 下执行预偏置版 |
| 2 | 水体体积神经 3D LUT：`evalWaterVolumeMLP4` | `water_volume_mlp_common.glsl`，UBO `waterVolNn`（`water_volume_lut.comp`） | `16 → 32 (SiLU) → 32 (+res, SiLU) → 4` | **3,472 B**（W: 64/128/16，b: 4/4/1） | **默认执行**：生成 32×32×16 水下光学 LUT，近水面按 `smoothstep(0, 0.08, depthU)` 平滑混合 |
| 3 | 水体焦散神经 resolve：`evalWaterCausticMLP4` | `water_caustic_mlp_common.glsl`，UBO `causticNn`（`water_caustic_resolve.comp`） | `16 → 16 (SiLU) → 16 (+res, SiLU) → 4`，带 NaN 自检 | **1,232 B**（W: 32/32/8，b: 2/2/1） | **默认执行**：`WATER_CAUSTIC_NEURAL_RESOLVE=1` 且默认 `waterFftWaveShape=0` ⇒ `hpMode=false` 进入神经分支（若改为非 0 波形则切到 HPWater À-trous 滤波分支） |
| 4 | 自动曝光神经残差：`evalAeResidualMLP4` | `ae_neural_mlp_common.glsl`，UBO `aeNn`（`rr_ae_adapt.comp`） | `16 → 16 (SiLU) → 16 (+res, SiLU) → 4` | **1,232 B**（W: 32/32/8，b: 2/2/1） | **条件执行**：`RR_AE_NEURAL_RESIDUAL=1` 编译开启；在曝光 pass `ae.enabled != 0`（默认 `autoExposureEnabled=True`）且直方图样本非空时执行 |
| 5 | LOD 神经辐射场（哈希嵌入 + MLP，含在线训练） | `lod_neural_common.glsl`（`lod_neural_train.comp` / `lod_neural_infer.comp`） | 2 级哈希嵌入（每级 4096 槽，参数区 16,384 项）+ `20 → 24 → 24 → 8` MLP（1,312 参数），总参数 **17,696**，Adam 优化器更新 | 不在 std140 UBO（走 storage buffer `nnWeights.w[]`） | **本地 7 管线代码可执行**（7 个 SPV 现已全部入库；驱动 7 管线的 `NativeLod.cpp` 改动尚未提交）；远端 HEAD 自身的 3 管线代码只依赖另外 3 个本就在库的 SPV（见 §15.4） |
| 6 | 云天气图神经残差：`evalWeatherMLP3` | `cloud_weather_mlp_common.glsl`，UBO `wNn`（`cloud_neural_map.comp`） | `16 → 32 (SiLU) → 32 (+res, SiLU) → 3`（tanh） | **3,392 B**（W: 64/128/12，b: 4/4，无 `b2` 输出偏置） | **默认不执行**（`cloudEnabled=False`）；开启体积云且在 `applyNeural` 分支下执行 |
| 7 | 云多次散射/在线残差 MLP：`evalFroxelMLP7`（及 `evalFroxelMLP`） | `cloud_neural_mlp_common.glsl`，UBO `nn`（被 `cloud_neural_ms_cache.comp` 与 `cloud_online_residual.comp` 共用） | `24 → 64 (SiLU) → 64 (+res, SiLU) → 7`（分段 softplus / tanh / sigmoid，按分量区间用指数/除法公式实现） | **12,416 B**（W: 192/512/56，b: 8/8，无 `b2` 输出偏置；合计 776 个 uvec4 × 16 B） | **默认不执行**；开启体积云后在多次散射缓存与在线残差 pass 执行 |
| 8 | 云时域神经 resolve：`evalCloudResolveMLP4` | `cloud_resolve_mlp_common.glsl`，UBO `resNn`（`volumetric_cloud_resolve.comp`） | `16 → 24 (SiLU) → 24 (+res, SiLU) → 4` | **2,208 B**（W: 48/72/12，b: 3/3） | **默认不执行**；开启体积云且 `temporalMode` 触发时域 resolve 时执行 |
| 9 | 云时空神经超分 ST-NCSR：`evalCloudStSrMLP10` | `cloud_sr_mlp_common.glsl`，UBO `srNn`（`volumetric_cloud_composite.comp`） | `32 → 32 (SiLU) → 32 (+res, SiLU) → 10` | **4,896 B**（W: 128/128/40，b: 4/4/2） | **默认不执行**；开启体积云后在合成超分阶段执行 |
| 10 | 天空静态大气神经修正：`evalSkyAtmosphereMLP8` | `sky_neural_mlp_common.glsl`，UBO `skyNn`（`sky_atmosphere.comp`） | `16 → 32 (SiLU) → 32 (+res, SiLU) → 8` | **3,728 B**（W: 64/128/32，b: 4/4/1） | **默认不执行**：位于 `cam.skyModelParams.x <= 0.5`（非动态大气）分支的 `#if SKY_NEURAL_ATMO_V1` 内；默认 `dynamicSkyCloudMode=1` 走 `skyHilEvaluateLightDynamic` 而不走此分支 |

> 注：第 6、7 行的云天气网络（`cloud_weather_mlp_common.glsl`）与云多次散射网络（`cloud_neural_mlp_common.glsl`）输出层不带偏置参数数组（无 `b2`），其余带 `b2` 的网络按 8 个 FP16 槽整块对齐预留。因此各 UBO 字节数严格等于 `Wk`/`bk` 数组元素个数之和 × 16 B。此外仓库还随包分发 `orion_farfield.dll`，但 C++ 当前未引用其模块名，且仓库内没有它的源码/模型定义，故不计入本地神经模型表。

<a id="zh-defaults"></a>

## 19. 关键配置默认值速查表

下表数值全部核对自 `src/main/resources/rtx-settings.default.json` 及 C++/Java 非注释代码。配置 JSON 共 **322 个顶层键**（本地工作树含本地新增项）；本表只列最影响画面与性能的核心项。

### 19.1 降噪、超分、帧生成

| 键 | 默认值 | 说明 |
| --- | --- | --- |
| `denoiserMode` | `0` | `0=DLSS RR`、`1=NRD（暂等同未降噪）`、`2=关闭（未降噪原始输出）` |
| `rrMode` | `4` | DLSS RR 档位：4 = `eUltraPerformance`；0=MaxPerf、1=Balanced、2=MaxQuality、3=DLAA |
| `upscalerMode` | `0` | `1` 且 `denoiserMode=0` 时切到 DLSS SR |
| `srMode` | `2` | SR 模式值（非自定义比例时按模式映射） |
| `fgMultiplier` | `0` | 帧生成关闭（默认原始帧输出） |
| `reflexMode` | `2` | Reflex 延迟控制模式 |
| `slDevPlugins` | `False` | Streamline 开发插件标志 |

### 19.2 光追、GI、局部光与 SHaRC

| 键 | 默认值 | 说明 |
| --- | --- | --- |
| `indirectMode` | `1` | 开启间接光（SHaRC update+query 模式低字节 3） |
| `giBounces` | `8` | GI 最大弹射次数（JNI 限制 0..8） |
| `giNearRate` | `2` | 近景 GI 采样倍率/间隔参数 |
| `giRoulette` | `1` | Russian Roulette 路径终止 |
| `aoNearSamples` / `aoMidSamples` | `5` / `0` | 近景/中景 AO 采样数 |
| `sunShadowSamples` | `1` | 太阳阴影采样数 |
| `directLightMode` | `0` | VPT ReSTIR DI 时空 reservoir / 空间复用开关（0 = 关，走灯格 RIS/MIS；1 = 在满足其他编译/运行条件时放开） |
| `localLightRisCandidates` | `16` | 局部光灯格 RIS 候选数 |
| `localLightAreaSamples` | `1` | 局部光面积光源采样数 |
| `localLightIntensity` / `localLightMaxDistance` | `1.1` / `2.0` | 局部光强度与距离尺度参数 |
| `localLightShapeShadow` | `True` | 局部光形状阴影开关 |
| `dynamicLightIntensity` | `1.0` | 动态光源强度倍率 |
| `noDirectLightAmbient` | `0.0032` | 无直接光环境底亮度 |
| `serEnabled` | `True` | 启用 SER（Shader Execution Reordering）管线变体 |
| `sparseRatePercent` | `30` | 稀疏采样比例百分比（写入 `sparseParams[1]`） |

### 19.3 材质与玻璃

| 键 | 默认值 | 说明 |
| --- | --- | --- |
| `pomDepth` / `pomSharp` | `0.03` / `True` | POM 深度与锐利模式 |
| `trueSubsurfaceScattering` | `True` | 真次表面散射（`rgen_local_sss.glsl`） |
| `entityArmorMetal` | `True` | 实体护甲金属度规则 |
| `glossyRoughLod` | `True` | 高光材质粗糙度 LOD |
| `materialReflectCausticStrength` | `2.0` | 玻璃/材质反射硬核焦散强度 |

### 19.4 水体与焦散

| 键 | 默认值 | 键 | 默认值 |
| --- | --- | --- | --- |
| `waterFftEnabled` | `True` | `waterPhysicalPhase` | `True` |
| `waterFftWaveShape` | `0`（决定神经焦散分支） | `waterReflectionInterval` | `1` |
| `waterFftAmplitude` | `0.5` | `waterCausticDepthDiffusion` | `0.5` |
| `waterFftChoppiness` | `3.0` | `waterCausticDispersion` | `1.0` |
| `waterFftDetail` / `waterFftDetailWeight` | `0.3` / `3.0` | `waterCrestBacklit` | `2.0` |
| `waterFftSwellWeight` | `2.0` | `waterStyleCausticStrength` | `1.15` |
| `waterFftTilePeriod` | `36.0` | `waterStyleDensityScale` | `2.1` |
| `waterFftWindSpeed` | `2.0` | `waterStyleFineScale` / `waterStyleMidScale` | `0.65` / `0.75` |
| `waterStyleSwellScale` | `0.95` | `waterStyleTintMix` | `0.63` |
| `waterStyleWaveScale` / `waterStyleWaveSpeed` | `0.8` / `1.5` | `waterSssStrength` / `waterSssBoost` | `1.0` / `2.0` |
| `waterSssNonlinear` / `waterSssPhaseG` | `1.0` / `0.8` | `rainRippleStrength` / `rainRippleSize` | `2.15` / `1.0` |
| `puddleRippleStrength` | `6.0` | — | — |

> 注：配置 JSON 中**不存在 `waterFftRes` 键**；FFT 分辨率是 C++ 常量 `WATER_FFT_RESOLUTION = 512`。

### 19.5 天空、大气、雾、体积云与 LOD

| 键 | 默认值 | 说明 |
| --- | --- | --- |
| `cloudEnabled` | `False` | **体积云默认关闭** |
| `dynamicSkyCloudMode` | `1`（Java 默认，兼容别名 `udsSkyCloudMode`） | 动态大气模型开关（`skyModelParams[0]=1.0`） |
| `cirrusEnabled` | `True` | 高层卷云开启（`cirrusAltitude=9500.0`，其余 cirrus 密度/覆盖/速度/亮度参数均为 1 或 0） |
| `atmoRayleighScale` / `atmoMieDensityScale` / `atmoMieAnisotropy` | `2.0` / `2.3` / `0.68` | Rayleigh/Mie 散射倍率与 Mie 不对称参数 g |
| `atmoOzoneScale` / `atmoMultiScatterScale` | `0.85` / `2.0` | 臭氧吸收倍率与多次散射倍率 |
| `atmoAerialPerspectiveScale` / `atmoNightAirglowScale` | `0.95` / `1.0` | 空气透视倍率与夜间气辉倍率 |
| `fogEnabled` | `True` | 雾与体积光开启 |
| `fogNeuralMsStrength` | `1.5` | 雾神经多次散射强度（`clamp` 上限 1.5，`nnBlend` 达 1.0） |
| `fogGroundAnchorStrength` | `1.0` | 贴地雾锚定强度 |
| `fogGroundMistEnabled` | `False` | 独立贴地薄雾层默认关（高度 1.0、消光 0.45、距离 50.0、速度 0.5） |
| `groundAerialStrength` / `groundAerialOcclusion` | `2.0` / `0.7` | 地面空气透视强度与遮挡 |
| `volumetricRestir` | `1` | VolReSTIR 体积光重采样开启（零局部光且无诊断模式时自动跳过） |
| `builtinLodEnabled` | `True` | 内置 LOD 开启（需 DH 光栅 LOD 与 DH 纹理未激活） |
| `builtinLodDistanceChunks` | `256` | 内置 LOD 距离（区块） |
| `builtinLodQuality` / `builtinLodNeuralMode` | `4` / `3` | LOD 质量档位与神经模式（3 为最高档模式值，0..3） |

### 19.6 后处理、曝光、色彩与 HDR

| 键 | 默认值 | 说明 |
| --- | --- | --- |
| `autoExposureEnabled` / `autoExposureCompensation` | `True` / `0.5` | 自动曝光开关与补偿 |
| `postTonemapMode` | `6` | 6 = `aces2DisplayLinear`（ACES 2.0 显示映射）；0=Uchimura、1=AgX、2=Khronos Neutral、3=ACES Filmic、4=Uncharted2、5=Reinhard Jodie |
| `postBloomStrength` / `postDitherScale` | `0.3` / `1.05` | 泛光强度与输出抖动缩放 |
| `camFxLensFlare` | `1.0` | 镜头光斑强度 |
| `colorManageKelvin` / `colorManageTint` / `gamutCompress` | `9000` / `-0.07` / `0` | 白平衡色温/色调与色域压缩 |
| `hdrEnabled` | `False` | 默认输出 SDR；开启后参考白 `hdrReferenceWhiteNits=302.0`、峰值 `hdrPeakNits=1000.0` |

<a id="zh-build"></a>

## 20. 构建、着色器部署与打包分发

### 20.1 Java / 模组构建与发行包内容

- 仓库根有 Gradle Wrapper（`gradlew` / `gradlew.bat`）。由于 `gradle.properties` 硬编码了 `org.gradle.java.home=D:/RTX`，在干净机器上构建前需要先修正 JDK 路径（`org.gradle.java.home` 指向 JDK 25，或设置合适的工具链路径）。
- `gradlew build` 在 `build/libs/` 生成模组 JAR，同时触发 `distZip` 任务生成 **`build/distributions/<project.name>-<version>.zip`**。ZIP 内部包含：
  - `mods/<模组 JAR>`：包含 Java class、Mixin 配置、`fabric.mod.json`、默认设置 `rtx-settings.default.json`、`natives/windows/` 下的 18 个 DLL（约 125.8 MB）、`shaders/` 运行时资源，以及许可证/声明文件。
  - `shaders/` 目录（发行包级共享 shader 目录）：**注意 `build.gradle` 的取源优先级缺陷**——如果开发机上存在未跟踪的 `run/shaders` 目录且其中包含了清单要求的全部文件，打包会**优先从 `run/shaders` 复制**；否则回退到 `src/main/resources/shaders`。这意味着开发机本地调试产生的未提交 shader 可能静默进入发行 ZIP，存在可复现性风险。
- 打包时 `.bak_*` 文件和资源根目录重复 `rtx_backend.dll` 会被 `processResources` 与 `jar` 双重排除，**不会进入 JAR**，但仍占用 Git 仓库体积。

### 20.2 原生 C++ 编译现实与 `_deploy_stale_spv.py`

- **原生 DLL 不是靠干净 clone 直接 CMake 编译出来的**：`cpp/CMakeLists.txt` 虽被 Git 跟踪，但无条件引用了仓库中不存在的 `cpp/tools/precache/main.cpp`，并要求 `cpp/deps/NRD`（链接 `NRD.lib`）和 `cpp/deps/streamline/include`（`cpp/deps/` 被 `.gitignore` 忽略，未配置为 submodule），同时也没有引入仓库内其他子模块。因此仓库的可复现构建方式是：**直接消费 `src/main/resources/natives/windows/rtx_backend.dll` 这个随 Git 提交的预编译原生二进制**，`gradlew build` 不需要本机安装 C++ 编译器或 Vulkan SDK。
- **着色器宏变体的真实编译/部署脚本是仓库根目录的 `_deploy_stale_spv.py`**（Git 跟踪）：
  - 硬编码 `GLSLANG = r'C:\VulkanSDK\1.4.309.0\Bin\glslangValidator.exe'` 与 `SPIRV_DIS = r'C:\VulkanSDK\1.4.309.0\Bin\spirv-dis.exe'`（非通用路径）。
  - 它不是简单的单文件编译，而是维护一套**指纹清单（`cpp/shaders/.deploy_fingerprint.json`）**：为每个 SPV 记录源文件 `source`、完整宏列表 `flags`（`BASE_FLAGS + RT_COUNTERS_FLAGS + RMISS_SLIM_FLAGS + 变体 EXTRA_FLAGS`）、源文件及其递归 include 闭包的每个文件内容 MD5（`sources`）、以及产物 SPV 的 MD5（`spv`）。只有指纹逐项一致才跳过重编，解决了“只改 `-D` 宏或 include 头文件但源文件 mtime 不变导致旧 SPV 被误用”的痛点。
  - 变体宏示例（`rt_test_sharc_update.rgen.spv`）需要 6 个宏同时传入：`-DSHARC_UPDATE=1`、`-DORION_K2_TRANSPORT`、`-DORION_K2_MATERIAL_INLINE`、`-DORION_K2_INDIRECT_STAGE`、`-DORION_K2_CONSUMER_MAT_REUSE_ONLY`、`-DCLOUD_SHADOWS=0`（`_ser` 版再加 `-DRT_ENABLE_SER`）。
  - 编译后使用 `spirv-dis` 做**反汇编双向断言**：开启计数档（`ORION_RT_STAGE_COUNTERS=1`）时，引用 `rt_stage_counters.glsl` 的 SPV 反汇编必须出现 Binding 93 装饰且计数器原子写数量达标；关闭档时必须不出现 Binding 93；带 `ORION_RMISS_SLIM=1` 时 `rt_test.rmiss.spv` 哈希必须与关档基线不同。
  - 部署时同步三处目录并校验逐文件哈希一致：`run/shaders`、`src/main/resources/shaders`、`build/resources/main/shaders`。

<a id="zh-engineering"></a>

## 21. 工程现状、审计发现与已知陷阱

本节汇总对远端仓库工程规范与本地工作树的审计结论。这里区分两类对象：**远端 `origin/main`（`db87998`）的实际状态**与**本地未提交工作树新增的隐患**。

### 21.1 CI 与分支治理（远端现状）

- **GitHub Actions 近期全部失败**：通过 GitHub API 核验，`main` 最近 10 次 workflow run（含 `main` 分支和开放 PR #1 `ILingLuoY:feat/neoforge-compat`）`conclusion` 全部为 `failure`。`main` 最近一次失败 run ID 为 `51540606424`（job ID `159288356125`）。唯一的 workflow 是 `.github/workflows/shader-check.yml`（只检查 shader），**没有 Java 单元测试 CI、没有 Gradle 构建/打包 CI、没有原生编译 CI**。
- **`main` 无分支保护**：GitHub API 返回 `protected = false`，无 required status checks；尽管 `main` 上 CI 一直红灯，仍可直接 push。仓库三种合并方式全开、`delete_branch_on_merge = false`。
- **Release 与 Tag 均为 0**：尽管 `mod_version` 已到 `alpha-0.69`，仓库没有任何 Git tag 或 GitHub Release，版本发布与源码 commit 不可追溯对应。
- **本机用正确工具链复核 `ci/check_shaders.py` 的精确结果**（使用本机 Vulkan SDK `1.4.309.0` 的 `glslangValidator`）：
  - 对 **HEAD 干净导出快照**：175 个随包跟踪 SPV 中，**133 个编译 OK**，**41 个报“源码不存在”**，**1 个真实进入编译器后失败**（`133 + 41 + 1 = 175`）。
  - 对 **本地工作树**：194 个顶层 SPV 中，**136 个编译 OK**，**56 个报“源码不存在”**，**2 个失败项**——但其中 `rt_displaced.rint.spv` 失败原因根本不是编译错误，而是脚本直接返回 `"无法从文件名判断 stage（扩展名 '.rint' 不在 STAGE 表里）"`。**真正进入 glslang 并产生编译报错的只有 `rt_test_sharc_update.rgen.spv` 1 个**（`136 + 56 + 2 = 194`）。
  - **当前远端最新提交（`dd7d832`）的推算账目**：原有 175 个文件未改动，依赖提交新增 5 个跟踪 SPV，按同一脚本规则合计为 **180 个随包 SPV = 134 OK（原 133 + 新入库且 CI 参数实测通过的 `lod_direct_audit`）+ 45“源码不存在”（原 41 + 4 个无源码二进制 LOD SPV）+ 1 个 `rt_test_sharc_update` 宏表假阳性 = 180**。
  - 而 `rt_test_sharc_update.rgen.spv` 的报错 `rgen_main_body.glsl` 中 `'WaterTransmissionInfo' : undeclared identifier`（HEAD 在 2914 行、本地在 3054 行）**是 CI 脚本宏参数过期造成的假阳性**：`ci/check_shaders.py` 的 `VARIANTS` 只给该目标传了 `-DSHARC_UPDATE=1` 加基础宏，缺 `_deploy_stale_spv.py` 中另外 4 个宏（`ORION_K2_TRANSPORT`、`ORION_K2_MATERIAL_INLINE`、`ORION_K2_INDIRECT_STAGE`、`ORION_K2_CONSUMER_MAT_REUSE_ONLY`）和 `-DCLOUD_SHADOWS=0`。用完整 6 宏在本机 SDK 1.4.309 实测 `exit=0` 编译通过。**因此源码本身在正确宏下可以编译，失败根因是 CI 脚本与真实部署脚本脱节**。

### 21.2 `ci/check_shaders.py` 脚本本身的 6 个工程缺陷

1. **`source_for(spv)` 硬编码映射严重不足**：除 `VARIANTS` 字典里 5 个特例外，一律返回去掉 `.spv` 后的裸文件名（例如 `rt_test_material.spv` → 查找无扩展名的 `rt_test_material`，找不到实际的 `rt_test_material.rcall`；`rt_test_k1.rchit.spv` 等宏变体源码是 `rt_test.rchit` 而不是独立同名文件），把 41 个（本地 56 个）变体/特殊后缀产物全部误报为“源码不存在”，掩盖了“哪些 SPV 是真孤儿”的判断。
2. **`STAGE` 字典漏了 `.rint` 扩展名**：导致本地 `rt_displaced.rint` 源码根本没被 glslang 验证，直接计入失败。同理 callable 源码 `.rcall` 也没被纳入独立源码编译列表（只能靠碰巧同名映射，实际映射也错了）。
3. **从不校验随包 SPV 与源码编译产物的新鲜度/一致性**：脚本名字和注释暗示“检查源码与随包 SPV 对应”，但实际实现只把源码编译到临时目录检查“能不能编过”，**从不比较新编译输出的字节/哈希与仓库内随包 SPV 是否一致**（也无法发现预编译 SPV 是用过期源码或错误宏编的；第 3 步只对比 `cpp/shaders` 与随包目录两份磁盘副本的字节并打印非失败的 drift 提示，干净 CI runner 上没有 `cpp/shaders` SPV 副本时直接跳过）。另外它用非递归的 `os.listdir`，注释中提到的 `tools/audit_spv_freshness.py` 在仓库中并不存在（`/tools/` 被 `.gitignore` 忽略，只有 `tools/perf_step0.py` 被强制/显式跟踪）。
4. **非递归扫描 + 严格 UTF-8 解码在 Windows 中文环境下崩溃**：`subprocess.run(..., text=True)` 未指定 `errors='replace'`，本地 Windows 跑全量检查时触发 `UnicodeDecodeError`（glslang 输出非 UTF-8 字节导致 `_readerthread` 线程抛异常崩溃，可能静默吞掉编译诊断）。
5. **Workflow 工具链准备回退与供应链安全**：GitHub Actions 日志显示“准备 glslang”步骤回退到了 Ubuntu 系统自带的 glslang（日志出现 warning，SER 扩展断言检查被跳过）。workflow 恢复 Vulkan SDK 缓存后用 `find` 定位 `glslangValidator` 失败即回退；下载 Vulkan SDK tar.xz 使用 `curl ... | tar` **未校验 SHA256**；Actions 使用 `@v4` 可变 tag 而非固定 commit SHA。

### 21.3 预编译 SPV / 源码仓库卫生与二进制入库

- **大文件直接进 Git（无二进制 LFS）**：`.gitattributes` 没有 Git LFS 规则，本机 `git-lfs` 也未安装。GitHub API 报告仓库 `size` 约 365,691 KiB（约 **357 MiB**），这对开源拉取/CI checkout 都是沉重负担。主要大文件：
  - 18 个 DLL 共约 **125.8 MB**：`nvngx_dlss.dll`（56.2 MB）和 `nvngx_dlssd.dll`（46.1 MB）超过或逼近 GitHub 50 MB 单文件告警线。
  - PNG 约 **98.7 MB**：其中 `rt_end_atlas.png` 约 **82.1 MB**（**超过 GitHub 50 MB 硬告警线**）、`rt_star_map.png` 约 16.1 MB。
  - UDS `.bin` 3 个共约 44 MB；`cpp/shaders/` 下甚至跟踪了一个约 **27.1 MB 的 `DistantHorizons-*.jar`**（`build.gradle` 把它当作 `dhCoreJar` fallback 用 `compileOnly files(...)` 引用）——把第三方依赖 JAR 放在 shader 源码目录里极不规范，应放 `libs/` 或用 Maven/ModMaven 依赖声明。
  - 远端 `src/main/resources/shaders` 跟踪 175 个 SPV（约 29.7 MB），而本地 `cpp/shaders` 同时存在源码与同名编译产物 SPV，两套 `.spv` 并存容易失同步（事实也已发生：多处部署靠 `_deploy_stale_spv.py` 三目录对哈希维持）。
- **垃圾、备份与孤儿文件跟踪进仓库**：
  - `src/main/resources/shaders` 中有 **12 个 `.spv.bak_pre_...` 备份文件**，以及点文件 `.rahit.spv`、通用残留名 `rgen.spv` / `comp.spv` / `rahit.spv` / `rchit.spv`、`rt_test.rgen.normal.spv`、`sky_atmosphere.comp.brut.spv` 等（`.gitattributes` 或 `.gitignore` 想忽略它们却未阻止已跟踪文件）。JAR 打包虽然排除了 `.bak_*` 和点文件，但 `.normal.spv`、`.brut.spv`、`rgen.spv` 等非点非 `.bak` 文件**满足 `rtxRuntimeShaderFiles` 规则，会被打进 JAR 并在启动时释放到用户 `gameDir/shaders`**（即使运行时从不加载它们）。
  - 6 个旧 Bruneton `precompute_*.comp.spv` 仍在资源目录且 C++ 0 引用；旧版云着色器 `volumetric_clouds.comp` / `v2` / `v3` / `v4` 等 SPV 残留。
  - 仓库根目录跟踪了一个**文件名就是一个单引号 `'` 的空文件**（`.gitignore` 里专门写了 `/'` 规则但文件早已 tracked），根目录还有 `rtx-settings.default.json.bak_pre_freeze_...` 与 `src/main/resources/` 根目录下的重复 `rtx_backend.dll` 和两个 `.dll.bak_*`（这些 JAR 打包已排除）。
  - `docs/` 跟踪了 **63 个文件**，大量是开发交接/顾问咨询文档与历史快照，而非面向用户的正式文档；`cpp/shaders/` 里还有 `.dis` / `.spvglslc` 等反汇编调试残留。

### 21.4 远端依赖完整性与未跟踪文件复查（含 `dd7d832` 补齐结果）

1. **本次已补齐提交到 GitHub 的 15 个依赖文件（提交 `dd7d832`）**：
   - 8 个此前未跟踪的 shader 头文件：`solar_radiance_common.glsl`、`sky_cirrus_sheet.glsl`、`lod_factor_probe.glsl`、`fog_sun.glsl`、`lod_far_light.glsl`、`post_lens_flare_common.glsl`、`rgen_orion_lod_compose.glsl`、`sky_overcast.glsl`；
   - 自包含 C++ 头文件 `cpp/backend/CloudCityField.h`（被本地未提交的 `OrionInternal.h` 以 `#include "CloudCityField.h"` 引用）；
   - 教师捕获审计源码 `cpp/shaders/lod_direct_audit.comp`（含 `lod_factor_probe.glsl` 等 include；在本机以 CI 的 `BASE_FLAGS` 对 `vulkan1.2` 与 `vulkan1.4` 实测 `glslangValidator` 编译退出码均为 0）及 `lod_direct_audit.comp.spv`；
   - 4 个本地 7 管线 `NativeLod.cpp` 必需、但原先未跟踪的 LOD 神经 SPV：`lod_neural_refill.comp.spv`、`lod_neural_validate.comp.spv`、`lod_neural_validate_ema.comp.spv`、`lod_neural_finalize.comp.spv`。
   入库后，远端已跟踪全部 7 个 LOD 神经 SPV；后续再提交本地修改的 shader 源码或 `NativeLod.cpp` 时，**不会再因漏 `git add` 上述头文件或 SPV 而导致干净 checkout 出现 `#include` 缺失或神经 LOD 缺 SPV 文件**。这些头文件在远端 HEAD 现有 shader 源码里尚未被 include（那些 `#include` 调用方改动仍在本地未提交），因此对 HEAD 现有编译零副作用。
2. **更正“远端缺 4 个 LOD SPV 导致神经 LOD 跳过”的旧结论**：远端 HEAD 自身的 `NativeLod.cpp` 是 3 管线版本，所需的 3 个 SPV 本就已全部在库，干净克隆远端 `main` 并不存在因缺这 4 个 SPV 导致神经 LOD 初始化跳过的问题（详见 [§15.4](#zh-lod)）。
3. **故意保持未跟踪、未单独提交的 4 个本地 Java 文件**：`src/main/java/com/example/client/config/SkyPreset.java` 以及 `src/client/java/com/example/client/` 下的 `SkyCycle.java`、`SkySettings.java`、`mixin/TextFeatureRendererMixin.java` **仍未跟踪**。原因：
   - 远端 HEAD 已提交的 Java 源码**不引用** `SkyPreset` / `SkyCycle` / `SkySettings`（在 HEAD 剥离注释后检索均为 0 命中），所以 HEAD 的 Java 编译本身不依赖它们；`TextFeatureRendererMixin` 未被任何已跟踪 Mixin JSON 或源码引用。
   - 本地 `SkySettings.java` 非注释调用了 `NativeVulkan.applyCirrusSettings`，而该方法在 HEAD 已提交的 `NativeVulkan.java` 中**不存在**（属于本地未提交的 `NativeVulkan.java` 改动）。如果只提交这 3 个 Java 文件而不提交对应的本地 `NativeVulkan.java` / `RTXSettingsConfig.java` 等改动，**远端干净克隆的 Java 编译反而会立即报错**。它们应与对应的本地 Java 改动一起在未来统一审查提交。
4. **对当前远端 CI 账目的影响**：`dd7d832` 新增了 5 个跟踪 SPV。按 `check_shaders.py` 的 `source_for` 规则，其中 4 个无源码的二进制 LOD SPV 会新增计为 4 个“源码不存在”，`lod_direct_audit.comp.spv` 对应源码已存在且 CI 参数实测编译通过（新增 1 个 OK），具体推算账目见 §21.2 更新说明。

### 21.5 元数据、路径、许可证与协作规范

- **模板残留与仓库迁移未收口**：
  - `src/main/resources/fabric.mod.json` 的 `contact`（homepage/sources/issues）仍指向旧仓库 `https://github.com/yani-neko7/Orion`，而非现仓库 `https://github.com/1231asadwdfaw/Orion`。
  - `maven_group = com.example`，根包名为 `com.example.*`，主入口类名为模板默认的 `com.example.ExampleMod`。
  - `LICENSE` 为 MIT 许可证，但 copyright 行仍写 `yani-neko7`（若仓库已换手或联合维护，版权归属需核对）。
  - `CHANGELOG.md` 自称版本跟随 `fabric.mod.json`，但实际内容只更新到 `0.43`（当前版本 `alpha-0.69`）。
- **本机绝对路径硬编码**：除 `gradle.properties` 的 `D:/RTX` 外，`_deploy_stale_spv.py` 硬编码 `C:\VulkanSDK\1.4.309.0\Bin\...`；`THIRD_PARTY_NOTICES.md` 引用的 `tools/aces2/` 与 `tools/snow_atlas/` 不在 Git 仓库中。
- **缺少开源协作治理文件**：没有 `CONTRIBUTING.md`、`SECURITY.md`、`CODE_OF_CONDUCT.md`、`CODEOWNERS`、issue/PR 模板、`.editorconfig`、`.clang-format`（原生与 GLSL 代码风格不一）。`.gitattributes` 只有 `gradlew`/`*.bat` 的行尾规则，缺少通用的 `* text=auto eol=lf` 或源码文本规范，导致 Windows 下 `git add`/`git diff` 大量刷 `LF will be replaced by CRLF` 警告。
- **正面项（值得保留）**：
  - 许可证合规文件相对齐全：仓库有 `THIRD_PARTY_NOTICES.md`、`licenses/`（包含 NVIDIA RTX SDK 许可、LGPL/GPL 文本等）以及主动披露未决资产来源缺口的 **`SOURCE_GAPS.md`**（如实列出了 UDS 3 个 `.bin`、源自 `weather.bmp` 的云天气贴图、`rt_end_atlas.png`、星图、icon/cull 等资产的来源/授权缺口待补）。`build.gradle` 的 `jar` 任务会把 `LICENSE`（重命名为 `LICENSE_<项目名>`）、`THIRD_PARTY_NOTICES.md`、`SOURCE_GAPS.md` 和 `licenses/` 打进 JAR。
  - 4 个 Mixin 配置文件引用的所有 Mixin 类**零缺失**；DH 与 Indigo Mixin 都配有存在性门控插件，不会在未安装对应模组时硬加载崩溃。
  - 核心源码在正确的宏参数下（以 `_deploy_stale_spv.py` 部署指纹为准）可以通过 glslang 编译；预编译 SPV 使玩家侧 `gradlew build` 和 JAR 运行无需本机配置 C++ 工具链。

<a id="zh-layout"></a>

## 22. 目录结构总览与许可证 / 第三方声明

### 22.1 仓库目录结构

```text
Orion/
├─ README.md                          # 本文档（中英双语、含目录/技术索引/文件索引）
├─ CHANGELOG.md                       # 更新日志（目前停在 0.43，落后于 alpha-0.69）
├─ LICENSE                            # MIT 许可证文本
├─ THIRD_PARTY_NOTICES.md             # 第三方组件声明
├─ SOURCE_GAPS.md                     # 第三方资产来源/授权缺口主动披露清单
├─ licenses/                          # 第三方许可证全文（NVIDIA RTX SDK、LGPL、GPL 等）
├─ build.gradle                       # Gradle / Loom 构建脚本（含 distZip、资源排除规则）
├─ gradle.properties                  # MC 26.3 / Loader 0.19.5 / mod_version alpha-0.69 / 硬编码 JDK 路径
├─ gradlew, gradlew.bat               # Gradle Wrapper
├─ _deploy_stale_spv.py               # 本地生产用 SPV 宏变体编译 + 指纹增量 + spirv-dis 校验部署脚本
├─ ci/
│  └─ check_shaders.py                # CI 用 shader 编译检查脚本（已知缺陷见 §21.2）
├─ .github/workflows/
│  └─ shader-check.yml                # 唯一 CI workflow（无测试/构建 CI）
├─ docs/                              # 开发记录、交接与顾问文档（63 个跟踪文件）
├─ src/
│  ├─ main/
│  │  ├─ java/com/example/            # ExampleMod、ExampleMixin、RTXSettingsConfig、SkyPreset(未跟踪)
│  │  └─ resources/
│  │     ├─ fabric.mod.json           # 模组声明（contact 仍指向旧仓库）
│  │     ├─ rtx-settings.default.json # 默认设置（322 个顶层键）
│  │     ├─ orion.mixins.json, orion.client.mixins.json, orion.dh.mixins.json, orion.indigo.mixins.json
│  │     ├─ natives/windows/          # 18 个预编译 DLL（rtx_backend.dll + Streamline/DLSS）
│  │     └─ shaders/                  # 随包 SPV 与数据文件（含部分 .bak/孤儿 SPV）
│  └─ client/
│     ├─ java/com/example/client/     # 158 个客户端 Java（GUI、采集、图集、Mixin 等）
│     │  └─ ../vulkan/NativeVulkan.java  # 实际位于 src/client/java/com/example/vulkan/NativeVulkan.java
│     ├─ access/                      # 非源集旧副本目录（3 个同 FQCN 陷阱文件所在）
│     └─ gui/                         # 非源集旧 RTXSettingsScreen.java 所在
└─ cpp/
   ├─ CMakeLists.txt                  # 原生 CMake（依赖未入库 precache 源码与 NRD/Streamline deps）
   ├─ backend/                        # C++ Vulkan / 光追后端源码（Frame、Sharc、NativeLod、VolRestir 等）
   └─ shaders/                        # GLSL 源码（.rgen/.rchit/.rahit/.rmiss/.rcall/.rint/.comp/.glsl）
```

> 补充说明：GitHub 仓库把 `src/client` 同时存在 `java` 子目录和散放的 `access`/`gui` 旧副本目录这一点容易误导新人；构建只认 Loom 配置的 `src/main/java` 和 `src/client/java`。JAR 内正式 DLL 全部来自 `src/main/resources/natives/windows` 下的 18 个文件；`src/main/resources` 根目录那份重复的 `rtx_backend.dll` 已被打包规则排除。

### 22.2 许可证、商标与免责声明

- 项目本体许可证见根目录 `LICENSE`（MIT 许可证文本，当前 copyright 署名 `yani-neko7`，见 §21.5 版权归属提醒）。
- 第三方许可证与许可文本见 `THIRD_PARTY_NOTICES.md` 与 `licenses/` 目录（包括 NVIDIA RTX 相关 SDK、DLSS/Streamline 组件以及 LGPL/GPL 许可组件的条款说明）。
- 第三方资产来源尚未完全闭环的部分已主动记录在 `SOURCE_GAPS.md`（UDS 体素数据、云天气贴图、末地大气贴图、星图与图标等）。二次分发前请阅读 `SOURCE_GAPS.md` 并自行确认相关资产授权与 NVIDIA SDK 再分发条款。
- NVIDIA、DLSS、RTX、Reflex、Streamline 为 NVIDIA Corporation 的商标；Minecraft 为 Mojang Synergies AB 的商标。本项目为第三方非官方模组，与 Mojang、Microsoft 或 NVIDIA 无官方隶属关系。

---

<a id="en-top"></a>

## English

[简体中文](#zh-top) | [English](#en-top)

> **Code-audited documentation & baseline notice**
>
> - This README was rewritten after auditing the **actual non-comment source code** (C++, Java, GLSL, Gradle and Python scripts) rather than trusting comments, file names, or the previous README. Every "enabled by default" claim was checked against three things: frame-recording call sites, preprocessor macro branches, and runtime settings defaults (`src/main/resources/rtx-settings.default.json` + C++/Java constants).
> - **Baseline**: local `HEAD` and remote `origin/main` are synced at commit `dd7d832` (audit baseline `db87998`, README commit `21e00f2`, dependency commit `dd7d832`) (`mod_version=alpha-0.69`). However, the **local working tree contains extensive uncommitted modifications and untracked files**. The documentation below describes the **current local working tree**, explicitly tagging local-only or uncommitted items as `[local uncommitted]`. Where behavior differs on a clean checkout of `origin/main`, the difference is stated directly (most notably the local-only 7-pipeline `NativeLod.cpp` edits versus remote HEAD's 3-pipeline LOD loader, and shader build CI).
> - Performance numbers come from the project's existing benchmark records on an **RTX 4070 Laptop** and are preserved with their original methodology; they were **not re-measured** during this documentation rewrite.

### English Table of Contents

- [1. Overview and Measured Performance](#en-overview)
- [2. System Requirements](#en-requirements)
- [3. Architecture and Runtime Loading Chain](#en-architecture)
- [4. Java-Side Takeover, Asset Capture and Settings UI](#en-java)
- [5. Frame Scheduling and the K1 / K2 Ray-Tracing Pipeline](#en-pipeline)
- [6. Material System (PBR Atlas, Normals/POM, Resolve and Inline Reuse)](#en-material)
- [7. Acceleration Structures: BLAS, OMM, Region Merging, TLAS and Wind Geometry](#en-accel)
- [8. Direct Lighting, VPT Light Grid, ReSTIR DI and Sparse Sampling](#en-direct)
- [9. Indirect GI, Bounces and SHaRC Radiance Cache](#en-gi)
- [10. Glass, Transparency Chain and Reflective Caustics](#en-glass)
- [11. Water: FFT Waves, Physical Phase, Neural Underwater 3D LUT, Caustics and Ripples](#en-water)
- [12. Sky, Hillaire Atmospheric Scattering, Moon/Stars, Cirrus and Aerial Perspective](#en-sky)
- [13. Fog, Volumetrics, Neural Multiple Scattering and VolReSTIR](#en-fog)
- [14. Volumetric Clouds (Off by Default) and Cloud Neural Networks](#en-cloud)
- [15. Built-in LOD and Online-Trained Neural Radiance Field](#en-lod)
- [16. Denoising, Upscaling and Frame Generation: DLSS RR / SR, NRD Status, Raw Output](#en-dlss)
- [17. Auto Exposure, Tone Mapping (ACES 2.0), Post-Processing and Color Management](#en-post)
- [18. Complete Neural Model Inventory (Code-Verified)](#en-nn)
- [19. Key Default Settings Cheat Sheet](#en-defaults)
- [20. Building, Shader Deployment and Packaging](#en-build)
- [21. Engineering Hygiene, Audit Findings and Known Pitfalls](#en-engineering)
- [22. Repository Layout, License and Trademarks](#en-layout)

### Technical Index (by Domain)

| Domain | Section | Key source / shader files | Default status (local worktree) |
| --- | --- | --- | --- |
| PBR materials, atlas, normals | [§6](#en-material) | `material_resolve.glsl`, `material_resolve_glass.glsl`, `rgen_pbr_eval.glsl`, `rchit_helpers_atlas.glsl` | Active (`rt_test.rchit` and K2 inline material paths) |
| POM parallax occlusion | [§6](#en-material) | `rchit_helpers_pom.glsl` | On: `pomDepth=0.03`, `pomSharp=True` |
| Metal/dielectric Fresnel, roughness LOD | [§6](#en-material) | `rgen_pbr_eval.glsl`, `rt_test.rgen` | On: `glossyRoughLod=True`, `entityArmorMetal=True` |
| Foliage wind, SSS, lava, Nether surface | [§6](#en-material) | `wind_common.glsl`, `rgen_local_sss.glsl`, `lava.glsl`, `nether_surface.glsl` | SSS on (`trueSubsurfaceScattering=True`); wind field shared between geometry/AH and shading |
| K1/K2 split legs & material inline/reuse | [§5](#en-pipeline), [§6](#en-material) | `Sharc.cpp`, `rt_test.rgen`, `rt_k2_mat_resolve.comp` | `ORION_K2_SPLIT/SPLIT2/SPLIT3` default on (`k2Four`); inline/reuse on; callable group omitted |
| BLAS, OMM, Region merging | [§7](#en-accel) | `As.cpp`, `Sections.cpp`, `WorldGeometry.cpp` | OMM active; Region merging driven by VRAM ceilings (0.845/0.895) and 4-frame debounce |
| Local-light VPT grid + RIS | [§8](#en-direct) | `vpt_light_grid_common.glsl`, `rgen_local_lights.glsl`, `rt_test.rgen` | Active, `localLightRisCandidates=16` |
| ReSTIR DI (reservoir temporal/spatial reuse) | [§8](#en-direct) | `rt_test.rgen` (reservoir tail), `vpt_restir_spatial.comp`, `vpt_restir_inactive_carry.comp` | **Off by default** (`directLightMode=0`; temporal macro forced to 0 in four-leg K2 stages) |
| Sparse sampling | [§8](#en-direct) | `Frame.cpp`, `rt_test.rgen` | On, `sparseRatePercent=30` |
| SHaRC radiance cache + GI | [§9](#en-gi) | `Sharc.cpp`, `sharc_ubo.glsl`, `sharc_enable.glsl` | On (`indirectMode=1` → mode byte 3 update+query), default 2^20 entries, adaptive block |
| Glass / transparency chain | [§10](#en-glass) | `rt_test.rahit`, `glass_chain_common.glsl`, `material_resolve_glass.glsl` | On, dedicated glass K1 raygen (`k1GlassCode`) |
| Hardcore reflective caustics | [§10](#en-glass) | `rgen_glass_reflection.glsl` | On by default, `materialReflectCausticStrength=2.0` |
| Water FFT | [§11](#en-water) | `Water.cpp`, `water_wave_field.glsl` | On (`waterFftEnabled=True`), resolution constant `WATER_FFT_RESOLUTION=512` |
| Water caustics | [§11](#en-water) | `water_caustic_resolve.comp` | On; default `waterFftWaveShape=0` selects neural resolve (`evalWaterCausticMLP4`) over HPWater À-trous branch |
| Underwater optical 3D LUT | [§11](#en-water) | `water_volume_lut.comp` | On; 32×32×16 LUT evaluated by `evalWaterVolumeMLP4` |
| Hillaire sky LUTs | [§12](#en-sky) | `sky_hillaire_lut.glsl`, `sky_atmosphere.comp` | On; default `dynamicSkyCloudMode=1` uses `skyHilEvaluateLightDynamic` |
| High cirrus | [§12](#en-sky) | `sky_cirrus_sheet.glsl` (header tracked; shader `#include` edit uncommitted) | On (`cirrusEnabled=True`, altitude 9500 m), dedicated settings page |
| Froxel volumetric fog | [§13](#en-fog) | `fog_froxel_light.comp`, `fog_screen_apply.comp` | On (`fogEnabled=True`), 4× downscale, 36 depth slices, conservative tile depth scan |
| Fog neural multiple scattering | [§13](#en-fog), [§18](#en-nn) | `fog_neural_mlp_common.glsl` (`evalFogMLP8`) | **On by default** (`fogNeuralMsStrength=1.5` → `nnBlend=1.0`) |
| VolReSTIR volumetric resampling | [§13](#en-fog) | `VolRestir.cpp`, `vol_restir*.comp` | On (`volumetricRestir=1`), 6 stages interleaved with K2 waves; skipped when zero local lights |
| Volumetric clouds & cloud MLPs | [§14](#en-cloud) | `Clouds.cpp`, `cloud_neural_*.comp`, `volumetric_cloud_*.comp` | **Off by default** (`cloudEnabled=False`); 4 neural MLPs active when clouds enabled |
| Built-in LOD + online-trained neural field | [§15](#en-lod) | `NativeLod.cpp`, `lod_neural_infer.comp`, `lod_neural_train.comp`, `lod_neural_adam.comp` | Config default on (`builtinLodEnabled=True`, 256 chunks, `builtinLodNeuralMode=3`), mutually exclusive with active DH textures; local worktree source is 7-pipeline (`NativeLod.cpp` edits uncommitted; all 7 SPVs now tracked in Git); remote HEAD source is 3-pipeline whose 3 SPVs are all tracked |
| DLSS Ray Reconstruction | [§16](#en-dlss) | `Frame.cpp`, `Nrd.cpp` | **Default denoiser** (`denoiserMode=0`), `rrMode=4` (`eUltraPerformance`), Preset F on all presets |
| DLSS Super Resolution | [§16](#en-dlss) | `Frame.cpp` | Only when `upscalerMode=1` and `denoiserMode=0` (`srMode=2`) |
| NRD denoiser mode | [§16](#en-dlss) | `Nrd.cpp`, `Frame.cpp`, `RTXSettingsScreen.java` | **Inert for full-screen output**: UI and runtime log state it outputs un-denoised result because full-screen NRD inputs have no producers |
| Denoiser Off (raw RT output) | [§16](#en-dlss) | `Frame.cpp` | Supported (`denoiserMode=2`); outputs raw un-denoised RT, never falls back to vanilla rasterization |
| Auto exposure + neural residual | [§17](#en-post) | `rr_ae_adapt.comp`, `ae_neural_mlp_common.glsl` | `RR_AE_NEURAL_RESIDUAL=1` compiled in; `evalAeResidualMLP4` runs when `ae.enabled != 0` (default `autoExposureEnabled=True`) and bins non-empty |
| Tone mapping / ACES 2.0 / color | [§17](#en-post) | `post_display_common.glsl`, `PostFx.cpp` | `postTonemapMode=6` (`aces2DisplayLinear`); SDR default (`hdrEnabled=False`) |

### Source File Index

#### Native C++ backend (`cpp/backend/`)

| File | Responsibility (verified from non-comment code) |
| --- | --- |
| `cpp/backend/Frame.cpp` | Main frame recording and orchestration; CameraUBO population; SR/RR/NRD/raw branch selection; `traceK1K2` invocation; VolReSTIR and LOD neural recording hooks; post-FX |
| `cpp/backend/Sharc.cpp` | K1/K2 SBT assembly (module selection, 5 vs 6 shader groups), `traceK1K2` multi-leg recording, material inline/reuse, `g_k2MatResolvePipeline` (`rt_k2_mat_resolve.comp`) dispatch, SHaRC mode/block parameter encoding (`sharcModeLane`) |
| `cpp/backend/Settings.cpp` | Environment variable and GUI override arbitration (`ORION_K2_SPLIT*`, `directLightMode`), `populateSkyModelParams` and `populateFogExtrasParams` |
| `cpp/backend/OrionInternal.h` | Shared C++ constants, compile-time optimization flags (`k*Opt`), CameraUBO struct and `static_assert` layout offsets, Region BLAS slot constants, `WATER_FFT_RESOLUTION` |
| `cpp/backend/As.cpp` | Acceleration structure build and Opacity Micromap (OMM) pipelines/logic |
| `cpp/backend/Sections.cpp` | Section residency, slot allocation, Region slot retirement (10-frame minimum age) |
| `cpp/backend/WorldGeometry.cpp` | World geometry and Region BLAS grouping, VRAM build/evict ceilings, debounce and compaction budget |
| `cpp/backend/Geometry.cpp` | Geometry buffer upload and scene instance dirty tracking |
| `cpp/backend/FarVoxelRt.cpp` | Far-field voxel RT helpers (`kMaxRegions=16384`, `kMaxLightsPerRegion=192`) |
| `cpp/backend/NativeLod.cpp` | Built-in LOD ray tracing and neural radiance backend (`orionBuiltinLodActive`; local uncommitted worktree source has 7 `lod_neural_*` pipelines + `recordLodDirectCapture`, remote HEAD source is the 3-pipeline `train/adam/infer` version; JNI `setOrionLodNeuralMode`) |
| `cpp/backend/Water.cpp` | FFT water simulation, water caustic map accumulation and resolve pass (`recordWaterCausticMap`), reflection interval and rain ripple inputs |
| `cpp/backend/Sky.cpp` | Sky atmospheric LUT parameters and dynamic-sky mode (`skyModelParams`) branching |
| `cpp/backend/Clouds.cpp` | Volumetric cloud and fog compute pipelines (`cloud_neural_map`, cloud MS cache, fog froxel/god-ray composite) |
| `cpp/backend/VolRestir.cpp` | VolReSTIR pipelines and 6-stage state machine (`recordVolumeRestirWaveStage`), overlap with K2 waves, screen composite |
| `cpp/backend/Vli.cpp` | VPT local light grid data, `vpt_restir_spatial.comp` and `vpt_restir_inactive_carry.comp` spatial reuse pipelines |
| `cpp/backend/Nrd.cpp` | Streamline DLSS RR and NRD pipeline management (full-screen NRD composite exists, but inputs are unconnected; local DI NRD code present) |
| `cpp/backend/PostFx.cpp` | Post-processing recording (`rr_local_tonemap.comp`, `rr_display_post.comp`, `bloom_composite.comp`, `aces2_bake_lut.comp`), auto exposure and color management |
| `cpp/backend/State.cpp` | Global atomic settings and Vulkan handles (`g_directLightModeOverride{0}`, etc.) |
| `cpp/backend/Memory.cpp` | Memory allocation, UBO mirroring and upload helpers |
| `cpp/backend/Platform.cpp` | Windows runtime path resolution (`ResolveRTXRuntimePath`), optional `RTXMFG.dll` probing |
| `cpp/backend/Shaders.cpp` | `loadSpv` (`0x07230203` magic check, content hash registration) and `loadBinaryFile` |
| `cpp/backend/JniSettings.cpp` | JNI setting setters and range clamping |
| `cpp/backend/RtPipeline.cpp` | General RT pipeline and SBT construction |
| `cpp/CMakeLists.txt` | Native CMake script — references missing `cpp/tools/precache/main.cpp` and untracked `cpp/deps/NRD` / `streamline`, so a clean clone cannot build `rtx_backend.dll` directly |

#### Java frontend (compiled source sets: `src/main/java` + `src/client/java`, 162 `.java` files)

| Path | Role |
| --- | --- |
| `src/main/java/com/example/ExampleMod.java` | Fabric `main` entrypoint (24-line bootstrap) |
| `src/client/java/com/example/client/ExampleModClient.java` | Fabric `client` entrypoint (wires up client hooks and capture systems) |
| `src/client/java/com/example/vulkan/NativeVulkan.java` | JNI bridge and native library loader: extracts DLLs flat into `gameDir`, shaders into `gameDir/shaders`, calls `System.load(gameDir/rtx_backend.dll)` |
| `src/main/java/com/example/client/config/RTXSettingsConfig.java` | Gson settings persistence, defaults, clamping and legacy field aliases |
| `src/main/java/com/example/client/config/SkyPreset.java` | Sky preset definitions `[local uncommitted, untracked]` |
| `src/client/java/com/example/client/gui/RTXSettingsScreen.java` | Settings UI: Hub, 6 main pages, 8 advanced subpages, real labels and tooltips |
| `src/client/java/com/example/client/access/PBRAtlasStorage.java` | Compiled PBR atlas storage interface (the copy in `src/client/access/` is an uncompiled duplicate) |
| `src/client/java/com/example/client/mixin/TextureAtlasPBRMixin.java` | Hooks vanilla texture atlas construction to capture PBR layers |
| `src/client/java/com/example/client/TerrainTakeover.java` | Terrain rendering takeover and RT scene submission |
| `src/client/java/com/example/client/EntityRtCapture.java` | Entity geometry/transform capture for ray tracing |
| `src/client/java/com/example/client/ParticleRtCapture.java` | Particle capture |
| `src/client/java/com/example/client/DynamicLightCapture.java` | Dynamic block/item/hand light capture |
| `src/client/java/com/example/client/AtlasPbrAnimation.java` | Animated PBR texture frames |
| `src/client/java/com/example/client/ItemEquipmentPbr.java` | Item and armor PBR material attributes |
| `src/client/java/com/example/client/lod/OrionLodBlockAtlas.java` | LOD block atlas construction |

#### Key shader files (`cpp/shaders/`)

| File | Role |
| --- | --- |
| `cpp/shaders/rt_test.rgen` | Master ray generation source (52 top-level includes; material, VPT grid, SHaRC, sky LUTs, PBR eval; VPT reservoir code). Compiled with many macro sets to produce K1, K2 and SHaRC SPV variants |
| `cpp/shaders/rgen_main_body.glsl` | Main body included by `rt_test.rgen` (`WaterTransmissionInfo` reference gated by macros) |
| `cpp/shaders/rt_test.rchit` | Closest-hit shader (507-line entry file; includes `material_resolve.glsl` and helpers; no `traceRayEXT` calls in this file) |
| `cpp/shaders/rt_test.rahit` | Any-hit / transparency filtering shader (17 non-comment `ignoreIntersectionEXT` calls) |
| `cpp/shaders/rt_test.rmiss` | Miss shader (sky LUT, star map, aurora, cirrus and End-sky helpers under their feature macros) |
| `cpp/shaders/rt_test_material.rcall` | Callable material shader source (compiled to `rt_test_material.spv`); `rt_test_material_stub.rcall` is the stub variant |
| `cpp/shaders/rt_displaced.rint` | Intersection/displacement source (`.rint` extension omitted from `ci/check_shaders.py`'s `STAGE` table) |

---

<a id="en-overview"></a>

## 1. Overview and Measured Performance

Orion (RTX Orion) is a Fabric mod and native Vulkan hardware ray-tracing backend for **Minecraft Java 26.3**. It is best described as a **heavily path-traced renderer rather than a 100% pure path tracer**: primary terrain and entity visibility, materials, direct/local lighting and shadows, glass, water, indirect GI and participating media are traced on hardware RT cores, while Java asset/atlas capture, far-field LOD raster/hybrid inputs, screen-space volumetric composites and HDR post-processing remain part of the pipeline.

### Main Implementation Overview (Verified from Code)

1. **Four-stage K2 split by default**: with `ORION_K2_SPLIT`, `ORION_K2_SPLIT2` and `ORION_K2_SPLIT3` unset (or not `'0'`), `k2Four` is true. The SBT loads six K2 modules (shorthand: k2sunA, k2water, k2sunB, k2loc_nee, k2loc_glossy, k2i — full module filenames in table below) and omits the callable material group. Material work is compiled inline/reused inside the K2 legs (`ORION_K2_MATERIAL_INLINE`, `ORION_K2_CONSUMER_MAT_REUSE_ONLY`) and resolved via the `rt_k2_mat_resolve.comp` compute pass.
2. **PBR material stack**: POM (`pomDepth=0.03`), atlas normal/roughness/metalness/specular layers, conductor vs dielectric Fresnel, roughness LOD (`glossyRoughLod=True`), armor metalness (`entityArmorMetal=True`), true subsurface scattering (`trueSubsurfaceScattering=True`), foliage wind geometry animation, lava and Nether-specific surface logic. Glass resolution lives in `material_resolve_glass.glsl` (which **does exist** and is included by `glass_chain_common.glsl`, `rchit_helpers_pom.glsl` and `rgen_transparent_primary.glsl`).
3. **OMM + Region BLAS**: hardware Opacity Micromaps paired with 17 `ignoreIntersectionEXT` sites in `rt_test.rahit`; Region BLAS merging groups 2×4×2 sections (32×64×32 m) into 2–16-member regions under VRAM budgets.
4. **SHaRC enabled by default**: `indirectMode=1` gives SHaRC low-byte mode 3 (update+query), default `2^20` hash entries, target-sample-driven block sizing and adaptive block growth after 20/60 stable frames.
5. **VPT light grid + RIS is default; ReSTIR DI reservoir reuse is not**: local lights default to 16-candidate RIS and two-strategy MIS over a spatial light grid. The VPT ReSTIR temporal reservoir and spatial reuse passes require `directLightMode >= 1` (default `0`) and specific leg macros, so they do not run out of the box.
6. **VolReSTIR and neural fog multiple scattering are default-on**: `volumetricRestir=1` runs a 6-stage reservoir chain interleaved with K2 waves (skipping when there are zero local lights). `fogNeuralMsStrength=1.5` drives the `evalFogMLP8` MLP to `nnBlend=1.0` on camera-visible fog samples.
7. **Water stack**: 512² FFT ocean waves (`waterFftEnabled=True`, `waterPhysicalPhase=True`), neural underwater multiple-scattering 3D LUT (`evalWaterVolumeMLP4`), and water caustics whose default `waterFftWaveShape=0` selects the neural `evalWaterCausticMLP4` resolve path (non-zero wave shape switches to an HPWater-style À-trous edge-stopping filter).
8. **Hillaire sky, not legacy Bruneton**: `sky_atmosphere.comp` uses `sky_hillaire_lut.glsl` transmittance and multi-scatter LUTs. Six legacy `precompute_*.comp.spv` files are still bundled but have **zero C++ references**.
9. **Neural networks graded by actual execution**: there are **10 independent parameter models** in local code (9 GLSL MLP weight sets with 10 forward entry functions — two fog entry points share `fogNn` — plus 1 hash-grid + MLP LOD neural field trained online on GPU). Models 1–4 run in a default scene; model 5 (LOD neural) runs wherever its loader pipelines can initialize — remote HEAD's 3-pipeline code uses 3 SPVs that were already tracked, while local worktree's uncommitted 7-pipeline code now also has all 7 SPVs in Git. Four cloud MLPs require enabling clouds (`cloudEnabled=False` by default), and the sky static-atmosphere MLP runs only when dynamic sky is disabled. See [§18](#en-nn).

### Measured Performance (Existing Benchmark Records)

| Metric | Recorded value / methodology |
| --- | --- |
| Test platform | NVIDIA GeForce **RTX 4070 Laptop** (AD106, VRAM budget 7,180 MB, measured usage ~4,545 MB) |
| Baseline scene output | **2122×1200** output resolution, **16 chunks** render distance, **frame generation off** |
| Baseline raw frame rate | **220 raw FPS** (un-interpolated native frames) |
| Heavy-lighting city frame time | **8.33 ms** full-frame mean (that capture used **707×376** internal RT dispatch resolution) |
| Internal RT resolution note | Internal RT dispatch resolution varies with DLSS preset / custom upscale ratio (e.g., 707×376, 707×400, 1061×600 were all recorded); do not equate post-upscale output resolution with RT dispatch resolution |
| Caveat | Historical records from a specific build and scene. Current version is `alpha-0.69`; real frame rates depend on scene complexity, local light count, weather, SHaRC state and upscale settings |

<a id="en-requirements"></a>

## 2. System Requirements

| Item | Requirement / configured value |
| --- | --- |
| Minecraft | `26.3` (`minecraft_version=26.3`, `fabric.mod.json` `"minecraft": "~26.3"`). The local folder name contains `26.2` for historical reasons only; the build target is 26.3 |
| Loader | Fabric Loader `>= 0.19.5` |
| Java | `>= 25` (`fabric.mod.json` `"java": ">=25"`; Gradle `options.release = 25`) |
| Mod version | `alpha-0.69` |
| OS / Arch | Windows x64 (all bundled native libraries are in `src/main/resources/natives/windows/`) |
| GPU / API | Vulkan hardware RT (`VK_KHR_ray_tracing_pipeline`, `VK_KHR_acceleration_structure`, OMM, optional SER `GL_EXT_shader_invocation_reorder`); NVIDIA RTX GPU required for default DLSS RR via Streamline |
| Optional mods | Distant Horizons (`compileOnly` API jar, `DhMixinPlugin` gating; mutually exclusive with built-in LOD when DH textures are available) and Indigo (`IndigoMixinPlugin` gating) |

> **Hardcoded JDK paths in `gradle.properties`**: `org.gradle.java.home=D:/RTX` and `org.gradle.installations.paths=D:/RTX,D:/GTX/jdks/jdk-25.0.4.1` are committed with toolchain auto-detection disabled. On any machine without `D:/RTX`, Gradle will fail to start until those properties are overridden. `build.gradle` can optionally select a JDK 26 compiler via `ORION_JDK26` while still emitting `--release 25` bytecode.

<a id="en-architecture"></a>

## 3. Architecture and Runtime Loading Chain

### 3.1 Layering

```text
Java client (Fabric + Mixins)
 ├─ Entrypoints: ExampleMod (main) / ExampleModClient (client)
 ├─ Capture: TerrainTakeover, EntityRtCapture, ParticleRtCapture, DynamicLightCapture,
 │           TextureAtlasPBRMixin, PBRAtlasStorage, AtlasPbrAnimation
 └─ JNI bridge: src/client/java/com/example/vulkan/NativeVulkan.java
      │  extracts DLLs -> gameDir, shaders -> gameDir/shaders, loads rtx_backend.dll
      ▼
Native Vulkan backend (rtx_backend.dll, sources in cpp/backend/)
 ├─ Device / SBT / shaders: Device.cpp, RtPipeline.cpp, Shaders.cpp, Sharc.cpp
 ├─ AS / world / LOD: As.cpp, Sections.cpp, WorldGeometry.cpp, Geometry.cpp, FarVoxelRt.cpp, NativeLod.cpp
 ├─ Frame graph: Frame.cpp -> traceK1K2 (Sharc.cpp) -> interleaved VolReSTIR -> cloud/fog passes
 ├─ Denoise / post: Nrd.cpp (RR/SR/NRD code), PostFx.cpp (exposure, tone mapping, color management)
 └─ Config & state: Settings.cpp, JniSettings.cpp, State.cpp, OrionInternal.h (CameraUBO)
      ▼
External runtimes and data
 ├─ NVIDIA Streamline (sl.*.dll) and DLSS (nvngx_*.dll)
 ├─ Optional external RTXMFG.dll (not shipped; missing = MFG unlock inactive, non-fatal)
 └─ gameDir/shaders/*.spv plus *.r8 / *.rgba8 / uds/*.bin data assets
```

### 3.2 How DLLs and Shaders Land on Disk

1. **Bundled native libraries**: 18 tracked DLLs (~125.8 MB total) live in `src/main/resources/natives/windows/`, including `rtx_backend.dll` (7,146,496 bytes) and NVIDIA Streamline/DLSS libraries (`nvngx_dlss.dll` 56.2 MB, `nvngx_dlssd.dll` 46.1 MB).
2. **Resource filtering during Gradle build**:
   - `processResources` and `jar` exclude `**/*.bak_*` and the duplicate root-level `src/main/resources/rtx_backend.dll`, so `.bak` files in Git **do not enter the JAR**.
   - `rtxRuntimeShaderFiles` includes only files whose names do not start with `.`, whose paths contain no `.bak`, that do not end with `_bak_pre_20261002b`, and whose extensions are `.spv`, `.bin`, `.rgba8` or `.r8`.
     - **Remote HEAD (`db87998`)**: 175 non-dot `.spv` files + 4 top-level data files + 3 UDS `.bin` files = **182 runtime manifest files**.
     - **Local worktree**: 194 top-level `.spv` files on disk (dot file `.rahit.spv` excluded) → **193 `.spv`** + 4 data files (`blue_noise_128x128x64.r8`, `cloud_weather_nubis_512.rgba8`, `crest_foam.r8`, `lens_water.rgba8`) + 3 UDS `.bin` (4 MB, 8 MB, 32 MB) = **200 runtime manifest files**.
3. **`NativeVulkan` extraction**: at startup, all `.dll` files from `natives/windows` are extracted **flat into `gameDir`** and shader resources into **`gameDir/shaders`**, then `System.load(gameDir/rtx_backend.dll)` is invoked.
4. **C++ shader path resolution**: `ResolveRTXRuntimePath` in `Platform.cpp` anchors relative paths to the directory containing `rtx_backend.dll`, so `loadSpv("shaders/xxx.spv")` opens `gameDir/shaders/xxx.spv`.
5. **`loadSpv` validation**: `Shaders.cpp` checks SPIR-V magic `0x07230203` and registers content hashes for pipeline profiling lookups. Non-SPV data files use `loadBinaryFile`.

<a id="en-java"></a>

## 4. Java-Side Takeover, Asset Capture and Settings UI

### 4.1 Source Sets vs Duplicate FQCN Traps

- **162 `.java` files are compiled**:
  - `src/main/java`: **4 files** — `ExampleMod.java`, `mixin/ExampleMixin.java`, `client/config/RTXSettingsConfig.java` (tracked), and `client/config/SkyPreset.java` (untracked `[local uncommitted]`).
  - `src/client/java`: **158 files** — 155 tracked, plus untracked `SkyCycle.java`, `SkySettings.java` and `mixin/TextFeatureRendererMixin.java` (`[local uncommitted]`).
- There are **165 `.java` files on disk** under `src`: the extra **3** are old same-FQCN copies outside Loom's source sets and are **never compiled**:
  - `src/client/access/PBRAtlasStorage.java`
  - `src/client/access/SpriteContentsExtension.java`
  - `src/client/gui/RTXSettingsScreen.java`
  - Editing settings UI in the wrong directory silently does nothing — always edit `src/client/java/com/example/client/gui/RTXSettingsScreen.java`.

### 4.2 Mixins and Compatibility Plugins

`fabric.mod.json` declares 4 Mixin configs (every referenced Mixin class exists in the repo):

- `orion.mixins.json` (common: 1 `mixins` entry, 0 `client` entries).
- `orion.client.mixins.json` (client core hooks for atlases, render passes, UI and frame loop).
- `orion.dh.mixins.json` (Distant Horizons hooks, guarded by `DhMixinPlugin` so they only load when DH is present).
- `orion.indigo.mixins.json` (Indigo hooks, guarded by `IndigoMixinPlugin`).

### 4.3 Settings UI Pages (Verified)

`RTXSettingsScreen.java` defines Hub `PAGE_HUB = -1`, **6 main pages** and **8 advanced subpages**. All 8 advanced pages are wired with `addPageLink(...)` (the old README claimed 7 subpages):

| Type | Constant = page id | UI title (verbatim Chinese label in code) |
| --- | --- | --- |
| Hub | `PAGE_HUB = -1` | Settings hub |
| Main | `PAGE_UPSCALER = 0` | “性能与超分” (Performance & Upscaling) |
| Main | `PAGE_SKY = 2` | “天空与天体” (Sky & Celestial) |
| Main | `PAGE_CLOUD = 3` | “体积云” (Volumetric Clouds) |
| Main | `PAGE_FOG = 4` | “天气与雾” (Weather & Fog) |
| Main | `PAGE_WATER = 6` | “水面与材质” (Water & Materials) |
| Main | `PAGE_POST = 8` | “后处理” (Post-Processing) |
| Advanced | `PAGE_ADV_UPSCALER = 20` | “高级性能” (Advanced Performance) |
| Advanced | `PAGE_ADV_SKY = 21` | “大气与月光” (Atmosphere & Moonlight) |
| Advanced | `PAGE_CIRRUS = 22` | “高层卷云” (High Cirrus) |
| Advanced | `PAGE_ADV_CLOUD = 23` | “云层动态与细节” (Cloud Dynamics & Detail) |
| Advanced | `PAGE_ADV_FOG = 24` | “雾与雨雪细节” (Fog & Rain/Snow Detail) |
| Advanced | `PAGE_ADV_WATER = 25` | “波浪、材质与照明” (Waves, Material & Lighting) |
| Advanced | `PAGE_ADV_COLOR_GRADE = 27` | “调色预设与分级” (Color Presets & Grading) |
| Advanced | `PAGE_ADV_GATES = 28` | “实验与调试” (Experimental & Debug) |

The denoiser selector's exact labels are `DLSS RR` / `NRD（实验，暂等同未降噪）` / `关闭（未降噪原始输出）` — confirming in UI text that NRD currently produces un-denoised output.

<a id="en-pipeline"></a>

## 5. Frame Scheduling and the K1 / K2 Ray-Tracing Pipeline

### 5.1 UBO Population and Frame Entry

`Frame.cpp` populates `CameraUBO` at the start of each frame (offsets locked by `static_assert` in `OrionInternal.h`, e.g. `fogExtrasParams` at 1376 and `skyModelParams` at 1728):

- `populateSkyModelParams` (`Settings.cpp`): `params[0] = (g_dynamicSkyCloudMode == 1) ? 1 : 0` (default 1.0), `params[1] = 0`, `params[2] = g_atmoNightAirglowScale` (default 1.0), `params[3] = g_skyRainDim`.
- `populateFogExtrasParams`: `params[0]` reflects VolReSTIR/cloud-fog descriptor state, `params[1] = g_fogGroundAnchorStrength` (1.0), `params[2] = clamp(g_fogNeuralMsStrength, 0, 1.5)` (**1.5** by default), `params[3] = g_fogTemporalJitterStrength`.
- Atmospheric parameters (`atmoParams0/1/2` via `populateAtmoParams`) and sparse sampling parameters (`sparseParams`) are also filled here.

### 5.2 K1/K2 Topology and Material Resolve

`traceK1K2` is implemented in `Sharc.cpp`. SBT module selection and the callable group depend on K2 split mode:

| Mode (env-controlled) | SBT K2 modules | Material callable group | Material resolution |
| --- | --- | --- | --- |
| `k2Split=false` (`ORION_K2_SPLIT=0`) | `rt_test_k2_nocall.rgen.spv` (`ORION_K2_VARIANT=1`), `rt_test_k2_inline.rgen.spv` (`=2`), or `rt_test_k2_ser.rgen.spv` / `rt_test_k2.rgen.spv` (default) | **Present** (`groupCount = 6`, `VK_SHADER_STAGE_CALLABLE_BIT_KHR` group) | `rt_test_material.spv` compiled from `rt_test_material.rcall` |
| `k2Split=true`, `k2Three=false` (`ORION_K2_SPLIT2=0`) | Two legs: `rt_test_k2d_ser.rgen.spv` / `rt_test_k2d.rgen.spv` (`g_k2dPipeline`) and `rt_test_k2i_ser.rgen.spv` / `rt_test_k2i.rgen.spv` (`g_k2iPipeline`) | None (`groupCount = 5`, no `VK_SHADER_STAGE_CALLABLE_BIT_KHR` group) | Inline material + K2 material resolve pass |
| `k2Three=true`, `k2Four=false` (`ORION_K2_SPLIT3=0`) | 3 legs: `rt_test_k2sun_ser.rgen.spv` / `rt_test_k2sun.rgen.spv`, `rt_test_k2loc_ser.rgen.spv` / `rt_test_k2loc.rgen.spv`, and `rt_test_k2i` (`g_k2sunPipeline` / `g_k2locPipeline` / `g_k2iPipeline`) | None | Material inline/reuse |
| **`k2Four=true` (default; all three `ORION_K2_SPLIT*` default on)** | **Six modules: `rt_test_k2sunA` (`rt_test_k2sunA_ser.rgen.spv`), `rt_test_k2water`, `rt_test_k2sunB`, `rt_test_k2loc_nee`, `rt_test_k2loc_glossy`, `rt_test_k2i`** (SBT `mods` indices 9, 17, 10, 15, 16, 12) | **None** (`includeMaterialCallable=false`) | `ORION_K2_MATERIAL_INLINE` and `ORION_K2_CONSUMER_MAT_REUSE_ONLY` compile-time flags, plus `rt_k2_mat_resolve.comp` compute pass (`g_k2MatResolvePipeline`, dispatched around `Sharc.cpp:6584`) alongside `vpt_k2_mega_compact.comp` |

Other SBT modules loaded unconditionally as SPV blobs in `Sharc.cpp` include K1 (`rt_test_k1`, `rt_test_k1_primary`, glass `k1GlassCode`), closest-hit shaders (`rt_test.rchit`, `rt_test_k1.rchit`, `rt_test_k1_primary.rchit`, `rt_vis_dummy.rchit`, `rt_secondary_gi.rchit`), miss shaders (`rt_test.rmiss`, `rt_test_nocloud.rmiss`) and any-hit families (`rt_test.rahit`, `rt_secondary.rahit`, `rt_test_translucent.rahit`, `rt_secondary_translucent.rahit`). Note that several `*translucent*.ahit.spv` / `rt_secondary.rahit.spv` files are variant outputs that exist as bundled SPVs and are loaded by C++, even though there is no same-named source file in `cpp/shaders`.

**SER**: `serEnabled=True` by default selects `_ser` precompiled SPV variants when available. The runtime loads precompiled SPVs from `gameDir/shaders`; CI recompilation is a separate source check and does not feed runtime shaders directly.

---

<a id="en-material"></a>

## 6. Material System (PBR Atlas, Normals/POM, Resolve and Inline Reuse)

### 6.1 Texture and PBR Capture Pipeline

1. Java hooks vanilla texture-atlas assembly via Mixins (`TextureAtlasPBRMixin`) to build PBR layer mappings (`_n` normal, `_s` specular/roughness/metalness/emissive PBR layers) into the shader-visible atlas and material tables (`PBRAtlasStorage`).
2. Animated PBR frames and non-standard items/armor are handled by `AtlasPbrAnimation` and `ItemEquipmentPbr` (`entityArmorMetal=True` by default).
3. Material resolution happens at closest-hit / inline shading time in `material_resolve.glsl` (2,748 non-comment lines) for standard surfaces and `material_resolve_glass.glsl` (1,752 non-comment lines) for glass/translucent surfaces. Both include `lava.glsl` and `nether_surface.glsl`.

### 6.2 Opaque and Generic Material Resolution (`material_resolve.glsl`)

- The entry function is `void resolveHitMaterial(vec3 rayOrigin, vec3 rayDirection)`, called from `rgen_main_body.glsl` (in K2 material-inline/reuse paths it is wrapped with `matReuseAssertCompare` record-consistency checks).
- `resolveHitMaterial` writes shading state into global material variables such as `materialId`, `materialCode`, `materialAO`, `materialSampleUV`, `matNormalTiltSq`, `matTexAlbedoLod`, `materialRayOrigin`, `materialRayDirection` and PBR LOD variables (`pbrLod`, `pbrMaxLod`, `pbrAtlasTexel`, `pbrSpriteTexels`, `pbrWorldPerPixel`, `pbrProjScale`, `pbrInset`).
- Branch classification in the non-comment body uses flags like `classifyIsWater`, `dhIsLava`, `dhIsLit`, `dhIsMetal`, `dhIsLeaves`, `dhIsSnow`, `t12IsWater`, and `entityMaterialClass` numeric bands (for entity/emissive/armor material classes). It also includes mip/LOD footprint logic (`panelEmissionFootprint` and `materialLodRole`) and POM hooks (`ORION_POM_HORIZONS`).

### 6.3 Glass Material Resolution (`material_resolve_glass.glsl`)

- Entry function: `void resolveHitMaterialGlass(vec3 rayOrigin, vec3 rayDirection, vec3 barycentrics)`.
- It is called by **`rt_test_translucent.rchit`** (the translucent closest-hit shader) with barycentric coordinates `vec3(1.0 - attribs.x - attribs.y, attribs.x, attribs.y)`, early-returning when `payload.hitDistance < 0.0`.
- Glass optical helpers are split into `glass_tint_common.glsl`, `glass_dielectric_common.glsl`, `glass_thinwall_common.glsl` and `glass_chain_common.glsl` (see [§10](#en-glass)).

### 6.4 PBR BSDF Evaluation (`rgen_pbr_eval.glsl`, 1,764 Non-Comment Lines)

This file is a full physically-based BSDF library rather than simple Schlick-only shading:

- **Fresnel and F0**: `fresnelSchlick`, `fresnelConductorExact` (code-specialized exact conductor Fresnel for metal codes such as iron/gold/copper-style bands), `fresnelConductorOrSchlick`, `complexIorToF0`, `decodeF0MetalCode` and `decodeBaseF0`. Submerged water interface correction uses `computeSubmergedDielectricF0` and `computeSubmergedAlbedo`.
- **Diffuse and GGX**: `evaluateBurleyDiffuseAngular` (Burley diffuse), `distributionGGX` + `geometrySmith` + `geometrySchlickGGX` + `visibilitySmithGGXCorrelated`, and **anisotropic GGX** (`computeSurfaceAnisotropy`, `computeAnisoRoughnessAlphas`, `distributionGGXAniso`, `visibilitySmithGGXCorrelatedAniso`). `evalBSDFTerms` returns a `BsdfTerms { vec3 F; vec3 kD; vec3 specular; }` struct.
- **Energy compensation and layered lobes**: `rrEnvBRDFApprox2`, `ggxEavgApprox`, `multiscatterEnergyCompensation` (multi-bounce GGX compensation), `computeMultiBounceAO` / `computeSpecularOcclusion`, `computeStaticCoatWeight` (clear-coat layer), and Charlie sheen for cloth/rough materials (`computeSheenWeight`, `evalCharlieSheen`).
- **Thin-film iridescence and glints**: `computeThinFilmParams`, `evalAiryIridescenceTint` and `applyThinFilmFresnel` model wet-film/metallic oxide thin-film interference; `evalMicrofacetGlintLayer` and `evalMicrofacetGlints` add procedural microfacet sparkle glints; `evalBlackbodyLinearRGB` converts Kelvin temperatures to linear RGB.
- **Water wave normals and glints in shared PBR code**: `surfaceSwell`, `swellNormal`, `waterFallNormal`, `waterContactNormal`, `waterWhitecaps` and `evaluatePrimaryWaterSunLighting` evaluate biome swell exposure (`swellBiome`/`swellExposure`/`swellIntensity`) and water sun glints used by the water shading path.
- **Roughness LOD**: `glossyRoughLod=True` by default, filtering specular roughness with distance/footprint mip data to reduce shimmering.

### 6.5 True Subsurface Scattering (`rgen_local_sss.glsl`, 481 Non-Comment Lines)

- Config `trueSubsurfaceScattering=True` by default (C++ `g_sssMode`).
- Defines `struct SssLamp { vec3 p; vec3 power; float score; bool moving; }` and local-lamp SSS functions `sssLocal`, `sssSunEval` (sun contribution), `sssGlassVolumeLocal`, `sssLampResponse`, `sssPickLamp`, `sssVisible`, `sssPhase`, `sssDensity`, `sssSkinWeight`, `sssStrength` and `sssLength` (per-material mean-free-path length helpers).
- Real call sites verified in `rgen_main_body.glsl`: `localDirectLight = sssLocal(...)` (local lamp SSS applied to primary local light) and `sssSunContribution = sssSunEval(...)` (sun SSS term), weighted by `sssSkinWeight(primaryGlassAlpha, primaryParallaxRayTravel)` and LabPBR subsurface weight (`primaryLabPbrSubsurface`, `leafSss`).

### 6.6 POM Parallax and Wind/Feature Shaders

- `rchit_helpers_pom.glsl` provides LabPBR depth parallax marching and self-shadowing via `traceParallax`, `tracePOMSelfShadow`, `getPOMDepthScale`, `sampleLabPBRDepth` / `sampleLabPBRDepthInSpritePrepared` and `pomSmoothSampling` (with sprite-atlas bounds checks `isPOMSpriteUVInBounds` / `labPBRDepthSpriteBounds` and texel snapping `snapPOMSpriteUVToTexelCenter`). Defaults: `pomDepth=0.03`, `pomSharp=True`.
- Foliage wind: `wind_common.glsl` and `rgen_foliage_wind.glsl` share the wind field between geometry placement and surface normal/world-position evaluation so rays and shading normals agree.
- `lava.glsl` and `nether_surface.glsl` handle emissive lava animation and Nether block-specific surface response.

### 6.7 Why the Callable Material Shader Is Absent in Default K2

In non-split K2 (`k2Split=false`), `includeMaterialCallable = !k2Split` is true: SBT has `groupCount = 6` including a `VK_SHADER_STAGE_CALLABLE_BIT_KHR` group bound to `rt_test_material.spv` (compiled from `rt_test_material.rcall`). Under default `k2Four`, `groupCount = 5` with no callable group: material evaluation is compiled inline/reused via `ORION_K2_MATERIAL_INLINE` and `ORION_K2_CONSUMER_MAT_REUSE_ONLY`, with compute material resolution `rt_k2_mat_resolve.comp` (`g_k2MatResolvePipeline`, created at `Sharc.cpp:3210`, dispatched around line 6584) and compaction via `vpt_k2_mega_compact.comp`.

<a id="en-accel"></a>

## 7. Acceleration Structures: BLAS, OMM, Region Merging, TLAS and Wind Geometry

### 7.1 Opacity Micromaps (OMM) and Any-Hit Filtering

- OMM build and maintenance code lives in `As.cpp` (76 non-comment micromap references), `Sections.cpp` (83), `OrionInternal.h` (76) and `Device.cpp`.
- Hardware OMMs handle static foliage/cutout alpha transparency in BVH traversal. `rt_test.rahit` (1,568 non-comment entry lines) contains **17 non-comment `ignoreIntersectionEXT` calls** for transparent, glass, water and special-profile cases (classified with `transparent_profile_common.glsl`).

### 7.2 Section BLAS and Region BLAS Merging

`WorldGeometry.cpp`, `Sections.cpp` and `As.cpp` implement Region-level BLAS merging to reduce instance/BLAS count over large distances:

- **Address slot space**: `SECTION_VERTEX_ADDRESS_SLOT_LIMIT = 1u << 18` = **262,144** slots. `REGION_BLAS_SLOT_BASE = 196608` and `REGION_BLAS_BLOCK_SLOTS = 16` reserve `[196608, 262143]`, giving `REGION_BLAS_MAX_BLOCKS = (262144 - 196608) / 16 = 4,096` region slots.
- **Region grouping**: `kRegionShiftXZ = 1`, `kRegionShiftY = 2` → **2×4×2 sections** (`32×64×32 m` regions), with `kRegionMinMembers = 2` and `kRegionMaxMembers = 16` member sections.
- **Stability and per-frame budget**: `kRegionStableDebounceFrames = 4` debounce frames, `kMaxRegionBuildsPerFrame = 8` builds per frame, `kMaxRegionBuildTrisPerFrame = 220,000` triangles per frame cap.
- **VRAM hysteresis**: builds only below `kRegionBlasBuildVramCeiling = 0.845`; eviction when VRAM exceeds `kRegionBlasEvictVramCeiling = 0.895`.
- **Compaction and slot retirement**: `kRegionCompactPoolSize = 64`, `kRegionCompactMaxPending = 32`, `kMaxRegionCompactionsPerFrame = 8`; `kRegionSlotMinAgeFrames = 10u` minimum age before slot reuse to protect in-flight GPU frames.

### 7.3 Far-Field Modes and External Geometry

- `FarVoxelRt.cpp` provides far-field voxel helpers with `kMaxRegions = 16384` and `kMaxLightsPerRegion = 192`.
- Distant Horizons integration fills `dhFarFieldParams`, `dhFarFieldInvMvp`/`dhFarFieldMvp` and far-field light parameters in `Frame.cpp` (`Shadow.cpp` adjusts shadow branches when DH far-field mode is active). `dh_lod_raster.comp.spv` is present as a precompiled SPV but has **no `dh_lod_raster.comp` source** in `cpp/shaders`.
- `orion_farfield.dll` is bundled and extracted to `gameDir`, but non-comment C++ never references or loads it.

<a id="en-direct"></a>

## 8. Direct Lighting, VPT Light Grid, ReSTIR DI and Sparse Sampling

### 8.1 Solar / Celestial Direct Light

- `sun_shadow.glsl` (included in `rt_test.rgen`) traces solar visibility; `sunShadowSamples` defaults to `1` shadow sample per pixel per frame.
- Solar radiance and shadow evaluation in K2 stages (`rgen_sun_lighting.glsl`) respond to dynamic sky parameters (`skyModelParams[0]`).

### 8.2 Local Lights: VPT Light Grid, RIS and Two-Strategy MIS (Verified Code)

- Java's `DynamicLightCapture` collects local light sources (`g_localLightGpuCount` tracks GPU local-light count — this same count gates VolReSTIR zero-light skipping). `ModLampShapes.java` and `mod_lamp.glsl` provide shaped light emitters. Dynamic light BRDF helpers in `rgen_local_lights.glsl` include `dynamicLightBRDF` and `g2bSampleDiffuseDirectionMIS`.
- Primary local-light evaluation starts in `rgen_main_body.glsl`: `evaluateVPTRISDirectLightingPrimary(...)` calls two functions in `rt_test.rgen`:
  1. `evaluateVPTRISDirectLightingSingle(...)` — VPT light-grid / RIS sampling for voxel lights.
  2. `evaluateDynamicLightRISDirect(...)` — RIS for dynamic moving lights (skipped and only voxelDirect returned when `!shadingActive`).
- **Candidate budget (`vptRisProposalCount()`)**: reads `cam.perfSecondary.x`. In `camera_ubo.glsl` and C++ `CameraUBO` (`OrionInternal.h`) the 4 components of `perfSecondary` map in order to `perfLocalLightRisCandidates`, `perfLocalLightAreaSamples`, `perfWaterReflectionInterval`, `perfGlossyFullDistance` — so **`cam.perfSecondary.x` is `localLightRisCandidates = 16` by default**. `vptRisProposalCount()` returns `clamp(proposalLane, 2u, 32u)` when non-zero, or `VPT_RIS_PROPOSAL_FLOOR = 16` when 0 (or 1 under diagnostic `perfL10LocalRisSingleProposal`).
- **Default `temporalMode == false`**:
  - `baseBudget = vptRisProposalCount()` (full 16 budget).
  - Macro `VPT_RESTIR_INITIAL_OPT = 1` (defined `#ifndef` in `rt_test.rgen`) only reduces budget to `4u` (with light grid) or `6u` when `temporalMode` is true.
  - **Two-strategy MIS (`useMisTwoStrategy`)**: when `useLightGrid && gridHasResidual && hasDirectory && !temporalMode && baseBudget >= 2u` and donor selection weight is non-zero, it splits proposals between grid candidates (`VPT_LIGHT_GRID_MIS_GRID_PROPOSALS = 6u`) and source-directory proposals (`VPT_LIGHT_GRID_MIS_DIR_PROPOSALS = 2u`). At budget 16 this yields `misDirProposals = min(2, max(8,1)) = 2` and `misGridProposals = min(6, 16-2) = 6` → **`loopCount = 8` proposals** (8 grid/source proposals weighted by MIS). With `VPT_LIGHT_GRID_DIST_LOD_R10` enabled, distances ≥48 m halve the far LOD proposal budget.
  - **Exhaustive small-cell path (`gridExhaustive`)**: if `useLightGrid && !temporalMode`, cell light count `gridCellCount <= VPT_LIGHT_GRID_EXHAUSTIVE_MAX` (default 12, bounce caller 4) and `!gridHasResidual`, it iterates all lights in the cell exhaustively.
- Other local light JSON defaults: `localLightAreaSamples=1`, `localLightIntensity=1.1`, `localLightMaxDistance=2.0`, `localLightShapeShadow=True`, `dynamicLightIntensity=1.0`, `noDirectLightAmbient=0.0032`.

### 8.3 ReSTIR DI Reservoir Reuse: Code Exists, Off by Default

The codebase contains VPT ReSTIR DI reservoir code, but default settings keep both temporal reservoir updates and the spatial reuse compute pass off:

1. **In-raygen temporal reservoir** (`evaluateVPTDirectLightReservoirTail` and `evaluateVPTRISDirectLightingSingle` in `rt_test.rgen`):
   - Macro `VPT_LOCAL_ENABLE_TEMPORAL_RESERVOIR` defaults to **0** if `ORION_K1_PRIMARY`, `ORION_K2_DIRECT_SUN_STAGE_A`, `ORION_K2_DIRECT_SUN_STAGE_B`, `ORION_K2_INDIRECT_STAGE`, `ORION_K2_LOC_NEE_ONLY` is defined, or `SHARC_UPDATE != 0`; otherwise 1.
   - Default K2 split legs compile with exactly those stage macros (e.g. `ORION_K2_INDIRECT_STAGE`, `ORION_K2_LOC_NEE_ONLY`), so reservoir temporal logic is **compiled out** in those legs.
   - Even where the macro is 1, `temporalMode` requires `useTemporalReservoir && cam.sparseParams.x >= 0.5`.
2. **Spatial reuse compute pass** (`vpt_restir_spatial.comp` `g_vptRestirSpatialPipeline` and `vpt_restir_inactive_carry.comp`, created in `Vli.cpp` around lines 4738–4742):
   - `Frame.cpp`: `spatialPassWillRun = directLightModeCurrent >= 1 && g_vptRestirSpatialPipeline != VK_NULL_HANDLE && k2DirectIndirectSplitEnabled()`.
   - `ubo->sparseParams[0] = spatialPassWillRun ? 2.0f : float(directLightModeCurrent)`.
   - `directLightMode()` comes from `g_directLightModeOverride` (`State.cpp` default `0`) or `ORION_DIRECT_LIGHT_MODE` (default `0`), normalized to 0 or 1. JSON `directLightMode` is `0`.
   - **Default `directLightMode=0` ⇒ `spatialPassWillRun=false` and `sparseParams[0]=0.0`** ⇒ temporal reservoir mode is false and spatial reservoir passes do not dispatch.
3. **Conclusion**: out of the box local lighting is **VPT light grid + RIS + MIS + shadow rays**, not ReSTIR DI reservoir reuse. Setting `directLightMode=1` (or `ORION_DIRECT_LIGHT_MODE=1`) enables spatial reuse and lets non-stage-restricted legs reach `temporalMode`.

### 8.4 Sparse Sampling

- Default `sparseRatePercent = 30`. `Frame.cpp` writes `ubo->sparseParams[1] = sparseRateForMask * 100.0f`, `ubo->sparseParams[2] = float(rtxdiReuseInactiveEnabled())` and `ubo->sparseParams[3] = g_sparseHistoryValid ? 1.0f : 0.0f` (history validity also mirrored into `g_cameraUboHost.sparseParams[3]`), alongside the reset flag `g_sparseRateHistoryReset`. Sparse masks skip shading on a subset of pixels/rays per frame to amortize cost before denoising.

<a id="en-gi"></a>

## 9. Indirect GI, Bounces and SHaRC Radiance Cache

### 9.1 GI Parameters and Bounces

| Parameter | Default | Verification note |
| --- | --- | --- |
| `indirectMode` (JSON key) | `1` | Feeds `g_indirectModeOverride` (C++ `std::atomic<int> g_indirectModeOverride{1}`), which gates `sharcEnabled()` when `ORION_SHARC` env is unset |
| `giBounces` | `8` | JNI setter validates `0..8` and stores to `g_perfGiBounces` (`perfGiBounces` UBO field, i.e. `cam.perfPrimary.z`) |
| `giNearRate` | `2` | Near GI rate; env `ORION_GI_NEAR_RATE` defaults to `2` |
| `giRoulette` | `1` | Russian Roulette path termination enabled |
| `aoNearSamples` / `aoMidSamples` | `5` / `0` | Stored into `perfAoNearSamples` / `perfAoMidSamples` (`cam.perfPrimary.x/.y`); JNI validates `aoMidSamples` in 0..2 |
| `sunShadowSamples` | `1` | Stored into `perfSunShadowSamples` (`cam.perfPrimary.w`); JNI validates 1..2 |
| `noDirectLightAmbient` | `0.0032` | Ambient floor where direct light is absent |

Relevant environment toggles in `Settings.cpp`: `ORION_GI_NEAR_RATE` (default 2), `ORION_GI_HALF` (off by default), `ORION_GI_HALF_ROTATE` (off by default), `ORION_GI_NO_POM` (**default true**), `ORION_GI_BOUNCE_BAND` (default -1.0 = off), `ORION_GI_VISIBILITY_GATE` and `ORION_GI_TEMPORAL` (default off).

### 9.2 SHaRC Implementation Details (Non-Comment Verified)

- **Integration and headers**: C++ in `Sharc.cpp` and `Memory.cpp`; GLSL via `sharc_enable.glsl` and `sharc_ubo.glsl` (included in `rt_test.rgen`). `sharc_enable.glsl` enables `GL_EXT_buffer_reference`, `GL_EXT_shader_explicit_arithmetic_types_int64`, float16 and subgroup ballot extensions, defines `SHARC_ENABLE_GLSL 1` and then includes `"sharc/SharcGlslHelpers.h"` and `"sharc/SharcCommon.h"` (located in `cpp/shaders/sharc/` with NVIDIA's SHaRC `NOTICE.txt`, `SharcTypes.h`, `HashGridCommon.h`, `HashGridTypes.h`).
- **Enable and mode byte (`sharcEnabled()`, `sharcUpdateEnabled()`, `sharcQueryEnabled()`, `sharcModeLane()`)**:
  - `ORION_SHARC` env: unset → `sharcEnabled()` returns `g_indirectModeOverride != 0` (default `1` → enabled); `'0'` forces off, non-`'0'` forces on.
  - `sharcUpdateEnabled()` and `sharcQueryEnabled()` read `ORION_SHARC_UPDATE` and `ORION_SHARC_QUERY` (default to `sharcEnabled()`).
  - `sharcModeLane()` returns 0 if SHaRC probe/buffers are not ready, or probe mode 1. If `ORION_SHARC_AB` is enabled it alternates arms (3 = query on / 4 = query off). Otherwise `resolvedMode` = **3** for update+query (default!), **4** for update-only, **2** for query-only, 0 for neither. It packs `(block << 8u) | resolvedMode`.
  - In `sharc_ubo.glsl`, shader-side `sharcMode()` checks `cam.sharcCacheParams.x` and 4 non-zero buffer addresses (`sharcBuffersLo`/`sharcBuffersHi` slots 0..3) and returns `min(cam.sharcCacheParams.w & 0xFFu, 4u)`; `sharcUpdateBlockSize()` reads `(cam.sharcCacheParams.w >> 8u) & 0xFFu` clamped 2..8 (fallback 5); `sharcUpdateActive()` tests mode 3/4 and `sharcQueryActive()` tests mode 2/3.
- **Buffer sizes and capacities**: `sharcEntryCount()` reads `ORION_SHARC_ENTRIES` default `20u` (clamped 18..24) → `1 << 20 = 1,048,576` hash entries. Slot 0 is `uint64_t` keys (8 B/entry), slot 1 accumulation (`SharcAccumulationData` = `uint4 data`, 16 B/entry when `SHARC_ENABLE_SH_ENCODING=0`), slot 2 resolved packed (`SharcPackedData` = `float16_t4 radianceData` + two `uint` = 16 B/entry). `sharcSceneScale()` defaults to `24.0f` (`ORION_SHARC_SCALE`). `sharcBuildResolveParameters()` sets `accumulationFrameNum=10u`, `responsiveFrameNum=16u`, `staleFrameNumMax=128u`.
- **Base block size and adaptive block in `Frame.cpp`**:
  - `sharcUpdateBlockForResolution(w,h)`: `block = lround(sqrt(pixels / kSharcTargetSamples))` where `kSharcUpdateStrideR11Opt = true` → `kSharcTargetSamples = 7500.0` (otherwise 14000.0), clamped to `[2, 8]`.
  - `Frame.cpp` overrides `sharcCacheParams[3]` when `ORION_SHARC_ADAPTIVE` is unset or != `'0'` (default on), `base` is in 2..7 and update is active: it tracks `stableFrames` (reset to 0 unless frame history is valid, frame count increments by 1, `g_terrainBlasMutationSerial` unchanged, sun/rain/thunder/dimension unchanged, view/proj matrices match within tolerance) and applies `extra = stableFrames >= 60 ? 2 : stableFrames >= 20 ? 1 : 0`, storing `min(8, base + extra)` into the high byte.
  - `ORION_SHARC_RESOLVE_PARITY` env controls resolve pass parity (`kSharcResolveParityR11Opt` logic in C++).
- **Payload struct format (actual macro values)**:
  - `SHARC_ENABLE_SH_ENCODING` is **0** (`#ifndef` default in `SharcCommon.h`, not overridden to 1) → `SharcRadianceData` holds `float3 radiance` (plain RGB); YCoCg SH `luminanceSH` / `chromaL0` fields are **not compiled**.
  - Consequently `SharcHitData` direction fields (`radianceDirectionWorld`, `radianceDirectionWeight`) are also **not compiled**.
  - `sharc_enable.glsl` **does** pre-define `SHARC_MATERIAL_DEMODULATION 1` and `SHARC_SEPARATE_EMISSIVE 1` (overriding `#ifndef` defaults of 0 in `SharcCommon.h`) plus `SHARC_ENABLE_FADE_ACCELERATION 1` — so `SharcHitData` **contains `float3 materialDemodulation` and `float3 emissive`** by default. Also in shaders: `SHARC_ROUGHNESS_THRESHOLD 0.4`, `SHARC_MAX_IRRADIANCE 1000.0`, `SHARC_FIREFLY_CLAMP_MULTIPLIER 100.0`, `SHARC_NEAR_DIST_R10` (12.0/20.0 per file) and `SHARC_NEAR_MAX_BOUNCES 2`.

<a id="en-glass"></a>

## 10. Glass, Transparency Chain and Reflective Caustics

### 10.1 Glass Material and Optical Helpers

- Dedicated glass closest-hit resolution `resolveHitMaterialGlass` lives in `material_resolve_glass.glsl` and is called from `rt_test_translucent.rchit` (SBT translucent closest-hit module `rt_test_translucent.rchit.spv`).
- Glass helper headers (verified in source tree):
  - `glass_tint_common.glsl`: glass dye tint and transmission color helpers (`glassPaneTransmissionColor` logic and specular/tint channel decoding).
  - `glass_dielectric_common.glsl`: dielectric Fresnel, IOR and total internal reflection (TIR) checks.
  - `glass_thinwall_common.glsl`: thin-walled glass pane approximation to avoid double-refraction darkening on single-block-thick panes.
  - `glass_chain_common.glsl`: multi-interface chain traversal state machine — verified non-comment functions include `glassChainBegin`, `glassChainEventThroughput`, `glassChainShouldAbort`, `glassChainAcceptEntry`, `glassAlphaBlendTransmission`, `glassAlphaBlendChainAccumulate`, `glassAlphaBlendChainWriteNearest`, `glassAlphaBlendEncodeNormal` / `glassAlphaBlendDecodeNormal` and `glassChainProfileAlpha`.

### 10.2 Dedicated Glass Raygen and Transparency Modules

- SBT loads a separate K1 glass raygen pipeline (`g_k1GlassPipeline`, loaded via `loadRgen("shaders/rt_test_k1_glass_ser.rgen.spv", "shaders/rt_test_k1_glass.rgen.spv")` into `k1GlassCode`) so complex glass transmission/TIR chains do not slow down opaque K1 rays.
- `rt_test.rahit` filters non-occluding hits with 17 `ignoreIntersectionEXT` sites. SBT also loads `rt_test_translucent` (`rchit`/`rahit`), `rt_secondary` and `rt_secondary_translucent` `.rahit` modules — these precompiled variant `.spv` files are loaded by C++ and exist in bundled shaders, though they do not have identically-named `.rahit` source files in `cpp/shaders` (they are macro-variant outputs of the transparency any-hit source, which is why `check_shaders.py` mislabels them "source not found").

### 10.3 Reflective Hardcore Caustics (`materialReflectCausticStrength`)

- Default `materialReflectCausticStrength = 2.0` (JSON and `g_materialReflectCausticStrength` default 2.0, JNI setter clamps input to `0..2.0`).
- In C++, `Sharc.cpp` `recordTranslucentCausticPass(...)` checks `const float strength = g_materialReflectCausticStrength.load()` and returns `false` when `strength <= 0.01f` (so caustics default on, and can be turned off via UI). Its analytic cube hardcore wave branch (`TcHardcoreWaveContext`) requires `kTC_USE_ANALYTIC_CUBE` and `strength >= 1.5f` — satisfied by default 2.0 (and skipped while VPT ReSTIR spatial wave 3 overlap conditions block it).
- Shader side, the strength is packed into `waterWaveParams[3]` (`Settings.cpp` `params[3] = std::clamp(g_materialReflectCausticStrength.load(), 0.0f, 2.0f)`), with wave normal evaluation `evaluateGlassWaterWaveNormal` and glass scene reflection rays `traceGlassSceneReflectionOneRay` in `rgen_glass_reflection.glsl`.

<a id="en-water"></a>

## 11. Water: FFT Waves, Physical Phase, Neural Underwater 3D LUT, Caustics and Ripples

### 11.1 FFT Wave Spectrum and Defaults

- `waterFftEnabled = True`, `waterPhysicalPhase = True`, `waterReflectionInterval = 1` (also stored as `ubo->perfWaterReflectionInterval` in `perfSecondary.z`).
- **Resolution is a C++ constant**: `WATER_FFT_RESOLUTION = 512u` in `OrionInternal.h`. There is **no `waterFftRes` key** in JSON.
- Wave spectrum defaults: `waterFftWaveShape = 0` (`g_waterFftWaveShape{0}`), amplitude `0.5`, choppiness `3.0`, detail `0.3`, detail weight `3.0`, swell weight `2.0`, tile period `36.0`, wind speed `2.0`.
- Wave fields are sampled through `water_wave_field.glsl` and `rgen_pbr_eval.glsl` water helpers (`surfaceSwell`, `swellNormal`, `waterFallNormal`, `waterContactNormal`, `waterWhitecaps`, `evaluatePrimaryWaterSunLighting`).

### 11.2 Neural Underwater 3D LUT (`water_volume_lut.comp`)

- 3D compute shader (`local_size = 8×8×4`, dispatched with group count `4×4×4` → **32×32×16** `rgba16f` 3D LUT voxels).
- Calls `evalWaterVolumeMLP4` from `water_volume_mlp_common.glsl` (16→32→32→4 network, UBO `waterVolNn` **3,472 B**) and blends with unit weight via `mix(vec4(1.0), ms, smoothstep(0.0, 0.08, depthU))`. Runs by default.

### 11.3 Water Caustics: Neural vs HPWater À-trous Branch

`Water.cpp` `recordWaterCausticMap` records `g_waterCausticMapPipeline` (projection with `kActiveCausticLayers = 1`) then `g_waterCausticResolvePipeline` (`water_caustic_resolve.comp`):

- Push constant `push.params[3] = (causticWaveShape == 0) ? 0.0f : 1.0f` (`causticWaveShape = g_waterFftWaveShape.load()`); in shader `bool hpMode = (pc.push.params[3] > 0.5)`.
- **Default (`waterFftWaveShape = 0` → `hpMode = false`)**: 3×3 sharpen (center 8 / orthogonal 2 / diagonal 1 over 320 + ring diff × 0.55), then `#if WATER_CAUSTIC_NEURAL_RESOLVE` (defined `1`) calls **`evalWaterCausticMLP4`** (16→16→16→4, UBO `causticNn` **1,232 B**) producing `sharpW` / `ridgeBoost` / `troughScale` / `hdrScale` weights with NaN check fallback. **Default active.**
- **Non-zero wave shape (`hpMode = true`)**: `#if WATER_CAUSTIC_HP_RESOLVE` (defined `1`) runs an HPWater-style À-trous luminance-preserving edge-stopping filter with `+(vC - ringMean) * 0.28` contrast term.

### 11.4 Water Style, SSS, Rain Ripples and Unwired Leftovers

- Style defaults: `waterStyleCausticStrength=1.15`, `waterStyleDensityScale=2.1`, `waterStyleFineScale=0.65`, `waterStyleMidScale=0.75`, `waterStyleSwellScale=0.95`, `waterStyleTintMix=0.63`, `waterStyleWaveScale=0.8`, `waterStyleWaveSpeed=1.5`.
- Water SSS and crest backlighting: `waterSssStrength=1.0`, `waterSssBoost=2.0`, `waterSssNonlinear=1.0`, `waterSssPhaseG=0.8`, `waterCrestBacklit=2.0` (packed via `populateWaterSssParams` into `waterSssParams`).
- Rain/puddle ripples: `puddleRippleStrength=6.0`, `rainRippleStrength=2.15`, `rainRippleSize=1.0`. Caustic diffusion/dispersion: `waterCausticDepthDiffusion=0.5`, `waterCausticDispersion=1.0`.
- **Unwired leftovers**: `water_foam.comp.spv` is not in bundled shaders; `createWaterFoamResources`/`recordWaterFoam` forward declarations are wrapped in `#if 0` in `Settings.cpp`, and the static `recordWaterFoam` definition in `Water.cpp` has **0 call sites**. `rt_sun_volume.comp.spv` is loaded inside `createSunVisibilityPass()` in `Clouds.cpp` — and `createSunVisibilityPass` appears **only once** in the entire stripped C++ codebase (its own definition), i.e. it has **zero callers**.

<a id="en-sky"></a>

## 12. Sky, Hillaire Atmospheric Scattering, Moon/Stars, Cirrus and Aerial Perspective

### 12.1 Hillaire LUT Pipeline (Main Overworld Path)

- `sky_atmosphere.comp` includes `sky_hillaire_lut.glsl`, sampling transmittance and multi-scattering textures (`transmittanceLut` and `multiScatterLut` samplers; `skyHilTransmittanceToSun`, `skyHilTransmittanceToTop`, `skyHilSampleMultiScatter`) and building `skyAtmoFromUbo` from `cam.atmoParams0/1/2` (written by `populateAtmoParams`).
- **Branch on `cam.skyModelParams.x`** (`populateSkyModelParams` sets `params[0] = 1.0` when `dynamicSkyCloudMode=1`, default):
  - **Default dynamic branch (`params.x > 0.5`)**: `dynamicBuildSkyAtmoExact`, `skyHilEvaluateLightDynamic` (analytic LUT evaluation — does **not** call the sky MLP), `dynamicOvercastLuminanceFactor` and `dynamicTwMoonSuppress`.
  - **Non-dynamic branch (`params.x <= 0.5`, non-default)**: `skyHilEvaluateLight` inside `sky_hillaire_lut.glsl`, where `#if SKY_NEURAL_ATMO_V1` (defined 1 in file) calls `evalSkyAtmosphereMLP8` from `sky_neural_mlp_common.glsl` (UBO `skyNn` **3,728 B**). **Not executed by default** because `dynamicSkyCloudMode` defaults to 1.
- Non-Overworld dimensions (`abs(weatherParams.z - 1.0) >= 0.25`): End mode (`z ≈ 3.0`) calls `endSkyRadiance` (`end_sky_common.glsl`); other dimensions write constant `vec3(0.015, 0.015, 0.02)` with transmittance 1.0.

### 12.2 Atmosphere Scales, Moon/Stars and Rain Sky Dimming

| JSON key | Default | JSON key | Default |
| --- | --- | --- | --- |
| `atmoRayleighScale` | `2.0` | `atmoOzoneScale` | `0.85` |
| `atmoMieDensityScale` | `2.3` | `atmoMultiScatterScale` | `2.0` |
| `atmoMieAnisotropy` | `0.68` | `atmoAerialPerspectiveScale` | `0.95` |
| `atmoNightAirglowScale` | `1.0` | `starIntensity` | `2.0` |
| `sunAngularDiameterDegrees` | `1.75` | `sunDiskLuminance` | `1.15` |
| `sunDiffuseStrength` | `1.0` | `sunMarchFarDistance` | `128` |
| `moonDaylightDim` | `0.8` | `moonLightFloor` | `1.0` |

- `sky_hillaire_common.glsl` provides baseline Rayleigh/Mie helpers (`skyHillaireRayleighPhase`, `skyHillaireMiePhase`, `skyHillaireCoefficients`, `skyHillaireMultipleScattering`, `skyHillaireEvaluate`). `skyParams`/`skyParams0` and `skyModelParams` are filled in C++; C++ default `g_skyRainDim` is `1.65f` (written into `skyModelParams[3]` and scaled with rain; it is a C++ atomic default, not a JSON key).
- 6 legacy Bruneton `precompute_*.comp.spv` binaries remain bundled in `shaders/`, with **0 C++ non-comment references**.

### 12.3 High Cirrus and Aerial Perspective

- `cirrusEnabled = True` by default: `cirrusAltitude=9500.0` m, density (`cirrusDensity=1.0`), coverage bias (`cirrusCoverageBias=0.0`), scale (`cirrusScale=1.0`), stretch (`cirrusStretch=1.0`), speed (`cirrusSpeed=1.0`) and brightness (`cirrusBrightness=1.0`). Code lives in `sky_cirrus_sheet.glsl` (the header file is now tracked in Git; the shader `#include` referencing it is part of local uncommitted changes), with its own UI page `PAGE_CIRRUS = 22`.
- Ground aerial perspective: `groundAerialStrength = 2.0` and `groundAerialOcclusion = 0.7` alongside `atmoAerialPerspectiveScale = 0.95`.

<a id="en-fog"></a>

## 13. Fog, Volumetrics, Neural Multiple Scattering and VolReSTIR

### 13.1 Froxel Grid and Conservative Depth Scan

- `fogEnabled = True`, `FOG_FROXEL_DOWNSCALE = 4u` and `FOG_FROXEL_DEPTH = 36u` (`kFogFroxelR11Opt = true` in C++).
- `fog_froxel_light.comp` uses `local_size = 4×4×4`:
  - At the start of `main()`, lanes cooperatively scan a screen-depth tile footprint with unsigned stride (`uIdx += 4u`), tracking minimum/maximum raw depth (`laneMinRaw`, `laneMaxRaw`), solid-pixel UV sums (`laneSolidUvSum`, `laneSolidCount`) and sky presence (`laneHasSky`) into shared arrays (`sLaneMinRaw[4][4][4]`, `sLaneMaxRaw[4][4][4]`, `sLaneHasSky[4][4][4]`, plus reduced per-cell arrays `sCellMinDist`, `sCellMaxDist`, `sCellHasSky`, `sCellSolidCount`, `sCellSolidCentroid`), followed by `barrier()`. Shared transmittance vectors `s_fogSunTHigh` / `s_fogSunTLow` are also shared across the workgroup.
  - This lets froxel integration respect actual terrain depth discontinuities and sky boundaries (crisp occlusion).
- `fog_screen_apply.comp` (`local_size = 8×8×1`) applies froxel integration to screen color and composites shafts.

### 13.2 Neural Fog Multiple Scattering — Default-On (`evalFogMLP8`)

- `fogNeuralMsStrength = 1.5` (both JSON and C++ `g_fogNeuralMsStrength{1.5f}`) → `neuralMsStrength = clamp(..., 0.0, 1.5) = 1.5`, giving `nnBlend = 1.0`.
- When `sampleVisibleFromCam` is true and scatter energy exceeds epsilon (`totalScatter > 1e-5`), `fog_froxel_light.comp` calls `evalFogMLP8` from `fog_neural_mlp_common.glsl` (16→32→32→8 network, UBO `fogNn` **3,728 B**), blending neural multiple scattering `neuralSunMs` over `legacySunMs` and tinting `fogMs` (`nnSunTint` / `nnAmbWarmCool`) with a NaN guard fallback.
- `fog_screen_apply.comp` reuses the same `fogNn` weights for far shafts via `evalFogMLP8FarTintPrebiased` under `#if FOG_CRISP_SCREEN_SHAFTS && FOG_SCREEN_SHAFT_PERF_OPT && FOG_APPLY_S150_OPT` (all defined 1 in the file) and runtime `s_farNnBlend > 0.0`: it passes input features plus **preloaded shared-memory biases `s_farMlpBias0[0..7]`** (verified argument list) to avoid repeated UBO bias loads, with additional direct `evalFogMLP8` calls around lines 1314/1341.
- Ground anchoring `fogGroundAnchorStrength = 1.0` is active; optional separate ground mist `fogGroundMistEnabled = False` is off by default (height 1.0, extinction 0.45, distance 50.0, speed 0.5).

### 13.3 VolReSTIR Volumetric Resampling

- `volumetricRestir = 1` default on (UI button “体积光 ReSTIR” binds `pendingVolumetricRestir`).
- `kVOL_RESTIR_ZERO_LIGHT_SKIP = true`: `volRestirHasActiveLights()` returns `volRestirEnabled() != 0 && (g_localLightGpuCount > 0 || volDiagMode() != 0)` — with zero local lights and no diagnostic mode, VolReSTIR stages skip while sun froxel fog still runs.
- 6 stages (`VolRestir.cpp` `recordVolumeRestir`): initial candidates (`vol_restir.comp`), temporal reuse (`vol_restir_temporal.comp`), spatial reuse (`vol_restir_spatial.comp`), visibility rays (`vol_restir_visibility.comp`), integration (`vol_restir_integrate.comp`), SH history copy (`recordVolumeRestirShHistoryCopy`), plus screen composite `vol_restir_composite.comp` (`g_volRestirCompositePipeline`) into `g_godRayTargetImage`.
- `kVOL_RESTIR_K2_WAVE_OVERLAP_OPT = true`: `recordVolumeRestirWaveStage` in `Sharc.cpp` interleaves stages 0–5 **between K2 wave dispatches** so visibility queries overlap with K2 legs (sequential `recordVolumeRestir` fallback when overlap is off).

<a id="en-cloud"></a>

## 14. Volumetric Clouds (Off by Default) and Cloud Neural Networks

### 14.1 Default State: Disabled and Skipped in Recording

- `cloudEnabled = False` in `rtx-settings.default.json` (and `g_cloudEnabled` defaults to false).
- Verified skip gate in `Clouds.cpp`: `recordCloudPrepassForRtImpl` computes `cloudActive = !(skipWhenOff && !g_cloudEnabled.load()) && !g_sceneSkipCloudPrepassThisFrame` where `skipWhenOff` defaults true unless `ORION_CLOUD_SKIP_WHEN_OFF=0`. When `cloudActive` is false, `recordCloudNcMap` and `recordCloudNcMsCache` are **not called**.
- `dynamicSkyCloudMode = 1` controls the atmospheric LUT model, not volumetric cloud rendering.

### 14.2 Cloud Pipeline and Its 4 Neural Models (When Enabled)

1. **Incremental weather map (`cloud_neural_map.comp`, recorded by `recordCloudNcMap`)**: keyed by `CloudNcMapSignature`; inside `if (applyNeural)` calls `evalWeatherMLP3` (`cloud_weather_mlp_common.glsl`, `16 → 32 → 32 → 3` tanh, UBO `wNn` **3,392 B**) to produce weather residual (`ncExtractNeuralFeatures` / regime weights from `cloud_neural_core.glsl`).
2. **Multiple-scattering cache and online residual (`recordCloudNcMsCache`)**:
   - `recordCloudNcMsCache` (`Clouds.cpp` line ~8416) manages the MS cache and clears/resets `g_cloudOnlineResidualImage` on signature/camera changes.
   - Inside the same `recordCloudNcMsCache` function, the cloud online residual pipeline **`g_cloudOnlineResidualPipeline`** (SPIR-V `cloud_online_residual.comp.spv`) is dispatched when `runResidualThisFrame = residualActive && ((g_perfL10FrameSerial & 7u) == 0u)` — i.e., every **8 frames**, where `residualActive = (g_cloudOnlineResidual.load() > 0.001f)` and JSON default `cloudOnlineResidual = 1.0`. Dispatch size is `(64, 1, 1)` groups with barriers before and after.
   - Both `cloud_neural_ms_cache.comp` and `cloud_online_residual.comp` share `cloud_neural_mlp_common.glsl` (`evalFroxelMLP` / `evalFroxelMLP7`, `24 → 64 → 64 → 7`, UBO `nn` **12,416 B**), with 24-dimensional features from `ncExtractNeuralFeatures` and piecewise activations (softplus formula on outputs `[0..3]`, tanh on `[4..5]`, sigmoid on `[6]`). Strength parameter: `cloudNeuralSrStrength = 1.25` (JSON default verified).
3. **Temporal subsampling (`bayer2x2Offset`)**: `volumetric_cloud_resolve.comp` defines `ivec2 bayer2x2Offset(uint m)` (2×2 Bayer pattern indexed by `cam.frameCount & 3u`) for temporal resolve subsampling, alongside `cloudTemporalParams` UBO block. JSON temporal defaults: `cloudTemporalMode = 2` and `cloudTemporalDampStrength = 1.0` (`cloudMeanDepthReproject = True`).
4. **Temporal resolve (`volumetric_cloud_resolve.comp`, line ~815)**: calls `evalCloudResolveMLP4` (`cloud_resolve_mlp_common.glsl`, `16 → 24 → 24 → 4`, UBO `resNn` **2,208 B**); when `temporalMode == 2` uses a 6×6 shared tile and `subgroupBallot(needsResolve)` to skip inactive lanes/blocks, with NaN fallback `vec4(0.0, 1.4, -1.0, -1.2)`.
5. **ST-NCSR spatial-temporal super-resolution (`volumetric_cloud_composite.comp`, line ~543)**: calls `evalCloudStSrMLP10` (`cloud_sr_mlp_common.glsl`, `32 → 32 → 32 → 10`, UBO `srNn` **4,896 B**) for 10-channel reconstruction weights during cloud upscaling/composition, blending with weather map data (`cloud_weather_nubis_512.rgba8`).

Representative verified cloud JSON defaults (when clouds are turned on): `cloudCoverage = 0.55`, `cloudDensity = 1.8`, `cloudDetailStrength = 0.1`, `cloudDetailScale = 0.55`, `cloudType = 0.05`, `cloudBottom = 1696.0`, `cloudThickness = 2304.0`, `cloudViewDistance = 60000.0`, `cloudFarFadeDistance = 134000.0`, `cloudWeatherScale = 0.25`, `cloudWeatherCoupling = 0.8`, `cloudMsOctaves = 3.0`, `cloudMsEccentricity = 0.5`, `cloudMsAttenuation = 1.0`, `cloudQuality = 2`, `cloudTwoTierStep = True`, `cloudPowderEffect = 1.8`, `cloudAnvilStrength = 1.5`. Legacy `volumetric_clouds*.comp` / `v2`–`v4` precomputed SPVs are residue and are **not** the current cloud pipelines.

---

<a id="en-lod"></a>

## 15. Built-in LOD and Online-Trained Hash-Embedded Neural Radiance Field

Beyond Distant Horizons integration, Orion has a **built-in far-field LOD system** implemented in `cpp/backend/NativeLod.cpp` (settings keys prefixed `builtinLod*`).

### 15.1 Activation Conditions and Mode Parameters

- Defaults: `builtinLodEnabled = True`, `builtinLodDistanceChunks = 256`, `builtinLodQuality = 4`, `builtinLodNeuralMode = 3`.
- `orionBuiltinLodActive()` returns true only when `g_lodEnabled.load() && !g_dhRasterLodEnabled && !dhTexturesAvailable()` and the built-in LOD color view or pipeline is non-null. **Built-in LOD and Distant Horizons far-field are mutually exclusive**: when DH textures are available, built-in LOD steps aside for DH.
- Frame recording site: in `Frame.cpp` (around line 4271), after `recordSSHybridPass(cmd, ...)`, `recordOrionLodNeuralRadiance(cmd, renderWidth, renderHeight)` is called when `!g_sceneSkipLodThisFrame`.
- Neural mode is set via JNI `setOrionLodNeuralMode` into `g_lodNeuralMode` (C++ atomic initialized to `2`, clamped to `0..3` by JNI; JSON default sends **3**). Mode `0` or a pending neural reset (`g_lodNeuralResetRequested`) disables teacher capture features.

### 15.2 Hash Embedding + MLP Architecture (Code Constants)

Verified from `lod_neural_common.glsl` and `lod_neural_infer.comp`:

- MLP dimensions: `IN_DIM = 20`, `HID_DIM = 24`, `OUT_DIM = 8`; MLP parameter count `MLP_PARAMS = 1312`. Inference preloads weights into workgroup-shared memory `s_mlpW[1312]` for fast dot products.
- Two-level hash-grid embedding: `HASH_LEVEL_SLOTS = 4096` per level; parameter offsets `L0_BASE = 1312` and `L1_BASE = 9504`; hash parameter region size `HASH_SIZE = 16384`. **Total trainable parameters `TOTAL_PARAMS = 17696`** (1,312 MLP parameters + 16,384 hash-grid embedding parameters), stored in storage buffer `nnWeights.w`.
- Encoding conventions: `OUT_SCALE = 0.75`; direct-light gain encoded logarithmically in `[DIRECT_MIN = 0.45, DIRECT_MAX = 2.4]` with `LOG_SPAN = 2.0` (decoded via `clamp(exp((v - 0.5) * 2.0), 0.45, 2.4)`); normals decoded with octahedral encoding via `lodNnDecodeOctNormal`.

### 15.3 Not Inference-Only: 7 Compute Pipelines Form a GPU Online-Training Loop

In the **local uncommitted `NativeLod.cpp`** worktree version (unlike remote HEAD's 3-pipeline version), `ensureOrionLodNeuralResources()` chains **7 required `makeCompPipe` calls with `||`** (plus a subsequent non-fatal `makeCompPipe("shaders/lod_direct_audit.comp.spv", g_directAudit)`). If **any** of the 7 fails to create, `g_lodNnPipelinesFailed` becomes `true` and it returns `false`:

| Pipeline SPV | Dispatch size | Role (verified from call sites) |
| --- | --- | --- |
| `lod_neural_train.comp.spv` | `(…, 32u, 1u, 1u)` | Computes training gradients / residuals from captured direct-light teacher signals (source tracked in Git) |
| `lod_neural_refill.comp.spv` | `128u, 1u, 1u` | Hash table / sample refill (**binary-only SPV (now tracked in Git), no source**) |
| `lod_neural_validate.comp.spv` | Validation stage | Training state validation (**binary-only SPV (now tracked in Git), no source**) |
| `lod_neural_validate_ema.comp.spv` | Validation stage | EMA (exponential moving average) validation (**binary-only SPV (now tracked in Git), no source**) |
| `lod_neural_adam.comp.spv` | `(17696 + 255) / 256 = 70` groups | **Adam optimizer parameter update step** iterating over all 17,696 parameters (source and SPV both tracked) |
| `lod_neural_finalize.comp.spv` | `1u, 1u, 1u` | Epoch finalization and weight publication (**binary-only SPV (now tracked in Git), no source**) |
| `lod_neural_infer.comp.spv` | `(renderWidth+7)/8, (renderHeight+7)/8` (8×8 workgroups) | Full-screen LOD pixel neural radiance inference (source and SPV tracked; local uncommitted edits include header `lod_far_light.glsl`, which is itself now tracked) |

- **Teacher capture**: `recordLodDirectCapture` runs only when `(g_lodNnLogCounter % 16u) == 7u` (once per 16-frame phase), `g_directAudit` pipeline exists, built-in LOD is active, `k2DirectIndirectSplitEnabled()` is true, K2 direct-light buffers and RR diffuse/albedo and normal/roughness views are ready, LOD is not skipped this frame, and far-field voxel night-vision RT mode is off (dispatch `128, 1, 1`). `recordOrionLodNeuralRadiance` also checks `directAvailable` and `g_directCaptured && g_directFrame == frameCount` before deciding to run a training round, then runs the inference pass (`lod_neural_infer.comp`).
- **Inference pixel filtering** (`lod_neural_infer.comp` non-comment code): checks screen bounds, reads `ptLandingRecords` (when `pc.flags` bits such as `16` apply) to exclude pixels already covered by near-field PT landing points, and reads `orionLodDepthImage` where `lodDist <= 0.5` marks non-LOD pixels. A diagnostic probe mode (`pc.flags & 2048u`) writes `nnMeta.seam` and performs 4-neighbor edge probing (`edgeProbe`) for seam/consistency diagnostics.

### 15.4 Actual Local-vs-Remote Difference: 7-Pipeline Local Source vs 3-Pipeline Remote HEAD Source

> Correction: an earlier version of this section cross-referenced the **local uncommitted 7-pipeline `NativeLod.cpp` code** against the **remote file list** and wrongly concluded that remote `main` lacks 4 SPVs and therefore always skips neural LOD. Checking the committed `HEAD` source directly (`git show HEAD:cpp/backend/NativeLod.cpp`, comment-stripped) shows the facts below:

1. **Remote HEAD's own neural LOD loader uses 3 pipelines**: the `NativeLod.cpp` committed on `origin/main` (`dd7d832`) checks only `g_lodNnTrainPipeline`, `g_lodNnAdamPipeline`, `g_lodNnInferPipeline` (plus weight buffers and descriptor resources) in `ensureOrionLodNeuralResources`. Those correspond to `lod_neural_train.comp.spv`, `lod_neural_adam.comp.spv` and `lod_neural_infer.comp.spv` — **all three have always been tracked in Git**. A clean clone of remote `main` therefore does **not** lack LOD neural SPV files for its committed C++ code (whether a frame runs neural LOD still depends on `builtinLodEnabled`, `orionBuiltinLodActive()` / DH mutual exclusion, and render targets being ready).
2. **The 7-pipeline online-training chain is an uncommitted local source edit**: the 7-pipeline initialization (the four extra required `refill` / `validate` / `validate_ema` / `finalize` pipelines), `recordLodDirectCapture` teacher capture and `g_directAudit` usage described in §15.2–§15.3 come from **uncommitted local working-tree edits** to `NativeLod.cpp` and `Frame.cpp` — **not yet committed or pushed**. Remote C++ source on `origin/main` is still the 3-pipeline version.
3. **Missing dependency files were added to Git in commit `dd7d832`**: the 4 previously untracked LOD neural SPVs (`lod_neural_refill`, `validate`, `validate_ema`, `finalize` `.comp.spv`), plus `lod_direct_audit.comp` (source) and its `.comp.spv`, have now been committed and pushed (following repo convention, SPVs are tracked only under `src/main/resources/shaders/`; `cpp/shaders/*.spv` are untracked working copies). Git now tracks all 7 neural LOD SPVs and the `lod_direct_audit` source + SPV, so packaged builds on both local and remote have these files.
4. **Remaining source-level limitations**:
   - Those 4 LOD SPVs (`refill` / `validate` / `validate_ema` / `finalize`) remain **binary-only**: there is **no corresponding `.comp` source** on disk or in Git, so they cannot be rebuilt or layout-verified from source if `lod_neural_common.glsl` buffer layouts change.
   - `lod_direct_capture` has **no non-comment loading reference** in C++ (comment-only mention), so `lod_direct_capture.comp.spv` was intentionally left untracked.
   - To make remote C++ source actually use the 7-pipeline online-training logic, the local modifications to `NativeLod.cpp` and `Frame.cpp` would still need to be reviewed and committed separately.

### 15.5 Other Far-Field Files

- `orion_farfield.dll` ships in `natives/windows` and is extracted to `gameDir`, but non-comment C++ code in `cpp/backend` contains no reference to its module name or loading it.
- `src/main/resources/shaders/dh_lod_raster.comp.spv` is a precompiled SPV in remote Git with no corresponding source file.

<a id="en-dlss"></a>

## 16. Denoising, Upscaling and Frame Generation: DLSS RR / SR, NRD Status and Raw Output

### 16.1 Real Behavior of the Three `denoiserMode` Values

Verified branch logic in `Frame.cpp` (around lines 2892–2940):

```text
requestedSR         = (upscalerMode == 1 && denoiserMode == 0)
useSR               = requestedSR && srFunctionsOk
useRR               = !useSR && denoiserMode == 0 && rrFunctionsOk
nrdFullscreenActive = (denoiserMode == 1)
rawNoDenoise        = !useSR && !useRR && !nrdFullscreenActive
```

| `denoiserMode` | Mode | Default | Actual behavior from code and runtime log |
| --- | --- | --- | --- |
| `0` | `DENOISER_MODE_DLSS_RR` | **Yes (default)** | Uses Streamline DLSS Ray Reconstruction (denoising + upscaling from internal RT resolution to output). If `upscalerMode=1` and SR functions are ready (`useSR`), switches to DLSS Super Resolution |
| `1` | `DENOISER_MODE_NRD` | No | **Effectively un-denoised output.** `Nrd.cpp` does contain NRD pipeline/descriptor code and local DI composite shaders (`rt_nrd_composite.comp` / `nrd_composite.comp`), and `g_nrdFullscreenReady` can be set — but `Frame.cpp` explicitly detects and logs: NRD mode currently has no available full-screen denoiser inputs (`IN_VIEWZ` / `IN_NORMAL_ROUGHNESS` / `IN_DIFF_RADIANCE_HITDIST` / `IN_MV` and the ReSTIR DI spatial buffer at binding 41 have no producers in this pipeline), so **this frame outputs un-denoised** ("本帧按「未降噪」输出"). The settings UI label says verbatim `NRD（实验，暂等同未降噪）` |
| `2` | `DENOISER_MODE_OFF` | No | Denoiser disabled: **outputs raw un-denoised RT result directly**, and never falls back to vanilla rasterization |

### 16.2 DLSS RR Modes, Custom Upscale Ratio and Presets

- Default `rrMode = 4` maps (`Frame.cpp:2942` switch) to:
  - `0` → `sl::DLSSMode::eMaxPerformance`
  - `1` → `sl::DLSSMode::eBalanced`
  - `2` → `sl::DLSSMode::eMaxQuality`
  - `3` → `sl::DLSSMode::eDLAA`
  - `4` → **`sl::DLSSMode::eUltraPerformance` (default)**
  - other → `eMaxQuality`
- When `customUpscalePct` is in `[33, 100]` it overrides mode via `dlssModeForCustomPercent` (`>=99` → `eDLAA`, `>=63` → `eMaxQuality`, `>=54` → `eBalanced`, `>=42` → `eMaxPerformance`, otherwise `eUltraPerformance`).
- Verified DLSS RR options: `colorBuffersHDR = eTrue`, `normalRoughnessMode = ePacked`, `alphaUpscalingEnabled = eFalse`, `preExposure = 1.0`, `exposureScale = 1.0`, `sharpness = 0.0`. All DLSS preset slots (`dlaaPreset`, `qualityPreset`, `balancedPreset`, `performancePreset`, `ultraPerformancePreset`, `ultraQualityPreset`) are uniformly set to **`sl::DLSSDPreset::ePresetF`**. SR options use `srMode` (default `srMode = 2`) or the custom percent mapping.

### 16.3 Frame Generation, Reflex and Streamline Components

- Defaults: `fgMultiplier = 0` (**frame generation off**), `reflexMode = 2`, `slDevPlugins = False`.
- Streamline/DLSS libraries bundled (18 DLLs in `src/main/resources/natives/windows/`): `sl.interposer.dll`, `sl.common.dll`, `sl.dlss.dll`, `sl.dlss_d.dll` (DLSS RR), `sl.dlss_g.dll` (frame generation), `sl.reflex.dll`, `sl.pcl.dll`, `sl.deepdvc.dll`, `sl.directsr.dll`, `sl.nis.dll`, `sl.nvperf.dll` plus `nvngx_dlss.dll`, `nvngx_dlssd.dll`, `nvngx_dlssg.dll`, `nvngx_deepdvc.dll`, `NvLowLatencyVk.dll` and `rtx_backend.dll` (full list in §3.2 and §22).
- `Platform.cpp` `LoadMfgUnlockModuleIfPresent()` probes for an external `RTXMFG.dll` multi-frame-generation unlock module at runtime. It is **not shipped** in the repo or JAR; if absent, it logs that unlock is inactive without affecting normal RR or frame generation.

<a id="en-post"></a>

## 17. Auto Exposure, Tone Mapping (ACES 2.0), Post-Processing and Color Management

### 17.1 Auto Exposure and Neural Histogram Residual (`rr_ae_adapt.comp`)

- Recorded in the post chain in `PostFx.cpp`. In `main()`, if `ae.enabled == 0` it clears histogram bins and resets exposure state, calls `publishExposure()` and returns. When enabled, it iterates `AE_BIN_COUNT` luminance bins to compute total sample count, highlight weights (`smoothstep(-3, -2, binCenter)`) and first/second log-luminance moments (mean and variance/standard deviation).
- With non-empty samples it performs a **trimmed mean** (excluding extreme solar highlight and deep shadow bins), and under `#if RR_AE_NEURAL_RESIDUAL` (file defines `#define RR_AE_NEURAL_RESIDUAL 1`) calls **`evalAeResidualMLP4`** (`ae_neural_mlp_common.glsl`, UBO `aeNn`, `16 → 16 → 16 → 4`, **1,232 B**):
  - Inputs: 8 aggregated luminance-band statistics (`band0..band7` packed into `bLo`/`bHi`), normalized mean/stddev, bimodality index `bimodalIdx` (detecting dark-room bright-light distributions), highlight tail fraction `highlightTail`, sun elevation `sunElev`, rain amount `rain`, underwater state (`cam.waterSimState.w != 0`), and Nether/End dimension flags (`weatherParams.z`).
  - Outputs: a 4-channel neural residual adjusting `aeDeltaKeyEV`, `aeTrimLowShift` / `aeTrimHighShift` and adaptation speed multiplier `aeSpeedMul`.
- `publishExposure()` writes final exposure into the 1×1 `dlssExposureImage` consumed by DLSS SR/RR. Defaults: `autoExposureEnabled = True` and `autoExposureCompensation = 0.5` (note: JSON key is `autoExposureCompensation`, not `autoExposureStrength`).

### 17.2 Tone Mapping Mode Table (`post_display_common.glsl`)

`postTonemap(vec3 exposed)` dispatches on `display.tonemapMode` (`postTonemapMode` setting):

| `tonemapMode` | Function expression (verbatim from code) | Description |
| --- | --- | --- |
| `0` (and fallback for unmatched values) | `wideShoulderRGB(uchimura(exposed), exposed, 0.50, 0.50, 1.0)` | Uchimura curve with wide-shoulder hue-preserving highlight compression |
| `1` | `agxEotf(agx(exposed))` | Full AgX transform (both `agx()` encoding curve and EOTF) |
| `2` | `wideShoulderRGB(khronosPbrNeutral(exposed), exposed, 0.50, 0.46, 1.0)` | Khronos PBR Neutral with wide-shoulder highlight extension |
| `3` | `wideShoulderRGB(acesFilmic(exposed), exposed, 0.60, 0.619, 0.542)` | ACES Filmic curve with wide-shoulder compression |
| `4` | `uncharted2(exposed)` | Uncharted 2 (Hable) tone mapping |
| `5` | `reinhardJodie(exposed)` | Reinhard Jodie luminance-ratio curve |
| **`6` (default `postTonemapMode=6`)** | `aces2DisplayLinear(exposed)` | **ACES 2.0 display-linear transform** (LUT pre-baked by `aces2_bake_lut.comp`, loaded in `PostFx.cpp`) |

### 17.3 Post-Processing Pass Chain and Color Parameters

- Post-processing SPIR-V modules loaded/recorded in `PostFx.cpp`:
  - `rr_local_tonemap.comp.spv` (local/zonal tone mapping)
  - `rr_display_post.comp.spv` (main display post-processing pass)
  - `bloom_composite.comp.spv` (bloom composite, default `postBloomStrength = 0.3`)
  - `aces2_bake_lut.comp.spv` (ACES 2.0 LUT baking)
  - Plus cloud/fog/god-ray composite passes: `volumetric_cloud_composite`, `fog_froxel_composite`, `god_ray_composite` and `vol_restir_composite`.
- Lens flare: `camFxLensFlare = 1.0` by default; implementation in `post_lens_flare_common.glsl` (the header itself is now tracked in Git; its inclusion by locally modified `post_display_common.glsl` and `rr_camera_fx.comp` is part of local uncommitted changes, see §21.4). Color grading runs in `pow(displayLinear, 1/gamma)` space (UI page `PAGE_ADV_COLOR_GRADE = 27`).
- Dithering: `postDitherScale = 1.05` (mitigates 8-bit SDR banding).
- Color management defaults: `colorManageKelvin = 9000`, `colorManageTint = -0.07`, `gamutCompress = 0` (gamut compression off by default).
- HDR: **`hdrEnabled = False` by default (SDR output)**. HDR parameters when enabled: `hdrReferenceWhiteNits = 302.0` nits and `hdrPeakNits = 1000.0` nits.

<a id="en-nn"></a>

## 18. Complete Neural Model Inventory (Code-Verified Structures, UBO Bytes and Default Status)

Orion bundles self-trained compact neural networks. This table is derived from **non-comment code** rather than the previous README's vague "11 active" claim:

- **UBO byte sizes** are computed directly from the `uvec4 Wk[N]` and `uvec4 bk[M]` arrays in each shader's weight `uniform` block (each `uvec4` = 16 bytes = 8 packed FP16 values), cross-checked against row counts and activation dimensions. **Two header comments were found to overstate size by 16 B**: the cloud weather header comment says 3,408 B while its arrays sum to **3,392 B**; the cloud resolve header comment says 2,224 B while its arrays sum to **2,208 B**. The array sums below are authoritative.
- Forward passes unpack FP16 weights via `unpackHalf2x16` and avoid large per-thread local arrays (using shared-memory weight staging where applicable), and include NaN/Inf fallback guards.
- Total: **9 independent GLSL MLP weight sets (10 forward entry functions) + 1 hash-embedding + MLP LOD neural field = 10 independent parameter models**. The fog network's `evalFogMLP8FarTintPrebiased` and `evalFogMLP8` **share the same `fogNn` weight UBO** (the prebiased variant passes preloaded `s_farMlpBias0` biases and far-shaft inputs), so it is not a 10th GLSL network.

| # | Network / forward function | Header & weight UBO | Architecture (code-verified) and output activations | UBO bytes (array sum) | Executes in default scene? |
| --- | --- | --- | --- | --- | --- |
| 1 | Fog neural multiple scattering: `evalFogMLP8` / `evalFogMLP8FarTintPrebiased` (two entry points sharing weights) | `fog_neural_mlp_common.glsl`, UBO `fogNn` | `16 → 32 (SiLU) → 32 (+res, SiLU) → 8` | **3,728 B** (`W`: 64/128/32, `b`: 4/4/1) | **Yes, default-on**: `fogNeuralMsStrength=1.5` gives `nnBlend=1.0` on camera-visible fog samples with scatter > 1e-5; far-shaft screen apply calls the prebiased variant when `s_farNnBlend > 0` under the three shaft-opt macros |
| 2 | Water volume optical 3D LUT: `evalWaterVolumeMLP4` | `water_volume_mlp_common.glsl`, UBO `waterVolNn` (`water_volume_lut.comp`) | `16 → 32 (SiLU) → 32 (+res, SiLU) → 4` | **3,472 B** (`W`: 64/128/16, `b`: 4/4/1) | **Yes, default-on**: builds the 32×32×16 underwater optical LUT, blended near surface via `smoothstep(0, 0.08, depthU)` |
| 3 | Water caustic neural resolve: `evalWaterCausticMLP4` | `water_caustic_mlp_common.glsl`, UBO `causticNn` (`water_caustic_resolve.comp`) | `16 → 16 (SiLU) → 16 (+res, SiLU) → 4` with NaN guard | **1,232 B** (`W`: 32/32/8, `b`: 2/2/1) | **Yes, on default wave shape**: `WATER_CAUSTIC_NEURAL_RESOLVE=1` and `waterFftWaveShape=0` (`hpMode=false`) select the neural path (non-zero wave shape switches to HPWater À-trous branch) |
| 4 | Auto-exposure neural residual: `evalAeResidualMLP4` | `ae_neural_mlp_common.glsl`, UBO `aeNn` (`rr_ae_adapt.comp`) | `16 → 16 (SiLU) → 16 (+res, SiLU) → 4` | **1,232 B** (`W`: 32/32/8, `b`: 2/2/1) | **Conditionally yes**: `RR_AE_NEURAL_RESIDUAL=1` compiled in; runs when `ae.enabled != 0` (default `autoExposureEnabled=True`) and histogram sample count `total > 0` |
| 5 | LOD neural radiance field (hash embedding + MLP, with online training) | `lod_neural_common.glsl` (used by `lod_neural_train.comp` / `lod_neural_infer.comp`) | 2-level hash embedding (16,384 params) + `20 → 24 → 24 → 8` MLP (1,312 params) = **17,696** trainable params, Adam optimizer updates | Stored in storage buffer `nnWeights.w` (not std140 UBO) | **Runs with local uncommitted 7-pipeline code** (all 7 SPVs now tracked; `NativeLod.cpp` edits not yet committed); remote HEAD's own 3-pipeline code uses the 3 SPVs already tracked in Git (§15.4) |
| 6 | Cloud weather-map neural residual: `evalWeatherMLP3` | `cloud_weather_mlp_common.glsl`, UBO `wNn` (`cloud_neural_map.comp`) | `16 → 32 (SiLU) → 32 (+res, SiLU) → 3` (tanh) | **3,392 B** (`W`: 64/128/12, `b`: 4/4, no `b2` output bias) | **No by default** (`cloudEnabled=False`); when clouds enabled, inside `if (applyNeural)` |
| 7 | Cloud multiple-scattering / online residual MLP: `evalFroxelMLP7` (and `evalFroxelMLP`) | `cloud_neural_mlp_common.glsl`, UBO `nn` (shared by `cloud_neural_ms_cache.comp` and `cloud_online_residual.comp`) | `24 → 64 (SiLU) → 64 (+res, SiLU) → 7` (piecewise softplus / tanh / sigmoid formulas) | **12,416 B** (`W`: 192/512/56, `b`: 8/8, no `b2` output bias; 776 `uvec4` × 16 B) | **No by default**; when clouds enabled, in `recordCloudNcMsCache` passes (residual dispatch every 8 frames when active) |
| 8 | Cloud temporal resolve: `evalCloudResolveMLP4` | `cloud_resolve_mlp_common.glsl`, UBO `resNn` (`volumetric_cloud_resolve.comp`) | `16 → 24 (SiLU) → 24 (+res, SiLU) → 4` | **2,208 B** (`W`: 48/72/12, `b`: 3/3) | **No by default**; when clouds enabled and temporal resolve triggers |
| 9 | Cloud spatiotemporal super-resolution ST-NCSR: `evalCloudStSrMLP10` | `cloud_sr_mlp_common.glsl`, UBO `srNn` (`volumetric_cloud_composite.comp`) | `32 → 32 (SiLU) → 32 (+res, SiLU) → 10` | **4,896 B** (`W`: 128/128/40, `b`: 4/4/2) | **No by default**; when clouds enabled at cloud composite/upscale |
| 10 | Sky static-atmosphere neural residual: `evalSkyAtmosphereMLP8` | `sky_neural_mlp_common.glsl`, UBO `skyNn` (`sky_atmosphere.comp`) | `16 → 32 (SiLU) → 32 (+res, SiLU) → 8` | **3,728 B** (`W`: 64/128/32, `b`: 4/4/1) | **No by default**: sits inside `cam.skyModelParams.x <= 0.5` (non-dynamic sky branch) under `#if SKY_NEURAL_ATMO_V1`; default `dynamicSkyCloudMode=1` uses `skyHilEvaluateLightDynamic` |

Summary by default execution on a typical Overworld frame (with DH not supplying far-field textures):

- **Active in local worktree default scene**: models **1, 2, 3, 4** (fog multiple scattering, water volume LUT, water caustic resolve, auto-exposure residual when bins are non-empty) plus **5** (LOD neural field: runs in local builds using the 7-pipeline loader path, provided LOD isn't mutually excluded by active DH textures; remote HEAD's own 3-pipeline loader uses 3 SPVs that were already tracked in Git — and all 7 SPVs are now in Git).
- **Disabled by default toggle**: models **6, 7, 8, 9** (all 4 cloud MLPs, gated by `cloudEnabled=False`).
- **Disabled by default mode branch**: model **10** (sky MLP, gated by `dynamicSkyCloudMode=1`).
- Bundled `orion_farfield.dll` is not counted in this table because non-comment C++ never loads its module name and its model definition/source is not in the repository.

<a id="en-defaults"></a>

## 19. Key Default Settings Cheat Sheet

Values below come from `src/main/resources/rtx-settings.default.json` and C++/Java non-comment code (the JSON contains 322 top-level keys; this table lists the ones most affecting visuals and performance). Config keys that are C++ constants rather than JSON entries are explicitly marked.

### 19.1 Denoiser, Upscaling and Frame Generation

| Key | Default | Meaning |
| --- | --- | --- |
| `denoiserMode` | `0` | `0` = DLSS RR, `1` = NRD (currently outputs un-denoised), `2` = denoiser off (raw un-denoised RT output) |
| `rrMode` | `4` | DLSS RR preset mode: `4` = `eUltraPerformance`; 0 = MaxPerf, 1 = Balanced, 2 = MaxQuality, 3 = DLAA |
| `upscalerMode` | `0` | `1` together with `denoiserMode=0` selects DLSS SR |
| `srMode` | `2` | DLSS SR mode value when custom percentage is inactive |
| `fgMultiplier` | `0` | Frame generation off by default |
| `reflexMode` | `2` | Reflex latency mode |
| `slDevPlugins` | `False` | Streamline development plugin toggle |

### 19.2 Ray Tracing, GI, Local Lights and SHaRC

| Key | Default | Meaning |
| --- | --- | --- |
| `indirectMode` | `1` | Enables indirect lighting and SHaRC (`g_indirectModeOverride=1` → mode byte 3 update+query when SHaRC buffers ready) |
| `giBounces` | `8` | Max GI bounce count (JNI validates 0..8) |
| `giNearRate` | `2` | Near-field GI rate (env `ORION_GI_NEAR_RATE` also defaults to 2) |
| `giRoulette` | `1` | Russian Roulette termination enabled |
| `aoNearSamples` / `aoMidSamples` | `5` / `0` | Near and mid AO sample settings |
| `sunShadowSamples` | `1` | Sun shadow rays per pixel |
| `directLightMode` | `0` | **VPT ReSTIR DI temporal/spatial reservoir reuse off by default** (local lights use VPT grid + RIS/MIS) |
| `localLightRisCandidates` | `16` | RIS candidate budget (`cam.perfSecondary.x` / `vptRisProposalCount()`) |
| `localLightAreaSamples` | `1` | Local area-light sample count |
| `localLightIntensity` / `localLightMaxDistance` | `1.1` / `2.0` | Local light intensity and range scaling parameters |
| `localLightShapeShadow` | `True` | Shaped local-light shadow toggle |
| `dynamicLightIntensity` | `1.0` | Dynamic light intensity multiplier |
| `noDirectLightAmbient` | `0.0032` | Ambient floor without direct lighting |
| `serEnabled` | `True` | Selects precompiled `_ser` SER shader variants when available |
| `sparseRatePercent` | `30` | Sparse sampling rate percent (`sparseParams[1]`) |

### 19.3 Material and Glass

| Key | Default | Meaning |
| --- | --- | --- |
| `pomDepth` / `pomSharp` | `0.03` / `True` | POM depth scale and sharp sampling |
| `trueSubsurfaceScattering` | `True` | Enables `sssLocal` / `sssSunEval` SSS evaluation |
| `entityArmorMetal` | `True` | Entity armor metallic classification |
| `glossyRoughLod` | `True` | Roughness LOD filtering for glossy materials |
| `materialReflectCausticStrength` | `2.0` | Translucent reflective hardcore caustic strength (`recordTranslucentCausticPass`; skips at ≤0.01, analytic cube wave at ≥1.5) |

### 19.4 Water and Caustics

| Key | Default | Key | Default |
| --- | --- | --- | --- |
| `waterFftEnabled` | `True` | `waterPhysicalPhase` | `True` |
| `waterFftWaveShape` | `0` (selects neural caustic branch) | `waterReflectionInterval` | `1` |
| `waterFftAmplitude` | `0.5` | `waterCausticDepthDiffusion` | `0.5` |
| `waterFftChoppiness` | `3.0` | `waterCausticDispersion` | `1.0` |
| `waterFftDetail` / `waterFftDetailWeight` | `0.3` / `3.0` | `waterCrestBacklit` | `2.0` |
| `waterFftSwellWeight` | `2.0` | `waterStyleCausticStrength` | `1.15` |
| `waterFftTilePeriod` | `36.0` | `waterStyleDensityScale` | `2.1` |
| `waterFftWindSpeed` | `2.0` | `waterStyleFineScale` / `waterStyleMidScale` | `0.65` / `0.75` |
| `waterStyleSwellScale` | `0.95` | `waterStyleTintMix` | `0.63` |
| `waterStyleWaveScale` / `waterStyleWaveSpeed` | `0.8` / `1.5` | `waterSssStrength` / `waterSssBoost` | `1.0` / `2.0` |
| `waterSssNonlinear` / `waterSssPhaseG` | `1.0` / `0.8` | `rainRippleStrength` / `rainRippleSize` | `2.15` / `1.0` |
| `puddleRippleStrength` | `6.0` | — | — |

FFT resolution is **not** a JSON key — it is the C++ compile-time constant `WATER_FFT_RESOLUTION = 512`.

### 19.5 Sky, Atmosphere, Fog, Clouds and LOD

| Key | Default | Notes |
| --- | --- | --- |
| `cloudEnabled` | `False` | **Volumetric clouds off by default** |
| `dynamicSkyCloudMode` | `1` | Dynamic Hillaire atmospheric LUT mode (`skyModelParams[0]=1.0`); Java also supports legacy alias key `udsSkyCloudMode` |
| `cirrusEnabled` | `True` | High cirrus enabled (`cirrusAltitude=9500.0`) |
| `atmoRayleighScale` / `atmoMieDensityScale` / `atmoMieAnisotropy` | `2.0` / `2.3` / `0.68` | Rayleigh/Mie scales and Mie phase anisotropy `g` |
| `atmoOzoneScale` / `atmoMultiScatterScale` | `0.85` / `2.0` | Ozone absorption and multi-scatter scaling |
| `atmoAerialPerspectiveScale` / `atmoNightAirglowScale` | `0.95` / `1.0` | Aerial perspective and night airglow scales |
| `fogEnabled` | `True` | Froxel fog and volumetrics enabled |
| `fogNeuralMsStrength` | `1.5` | Fog neural multiple-scattering strength (`nnBlend` reaches 1.0) |
| `fogGroundAnchorStrength` | `1.0` | Ground fog anchor strength |
| `fogGroundMistEnabled` | `False` | Optional ground-mist layer off by default (height 1, extinction 0.45, distance 50, speed 0.5) |
| `groundAerialStrength` / `groundAerialOcclusion` | `2.0` / `0.7` | Ground aerial perspective and occlusion factors |
| `volumetricRestir` | `1` | VolReSTIR on (skipped when zero local lights and diagnostic mode off) |
| `builtinLodEnabled` | `True` | Built-in LOD enabled (mutually exclusive with active DH raster/texture LOD) |
| `builtinLodDistanceChunks` | `256` | Built-in LOD view distance in chunks |
| `builtinLodQuality` / `builtinLodNeuralMode` | `4` / `3` | LOD quality tier and neural mode (0..3 via JNI clamp) |

### 19.6 Post-Processing, Exposure, Color and HDR

| Key | Default | Notes |
| --- | --- | --- |
| `autoExposureEnabled` / `autoExposureCompensation` | `True` / `0.5` | Auto exposure enable and compensation (no `autoExposureStrength` key) |
| `postTonemapMode` | `6` | `6` = `aces2DisplayLinear`; 0 = Uchimura, 1 = AgX, 2 = Khronos Neutral, 3 = ACES Filmic, 4 = Uncharted 2, 5 = Reinhard Jodie |
| `postBloomStrength` / `postDitherScale` | `0.3` / `1.05` | Bloom strength and dithering scale |
| `camFxLensFlare` | `1.0` | Lens flare strength |
| `colorManageKelvin` / `colorManageTint` / `gamutCompress` | `9000` / `-0.07` / `0` | White balance temperature, tint and gamut compression |
| `hdrEnabled` | `False` | SDR output by default; HDR uses `hdrReferenceWhiteNits=302.0` and `hdrPeakNits=1000.0` when enabled |

<a id="en-build"></a>

## 20. Building, Shader Deployment and Packaging

### 20.1 Java Mod Build and Distribution ZIP

- Standard Gradle Wrapper (`gradlew` / `gradlew.bat`). Before building on any machine without `D:/RTX`, override or fix the hardcoded `org.gradle.java.home=D:/RTX` in `gradle.properties` (and set `org.gradle.installations.paths` appropriately).
- `gradlew build` produces the mod JAR in `build/libs/` and runs `distZip` to produce **`build/distributions/<project.name>-<version>.zip`**, containing:
  - `mods/<mod JAR>`: Java classes, Mixin configs, `fabric.mod.json`, `rtx-settings.default.json`, 18 DLLs from `natives/windows` (~125.8 MB), runtime `shaders/` resources, and license/notice files.
  - Top-level `shaders/` folder in the ZIP: **reproducibility caveat in `build.gradle`** — if an untracked `run/shaders` directory exists on the developer's machine and contains all files required by the manifest, `distZip` **copies from `run/shaders` first**; otherwise it falls back to `src/main/resources/shaders`. Local uncommitted test shaders in `run/shaders` can therefore silently enter a release ZIP.
- Packaging excludes `**/*.bak_*` and the duplicate root-level `src/main/resources/rtx_backend.dll` from both `processResources` and `jar`, so `.bak` files tracked in Git do not end up in the JAR (though they still bloat checkout size).

### 20.2 Native C++ Compilation Reality and `_deploy_stale_spv.py`

- **`rtx_backend.dll` is not reproducibly built from a clean Git clone**: `cpp/CMakeLists.txt` is tracked, but unconditionally references `cpp/tools/precache/main.cpp` (missing from the repo) and requires untracked non-submodule directories `cpp/deps/NRD` (`NRD.lib`) and `cpp/deps/streamline/include` (all under gitignored `cpp/deps/`). Instead, the repository's build model **consumes the precompiled native binary `src/main/resources/natives/windows/rtx_backend.dll` committed to Git** — `gradlew build` does not compile C++.
- **Production shader macro-variant compilation is done by `_deploy_stale_spv.py`** at the repo root (tracked in Git):
  - Hardcodes `GLSLANG = r'C:\VulkanSDK\1.4.309.0\Bin\glslangValidator.exe'` and `SPIRV_DIS = r'C:\VulkanSDK\1.4.309.0\Bin\spirv-dis.exe'`.
  - Maintains an **incremental fingerprint manifest (`cpp/shaders/.deploy_fingerprint.json`)**: for every output SPV it records source path `source`, full compile flags `flags` (`BASE_FLAGS` + counter/RMISS-slim flags + variant `EXTRA_FLAGS`), the MD5 of the source file **and its recursive `#include` closure** (`sources`), and the compiled SPV's MD5 (`spv`). Compilation is skipped only when every fingerprint component matches — preventing stale SPVs when only a `-D` flag or included header changes.
  - Macro sets matter: for example `rt_test_sharc_update.rgen.spv` is built with **6 macros together**: `-DSHARC_UPDATE=1`, `-DORION_K2_TRANSPORT`, `-DORION_K2_MATERIAL_INLINE`, `-DORION_K2_INDIRECT_STAGE`, `-DORION_K2_CONSUMER_MAT_REUSE_ONLY` and `-DCLOUD_SHADOWS=0` (plus `-DRT_ENABLE_SER` for the `_ser` variant).
  - Runs **post-compile SPIR-V disassembly assertions via `spirv-dis`**: when counter instrumentation is enabled (`ORION_RT_STAGE_COUNTERS=1`), shaders referencing `rt_stage_counters.glsl` must carry Decoration Binding 93 in SPIR-V and meet atomic-write count thresholds; non-counter builds must not have Binding 93. Builds with `ORION_RMISS_SLIM=1` must produce an `rt_test.rmiss.spv` whose hash differs from the non-slim baseline.
  - Deploys to **three directories** and verifies per-file hash equality across all three: `run/shaders`, `src/main/resources/shaders` and `build/resources/main/shaders`.

<a id="en-engineering"></a>

## 21. Engineering Hygiene, Audit Findings and Known Pitfalls

This section summarizes the engineering-quality audit of the **remote GitHub repository** (`https://github.com/1231asadwdfaw/Orion`, `origin/main` = `db87998`) and local working-tree risks. Remote `main` is **not clean from an engineering-standards standpoint** and has several concrete blockers — detailed with evidence below.

### 21.1 Branch Governance, Releases and Failing CI (Remote State)

- **GitHub Actions is red across the board**: via GitHub API, the last **10 workflow runs** (including `main` and the only open PR, #1 from fork `ILingLuoY:feat/neoforge-compat`) all have `conclusion = "failure"`. Most recent `main` failure: run ID `51540606424` (job ID `159288356125`). The single workflow is `.github/workflows/shader-check.yml` (shader compile check only); there is **no Java unit-test CI, no Gradle build/package CI, and no native C++ build CI**.
- **`main` has no branch protection**: GitHub API reports `protected = false` with no required status checks, even though `main` CI is failing. Merge commit, squash and rebase merge are all enabled and `delete_branch_on_merge = false`.
- **Zero Releases and zero Git Tags**: despite `mod_version=alpha-0.69`, there are no tags or releases on GitHub, so distributed binaries cannot be traced to a source tag.

### 21.2 Root Cause of Shader CI Failures (Exact Reconciliation)

We ran `ci/check_shaders.py` locally using Vulkan SDK **1.4.309.0** `glslangValidator` on both trees:

- **Remote HEAD clean snapshot**: 175 tracked SPVs in `src/main/resources/shaders` → **133 compile OK + 41 "source file missing" + 1 actual compiler failure = 175**.
  - The 1 compiler failure is `rt_test_sharc_update.rgen.spv` reporting `'WaterTransmissionInfo' : undeclared identifier` inside `rgen_main_body.glsl` (line 2914 on HEAD; line 3054 in local worktree).
- **Local working tree**: 194 top-level `.spv` files → **136 OK + 56 "source missing" + 2 failed `compile_one` entries = 194**.
  - Of those 2 failures, `rt_displaced.rint.spv` **never reached the compiler**: the script returns `"无法从文件名判断 stage"` because extension `.rint` is absent from its `STAGE` dict. So **only 1 real glslang compilation error exists locally as well** (`rt_test_sharc_update`), and the count closes exactly: `136 + 56 + 2 = 194`.
  - **Projected tally on current remote `dd7d832`** (original 175 files unchanged, 5 new tracked SPVs from the dependency commit): **180 shipped SPVs = 134 OK (original 133 + `lod_direct_audit` which compiles under CI flags) + 45 "source missing" (original 41 + 4 binary-only LOD SPVs without source) + 1 `rt_test_sharc_update` macro-table false positive = 180**.
- **Why `rt_test_sharc_update` fails — CI macro table is stale, source itself compiles fine**:
  - `ci/check_shaders.py` passes only `-DSHARC_UPDATE=1` plus base flags (`-DRT_BUILD_PRODUCTION_MODE`, `-DSECTION_VERTEX_32B=1`) for that SPV.
  - `_deploy_stale_spv.py` compiles the same target with **6 macros**: `SHARC_UPDATE=1`, `ORION_K2_TRANSPORT`, `ORION_K2_MATERIAL_INLINE`, `ORION_K2_INDIRECT_STAGE`, `ORION_K2_CONSUMER_MAT_REUSE_ONLY` and `CLOUD_SHADOWS=0` (`-DCLOUD_SHADOWS=0` etc.).
  - Compiling with the full 6 macro flags in glslang SDK 1.4.309 on this machine returns **exit code 0 (success)**. So the CI failure is a **false positive caused by `check_shaders.py` macro flags lagging behind `_deploy_stale_spv.py`**, not broken source code.

### 21.3 Defects in `ci/check_shaders.py` and the GitHub Actions Workflow

1. **`source_for(spv)` variant mapping is incomplete and wrong for `.rcall`**: except for 5 entries in `VARIANTS`, it strips `.spv` and assumes a same-basename source file with **no extension** — so `rt_test_material.spv` looks for `rt_test_material` instead of `rt_test_material.rcall`, and macro-variant SPVs like `rt_test_k1*` or `rt_secondary*` look for non-existent files instead of `rt_test.rchit` etc. This produces the 41 false "source missing" failures on HEAD (56 locally), masking which SPVs are genuinely orphaned (e.g. old `volumetric_clouds*.comp.spv` or `rt_test.rgen.normal.spv`).
2. **`STAGE` dict omits `.rint` (and has no `.rcall` standalone handling)**: `.rint` fails immediately before compilation.
3. **Never checks freshness/consistency between bundled SPVs and compiled output**: despite its name and docstring implying correspondence checking, it only compiles to a temp directory to test "does it compile?" — it **never compares freshly compiled output bytes/hashes** against the committed `.spv` files (its step [3] only prints a non-fatal drift warning comparing on-disk `cpp/shaders` vs shipped copies and skips on a clean CI runner without `cpp/shaders` SPVs). It also references a `tools/audit_spv_freshness.py` script in comments that is **not in the repository**.
4. **Non-recursive `os.listdir` and Windows encoding crash**: uses non-recursive `os.listdir` on shader directories and calls `subprocess.run(..., text=True)` without `errors='replace'`. On a Chinese-locale Windows machine, non-UTF-8 bytes in glslang output triggered a `UnicodeDecodeError` inside Python's `_readerthread` during our local full run (potentially dropping compiler diagnostics).
5. **Workflow toolchain fallback and unpinned supply chain**:
   - In GitHub Actions logs, the "prepare glslang" step fails to find `glslangValidator` after restoring the Vulkan SDK cache (`find` lookup) and **falls back to Ubuntu's system glslang**, logging a warning and skipping the SER `GL_EXT_shader_invocation_reorder` assertion.
   - SDK tar.xz is downloaded with `curl ... | tar` **without SHA256 checksum verification**.
   - GitHub Actions are referenced by mutable tags (`@v4`) rather than pinned commit SHAs.

### 21.4 Repository Bloat, Binary Hygiene and Orphan Files

- **No Git LFS, huge binaries committed directly**:
  - GitHub API reports repository `size` ≈ 365,691 KiB (**~357 MiB**). `.gitattributes` has no LFS filters (and no general `* text=auto` rule — only `gradlew` and `*.bat` EOL settings, causing widespread `LF will be replaced by CRLF` warnings on Windows).
  - 18 DLLs total **~125.8 MB**: `nvngx_dlss.dll` (**56.2 MB**) exceeds GitHub's 50 MB recommended file limit and `nvngx_dlssd.dll` (46.1 MB) is close to it.
  - PNG images ~**98.7 MB**: `rt_end_atlas.png` is **~82.1 MB** (well above the 50 MB warning threshold) and `rt_star_map.png` is ~16.1 MB. Three UDS `.bin` files total ~44 MB.
  - A ~**27.1 MB third-party `DistantHorizons-*.jar`** is tracked **inside `cpp/shaders/`** (used as a `dhCoreJar` fallback via `compileOnly files(...)` in `build.gradle`) — third-party dependencies should live in `libs/` or be declared via Maven coordinates, not inside shader source directories.
  - `cpp/shaders` also holds 194 local `.spv` binaries next to GLSL sources, with two parallel copies (`cpp/shaders` and `src/main/resources/shaders`) kept in sync only by deployment-script hashing.
- **Tracked backups, dotfiles and orphan SPVs**:
  - `src/main/resources/shaders` tracks **12 `.spv.bak_pre_...` backup files**, a dotfile `.rahit.spv`, generic names `comp.spv` / `rahit.spv` / `rchit.spv` / `rgen.spv`, and odd variants like `rt_test.rgen.normal.spv` and `sky_atmosphere.comp.brut.spv`.
  - Important packaging nuance: `processResources`/`jar` and `rtxRuntimeShaderFiles` exclude `.bak_*` files and names starting with `.`, so those **don't enter the JAR**. However, non-dot, non-`.bak` orphans such as `rt_test.rgen.normal.spv` or `rgen.spv` **do pass `rtxRuntimeShaderFiles` and get bundled into the JAR and extracted into players' `gameDir/shaders`** at startup, despite never being loaded.
  - 6 unused Bruneton `precompute_*.comp.spv` files and legacy cloud SPVs (`volumetric_clouds` v1–v4 family) remain tracked.
  - Repo root tracks a **file literally named `'` (a single quote character, empty content)** — `.gitignore` even has a `/'` rule, but the file was committed before/force-added. There are also tracked `.json.bak_pre_freeze_*` files and a duplicate root `src/main/resources/rtx_backend.dll` plus `.dll.bak_*` files (excluded from JAR, present in Git).
  - `docs/` tracks **63 files**, largely internal agent handoff/consultant notes rather than user-facing documentation.

### 21.5 Remote Dependency Completeness & Untracked File Review (Updated with `dd7d832`)

- **15 missing dependency files added and pushed to GitHub in commit `dd7d832`**:
  - The 8 previously untracked shader headers (`solar_radiance_common.glsl`, `sky_cirrus_sheet.glsl`, `lod_factor_probe.glsl`, `fog_sun.glsl`, `lod_far_light.glsl`, `post_lens_flare_common.glsl`, `rgen_orion_lod_compose.glsl`, `sky_overcast.glsl`).
  - Self-contained C++ header `cpp/backend/CloudCityField.h` (referenced by `#include "CloudCityField.h"` in locally uncommitted `OrionInternal.h`).
  - Audit shader source `cpp/shaders/lod_direct_audit.comp` (verified compiling with exit code 0 under CI's `BASE_FLAGS` for both `vulkan1.2` and `vulkan1.4` target envs) plus `lod_direct_audit.comp.spv`.
  - The 4 LOD neural SPVs required by local 7-pipeline `NativeLod.cpp` that were previously untracked (`lod_neural_refill`, `validate`, `validate_ema`, `finalize` `.comp.spv`).
  Git now tracks all 7 neural LOD SPVs. Future commits of the locally modified shader sources or `NativeLod.cpp` will no longer risk missing `#include` headers or LOD SPVs on a clean checkout. HEAD's own committed shader sources do not yet include those 8 headers (those `#include` call-site edits are still uncommitted locally), so this commit causes zero side effects on HEAD's current shader compilation.
- **Correction on the earlier "remote missing 4 LOD SPVs skips neural LOD" claim**: remote HEAD's own committed `NativeLod.cpp` is a **3-pipeline** version whose 3 required SPVs were already tracked. A clean clone of remote `main` therefore never skipped neural LOD due to missing those 4 SPVs (see [§15.4](#en-lod)). Those 4 SPVs remain **binary-only with no `.comp` source**.
- **4 local Java files intentionally kept untracked (not committed alone)**:
  - `src/main/java/com/example/client/config/SkyPreset.java` and `src/client/java/com/example/client/SkyCycle.java`, `SkySettings.java`, `mixin/TextFeatureRendererMixin.java` **remain untracked**.
  - Remote HEAD's committed Java source does **not** reference `SkyPreset` / `SkyCycle` / `SkySettings` (0 matches in comment-stripped `HEAD` Java files), so HEAD Java compiles without them; `TextFeatureRendererMixin` is not referenced by any tracked Mixin config or Java source.
  - Local `SkySettings.java` calls `NativeVulkan.applyCirrusSettings` in non-comment code, and that method **does not exist in HEAD's committed `NativeVulkan.java`** (it is part of local uncommitted `NativeVulkan.java` edits). Committing those Java files alone without the local `NativeVulkan.java` / `RTXSettingsConfig.java` changes **would break Java compilation on a clean checkout of remote `main`**. They should be committed together with their matching local Java source changes later.
- **Effect on current remote CI accounting**: commit `dd7d832` added 5 tracked SPVs. Under `check_shaders.py` rules, the 4 source-less LOD SPVs add 4 "source missing" reports while `lod_direct_audit.comp.spv` has its source and compiles OK — see the updated accounting note in §21.2.

### 21.6 Build Reproducibility, Metadata, Template Residue and Governance Files

- **Gradle / JDK hardcoded paths**: `gradle.properties` hardcodes `org.gradle.java.home=D:/RTX` and `org.gradle.installations.paths=D:/RTX,D:/GTX/jdks/jdk-25.0.4.1` with toolchain auto-detection disabled — Gradle fails to start on machines without those directories. `build.gradle` `options.release = 25` can use `ORION_JDK26` or default `D:/RTX` JDK 26 compiler.
- **Native CMake unbuildable from clone**: missing `cpp/tools/precache/main.cpp`, missing non-submodule `cpp/deps/NRD` (`NRD.lib`) and `cpp/deps/streamline/include` (all gitignored). `cpp/CMakeLists.txt` itself references `tools/aces2/` style external folders not present in Git.
- **Template residue and stale metadata**:
  - `fabric.mod.json` `contact` (`homepage`, `sources`, `issues`) still points to old repository `https://github.com/yani-neko7/Orion` instead of `https://github.com/1231asadwdfaw/Orion`.
  - Package name and `maven_group` remain template defaults `com.example` / `com.example.*`, with main entrypoint `com.example.ExampleMod`.
  - `LICENSE` is MIT with copyright `yani-neko7` — verify copyright attribution after the repository move/ownership change.
  - `CHANGELOG.md` claims to follow `fabric.mod.json` version but its entries stop at `0.43` (current `alpha-0.69`).
  - `THIRD_PARTY_NOTICES.md` mentions `tools/aces2/` and `tools/snow_atlas/` directories which are **not in the Git repository** (`/tools/` is gitignored; only `tools/perf_step0.py` is tracked).
- **Missing collaboration/governance files**: no `CONTRIBUTING.md`, `SECURITY.md`, `CODE_OF_CONDUCT.md`, `CODEOWNERS`, issue/PR templates, `.editorconfig` or `.clang-format`.
- **Positive engineering practices worth keeping**:
  - License and attribution hygiene is comparatively strong: `THIRD_PARTY_NOTICES.md`, `licenses/` (NVIDIA RTX SDK licenses, LGPL/GPL texts) and an unusually honest **`SOURCE_GAPS.md`** that proactively documents unresolved asset provenance/licensing gaps (UDS 3 `.bin` volumes, `cloud_weather_nubis_512.rgba8` derived from `weather.bmp`, `rt_end_atlas.png`, star maps, icons/culling textures). `build.gradle`'s `jar` task packs `LICENSE` (renamed `LICENSE_<project>`), `THIRD_PARTY_NOTICES.md`, `SOURCE_GAPS.md` and `licenses/` into the mod JAR.
  - All classes referenced by the 4 Mixin configs exist (0 missing), and DH / Indigo Mixin configs are guarded by their respective compatibility plugin classes.
  - Precompiled `rtx_backend.dll` and precompiled SPVs mean end users can run `gradlew build` and the mod without a local C++ compiler or Vulkan SDK, and core shader sources compile cleanly under the complete macro sets defined in `_deploy_stale_spv.py`.

<a id="en-layout"></a>

## 22. Repository Layout, License and Trademarks

### 22.1 Directory Overview

```text
Orion/
├─ README.md                          # This bilingual document (TOC, tech & file indexes)
├─ CHANGELOG.md                       # Changelog (stops at 0.43, behind alpha-0.69)
├─ LICENSE                            # MIT license text
├─ THIRD_PARTY_NOTICES.md             # Third-party component notices
├─ SOURCE_GAPS.md                     # Proactive disclosure of asset provenance gaps
├─ licenses/                          # Full third-party license texts (NVIDIA SDK, LGPL, GPL)
├─ build.gradle                       # Gradle / Fabric Loom build script (distZip, exclusions)
├─ gradle.properties                  # MC 26.3 / Loader 0.19.5 / mod_version alpha-0.69 (hardcoded D:/RTX JDK)
├─ gradlew, gradlew.bat               # Gradle Wrapper
├─ _deploy_stale_spv.py               # Production SPV macro-variant compiler + fingerprint deploy
├─ ci/
│  └─ check_shaders.py                # CI shader compile script (known defects in §21.3)
├─ .github/workflows/
│  └─ shader-check.yml                # Only CI workflow (shader-only)
├─ docs/                              # Dev logs, handoff/consultant notes (63 tracked files)
├─ src/
│  ├─ main/
│  │  ├─ java/com/example/            # ExampleMod, ExampleMixin, RTXSettingsConfig, SkyPreset(untracked)
│  │  └─ resources/
│  │     ├─ fabric.mod.json           # Mod descriptor (contact URLs point to old repo)
│  │     ├─ rtx-settings.default.json # Default settings (322 top-level keys)
│  │     ├─ orion.mixins.json, orion.client.mixins.json, orion.dh.mixins.json, orion.indigo.mixins.json
│  │     ├─ natives/windows/          # 18 precompiled DLLs (rtx_backend.dll + Streamline/DLSS)
│  │     └─ shaders/                  # Bundled SPVs and data files (some backups/orphans tracked)
│  └─ client/
│     ├─ java/com/example/client/     # 158 client Java files (GUI, capture, atlas, mixins)
│     ├─ java/com/example/vulkan/     # NativeVulkan.java (JNI loader & bridge)
│     ├─ access/                      # NON-SOURCE-SET stale duplicate files (see §4.1)
│     └─ gui/                         # NON-SOURCE-SET stale RTXSettingsScreen.java
└─ cpp/
   ├─ CMakeLists.txt                  # Native CMake (unbuildable from clean clone; §21.6)
   ├─ backend/                        # C++ Vulkan / hardware RT backend (Frame, Sharc, NativeLod, VolRestir…)
   └─ shaders/                        # GLSL sources (.rgen/.rchit/.rahit/.rmiss/.rcall/.rint/.comp/.glsl, sharc/)
```

### 22.2 License, Third-Party Notices and Trademarks

- **Project license**: see `LICENSE` at repository root (MIT license text, currently with copyright attribution `yani-neko7` — verify attribution per §21.6).
- **Third-party licenses**: see `THIRD_PARTY_NOTICES.md` and `licenses/` for bundled SDK and library terms (including NVIDIA RTX / Streamline / DLSS redistribution terms and LGPL/GPL texts).
- **Unresolved asset provenance**: `SOURCE_GAPS.md` explicitly documents third-party asset sources and authorization gaps (UDS binary volume packs, cloud weather texture, End sky atlas, star map, icons). Review `SOURCE_GAPS.md` and applicable NVIDIA SDK redistribution terms before redistributing packaged binaries.
- NVIDIA, DLSS, RTX, Reflex and Streamline are trademarks of NVIDIA Corporation. Minecraft is a trademark of Mojang Synergies AB. This is an unofficial third-party mod with no official affiliation with Mojang, Microsoft or NVIDIA.
