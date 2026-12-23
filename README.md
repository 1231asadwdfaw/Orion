# Orion

**Minecraft 实时路径追踪渲染器** · Real-time path-traced renderer for Minecraft

[简体中文](#简体中文) · [English](#english)

| | |
|---|---|
| Mod | Fabric mod（Minecraft 26.3，Java 25 字节码） |
| Native | 自研 Vulkan 光追后端 `rtx_backend.dll`（C++20，Windows x64） |
| Reconstruction | NVIDIA DLSS Ray Reconstruction（默认）· NRD Reblur / 关闭降噪可选 |
| Shaders | 177 个预编译 SPIR-V + 3 个 UDS 云数据 `.bin` + 4 张噪声表（构建期校验 184 项资源） |
| Status | alpha（当前构建 `alpha-0.69`，见 `gradle.properties`） |
| Measured | RTX 4070 Laptop · 2122×1200 · 16 chunks · 220 raw FPS（Frame Generation off） |

---

## 简体中文

### 概览

Orion 用一条自建的实时光线追踪管线替换 Minecraft 的地形与实体绘制：Fabric 模组负责接管客户端渲染、捕获区块/实体/粒子/手部几何，C++ Vulkan 后端负责建加速结构、发射光线、重建与输出画面。

渲染主干是硬件光线追踪：近场地形段（16×16×16）、实体、第一人称手部、粒子与 Voxy 远景各自建 BLAS，汇入同一个 TLAS；水面、体积云/雾、太阳阴影、自动曝光、泛光、镜头效果与显示后处理由 Compute pass 完成；Minecraft 自身的 HUD/GUI 仍由客户端光栅化并叠加在后端输出图之上。

2026-12 的近几批工作把管线扩展到：半透明介质焦散（标准档解析立方体光路 + 硬核档神经 SMS 光子 splat / 解析）、玻璃光学合成（精确导体 Fresnel、清漆水膜、SSS 色散、玻璃体积散射）、纯镜面 PSR（虚像深度/运动矢量反馈给 DLSS-RR）、与 UE5 UDS 对齐的动态天空/体积云、末地行星天空（JPL 星历 + 8K 天王星程序化图集）、单波心定向尾流、地面雨雾场、熔岩流场、雨檐滴水与史莱姆半透明外壳，以及 11 个纯 GLSL 自训练微型神经网络（云/卷云/雾/天空/自动曝光/水面焦散/水体散射 + NRC-LOD）。

以下两点与「整帧纯光追」的直觉不同，但都是当前代码的实际行为：

- 后端内还保留两条**可选**的光栅远景 LOD 路径（内置 NativeLod 图形管线、DH G-buffer 记录流）：出厂默认 `builtinLodEnabled=true`（256 区块、质量 4、神经模式 3，NRC-LOD 挂在这条路上），DH 的 G-buffer 记录流仍关闭；Distant Horizons 的主路径是把 DH 自己渲染的 color/depth 图喂给 raygen 采样，DH 的网格**不**进入 TLAS。
- 降噪默认由 DLSS-RR 承担；NRD 4.18 全屏 Reblur 已接入并可运行期切换（降噪器档：DLSS RR / NRD / 关闭），关闭档直接输出 1-spp 原始 RT 再走同一套后处理。

### 技术架构

三层职责边界：

- **Java（Fabric 模组，`src/client/java`）**：不做着色。`VulkanBackendMixin` 为原版 Vulkan 后端补上 RT 管线 / 加速结构 / ray-query 特性；`TerrainTakeover` 与各阶段 mixin 取消原版地形、实体的光栅提交；`SectionCompilerMixin`、`EntityRtCapture`、`ParticleRtCapture` 把段、实体（含史莱姆半透明外壳）、粒子、手部、雨檐滴水/水线与破坏覆盖层写成上传批次；`WaterEntityWakes` 采集实体/船的水面接触，`ModLampShapes` 按烘培模型识别模组灯具发光包围盒，`OrionLodManager` / `OrionVoxelLodMesher` / `OrionLodBrickBuilder` 负责远景 LOD；`RTXSettingsScreen` 负责设置与持久化。后端交回图像后，HUD/GUI 仍由客户端光栅叠加。
- **C++（`rtx_backend.dll`，`cpp/backend`）**：拥有 Vulkan 设备 / 队列 / 交换链、BLAS/TLAS、描述符、管线缓存与整帧录制（`Frame.cpp` `recordFrameCommand`）；只消费 JNI 上传的缓冲区，不依赖 Minecraft 类型；pass 顺序、屏障与 GPU 时间戳都在这一层。12 月新增 `LavaFlow.cpp`、`EndBelt.h`（末地行星星历）、玻璃焦散/光学资源、地面雨雾场与镜头效果 pass。
- **着色器（`cpp/shaders`）**：RT 腿（`.rgen/.rchit/.rahit/.rmiss`）与 Compute（`.comp`）承担材质、光照、云、雾、水、半透明焦散、天气与后处理的全部数学；C++ 侧加载 SPV，并按编译期宏选择变体。RT 与核心 Compute 着色器遵守**零函数局部数组**红线（`spirv-dis` 审计 `fnArr=0`）。

整帧顺序（`Frame.cpp` 录制序，缩略）：

```
Java：注入 RT 特性 → 取消原版地形光栅 → 捕获段/实体/粒子/手部/雨檐 → JNI 上传
                              │
C++ recordFrameCommand()      ▼
 ① 段表/角色/LOD 缓冲脏区间同步 (T) · 动态光上传 (T)
 ② VLI 页更新 + Light Grid 建格 (C，4 帧交错 / 双缓冲原子交换)
 ③ 水体仿真（浅水场 + 尾流 + 雨滴涟漪）→ FFT → 焦散图 · 水体体积 LUT (C)
 ④ 云 prepass (C) · 远场太阳阴影 (C)
 ⑤ [可选] DH G-buffer (C，出厂关) · 内置 LOD (G，默认开) · NRC-LOD 推断/在线训练 (C)
 ⑥ SHaRC update (RT)
 ⑦ 天空 LUT (C) · 体积 ReSTIR (C) · GI 半分辨率 (C) · 稀疏掩码 / 玻璃准备 (C) · 地面雨雾场 (C)
 ⑧ K1 主射线 (RT) → rchit 材质求值 → K1 玻璃腿 (RT)
    K2 SunA / SunB / Loc-NEE（含 ReSTIR DI 时域 reservoir tail）/ Loc-Glossy / I-trace (RT)
    ReSTIR DI 空间复用 / 非活跃像素 carry (C，仅 directLightMode=1)
 ⑨ 半透明焦散（解析式 / 硬核神经 SMS）(C) · K2-I compose (C)
    玻璃 alpha 混合 / 玻璃光学合成 (C) · SHaRC resolve (C)
 ⑩ 体积云 raymarch + resolve/composite (C) · 体积雾屏幕合成 (C)
 ⑪ NRD 全屏降噪（仅 NRD 档）(C) · RR guide relax (C) → DLSS-RR (Streamline)
 ⑫ 远云带合成 (C) → AE adapt/histogram (C) → Bloom (C) → 镜头效果 (C) → 显示后处理 (C)
 ⑬ Blit (T) → Present（FG 门控，出厂关）
Java：MC GUI / HUD 光栅叠加
```

图例：RT = 光线追踪管线，C = Compute，T = Transfer/Blit，G = 图形光栅，SL = Streamline。

### 渲染管线

- **拆分光追腿**：K1 主射线（落点身份 + 运动矢量）与 K1 玻璃腿；K2 拆为太阳 A/B、局部光 NEE、局部光镜面、间接 GI（trace 与 compose 分离）；另有 SHaRC 更新腿。各腿用紧凑像素列表按需派发，SBT 命中记录 5 组（opaque / OMM / alpha / water / entity，另加 raygen / miss）；SER 变体由 `serEnabled` 控制。
- **全局光照**：多弹射间接光（出厂配置 8 跳）+ SHaRC 空间哈希间接光辐射缓存（update / query / resolve，默认开启）。SHaRC 是辐射缓存，不是降噪器。
- **半透明焦散与玻璃光学**：标准档 `translucent_caustic_analytic.comp` 做屏幕驱动的解析立方体逆光路 + 精确 TIR 空心遮蔽，与玻璃数量无关、零光子 splat / 零原子加 / 零时域延迟；硬核档 `translucent_caustic_neural_sms/splat/prep/resolve.comp` 做 12 跳 glass↔air 多重分支 + 2-bounce 光子 splat、光子微分与共享光路色散、三波段折射、方块面光源全彩光路与 RR 相位重建。`glass_optics.comp` 在 compose 之后做有限足迹折射/粗糙扩散（Frost filter）与玻璃体积合成。
- **纯镜面 PSR**：干材质金属（金属码 ≥230、干粗糙度 ≤0.003）走确定性镜面方向，沿连续镜面展开取首个非镜面命中，把虚像深度与运动矢量经 RR guide 送上重建（约定见 `docs/decisions/mirror-psr.md`）。
- **重建与超分**：降噪器三档——DLSS Ray Reconstruction（默认，支持 RR 档位与自定义超分比例）、NRD 4.18 全屏 Reblur（Diffuse/Specular 分离 + 残差旁路）、关闭（1-spp 原始 RT 直出后处理）。DLSS-SR 保留为可选路径。DLSS-G 帧生成经 Streamline present 代理接线，**出厂关闭**（`fgMultiplier = 0`）；Reflex **出厂开启 Boost**。
- **后处理**：自动曝光（对数亮度直方图 + 1×1 适应帧 + 神经残差 MLP，EV 钳制 −5.5…+3.0）→ 7 档 tonemap（0 Uchimura 宽肩 / 1 AgX / 2 Khronos PBR Neutral / 3 ACES filmic / 4 U2 / 5 Reinhard-Jodie / 6 ACES2，出厂 **6**，65³ 3D LUT 首帧烘焙）→ 色彩管理（Planckian + Bradford CAT 白平衡 2000–15000 K、HDR 纸白/峰值、色域压缩、抖动倍率）→ 分级/饱和/色轮 → gamma 或 PQ → RCAS 锐化，全部融合在单条 `rr_display_post.comp` 里（SDR 与 HDR10 共用，`PostDisplayUbo`）。`rr_camera_fx.comp` 另有景深、运动模糊、色差、热浪、雨镜、镜头光晕/污渍与胶片颗粒。HDR10 (PQ/Rec.2020) 输出需系统 HDR 合成开启，出厂关闭。
- **天气**：地面近景雨雾场（128² × 双 bank 世界对齐网格 + 16 格近场积分 + 远场解析积分，树冠/屋檐边缘按最近被排除格距离羽化）；雨檐滴水与间歇水线（稳定种子生成竖直水线，延迟脱落后收细、分裂）；熔岩流场（周期梯度流纹理世界空间平流，顶面/侧面不同投影）。
- **工程**：单一持久描述符集 + 6 槽描述符环；共享 pipeline cache 异步落盘；GPU 时间戳分段（`sky` / `k1p` / `cmarch` / `cresolve` / `sdr` 等）；按 pass 收紧的精确屏障；`VK_EXT_debug_utils` 标签包裹各 pass；VolReSTIR 纯标量加权蓄水池采样消除全部 9 处 Local Memory Spill；Light Grid 32,000 格按 Section 上界剪枝 + 4 帧交错 + 双缓冲交换。

### 可开功能

出厂默认与开关入口（默认值取自 `src/main/resources/rtx-settings.default.json`，入口取自 `RTXSettingsScreen.java` 的实际页签）：

| 功能 | 出厂默认 | 开关入口 | 依据 |
|---|---|---|---|
| DLSS-RR 重建 / 超分 | 开（`upscalerMode=0`，RR 档位 4） | 性能与超分：档位、自定义超分（0 = 跟随档位） | JSON；`Frame.cpp` |
| DLSS-SR 传统超分 | 关（切到 SR 模式才用） | 性能与超分：模式二选一 | JSON `srMode` |
| 降噪器 | DLSS-RR（`denoiserMode=0`） | 性能与超分：DLSS RR / NRD / 关闭（1-spp 原始 RT） | JSON；`State.cpp`；`Frame.cpp` |
| 帧生成（DLSS-G） | 关（`fgMultiplier=0`；帧同步 / 刷新上限默认开） | 性能与超分：倍率 / 帧同步 / 刷新上限 | JSON `fgMultiplier` |
| Reflex | 开（Boost，`reflexMode=2`） | 性能与超分：关 / 低延迟 / Boost | JSON `reflexMode`；`Streamline.cpp` |
| 色调映射曲线 | ACES2（`postTonemapMode=6`） | 后处理：7 档曲线 | `post_display_common.glsl` |
| 自动曝光 | 开（强度 0.5，补偿 +0.5） | 后处理：开关 / 强度 / 补偿 | JSON `autoExposure*` / `postExposureStrength` |
| 色彩管理 | 色温 9000 K、色调 −0.07、抖动 1.05；HDR 纸白 302 nit、峰值 1000 nit、色域压缩 0 | 后处理：色彩管理（输入白 / 显示域） | JSON `colorManage*` / `hdr*` / `gamutCompress` / `postDitherScale` |
| HDR10 输出 | 关（需系统 HDR 合成） | 后处理：HDR | JSON `hdrEnabled` |
| 泛光 / 锐化 | 强度 0.3 / 0.1 | 后处理：泛光 / 锐化强度 | JSON `postBloomStrength` / `postSharpenStrength` |
| 镜头效果 | 湿镜头、镜头光晕开；景深 / 运动模糊 / 色差 / 热浪 / 污渍 / 颗粒关 | 后处理：镜头效果（电影感） | JSON `camFx*` |
| SHaRC 间接光 | 开（`indirectMode=1`，重启生效） | 性能与超分：间接光模式 | JSON `indirectMode` |
| GI 弹射 | 8（夹 0..8） | 性能与超分：GI 弹射 | JSON `giBounces` |
| 稀疏渲染采样率 | 30% | 性能与超分 | JSON `sparseRatePercent` |
| SER 二级 GI | 开（重启生效） | 性能与超分 → 实验与调试 | JSON `serEnabled` |
| 大气与云体系 | 虚幻动态天空（`dynamicSkyCloudMode=1`） | 体积云页 | JSON `dynamicSkyCloudMode` |
| 体积云 | 关（`cloudEnabled=false`） | 体积云页：体积云 | JSON `cloudEnabled` |
| 高空卷云 | 关（`planeCloudEnabled=false`） | 体积云 → 卷云与动态 | JSON `planeCloudEnabled` |
| 体积雾 | 开（`fogEnabled=true`） | 天气与雾 | JSON `fogEnabled` |
| 地面雾 | 关（`fogGroundMistEnabled=false`）；雨天另有近景地面雨雾场 | 天气与雾 | JSON `fogGroundMist*` |
| 水下光柱（UI 名「体积光柱（介质散射）」） | 开（仅入水时记录） | 天气与雾 | JSON `godRayEnabled` |
| 雨墙 | 开 | 天气与雾（雨页） | JSON `rainWallEnabled` |
| 体积 ReSTIR | 开（`volumetricRestir=1`） | 性能与超分 | JSON `volumetricRestir` |
| 直接光 ReSTIR DI（RTXDI 复用） | 关（`directLightMode=0` = 单帧 RIS；1 = 时域 reservoir + 空间复用 + 非活跃 carry） | 性能与超分：直接光采样（RTXDI 复用） | JSON `directLightMode`；`Settings.cpp`；`vpt_restir_spatial.comp`；`vpt_restir_inactive_carry.comp` |
| 水面 FFT 涌浪 | 开 | 水面与材质 | JSON `waterFftEnabled` |
| 交互波 / 雨滴涟漪 | 常开，强度 1.5 | 水面与材质 | JSON `waterSimRainRippleScale` |
| 焦散 | 开（强度 1.15） | 水面与材质 | JSON `waterStyleCausticStrength` |
| POM 视差 | 开（深度 0.03，0 = 关闭） | 水面与材质：POM 深度 / 锐度 | JSON `pomDepth` |
| RT 光泽射线 | 开 | 性能与超分 | JSON `rtGlossyEnabled` |
| 光追第一人称手部 | 开 | 无 UI；`-Dorion.handRt=0` / `ORION_HAND_RT=0` 回退 | `GameRendererMixin.java` |
| OMM 镂空 | 设备支持时开 | 无 UI；`ORION_DISABLE_OMM=1` 关闭 | `As.cpp` |
| 内置远景 LOD | 开（256 区块、质量 4、神经模式 3） | 性能与超分 | JSON `builtinLod*` |
| SSH（SSR / SSPT） | 关（射程 0） | 性能与超分 | JSON `ssrRange` / `ssptRange` |

注：表中「出厂默认」逐项取自 `src/main/resources/rtx-settings.default.json`（当前 328 键）；玩家自己的 `config/rtx-settings.json` 可在设置页覆盖。

没有「第一 / 第三人称」开关：手部只在第一人称有独立 RT 表示（`GameRendererMixin`），第三人称玩家模型走实体批次。

### 自训练微型神经网络

大气栈、水面与自动曝光里的神经网络全部用 GLSL 在 Compute 着色器内直接推断，权重以打包 FP16（QAT 训练）放在设备本地 UBO，展开为 `vec4` 寄存器数学，无任何 ML 运行时依赖。

| 模块 | 结构 | 参数 / FP16 权重 | 作用 | 来源 / 训练真值 | 出厂 |
|---|---|---|---|---|---|
| 云 froxel 神经光场 v15 | 24→64×2→7 | 6,212 / 12.4 KB | 每 froxel 一次推断替代逐步太阳阴影 march（双层 + 地平线下 ToD） | 自有 CPU delta-tracking MC（64 跳）；另有 Dynamic 权重 12.4 KB | 在用 |
| 云时域 resolve | 16→24×2→4 | 1,108 / 2.2 KB | raymarch 结果的时域 resolve | 合成噪声目标 | 在用 |
| 云超分 (ST-NCSR) | 32→32→32→10 | 2,442 / 4.9 KB | 云层超分辨率 | 程序化噪声 + 解析光照 | 在用 |
| 天气图演化 | 16→32×2→3 | 1,699 / 3.4 KB | 天气图（覆盖率 / 类型 / 顶部扰动）演化 | 程序化气象场；Dynamic 权重 3.4 KB | 在用 |
| 高空卷云辐射传输 | 16→32×2→8 | 1,864 / 3.7 KB | 卷云定向散射、多次前向散射、环境与地面项 | `train_cirrus_v1.cpp` | 在用 |
| 体积雾多重散射 + 6 时段光谱 | 16→32×2→8 | 1,864 / 3.7 KB | 雾的多次散射、太阳着色与冷暖环境 | 自有 MC slab；v4 光谱权重 | 在用 |
| 全光谱神经天空 | 16→32×2→8 | 1,864 / 3.7 KB | 太阳/月亮色温、黄道光、气辉 | `train_sky_v1.cpp`；Dynamic 权重 3.7 KB | 在用 |
| 自动曝光残差（单线程） | 16→16→16→4 | 612 / 1.2 KB | 直方图测光的关键值残差修正 | `train_ae_v1.cpp` | 在用 |
| 水面焦散 resolve | 16→16→16→4 | 612 / 1.2 KB | 焦散光子 splat 的降噪与时域 resolve | `train_caustic_resolve_v1.cpp` | 在用 |
| 水体多重散射 | 16→32×2→4 | 1,732 / 3.5 KB | 水下直接与环境的多次散射 3D LUT | `train_water_ms_v1.cpp` | 在用 |
| NRC-LOD | 24→24→24→8 + 哈希表 | 1,304 权重（FP32 SSBO，约 69 KB 含表） | 内置远景 LOD 的神经辐射缓存，GPU 上 train → Adam → infer 在线训练 | 实时 RT GI 帧 | 随内置 LOD（默认开） |

补充说明：

- 推断是纯 GLSL 的展开 `vec4` 寄存器数学，网络路径上没有函数局部数组；不使用 PyTorch / ONNX / TensorRT / CUDA 运行时。`VK_NV_cooperative_vector` 目前**没有**使用（属规划方向）。
- 「在线残差」pass（`cloud_online_residual.comp` / `fog_online_residual.comp`）每帧用少量 2-bounce delta-tracking 射线与**冻结的** MLP 预测做对比，把残差做 EMA 累积到 3D 残差网格；**不做反向传播、不更新网络权重**。
- 动态天空档（`dynamicSkyCloudMode=1`）另配一套 Dynamic 权重（云 froxel / 天气图 / 天空）；`CloudNeuralMsWeights.h` 为历史存档头，不在运行链路上。
- 离线 trainer 位于 `tools/neural_cloud_ms/`（独立 CMake 工程，不随模组构建）；头文件注释里记录了 hold-out 指标（R² / RMSE / PSNR 等）。

### 高含金量技术

只列真正在跑的技术（默认关闭的开关项会注明；每个都能对上代码）：

| 技术 | 做法 | 代码位置 |
|---|---|---|
| 半透明焦散（标准档·解析式） | 屏幕驱动解析立方体逆光路（O(可见像素)，与玻璃数量无关）+ 精确 TIR 空心遮蔽；零光子 splat / 零原子加 / 零时域延迟 | `translucent_caustic_analytic.comp`；`translucent_caustic_receiver.glsl` |
| 半透明焦散（硬核档·神经 SMS） | 12 跳 glass↔air 多重分支 + 2-bounce 光子 splat / prep / resolve；光子微分与共享光路色散、三波段折射、方块面光源全彩光路、RR 相位重建 | `translucent_caustic_neural_sms.comp`、`translucent_caustic_prep.comp`、`translucent_caustic_splat.comp`、`translucent_caustic_resolve.comp` |
| 玻璃光学合成 | 有限足迹折射 / 粗糙扩散（Frost filter）与体积合成；精确导体 Fresnel（PBRT/Filament，含消光系数 k）、水膜/清漆、SSS 色散、玻璃体积散射 | `glass_optics.comp`、`rgen_glass_detail.glsl`、`rgen_glass_primary.glsl` |
| 纯镜面 PSR | 干金属（金属码 ≥230、干粗糙度 ≤0.003）走确定性镜面方向并沿连续镜面展开，累计镜面距离取首个非镜面命中，虚像深度/MV 经 RR guide 上送 | `rgen_glossy.glsl`、`rr_guide_relax.comp`；`docs/decisions/mirror-psr.md` |
| Hillaire 2020 + UDS 动态天空 | 透射 / 多散射 HIL LUT + 3D 航拍透视 LUT + UE5 UDS 数据集（4-LUT 统一、6 时段神经天空、臭氧互补色暮光、银河带）；太阳盘按 UDS 三次径向梯度 + 62% 逐通道临边昏暗重建 | `sky_hil_transmittance.comp`、`sky_hil_multiscatter.comp`、`sky_aerial_lut.comp`、`sky_dynamic_atmo_common.glsl`、`sky_atmosphere.comp` |
| 月面与连续月相 | NASA SVS CGI Moon Kit（LROC 颜色 + LOLA 高程）正投影为 6 档亮度/坡度，192000 tick 月相周期；正面法线 + 太阳方向 + 地形坡度计算明暗 | `rt_test.rmiss`、`star_map_common.glsl`、`tools/BakeLunarAtlas.java` |
| 末地行星天空 | JPL 近似星历八行星 + NASA SVS Deep Star Maps 2020 + 8K 天王星程序化图集（双窗口风场平流、气旋风暴、涡壁闪电、星环光学深度、近轨云顶细节与姿态重投影） | `EndBelt.h`、`end_sky_common.glsl`、`tools/BakeIceGiant.java` |
| Light Grid | 32,000 格 × 32 槽 alias 表（`cellMeta` / `aliasWords` / `slots`），≤32 盏时两次缓冲读；UBO 精确全局亮度上界 + Section 级秒剪（逐位一致）；4 帧交错 / 双缓冲原子交换 | `vpt_light_grid_build.comp`、`Vli.cpp`、`local_light_grid_common.glsl` |
| 单波心定向尾流 | HPWater 风格四邻域阻尼波动方程 + 高斯单波心；按玩家速度定向的船首/船尾推水（中心凹陷、两侧隆起）；实体/船尾流、贴岸回波、雨滴涟漪与水洼 | `water_sim.comp`、`WaterEntityWakes.java`、`water_wave_field.glsl` |
| 地面雨雾场 | 128² × 双 bank 世界对齐网格，16 格近场积分 + 远场解析积分；树冠/屋檐边缘按最近被排除格距离羽化，密度混合而非高度混合 | `rain_ground.comp`、`rain_ground_integrate.glsl`、`rain_ground_far.glsl` |
| 熔岩流场 | 整数格周期梯度流（6 层八度、解析导数、无采样偏移）烘焙成流场贴图，世界坐标平流顶面与侧面 | `lava_flow.comp`、`lava.glsl`、`LavaFlow.cpp` |
| 4-state OMM | 草 / 灌木 / 树叶按 26/255 alpha cutoff 分类成不透明/透明微图，替代逐像素 any-hit；树叶拆镂空 + 实体双实例 | `As.cpp`；`OmmCutoutClassifier.java`；`WorldGeometry.cpp` |
| BC7 双 mode 图集 | 不透明块 Mode 1（无损 alpha），含混合 alpha 的高光块 Mode 5（独立 8-bit alpha 端点） | `Textures.cpp` |
| FFT 波面 + 坡度焦散 | 512² Phillips 涌浪 + 512² 浅水波动方程交互场（30 Hz）；焦散由 1024²/8 mip 坡度图派生；4 档波面模式（经典·原版 / HPWater·液态 / 物理·海谱 / 丝绸·流动，`waterFftWaveShape=0`）+ 波面混合 + 风向细波 + 校准/强度/长度/方向/波峰锐度 | `water_fft_common.glsl`；`water_sim.comp`；`water_wave_field.glsl` |
| SHaRC | NVIDIA Spatially Hashed Radiance Cache v1.8.3，44 B/元素的哈希辐照度缓存，update / query / resolve 三段 | `Sharc.cpp` |
| Froxel 体积散射 | 128–384 × 72–216 × 64 froxel、4× 降采样；太阳/月亮 ray-query 可见性 + Light Grid 邻域注入 | `fog_froxel_density.comp`、`fog_froxel_light.comp`、`Clouds.cpp` |
| FP16 微型 MLP | 612–6,212 参数、1.2–12.4 KB 打包 FP16（QAT），展开 `vec4` 推断，权重在设备本地 UBO；共 11 个网络 | `*_Weights.h`；`*_mlp_common.glsl` |
| VolReSTIR 零溢出 | 纯标量单趟加权蓄水池采样（WRS），消除 9 处 Local Memory Spill（`fnArr` 7/2 → 0/0），精确保留期望权重与选灯分布 | `vol_restir.comp`、`vol_restir_spatial.comp` |
| ReSTIR DI（直接光 · 可开） | RTXDI 式时域 reservoir：单帧 RIS/WRS 初始候选 → 重投影 + 灯身份验证 + 历史长度 4 的 WRS 合并 + 1 条可见性射线；`vpt_restir_spatial.comp` 做单趟流式 Pairwise MIS 空间复用（10 处局部数组清零 `funcArr` 10 → 0、稀疏活跃掩码提前退出、section page memo、20/14 px RR 友好盘 + 粗糙度/金属度兼容守卫、精确 Smith-GGX 相关可见性与标量 x⁵ Fresnel）；`vpt_restir_inactive_carry.comp` 零射线 carry 与只跑约 30% 活跃像素的 K2-Loc-NEE 并发（约 3.3× 更少 RT 线程）。`directLightMode=1` 开启，0 = 单帧 RIS | `rt_test.rgen`（`evaluateVPTDirectLightReservoirTail`）；`vpt_restir_spatial.comp`；`vpt_restir_inactive_carry.comp`；`Settings.cpp` |
| 显示后处理单趟融合 | SDR / HDR 共用 `rr_display_post.comp`：7 档 tonemap + 白平衡 CAT + 色域压缩 + 三角抖动 + RCAS + 曝光/调色帧缓存 | `rr_display_post.comp`、`post_display_common.glsl` |
| 镜头效果 pass | 景深、运动模糊、色差、热浪、雨镜、镜头光晕/污渍、胶片颗粒（8 条滑条，0 = 整趟跳过） | `rr_camera_fx.comp` |
| 神经自动曝光 | 对数亮度直方图 + 1×1 适应帧 + 16→16→16→4 残差 MLP；曝光强度进 AE 闭环 | `rr_ae_adapt.comp`、`ae_neural_mlp_common.glsl` |
| Lagarde 镜面遮蔽 | 用 RTAO 结果解析计算镜面遮蔽，替代粗糙度篡改 | `rgen_pbr_eval.glsl` |
| ACES2 3D Shaper LUT | 65³ RGBA16F LUT 首帧烘焙，运行时只做一次三线性采样 | `PostFx.cpp`；`aces2_bake_lut.comp` |
| GGX VNDF 采样 | 可见法线分布采样 + 相关 Smith G2，镜面/漫反射弹射共用 | `rgen_main_body.glsl`；`rgen_glossy.glsl` |
| 紧凑派发 | 每条腿按活跃像素列表派发；mega compact 一次 16×16 填齐 5 个腿槽 | `vpt_k2_mega_compact.comp`；`vpt_k2loc_compact.comp`；`vpt_sharc_compact.comp`；`vpt_sparse_compact.comp` |
| Ray-query 阴影图 | 近场 256²、远场 1024²/384 格、地形高度 512²，全部由 ray query 生成而非光栅 shadow map | `Shadow.cpp` |
| 拆分 RT 腿 + 材质复用 | K1/K2 分腿，K2 从主命中身份快照重解材质，并裁掉不用的材质代码 | `Settings.cpp`；`rgen_k2_material_inline.glsl` |
| 云 v5 双速 march | 细/粗步长 2.8×、区间中点采样 + IGN 抖动、3D 历史帧重投影 | `volumetric_clouds_v5.comp`；`Clouds.cpp` |

### 世界、材质、水、云、光

- **几何与加速结构**：段尺寸 16³；顶点两种格式（通用 48 B / 紧凑 32 B）；每段一个 BLAS、TLAS 内每 BLAS 一个实例，树叶拆「镂空 + 实体」双实例。镂空草/灌木/树叶用 4-state OMM（alpha cutoff 26/255）替代逐像素 any-hit；史莱姆半透明外壳走独立动态层与 alpha 命中记录；模组灯具按烘焙模型写入 1–15 号发光包围盒；熔岩与末地表面有独立材质标记。静态地形/水/alpha 段启用 BLAS compaction，动态实体/玩家/粒子/手部保留 refit。
- **材质**：diffuse / normal / specular 三张 BC7 图集（不透明块 Mode 1；含混合 alpha 的高光块 Mode 5，独立 8-bit alpha），LabPBR 1.3 的 `_n` / `_s` 通道，POM 32–96 步 + 自阴影，自发光、Smith-GGX 高光与 Lagarde 镜面遮蔽；玻璃有独立蓝噪声缓冲、compute 混合链、粗糙折射 Frost filter 与体积散射；精确导体 Fresnel、水膜/清漆（smoothness > 0.78、F0 < 0.08、非多孔）、LabPBR `_s.B` 孔隙度与雨天双层水膜；SSS 色散（`pow(albedo, vec3(0.25,0.40,0.55))`）。
- **水**：512² FFT Phillips 涌浪 + 512² 浅水交互场（HPWater 风格单波心、玩家定向尾流、实体/船尾流、贴岸回波、雨滴涟漪，30 Hz），48×48 群系水色/掩码；4 档波面模式（经典原版 / HPWater 液态 / 物理海谱 / 丝绸流动）+ 波面混合 + 风向细波法线 + 校准/强度/长度/方向/波峰锐度等旋钮 + 不规则水洼；焦散为 1024² FFT 坡度派生图（旧的波前面积分 pass 已在编译期移除）；透射按距离 4/3/1 步分档，含假 TIR 保护、水下散射、水体体积 LUT 与神经多重散射。
- **云**：512² 天气图、256² 云阴影图，v5 双速自适应 march（上限 64/82/104 步）、默认 0.5× 显示分辨率、3D 历史帧重投影，再经神经光场 / resolve / 超分合成；`dynamicSkyCloudMode=1` 时走与 UE5 UDS 对齐的动态天空数据（形成 / 胞体 / 2D 打包 / 剖面 4 张 `.bin` 数据，双层云 + 高空卷云冰晶日晕 + 云隙光 / 雨幡）。
- **雾与体积光**：froxel 网格 128–384 × 72–216 × 64（4× 降采样），太阳/月亮可见性走 ray-query，局部光从 Light Grid 邻域注入；空气 god-ray 独立 march 已退役，水下光柱保留；体积 ReSTIR 负责本地灯空气散射；雨天另有近景地面雨雾场（128² 双 bank）与远景解析雨雾。
- **光照**：Light Grid 为 40×20×40 格 × 32 槽（格边长 4 方块，覆盖 ±80 水平 / ±40 垂直），VLI 把段内发光体素与模组灯具包围盒注入网格；体积 ReSTIR 出厂开启（`volumetricRestir=1`）；直接光另有时域 ReSTIR DI（`directLightMode=1`，同稀疏渲染联动）；太阳阴影全部由 ray-query 计算成图（近场 256²、远场 1024²/384 格、地形高度 512²），不使用传统光栅 shadow map；天空为 Hillaire 2020 四 LUT 模型（Bruneton 预计算已移除）+ UDS 动态数据，含 UDS 太阳盘、月面连续月相、星图、银河带与极光。
- **天气与实体**：雨墙、雨檐滴水与间歇水线、方块侧面雨滴/短流痕、雪；生物、玩家、第一人称手部、史莱姆半透明外壳、粒子、掉落物/展示框/手持物、方块破坏裂纹覆盖层均有对应的光追表示与实例掩码。

### 远场 LOD

- **Distant Horizons**（可选，运行期探测，要求 ≥3.3.0）：主路径采样 DH 自己渲染的 color/depth 图；其网格记录流只服务出厂关闭的 G-buffer pass，不进入 TLAS。
- **Voxy**（可选，反射加载）：远景以保留 Y 带的伪段进入自建 BLAS/TLAS，**被光追**。
- **内置 NativeLod**（默认开启：`builtinLodEnabled=true`，256 区块、质量 4、神经模式 3）：硬件光栅图形管线（8 B/quad，5 级细节）+ 3D 体素源，NRC-LOD 神经辐射缓存挂在这条路上（GPU 在线 train → Adam → infer）。
- **远景体素光追（Phase 1 进行中，未进默认路径）**：`OrionLodBrickBuilder.java` 已入库——8³ 空心化表层 Brick（16 B 元数据 + 64 B 占用掩码 + 4 B/表层体素），规划走独立 `FarLodTLAS` 的硬件 AABB 遍历 + 寄存器内 64-bit 位掩码局部 DDA，不污染近场主 TLAS。

### 性能实测

| 项目 | 条件 |
|---|---|
| GPU | NVIDIA RTX 4070 Laptop |
| 分辨率 | 2122 × 1200 |
| 渲染距离 | 16 区块 |
| 帧生成 | 关闭（raw FPS） |
| 原始帧率 | **220 FPS** |

口径：上表只列实测时确认的条件；DLSS-RR 档位、场景与其余画质项未记录，详见实测环境。帧率随场景、天气与设置变化，不作为跨配置承诺。

2026-12-20 补充实测（同一台 RTX 4070 Laptop，内部渲染 707×400 → DLSS-RR 输出 2122×1200，`run/rt_debug.log` GPU 时间戳）：

| 项目 | 数值 |
|---|---|
| 室外整帧中位 | 8.03 ms（优化前基线；其中 cloud 3.37 ms、sdr 0.35–0.57 ms、sky 0.18–0.30 ms） |
| 无损优化包后 | sky 0.162 → 0.136 ms；K1 主射线 0.512 → 0.336 ms（高压 28,933 灯场景 Max 13.28 → 3.30 ms）；云 march 0.664 → 0.637 ms；云 resolve 0.385 → 0.353 ms |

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

产出 `build/libs/orion-*.jar` 与 `build/distributions/orion-*.zip`（含 `mods/`、`shaders/` 的发布布局）。`processResources` 会执行 `verifyBundledNatives`（要求 `natives/windows/` 至少含 `rtx_backend.dll`）与 `verifyBundledShaders`（`src/main/resources/shaders/` 下 184 项运行时资源必须齐全：177 个 `.spv`、3 个 UDS 云数据 `.bin`、2 个 `.r8` 与 2 个 `.rgba8` 噪声表）。`distZip` 在 `run/shaders/` 存在且齐全时优先取它，否则回落到 `src/main/resources/shaders/`，因此全新克隆无需手工部署。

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

- 设置界面为 1 个枢纽页 + 6 个主内容页（性能与超分、天空与天体、体积云、天气与雾、水面与材质、后处理）与 7 个高级子页（高级性能、大气与月光、卷云与动态、雾与雨雪细节、波浪材质与照明、调色预设与分级、实验与调试），持久化到 `config/rtx-settings.json`；出厂默认值在 `src/main/resources/rtx-settings.default.json`（328 个键）。
- 后端有 **300+ 个** `ORION_*` 开关（编译期宏与环境变量，去重标识符 333 个）控制预算、诊断与 A/B 回退，常用项登记在 [`docs/env-switches.md`](docs/env-switches.md)。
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
tools/                  离线素材烘焙（BakeLunarAtlas / BakeIceGiant 等）
rust/orion-farfield/    远场 Rust cdylib
docs/               环境变量、决策记录、交接与基准文档
ci/                 着色器一致性校验脚本
```

> 说明：模组 ID 为 `orion`，Java 包名仍是模板命名空间 `com.example`，尚未迁移。

### 许可证

[来源与授权待核清单](SOURCE_GAPS.md) 单列尚未确认的素材。海浪着色器改编自 Alexander Alekseev (TDM) 的 Seascape，采用 [CC BY-NC-SA 3.0](https://creativecommons.org/licenses/by-nc-sa/3.0/)。音效、纹理、算法和随包许可见 [第三方声明](THIRD_PARTY_NOTICES.md)。

Orion 自有代码与资产采用 **MIT License**，见 [LICENSE](LICENSE)。

随包分发的第三方组件保留各自许可，全文在 [`licenses/`](licenses)，摘要见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)：NVIDIA RTX SDK 二进制（DLSS / DLSS-RR / DLSS-G / DeepDVC / Reflex / Streamline）、NRD 与 OMM（构建期自备）、Distant Horizons（LGPL-3.0，可选、不打包）、Dear ImGui（MIT）、SHaRC（NVIDIA）、tyndall-clouds（MIT）、psrdnoise2（MIT）、Lorc 雪花图标（CC BY 3.0）、ACES 2.0 CTL 数值表（Apache-2.0）、行星与天空贴图（Solar System Scope，CC BY 4.0）；月面素材来自 NASA SVS CGI Moon Kit（LROC / LOLA），星图与类地行星外行星图集来自 NASA SVS（NASA 媒体使用准则），行星轨道采用 JPL 近似星历。

### 商标与免责声明

DLSS、Reflex、RTX 与 NVIDIA 是 NVIDIA Corporation 的商标；Minecraft 是 Mojang Studios 的商标。本项目与 NVIDIA、Mojang、Microsoft 及 Fabric 项目**无隶属、背书或赞助关系**。

---

## English

### Overview

Orion replaces Minecraft's terrain and entity drawing with its own real-time ray-tracing pipeline: a Fabric mod takes over client rendering and captures chunk, entity, particle and hand geometry, while a C++ Vulkan backend (`rtx_backend.dll`) builds acceleration structures, traces rays, reconstructs and presents the image.

The backbone is hardware ray tracing: near-field world sections (16×16×16), entities, first-person hands, particles and Voxy far-field chunks each get their own BLAS and meet in a single TLAS. Water, volumetric clouds and fog, sun shadows, auto-exposure, bloom, camera effects and display post-processing are compute passes; Minecraft's own HUD/GUI is still rasterized by the client and composited over the backend's output image.

The December 2026 batches extended the pipeline with translucent-medium caustics (analytic cubic light paths in Standard mode; neural SMS photon splat / analytic in Hardcore mode), glass optics compositing (exact conductor Fresnel, clearcoat water film, SSS dispersion, glass volume scattering), pure-mirror PSR (virtual-image depth / motion vectors fed to DLSS-RR), a dynamic sky and volumetric cloud stack aligned with UE5 UDS, an End-dimension planetary sky (JPL ephemerides + an 8K procedural Uranus atlas), single-wave-centre directional wakes, a near-ground rain-mist field, lava flow, eave drips and streams, a translucent slime shell, and 11 self-trained micro-networks written in plain GLSL (cloud / cirrus / fog / sky / auto-exposure / water caustics / water volume, plus NRC-LOD).

Two details differ from a naive "everything is ray traced" reading, and both reflect what the code actually does:

- Two **optional** raster far-field LOD paths still exist inside the backend: the built-in NativeLod graphics pipeline now ships **on** by default (`builtinLodEnabled=true`, 256 chunks, quality 4, neural mode 3, with NRC-LOD attached), while the Distant Horizons G-buffer record pass stays off. On its main path DH contributes its own rendered color/depth textures sampled by the raygen — its meshes never enter the TLAS.
- Denoising defaults to DLSS Ray Reconstruction. NRD 4.18 full-screen Reblur is wired and selectable at runtime (denoiser mode: DLSS RR / NRD / off); the off mode presents 1-spp raw RT through the same post chain.

### Architecture

Three layers with hard boundaries:

- **Java (Fabric mod, `src/client/java`)** — no shading. `VulkanBackendMixin` adds RT pipeline / acceleration-structure / ray-query features to the vanilla Vulkan backend; `TerrainTakeover` and the phase mixins cancel the vanilla terrain and entity raster submission; `SectionCompilerMixin`, `EntityRtCapture` and `ParticleRtCapture` turn sections, entities (including the translucent slime shell), particles, hands, eave drips / streams and break overlays into upload batches; `WaterEntityWakes` collects entity/boat surface contacts, `ModLampShapes` derives mod-lamp emitter boxes from baked models, and `OrionLodManager` / `OrionVoxelLodMesher` / `OrionLodBrickBuilder` own the far-field LOD. `RTXSettingsScreen` owns settings and persistence. After the backend hands the image back, HUD/GUI are still rasterized by the client on top.
- **C++ (`rtx_backend.dll`, `cpp/backend`)** — owns the Vulkan device, queues and swapchain, BLAS/TLAS, descriptors, pipeline cache and whole-frame recording (`Frame.cpp` `recordFrameCommand`); it consumes only JNI-uploaded buffers and never touches Minecraft types. Pass order, barriers and GPU timestamps live here. December additions include `LavaFlow.cpp`, `EndBelt.h` (End-dimension planetary ephemerides), caustic / glass-optics resources, the rain-mist field and the camera-FX pass.
- **Shaders (`cpp/shaders`)** — RT legs (`.rgen/.rchit/.rahit/.rmiss`) and compute (`.comp`) hold all material, lighting, cloud, fog, water, translucent-caustic, weather and post math; the C++ side loads SPIR-V and picks compile-time variants. RT and core compute shaders follow the **zero function-local arrays** rule (`spirv-dis` audit: `fnArr=0`).

Frame order (recording order in `Frame.cpp`, abridged):

```
Java: inject RT features → skip vanilla terrain raster → capture sections/entities/particles/hands/eaves → JNI upload
                              │
C++ recordFrameCommand()      ▼
 1 section table/role/LOD dirty-range sync (T) · dynamic-light upload (T)
 2 VLI page update + Light Grid build (C, 4-frame slices / double-buffer atomic swap)
 3 water simulation (shallow field + wakes + rain ripples) → FFT → caustic map · water volume LUT (C)
 4 cloud prepass (C) · far sun shadow (C)
 5 [optional] DH G-buffer (C, off) · built-in LOD (G, on by default) · NRC-LOD infer / on-GPU training (C)
 6 SHaRC update (RT)
 7 sky LUTs (C) · volumetric ReSTIR (C) · half-res GI (C) · sparse mask / glass prep (C) · rain-mist field (C)
 8 K1 primary (RT) → rchit material evaluation → K1 glass leg (RT)
   K2 SunA / SunB / Loc-NEE (with the ReSTIR DI temporal reservoir tail) / Loc-Glossy / I-trace (RT)
   ReSTIR DI spatial reuse / inactive-pixel carry (C, only when directLightMode=1)
 9 translucent caustics (analytic / hardcore neural SMS) (C) · K2-I compose (C)
   glass alpha blend / glass optics composite (C) · SHaRC resolve (C)
10 volumetric cloud raymarch + resolve/composite (C) · fog screen composite (C)
11 NRD full-screen denoise (NRD mode only) (C) · RR guide relax (C) → DLSS-RR (Streamline)
12 far cloud-band composite (C) → AE adapt/histogram (C) → bloom (C) → camera FX (C) → display post (C)
13 blit (T) → present (FG-gated, off)
Java: MC GUI / HUD raster pass
```

Legend: RT = ray-tracing pipeline, C = compute, T = transfer/blit, G = graphics raster, SL = Streamline.

### Rendering pipeline

- **Split RT legs**: K1 primary (hit identity + motion vectors) and K1 glass; K2 is split into Sun A/B, local-light NEE, local-light glossy and indirect GI (trace and compose separated); plus a SHaRC update leg. Legs are dispatched over compact pixel lists; the SBT has five hit records (opaque / OMM / alpha / water / entity, plus raygen / miss); SER variants are gated by `serEnabled`.
- **Global illumination**: multi-bounce indirect lighting (8 bounces in the shipped config) plus the SHaRC spatially hashed radiance cache (update / query / resolve, on by default). SHaRC is a radiance cache, not a denoiser.
- **Translucent caustics and glass optics**: Standard mode (`translucent_caustic_analytic.comp`) traces screen-driven analytic cubic reverse light paths with exact TIR hollow-shadow carving — independent of glass count, zero photon splats, zero atomics, zero temporal lag. Hardcore mode (`translucent_caustic_neural_sms/splat/prep/resolve.comp`) runs 12-hop glass↔air branching plus 2-bounce photon splats, photon differentials with shared-path dispersion, three-band refraction, full-colour block-area-light paths and RR phase reconstruction. `glass_optics.comp` adds finite-footprint refraction / roughness spread (Frost filter) and glass volume compositing after compose.
- **Pure-mirror PSR**: dry metals (metal code ≥230, dry roughness ≤0.003) take the deterministic mirror direction, unfold across consecutive mirrors and keep the first non-mirror hit; the virtual-image depth and motion vectors are fed to RR through the guide relax (see `docs/decisions/mirror-psr.md`).
- **Reconstruction and upscaling**: three denoiser modes — DLSS Ray Reconstruction (default, with RR presets and a custom resolution percentage), NRD 4.18 full-screen Reblur (split diffuse/specular + residual bypass), and off (1-spp raw RT straight into post). DLSS-SR remains available. DLSS Frame Generation is wired through the Streamline present proxy but **ships off** (`fgMultiplier = 0`); Reflex **ships on in Boost mode**.
- **Post-processing**: auto-exposure (log-luminance histogram + 1×1 adaptation frame + neural residual MLP, EV clamped to −5.5…+3.0) → one of seven tonemap curves (0 Uchimura wide-shoulder / 1 AgX / 2 Khronos PBR Neutral / 3 ACES filmic / 4 U2 / 5 Reinhard-Jodie / 6 ACES2, default **6**, baked into a 65³ 3D LUT on the first frame) → colour management (Planckian + Bradford CAT white balance 2000–15000 K, HDR paper white / peak, gamut compression, dither scale) → grading, saturation, color wheel → gamma or PQ → RCAS, all fused into a single `rr_display_post.comp` (SDR and HDR10 share it via `PostDisplayUbo`). `rr_camera_fx.comp` adds depth of field, motion blur, chromatic aberration, heat haze, wet lens, lens flare/dirt and film grain. HDR10 (PQ/Rec.2020) output requires OS HDR composition and is off by default.
- **Weather**: near-ground rain-mist field (128² × double-bank world-snapped grid, 16-block near integral plus far analytic integral, canopy / roof edges feathered by distance to the nearest rejected cell); eave drips and intermittent vertical water streams; lava flow (periodic gradient-flow texture advected in world space with separate top / side projections).
- **Engineering**: one persistent descriptor set plus a 6-slot descriptor ring; async shared pipeline-cache persistence; GPU timestamp segments (`sky` / `k1p` / `cmarch` / `cresolve` / `sdr` etc.); per-pass tightened barriers; `VK_EXT_debug_utils` labels around passes; VolReSTIR uses scalar weighted-reservoir sampling and eliminates all 9 local-memory spills; the 32,000-cell Light Grid is section-upper-bound pruned, built in 4-frame slices and swapped atomically through a back buffer.

### What you can toggle

Defaults come from `src/main/resources/rtx-settings.default.json`; entry points are the actual pages of `RTXSettingsScreen.java`:

| Feature | Default | Entry point | Evidence |
|---|---|---|---|
| DLSS-RR reconstruction | on (`upscalerMode=0`, RR preset 4) | Performance & upscaling: preset, custom ratio (0 = follow preset) | JSON; `Frame.cpp` |
| DLSS-SR upscaling | off (only when SR mode selected) | Performance & upscaling: mode | JSON `srMode` |
| Denoiser | DLSS-RR (`denoiserMode=0`) | Performance & upscaling: DLSS RR / NRD / off (1-spp raw RT) | JSON; `State.cpp`; `Frame.cpp` |
| Frame Generation (DLSS-G) | off (`fgMultiplier=0`); frame sync / refresh cap on | Performance & upscaling: multiplier / frame sync / refresh cap | JSON `fgMultiplier` |
| Reflex | on, Boost (`reflexMode=2`) | Performance & upscaling: off / low latency / Boost | JSON `reflexMode`; `Streamline.cpp` |
| Tonemap curve | ACES2 (`postTonemapMode=6`) | Post: seven curves | `post_display_common.glsl` |
| Auto-exposure | on (strength 0.5, compensation +0.5) | Post: toggle / strength / compensation | JSON `autoExposure*` / `postExposureStrength` |
| Colour management | temp 9000 K, tint −0.07, dither 1.05; HDR paper white 302 nit, peak 1000 nit, gamut compression 0 | Post: colour management (input white / display) | JSON `colorManage*` / `hdr*` / `gamutCompress` / `postDitherScale` |
| HDR10 output | off (needs OS HDR composition) | Post: HDR | JSON `hdrEnabled` |
| Bloom / sharpening | strength 0.3 / 0.1 | Post: bloom / sharpening strength | JSON `postBloomStrength` / `postSharpenStrength` |
| Camera FX | wet lens, lens flare on; DoF / motion blur / chromatic aberration / heat haze / lens dirt / film grain off | Post: camera FX (cinematic) | JSON `camFx*` |
| SHaRC indirect lighting | on (`indirectMode=1`, restart) | Performance & upscaling: indirect mode | JSON `indirectMode` |
| GI bounces | 8 (clamped 0..8) | Performance & upscaling | JSON `giBounces` |
| Sparse render rate | 30% | Performance & upscaling | JSON `sparseRatePercent` |
| SER secondary GI | on (restart) | Performance & upscaling → Experimental / debug | JSON `serEnabled` |
| Atmosphere / cloud system | UE dynamic sky (`dynamicSkyCloudMode=1`) | Clouds page | JSON `dynamicSkyCloudMode` |
| Volumetric clouds | off (`cloudEnabled=false`) | Clouds page: volumetric clouds | JSON `cloudEnabled` |
| High-altitude cirrus deck | off (`planeCloudEnabled=false`) | Clouds → cirrus & dynamics | JSON `planeCloudEnabled` |
| Volumetric fog | on (`fogEnabled=true`) | Fog & weather | JSON `fogEnabled` |
| Ground mist | off (`fogGroundMistEnabled=false`); rainy weather adds the near-ground rain-mist field | Fog & weather | JSON `fogGroundMist*` |
| Underwater god rays (UI: "volumetric light shafts") | on (recorded only while submerged) | Fog & weather | JSON `godRayEnabled` |
| Rain wall | on | Fog & weather (rain page) | JSON `rainWallEnabled` |
| Volumetric ReSTIR | on (`volumetricRestir=1`) | Performance & upscaling | JSON `volumetricRestir` |
| Direct-light ReSTIR DI (RTXDI reuse) | off (`directLightMode=0` = single-frame RIS; 1 = temporal reservoir + spatial reuse + inactive carry) | Performance & upscaling: direct-light sampling (RTXDI reuse) | JSON `directLightMode`; `Settings.cpp`; `vpt_restir_spatial.comp`; `vpt_restir_inactive_carry.comp` |
| Water FFT swell | on | Water & materials | JSON `waterFftEnabled` |
| Interaction waves / rain ripples | always on, strength 1.5 | Water & materials | JSON `waterSimRainRippleScale` |
| Caustics | on (strength 1.15) | Water & materials | JSON `waterStyleCausticStrength` |
| POM | on (depth 0.03, 0 = off) | Water & materials: POM depth / sharpness | JSON `pomDepth` |
| RT glossy rays | on | Performance & upscaling | JSON `rtGlossyEnabled` |
| Ray-traced first-person hands | on | no UI; `-Dorion.handRt=0` / `ORION_HAND_RT=0` reverts | `GameRendererMixin.java` |
| OMM cutout | on when the device supports it | no UI; `ORION_DISABLE_OMM=1` disables | `As.cpp` |
| Built-in far-field LOD | on (256 chunks, quality 4, neural mode 3) | Performance & upscaling | JSON `builtinLod*` |
| SSH (SSR / SSPT) | off (range 0) | Performance & upscaling | JSON `ssrRange` / `ssptRange` |

Note: every "Default" cell is taken from `src/main/resources/rtx-settings.default.json` (currently 328 keys); a player's own `config/rtx-settings.json` can override any of them in the settings UI.

There is no first/third-person switch: hands have a dedicated RT representation only in first person (`GameRendererMixin`); third-person player models go through the entity batch.

### Self-trained micro-networks

Every network in the atmosphere stack, water and auto-exposure runs inside compute shaders as plain GLSL: QAT-trained packed FP16 weights in device-local UBOs, fully unrolled `vec4` register math, and no ML runtime.

| Module | Shape | Params / FP16 weights | Role | Source / training target | Ships |
|---|---|---|---|---|---|
| Cloud froxel neural light field v15 | 24→64×2→7 | 6,212 / 12.4 KB | one inference per froxel replaces per-step sun-shadow marching (two-tier + sub-horizon ToD) | own CPU delta-tracking MC (64 bounces); separate Dynamic weights, 12.4 KB | active |
| Cloud temporal resolve | 16→24×2→4 | 1,108 / 2.2 KB | temporal resolve of raymarch output | synthetic noise targets | active |
| Cloud super-resolution (ST-NCSR) | 32→32→32→10 | 2,442 / 4.9 KB | cloud upscaling | procedural noise + analytic lighting | active |
| Weather-map evolution | 16→32×2→3 | 1,699 / 3.4 KB | evolves coverage / type / top perturbation | procedural weather field; Dynamic weights 3.4 KB | active |
| High-altitude cirrus RT | 16→32×2→8 | 1,864 / 3.7 KB | cirrus directional scattering, multiple forward scattering, ambient and ground terms | `train_cirrus_v1.cpp` | active |
| Fog multiple scattering + 6-period spectral | 16→32×2→8 | 1,864 / 3.7 KB | fog multiple scattering, sun tinting, cool/warm ambient | own MC slab; v4 spectral weights | active |
| Full-spectrum neural sky | 16→32×2→8 | 1,864 / 3.7 KB | sun/moon colour temperature, zodiacal light, airglow | `train_sky_v1.cpp`; Dynamic weights 3.7 KB | active |
| Auto-exposure residual (single thread) | 16→16→16→4 | 612 / 1.2 KB | key-value residual correction on the histogram meter | `train_ae_v1.cpp` | active |
| Water caustic resolve | 16→16→16→4 | 612 / 1.2 KB | denoise + temporal resolve of caustic photon splats | `train_caustic_resolve_v1.cpp` | active |
| Water-volume multiple scattering | 16→32×2→4 | 1,732 / 3.5 KB | 3D LUT for underwater direct and ambient multiple scattering | `train_water_ms_v1.cpp` | active |
| NRC-LOD | 24→24→24→8 + hash tables | 1,304 weights (FP32 SSBO, ~69 KB with tables) | neural radiance cache for the built-in far-field LOD, trained on-GPU (train → Adam → infer) | live RT GI frames | gated with built-in LOD (on by default) |

Notes:

- Inference uses no function-local arrays, and nothing in the backend or shaders references PyTorch, ONNX, TensorRT, the CUDA runtime, or `VK_NV_cooperative_vector` (the latter is a planned direction only).
- The "online residual" passes (`cloud_online_residual.comp` / `fog_online_residual.comp`) cast a few 2-bounce delta-tracking rays per frame, compare them against the **frozen** MLP, and accumulate the difference into 3D residual grids by EMA. They perform **no backpropagation** and update no weights.
- Dynamic-sky mode (`dynamicSkyCloudMode=1`) carries its own Dynamic weight set (cloud froxel / weather / sky); `CloudNeuralMsWeights.h` is an archived header outside the runtime.
- Offline trainers live in `tools/neural_cloud_ms/` (a standalone CMake project not built with the mod); hold-out metrics (R² / RMSE / PSNR etc.) are recorded in the weight headers.

### Notable techniques

Only what actually runs (switchable items that ship off are marked; every row maps to code):

| Technique | Approach | Where |
|---|---|---|
| Translucent caustics (Standard, analytic) | screen-driven analytic cubic reverse light paths (O(visible pixels), independent of glass count) with exact TIR hollow-shadow carving; zero photon splats, zero atomics, zero temporal lag | `translucent_caustic_analytic.comp`; `translucent_caustic_receiver.glsl` |
| Translucent caustics (Hardcore, neural SMS) | 12-hop glass↔air branching plus 2-bounce photon splat / prep / resolve; photon differentials with shared-path dispersion, three-band refraction, full-colour block-area-light paths, RR phase reconstruction | `translucent_caustic_neural_sms.comp`, `translucent_caustic_prep.comp`, `translucent_caustic_splat.comp`, `translucent_caustic_resolve.comp` |
| Glass optics composite | finite-footprint refraction / roughness spread (Frost filter) and volume compositing; exact conductor Fresnel (PBRT/Filament, with extinction k), water film / clearcoat, SSS dispersion, glass volume scattering | `glass_optics.comp`, `rgen_glass_detail.glsl`, `rgen_glass_primary.glsl` |
| Pure-mirror PSR | dry metals (metal code ≥230, dry roughness ≤0.003) take the deterministic mirror direction and unfold across consecutive mirrors, keeping the first non-mirror hit; virtual-image depth / MV fed to RR through the guide relax | `rgen_glossy.glsl`, `rr_guide_relax.comp`; `docs/decisions/mirror-psr.md` |
| Hillaire 2020 + UDS dynamic sky | transmission / multiple-scattering HIL LUTs + 3D aerial-perspective LUT + UE5 UDS dataset (unified 4-LUT, 6-period neural sky, ozone-complementary twilight, Milky Way band); sun disk rebuilt from UDS cubic radial gradients + 62% per-channel limb darkening | `sky_hil_transmittance.comp`, `sky_hil_multiscatter.comp`, `sky_aerial_lut.comp`, `sky_dynamic_atmo_common.glsl`, `sky_atmosphere.comp` |
| Lunar surface and continuous phases | NASA SVS CGI Moon Kit (LROC colour + LOLA elevation) orthographically baked to 6 brightness/slope levels, 192000-tick phase cycle; front-face normal + sun direction + terrain slope shading | `rt_test.rmiss`, `star_map_common.glsl`, `tools/BakeLunarAtlas.java` |
| End-dimension planetary sky | JPL approximate ephemerides for eight planets + NASA SVS Deep Star Maps 2020 + an 8K procedural Uranus atlas (dual-window wind advection, cyclonic storms, vortex-wall lightning, ring optical depth, low-orbit cloud-top detail with attitude reprojection) | `EndBelt.h`, `end_sky_common.glsl`, `tools/BakeIceGiant.java` |
| Light Grid | 32,000 cells × 32 slots alias table (`cellMeta` / `aliasWords` / `slots`); exact UBO global luminance upper bound + section-level instant prune (bit-identical); 4-frame slices / double-buffer atomic swap | `vpt_light_grid_build.comp`, `Vli.cpp`, `local_light_grid_common.glsl` |
| Single-wave-centre directional wake | HPWater-style 4-neighbour damped wave equation + Gaussian single wave centre; bow/stern push oriented by player velocity (centre depression, side bulges); entity/boat wakes, shore reflection, rain ripples and puddles | `water_sim.comp`, `WaterEntityWakes.java`, `water_wave_field.glsl` |
| Near-ground rain-mist field | 128² × double-bank world-snapped grid, 16-block near integral + far analytic integral; canopy/roof edges feathered by distance to the nearest rejected cell; density blend rather than height blend | `rain_ground.comp`, `rain_ground_integrate.glsl`, `rain_ground_far.glsl` |
| Lava flow field | integer-lattice periodic gradient flow (6 octaves, analytic derivatives, no sampling offset) baked into a flow texture, advected in world space for top and side faces | `lava_flow.comp`, `lava.glsl`, `LavaFlow.cpp` |
| 4-state OMM | grass / bushes / leaves classified at a 26/255 alpha cutoff into opaque/transparent micromaps instead of per-pixel any-hit; leaves get cutout + solid dual instances | `As.cpp`; `OmmCutoutClassifier.java`; `WorldGeometry.cpp` |
| BC7 dual-mode atlases | opaque blocks in Mode 1 (lossless alpha), mixed-alpha specular blocks in Mode 5 (independent 8-bit alpha endpoint) | `Textures.cpp` |
| FFT swell + slope caustics | 512² Phillips swell plus a 512² shallow-water interaction field (30 Hz); caustics derived from a 1024²/8-mip slope map; 4 wave modes (Classic vanilla / HPWater liquid / Physical spectrum / Silk flow, `waterFftWaveShape=0`) + wave-blend + wind-aligned ripples + calibration / strength / length / direction / crest-sharpness knobs | `water_fft_common.glsl`; `water_sim.comp`; `water_wave_field.glsl` |
| SHaRC | NVIDIA Spatially Hashed Radiance Cache v1.8.3, 44 B/element, update / query / resolve | `Sharc.cpp` |
| Froxel volumetric scattering | 128–384 × 72–216 × 64 froxels at 4× downscale; ray-query sun/moon visibility plus Light Grid neighbour injection | `fog_froxel_density.comp`, `fog_froxel_light.comp`, `Clouds.cpp` |
| FP16 micro-MLPs | 612–6,212 params, 1.2–12.4 KB packed FP16 (QAT), fully unrolled `vec4` inference from a device-local UBO; 11 networks in total | `*_Weights.h`; `*_mlp_common.glsl` |
| VolReSTIR zero-spill | scalar single-pass weighted-reservoir sampling (WRS) removes all 9 local-memory spills (`fnArr` 7/2 → 0/0) while preserving expected weights and light selection exactly | `vol_restir.comp`, `vol_restir_spatial.comp` |
| ReSTIR DI (direct light, optional) | RTXDI-style temporal reservoir: single-frame RIS/WRS initial candidate → reprojection + light identity validation + history-length-4 WRS merge + one visibility ray; `vpt_restir_spatial.comp` performs one-pass streaming Pairwise MIS spatial reuse (10 local spill arrays removed, `funcArr` 10 → 0; sparse-active-mask early exit; one-entry section page memo; 20/14 px RR-friendly disc with roughness/metallic compatibility guard; exact Smith-GGX correlated visibility and scalar x⁵ Fresnel); `vpt_restir_inactive_carry.comp` runs a zero-ray carry concurrently with K2-Loc-NEE, which now launches only the ~30% active sparse pixels (~3.3× fewer RT threads). Enabled with `directLightMode=1`; 0 = single-frame RIS | `rt_test.rgen` (`evaluateVPTDirectLightReservoirTail`); `vpt_restir_spatial.comp`; `vpt_restir_inactive_carry.comp`; `Settings.cpp` |
| Single-pass display post | SDR / HDR share `rr_display_post.comp`: 7 tonemap curves + white-balance CAT + gamut compression + triangular dither + RCAS + exposure/grading frame cache | `rr_display_post.comp`, `post_display_common.glsl` |
| Camera FX pass | depth of field, motion blur, chromatic aberration, heat haze, wet lens, lens flare/dirt, film grain (8 sliders, 0 = whole pass skipped) | `rr_camera_fx.comp` |
| Neural auto-exposure | log-luminance histogram + 1×1 adaptation frame + 16→16→16→4 residual MLP; exposure strength enters the AE feedback loop | `rr_ae_adapt.comp`, `ae_neural_mlp_common.glsl` |
| Lagarde specular occlusion | analytic specular occlusion from RTAO instead of roughness fudging | `rgen_pbr_eval.glsl` |
| ACES2 3D shaper LUT | 65³ RGBA16F LUT baked on the first frame; one trilinear fetch at runtime | `PostFx.cpp`; `aces2_bake_lut.comp` |
| GGX VNDF sampling | visible-normal-distribution sampling with correlated Smith G2, shared by specular and diffuse bounces | `rgen_main_body.glsl`; `rgen_glossy.glsl` |
| Compact dispatch | each leg dispatches over an active-pixel list; mega compact fills five leg slots from one 16×16 pass | `vpt_k2_mega_compact.comp`; `vpt_k2loc_compact.comp`; `vpt_sharc_compact.comp`; `vpt_sparse_compact.comp` |
| Ray-query shadow maps | 256² near, 1024² far over 384 blocks, 512² terrain height — generated by ray query, not a raster shadow map | `Shadow.cpp` |
| Split RT legs + material reuse | K1/K2 split; K2 re-resolves materials from the primary hit identity snapshot and compiles out unused material code | `Settings.cpp`; `rgen_k2_material_inline.glsl` |
| Cloud v5 dual-speed march | fine/coarse steps at 2.8×, midpoint interval sampling with IGN jitter, 3D history reprojection | `volumetric_clouds_v5.comp`; `Clouds.cpp` |

### World, materials, water, clouds, light

- **Geometry and acceleration structures**: 16³ sections; vertices are either generic 48 B or packed 32 B; one BLAS per section with one TLAS instance each, and leaves are split into cutout + solid instances. Cutout grass, bushes and leaves use 4-state OMMs (26/255 alpha cutoff) instead of per-pixel any-hit; the translucent slime shell uses its own dynamic layer and alpha hit record; mod lamps write emitter boxes 1–15 from baked models; lava and End surfaces carry their own material tags. Static terrain/water/alpha sections allow BLAS compaction; dynamic entity, player, particle and hand BLASes keep refit.
- **Materials**: three BC7 atlases (diffuse / normal / specular; opaque blocks in Mode 1, mixed-alpha specular blocks in Mode 5 with an independent 8-bit alpha endpoint), LabPBR 1.3 `_n`/`_s` channels, POM at 32–96 steps with self-shadowing, emissive, Smith-GGX specular and Lagarde specular occlusion; glass has its own blue-noise buffer, compute blend chain, rough-refraction Frost filter and volume scattering; exact conductor Fresnel, clearcoat water film (smoothness > 0.78, F0 < 0.08, non-porous), LabPBR `_s.B` porosity and a rainy double water film; SSS dispersion (`pow(albedo, vec3(0.25,0.40,0.55))`).
- **Water**: a 512² FFT Phillips swell plus a 512² shallow-water interaction field (HPWater-style single wave centre, player directional wake, entity/boat wakes, shore reflection, rain ripples; 30 Hz), with a 48×48 biome water-color/mask texture; 4 wave modes (Classic vanilla / HPWater liquid / Physical spectrum / Silk flow) + wave-blend + wind-aligned ripple normals + calibration / strength / length / direction / crest-sharpness knobs + irregular puddles; caustics are a 1024² FFT-slope-derived map (the legacy wavefront caustic pass is compiled out); transmission steps are distance-tiered 4/3/1 with false-TIR protection, underwater scattering, a water-volume LUT and neural multiple scattering.
- **Clouds**: a 512² weather map and 256² cloud shadow map; v5 dual-speed adaptive marching (up to 64/82/104 steps) at 0.5× display resolution with 3D history reprojection, then neural light-field / resolve / super-resolution; with `dynamicSkyCloudMode=1` it runs on the UE5-UDS-aligned dynamic sky data (formation / cell / 2D pack / profile `.bin` files; two cloud tiers + high-altitude cirrus ice halo + crepuscular rays / virga).
- **Fog and volumetric light**: froxel grid 128–384 × 72–216 × 64 (4× downscaled), sun/moon visibility by ray query, local lights injected from the Light Grid; the standalone air god-ray march is retired, while underwater shafts remain; Volumetric ReSTIR handles local-light air scattering; rainy weather adds the near-ground rain-mist field (128² double-bank) plus far analytic mist.
- **Lighting**: the Light Grid holds 40×20×40 cells × 32 slots (4-block cells, ±80 horizontal / ±40 vertical) and VLI voxelizes section emitters and mod-lamp boxes into it; Volumetric ReSTIR ships **on** (`volumetricRestir=1`); direct light has an optional temporal ReSTIR DI (`directLightMode=1`, coupled with sparse rendering); sun shadows are fully ray-query computed maps (256² near, 1024² far over a 384-block extent, 512² terrain height) rather than raster shadow maps; the sky uses the Hillaire 2020 four-LUT model (the Bruneton precomputed LUT was removed) plus UDS dynamic data, with a UDS sun disk, continuous lunar surface phases, star map, Milky Way band and aurora.
- **Weather and entities**: rain wall, eave drips and intermittent water streams, block-side droplets / short streaks, snow; mobs, players, first-person hands, the translucent slime shell, particles, dropped items/item frames/held items and block-break overlays all have ray-traced representations with their own instance masks.

### Far-field LOD

- **Distant Horizons** (optional, detected at runtime, ≥3.3.0): the main path samples DH's own rendered color/depth textures; its mesh record stream only feeds the disabled G-buffer pass and never enters the TLAS.
- **Voxy** (optional, loaded reflectively): far chunks enter our own BLAS/TLAS as pseudo-sections in a reserved Y band and **are ray traced**.
- **Built-in NativeLod** (on by default: `builtinLodEnabled=true`, 256 chunks, quality 4, neural mode 3): a hardware raster graphics pipeline (8 B per quad, 5 LOD levels) over a 3D voxel source; the NRC-LOD cache attaches to this path (on-GPU train → Adam → infer).
- **Far-field voxel ray tracing (Phase 1 in progress, not a default path yet)**: `OrionLodBrickBuilder.java` is in the tree — hollow 8³ surface bricks (16 B metadata + 64 B occupancy mask + 4 B per surface voxel), planned to traverse a separate `FarLodTLAS` through hardware AABB tests plus a register-local 64-bit mask DDA, without polluting the near-field main TLAS.

### Measured performance

| Item | Condition |
|---|---|
| GPU | NVIDIA RTX 4070 Laptop |
| Resolution | 2122 × 1200 |
| Render distance | 16 chunks |
| Frame Generation | off (raw FPS) |
| Raw frame rate | **220 FPS** |

Scope: the table lists only the conditions confirmed at measurement time; the DLSS-RR preset, scene and remaining quality settings were not recorded — see the measurement environment. Frame rate varies with scene, weather and settings and is not a promise across configurations.

Additional measurement on 2026-12-20 (same RTX 4070 Laptop, internal render 707×400 → DLSS-RR output 2122×1200, GPU timestamps from `run/rt_debug.log`):

| Item | Value |
|---|---|
| Outdoor full-frame median | 8.03 ms (pre-optimisation baseline; cloud 3.37 ms, sdr 0.35–0.57 ms, sky 0.18–0.30 ms) |
| After the lossless optimisation bundle | sky 0.162 → 0.136 ms; K1 primary 0.512 → 0.336 ms (28,933-light stress scene Max 13.28 → 3.30 ms); cloud march 0.664 → 0.637 ms; cloud resolve 0.385 → 0.353 ms |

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

Produces `build/libs/orion-*.jar` and `build/distributions/orion-*.zip` (the release layout with `mods/` and `shaders/`). `processResources` runs `verifyBundledNatives` (requires `rtx_backend.dll` under `natives/windows/`) and `verifyBundledShaders` (all 184 runtime shader resources must exist in `src/main/resources/shaders/`: 177 `.spv`, 3 UDS cloud-data `.bin`, 2 `.r8` and 2 `.rgba8` noise tables). `distZip` prefers `run/shaders/` when it is complete and otherwise falls back to `src/main/resources/shaders/`, so a fresh clone needs no manual setup.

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

- Settings are one hub page plus 6 main content pages (Performance & upscaling, Sky & celestial, Volumetric clouds, Weather & fog, Water & materials, Post-processing) and 7 advanced sub-pages (Advanced performance, Atmosphere & moonlight, Cirrus & dynamics, Fog & precipitation detail, Waves/materials/lighting, Grading presets & colour grading, Experimental & debug), persisted to `config/rtx-settings.json`; shipped defaults live in `src/main/resources/rtx-settings.default.json` (328 keys).
- More than **300** `ORION_*` switches (compile-time macros and environment variables, 333 unique identifiers) gate budgets, diagnostics and A/B rollbacks; the common ones are documented in [`docs/env-switches.md`](docs/env-switches.md).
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
tools/                  offline asset bakers (BakeLunarAtlas / BakeIceGiant etc.)
rust/orion-farfield/    far-field Rust cdylib
docs/               env switches, decision records, handoffs, benchmarking
ci/                 shader parity check script
```

> The mod id is `orion`; the Java packages still use the template namespace `com.example`.

### License

See [open provenance questions](SOURCE_GAPS.md) and [third-party notices](THIRD_PARTY_NOTICES.md). Orion's wave shader adapts Seascape by Alexander Alekseev (TDM) under [CC BY-NC-SA 3.0](https://creativecommons.org/licenses/by-nc-sa/3.0/).

Orion's own code and assets are released under the **MIT License** — see [LICENSE](LICENSE).

Redistributed third-party components keep their own licenses; full texts are in [`licenses/`](licenses), summarized in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md): NVIDIA RTX SDK binaries (DLSS / DLSS-RR / DLSS-G / DeepDVC / Reflex / Streamline), NRD and OMM (supplied at build time), Distant Horizons (LGPL-3.0, optional and not packaged), Dear ImGui (MIT), SHaRC (NVIDIA), tyndall-clouds (MIT), psrdnoise2 (MIT), Lorc snowflake icons (CC BY 3.0), the ACES 2.0 CTL numeric tables (Apache-2.0), and Solar System Scope planet/sky textures (CC BY 4.0); lunar material comes from NASA SVS CGI Moon Kit (LROC / LOLA), the star map and outer-planet atlases from NASA SVS (NASA media usage guidelines), and planetary orbits from JPL approximate ephemerides.

### Trademarks and disclaimer

DLSS, Reflex, RTX and NVIDIA are trademarks of NVIDIA Corporation. Minecraft is a trademark of Mojang Studios. This project is **not affiliated with, endorsed by, or sponsored by** NVIDIA, Mojang, Microsoft or the Fabric project.
