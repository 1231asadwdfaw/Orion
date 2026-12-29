import net.fabricmc.api.EnvType;
import net.fabricmc.loader.impl.launch.knot.Knot;

// Only bootstrap the class transformer. Never invoke the game entrypoint.
public final class HdrMixinTest {
    public static void main(String[] args) throws Exception {
        var loader = new Knot(EnvType.CLIENT).init(new String[] {"--gameDir", "."});
        for (String name : new String[] {"com.mojang.renderpearl.backend.vulkan.VulkanInstance",
                     "com.mojang.renderpearl.backend.vulkan.VulkanDevice",
                     "com.mojang.renderpearl.backend.vulkan.VulkanGpuSurface",
                     "com.mojang.blaze3d.pipeline.MainTarget",
                     "com.mojang.renderpearl.frontend.FrontendRenderPass",
                     "com.mojang.renderpearl.backend.vulkan.VulkanRenderPipeline",
                     "net.minecraft.client.Screenshot"}) {
            var type = Class.forName(name, false, loader);
            if (java.util.Arrays.stream(type.getDeclaredMethods())
                            .noneMatch(m
                                    -> m.getName().contains("orion$")
                                            || m.getName().contains("onInstanceCreatePre")))
                throw new AssertionError("missing transformer " + name);
            System.out.println("Verified " + name);
        }
        Class.forName("oriontest.HdrSmoke", true, loader)
                .getMethod("test", boolean.class)
                .invoke(null, Boolean.getBoolean("test.wsi"));
    }
}
