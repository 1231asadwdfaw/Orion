// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.platform;

import net.fabricmc.loader.api.FabricLoader;
import net.fabricmc.loader.api.ModContainer;

import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;
import java.util.stream.Stream;

/**
 * Fabric Loader implementation of {@link OrionPlatform.Backend}.
 * Loaded reflectively only when Fabric Loader is present.
 */
final class FabricPlatformBackend implements OrionPlatform.Backend {

    FabricPlatformBackend() {
    }

    @Override
    public boolean isModLoaded(String modId) {
        return FabricLoader.getInstance().isModLoaded(modId);
    }

    @Override
    public Path getGameDir() {
        return FabricLoader.getInstance().getGameDir();
    }

    @Override
    public Path getConfigDir() {
        return FabricLoader.getInstance().getConfigDir();
    }

    @Override
    public boolean visitModDirectory(String modId, String directory, OrionPlatform.ResourceVisitor visitor)
            throws IOException {
        final ModContainer mod = FabricLoader.getInstance().getModContainer(modId).orElse(null);
        if (mod == null) {
            return false;
        }

        final String normalizedDir = directory.replace('\\', '/').replaceAll("^/+|/+$", "");
        boolean foundDir = false;

        for (Path root : mod.getRootPaths()) {
            final Path dirRoot = normalizedDir.isEmpty() ? root : root.resolve(normalizedDir);
            if (!Files.isDirectory(dirRoot)) {
                continue;
            }
            foundDir = true;

            final List<Path> files;
            try (Stream<Path> stream = Files.walk(dirRoot)) {
                files = stream.filter(Files::isRegularFile).toList();
            }

            for (Path source : files) {
                final String rel = dirRoot.relativize(source).toString().replace('\\', '/');
                if (rel.isEmpty()) {
                    continue;
                }
                visitor.visit(rel, new OrionPlatform.ResourceSource() {
                    @Override
                    public InputStream open() throws IOException {
                        return Files.newInputStream(source);
                    }

                    @Override
                    public Path asPathOrNull() {
                        return source;
                    }
                });
            }
        }

        return foundDir;
    }
}
