// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// ModLampShapes.BOXES: class 3 owns its transmission bits, 16+ reserved for guides.
uint modLampPose(uint word)
{
    uint tag = word >> 27u;
    return (word & 3u) != 3u && (word & 60u) != 0u &&
           ((word >> 6u) & 31u) == 0u && tag <= 15u ? tag : 0u;
}

bool modLampAt(ivec3 cell)
{
    uint word;
    return vptReadSourceVoxel(cell, word) && modLampPose(word) != 0u;
}

// No dynamically indexed local tables in ray generation.
void modLampBox(uint pose, out vec3 center, out vec3 radius)
{
    switch (pose) {
    case 1u: center = vec3(8,4,8); radius = vec3(3,4,3); break;
    case 2u: center = vec3(8,8,8); radius = vec3(3,3,3); break;
    case 3u: center = vec3(8,12,8); radius = vec3(3,4,3); break;
    case 4u: center = vec3(8,5,8); radius = vec3(6,5,6); break;
    case 5u: center = vec3(8,8,8); radius = vec3(6,6,6); break;
    case 6u: center = vec3(8,11,8); radius = vec3(6,5,6); break;
    case 7u: center = vec3(8,2,8); radius = vec3(7,2,7); break;
    case 8u: center = vec3(8,14,8); radius = vec3(7,2,7); break;
    case 9u: center = vec3(8,8,8); radius = vec3(2,8,2); break;
    case 10u: center = vec3(8,8,8); radius = vec3(6,8,6); break;
    case 11u: center = vec3(3,8,8); radius = vec3(3,5,4); break;
    case 12u: center = vec3(13,8,8); radius = vec3(3,5,4); break;
    case 13u: center = vec3(8,8,3); radius = vec3(4,5,3); break;
    case 14u: center = vec3(8,8,13); radius = vec3(4,5,3); break;
    case 15u: center = vec3(8,8,8); radius = vec3(8,2,8); break;
    default: center = radius = vec3(8); break;
    }
    center *= 1.0/16.0;
    radius *= 1.0/16.0;
}
