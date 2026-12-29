package com.example.vulkan;

import com.mojang.renderpearl.api.GpuFormat;
import com.mojang.renderpearl.api.pipeline.ColorTargetState;
import com.mojang.renderpearl.api.pipeline.ShaderType;
import com.mojang.renderpearl.backend.api.BackendRenderPipeline.CreateInfo;
import com.mojang.renderpearl.backend.api.SpvModule;
import com.mojang.renderpearl.backend.vulkan.VulkanRenderPipeline;
import com.mojang.renderpearl.frontend.FrontendRenderPipeline;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * RTest's per-attachment HDR variants. RenderPearl 26.3 binds a compiled
 * pipeline, so retain the backend recipe only for eligible pipelines and
 * lazily create the variant at its first actual FP16 attachment.
 */
public final class HdrPipelines {
    private HdrPipelines() {}
    public interface Owner {
        Variants orion$variants();
    }

    // Original SPIR-V may have been closed by the time the first draw runs.
    // The Vulkan backend consumes only spv() and type() after reflection.
    private record SavedShader(ByteBuffer data, ShaderType type) implements SpvModule {
        SavedShader(SpvModule source) { this(copy(source.spv()), source.type()); }
        private static ByteBuffer copy(ByteBuffer source) {
            return ByteBuffer.allocateDirect(source.remaining())
                    .order(ByteOrder.nativeOrder())
                    .put(source.duplicate())
                    .flip();
        }
        public ByteBuffer spv() { return data.duplicate().order(data.order()); }
        public Reflection reflect() { throw new UnsupportedOperationException("Already reflected"); }
        public Reflection getReflectionInfoIfAvailable() { return null; }
        public void close() {}
    }

    public static List<ColorTargetState> adapt(List<ColorTargetState> states, int mask) {
        var targets = new ArrayList<>(states);
        for (int i = 0; i < targets.size(); i++) {
            var t = targets.get(i);
            if ((mask & (1 << i)) != 0 && t != null && t.format() == GpuFormat.RGBA8_UNORM)
                targets.set(i, new ColorTargetState(t.blendFunction(), GpuFormat.RGBA16_FLOAT, t.writeMask()));
        }
        return targets;
    }

    private static CreateInfo recipe(
            CreateInfo c, List<CreateInfo.Shader> shaders, List<ColorTargetState> targets) {
        return new CreateInfo(c.name(), shaders, c.vertexBuffers(), c.attribBindings(), c.uniforms(),
                c.pushConstantsSize(), c.depthStencilState(), c.polygonMode(), c.cull(), targets,
                c.primitiveTopology());
    }

    public static final class Variants {
        private final CreateInfo original;
        private final Map<Integer, FrontendRenderPipeline> cache = new HashMap<>();

        public Variants(CreateInfo info) {
            original = recipe(info,
                    info.shaders()
                            .stream()
                            .map(s
                                    -> new CreateInfo.Shader(
                                            s.name(), s.entryPoint(), new SavedShader(s.module())))
                            .toList(),
                    info.colorTargetStates());
        }

        public synchronized FrontendRenderPipeline get(FrontendRenderPipeline src, int mask) {
            return cache.computeIfAbsent(mask, key -> {
                var targets = adapt(original.colorTargetStates(), key);
                var device = ((VulkanRenderPipeline) src.backendRenderPipeline()).device();
                var pipeline =
                        VulkanRenderPipeline.compile(device, recipe(original, original.shaders(), targets));
                return new FrontendRenderPipeline(src.name(), pipeline, src.vertexFormats(),
                        src.uniformIndices(), src.uniforms(), targets, src.wantsDepthTexture(),
                        src.pushConstantSize());
            });
        }
        public synchronized void close() {
            cache.values().forEach(FrontendRenderPipeline::close);
            cache.clear();
        }
    }
}
