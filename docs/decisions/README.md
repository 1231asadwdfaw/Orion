# 设计决策记录（现役机制）

本目录只保留仍对应当前代码中生效机制的设计取舍说明：代码里保留契约（生效值、开关、不变量），这里说明当初为什么这么选、哪些方案被实测排除。

| 文档 | 对应现役模块/文件 | 主题 |
|---|---|---|
| [mirror-psr.md](mirror-psr.md) | `rgen` 镜面 PSR / 稀疏渲染路径（`glossyConeSpread`） | 纯镜面 PSR 零锥角与稀疏渲染收益边界 |
| [russian-roulette.md](russian-roulette.md) | `rt_test.rgen` 俄罗斯轮盘（`rrSurvival`） | 生存率曲线推导及与参考实现的差异 |
| [god-rays.md](god-rays.md) | `cpp/shaders/volumetric_light.comp` | 体积光默认档位与取舍原则 |
| [volumetric-fog.md](volumetric-fog.md) | `cpp/shaders/volumetric_fog.glsl` | 体积雾参数车道、平台差异与编译期常量 |
| [water-wave-field.md](water-wave-field.md) | `cpp/shaders/water_wave_field.glsl` | 水面形态只由波方程场决定、移除解析波带 |
| [sun-shadow.md](sun-shadow.md) | `cpp/shaders/sun_shadow.glsl` | 太阳阴影图格式与调用约定取舍 |
| [nrd-tuning.md](nrd-tuning.md) | NRD 本地光去噪管线（`cpp/backend/`） | NRD 参数调优与噪声来源判定记录 |
| [omm-pool.md](omm-pool.md) | `cpp/backend/` OMM 缓冲分配 | OMM 缓冲池化策略 |
| [object-accounting.md](object-accounting.md) | `cpp/backend/` `ORION_MEM_OBJ_TRACK` | 宿主内存增长归因的对象创建计数诊断 |
