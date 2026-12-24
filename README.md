# Orion

**Minecraft 实时路径追踪渲染器** · Real-time path-traced renderer for Minecraft

[简体中文](#简体中文) · [English](#english)

| | |
|---|---|
| Mod | Fabric 模组（Minecraft 26.3、Fabric Loader ≥ 0.19.5、Java 25 字节码） |
| Native | 自研 Vulkan 光追后端 `rtx_backend.dll`（C++20，Windows x64，57 个正式源文件约 11.3 万行） |
| Reconstruction | NVIDIA DLSS Ray Reconstruction（默认）· NRD 4.18 Reblur · 关闭（1-spp 原始 RT 直出） |
| Shaders | 118 个 `.comp` + 116 个 `.glsl` + 11 条 RT 腿；运行时资源 195 项（188 个 `.spv` + 3 个 UDS `.bin` + 4 张噪声表，构建期自动校验） |
| Status | alpha（当前构建 `alpha-0.69`）· 仅 Windows x64 + NVIDIA RTX |
| Measured | RTX 4070 Laptop · 输出 2122×1200 · 16 chunks · 220 raw FPS（帧生成关闭）；重灯城市整帧均值 8.33 ms（RT 调度 707×376） |

---

## 简体中文

### 概览

Orion 用一条自建的实时光线追踪管线替换 Minecraft 的地形与实体绘制：Java 侧的 Fabric 模组只负责接管客户端渲染与采集几何（区块、实体、粒子、手部、雨檐），C++ 侧的 Vulkan 后端负责建加速结构、发射光线、重建与输出画面，**全部着色与物理计算都在 GLSL 里**。近场地形段（16×16×16）、实体、第一人称手部、粒子、Voxy 远景各有 BLAS 并汇入同一个 TLAS；水面、体积云/雾、太阳阴影、半透明焦散、自动曝光、泛光、镜头效果与显示后处理由 Compute / 少量 RT 腿完成；原版 HUD/GUI 仍由客户端光栅化后叠加。

它不是「照抄一套开源光追 mod」的工程。下面这些技术是**只在 Orion 里能看到的组合**：

- **11 个纯 GLSL 自训练微型神经网络**（无 PyTorch / ONNX / TensorRT / CUDA 运行时，FP16 QAT 权重常驻 UBO，展开 `vec4` 寄存器推断），其中包括云 froxel 在线残差、**NRC-LOD 在 GPU 上 train→Adam→infer 的在线训练**；
- **半透明介质焦散双档**：标准档是屏幕驱动的解析立方体逆光路（零光子 splat、零原子加、零时域延迟），硬核档是 12 跳光谱光路 + 2×2 LM Shooting SMS 的有限视差镜像；
- **玻璃光学全链路**：精确导体 Fresnel（含复折射率 n、k）、清漆/雨湿膜双瓣、解析 TIR 运动矢量、K2 handoff 把镜面虚像与吞吐上送 DLSS-RR；
- **Hillaire 2020 四 LUT 大气 + UE5 UDS 对齐的动态天空**，加上 NASA CGI Moon Kit 连续月相、JPL 1800–2050 近似星历的末地行星天空与 8K 程序化天王星图集；
- **水面「仿真 → 波面 → 光学 → 焦散」完整链路**：512² FFT 双海谱 + 512² 浅水波动方程交互场（30 Hz）+ 单波心定向尾流 + 1024² 光子泼溅焦散图 + 神经 MLP resolve + 32×32×16 神经水体多散射 LUT；
- **一整套面向路径追踪的 GI / 采样体系**：SHaRC 哈希辐射缓存 + 8 跳多弹射 GI + 32,000 格 × 32 槽 Vose alias Light Grid + RTXDI 式 ReSTIR DI（可选）+ VolReSTIR（纯标量 WRS，零局部数组）+ Voxel-SHaRC 纯 Compute 中远场 GI + STGI 时空去调制 GI 重采样；
- **为 11 万行级路径追踪管线准备的 RT 工程**：K1/K2 分腿与 K2 四级劈分、`VK_KHR_deferred_host_operations` 异步编译（同步要 8–17 分钟 → 每帧几十 ms）、258 MB 持久化管线缓存、零函数局部数组编译门禁。

### 技术亮点 Top 10（首页放大版）

| # | 技术 | 一句话做法 | 为什么含金量高 | 入口 |
|---|---|---|---|---|
| 1 | 纯 GLSL 自训练神经网络栈 | 11 个现役 MLP，616–6,216 参数，1.2–12 KB 级 FP16 QAT 权重常驻 UBO；云/雾在线残差用 2-bounce 射线对照冻结权重做 EMA，不做反向传播 | 没有任何 ML 运行时依赖；NRC-LOD 甚至把 train + Adam 写进 Compute 在 GPU 上在线训练 | `*_Weights.h`、`*_mlp_common.glsl`、`lod_neural_{train,adam,infer}.comp` |
| 2 | 半透明介质焦散双档 | 标准档：屏幕驱动解析立方体逆光路（5 条光路，含冰 90° 棱镜 η=1.309）+ 精确 TIR 空心阴影雕刻；硬核档：12 跳三波长 Snell/TIR + 2×2 LM shooting SMS 有限视差镜像 + 64×36 tile 掩码 + ≤125 透镜 AABB | 与玻璃数量无关的 O(可见像素) 解析解；硬核档确定性、世界锁定、零抖动 | `translucent_caustic_analytic.comp`、`translucent_caustic_neural_sms.comp`、`Sharc.cpp` |
| 3 | 玻璃光学与解析 TIR 运动矢量 | 8 种金属完整复折射率 n、k 的导体 Fresnel；清漆/雨湿膜双瓣；平行平板 3 步 Newton、双面 4×4 线性系统 2 步 Newton、Householder 展开的解析 MV；K2 handoff 上送虚像深度/法线/吞吐 | DLSS-RR 拿到的是几何推出来的折射运动矢量，而不是屏幕空间近似 | `rgen_pbr_eval.glsl`、`rgen_glass_primary.glsl`、`glass_optics.comp`、`rr_guide_relax.comp` |
| 4 | Hillaire 2020 四 LUT 大气 + UDS 动态天空 | 透过率 256×64（40 步）+ 多次散射 32×32 + 天空视图 256×128（32 步）+ 3D 空气透视 32×32×32；UDS formation 256×256×128 RGBA8（32 MiB）/ cells 128³（8 MiB）/ 2D pack 1024²（4 MiB） | 比只做透过率 LUT 的常见实现完整；Bruneton 预计算已从运行时移除 | `sky_hil_*.comp`、`sky_aerial_lut.comp`、`sky_atmosphere.comp`、`uds/*.bin` |
| 5 | 水面全链路 | 512² FFT Phillips + JONSWAP/TMA 双海谱（两瓦片 32 m / 16 m、10 级坡度 mip、约 40 dispatch/帧、30 Hz）+ 512² 浅水波动方程（覆盖 48 格、格距 0.09375 m、岸线非齐次 Neumann、30 Hz）+ 单波心定向尾流 + 9×12 弹道浪花 | 浪潮有物理统计谱与非线性交互场，不是贴图滚动；焦散与水下散射共用同一套光学 | `water_fft_common.glsl`、`water_sim.comp`、`water_wave_field.glsl`、`crest_spray.glsl` |
| 6 | 水面焦散图 + 神经 resolve | 1024²×1 层世界空间规则网格，按桶原子累加光子（替代 1/\|det\| 尖峰），5×5 高斯 resolve + 软膝（knee 2 / ceil 6），8 级 mip；16→16→16→4 MLP 输出锐度/脊线/槽底/HDR 权重（Hold-out R² 0.9813）；RGB 三采样 IOR 1.3315 / 1.3335 / 1.3365 | 焦散来自真实光子落点，且用学习到的解析权重压住散粒噪声 | `water_caustic_map.comp`、`water_caustic_resolve.comp`、`water_caustic_mlp_common.glsl`、`rgen_water_caustics.glsl` |
| 7 | GI / 采样体系 | SHaRC（44 B/entry，2²⁰ 条 ≈ 46.1 MB，update 0.18–0.30 ms）+ 8 跳 GI + VPT Light Grid（32,000 格 × 32 槽 Vose alias 表）+ RTXDI 式 ReSTIR DI（历史长度 4 / 20·14 px 空间复用 / 零射线 carry）+ VolReSTIR 标量 WRS（9 处局部数组清零）+ Voxel-SHaRC 纯 Compute 中远场 GI + STGI 2×–4× 分层抽稀重采样 | 时域、空域、体积、体素、去调制重采样五种复用全部自研打通，且彼此有能量守恒与守卫 | `Sharc.cpp`、`vpt_light_grid_build.comp`、`vpt_restir_*.comp`、`vol_restir*.comp`、`k2i_voxel_sharc.comp`、`k2i_stgi_resolve.comp` |
| 8 | RT 调度与冷编工程 | K1/K2 分腿 + K2 四级劈分（单腿冷编 26.3 min → K2I 91.8 s）；SBT 5 组命中记录 + callable 材质；紧凑像素列表派发；单队列 Concurrent Wave-Graph 让云/雾与 K2 三波次真并行；异步 RT 管线编译 | 把巨型路径追踪单元切成独立编译、独立派发、可独立回退的小单元，改着色器不再窗口假死 | `Frame.cpp`、`RtPipelineAsync.cpp`、`RtPipeline.cpp`、`Sharc.cpp`、`vpt_k2_mega_compact.comp` |
| 9 | 加速结构与远景真光追 | 段级 BLAS + 2×4×2 段 Region BLAS 合并引擎（零拷贝、硬件 compaction、~2,400 实例压到 ~350–500）+ 4-state OMM + FarVoxelRt 独立 TLAS（64 MB 有界 BLAS 池、400k×64 B BrickMask、26M×4 B VoxelMat）+ NativeLod 5 级光栅 LOD + NRC-LOD 在线训练 | 近场与远景两套加速结构互不污染；远景也吃硬件光追、真阴影与辐射缓存 | `Sections.cpp`、`WorldGeometry.cpp`、`As.cpp`、`FarVoxelRt.cpp`、`NativeLod.cpp` |
| 10 | 显示后处理与色彩管理 | ACES2 65³ 3D shaper LUT 首帧烘焙（8-bit sRGB 平均误差 0.065/255）；7 档 tonemap；SDR/HDR10 共用 `rr_display_post.comp` 单 pass（白平衡 CAT、色域压缩、抖动、RCAS 融合）；神经自动曝光 + 局部 tonemap MLP；DisplayConfig API v2 探测真 HDR | 官方 shaper 烘焙而非曲线拟合；RCAS 与显示后处理合成一趟，HDR 路径出厂即带门控 | `aces2_bake_lut.comp`、`PostFx.cpp`、`rr_display_post.comp`、`rr_local_tonemap.comp`、`DisplayHdr.cpp` |

### 技术架构

三层职责边界清晰：

- **Java（Fabric 模组，`src/client/java`，161 个文件约 5.07 万行，80+ mixin 条目）**：不做着色。`VulkanBackendMixin` 为原版 Vulkan 后端补上 RT 管线 / 加速结构 / ray-query 特性；`TerrainTakeover` 与各阶段 mixin 取消原版地形、实体的光栅提交；`SectionCompilerMixin`、`EntityRtCapture`、`ParticleRtCapture` 把段、实体（含史莱姆半透明外壳）、粒子、手部、雨檐滴水/水线、方块破坏覆盖层写成上传批次；`WaterEntityWakes` 采集实体/船的水面接触，`ModLampShapes` 从烘焙模型识别模组灯具包围盒；`OrionLodManager` / `OrionVoxelLodMesher` / `OrionLodBrickBuilder` 负责远景 LOD；`RTXSettingsScreen` 负责 6 主页 + 7 子页设置与持久化。**零拷贝静态实体缓存**（8 个独立静态实体 BLAS 桶 + `double` 世界键 + Indigo `MeshImpl` 内容哈希）让展示框/家具等静态物品的命中率达 98%–99.9%。后端交回图像后，HUD/GUI 仍由客户端光栅叠加。
- **C++（`rtx_backend.dll`，`cpp/backend`，57 个正式源文件约 11.3 万行）**：拥有 Vulkan 设备 / 队列 / 交换链、BLAS/TLAS、描述符、管线缓存与整帧录制（`Frame.cpp` `recordFrameCommand`）；只消费 JNI 上传的缓冲区，不依赖 Minecraft 类型；pass 顺序、屏障、GPU 时间戳与 A/B 消融都在这一层。持有 13 个头文件形态的神经网络权重（`*NeuralWeights*.h`，含 Dynamic 权重集）。
- **着色器（`cpp/shaders`）**：RT 腿（`.rgen/.rchit/.rahit/.rmiss`）与 Compute（`.comp`）承担材质、光照、云、雾、水、半透明焦散、天气与后处理的全部数学；C++ 侧加载 SPV 并按编译期宏选变体。RT 与核心 Compute 遵守**零函数局部数组**红线（`spirv-dis` 审计 `fnArr=0`，已固化进部署脚本与 CI）。

整帧顺序（`Frame.cpp` 录制序，缩略；Wave 并发以当前默认开关为准）：

```
Java：注入 RT 特性 → 取消原版地形光栅 → 捕获段/实体/粒子/手部/雨檐 → JNI 上传
                              │
C++ recordFrameCommand()      ▼
 ① 段表/角色/LOD 缓冲脏区间同步 (T) · 动态光上传 (T) · Region BLAS 脏区维护 / TLAS 校核
 ② VLI 页更新 + Light Grid 建格 (C，4 帧交错 / 双缓冲原子交换；密灯城区 128 切片消峰)
 ③ 水体仿真（浅水场 + 尾流 + 雨滴涟漪，30 Hz）→ FFT → 焦散图 · 水体体积 LUT (C)
 ④ 云 prepass (C) · 远场太阳阴影 (C)
 ⑤ [可选] DH G-buffer (C，出厂关) · NativeLod (G，默认开) + NRC-LOD 在线 train→Adam→infer (C)
    · FarVoxelRt 远景 Brick 建/压/夜光网格 (C，独立 TLAS)
 ⑥ SHaRC update (RT)
 ⑦ 天空 LUT (C) · 体积 ReSTIR (C) · 稀疏掩码 / 玻璃准备 (C) · 地面雨雾场 (C)
 ⑧ K1 主射线 (RT) → rchit 材质求值 → K1 玻璃腿 (RT)
    Wave 1：Clouds-March ∥ Fog-Froxel-Density ∥ K2-SunB(内联 Compute rayQuery 快路) ∥ K2-Loc-Glossy ∥ SHaRC-Update
    Wave 2：Clouds-Resolve ∥ Fog-Froxel-Light ∥ K2-Loc-NEE(内联 Compute rayQuery 快路) ∥ ReSTIR-InactiveCarry
    Wave 3：Fog-Froxel-Composite ∥ K2-I-Trace(近场 <24m) ∥ Voxel-SHaRC(中远场纯 Compute GI) ∥ ReSTIR-Spatial
    ReSTIR DI 时域 reservoir tail 仅 directLightMode=1 启用
 ⑨ 半透明焦散（标准档解析 / 硬核档 12 跳 SMS）(C) · STGI 时空去调制 GI 重采样 (C)
    · K2-I compose (C) · 玻璃 alpha 混合 / 玻璃光学合成 (C) · SHaRC resolve (C)
 ⑩ 体积云 raymarch + resolve/composite (C) · 体积雾屏幕合成 (C)
 ⑪ NRD 全屏降噪（仅 NRD 档）(C) · RR guide relax (C) → DLSS-RR (Streamline)
 ⑫ 远云带合成 (C) → AE adapt/histogram (C) → Bloom (C) → 镜头效果 (C) → 显示后处理 (C)
 ⑬ Blit (T) → Present（FG 门控，出厂关）
Java：MC GUI / HUD 光栅叠加
```

图例：RT = 光线追踪管线，C = Compute，T = Transfer/Blit，G = 图形光栅。

### 渲染管线

- **硬件光追主干与分腿**：主射线 K1（落点身份 + 运动矢量）与 K1 玻璃腿分离；K2 再拆 SunA / SunB / Loc-NEE / Loc-Glossy / I-trace / I-compose 等约 8 条腿，分腿后 trace −0.74 ms（−7.9%），165/165 窗口位图一致。各腿按活跃像素紧凑列表派发（`vpt_k2_mega_compact.comp` 一次 16×16 填齐 5 个腿槽）；SBT 5 组命中记录（opaque / OMM / alpha / water / entity，另加 raygen / miss）+ Vulkan callable 材质（借用既有落点槽 `ptLandingRecords` 回传，不新增绑定）；SER 变体由 `serEnabled` 控制；未用到的材质代码在 K2 里被编译裁掉（`rgen_k2_material_inline.glsl`）。
- **K2 四级劈分与异步编译**：K2D→K2I→三发→四发→SUNA/SUNB 再劈只切编译单元、总工作量不变，单腿冷编 26.3 min 压到 K2I 91.8 s，避免驱动内存 OOM（`Settings.cpp`，`ORION_K2_SPLIT*` 可回退）；`VK_KHR_deferred_host_operations` 让建管线立即返回、每帧 `vkDeferredOperationJoinKHR` 做一片、完成后原子切换 SBT，同步编译的 519,772–1,064,060 ms（8m40s–17m44s）阻塞变成每帧几十 ms；共享 `VkPipelineCache` 独立线程落盘（实测 270,665,995 B ≈ 258 MiB，192 ms）。
- **RT → Compute 内联快路**：历史 Nsight 抓帧证明 `rt_test_k2sunB.rgen` 大部分像素早已走 `rayQueryEXT`，却仍按完整 6 阶段 RT Pipeline 运行（`LMem 9.1%/8.4%`、`ActThr 9.5`）。Batch 1/2 把 K2-SunB 与 K2-Loc-NEE 直接从同一 `.rgen` 源码以 `-S comp` 编译成纯 Compute 快路，复用完全相同的数学；遇染色玻璃/非 OMM 镂空/雨天树叶 SSS 等边角像素经 `subgroupBallot` 追加回原 RT 腿补齐，做到**逐比特精确回退**，且 32 个既有 `.rgen.spv` 逐字节未变。
- **全局光照**：多弹射间接光（出厂 `giBounces=8`）；SHaRC 空间哈希辐射缓存（NVIDIA v1.8.3，44 B/entry = 8+16+16+4 B，默认指数 20 即 2²⁰ 条 ≈ 46.1 MB，update 目标样本 7,500，update/query/resolve 三段，`indirectMode=1` 默认开；它是辐射缓存，不是降噪器）；中远场由 `k2i_voxel_sharc.comp` 接管——2 级混合体素 DDA（4×4×4 位图 1 步跳过开放空气，`vliPagesBuffer` 烘焙的真实 RGB555 反照率）+ BDA 直查 SHaRC + 与 `rt_test_nocloud.rmiss` 逐位一致的天穹回退 + 严格能量守恒写入 `k2GiTraceImage`；GI 时域重投影（`ORION_GI_TEMPORAL`）默认关闭。
- **STGI 时空去调制重采样**：GI 按距离分层抽稀（≤4 m 贴身 100% 追踪，4–16 m 按帧奇偶 2× 抽稀，>16 m 按帧模 4 4× 抽稀；镜面/金属、玻璃/水、焦散、太阳软影不动），被抽稀像素以哨兵写入 `k2GiTraceImage.a`；`k2i_stgi_resolve.comp` 复用现有 `giTemporalHistoryImage0/1`（去调制辐照度 E + 历史样本权重 M）+ 4.8 MB 八面体法线/视深度 ping-pong 元数据，空间 8-tap 共面双边复用只读“非抽稀且实测追踪”的邻居，并以深度 ≤8%/6%、法线 dot ≥0.90/0.92、共面 ≤0.08 m 三重拒绝防漏光。
- **直接光采样**：VPT Light Grid 为 40×20×40 = 32,000 格 × 32 槽 (4 方块边长，覆盖 ±80 水平 / ±40 垂直)，VLI 把段内发光体素、材质包 RGB555 反照率与模组灯具包围盒注入网格，Vose alias 表让多灯 NEE 选灯 O(1)；构建 4 帧交错 + 双缓冲原子交换，密灯城区（>500 页 / >2,500 灯 / >40,000 发光体素）切片由 64 扩至 128 消除帧峰；可选 RTXDI 式 ReSTIR DI（`directLightMode=1`）做单帧 RIS → 重投影 + 灯身份验证 + 历史长度 4 的 WRS 合并 + 1 条可见性射线，`vpt_restir_spatial.comp` 单趟流式 Pairwise MIS 空间复用（10 处局部数组清零 `funcArr 10 → 0`，20/14 px RR 友好盘 + 粗糙度/金属度守卫 + 精确 Smith-GGX 相关可见性与标量 x⁵ Fresnel），`vpt_restir_inactive_carry.comp` 做零射线 carry，并发只跑约 30% 活跃像素的 K2-Loc-NEE（约 3.3× 更少 RT 线程）。出厂 `directLightMode=0` = 单帧 RIS。
- **体积 ReSTIR（出厂开，`volumetricRestir=1`）**：本地灯空气散射用纯标量单趟加权蓄水池采样（WRS），消除 9 处 Local Memory Spill（`fnArr 7/2 → 0/0`），精确保留期望权重与选灯分布。
- **体积光 / 雾**：froxel 网格三 pass（宽度 72–384、纵向 72–216、64 切片，4× 降采样；`fogEnabled=true`、`fogSteps=4`、`fogAmount=1.85`、`fogNeuralMsStrength=1.5`），太阳/月亮可见性走 ray-query，局部光从 Light Grid 邻域注入；独立空气 god-ray march 已退役，水下光柱与屏幕合成 `god_ray_composite.comp` 保留（`godRayEnabled=true`，16 步、4 遮挡采样、强度 1.75）；雨天另有近景地面雨雾场（128² 双 bank，覆盖 32×32 方块，四分之一方块格）。
- **半透明焦散与玻璃光学**：标准档 `translucent_caustic_analytic.comp`（强度 <1.5）屏幕驱动解析立方体逆光路，5 条光路含冰 90° 棱镜，精确 TIR 空心阴影雕刻，零光子 splat / 零原子加 / 零时域延迟；硬核档（强度 ≥1.5）`translucent_caustic_neural_sms.comp` 做 12 跳三波长 Snell/TIR 光谱光路、本地灯精确 2×2 LM shooting SMS 有限视差镜像、64×36 屏 tile 掩码、≤125 透镜 AABB 进共享内存 + rayQuery 前 slab 剔除（单批 160 行 × 16384 线程）；`glass_optics.comp` 在 compose 之后做有限足迹折射 / 粗糙扩散（Frost filter）、光谱移位、内部鬼影与稀疏钳制；`splat/prep/resolve` 为历史光子泼溅管线备份，不在默认派发路径。
- **纯镜面 PSR**：干金属（金属码 ≥230、干粗糙度 ≤0.003）走确定性镜面方向并沿连续镜面展开，累计镜面距离取首个非镜面命中，虚像法线/距离/反照经 RR guide 上送，约定见 `docs/decisions/mirror-psr.md`；UI「镜面弹射层数」已硬守卫为只作用于 `RT_HIT_OPAQUE` 非粒子命中，与玻璃/半透明解耦。
- **重建与超分**：三档降噪器——DLSS Ray Reconstruction（默认，`denoiserMode=0`，支持 RR 档位与自定义超分比例）、NRD 4.18 全屏 Reblur（1:1 原生分辨率 Diffuse/Specular 分离 + 残差旁路）、关闭（1-spp 原始 RT 直出后处理）；DLSS-SR 保留可选；Streamline 全特性接线（DLSS-SR / DLSS-D / DLSS-G / Reflex / PCL，动态加载 + 能力降级 + present 代理），DLSS-G 出厂关闭（`fgMultiplier=0`），Reflex 出厂开启 Boost（`reflexMode=2`）。`rr_guide_relax.comp`（16×16，13 绑定）把 G-buffer / 运动矢量 / 云残差 / 雾积分写入 RR 引导；玻璃 K2-I 保留 K1 深度与运动矢量（不得用 `volDist/volClip` 估算前层深度覆盖 `depthImage`，不得把 `frontMv` 回写 `dlssMotionImage`）。
- **后处理与色彩**：自动曝光（256 bin 对数亮度直方图，中心 × 天空/云加权，0.015 EV 死区 + 线性/指数混合，EV 钳制 −5.5…+3.0）→ 神经残差 MLP → 7 档 tonemap（0 Uchimura 宽肩 / 1 AgX / 2 Khronos PBR Neutral / 3 ACES filmic / 4 U2 / 5 Reinhard-Jodie / 6 ACES2，默认 **6**，65³ RGBA16F 3D LUT 首帧烘焙、sqrt 存储、362 条 cusp/色相）→ 色彩管理（Planckian + Bradford CAT 白平衡 2000–15000 K、HDR 纸白/峰值、色域压缩、三角抖动倍率 SDR ±0.5/255 与 HDR ±0.5/1023）→ 分级/饱和/对比/色轮 → gamma 或 PQ → RCAS（16×16，shared tile 18×18），全部融进单条 `rr_display_post.comp`（SDR 与 HDR10 共用，`PostDisplayUbo`）；`rr_camera_fx.comp` 有景深（16-tap Vogel + 前景保护）、运动模糊（8-tap IGN + 深度拒绝）、色差、热浪、雨镜、镜头光晕/污渍与胶片颗粒；`rr_local_tonemap.comp` 的 8→16→16→4 局部 tonemap MLP 在 1 个工作组评估 576 单元（标定 R² > 0.966）。HDR10（PQ/Rec.2020）输出经 `DisplayHdr.cpp`（DisplayConfig API v2 区分 WCG 与真 HDR）门控，出厂关闭。
- **天气与实体**：地面近景雨雾场、雨檐滴水与间歇水线（稳定种子竖直水线，延迟脱落后收细、分裂）、方块侧面雨滴/短流痕、雪墙、熔岩流场（整数格周期梯度流 6 层八度烘焙后世界空间平流，顶面/侧面不同投影）；生物、玩家、第一人称手部（`orion.handRt`，默认开）、史莱姆半透明外壳（独立动态层 + alpha 命中记录）、粒子、掉落物/展示框/手持物、破坏裂纹覆盖层都有对应的光追表示与实例掩码。

### 高含金量技术全表

下表只列在跑的代码（出厂关闭的开关项会注明），每一项都能对上源码。

#### A. 硬件光追管线与加速结构

| 技术 | 做法与关键数据 | 代码位置 |
|---|---|---|
| K1/K2 分腿 + 紧凑派发 | ~8 条 RT 腿按活跃像素列表派发；分腿后 trace −0.74 ms（−7.9%），165/165 窗口位图一致；mega compact 一次 16×16 填 5 个腿槽 | `Frame.cpp`、`vpt_k2_mega_compact.comp`、`vpt_k2loc_compact.comp`、`vpt_sharc_compact.comp`、`vpt_sparse_compact.comp` |
| K2 四级劈分 | K2D→K2I→三发→四发→SUNA/SUNB，只切编译单元；单腿冷编 26.3 min → K2I 91.8 s，避免驱动 OOM | `Settings.cpp`（`ORION_K2_SPLIT*` 可回退） |
| 异步 RT 管线编译 | `VK_KHR_deferred_host_operations`：建管线立即返回，每帧 join 一片，完成后原子切换 SBT，失败回滚；同步编译 519,772–1,064,060 ms → 每帧几十 ms | `RtPipelineAsync.cpp` |
| 持久化管线缓存 | 共享 `VkPipelineCache` 独立线程落盘：270,665,995 B（≈258 MiB），192 ms | `PipelineCache.cpp` |
| SBT 5 组 + callable 材质 | opaque / OMM / alpha / water / entity + raygen / miss；callable 借 `ptLandingRecords` 回传材质字段，不新增绑定与显存 | `RtPipeline.cpp`、`material_callable.glsl` |
| 单持久描述符集 + 6 槽环 | 全部 RT/Compute 腿共用一套描述符；FarVoxel 绑 binding 112..117 | `Frame.cpp`、`FarVoxelRt.cpp` |
| 段级 BLAS + TLAS | 16³ 段，每段一个 BLAS、每 BLAS 一个实例；顶点通用 48 B / 紧凑 32 B；树叶拆镂空 + 实体双实例；运行局实测实例 192（抓取段 6,745 / 采纳 5,610） | `Sections.cpp`、`WorldGeometry.cpp` |
| Region BLAS 合并引擎 | `2×4×2` 段（32×64×32 m）最多 16 几何体/Region，直接引用成员段已驻留显存的 `vertexAddress`（**零顶点拷贝**），~2,400+ 实例压到 ~350–500；专属槽区 `[196,608..262,143]`；`contentSerial` 校核 + 8 帧围栏退休；启用硬件 Compaction（预期回收 45%–55%，总显存帽 256 MB、每帧 ≤8 Region / ≤220k tri） | `OrionInternal.h`、`Sections.cpp`、`WorldGeometry.cpp`、`Frame.cpp`、`Cleanup.cpp`（`kREGION_BLAS_MERGE_OPT`） |
| BLAS Compaction / Refit 分流 + VRAM governor | 静态地形/水/alpha 段 compaction，动态实体/粒子/手部 refit；`[BLAS COMPACT]` 实测省 473.0 MB（S4）/ 159.2 MB（S6） | `Sections.cpp`、`As.cpp`、`Memory.cpp` |
| 4 态 OMM 镂空 | 草 / 灌木 / 树叶按 26/255 alpha cutoff 分类成不透明/透明微图替代逐像素 any-hit，约 1.1 MB/段（64 B/三角），设备不支持自动回退；树叶拆镂空 + 实体双实例 | `As.cpp`、`WorldGeometry.cpp`、`OmmCutoutClassifier.java` |
| FarVoxelRt 独立加速结构 | 独立固定句柄 TLAS + 64 MB 有界 BLAS 池（256 B 对齐 RangeAllocator）+ LRU 淘汰，守住 200 MB 上限；BrickMask 400k×64 B = 25.6 MB、VoxelMat 26M×4 B = 104 MB、实例上限 4096；每帧 BLAS 建 ≤2 个（1.2 ms 预算）、compact ≤2 个（0.6 ms）；活跃局 regions 1,475 / bricks 275,677 / voxels 25.8M；根治 WDDM 分配 25–57 ms 卡顿 | `FarVoxelRt.cpp`、`orion_lod_brick_trace.comp` |
| 内存类型分流治理 | 上传/构建缓冲优先非 DEVICE_LOCAL 堆；修复 36 KB 分配 9.02 ms、OMM 输入 1.1 MB/份 41–55 ms 的事故 | `Memory.cpp` |
| 紧凑 hit payload | u16 / 位域打包距离、材质状态、落点槽、MV；按雷区严格管控 | `hit_payload.glsl` |
| Ray-query 阴影 | 近场 / 远场 / 地形高度图全部由 `rayQueryEXT` 生成（远场 1024²），不用光栅 shadow map | `Shadow.cpp`、`sun_shadow.glsl` |
| 单队列 Concurrent Wave-Graph | 复用 Sharc.cpp 现役单队列并发（0 额外队列，Streamline 安全）：Wave 1 Cloud-March ∥ Fog-Density ∥ K2-SunB ∥ K2-Loc-Glossy；Wave 2 Cloud-Resolve ∥ Fog-Light ∥ K2-Loc-NEE ∥ SHaRC-Resolve ∥ ReSTIR-Carry；Wave 3 Fog-Composite ∥ K2-I-Trace ∥ Voxel-SHaRC ∥ ReSTIR-Spatial；首帧/清历史/关云/室内自动回落串行 | `OrionInternal.h`、`Clouds.cpp`、`Sharc.cpp`（`kCLOUD_FOG_K2_WAVE_OVERLAP_OPT`） |
| 云 ray-march 空 tile 早退 | `shared uint s_wgAnyCloudActive` 把像素/深度/遮挡判定提到 170 行 LUT/ToD/闪电加载之前；全 tile 被楼宇遮挡时零 LUT 读取直接写空像素 | `volumetric_clouds_v5.comp`（`CLOUD_MARCH_EMPTY_WG_EARLYOUT_OPT`） |

#### B. GI / ReSTIR / 缓存

| 技术 | 做法与关键数据 | 代码位置 |
|---|---|---|
| SHaRC 哈希辐射缓存 | NVIDIA Spatially Hashed Radiance Cache v1.8.3；44 B/entry（8+16+16+4），默认指数 20（2²⁰ ≈ 46.1 MB），update 目标样本 7,500，update 0.18–0.30 ms；默认 `indirectMode=1` | `Sharc.cpp`、`rt_sharc_resolve.comp` |
| VPT Light Grid | 32,000 格 × 32 槽 Vose alias；UBO 精确全局亮度上界 + Section 级秒剪；4 帧交错 / 双缓冲原子交换；密灯城区 128 切片（250 格/帧）/ 紧急重建 64 切片 | `vpt_light_grid_build.comp`、`Vli.cpp`、`local_light_grid_common.glsl` |
| VLI 体素光照信息页池 | 页表/源体素/emitter 目录，容量有界按页淘汰；实测 peakPages 1,404 / capacity 3,200 / pool ≈ 482 MB | `Vli.cpp` |
| 模组灯具包围盒 | 15 种烘焙盒型（`mod_lamp`）写入 VPT 源体素格 | `mod_lamp.glsl`、`ModLampShapes.java` |
| ReSTIR DI（直接光，可开） | 单帧 RIS → 重投影 + 灯身份验证 + 历史长度 4 WRS 合并 + 1 条可见性射线；空间复用 20/14 px、`funcArr 10 → 0`；inactive carry 零射线，K2-Loc-NEE 只跑约 30% 活跃像素（约 3.3× 更少 RT 线程）。`directLightMode=1` 开启，出厂 0 | `rt_test.rgen`（`evaluateVPTDirectLightReservoirTail`）、`vpt_restir_spatial.comp`、`vpt_restir_inactive_carry.comp` |
| VolReSTIR（体积，出厂开） | 纯标量单趟 WRS，fnArr 7/2 → 0/0，期望权重与选灯分布不变 | `vol_restir.comp`、`vol_restir_spatial.comp`、`Clouds.cpp` |
| Voxel-SHaRC 中远场 GI | 纯 Compute 2 级混合体素 DDA（max 28 步 / 48 m，4×4×4 位图空空气快跳）+ BDA 直查 SHaRC + `vliPagesBuffer` 真实 RGB555 反照率 + 与 `rt_test_nocloud.rmiss` 逐位一致的天穹回退；`16–24 m` 蓝噪声平滑改派，Wave 3 与 `<24 m` K2-I-Trace 并发 | `k2i_voxel_sharc.comp`、`vpt_k2_mega_compact.comp`（`kVOXEL_SHARC_GI_OPT`） |
| STGI 时空去调制 GI 重采样 | 分层抽稀 4 m/16 m（2×/4×），哨兵 `-200`/`-100` 零读写竞争；复用 `giTemporalHistoryImage0/1` + 4.8 MB 八面体法线/视深度元数据；深度/法线/共面三重拒绝，亮度突变 alpha 自适应抬到 0.65，时域命中率 95%+ | `k2i_stgi_resolve.comp`、`vpt_k2_mega_compact.comp`（`kSTGI_RESAMPLE_OPT`） |
| GI 多弹射 / 半分辨率时域 | 次级 GI 独立 rchit（`rt_secondary_gi.rchit`），出厂 8 跳；GI 时域重投影默认关（`ORION_GI_TEMPORAL`） | `rt_secondary_gi.rchit`、`rgen_gi_temporal.glsl`、`Settings.cpp` |
| 稀疏渲染 + 紧凑列表 | 稀疏率 30%；K2-Loc 曾因紧凑调度打碎 2D 局部性倒退（2.77→3.86 ms），默认原生 2D 派发 | `vpt_sparse_compact.comp`、`Settings.cpp` |

#### C. 光学 / 玻璃 / 材质

| 技术 | 做法与关键数据 | 代码位置 |
|---|---|---|
| 精确导体 Fresnel | 8 种金属（Fe/Al/Cu/Pb/Pt/Cr/Au/Ag，码 230–237）用完整复折射率 n、k 算 \|r\|²，修正漏用消光系数 k 的「金/铜正面算崩」 | `rgen_pbr_eval.glsl` |
| 介质 IOR / Snell / TIR 链路 | 玻璃 η=1.5、冰 1.309、水 1.33；TIR 上限 4、最大界面 16；染色玻璃 0.06、冰 0.55/SSS 0.40、史莱姆 0.45/0.48、蜂蜜 0.32/0.55 | `glass_dielectric_common.glsl`、`rgen_glass_profile.glsl`、`rgen_glass_primary.glsl` |
| 玻璃材质编号判定 | 三顶点同号直接取 `v0.materialId`，防 2.0 舍入成 1.99999988 经 `fract` 误判蜂蜜 | `material_resolve_glass.glsl` |
| 清漆 / 雨湿膜双瓣 | 静态清漆（smoothness > 0.78、F0 = 0.04）与雨湿膜（F0 = 0.0200593）取最大权重合并 | `rgen_main_body.glsl`、`rgen_pbr_eval.glsl`（`ORION_STATIC_CLEARCOAT`） |
| 玻璃解析运动矢量 | 平行平板 3 步 Newton、双面 4×4 线性系统 2 步 Newton、Householder 展开跨镜面；`ORION_GLASS_ANALYTIC_MV` 默认 1 | `rgen_glass_primary.glsl` |
| K2 handoff 镜面虚像上送 | handoff 记录携带光学距离/反射辐射/吞吐/Fresnel；反射亮度 ≥1.25 且 Fresnel ≥0.08 判为主导像素，经 `glass_optics.comp`（binding 88/110）与 RR guide 上送 | `rgen_glass_primary.glsl`、`glass_optics.comp` |
| 玻璃光学合成 | 有限足迹折射、Frost 粗糙过滤、光谱移位、内部鬼影、稀疏钳制（保护 RR 不裂成 R/B 彩斑） | `glass_optics.comp` |
| 玻璃 LOD 收敛 | 主路径界面步数 `<4 m: 10 / 4–16 m: 8 / ≥16 m: 6`，内部跳过上限 12→4；反射侧正入射低 Fresnel（NdotV > 0.72、F < 4.8%）全距离 1 步并跳过 40 m 探针；K2-I 玻璃穿透预算递减，`glassNestedSkipCount` 封顶 4 防 `while` 空转；最差单窗 GPU 40.59 → 23.47 ms（−42%），`k1g` 峰值 15.48 → 5.66 ms（−63%） | `rgen_glass_primary.glsl`、`rgen_glass_reflection.glsl`、`rgen_main_body.glsl` |
| POM 与次级射线跳过 | POM 32–96 步 + 自阴影；反射/水体/玻璃后的次级射线跳过 POM，每条 glossy 路径最多省 18 步 × 288 texelFetch | `rgen_main_body.glsl`、`Settings.cpp` |
| Lagarde 镜面遮蔽 / GGX VNDF | 用 RTAO 解析计算镜面遮蔽替代粗糙度篡改；可见法线分布采样 + 相关 Smith G2 | `rgen_pbr_eval.glsl`、`rgen_main_body.glsl`、`rgen_glossy.glsl` |
| BC7 双 mode 图集 | 不透明块 Mode 1（无损 alpha），混合 alpha 高光块 Mode 5（独立 8-bit alpha 端点）；LabPBR 1.3 `_n`/`_s` | `Textures.cpp` |

#### D. 水体、焦散与半透明介质

| 技术 | 做法与关键数据 | 代码位置 |
|---|---|---|
| FFT 涌浪双海谱 | 512²、Phillips + JONSWAP/TMA，双瓦片 32 m / 16 m，坡度 mip 10，4 档波面模式（经典原版 / HPWater 液态 / 物理海谱 / 丝绸流动）+ 波面混合 + 风向细波，30 Hz、约 40 dispatch/帧 | `water_fft_common.glsl`、`OrionInternal.h` |
| 解析微法线波带 | FFT 之下补 1–16 八度程序化波带（β=0.8、黄金角旋转、深水色散），最小波长 0.30 m（近）/ 2.0 m（远） | `water_wave_field.glsl` |
| 浅水波动方程交互场 | 四邻域阻尼波动方程 512² 覆盖 48 格（格距 0.09375 m），30 Hz，双层 RGBA16F，陆地反射 + 岸线非齐次 Neumann（经 FFT 坡度图） | `water_sim.comp`、`Settings.cpp` |
| 单波心定向尾流 | 单玩家源沿实际速度方向连续截面推水（中心凹陷、两侧隆起），2.25–3.5 m/s 权重 1→0.68，12 档环境变量可调 | `water_sim.comp`、`定向尾流顾问咨询_2026-12-19.md` |
| 实体/船尾迹 | 8 船位、6 脉冲/步、轮转准入、接触盒 48 格、偶极尾流（8 boats / 8 impulses） | `WaterEntityWakes.java`、`water_sim.comp` |
| 雨滴涟漪双轨 | sim 大滴墨西哥帽 LoG（预算 ≤6）+ 消费端解析破冠 + 双弱行波（3×3 格确定性哈希），涟漪倍率 1.5；按奈奎斯特（约 0.19 m）分工避免混叠 | `water_sim.comp`、`rain_impacts.glsl` |
| 浪花弹道飞沫（非泡沫） | 9 发射点 × 12 滴，54 m 线性衰减，抛物线与风漂移 | `crest_spray.glsl` |
| 水体体积多散射神经 LUT | 离线 MLP 16→32→32→4 FP16 QAT，UBO 3,472 B，32×32×16 LUT，Hold-out R² 均值 0.9915；`WATER_NEURAL_VOLUME_LUT` 默认 1 | `water_volume_lut.comp`、`water_volume_mlp_common.glsl`、`WaterVolumeNeuralWeights.h` |
| 水柱解析光效 / 波峰散射 | 直射 + 环境解析积分，Rayleigh+Mie 或 HG 相位（IOR 1.33）；波峰隆起门控 0.015–0.64 的单次 + 弱多次散射（HG g=0.77） | `water_column_light.glsl`、`ocean_crest_scatter.glsl` |
| 水体 walker 距离分级 | FULL 6 / MID 4 / FAR 2 步，透射 4 步，界面 3 步；水下 2×2 quad 洗牌抖动（黄金比例相位，无 LUT 无 Bayer） | `rgen_water_receiver.glsl`、`underwater_jitter.glsl` |
| 水面光子泼溅焦散图 | 1024²×1 层世界空间规则网格，按桶原子累加（替代 1/\|det\| 尖峰），5×5 高斯 resolve + 软膝（knee 2 / ceil 6），8 级 mip、模糊半径 2 纹素（0.25 格） | `water_caustic_map.comp`、`water_caustic_resolve.comp` |
| 焦散神经 resolve | 16→16→16→4，UBO 1,232 B，Hold-out R² 0.9813；输出锐度、脊线（×1.40）、槽底（0.55–1.10）与 HDR 权重 | `water_caustic_mlp_common.glsl`、`WaterCausticNeuralWeights.h` |
| RGB 折射色散 | 三采样 IOR 1.3315 / 1.3335 / 1.3365，默认色散 1.0、深度扩散 0.5、焦散强度 1.15；水上/水下统一焦散图案，近场 24 m 淡出 | `rgen_water_caustics.glsl`、`rgen_water_caustic_pattern.glsl` |
| K2-Water 单射线水 Sky AO | 阴影水面 Sky AO 由 3-ray 改为 1-ray 黄金角蓝噪声旋转锥（严格无偏），反射瓣 `rxSkyQuery` 36 m→16 m，透射步数 `<16 m: 3 / 16–40 m: 2 / ≥40 m: 1`；最多省 127 万条射线/帧，100% 保留 FFT 波浪与 RTX Remix dirac 外观 | `rgen_water_receiver.glsl`（`WATER_R3_PERF_OPT`） |
| 半透明焦散（标准档·解析） | 屏幕驱动解析立方体逆光路（O(可见像素)，与玻璃数量无关）+ 精确 TIR 空心阴影雕刻；5 条光路含冰 90° 棱镜 η=1.309；零光子 splat / 零原子加 / 零时域延迟 | `translucent_caustic_analytic.comp`、`translucent_caustic_receiver.glsl` |
| 半透明焦散（硬核档·SMS） | 12 跳 glass↔air 三波长光谱光路 + 本地灯 2×2 LM shooting SMS 有限视差镜像 + 64×36 屏 tile 掩码 + ≤125 透镜 AABB 共享内存 + rayQuery 前 slab 剔除 + 平行平板/零 TIR 光谱短路；确定性、世界锁定、零抖动 | `translucent_caustic_neural_sms.comp`、`Sharc.cpp` |
| 地面雨雾场 | 128² × 双 bank 世界对齐网格（32×32 方块，四分之一方块格），16 格近场积分 + 远场解析积分；树冠/屋檐边缘按最近被排除格距离羽化，密度混合而非高度混合 | `rain_ground.comp`、`rain_ground_integrate.glsl`、`rain_ground_far.glsl` |
| 熔岩流场 | 整数格周期梯度流（6 层八度、解析导数、无采样偏移）烘焙成流场贴图，世界坐标平流顶面与侧面 | `lava_flow.comp`、`lava.glsl`、`LavaFlow.cpp` |

#### E. 大气 / 天空 / 末地与天体

| 技术 | 做法与关键数据 | 代码位置 |
|---|---|---|
| Hillaire 2020 四 LUT | 透过率 256×64 rgba16f（40 步）+ 多次散射 32×32（16×16 工作组）+ 天空视图 256×128（32 步）+ 3D 空气透视 32×32×32；Bruneton 预计算已从运行时移除 | `sky_hillaire_lut.glsl`、`sky_hil_transmittance.comp`、`sky_hil_multiscatter.comp`、`sky_atmosphere.comp`、`sky_aerial_lut.comp`、`Sky.cpp` |
| UE5 UDS 对齐动态天空 | UDS 数据集三件套：formation 256×256×128 RGBA8（32 MiB）/ cells 128³（8 MiB）/ 2D pack 1024²（4 MiB，替代 3 次 32 MiB 3D 采样）；`dynamicSkyCloudMode=1` 默认；太阳盘按 UDS 三次径向梯度 + 临边昏暗重建 | `uds/*.bin`、`Clouds.cpp`、`sky_dynamic_atmo_common.glsl` |
| 太阳盘面 | Kasten 气团透过率（光学厚度 0.0824 / 0.1656 / 0.2024），黄金时刻与午后双层色温窗口 | `sky_sun_common.glsl` |
| 神经天空修正 | 18→24→24→3 MLP（UBO 3,728 B）叠加在 Hillaire 输出上修正色温/黄道光/气辉 | `sky_neural_mlp_common.glsl`、`SkyNeuralWeights.h` |
| 月面与连续月相 | NASA SVS CGI Moon Kit（LROC 颜色 + LOLA 高程）正投影为 6 档亮度/坡度，192000 tick 月相周期；正面法线 + 太阳方向 + 地形坡度明暗，月亮随相位沿日轨移动 | `rt_test.rmiss`、`star_map_common.glsl`、`tools/BakeLunarAtlas.java` |
| 末地行星天空 | JPL 1800–2050 近似星历八行星 + NASA SVS Deep Star Maps 2020 + 8192×4096 程序化天王星图集（双窗口风场平流、气旋风暴、涡壁闪电、星环光学深度、云顶细节与姿态重投影）；日食/闪电时间包络 | `EndBelt.h`、`end_sky_common.glsl`、`tools/BakeIceGiant.java` |
| 星图 / 银河 / 极光 | 星图 + 银河带（galaxyScale 0.2 / tilt 15° / yaw 120°）；极光 50 步 × 5 倍频扭曲噪声 | `star_map_common.glsl`、`aurora_common.glsl` |
| 雾–天空一致性 | 地形雾色调走纯散射函数，天空 LUT 仅供反射/半球，解耦空气透视 | `天气模型重写方案_2026-11-30.md` §B2c-1 |

#### F. 体积云 / 天气 / 远景 LOD 真光追

| 技术 | 做法与关键数据 | 代码位置 |
|---|---|---|
| 体积云 v5 双速 march | 细/粗步长 2.8×、区间中点采样 + IGN 抖动、3D 历史帧重投影；步长上限 64/82/104（参数口径以设置面板为准），默认 0.5× 显示分辨率；`cloudEnabled=false` 出厂关 | `volumetric_clouds_v5.comp`、`Clouds.cpp` |
| 云 resolve / atrous / 神经 SR | 时域 resolve、双边上采样、atrous 滤波、composite；SR 24→32→32→3（UBO 4,896 B）；`cloudNeuralSrStrength=1.25` | `volumetric_cloud_resolve.comp`、`volumetric_cloud_atrous.comp`、`cloud_bilateral_upsample.comp`、`volumetric_cloud_composite.comp` |
| 云三重穹顶与云影 | GI dome 8×8×8×24、反射 dome 8×8×8×16、光柱 24 锥；`rt_cloud_shadow.comp` 云投影阴影 | `cloud_gi_dome_filter.comp`、`cloud_refl_dome.comp`、`cloud_godrays.comp`、`rt_cloud_shadow.comp` |
| 天气图 / 气象模型 | 12→16→16→4 天气 MLP（UBO 3,408 B）+ `udwTransitionSeconds=8.0`；动态模式携带专属 Dynamic 权重集 | `cloud_dynamic_core.glsl`、`cloud_weather_mlp_common.glsl`、`cloud_neural_map.comp` |
| 云在线残差 | 16×16 单工作组流式更新标量残差，不打断主渲染（`cloudOnlineResidual=1.0`）；对照冻结权重，不做反向传播 | `cloud_online_residual.comp`、`CloudFroxelNeuralWeightsDynamic.h` |
| 内置 NativeLod（默认开） | `builtinLodEnabled=true`（256 区块、质量 4、神经模式 3）；8 B/Quad SSBO vertex pulling、5 级 LOD、无驱逐地平线池；Quad 池 29,360,128 × 8 B = 224 MB，帧上传 ≤4 MB、每帧 ≤192 列、4 帧 staging | `NativeLod.cpp`、`rtx-settings.default.json` |
| NRC-LOD 在线训练 | 纯 Vulkan 1.3 Compute、零局部数组、零 atomic float；在线 train → Adam → infer；MLP 20→24→24→8（1,312 参数）+ 两级哈希表（L0/L1 各 4096×2），总参数 17,696 floats ≈ 69 KB；实测 step=734 loss=0.4208 | `lod_neural_common.glsl`、`lod_neural_{train,adam,infer}.comp` |
| Hi-Z GPU 遮挡剔除 | 间接命令 AABB 投影到上帧 Reverse-Z Hi-Z，亚像素阈值 0.75/1.25 px | `orion_lod_hiz_cull.comp` |
| FarVoxelRt 体素光追 | 8³ 空心化表层 Brick（16 B 元数据 + 64 B 占用掩码 + 4 B/表层体素）走独立 TLAS；世界空间 Brick Surface Radiance Cache 96 MB + 2 级 ReGIR 空间哈希光源网格 + Far ReSTIR DI 真阴影 + 玻璃 3D Ray-Box 视差室内 + 持久化磁盘缓存 `OrionLodBrickCache`（重进存档秒加载）；真光追监督在线 Night-NRC 融合 | `FarVoxelRt.cpp`、`orion_lod_brick_trace.comp`、`orion_lod_brick_cache_update.comp`、`orion_lod_night_rt.comp`、`lod_night_nrc_common.glsl` |
| DH / Voxy 兼容 | DH 主路径只喂 color/depth 图，网格不进 TLAS（G-buffer 记录流出厂关）；Voxy 伪段进自建 BLAS/TLAS 被光追 | `Lod.cpp`、`compat/dh/*` |

#### G. 后处理 / 色彩管理 / 重建

| 技术 | 做法与关键数据 | 代码位置 |
|---|---|---|
| 显示后处理单趟融合 | SDR / HDR10 共用 `rr_display_post.comp`：7 档 tonemap + Bradford CAT 白平衡 + 色域压缩 + 三角抖动 + RCAS + 曝光/调色帧缓存（旧三 pass 合并） | `rr_display_post.comp`、`post_display_common.glsl` |
| ACES2 3D shaper LUT | 65³ RGBA16F、首帧烘焙、sqrt 存储、362 条 cusp/色相；8-bit sRGB 平均误差 0.065/255 | `aces2_bake_lut.comp`、`PostFx.cpp` |
| 神经自动曝光 | 256 bin 对数亮度直方图（中心 × 天空/云加权）+ 0.015 EV 死区 + 线性/指数混合 + 12→16→16→4 残差 MLP（616 参数）；EV 钳制 −5.5…+3.0 | `rr_ae_histogram.comp`、`rr_ae_adapt.comp`、`AeNeuralWeights.h` |
| 局部 tonemap MLP | 1 个工作组评估 576 单元，8→16→16→4（内联权重），3×3 双边 + 时间 EMA，标定 R² > 0.966 | `rr_local_tonemap.comp` |
| 泛光 | prefilter（EV/增益/阈值/软膝/萤火虫钳位）+ 多级 down/up + composite；无 Camera FX 时与 display post 融合 | `bloom_*.comp`、`Frame.cpp` |
| 镜头效果 pass | 景深 16-tap Vogel、运动模糊 8-tap IGN、径向平方色差、热浪、雨镜、镜头光晕/污渍、胶片颗粒（8 条滑条，0 = 整趟跳过） | `rr_camera_fx.comp` |
| HDR 能力探测 | `DisplayConfig` API v2 区分 WCG 与真 HDR，不满足回退 SDR；HDR10 输出出厂关 | `DisplayHdr.cpp` |
| RR guide relax | 16×16、13 绑定，把 G-buffer / 运动矢量 / 云残差 / 雾积分写到 `rrDepthOutput(r32f)` / `rrMotionOutput(rg16f)` | `rr_guide_relax.comp` |

### 自训练微型神经网络（11 个现役）

全部以纯 GLSL 形式在 Compute 里运行：QAT 训练、FP16 打包权重常驻设备 UBO、全展开 `vec4` 寄存器推断，后端与着色器不引用 PyTorch / ONNX / TensorRT / CUDA 运行时或 `VK_NV_cooperative_vector`。

| 模块 | Shape | 规模 | 作用 | 训练 / 来源 | 状态 |
|---|---|---|---|---|---|
| 自动曝光残差 | 12→16→16→4 | 616 参数 | 直方图测光的 key-value 残差修正，曝光强度进 AE 闭环 | `train_ae_v1.cpp`、`AeNeuralWeights.h` | 现役 |
| 云 froxel 多散射 | 24→48→48→3 | 6,216 参数 | 每 froxel 一次推断替代逐光步太阳阴影 march | 自研 CPU delta-tracking MC；`CloudFroxelNeuralWeights.h`（含 Dynamic 权重） | 现役（在线残差） |
| 云时域 resolve | 24→16→16→3 | 1,112 参数 | raymarch 输出的时域解算 | `train_cloud_resolve.cpp` | 现役 |
| 云超分 SR | 24→32→32→3 | 2,448 参数 | 云上采样（UBO 4,896 B，强度 1.25） | `train_cloud_sr.cpp`、`CloudSrNeuralWeights.h` | 现役 |
| 天气图演化 | 12→16→16→4 | 1,704 参数 | 演化覆盖/类型/顶部扰动 | `train_cloud_weather.cpp`；含 Dynamic 权重 `CloudWeatherNeuralWeightsDynamic.h` | 现役 |
| 雾多散射 | 18→24→24→3 | 1,864 参数 | 雾多次散射、太阳染色、冷暖环境项 | `train_fog_ms.cpp`、`FogNeuralWeights.h` | 现役（在线残差） |
| 全光谱神经天空 | 18→24→24→3 | 1,864 参数 | 太阳/月亮色温、黄道光、气辉修正 | `train_sky_v1.cpp`；含 Dynamic 权重 | 现役 |
| 局部 tonemap | 8→16→16→4 | 内联权重 | 576 单元局部色调映射（3×3 双边 + EMA） | `rr_local_tonemap.comp` | 现役 |
| 水体焦散 resolve | 16→16→16→4 | 1,232 B | 焦散光子 resolve 的锐度/脊线/槽底/HDR 权重 | `train_caustic_resolve_v1.cpp`、`WaterCausticNeuralWeights.h` | 现役 |
| 水体体积多散射 | 16→32→32→4 | 3,472 B（32×32×16 LUT） | 水下直射与环境多散射 | `train_water_ms_v1.cpp`、`WaterVolumeNeuralWeights.h` | 现役（`WATER_NEURAL_VOLUME_LUT=1`） |
| NRC-LOD | 20→24→24→8 + 两级哈希 | MLP 1,312 参数，总 17,696 floats ≈ 69 KB | 远景 LOD 神经辐射缓存，GPU 在线 train→Adam→infer | `lod_neural_*.comp` | 随内置 LOD 开（在线训练） |

说明：`cloud_online_residual.comp` / `fog_online_residual.comp` 每帧发少量 2-bounce delta-tracking 射线对照**冻结** MLP，用 EMA 把差值累进 3D 残差网格，**不做反向传播、不更新权重**；`CloudNeuralMsWeights.h` 为归档头（未调用），卷云 MLP 与相关权重已从现役源码移除（仅离线训练器 `tools/neural_cloud_ms/train_cirrus_v1.cpp` 残留，`planeCloudEnabled=false`）；离线训练器在 `tools/neural_cloud_ms/`（独立 CMake 工程，不随模组构建）。

### 性能实测

统一口径：所有数值来自同一台 **RTX 4070 Laptop**（AD106，VRAM 预算 7,180 MB / 实测占用 ~4,545 MB）；**内部 RT 调度分辨率随超分档位 / 超分比变化**（707×376、707×400、1061×600 等），下表逐条注明；帧率随场景、天气与设置变化，不作为跨配置承诺。

| 日期 / 场景 | 条件 | 结果 |
|---|---|---|
| 基准表 | 输出 2122×1200、16 chunks、帧生成关闭 | **220 raw FPS** |
| 2026-11-25 重灯城市 | ~19.3k 灯，RT 调度 707×376 | 整帧均值 **8.33 ms**；k1 0.90（p95 max 1.70）、k2sunb 0.20、k2loc 2.08、k2i 1.72、dlss 1.65、CPU 1.27，零 stall |
| 2026-12-20 室外 | 内部渲染 707×400 → DLSS-RR 2122×1200 | 整帧中位 8.03 ms 基线（cloud 3.37、sdr 0.35–0.57、sky 0.18–0.30）；无损优化包后 sky 0.162→0.136、K1 0.512→0.336（28,933 灯压力场景 Max 13.28→3.30）、云 march 0.664→0.637、云 resolve 0.385→0.353 |
| 2026-12-20 城市夜景 | 同机 | 整帧 15.0–16.5 ms（~62 FPS）：dlss 2.98、k2sunb 1.50–2.38、far brick trace 0.22–0.32 |
| 2026-12-21 高压城区 Greenfield 0.5.4 | 170 稳态窗口 / 10,320 帧 | 壁钟 48.4 → 56.4 → 58.8 FPS（16.99 ms）；GPU 17.97 → 16.80 → 15.47 ms（64.6 FPS） |
| 2026-12-21 城市夜景 M1+M2+M3 | 夜间远景降载 + Brick 预滤波 + Brick Radiance Cache | 夜间 GPU 帧时 15.6 → 约 11.8 ms；`[FAR-BRICK-CACHE] tasks=4096 lights=32768` |
| 2026-12-23 室内高模 + 静态缓存 | 25,140 帧 | Wall 均值 64.6 FPS（15.47 ms）、中位 69.5 FPS（14.39 ms）、p90 19.24 ms；GPU 均值 14.06 ms（71.1 FPS）、中位 13.20 ms（75.8 FPS）；`ModelFeatureRenderer` 命中 180k–273k/300f，`model` 动态顶点 92k→7k–17k/f，稳态 `bucketRebuilds300f=0`，`geom` 1.42→0.73 ms |
| 2026-12-23 贴脸玻璃尖峰 | 全窗口最差值 | 单窗 GPU 40.59 → 23.47 ms（23.0 → 42.6 FPS，−42%）；`k1g` 峰值 15.48 → 5.66 ms（−63%）；`k2it` 14.06 → 8.17 ms；稳态 GPU 均值 15.94 ms（62.7 FPS） |
| 2026-12-23 三路止跌后 | 夜间路线 | GPU 均值 16.49 → 13.58 ms（60.6 → 73.6 FPS），p50 12.73 ms（78.6 FPS）；Wall 均值 16.21 ms（61.7 FPS），p50 14.94 ms（66.9 FPS） |

Nsight 抓帧参考：活跃帧 10.42 ms、全 trace 14.47 ms、1,167,694 条 SM Warp 采样、GPC 2174.5 MHz。GPU 时间戳由 `Perf.cpp` 每帧 14 个边界记录（GPU 窗口 60 帧，SER 5 档 / 4 相，A/B 消融，CPU / MAX 双口径）。

主要优化手法一览：Region BLAS 合并（§111/§112）、单队列 RT/云雾三波次重叠（§112）、Voxel-SHaRC（§115）、STGI 重采样（§118）、K2-SunB / K2-Loc-NEE 纯 Compute `rayQueryEXT`（§119/§120）、K2-Mega-Compact 接 `terrainHeightMap`（§121）、FarVoxelRt CPU 墙钟预算与 64 MB BLAS 池（§126/§127）、K2-Water 单射线锥（§127）、静态实体零拷贝缓存（§129–§134）、玻璃 LOD（§133）。

### 可开功能（关键默认值）

默认值取自 `src/main/resources/rtx-settings.default.json`（328 个键），入口为 `RTXSettingsScreen.java` 的实际页签；玩家的 `config/rtx-settings.json` 可覆盖任意项。

| 功能 | 出厂默认 | 入口 / 依据 |
|---|---|---|
| DLSS-RR 重建 / 超分 | 开（`upscalerMode=0`，RR 档位 4） | 性能与超分：档位、自定义超分（0 = 跟随档位） |
| DLSS-SR 传统超分 | 关（切到 SR 模式才用） | 性能与超分：模式二选一 |
| 降噪器 | DLSS-RR（`denoiserMode=0`） | 性能与超分：DLSS RR / NRD / 关闭（1-spp） |
| 帧生成 DLSS-G | 关（`fgMultiplier=0`）；帧同步 / 刷新上限默认开 | 性能与超分：倍率 / 帧同步 / 刷新上限 |
| Reflex | 开（Boost，`reflexMode=2`） | 性能与超分：关 / 低延迟 / Boost |
| 色调映射 | ACES2（`postTonemapMode=6`） | 后处理：7 档曲线 |
| 自动曝光 | 开（强度 0.5，补偿 +0.5） | 后处理：开关 / 强度 / 补偿 |
| 色彩管理 | 9000 K、tint −0.07、dither 1.05；HDR 纸白 302 nit / 峰值 1000 nit | 后处理：色彩管理 |
| HDR10 输出 | 关（`hdrEnabled=false`，需系统 HDR 合成） | 后处理：HDR |
| SHaRC 间接光 | 开（`indirectMode=1`） | 性能与超分：间接模式 |
| GI 弹射 | 8（钳制 0..8） | 性能与超分 |
| 稀疏渲染率 | 30% | 性能与超分 |
| SER 次级 GI | 开（重启生效） | 性能与超分 → 实验/调试 |
| 动态天空 / 云模式 | UE 动态天空（`dynamicSkyCloudMode=1`） | 体积云页 |
| 体积云 | 关（`cloudEnabled=false`） | 体积云页 |
| 高空卷云 | 关（`planeCloudEnabled=false`） | 体积云页 → 卷云与动态 |
| 体积雾 | 开（`fogEnabled=true`） | 雾与天气 |
| 地面雾 | 关（`fogGroundMistEnabled=false`）；雨天自动启用近地雨雾场 | 雾与天气 |
| 水下光柱 | 开（`godRayEnabled=true`） | 雾与天气 |
| 雨墙 | 开（`rainWallEnabled=true`） | 雾与天气 |
| 体积 ReSTIR | 开（`volumetricRestir=1`） | 性能与超分 |
| ReSTIR DI（直接光） | 关（`directLightMode=0` = 单帧 RIS；1 = 时域 reservoir + 空间复用 + 惰性 carry） | 性能与超分：直接光采样（RTXDI 复用） |
| FFT 波面 | 开 | 水面与材质 |
| 交互波 / 雨滴涟漪 | 常开，强度 1.5 | 水面与材质 |
| 焦散 | 开（强度 1.15） | 水面与材质 |
| POM | 开（深度 0.03，0 = 关） | 水面与材质 |
| 光线追踪光泽射线 | 开 | 性能与超分 |
| 第一人称手部光追 | 开（无 UI；`ORION_HAND_RT=0` 回退） | `GameRendererMixin.java` |
| OMM 镂空 | 设备支持时开（无 UI；`ORION_DISABLE_OMM=1` 关闭） | `As.cpp` |
| 内置远景 LOD | 开（256 区块、质量 4、神经模式 3） | 性能与超分 |
| GI 时域重投影 | 关（`ORION_GI_TEMPORAL`） | `Settings.cpp` |
| SSH（SSR / SSPT） | 关（范围 0） | 性能与超分 |

### 口径与已回退项

- **已回退、不算亮点**：浪花/白浪泡沫（`water_foam.comp` 在 `#if 0`，两次否决）、旧的 256² 焦散 gather pass（编译期常量 false）、Bruneton 预计算运行时、卷云 MLP（权重与 GLSL 已移除）、`vpt_k2loc_compact` 紧凑调度（打碎 2D 局部性倒退，默认原生 2D 派发）。
- **历史备份管线**：半透明焦散的 `splat/prep/resolve`、归档权重头 `CloudNeuralMsWeights.h` 仍在源码树中，但不在默认派发路径。
- **文档口径、以源码/实机为准的数字**：云 v5 步长上限 64/82/104、双速 2.8×、太阳临边昏暗 62%/视直径 1.75°、月相 192000 tick、PSR 门限（金属码 ≥230、干粗糙度 ≤0.003）、EV 钳制 −5.5…+3.0。这些主要来自设计文档与实测记录，参数面板或编译期常量可能微调。
- 玻璃解析 TIR 运动矢量（`ORION_GLASS_ANALYTIC_MV`）与 FarVoxelRt 远景夜景仍有待实机复验项，以实机画面与 `run/rt_debug.log` 为准。

### 运行要求

- Minecraft **Java 版 26.3**（本体不随模组分发，需自备正版）与 **Fabric Loader ≥ 0.19.5**。
- **Windows x64**：原生后端使用 Win32 Vulkan 表面，仅附带 Windows 原生库，无 Linux/macOS 路径。
- 支持 **Vulkan 光追管线 + 加速结构 + ray-query** 的 GPU，并能跑 DLSS-RR；缺少这些特性或跑不起 DLSS-RR 的 GPU 无法出图（按特性必需判定，代码未做厂商 ID 硬检查）。
- **Java 25+**：模组以 `--release 25` 编译。
- 可选：Distant Horizons ≥ 3.3.0、Voxy。

### 构建

**Java 端（模组）**

```
gradlew build
```

产出 `build/libs/orion-*.jar` 与 `build/distributions/orion-*.zip`（含 `mods/`、`shaders/` 的发布布局）。`processResources` 执行 `verifyBundledNatives`（要求 `natives/windows/` 至少含 `rtx_backend.dll`）与 `verifyBundledShaders`（递归扫描 `src/main/resources/shaders/`，校验全部运行时资源：当前 188 个 `.spv` + 3 个 UDS `.bin` + 4 张噪声表 = 195 项；清单自动生成，无手工白名单）。`distZip` 在 `run/shaders/` 存在且齐全时优先取它，否则回落到 `src/main/resources/shaders/`，因此全新克隆无需手工部署。

**原生端（`rtx_backend.dll`）**

需要 Vulkan SDK、JDK（JNI 头）、Visual Studio 2022（MSVC x64）、CMake ≥ 3.20；C++20、PCH 为 `OrionInternal.h`：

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

预编译运行时（`rtx_backend.dll`、NVIDIA `nvngx_*` / `sl.*`、`NvLowLatencyVk.dll`，以及 Rust 组件 `orion_farfield.dll`）已入库在 `src/main/resources/natives/windows/`，只构建模组即可运行。`orion_precache` 目标使用入库的 `cpp/tools/precache/main.cpp`，始终参与构建；旧的 `cloudpreview` / `aces2gputest` / `cloudviewer` 目标在源码缺失时自动跳过。Rust 远场组件源码在 `rust/orion-farfield/`。着色器部署走 `_deploy_stale_spv.py`：源 + 递归 include 闭包 MD5 + 完整宏 + spv 指纹增量判脏，`--force` 全量冷编，三处目录逐文件哈希一致，并用 `spirv-dis` 双向断言 Binding 93 与 `fnArr=0`。

### 运行与调试

```
gradlew runClient
```

- 设置界面为 1 个枢纽页 + 6 个主内容页（性能与超分、天空与天体、体积云、天气与雾、水面与材质、后处理）与 7 个高级子页（高级性能、大气与月光、卷云与动态、雾与雨雪细节、波浪材质与照明、调色预设与分级、实验与调试），持久化到 `config/rtx-settings.json`。
- 后端有 **300+ 个** `ORION_*` 开关（编译期宏与环境变量，去重标识符 333 个）控制预算、诊断与 A/B 回退，常用项登记在 [`docs/env-switches.md`](docs/env-switches.md)（81 个闸门总表）。
- 主线程渲染超过 25 ms 时打印分段 `[RENDER SPIKE]`（`preRL` / `rlPreLv` / `lv(cap)` / `rlPostLv` / `postRL_gui` + 上传与 GC）；`[PERF SLOTS]` 每 180 帧零停顿打印各腿精确像素数（`water / sunBIn / sunBFb / nee / glossy / k2i / voxGi / sharc / sky / gw`）；`[REGION BLAS]`、`[FAR-BRICK-CACHE]`、`[STATIC-CACHE-JAVA]`、`[BLAS COMPACT]` 等统计行每 600 帧 / 300 帧输出。
- 设计取舍与实测记录在 [`docs/decisions/`](docs/decisions)（22 份），开发交接与性能报告在 [`docs/handoff/`](docs/handoff)（22 份）与 [`docs/benchmarking.md`](docs/benchmarking.md)；仓库根另有 `性能优化交接_2026-11-25.md`（§1–§134）、`水体交接_2026-11-20.md`、`体积光重构交接_2026-11-20.md`、`云雾体积光重构总结_2026-12-03.md`、`CHANGELOG.md` 与 40+ 份顾问咨询/回答文档。
- CI（`.github/workflows/shader-check.yml`，Ubuntu + Vulkan SDK 1.4.309.0）只做着色器源码 ↔ SPV 的一致性与 SER 扩展断言校验，不构建 JAR、不编译原生 DLL。

### 目录结构

```
cpp/backend/        C++ 后端（57 个正式源文件，帧图、加速结构、几何、水、云、光、后处理、Streamline…）
cpp/shaders/        GLSL 源码（118 .comp + 116 .glsl + 11 条 RT 腿）与预编译 SPV
src/client/java/    Fabric 客户端接入（161 个文件：mixin、区块/实体捕获、设置 UI、LOD、帧预算）
src/main/java/      模组入口与配置
src/main/resources/ fabric.mod.json、natives/windows、预编译 shaders（含 uds/*.bin）、出厂设置
tools/              离线训练与素材烘焙（neural_cloud_ms、aces2、water_caustics、rain_atlas、snow_atlas…）
rust/orion-farfield/    远场 Rust cdylib
docs/               环境变量、决策记录、交接与基准文档
ci/                 着色器一致性校验脚本
```

> 说明：模组 ID 为 `orion`，Java 包名仍是模板命名空间 `com.example`，尚未迁移。仓库根目录的 `_ref/`、`_orion_early/`、`voxy-26.3-dev/`、`UE_5.8_install/`、`UDSCloud/`、`*.tmp*`、`shaders/`、`shaders_old/` 等为本地参考与历史缓存，不属于发布内容。

### 许可证

[来源与授权待核清单](SOURCE_GAPS.md) 单列尚未确认的素材。海浪着色器改编自 Alexander Alekseev (TDM) 的 Seascape，采用 [CC BY-NC-SA 3.0](https://creativecommons.org/licenses/by-nc-sa/3.0/)。音效、纹理、算法和随包许可见 [第三方声明](THIRD_PARTY_NOTICES.md)。

Orion 自有代码与资产采用 **MIT License**，见 [LICENSE](LICENSE)。

随包分发的第三方组件保留各自许可，全文在 [`licenses/`](licenses)，摘要见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)：NVIDIA RTX SDK 二进制（DLSS / DLSS-RR / DLSS-G / DeepDVC / Reflex / Streamline）、NRD 与 OMM（构建期自备）、Distant Horizons（LGPL-3.0，可选、不打包）、Dear ImGui（MIT）、SHaRC（NVIDIA）、tyndall-clouds（MIT）、psrdnoise2（MIT）、bc7enc（MIT）、OcclusionCulling（MIT）、NVIDIA BlueNoise（MIT）、Godot Cloud Demo、Lorc 雪花图标（CC BY 3.0）、ACES 2.0 CTL 数值表（Apache-2.0）、行星与天空贴图（Solar System Scope，CC BY 4.0）；月面素材来自 NASA SVS CGI Moon Kit（LROC / LOLA），星图与类地行星外行星图集来自 NASA SVS（NASA 媒体使用准则），行星轨道采用 JPL 近似星历。

### 商标与免责声明

DLSS、Reflex、RTX 与 NVIDIA 是 NVIDIA Corporation 的商标；Minecraft 是 Mojang Studios 的商标。本项目与 NVIDIA、Mojang、Microsoft 及 Fabric 项目**无隶属、背书或赞助关系**。

---

## English

### Overview

Orion replaces Minecraft's terrain and entity drawing with its own real-time ray-tracing pipeline: a Fabric mod takes over client rendering and captures chunk, entity, particle and hand geometry, while a C++ Vulkan backend (`rtx_backend.dll`, 57 source files, about 113k lines) builds acceleration structures, traces rays, reconstructs and presents the image. Every bit of shading math lives in GLSL (118 `.comp`, 116 `.glsl`, 11 RT legs; 195 runtime resources: 188 `.spv`, 3 UDS `.bin`, 4 noise tables).

Near-field world sections (16×16×16), entities, first-person hands, particles and Voxy far-field chunks each get their own BLAS and meet in one TLAS. Water, volumetric clouds and fog, sun shadows, translucent caustics, auto-exposure, bloom, camera effects and display post are compute passes (with RT legs only where needed); Minecraft's HUD/GUI is still rasterized by the client and composited on top.

### Headline techniques (front-page cut)

1. **Pure-GLSL self-trained neural stack — 11 active micro-networks.** No PyTorch / ONNX / TensorRT / CUDA runtime. FP16 QAT weights live in device UBOs, inference is fully unrolled `vec4` register math; cloud froxel and fog "online residual" passes compare a few 2-bounce delta-tracking rays against frozen weights and accumulate an EMA residual grid (no backpropagation); **NRC-LOD trains online on the GPU** (train → Adam → infer, 20→24→24→8 MLP with 1,312 params plus two-level hash tables, 17,696 floats ≈ 69 KB).
2. **Translucent-medium caustics, two tiers.** Standard mode is a screen-driven analytic cubic reverse light path (5 paths including ice 90° prism η=1.309) with exact TIR hollow-shadow carving — O(visible pixels), independent of glass count, zero photon splats, zero atomics, zero temporal lag. Hardcore mode runs 12-hop three-wavelength Snell/TIR spectral paths with local-light 2×2 LM shooting SMS for finite-parallax mirrors, 64×36 screen-tile masks and ≤125 lens AABBs in shared memory with ray-query slab culling.
3. **Glass optics and analytic TIR motion vectors.** Exact conductor Fresnel from complex IOR n, k for 8 metals; clearcoat / rain wet-film dual lobe; analytic motion vectors (3-step Newton on parallel slabs, 2-step Newton on two-plane 4×4 systems, Householder unfolding); K2 handoff feeds virtual-image depth, normal and throughput to DLSS-RR; `glass_optics.comp` applies finite-footprint refraction, Frost filter, spectral shift and internal ghosts.
4. **Hillaire 2020 four-LUT atmosphere + UE5-UDS-aligned dynamic sky.** Transmittance 256×64 (40 steps), multi-scattering 32×32, sky view 256×128 (32 steps), 3D aerial perspective 32×32×32; UDS formation 256×256×128 RGBA8 (32 MiB), cells 128³ (8 MiB), 2D pack 1024² (4 MiB). Bruneton precomputation was removed from runtime. NASA CGI Moon Kit continuous lunar phases; End-dimension sky uses JPL 1800–2050 approximate ephemerides for eight planets plus an 8192×4096 procedural Uranus atlas; star map, Milky Way band and 50-step aurora.
5. **Water end-to-end.** 512² FFT swell (Phillips + JONSWAP/TMA, two 32 m / 16 m tiles, 30 Hz, ~40 dispatches/frame) + 512² shallow-water wave-equation interaction field (48 blocks, 0.09375 m texel, inhomogeneous Neumann shoreline) + single-wave-centre directional wake + 9×12 ballistic crest spray + 1024²×1-layer photon-splat caustic map (bucket atomics, 5×5 Gaussian resolve, soft knee, 8 mips) + learned caustic resolve MLP (hold-out R² 0.9813) + 32×32×16 neural water-volume multi-scattering LUT (hold-out R² 0.9915) + three-offset RGB dispersion (IOR 1.3315 / 1.3335 / 1.3365).
6. **GI and sampling stack.** SHaRC spatially hashed radiance cache (44 B/entry, 2²⁰ entries ≈ 46.1 MB, update 0.18–0.30 ms), 8-bounce GI, 32,000-cell × 32-slot Vose-alias VPT Light Grid (128-slice dense-city build), RTXDI-style ReSTIR DI (optional, `directLightMode=1`: history length 4, 20/14 px spatial reuse, inactive-pixel zero-ray carry, ~3.3× fewer RT threads), VolReSTIR scalar WRS (all 9 local-memory spills removed), Voxel-SHaRC pure-compute mid/far-field GI (2-level hybrid voxel DDA + BDA SHaRC lookup + exact energy conservation), and STGI spatio-temporal demodulated GI resampling (2×–4× tiered thinning, depth/normal/coplanar triple rejection).
7. **RT scheduling and compile engineering.** K1/K2 split RT legs and four-level K2 split (26.3 min single-leg cold compile → 91.8 s for K2I); five-group SBT plus callable materials; compact active-pixel dispatch (mega compact fills 5 leg slots per 16×16); single-queue Concurrent Wave-Graph running cloud/fog and K2 in three overlapped waves; `VK_KHR_deferred_host_operations` async RT pipeline compile (8m40s–17m44s synchronous block → tens of ms per frame) and a 258 MiB persistent pipeline cache. Pure-compute `rayQueryEXT` fast paths for K2-SunB and K2-Loc-NEE reuse the same source with bit-exact fallback.
8. **Acceleration structures and far-field true ray tracing.** Section-level BLAS + zero-copy `2×4×2` Region BLAS merge engine (hardware compaction, ~2,400 instances → ~350–500), 4-state OMM cutouts (26/255 cutoff), compaction/refit split, FarVoxelRt with its own TLAS, a 64 MB bounded BLAS pool, 8³ hollow surface bricks, 96 MB Brick Surface Radiance Cache, two-level ReGIR spatial-hash light grid, Far ReSTIR DI true shadows, persistent on-disk brick cache, built-in NativeLod (5-level raster LOD, 8 B/quad, 224 MB quad pool, Hi-Z culling) and NRC-LOD online training.
9. **Display post and colour management.** ACES2 65³ 3D shaper LUT baked on the first frame (mean error 0.065/255 in 8-bit sRGB), 7 tonemap curves, SDR/HDR10 shared single-pass `rr_display_post.comp` (Bradford CAT white balance, gamut compression, triangular dither, RCAS fused), histogram auto-exposure + residual MLP, local tonemap MLP (calibration R² > 0.966), DisplayConfig API v2 true-HDR gate.
10. **Engineering discipline you can measure.** Zero function-local arrays enforced by `spirv-dis` in the deploy script and CI (`fnArr=0`); Perf L10 GPU timestamp framework (14 boundaries, 60-frame window, SER 5 presets / 4 phases, CPU / MAX dual accounting); A/B switches for every optimization; documented reverted experiments (foam, legacy caustic gather, Bruneton, cirrus MLP, compact K2-Loc dispatch).

### Architecture

- **Java (Fabric mod, `src/client/java`, 161 files ≈ 50.7k lines, 80+ mixin entries)** — no shading. Adds RT features to the vanilla Vulkan backend, cancels vanilla terrain/entity raster submission, captures sections / entities / particles / hands / eave drips into upload batches, collects water contacts and mod-lamp emitter boxes, owns far-field LOD and the settings UI. A zero-copy static-entity cache (8 static entity BLAS buckets, `double` world keys, Indigo `MeshImpl` content hash) brings static item hit rates to 98%–99.9%.
- **C++ (`rtx_backend.dll`, `cpp/backend`, 57 files ≈ 113k lines)** — owns Vulkan device, queues, swapchain, BLAS/TLAS, descriptors, pipeline cache and whole-frame recording (`Frame.cpp` `recordFrameCommand`); consumes only JNI buffers and holds 13 neural weight headers.
- **Shaders (`cpp/shaders`)** — all material, lighting, cloud, fog, water, translucent caustic, weather and post math; RT and core compute shaders keep function-local arrays at zero.

Frame order (abridged): sync → VLI page update + Light Grid build → water sim → FFT → caustic map → water volume LUT → cloud prepass / far sun shadow → optional DH G-buffer (off) / NativeLod (on) + NRC-LOD train→Adam→infer + FarVoxelRt → SHaRC update → sky LUTs / volumetric ReSTIR / sparse mask / glass prep / rain-mist field → K1 primary + K1 glass leg, then Wave 1 (cloud march ∥ fog density ∥ K2-SunB compute ∥ K2-Loc-Glossy ∥ SHaRC update), Wave 2 (cloud resolve ∥ fog light ∥ K2-Loc-NEE compute ∥ ReSTIR inactive carry), Wave 3 (fog composite ∥ K2-I trace ∥ Voxel-SHaRC ∥ ReSTIR spatial) → translucent caustics / STGI resolve / K2-I compose / glass optics / SHaRC resolve → volumetric cloud resolve/composite + fog screen composite → NRD or RR guide relax → DLSS-RR → far cloud band → AE adapt → bloom → camera FX → display post → blit → present (FG-gated, off) → MC GUI/HUD.

### Self-trained micro-networks (11 active)

| Module | Shape | Size | Role |
|---|---|---|---|
| Auto-exposure residual | 12→16→16→4 | 616 params | histogram metering residual |
| Cloud froxel multiple scattering | 24→48→48→3 | 6,216 params | one inference per froxel replaces per-step sun shadow march (online residual) |
| Cloud temporal resolve | 24→16→16→3 | 1,112 params | raymarch temporal resolve |
| Cloud super-resolution | 24→32→32→3 | 2,448 params | cloud upscaling (strength 1.25) |
| Weather-map evolution | 12→16→16→4 | 1,704 params | coverage / type / top perturbation |
| Fog multiple scattering | 18→24→24→3 | 1,864 params | fog multiple scattering, sun tinting, ambient terms (online residual) |
| Full-spectrum neural sky | 18→24→24→3 | 1,864 params | sun/moon colour temperature, zodiacal light, airglow |
| Local tonemap | 8→16→16→4 | inline weights | 576-cell local tonemap (3×3 bilateral + EMA) |
| Water caustic resolve | 16→16→16→4 | 1,232 B | sharpness / ridge / trough / HDR weights |
| Water volume multiple scattering | 16→32→32→4 | 3,472 B (32×32×16 LUT) | underwater direct + ambient multiple scattering |
| NRC-LOD | 20→24→24→8 + two-level hash | 1,312 MLP params, 17,696 floats ≈ 69 KB | far-field neural radiance cache, on-GPU train→Adam→infer |

Notes: Dynamic weight sets ship for cloud froxel / weather / sky; `CloudNeuralMsWeights.h` is an archived header; the cirrus MLP is no longer in active source (only the offline trainer remains, `planeCloudEnabled=false`); offline trainers live in `tools/neural_cloud_ms/`.

### Measured performance

Same RTX 4070 Laptop throughout; **internal RT dispatch resolution varies with preset / upscale ratio** (707×376, 707×400, 1061×600 are all recorded). Frame rates vary with scene, weather and settings.

| Date / scene | Condition | Result |
|---|---|---|
| Baseline | 2122×1200 output, 16 chunks, FG off | **220 raw FPS** |
| 2026-11-25 heavy-light city | ~19.3k lights, RT dispatch 707×376 | frame mean **8.33 ms** (k1 0.90, k2sunb 0.20, k2loc 2.08, k2i 1.72, dlss 1.65, CPU 1.27, zero stalls) |
| 2026-12-20 outdoor | 707×400 internal → DLSS-RR 2122×1200 | median 8.03 ms baseline; after lossless bundle sky 0.162→0.136, K1 0.512→0.336 (28,933-light max 13.28→3.30), cloud march 0.664→0.637, resolve 0.385→0.353 |
| 2026-12-21 Greenfield 0.5.4 | 170 windows / 10,320 frames | wall 48.4 → 56.4 → 58.8 FPS; GPU 17.97 → 16.80 → 15.47 ms (64.6 FPS) |
| 2026-12-21 night far-field | M1+M2+M3 | night GPU 15.6 → ~11.8 ms |
| 2026-12-23 indoor high-poly | 25,140 frames | wall mean 64.6 FPS / median 69.5 FPS, GPU mean 14.06 ms / median 13.20 ms; model dynamic vertices 92k → 7k–17k/frame |
| 2026-12-23 close-up glass | worst window | 40.59 → 23.47 ms (23.0 → 42.6 FPS, −42%); k1g peak 15.48 → 5.66 ms; k2it 14.06 → 8.17 ms |
| 2026-12-23 night combo | after 3-way stop-gap | GPU mean 16.49 → 13.58 ms (60.6 → 73.6 FPS), p50 12.73 ms (78.6 FPS); wall mean 16.21 ms |

Nsight reference capture: active frame 10.42 ms, full trace 14.47 ms, 1,167,694 SM warp samples, GPC 2174.5 MHz.

### Requirements, building, running

- Minecraft Java Edition **26.3** (not bundled) and Fabric Loader **≥ 0.19.5**; **Windows x64** only; a GPU with Vulkan ray-tracing pipelines, acceleration structures and ray query that can run DLSS-RR; **Java 25+**; optional Distant Horizons ≥ 3.3.0 and Voxy.
- Java: `gradlew build` → `build/libs/orion-*.jar` + `build/distributions/orion-*.zip`. `processResources` runs `verifyBundledNatives` and `verifyBundledShaders` (recursively scans `src/main/resources/shaders/`, currently 188 `.spv` + 3 UDS `.bin` + 4 noise tables = 195 runtime resources; the list is generated automatically).
- Native: `cmake -S cpp -B cpp/build -G "Visual Studio 17 2022" -A x64` then `cmake --build cpp/build --config Release --target rtx_backend`. NVIDIA SDKs are not redistributed: populate `cpp/deps/streamline/include`, `cpp/deps/NRD/Include`, `cpp/deps/NRD/_Bin/Release/NRD.lib` and `cpp/deps/NRD/build/_deps/shadermake-build/Release/ShaderMakeBlob.lib` (NRD built with `NRD_STATIC_LIBRARY=ON`, `NRD_NRI=OFF`, `NRD_SUPPORTS_QUAD_INTRINSICS=OFF`). Prebuilt runtime DLLs (including Rust `orion_farfield.dll`) are checked in under `src/main/resources/natives/windows/`.
- Shader deploy: `_deploy_stale_spv.py` does incremental dirty detection over source + recursive include closure MD5 + full macro set + spv fingerprint; `--force` rebuilds all; three directories are hash-compared file by file; `spirv-dis` asserts Binding 93 and `fnArr=0`.
- Run: `gradlew runClient`. Settings: 1 hub page + 6 main pages + 7 advanced sub-pages, persisted to `config/rtx-settings.json`; shipped defaults in `rtx-settings.default.json` (328 keys). 300+ `ORION_*` switches (333 unique identifiers); common ones in `docs/env-switches.md` (81 gates). Design records in `docs/decisions/` (22), handoffs in `docs/handoff/` (22) and `docs/benchmarking.md`. CI (`.github/workflows/shader-check.yml`, Vulkan SDK 1.4.309.0) validates shader source ↔ SPV parity only; it builds neither the JAR nor the native DLL.

### Repository layout

```
cpp/backend/        C++ backend (57 files: frame graph, acceleration structures, geometry, water, clouds, lights, post, Streamline…)
cpp/shaders/        GLSL sources (118 .comp + 116 .glsl + 11 RT legs) and precompiled SPIR-V
src/client/java/    Fabric client integration (161 files: mixins, capture, settings UI, LOD, frame budget)
src/main/java/      mod entry points and configuration
src/main/resources/ fabric.mod.json, Windows natives, precompiled shaders (incl. uds/*.bin), default settings
tools/              offline trainers and asset bakers (neural_cloud_ms, aces2, water_caustics, rain_atlas, snow_atlas…)
rust/orion-farfield/    far-field Rust cdylib
docs/               env switches, decision records, handoffs, benchmarking
ci/                 shader parity check script
```

> The mod id is `orion`; the Java packages still use the template namespace `com.example`. Root-level `_ref/`, `_orion_early/`, `voxy-26.3-dev/`, `UE_5.8_install/`, `UDSCloud/`, `*.tmp*`, `shaders/`, `shaders_old/` are local references and historical caches, not part of the release.

### License

See [open provenance questions](SOURCE_GAPS.md) and [third-party notices](THIRD_PARTY_NOTICES.md). Orion's wave shader adapts Seascape by Alexander Alekseev (TDM) under [CC BY-NC-SA 3.0](https://creativecommons.org/licenses/by-nc-sa/3.0/).

Orion's own code and assets are released under the **MIT License** — see [LICENSE](LICENSE).

Redistributed third-party components keep their own licenses; full texts are in [`licenses/`](licenses), summarized in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md): NVIDIA RTX SDK binaries (DLSS / DLSS-RR / DLSS-G / DeepDVC / Reflex / Streamline), NRD and OMM (supplied at build time), Distant Horizons (LGPL-3.0, optional and not packaged), Dear ImGui (MIT), SHaRC (NVIDIA), tyndall-clouds (MIT), psrdnoise2 (MIT), bc7enc (MIT), OcclusionCulling (MIT), NVIDIA BlueNoise (MIT), Godot Cloud Demo, Lorc snowflake icons (CC BY 3.0), the ACES 2.0 CTL numeric tables (Apache-2.0), and Solar System Scope planet/sky textures (CC BY 4.0); lunar material comes from NASA SVS CGI Moon Kit (LROC / LOLA), the star map and outer-planet atlases from NASA SVS (NASA media usage guidelines), and planetary orbits from JPL approximate ephemerides.

### Trademarks and disclaimer

DLSS, Reflex, RTX and NVIDIA are trademarks of NVIDIA Corporation. Minecraft is a trademark of Mojang Studios. This project is **not affiliated with, endorsed by, or sponsored by** NVIDIA, Mojang, Microsoft or the Fabric project.