# 来源与授权待核清单

核查基线为 Orion eabe237。下表区分来源、制作记录和许可。缺少记录不能证明素材来自某个外部产品。文件摘要用于识别本次核查的版本。

## 暂未确认原始出处

| 路径 | 已知信息 | 仍需补充 |
|---|---|---|
| `src/main/resources/shaders/uds/` 下的三份 BIN | b2f1a3e 引入，Clouds.cpp 按旧名加载。14d9c5c 将模式名改为 Dynamic。 | 三份纹理各自的原文件、作者、生成或导出过程、允许分发的依据。仅凭 UDS 名称无法确认供应方。 |
| `src/main/resources/assets/orion/icon.png` | 9eedc08 已有该图标，fabric.mod.json 引用 | 原作者或项目自制说明及源文件。 |
| `cloud_weather_nubis_512.rgba8` 的输入 `weather.bmp` | 本地 Godot 示例中的原图经重算与发布数据逐字节一致。 | 示例许可分别列出了代码和大气着色器，未单列原位图。需追溯位图原作者与许可。 |

## 已有来源线索，记录尚不完整

- `cpp/backend/*Neural*Weights*.h` 及根目录权重副本。头文件和本地训练工具记录了生成过程，尚缺逐个权重对应的训练输入、版本和可复现校验。尤其需要核查 Dynamic 模型是否使用了上表的纹理。
- `com.example.client.cull` 中的调度策略。Java 注释指向 tr7zw，需区分独立实现与直接移植，并核实对应版本或单独授权。LogisticsCraft 的 MIT 文本仅覆盖其自身代码。
- `rt_end_atlas.png` 和 `rt_star_map.png`。制作脚本和历史署名见 END_SKY_CREDITS.txt。尚缺最终图集逐通道的输入版本及构建记录，不能把历史象限说明直接套用到现版。
- 本地预览目录之外的 `grasscheck9469.jpg` 和 `previews/water-v1/Water-preview.mp4` 未找到明确制作记录，未随本次提交上传。其他水面预览的脚本和署名见 previews 目录。

## 复核范围

核查跟踪文件、发行资源、相关本地制作工具和历史注释。未逐行判定所有代码的原创性，也未审核个人存档、缓存、第三方开发环境或未分发的参考库内部全部文件。记录来源不代表已获得额外许可。

## 核查时的 SHA-256


- icon.png  `e7681741df50ccd1fa3c35e7e4d1db63d7122f3356f2d79f86c09180b3369ec0`

- cloud_weather_nubis_512.rgba8  `008696c27e2bf6c2828de1fe7fc3cffa630efa6b5bb5301b2037eb4efe25a55d`

- uds_2d_pack_1024_rgba8.bin  `2b09c48fb86047ec5d3b75c01a1fb91aa96e972c43d34b4366ec0d64c7071519`

- uds_cells_128x128x128_rgba8.bin  `6ad5ee32c9f0007045087c2b140abbb508ab05a846aad92c0c4d1ea0fdef7776`

- uds_formation_256x256x128_rgba8.bin  `017eff7c0768bbfac945e7667a7039063ac94752d89b744684706f10f3629117`
