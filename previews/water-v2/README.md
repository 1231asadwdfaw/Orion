# Seascape 大浪对照预览

原作者为 Alexander Alekseev（TDM），2014 年。[Seascape](https://www.shadertoy.com/view/Ms2SD1) 原作、改编的着色器和预览视频按 [CC BY-NC-SA 3.0](https://creativecommons.org/licenses/by-nc-sa/3.0/) 提供。原代码由用户提供，保留原署名和许可。发布或商业使用前请核对许可范围。

视频每段 8 秒。第一段直接渲染原作，第二段用原作的相机、天空与光照渲染改编波形，第三段换成平直低机位。后两段采用增强涌浪参数，保留了简化的浪峰白沫。颜色与反射仅用于对照，游戏的光追和材质没有参与录制。

- Seascape.glsl 保存输入的原始着色器。
- tdm_swell.glsl 将原作的双向波、噪声和逐层变换移植为围绕静水面的有符号高度场。改动包括按投影足迹过滤、斜视角先搜索最近的变号区间、区间内求根、限制近岸与远处的视差，以及按浪高和斜率限制白沫。
- compare.frag 复用原作镜头和光照，用于在相同场景比较两种波形。render.py 依赖 Python、ModernGL、Pillow、imageio-ffmpeg 和 Windows 微软雅黑字体。运行 python previews/water-v2/render.py movie 可生成视频。
- 从项目根目录运行 python previews/water-v2/check.py，在 cpp/build/surf-preview/tdm-check 的副本中替换波形并编译。不会部署到游戏目录。测试覆盖着色器编译，不覆盖帧耗时、地形交界、交互和光追反射。游戏适配仍以原水面命中为起点，不会改变碰撞和几何轮廓。
