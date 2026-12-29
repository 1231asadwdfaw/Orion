# Linux / RADV 实验性移植

开发中，暂不建议合并或分发构建产物。测试基线为 Orion `ab2768d`、Minecraft 26.3 Fabric、JDK 25、RX 7800 XT 和 KDE Wayland。尚未验证 Windows 回归和其他显卡。

## 本地构建

从仓库根目录运行。脚本依赖本机已有的 Gradle / Loom 26.3 缓存和 Cargo 离线缓存，具体依赖版本见 [classpath.py](classpath.py)。还需要 GCC、CMake、Ninja、Vulkan 开发包、glslang、SPIRV-Tools、Rust、Python 3.11+ 和 unzip。尚未打通全新环境的一键构建。

- `ORION_JDK` 指向 JDK 25 根目录。
- `ORION_RT_ROOT` 指向只读的外部 RTest 工程。当前打包需要 `src/main/resources/rtest/natives/linux-x86_64/libprime_nrd.so`（ABI 8，NRD 4.17.3）、LICENSE 以及 build.sh 中列出的 third_party 许可文件。仅有本仓库无法生成该库。
- FSR 4.1.1 为可选项。若 RTest 根目录下存在匹配脚本校验值的 `FSR-4.1.1-linux-main.zip`，可构建 Linux Vulkan INT8 路径。可用 `ORION_BUILD_FSR4=0` 跳过。外部运行库和模型未随移植提交。
- [第三方说明](../THIRD_PARTY_NOTICES.md) 列出改编着色器的来源。合并前还需核对依赖、源码和构建产物的许可范围。

```sh
bash linux/build.sh
python3 -m unittest discover -s linux/tests -p 'test_*.py'
bash linux/experiments/replay.sh
bash linux/tests/test-resize.sh
```

产物位于 `build/libs/orion-linux.jar`。隔离启动器读取本地 `~/.minecraft/versions/26.3-Fabric` 的版本信息、游戏库和 Fabric API，实例写入 `run/linux`。测试时请用存档副本。

```sh
# 启动隔离实例
python3 linux/run.py
# 临时请求 Wayland HDR10 PQ，需要显示器和合成器支持
SDL_VIDEO_DRIVER=wayland ORION_HDR=1 python3 linux/run.py
# 使用已准备好的 run/linux/saves/OrionTest，记录耗时与降噪覆盖率
ORION_DENOISER=nrd ORION_NRD_COVERAGE=60 python3 linux/record.py --record
```

记录器将本地日志、配置副本和统计写入仓库上级的“测试记录”目录。覆盖率衡量送入 NRD 的像素比例。GPU 主计时未单列 UI 合成后的 PQ 输出。高显存占用下大窗口性能下降明显，连续拖动采样滑块等操作曾触发设备丢失。
