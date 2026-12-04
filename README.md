# Orion

**Minecraft 实时路径追踪渲染器** · Real-time path-traced renderer for Minecraft

[简体中文](#简体中文) · [English](#english)

| | |
|---|---|
| Mod | Fabric mod（Minecraft 26.3，Java 25 字节码） |
| Native | 自研 Vulkan 光追后端 `rtx_backend.dll`（C++20，Windows x64） |
| Reconstruction | NVIDIA DLSS Ray Reconstruction（默认） |
| Status | beta（当前构建 `beta-0.66`，见 `gradle.properties`） |
| Measured | RTX 4070 Laptop · 2122×1200 · 16 chunks · 220 raw FPS（Frame Generation off） |

---

## 简体中文

### 概览

Orion 用一条自建的实时光线追踪管线替换 Minecraft 的地形与实体绘制：Fabric 模组负责接管客户端渲染、捕获区块/实体/粒子/手部几何，C++ Vulkan 后端负责建加速结构、发射光线、重建与输出画面。

渲染主干是硬件光线追踪：近场地形段（16×16×16）、实体、第一人称手部、粒子与 Voxy 远景各自建 BLAS，汇入同一个 TLAS；水面、体积云/雾、太阳阴影、自动曝光、泛光（出厂强度 0，默认跳过）与显示后处理由 Compute pass 完成；Minecraft 自身的 HUD/GUI 仍由客户端光栅化并叠加在后端输出图之上。

以下两点与「整帧纯光追」的直觉不同，但都是当前代码的实际行为：

- 后端内还保留两条**可选**的光栅远景 LOD 路径（内置 NativeLod 图形管线、DH G-buffer 记录流），出厂配置下均关闭；Distant Horizons 的主路径是把 DH 自己渲染的 color/depth 图喂给 raygen 采样，DH 的网格**不**进入 TLAS。
- 降噪由 DLSS-RR 承担；NRD 4.18 仍被链接进 DLL，但由编译期常量关闭（`kNrdLocalDiEnabled = false`），运行期不生效。

### 技术架构

三层职责边界：

- **Java（Fabric 模组，`src/client/java`）**：不做着色。`VulkanBackendMixin` 为原版 Vulkan 后端补上 RT 管线 / 加速结构 / ray-query 特性；`TerrainTakeover` 与各阶段 mixin 取消原版地形、实体的光栅提交；`SectionCompilerMixin`、`EntityRtCapture`、`ParticleRtCapture` 把段、实体、粒子、手部与破坏覆盖层写成上传批次；`RTXSettingsScreen` 负责设置与持久化。后端交回图像后，HUD/GUI 仍由客户端光栅叠加。
- **C++（`rtx_backend.dll`，`cpp/backend`）**：拥有 Vulkan 设备 / 队列 / 交换链、BLAS/TLAS、描述符、管线缓存与整帧录制（`Frame.cpp:1998 recordFrameCommand`）；只消费 JNI 上传的缓冲区，不依赖 Minecraft 类型；pass 顺序、屏障与 GPU 时间戳都在这一层。
- **着色器（`cpp/shaders`）**：RT 腿（`.rgen/.rchit/.rahit/.rmiss`）与 Compute（`.comp`）承担材质、光照、云、雾、水与后处理的全部数学；C++ 侧加载 SPV，并按编译期宏选择变体。

整帧顺序（`Frame.cpp` 录制序，缩略）：

```
Java：注入 RT 特性 → 取消原版地形光栅 → 捕获段/实体/粒子/手部 → JNI 上传
                              │
C++ recordFrameCommand()      ▼
 ① 段表/角色/LOD 缓冲脏区间同步 (T) · 动态光上传 (T)
 ② VLI 页更新 + Light Grid 建格 (C，4 帧交错)
 ③ 水体仿真 → FFT → 焦散图 (C)
 ④ 云 prepass (C) · 远场太阳阴影 (C)
 ⑤ [可选] DH G-buffer (C，出厂关) · 内置 LOD (G，出厂关)
 ⑥ SHaRC update (RT)
 ⑦ 天空 LUT (C) · 体积 ReSTIR (C) · GI 半分辨率 (C) · 稀疏掩码 / 玻璃准备 (C)
 ⑧ K1 主射线 (RT) → rchit 材质求值 → K1 玻璃腿 (RT)
    K2 SunA / SunB / Loc-NEE / Loc-Glossy / I-trace (RT)
 ⑨ K2-I compose (C) · 玻璃 alpha 混合 (C) · SHaRC resolve (C)
 ⑩ 体积云 raymarch + resolve/composite (C)
 ⑪ RR guide relax (C) → DLSS-RR (Streamline)
 ⑫ 远云带合成 (C) → AE adapt/histogram (C) → Bloom (C，出厂跳过) → 显示后处理 (C)
 ⑬ Blit (T) → Present（FG 门控，出厂关）
Java：MC GUI / HUD 光栅叠加
```

图例：RT = 光线追踪管线，C = Compute，T = Transfer/Blit，G = 图形光栅，SL = Streamline。

### 渲染管线

- **拆分光追腿**：K1 主射线（落点身份 + 运动矢量）与 K1 玻璃腿；K2 拆为太阳 A/B、局部光 NEE、局部光镜面、间接 GI（trace 与 compose 分离）；另有 SHaRC 更新腿。各腿用紧凑像素列表按需派发，SBT 分 5 组（raygen / opaque / miss / alpha / water）。
- **全局光照**：多弹射间接光（出厂配置 8 跳）+ SHaRC 空间哈希间接光辐射缓存（update / query / resolve，默认开启）。SHaRC 是辐射缓存，不是降噪器。
- **重建与超分**：DLSS Ray Reconstruction（默认，支持 RR 档位与自定义超分比例）；DLSS-SR 保留为可选路径。DLSS-G 帧生成经 Streamline present 代理接线，**出厂关闭**（`fgMultiplier = 0`）；Reflex **出厂开启 Boost**。
- **后处理**：自动曝光（对数亮度直方图 + 1×1 适应帧，EV 钳制 −5.5…+3.0）→ 7 档 tonemap（0 Uchimura 宽肩 / 1 AgX / 2 Khronos PBR Neutral / 3 ACES filmic / 4 U2 / 5 Reinhard-Jodie / 6 ACES2，出厂 **6**，65³ 3D LUT 首帧烘焙）→ 分级/饱和/色轮 → gamma 或 PQ → 三角分布去色带抖动 → RCAS 锐化，融合在单条显示后处理 Compute 里。HDR10 (PQ/Rec.2020) 输出需系统 HDR 合成开启，出厂关闭。
- **工程**：单一持久描述符集 + 6 槽描述符环；共享 pipeline cache 异步落盘；14 个 GPU 时间戳边界；按 pass 收紧的精确屏障；`VK_EXT_debug_utils` 标签包裹各 pass。

### 可开功能

出厂默认与开关入口（默认值取自 `src/main/resources/rtx-settings.default.json`，入口取自 `RTXSettingsScreen.java` 的实际页签）：

| 功能 | 出厂默认 | 开关入口 | 依据 |
|---|---|---|---|
| DLSS-RR 重建 / 超分 | 开（`upscalerMode=0`，RR 档位 4） | 性能与超分：档位、自定义超分（0 = 跟随档位） | `Frame.cpp:3250-3252,3329-3335` |
| DLSS-SR 传统超分 | 关（切到 SR 模式才用） | 性能与超分：模式二选一 | `Frame.cpp:3250-3252` |
| 帧生成（DLSS-G） | 关（`fgMultiplier=0`；帧同步 / 刷新上限默认开） | 性能与超分：倍率 / 帧同步 / 刷新上限 | `Frame.cpp:7872` |
| Reflex | 开（Boost，`reflexMode=2`） | 性能与超分：关 / 低延迟 / Boost | `Streamline.cpp:780-804` |
| 色调映射曲线 | ACES2（`postTonemapMode=6`） | 后处理：7 档曲线 | `post_display_common.glsl:264-290` |
| 自动曝光 | 开（补偿 0.0） | 后处理：开关 / 强度 / 补偿 | JSON `autoExposure*` |
| HDR10 输出 | 关（需系统 HDR 合成） | 后处理：HDR | `DisplayHdr.cpp:364-378` |
| 泛光 | 强度 0（直接跳过） | 后处理：泛光强度 | `PostFx.cpp:4351` |
| SHaRC 间接光 | 开（`indirectMode=1`，重启生效） | 性能与超分：间接光模式 | `State.cpp:1241` |
| GI 弹射 | 8（夹 0..8） | 性能与超分：GI 弹射 | JSON `giBounces` |
| 稀疏渲染采样率 | 30% | 性能与超分 | JSON `sparseRatePercent` |
| SER 二级 GI | 开（重启生效） | 性能与超分 → 实验 / 调试 | JSON `serEnabled` |
| 体积云 | 开 | 体积云页 | JSON `cloudEnabled` |
| 高空平面云层 | 开 | 体积云页 | JSON `planeCloudEnabled` |
| 体积雾 | 关 | 雾与天气 | JSON `fogEnabled`；`Clouds.cpp:5040` |
| 地面雾 | 开（随体积雾总开关） | 雾与天气 | `Settings.cpp:990` |
| 水下光柱（UI 名「体积光柱（介质散射）」） | 开（仅入水时记录） | 雾与天气 | `Clouds.cpp:7895-7905` |
| 雨墙 | 开 | 雾与天气（雨页） | JSON `rainWallEnabled` |
| 体积 ReSTIR | 开（`volumetricRestir=1`，GUI 覆盖优先） | 性能与超分 | `VolRestir.cpp:16-39` |
| 水面 FFT 涌浪 | 开 | 水面与材质 | JSON `waterFftEnabled` |
| 交互波 / 雨滴涟漪 | 常开，强度可调（1.5） | 水面与材质 | JSON `waterSimRainRippleScale` |
| 焦散 | 开（强度 1.1） | 水面与材质 | JSON `waterStyleCausticStrength` |
| POM 视差 | 开（深度 0.03，0 = 关闭） | 水面与材质：POM 深度 / 锐度 | `rchit_helpers_pom.glsl:389-395` |
| RT 光泽射线 | 开 | 性能与超分 | JSON `rtGlossyEnabled` |
| 光追第一人称手部 | 开 | 无 UI；`-Dorion.handRt=0` / `ORION_HAND_RT=0` 回退 | `GameRendererMixin.java:193-215` |
| OMM 镂空 | 设备支持时开 | 无 UI；`ORION_DISABLE_OMM=1` 关闭 | `As.cpp:432-437` |
| 内置远景 LOD | 关 | 性能与超分 | JSON `builtinLodEnabled` |
| SSH（SSR / SSPT） | 关（射程 0） | 性能与超分 | JSON `ssrRange` |

没有「第一 / 第三人称」开关：手部只在第一人称有独立 RT 表示（`GameRendererMixin`），第三人称玩家模型走实体批次。

### 自训练微型神经网络

大气栈（体积云、体积雾）里的神经网络全部用 GLSL 在 Compute 着色器内直接推断，权重以打包 FP16 放在设备本地 UBO，无任何 ML 运行时依赖。

| 模块 | 结构 | 参数 / FP16 权重 | 作用 | 训练真值 | 出厂 |
|---|---|---|---|---|---|
| 云 froxel 神经光场 | 24→64→64→7 | 6,212 / 12.1 KB | 每 froxel 一次推断替代逐步太阳阴影 march | 自有 CPU delta-tracking MC（64 跳） | 在用 |
| 云时域 resolve | 16→24→24→4 | 1,108 / 2.2 KB | raymarch 结果的时域 resolve | 合成噪声目标 | 在用 |
| 云超分 (ST-NCSR) | 32→32→32→10 | 2,442 / 4.8 KB | 云层超分辨率 | 程序化噪声 + 解析光照 | 在用 |
| 天气图演化 | 16→32→32→3 | 1,699 / 3.3 KB | 天气图（覆盖率/类型/顶部扰动）演化 | 程序化气象场 | 在用 |
| 雾多重散射 | 16→32→32→4 | 1,732 / 3.4 KB | 雾的多次散射近似 | 自有 MC 平板 slab（12 跳） | 在用 |
| NRC-LOD | 16→24→24→8 | 1,208（FP32 SSBO） | 内置远景 LOD 的神经辐射缓存，GPU 上 train → Adam → infer 在线训练 | 实时 RT GI 帧 | 随内置 LOD 关闭 |

补充说明：

- 推断是纯 GLSL 的展开 `vec4` 寄存器数学，网络路径上没有函数局部数组；不使用 PyTorch / ONNX / TensorRT / CUDA 运行时。`VK_NV_cooperative_vector` 目前**没有**使用（属规划方向）。
- 「在线残差」pass 每帧用少量 2-bounce delta-tracking 射线与**冻结的** MLP 预测做对比，把残差做 EMA 累积到 3D 残差网格；**不做反向传播、不更新网络权重**。
- `CloudNeuralMsWeights.h` 仍随仓库，但运行时没有任何 include / 上传 / 着色器引用，属存档头，不在运行链路上。
- 离线 trainer 位于 `tools/neural_cloud_ms/`（11 个 `train_*.cpp`，独立 CMake 工程，不随模组构建）；头文件注释里记录了 hold-out 指标，但仓库不保存参考数据集与独立评估脚本。

### 高含金量技术

只列真正在默认路径上跑的（每个都能对上代码）：

| 技术 | 做法 | 代码位置 |
|---|---|---|
| Hillaire 2020 天空 | 透射 / 多散射 HIL LUT + 3D 航拍透视 LUT，太阳盘与月亮独立相位 | `sky_hil_transmittance.comp`、`sky_hil_multiscatter.comp`、`sky_aerial_lut.comp`、`Sky.cpp` |
| Light Grid | 32,000 格 × 32 槽的 alias 表（`cellMeta` / `aliasWords` / `slots`），≤32 盏时两次缓冲读；哈希页表 O(1) 邻域查询 | `vpt_light_grid_build.comp:21-22,56-59`；`rt_test.rgen:4055-4059,4164-4189`；`local_light_grid_common.glsl:36-123` |
| 4-state OMM | 草 / 灌木 / 树叶按 26/255 alpha cutoff 分类成不透明/透明微图，替代逐像素 any-hit；树叶拆镂空 + 实体双实例 | `As.cpp:148-192`；`OmmCutoutClassifier.java:26`；`WorldGeometry.cpp:3808-3820` |
| BC7 双 mode 图集 | 不透明块 Mode 1（无损 alpha），含混合 alpha 的高光块 Mode 5（独立 8-bit alpha 端点） | `Textures.cpp:709,1135` |
| FFT 波面 + 坡度焦散 | 512² Phillips 涌浪 + 512² 波动方程交互场；焦散由 1024²/8 mip 坡度图派生 | `water_fft_common.glsl:6,22,24`；`water_sim.comp:134`；`OrionInternal.h:2940-2955` |
| SHaRC | NVIDIA Spatially Hashed Radiance Cache v1.8.3，44 B/元素的哈希辐照度缓存，update / query / resolve 三段 | `Sharc.cpp:11-26` |
| Froxel 体积散射 | 128–384 × 72–216 × 64 froxel、4× 降采样；太阳/月亮 ray-query 可见性 + Light Grid 邻域注入 | `Clouds.cpp:1913-1916`；`fog_froxel_density.comp`、`fog_froxel_light.comp` |
| FP16 微型 MLP | 1.1k–6.2k 参数、2.2–12.4 KB 打包 FP16，展开 `vec4` 推断，权重在设备本地 UBO | `*_Weights.h`；`cloud_neural_mlp_common.glsl` 等 5 个 `*_mlp_common.glsl` |
| Lagarde 镜面遮蔽 | 用 RTAO 结果解析计算镜面遮蔽，替代粗糙度篡改 | `rgen_pbr_eval.glsl:590-591` |
| ACES2 3D Shaper LUT | 65³ RGBA16F LUT 首帧烘焙，运行时只做一次三线性采样 | `PostFx.cpp:474-544,1052`；`aces2_bake_lut.comp` |
| GGX VNDF 采样 | 可见法线分布采样 + 相关 Smith G2，镜面/漫反射弹射共用 | `rgen_main_body.glsl:5873,5953-5966`；`rgen_glossy.glsl:785,860` |
| 紧凑派发 | 每条腿按活跃像素列表派发；mega compact 一次 16×16 填齐 5 个腿槽 | `vpt_k2_mega_compact.comp`；`vpt_k2loc_compact.comp`；`vpt_sharc_compact.comp`；`vpt_sparse_compact.comp` |
| Ray-query 阴影图 | 近场 256²、远场 1024²/384 格、地形高度 512²，全部由 ray query 生成而非光栅 shadow map | `Shadow.cpp:213,986,1273` |
| 拆分 RT 腿 + 材质复用 | K1/K2 分腿，K2 从主命中身份快照重解材质，并裁掉不用的材质代码 | `Settings.cpp:446-514`；`rgen_k2_material_inline.glsl` |
| 云 v5 双速 march | 细/粗步长 2.8×、区间中点采样 + IGN 抖动、3D 历史帧重投影 | `volumetric_clouds_v5.comp:353`；`Clouds.cpp:1907,2139` |

### 世界、材质、水、云、光

- **几何与加速结构**：段尺寸 16³；顶点两种格式（通用 48 B / 紧凑 32 B）；每段一个 BLAS、TLAS 内每 BLAS 一个实例，树叶拆「镂空 + 实体」双实例。镂空草/灌木/树叶用 4-state OMM（alpha cutoff 26/255）替代逐像素 any-hit。静态地形/水/alpha 段启用 BLAS compaction，动态实体/玩家/粒子/手部保留 refit。
- **材质**：diffuse / normal / specular 三张 BC7 图集（不透明块 Mode 1；含混合 alpha 的高光块 Mode 5，独立 8-bit alpha），LabPBR 1.3 的 `_n` / `_s` 通道，POM 32–96 步 + 自阴影，自发光、Smith-GGX 高光与 Lagarde 镜面遮蔽；玻璃有独立蓝噪声缓冲与 compute 混合链。
- **水**：512² FFT Phillips 涌浪 + 512² 波动方程交互场（实体/船脉冲、雨滴涟漪、15 Hz 更新），48×48 群系水色/掩码；焦散为 1024² FFT 坡度派生图（旧的波前面积分 pass 已在编译期移除）；透射按距离 4/3/1 步分档，含假 TIR 保护与水下散射。
- **云**：512² 天气图、256² 云阴影图，v5 双速自适应 march（上限 64/82/104 步）、默认 0.5× 显示分辨率、3D 历史帧重投影，再经神经光场 / resolve / 超分合成。
- **雾与体积光**：froxel 网格 128–384 × 72–216 × 64（4× 降采样），太阳/月亮可见性走 ray-query，局部光从 Light Grid 邻域注入；空气 god-ray 独立 march 已退役，水下光柱保留。
- **光照**：Light Grid 为 40×20×40 格 × 32 槽（格边长 4 方块，覆盖 ±80 水平 / ±40 垂直），VLI 把段内发光体素注入网格；体积 ReSTIR 出厂开启（`volumetricRestir=1`，可在性能页关闭）；太阳阴影全部由 ray-query 计算成图（近场 256²、远场 1024²/384 格、地形高度 512²），不使用传统光栅 shadow map；天空为 Hillaire 2020 四 LUT 模型（Bruneton 预计算已移除），含太阳盘、月亮与星图。
- **实体**：生物、玩家、第一人称手部、粒子、掉落物/展示框/手持物、方块破坏裂纹覆盖层均有对应的光追表示与实例掩码。

### 远场 LOD

- **Distant Horizons**（可选，运行期探测，要求 ≥3.3.0）：主路径采样 DH 自己渲染的 color/depth 图；其网格记录流只服务出厂关闭的 G-buffer pass，不进入 TLAS。
- **Voxy**（可选，反射加载）：远景以保留 Y 带的伪段进入自建 BLAS/TLAS，**被光追**。
- **内置 NativeLod**（出厂关闭）：硬件光栅图形管线（8 B/quad，5 级细节），NRC-LOD 神经缓存挂在这条路上。

### 性能实测

| 项目 | 条件 |
|---|---|
| GPU | NVIDIA RTX 4070 Laptop |
| 分辨率 | 2122 × 1200 |
| 渲染距离 | 16 区块 |
| 帧生成 | 关闭（raw FPS） |
| 原始帧率 | **220 FPS** |

口径：上表只列实测时确认的条件；DLSS-RR 档位、场景与其余画质项未记录，详见实测环境。帧率随场景、天气与设置变化，不作为跨配置承诺。

### 运行要求

- Minecraft **Java 版 26.3**（本体不随模组分发，需自备正版）与 **Fabric Loader ≥ 0.19.5**。
- **Windows x64**：原生后端使用 Win32 Vulkan 表面，仅附带 Windows 原生库，无 Linux/macOS 路径。
- 支持 **Vulkan 光追管线 + 加速结构 + ray-query** 的 GPU，并能跑 DLSS-RR；缺少这些特性或跑不起 DLSS-RR 的 GPU 无法出图（按特性必需判定，代码未做厂商 ID 硬检查）。
- **Java 25+**：模组以 `--release 25` 编译。
- 可选：Distant Horizons ≥3.3.0、Voxy。

### 构建

**Java 端（模组）**

```
gradlew build
```

产出 `build/libs/orion-*.jar` 与 `build/distributions/orion-*.zip`（含 `mods/`、`shaders/` 的发布布局）。`processResources` 会执行 `verifyBundledNatives`（要求 `natives/windows/` 至少含 `rtx_backend.dll`）与 `verifyBundledShaders`（白名单 95 个 `.spv` 必须存在于 `src/main/resources/shaders/`）。`distZip` 在 `run/shaders/` 存在且白名单齐全时优先取它，否则回落到 `src/main/resources/shaders/`，因此全新克隆无需手工部署。

**原生端（`rtx_backend.dll`）**

需要 Vulkan SDK、JDK（JNI 头）、Visual Studio 2022（MSVC x64）、CMake ≥ 3.20：

```
cmake -S cpp -B cpp/build -G "Visual Studio 17 2022" -A x64
cmake --build cpp/build --config Release --target rtx_backend
```

NVIDIA SDK 不随仓库分发（体积与许可原因），`cpp/deps/` 需自行准备，否则 configure 阶段会因 `NRD.lib not found` 直接失败：

| 路径 | 内容 |
|---|---|
| `cpp/deps/streamline/include` | Streamline SDK 头文件 |
| `cpp/deps/NRD/Include` | NRD 4.18 头文件 |
| `cpp/deps/NRD/_Bin/Release/NRD.lib` | NRD 静态库（`NRD_STATIC_LIBRARY=ON`、`NRD_NRI=OFF`、`NRD_SUPPORTS_QUAD_INTRINSICS=OFF`） |
| `cpp/deps/NRD/build/_deps/shadermake-build/Release/ShaderMakeBlob.lib` | 同一次 NRD 构建产物 |

预编译运行时（`rtx_backend.dll`、NVIDIA `nvngx_*` / `sl.*`、`NvLowLatencyVk.dll`，以及 Rust 组件 `orion_farfield.dll`）已入库在 `src/main/resources/natives/windows/`，只构建模组即可运行。`orion_precache` 目标使用入库的 `cpp/tools/precache/main.cpp`，始终参与构建；旧的 `cloudpreview` / `aces2gputest` / `cloudviewer` 目标在源码缺失时自动跳过。Rust 远场组件源码在 `rust/orion-farfield/`。

### 运行与调试

```
gradlew runClient
```

- 设置界面为 1 个枢纽页 + 11 个内容页（升频、性能、天空、云、雾、雨、水、材质、后处理、天体、剔除；页号 9 空缺），持久化到 `config/rtx-settings.json`；出厂默认值在 `src/main/resources/rtx-settings.default.json`（286 个键）。
- 后端有 **170+ 个** `ORION_*` 环境变量控制预算、诊断与 A/B 回退，常用项登记在 [`docs/env-switches.md`](docs/env-switches.md)（约 66 个）。
- 主线程渲染超过 25 ms 时会打印分段 `[RENDER SPIKE]`（`preRL` / `rlPreLv` / `lv(cap)` / `rlPostLv` / `postRL_gui` + 上传与 GC）。
- 设计取舍与实测记录在 [`docs/decisions/`](docs/decisions)；开发交接与性能报告在 [`docs/handoff/`](docs/handoff) 与 [`docs/benchmarking.md`](docs/benchmarking.md)。
- CI（`.github/workflows/shader-check.yml`，Ubuntu + Vulkan SDK 1.4.309.0）只做着色器源码与 SPV 的一致性校验，不构建 JAR、不编译原生 DLL。

### 目录结构

```
cpp/backend/        C++ 后端（帧图、加速结构、几何、水、云、光、后处理、Streamline…）
cpp/shaders/        GLSL 源码与预编译 SPV
src/client/java/    Fabric 客户端接入（mixin、区块/实体捕获、设置 UI、LOD、帧预算）
src/main/java/      模组入口与配置
src/main/resources/ fabric.mod.json、natives/windows、预编译 shaders、出厂设置
tools/neural_cloud_ms/  离线神经网络 trainer（独立 CMake 工程）
rust/orion-farfield/    远场 Rust cdylib
docs/               环境变量、决策记录、交接与基准文档
ci/                 着色器一致性校验脚本
```

> 说明：模组 ID 为 `orion`，Java 包名仍是模板命名空间 `com.example`，尚未迁移。

### 许可证

Orion 自有代码与资产采用 **MIT License**，见 [LICENSE](LICENSE)。

随包分发的第三方组件保留各自许可，全文在 [`licenses/`](licenses)，摘要见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)：NVIDIA RTX SDK 二进制（DLSS / DLSS-RR / DLSS-G / DeepDVC / Reflex / Streamline）、NRD 与 OMM（构建期自备）、Distant Horizons（LGPL-3.0，可选、不打包）、Dear ImGui（MIT）、SHaRC（NVIDIA）、tyndall-clouds（MIT）、psrdnoise2（MIT）、Lorc 雪花图标（CC BY 3.0）、ACES 2.0 CTL 数值表（Apache-2.0）、行星与天空贴图（Solar System Scope，CC BY 4.0）。

### 商标与免责声明

DLSS、Reflex、RTX 与 NVIDIA 是 NVIDIA Corporation 的商标；Minecraft 是 Mojang Studios 的商标。本项目与 NVIDIA、Mojang、Microsoft 及 Fabric 项目**无隶属、背书或赞助关系**。

---

## English

### Overview

Orion replaces Minecraft's terrain and entity drawing with its own real-time ray-tracing pipeline: a Fabric mod takes over client rendering and captures chunk, entity, particle and hand geometry, while a C++ Vulkan backend (`rtx_backend.dll`) builds acceleration structures, traces rays, reconstructs and presents the image.

The backbone is hardware ray tracing: near-field world sections (16×16×16), entities, first-person hands, particles and Voxy far-field chunks each get their own BLAS and meet in a single TLAS. Water, volumetric clouds and fog, sun shadows, auto-exposure, bloom (zero strength in the shipped profile, so skipped) and display post-processing are compute passes; Minecraft's own HUD/GUI is still rasterized by the client and composited over the backend's output image.

Two details differ from a naive "everything is ray traced" reading, and both reflect what the code actually does:

- Two **optional** raster far-field LOD paths still exist inside the backend (the built-in NativeLod graphics pipeline and the Distant Horizons G-buffer record pass); both ship disabled. On its main path DH contributes its own rendered color/depth textures sampled by the raygen — its meshes never enter the TLAS.
- Denoising is done by DLSS Ray Reconstruction. NRD 4.18 is still linked into the DLL but compile-time disabled (`kNrdLocalDiEnabled = false`) and never runs.

### Architecture

Three layers with hard boundaries:

- **Java (Fabric mod, `src/client/java`)** — no shading. `VulkanBackendMixin` adds RT pipeline / acceleration-structure / ray-query features to the vanilla Vulkan backend; `TerrainTakeover` and the phase mixins cancel the vanilla terrain and entity raster submission; `SectionCompilerMixin`, `EntityRtCapture` and `ParticleRtCapture` turn sections, entities, particles, hands and break overlays into upload batches; `RTXSettingsScreen` owns settings and persistence. After the backend hands the image back, HUD/GUI are still rasterized by the client on top.
- **C++ (`rtx_backend.dll`, `cpp/backend`)** — owns the Vulkan device, queues and swapchain, BLAS/TLAS, descriptors, pipeline cache and whole-frame recording (`Frame.cpp:1998 recordFrameCommand`); it consumes only JNI-uploaded buffers and never touches Minecraft types. Pass order, barriers and GPU timestamps live here.
- **Shaders (`cpp/shaders`)** — RT legs (`.rgen/.rchit/.rahit/.rmiss`) and compute (`.comp`) hold all material, lighting, cloud, fog, water and post math; the C++ side loads SPIR-V and picks compile-time variants.

Frame order (recording order in `Frame.cpp`, abridged):

```
Java: inject RT features → skip vanilla terrain raster → capture sections/entities/particles/hands → JNI upload
                              │
C++ recordFrameCommand()      ▼
 1 section table/role/LOD dirty-range sync (T) · dynamic-light upload (T)
 2 VLI page update + Light Grid build (C, 4-frame slices)
 3 water simulation → FFT → caustic map (C)
 4 cloud prepass (C) · far sun shadow (C)
 5 [optional] DH G-buffer (C, off) · built-in LOD (G, off)
 6 SHaRC update (RT)
 7 sky LUTs (C) · volumetric ReSTIR (C) · half-res GI (C) · sparse mask / glass prep (C)
 8 K1 primary (RT) → rchit material evaluation → K1 glass leg (RT)
   K2 SunA / SunB / Loc-NEE / Loc-Glossy / I-trace (RT)
 9 K2-I compose (C) · glass alpha blend (C) · SHaRC resolve (C)
10 volumetric cloud raymarch + resolve/composite (C)
11 RR guide relax (C) → DLSS-RR (Streamline)
12 far cloud-band composite (C) → AE adapt/histogram (C) → bloom (C, skipped by default) → display post (C)
13 blit (T) → present (FG-gated, off)
Java: MC GUI / HUD raster pass
```

Legend: RT = ray-tracing pipeline, C = compute, T = transfer/blit, G = graphics raster, SL = Streamline.

### Rendering pipeline

- **Split RT legs**: K1 primary (hit identity + motion vectors) and K1 glass; K2 is split into Sun A/B, local-light NEE, local-light glossy and indirect GI (trace and compose separated); plus a SHaRC update leg. Legs are dispatched over compact pixel lists; the SBT has five groups (raygen / opaque / miss / alpha / water).
- **Global illumination**: multi-bounce indirect lighting (8 bounces in the shipped config) plus the SHaRC spatially hashed radiance cache (update / query / resolve, on by default). SHaRC is a radiance cache, not a denoiser.
- **Reconstruction and upscaling**: DLSS Ray Reconstruction by default, with RR presets and a custom resolution percentage; DLSS-SR remains available. DLSS Frame Generation is wired through the Streamline present proxy but **ships off** (`fgMultiplier = 0`); Reflex **ships on in Boost mode**.
- **Post-processing**: auto-exposure (log-luminance histogram + 1×1 adaptation frame, EV clamped to −5.5…+3.0) → one of seven tonemap curves (0 Uchimura wide-shoulder / 1 AgX / 2 Khronos PBR Neutral / 3 ACES filmic / 4 U2 / 5 Reinhard-Jodie / 6 ACES2, default **6**, baked into a 65³ 3D LUT on the first frame) → grading, saturation, color wheel → gamma or PQ → triangular dither → RCAS, fused into a single display compute pass. HDR10 (PQ/Rec.2020) output requires OS HDR composition and is off by default.
- **Engineering**: one persistent descriptor set plus a 6-slot descriptor ring; async shared pipeline-cache persistence; 14 GPU timestamp boundaries; per-pass tightened barriers; `VK_EXT_debug_utils` labels around passes.

### What you can toggle

Defaults come from `src/main/resources/rtx-settings.default.json`; entry points are the actual pages of `RTXSettingsScreen.java`:

| Feature | Default | Entry point | Evidence |
|---|---|---|---|
| DLSS-RR reconstruction | on (`upscalerMode=0`, RR preset 4) | Performance & upscaling: preset, custom ratio (0 = follow preset) | `Frame.cpp:3250-3252,3329-3335` |
| DLSS-SR upscaling | off (only when SR mode selected) | Performance & upscaling: mode | `Frame.cpp:3250-3252` |
| Frame Generation (DLSS-G) | off (`fgMultiplier=0`); frame sync / refresh cap on | Performance & upscaling: multiplier / frame sync / refresh cap | `Frame.cpp:7872` |
| Reflex | on, Boost (`reflexMode=2`) | Performance & upscaling: off / low latency / Boost | `Streamline.cpp:780-804` |
| Tonemap curve | ACES2 (`postTonemapMode=6`) | Post: seven curves | `post_display_common.glsl:264-290` |
| Auto-exposure | on (compensation 0.0) | Post: toggle / strength / compensation | JSON `autoExposure*` |
| HDR10 output | off (needs OS HDR composition) | Post: HDR | `DisplayHdr.cpp:364-378` |
| Bloom | strength 0 (skipped) | Post: bloom strength | `PostFx.cpp:4351` |
| SHaRC indirect lighting | on (`indirectMode=1`, restart) | Performance & upscaling: indirect mode | `State.cpp:1241` |
| GI bounces | 8 (clamped 0..8) | Performance & upscaling | JSON `giBounces` |
| Sparse render rate | 30% | Performance & upscaling | JSON `sparseRatePercent` |
| SER secondary GI | on (restart) | Performance & upscaling → Experimental / debug | JSON `serEnabled` |
| Volumetric clouds | on | Clouds page | JSON `cloudEnabled` |
| High-altitude cloud deck | on | Clouds page | JSON `planeCloudEnabled` |
| Volumetric fog | **off** | Fog & weather | JSON `fogEnabled`; `Clouds.cpp:5040` |
| Ground mist | on (follows the fog master switch) | Fog & weather | `Settings.cpp:990` |
| Underwater god rays (UI: "volumetric light shafts") | on (recorded only while submerged) | Fog & weather | `Clouds.cpp:7895-7905` |
| Rain wall | on | Fog & weather (rain page) | JSON `rainWallEnabled` |
| Volumetric ReSTIR | on (`volumetricRestir=1`, GUI override wins) | Performance & upscaling | `VolRestir.cpp:16-39` |
| Water FFT swell | on | Water & materials | JSON `waterFftEnabled` |
| Interaction waves / rain ripples | always on, strength 1.5 | Water & materials | JSON `waterSimRainRippleScale` |
| Caustics | on (strength 1.1) | Water & materials | JSON `waterStyleCausticStrength` |
| POM | on (depth 0.03, 0 = off) | Water & materials: POM depth / sharpness | `rchit_helpers_pom.glsl:389-395` |
| RT glossy rays | on | Performance & upscaling | JSON `rtGlossyEnabled` |
| Ray-traced first-person hands | on | no UI; `-Dorion.handRt=0` / `ORION_HAND_RT=0` reverts | `GameRendererMixin.java:193-215` |
| OMM cutout | on when the device supports it | no UI; `ORION_DISABLE_OMM=1` disables | `As.cpp:432-437` |
| Built-in far-field LOD | off | Performance & upscaling | JSON `builtinLodEnabled` |
| SSH (SSR / SSPT) | off (range 0) | Performance & upscaling | JSON `ssrRange` |

There is no first/third-person switch: hands have a dedicated RT representation only in first person (`GameRendererMixin`); third-person player models go through the entity batch.

### Self-trained micro-networks

Every network in the atmosphere stack runs inside compute shaders as plain GLSL: packed FP16 weights in device-local UBOs, fully unrolled `vec4` register math, and no ML runtime.

| Module | Shape | Params / FP16 weights | Role | Training target | Ships |
|---|---|---|---|---|---|
| Cloud froxel neural light field | 24→64→64→7 | 6,212 / 12.1 KB | one inference per froxel replaces per-step sun-shadow marching | own CPU delta-tracking MC (64 bounces) | active |
| Cloud temporal resolve | 16→24→24→4 | 1,108 / 2.2 KB | temporal resolve of raymarch output | synthetic noise targets | active |
| Cloud super-resolution (ST-NCSR) | 32→32→32→10 | 2,442 / 4.8 KB | cloud upscaling | procedural noise + analytic lighting | active |
| Weather-map evolution | 16→32→32→3 | 1,699 / 3.3 KB | evolves coverage / type / top perturbation | procedural weather field | active |
| Fog multiple scattering | 16→32→32→4 | 1,732 / 3.4 KB | multiple-scattering approximation for fog | own MC slab (12 bounces) | active |
| NRC-LOD | 16→24→24→8 | 1,208 (FP32 SSBO) | neural radiance cache for the built-in far-field LOD, trained on-GPU (train → Adam → infer) | live RT GI frames | gated with built-in LOD |

Notes:

- Inference uses no function-local arrays, and nothing in the backend or shaders references PyTorch, ONNX, TensorRT, the CUDA runtime, or `VK_NV_cooperative_vector` (the latter is a planned direction only).
- The "online residual" pass casts a few 2-bounce delta-tracking rays per frame, compares them against the **frozen** MLP, and accumulates the difference into 3D residual grids by EMA. It performs **no backpropagation** and updates no weights.
- `CloudNeuralMsWeights.h` is still in the tree but has no include, upload or shader reference — it is an archived header, not part of the runtime.
- Offline trainers live in `tools/neural_cloud_ms/` (11 `train_*.cpp` files, a standalone CMake project that is not built with the mod). Hold-out metrics are recorded in the weight headers, but the repository ships no reference datasets or standalone evaluation script.

### Notable techniques

Only what actually runs on the default path — every row maps to code:

| Technique | Approach | Where |
|---|---|---|
| Hillaire 2020 sky | transmission / multiple-scattering HIL LUTs plus a 3D aerial-perspective LUT; separate sun-disk and moon phase | `sky_hil_transmittance.comp`, `sky_hil_multiscatter.comp`, `sky_aerial_lut.comp`, `Sky.cpp` |
| Light Grid | 32,000 cells × 32 slots alias table (`cellMeta` / `aliasWords` / `slots`); two buffer reads for ≤32 lights; O(1) hashed neighbour lookup | `vpt_light_grid_build.comp:21-22,56-59`; `rt_test.rgen:4055-4059,4164-4189`; `local_light_grid_common.glsl:36-123` |
| 4-state OMM | grass / bushes / leaves classified at a 26/255 alpha cutoff into opaque/transparent micromaps instead of per-pixel any-hit; leaves get cutout + solid dual instances | `As.cpp:148-192`; `OmmCutoutClassifier.java:26`; `WorldGeometry.cpp:3808-3820` |
| BC7 dual-mode atlases | opaque blocks in Mode 1 (lossless alpha), mixed-alpha specular blocks in Mode 5 (independent 8-bit alpha endpoint) | `Textures.cpp:709,1135` |
| FFT swell + slope caustics | 512² Phillips swell plus a 512² wave-equation interaction field; caustics derived from a 1024²/8-mip slope map | `water_fft_common.glsl:6,22,24`; `water_sim.comp:134`; `OrionInternal.h:2940-2955` |
| SHaRC | NVIDIA Spatially Hashed Radiance Cache v1.8.3, 44 B/element, update / query / resolve | `Sharc.cpp:11-26` |
| Froxel volumetric scattering | 128–384 × 72–216 × 64 froxels at 4× downscale; ray-query sun/moon visibility plus Light Grid neighbour injection | `Clouds.cpp:1913-1916`; `fog_froxel_density.comp`, `fog_froxel_light.comp` |
| FP16 micro-MLPs | 1.1k–6.2k params, 2.2–12.4 KB packed FP16, fully unrolled `vec4` inference from a device-local UBO | `*_Weights.h`; the five `*_mlp_common.glsl` files |
| Lagarde specular occlusion | analytic specular occlusion from RTAO instead of roughness fudging | `rgen_pbr_eval.glsl:590-591` |
| ACES2 3D shaper LUT | 65³ RGBA16F LUT baked on the first frame; one trilinear fetch at runtime | `PostFx.cpp:474-544,1052`; `aces2_bake_lut.comp` |
| GGX VNDF sampling | visible-normal-distribution sampling with correlated Smith G2, shared by specular and diffuse bounces | `rgen_main_body.glsl:5873,5953-5966`; `rgen_glossy.glsl:785,860` |
| Compact dispatch | each leg dispatches over an active-pixel list; mega compact fills five leg slots from one 16×16 pass | `vpt_k2_mega_compact.comp`; `vpt_k2loc_compact.comp`; `vpt_sharc_compact.comp`; `vpt_sparse_compact.comp` |
| Ray-query shadow maps | 256² near, 1024² far over 384 blocks, 512² terrain height — generated by ray query, not a raster shadow map | `Shadow.cpp:213,986,1273` |
| Split RT legs + material reuse | K1/K2 split; K2 re-resolves materials from the primary hit identity snapshot and compiles out unused material code | `Settings.cpp:446-514`; `rgen_k2_material_inline.glsl` |
| Cloud v5 dual-speed march | fine/coarse steps at 2.8×, midpoint interval sampling with IGN jitter, 3D history reprojection | `volumetric_clouds_v5.comp:353`; `Clouds.cpp:1907,2139` |

### World, materials, water, clouds, light

- **Geometry and acceleration structures**: 16³ sections; vertices are either generic 48 B or packed 32 B; one BLAS per section with one TLAS instance each, and leaves are split into cutout + solid instances. Cutout grass, bushes and leaves use 4-state OMMs (26/255 alpha cutoff) instead of per-pixel any-hit. Static terrain/water/alpha sections allow BLAS compaction; dynamic entity, player, particle and hand BLASes keep refit.
- **Materials**: three BC7 atlases (diffuse / normal / specular; opaque blocks in Mode 1, mixed-alpha specular blocks in Mode 5 with an independent 8-bit alpha endpoint), LabPBR 1.3 `_n`/`_s` channels, POM at 32–96 steps with self-shadowing, emissive, Smith-GGX specular and Lagarde specular occlusion; glass has its own blue-noise buffer and compute blend chain.
- **Water**: a 512² FFT Phillips swell plus a 512² wave-equation interaction field (entity/boat impulses, rain ripples, 15 Hz), with a 48×48 biome water-color/mask texture; caustics are a 1024² FFT-slope-derived map (the legacy wavefront caustic pass is compiled out); transmission steps are distance-tiered 4/3/1 with false-TIR protection and underwater scattering.
- **Clouds**: a 512² weather map and 256² cloud shadow map; v5 dual-speed adaptive marching (up to 64/82/104 steps) at 0.5× display resolution with 3D history reprojection, then neural light-field / resolve / super-resolution.
- **Fog and volumetric light**: froxel grid 128–384 × 72–216 × 64 (4× downscaled), sun/moon visibility by ray query, local lights injected from the Light Grid; the standalone air god-ray march is retired, while underwater shafts remain.
- **Lighting**: the Light Grid holds 40×20×40 cells × 32 slots (4-block cells, ±80 horizontal / ±40 vertical) and VLI voxelizes section emitters into it; Volumetric ReSTIR ships **on** (`volumetricRestir=1`, switchable from the performance page); sun shadows are fully ray-query computed maps (256² near, 1024² far over a 384-block extent, 512² terrain height) rather than raster shadow maps; the sky uses the Hillaire 2020 four-LUT model (the Bruneton precomputed LUT was removed) with sun disk, moon and stars.
- **Entities**: mobs, players, first-person hands, particles, dropped items/item frames/held items and block-break overlays all have ray-traced representations with their own instance masks.

### Far-field LOD

- **Distant Horizons** (optional, detected at runtime, ≥3.3.0): the main path samples DH's own rendered color/depth textures; its mesh record stream only feeds the disabled G-buffer pass and never enters the TLAS.
- **Voxy** (optional, loaded reflectively): far chunks enter our own BLAS/TLAS as pseudo-sections in a reserved Y band and **are ray traced**.
- **Built-in NativeLod** (off by default): a hardware raster graphics pipeline (8 B per quad, 5 LOD levels); the NRC-LOD cache attaches to this path.

### Measured performance

| Item | Condition |
|---|---|
| GPU | NVIDIA RTX 4070 Laptop |
| Resolution | 2122 × 1200 |
| Render distance | 16 chunks |
| Frame Generation | off (raw FPS) |
| Raw frame rate | **220 FPS** |

Scope: the table lists only the conditions confirmed at measurement time; the DLSS-RR preset, scene and remaining quality settings were not recorded — see the measurement environment. Frame rate varies with scene, weather and settings and is not a promise across configurations.

### Requirements

- **Minecraft Java Edition 26.3** (not bundled — you must own it) and **Fabric Loader ≥ 0.19.5**.
- **Windows x64**: the native backend uses the Win32 Vulkan surface and only Windows natives ship; there is no Linux/macOS path.
- a GPU with **Vulkan ray-tracing pipelines, acceleration structures and ray query** that can also run DLSS-RR; a GPU missing those features or unable to run DLSS-RR cannot present a frame. This is enforced by required features rather than a vendor-ID check.
- **Java 25+**: the mod compiles with `--release 25`.
- Optional: Distant Horizons ≥ 3.3.0, Voxy.

### Building

**Java side (the mod)**

```
gradlew build
```

Produces `build/libs/orion-*.jar` and `build/distributions/orion-*.zip` (the release layout with `mods/` and `shaders/`). `processResources` runs `verifyBundledNatives` (requires `rtx_backend.dll` under `natives/windows/`) and `verifyBundledShaders` (95 whitelisted `.spv` files must exist in `src/main/resources/shaders/`). `distZip` prefers `run/shaders/` when it is complete and otherwise falls back to `src/main/resources/shaders/`, so a fresh clone needs no manual setup.

**Native side (`rtx_backend.dll`)**

Requires the Vulkan SDK, a JDK (JNI headers), Visual Studio 2022 (MSVC x64) and CMake ≥ 3.20:

```
cmake -S cpp -B cpp/build -G "Visual Studio 17 2022" -A x64
cmake --build cpp/build --config Release --target rtx_backend
```

The NVIDIA SDKs are not redistributed here (size and license terms), so `cpp/deps/` must be populated or configure fails with `NRD.lib not found`:

| Path | What |
|---|---|
| `cpp/deps/streamline/include` | Streamline SDK headers |
| `cpp/deps/NRD/Include` | NRD 4.18 headers |
| `cpp/deps/NRD/_Bin/Release/NRD.lib` | NRD static library (`NRD_STATIC_LIBRARY=ON`, `NRD_NRI=OFF`, `NRD_SUPPORTS_QUAD_INTRINSICS=OFF`) |
| `cpp/deps/NRD/build/_deps/shadermake-build/Release/ShaderMakeBlob.lib` | produced by the same NRD build |

The prebuilt runtime — `rtx_backend.dll`, the NVIDIA `nvngx_*` / `sl.*` DLLs, `NvLowLatencyVk.dll` and the Rust `orion_farfield.dll` — is checked in under `src/main/resources/natives/windows/`, so building the mod alone is enough to run it. `orion_precache` builds from the in-tree `cpp/tools/precache/main.cpp`; the older `cloudpreview` / `aces2gputest` / `cloudviewer` targets are skipped when their sources are absent. The Rust far-field component lives in `rust/orion-farfield/`.

### Running and debugging

```
gradlew runClient
```

- Settings are one hub page plus eleven content pages (upscaler, performance, sky, clouds, fog, rain, water, materials, post, celestial, culling; page index 9 is unused), persisted to `config/rtx-settings.json`; shipped defaults live in `src/main/resources/rtx-settings.default.json` (286 keys).
- More than **170** `ORION_*` environment variables gate budgets, diagnostics and A/B rollbacks; the common ones are documented in [`docs/env-switches.md`](docs/env-switches.md) (about 66).
- Render-thread frames over 25 ms print a segmented `[RENDER SPIKE]` line (`preRL` / `rlPreLv` / `lv(cap)` / `rlPostLv` / `postRL_gui` plus upload and GC).
- Design decisions are recorded in [`docs/decisions/`](docs/decisions); handoffs and performance reports in [`docs/handoff/`](docs/handoff) and [`docs/benchmarking.md`](docs/benchmarking.md).
- CI (`.github/workflows/shader-check.yml`, Ubuntu with Vulkan SDK 1.4.309.0) only validates shader source ↔ SPIR-V parity; it builds neither the JAR nor the native DLL.

### Repository layout

```
cpp/backend/        C++ backend (frame graph, acceleration structures, geometry, water, clouds, lights, post, Streamline…)
cpp/shaders/        GLSL sources and precompiled SPIR-V
src/client/java/    Fabric client integration (mixins, chunk/entity capture, settings UI, LOD, frame budget)
src/main/java/      mod entry points and configuration
src/main/resources/ fabric.mod.json, Windows natives, precompiled shaders, default settings
tools/neural_cloud_ms/  offline neural-network trainers (standalone CMake project)
rust/orion-farfield/    far-field Rust cdylib
docs/               env switches, decision records, handoffs, benchmarking
ci/                 shader parity check script
```

> The mod id is `orion`; the Java packages still use the template namespace `com.example`.

### License

Orion's own code and assets are released under the **MIT License** — see [LICENSE](LICENSE).

Redistributed third-party components keep their own licenses; full texts are in [`licenses/`](licenses), summarized in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md): NVIDIA RTX SDK binaries (DLSS / DLSS-RR / DLSS-G / DeepDVC / Reflex / Streamline), NRD and OMM (supplied at build time), Distant Horizons (LGPL-3.0, optional and not packaged), Dear ImGui (MIT), SHaRC (NVIDIA), tyndall-clouds (MIT), psrdnoise2 (MIT), Lorc snowflake icons (CC BY 3.0), the ACES 2.0 CTL numeric tables (Apache-2.0), and Solar System Scope planet/sky textures (CC BY 4.0).

### Trademarks and disclaimer

DLSS, Reflex, RTX and NVIDIA are trademarks of NVIDIA Corporation. Minecraft is a trademark of Mojang Studios. This project is **not affiliated with, endorsed by, or sponsored by** NVIDIA, Mojang, Microsoft or the Fabric project.
