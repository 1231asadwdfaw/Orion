# Orion 架构与工程参考文档

本目录只保留与**当前代码和现役渲染架构**对应的参考文档与设计决策依据。

## 主文档

- [项目总 README（中英双语：技术索引、架构与管线详解、文件索引、构建与打包）](../README.md)
- [C++ 后端模块地图（`cpp/backend/`）](../cpp/backend/README.md)
- [第三方组件声明与许可证](../THIRD_PARTY_NOTICES.md)
- [资产来源与授权待核清单](../SOURCE_GAPS.md)

## 本目录参考文档

- [基准测试与相机路径（`CameraPath` 录制/回放工具链）](benchmarking.md) — Java 侧 `com.example.client.bench` 配套说明。
- [设计决策记录索引](decisions/README.md) — 现役机制的取舍理由（代码中保留契约，本文记录“为什么这样定、排除了什么”）。

## 说明

历史开发交接（`HANDOFF-*`）、单次顾问咨询稿、已作废的改造方案、Distant Horizons / Voxy 外部集成记录以及旧 Rust 移植勘察稿已从仓库移除，仅保留在 Git 历史与本机开发备份中，避免与现役代码行为混淆。运行时与构建开关的权威来源为 `README.md`、`RTXSettingsConfig` / `RTXSettingsScreen.java` 与 `cpp/backend/Settings.cpp` / `Perf.cpp` 源码。
