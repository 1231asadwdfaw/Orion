// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.access;

import com.mojang.blaze3d.platform.NativeImage;

public interface SpriteContentsExtension {
    NativeImage fabric_getNormalImage();
    void fabric_setNormalImage(NativeImage image);

    NativeImage fabric_getSpecularImage();
    void fabric_setSpecularImage(NativeImage image);

    void fabric_releasePbrImages();
}