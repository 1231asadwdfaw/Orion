package com.example.client.mixin;

import com.example.vulkan.LinuxHdr10;
import com.mojang.renderpearl.api.GpuFormat;
import com.mojang.renderpearl.api.buffers.GpuBuffer;
import com.mojang.renderpearl.api.textures.GpuTexture;
import java.nio.ByteBuffer;
import java.util.function.Consumer;
import net.minecraft.client.Screenshot;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Redirect;

@Mixin(Screenshot.class)
public abstract class HdrScreenshotMixin {
    // RTest's byte-offset readback for full size and downscaled F2 captures.
    // Orion stores extended sRGB here, so no second transfer curve is needed.
    @Redirect(method = "lambda$takeScreenshot$1",
            at = @At(value = "INVOKE", target = "Ljava/nio/ByteBuffer;getInt(I)I"), require = 2)
    private static int
    orion$pixel(ByteBuffer pixels, int offset, GpuBuffer staging, int h, int scale, int w, GpuTexture texture,
            Consumer<?> callback) {
        if (!LinuxHdr10.floating() || texture.getFormat() != GpuFormat.RGBA16_FLOAT)
            return pixels.getInt(offset);
        return LinuxHdr10.screenshot(pixels, offset);
    }
}
