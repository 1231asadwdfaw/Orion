// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Mip 0, in atlas units. Keep both hit stages inside the same quad,
// including narrow pane strips. For connected edges skip the outer texel
// only when there is room for an interior texel on that axis.
vec2 glassAtlasUV(vec2 uv, vec2 lo, vec2 hi, vec2 texel, int flags)
{
    vec2 mid = (lo + hi) * 0.5;
    vec2 room = step(2.5 * texel, hi - lo);
    vec2 insetLo = vec2((flags & 1) != 0, (flags & 4) != 0) * room;
    vec2 insetHi = vec2((flags & 2) != 0, (flags & 8) != 0) * room;
    return clamp(uv, min(mid, lo + (0.5 + insetLo) * texel),
                     max(mid, hi - (0.5 + insetHi) * texel));
}
