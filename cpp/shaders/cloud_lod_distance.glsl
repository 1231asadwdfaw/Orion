// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// K1 hits clear the LOD ray length. The fallback binding is normalized
// scene depth, so it cannot pass the >1 test. Use linear T at every range.
layout(r32f, set = 0, binding = CLOUD_LOD_BINDING) uniform readonly image2D cloudLodRayLength;
float cloudLodDistance(ivec2 px, float raw)
{
    if (raw > 0.0 && int(cam.dhFarFieldLight.x + 0.5) == 16 &&
        all(lessThan(px, imageSize(cloudLodRayLength))))
    {
        float t = imageLoad(cloudLodRayLength, px).r;
        if (t > 1.0) return t;
    }
    return 1.0e30;
}

#ifdef CLOUD_LOD_SCREEN
ivec2 lodScreenPixel(vec2 uv)
{
    ivec2 sz = textureSize(sceneDepth,0);
    return clamp(ivec2(floor(uv*vec2(sz) - cam.cloudLightParams.xy)),ivec2(0),sz-1);
}
float lodScreenBlocker(ivec2 px)
{
    return cloudLodDistance(px, texelFetch(sceneDepth, px, 0).r);
}
// A tap represents integrated light. Reject a tap with its first or
// representative scattering point beyond the receiver. Never interpolate Z.
bool cloudBehindLod(vec2 depths, float limit)
{
    return limit < 1.0e29 && (!(depths.x > 0.0 && depths.x < limit) ||
           (depths.y > 0.0 && depths.y < 1.0e6 && depths.y >= limit));
}
#endif
