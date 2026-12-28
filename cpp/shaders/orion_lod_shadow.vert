#version 460
// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0

// ============================================================================
// Orion Built-in Far-Field LOD Orthogonal Sun Shadow Pass - Vertex Shader
//
// Zero-fragment depth-only rasterization from the exact same SSBO quad pool
// (binding 1 & 4) as orion_lod.vert. Skips water quads (matId == 1u).
// ZERO local arrays (funcArr=0).
// ============================================================================

layout(set = 0, binding = 1, std430) readonly buffer OrionLodQuadPool
{
    uvec2 quads[];
} quadPool;

struct OrionLodSliceMeta
{
    vec4 originAndXzStep;   // xyz = slice world origin, w = float(xzStep)
    vec4 yStepLodFirstQuad; // x = float(yStep), y = float(lodLevel), z = uintBitsToFloat(firstQuad), w = pad
};

layout(set = 0, binding = 4, std430) readonly buffer OrionLodSliceTable
{
    OrionLodSliceMeta slices[];
} sliceTable;

layout(push_constant) uniform OrionLodShadowPush
{
    mat4 sunViewProj;
} pc;

void main()
{
    OrionLodSliceMeta sm = sliceTable.slices[uint(gl_InstanceIndex)];
    uint firstQuad = floatBitsToUint(sm.yStepLodFirstQuad.z);

    uint vIdx = uint(gl_VertexIndex);
    uint quadIdx = firstQuad + (vIdx / 6u);
    uint rawC = vIdx % 6u;
    uint corner = (rawC < 3u) ? rawC : ((rawC == 3u) ? 0u : (rawC - 1u));

    uvec2 q = quadPool.quads[quadIdx];
    uint w0 = q.x;
    uint w1 = q.y;

    uint matId = (w1 >> 24u) & 7u;
    if(matId == 1u)
    {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        return;
    }

    float lx = float(w0 & 31u);
    float ly = float((w0 >> 5u) & 31u);
    float lz = float((w0 >> 10u) & 31u);
    float gw = float(((w0 >> 15u) & 31u) + 1u);
    float gh = float(((w0 >> 20u) & 31u) + 1u);
    uint faceDir = (w0 >> 25u) & 7u;

    float xzStep = sm.originAndXzStep.w;
    float yStep = sm.yStepLodFirstQuad.x;

    float x0 = lx * xzStep;
    float y0 = ly * yStep;
    float z0 = lz * xzStep;
    float dx = gw * xzStep;
    float dy = gh * yStep;
    float dz = gw * xzStep;

    vec3 localPos = vec3(0.0);
    if(faceDir == 0u) // +X
    {
        float x = x0 + xzStep;
        float top = y0 + dy;
        float z1 = z0 + dz;
        if(corner == 0u)      localPos = vec3(x, top, z0);
        else if(corner == 1u) localPos = vec3(x, top, z1);
        else if(corner == 2u) localPos = vec3(x, y0,  z1);
        else                  localPos = vec3(x, y0,  z0);
    }
    else if(faceDir == 1u) // -X
    {
        float top = y0 + dy;
        float z1 = z0 + dz;
        if(corner == 0u)      localPos = vec3(x0, top, z1);
        else if(corner == 1u) localPos = vec3(x0, top, z0);
        else if(corner == 2u) localPos = vec3(x0, y0,  z0);
        else                  localPos = vec3(x0, y0,  z1);
    }
    else if(faceDir == 2u) // +Y
    {
        float y = y0 + yStep;
        float x1 = x0 + dx;
        float z1 = z0 + gh * xzStep;
        if(corner == 0u)      localPos = vec3(x0, y, z0);
        else if(corner == 1u) localPos = vec3(x0, y, z1);
        else if(corner == 2u) localPos = vec3(x1, y, z1);
        else                  localPos = vec3(x1, y, z0);
    }
    else if(faceDir == 3u) // -Y
    {
        float x1 = x0 + dx;
        float z1 = z0 + gh * xzStep;
        if(corner == 0u)      localPos = vec3(x0, y0, z0);
        else if(corner == 1u) localPos = vec3(x1, y0, z0);
        else if(corner == 2u) localPos = vec3(x1, y0, z1);
        else                  localPos = vec3(x0, y0, z1);
    }
    else if(faceDir == 4u) // +Z
    {
        float z = z0 + xzStep;
        float x1 = x0 + dx;
        float top = y0 + dy;
        if(corner == 0u)      localPos = vec3(x1, top, z);
        else if(corner == 1u) localPos = vec3(x0, top, z);
        else if(corner == 2u) localPos = vec3(x0, y0,  z);
        else                  localPos = vec3(x1, y0,  z);
    }
    else // 5u (-Z)
    {
        float x1 = x0 + dx;
        float top = y0 + dy;
        if(corner == 0u)      localPos = vec3(x0, top, z0);
        else if(corner == 1u) localPos = vec3(x1, top, z0);
        else if(corner == 2u) localPos = vec3(x1, y0,  z0);
        else                  localPos = vec3(x0, y0,  z0);
    }

    vec3 worldPos = sm.originAndXzStep.xyz + localPos;
    gl_Position = pc.sunViewProj * vec4(worldPos, 1.0);
}
