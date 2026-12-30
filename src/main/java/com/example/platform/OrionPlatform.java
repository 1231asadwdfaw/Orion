// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.platform;

import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Path;

/**
 * Loader-neutral platform facade for Fabric and NeoForge (MC 26.3 / Java 25).
 *
 * <p>This class intentionally avoids importing any {@code net.fabricmc.*} or
 * {@code net.neoforged.*} types so it can be safely referenced during early
 * Mixin plugin loading on either loader without triggering missing-class errors.</p>
 */
public final class OrionPlatform {

    public interface ResourceSource {
        InputStream open() throws IOException;

        /**
         * Returns the underlying filesystem {@link Path} if available (e.g. for fast
         * {@code Files.mismatch}), or {@code null} when only stream access exists.
         */
        default Path asPathOrNull() {
            return null;
        }
    }

    @FunctionalInterface
    public interface ResourceVisitor {
        void visit(String relativePath, ResourceSource source) throws IOException;
    }

    interface Backend {
        boolean isModLoaded(String modId);

        Path getGameDir();

        Path getConfigDir();

        boolean visitModDirectory(String modId, String directory, ResourceVisitor visitor) throws IOException;
    }

    private static final boolean NEOFORGE;
    private static final boolean FABRIC;
    private static final Backend BACKEND;

    static {
        final ClassLoader cl = OrionPlatform.class.getClassLoader();
        Backend detected = null;
        boolean isNeo = false;
        boolean isFab = false;

        if (isClassPresent("net.neoforged.fml.loading.FMLLoader", cl)) {
            try {
                detected = (Backend) Class.forName("com.example.platform.NeoForgePlatformBackend", true, cl)
                        .getDeclaredConstructor()
                        .newInstance();
                isNeo = true;
            } catch (Throwable failure) {
                System.err.println("[ORION-PLATFORM] Failed to initialize NeoForge backend: " + failure);
            }
        }

        if (detected == null && isClassPresent("net.fabricmc.loader.api.FabricLoader", cl)) {
            try {
                detected = (Backend) Class.forName("com.example.platform.FabricPlatformBackend", true, cl)
                        .getDeclaredConstructor()
                        .newInstance();
                isFab = true;
            } catch (Throwable failure) {
                System.err.println("[ORION-PLATFORM] Failed to initialize Fabric backend: " + failure);
            }
        }

        NEOFORGE = isNeo;
        FABRIC = isFab;
        BACKEND = detected != null ? detected : new FallbackBackend();
    }

    private OrionPlatform() {
    }

    private static boolean isClassPresent(String className, ClassLoader cl) {
        try {
            Class.forName(className, false, cl);
            return true;
        } catch (ClassNotFoundException | LinkageError ignored) {
            return false;
        }
    }

    public static boolean isNeoForge() {
        return NEOFORGE;
    }

    public static boolean isFabric() {
        return FABRIC;
    }

    public static boolean isModLoaded(String modId) {
        return BACKEND.isModLoaded(modId);
    }

    public static Path getGameDir() {
        return BACKEND.getGameDir();
    }

    public static Path getConfigDir() {
        return BACKEND.getConfigDir();
    }

    public static boolean visitModDirectory(String modId, String directory, ResourceVisitor visitor)
            throws IOException {
        return BACKEND.visitModDirectory(modId, directory, visitor);
    }

    private static final class FallbackBackend implements Backend {
        @Override
        public boolean isModLoaded(String modId) {
            return false;
        }

        @Override
        public Path getGameDir() {
            return Path.of(".").toAbsolutePath().normalize();
        }

        @Override
        public Path getConfigDir() {
            return getGameDir().resolve("config");
        }

        @Override
        public boolean visitModDirectory(String modId, String directory, ResourceVisitor visitor) {
            return false;
        }
    }
}
