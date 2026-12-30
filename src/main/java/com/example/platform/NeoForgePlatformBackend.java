// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.platform;

import net.neoforged.fml.ModList;
import net.neoforged.fml.jarcontents.JarContents;
import net.neoforged.fml.loading.FMLLoader;
import net.neoforged.fml.loading.FMLPaths;
import net.neoforged.fml.loading.LoadingModList;
import net.neoforged.neoforgespi.language.IModFileInfo;
import net.neoforged.neoforgespi.locating.IModFile;

import java.io.IOException;
import java.io.InputStream;
import java.io.UncheckedIOException;
import java.nio.file.Path;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * NeoForge / FML 12 implementation of {@link OrionPlatform.Backend}.
 * Loaded reflectively only when NeoForge FML is present.
 */
final class NeoForgePlatformBackend implements OrionPlatform.Backend {

    NeoForgePlatformBackend() {
    }

    @Override
    @SuppressWarnings("removal")
    public boolean isModLoaded(String modId) {
        final ModList modList = ModList.get();
        if (modList != null) {
            return modList.isLoaded(modId);
        }

        final FMLLoader fmlLoader = FMLLoader.getCurrentOrNull();
        if (fmlLoader != null) {
            final LoadingModList loading = fmlLoader.getLoadingModList();
            if (loading != null) {
                return loading.getModFileById(modId) != null;
            }
        }

        final LoadingModList loading = LoadingModList.get();
        return loading != null && loading.getModFileById(modId) != null;
    }

    @Override
    public Path getGameDir() {
        final Path fmlGameDir = FMLPaths.GAMEDIR.get();
        if (fmlGameDir != null) {
            return fmlGameDir;
        }
        final FMLLoader fmlLoader = FMLLoader.getCurrentOrNull();
        if (fmlLoader != null && fmlLoader.getGameDir() != null) {
            return fmlLoader.getGameDir();
        }
        return Path.of(".").toAbsolutePath().normalize();
    }

    @Override
    public Path getConfigDir() {
        final Path fmlConfigDir = FMLPaths.CONFIGDIR.get();
        if (fmlConfigDir != null) {
            return fmlConfigDir;
        }
        return getGameDir().resolve("config");
    }

    @Override
    public boolean visitModDirectory(String modId, String directory, OrionPlatform.ResourceVisitor visitor)
            throws IOException {
        final IModFileInfo modFileInfo = findModFileInfo(modId);
        if (modFileInfo == null) {
            return false;
        }
        final IModFile modFile = modFileInfo.getFile();
        if (modFile == null) {
            return false;
        }
        final JarContents contents = modFile.getContents();
        if (contents == null) {
            return false;
        }

        String normalizedDir = directory.replace('\\', '/');
        while (normalizedDir.startsWith("/")) {
            normalizedDir = normalizedDir.substring(1);
        }
        while (normalizedDir.endsWith("/")) {
            normalizedDir = normalizedDir.substring(0, normalizedDir.length() - 1);
        }
        final String prefix = normalizedDir.isEmpty() ? "" : normalizedDir + "/";
        final AtomicBoolean foundAny = new AtomicBoolean(false);

        try {
            contents.visitContent(normalizedDir, (entryPath, jarRes) -> {
                if (entryPath == null || jarRes == null) {
                    return;
                }
                String normalizedEntry = entryPath.replace('\\', '/');
                while (normalizedEntry.startsWith("/")) {
                    normalizedEntry = normalizedEntry.substring(1);
                }
                if (normalizedEntry.isEmpty() || normalizedEntry.endsWith("/")) {
                    return;
                }
                final String rel;
                if (prefix.isEmpty()) {
                    rel = normalizedEntry;
                } else if (normalizedEntry.startsWith(prefix)) {
                    rel = normalizedEntry.substring(prefix.length());
                } else {
                    return;
                }
                if (rel.isEmpty() || rel.endsWith("/")) {
                    return;
                }
                foundAny.set(true);
                try {
                    visitor.visit(rel, new OrionPlatform.ResourceSource() {
                        @Override
                        public InputStream open() throws IOException {
                            return jarRes.open();
                        }
                    });
                } catch (IOException io) {
                    throw new UncheckedIOException(io);
                }
            });
        } catch (UncheckedIOException wrapped) {
            throw wrapped.getCause();
        }

        return foundAny.get();
    }

    @SuppressWarnings("removal")
    private static IModFileInfo findModFileInfo(String modId) {
        final ModList modList = ModList.get();
        if (modList != null) {
            final IModFileInfo info = modList.getModFileById(modId);
            if (info != null) {
                return info;
            }
        }

        final FMLLoader fmlLoader = FMLLoader.getCurrentOrNull();
        if (fmlLoader != null) {
            final LoadingModList loading = fmlLoader.getLoadingModList();
            if (loading != null) {
                final IModFileInfo info = loading.getModFileById(modId);
                if (info != null) {
                    return info;
                }
            }
        }

        final LoadingModList loading = LoadingModList.get();
        return loading != null ? loading.getModFileById(modId) : null;
    }
}
