// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Integral of a soft step centered at zero, with a 0.18-block half-width.
// Outside the transition it is exactly max(h,0).
vec4 rainStepIntegral(vec4 h)
{
    vec4 u = clamp(h*(1.0/0.36)+0.5,0.0,1.0);
    return 0.36*u*u*u*(1.0-0.5*u)+max(h-0.18,vec4(0.0));
}

// Cumulative vertical density of a layer with a soft base and top.
vec4 rainLayerIntegral(vec4 h, float top)
{
    h = clamp(h,vec4(-0.18),vec4(top+0.18));
    return rainStepIntegral(h)-rainStepIntegral(h-top);
}

// Integrate along the ray without dividing by a near-zero vertical slope.
vec4 rainLayerLength(vec4 h, float top, float dt, float slope)
{
    float span = dt*slope;
    if(span<0.003)
        return dt*(smoothstep(-0.18,0.18,h)-smoothstep(top-0.18,top+0.18,h));
    return max(vec4(0.0),rainLayerIntegral(h+0.5*span,top)
                       -rainLayerIntegral(h-0.5*span,top))/slope;
}

// Blend densities instead of heights: a cliff must not create an inclined fog sheet.
float rainFarTau(vec3 eye, vec3 dir, float begin, float end, float time, vec2 wind)
{
    // Anchor the final layer at the visible surface. Ascending above the
    // same patch must not periodically reset its partial segment.
    float t = min(end,56.0);
    float limit = max(begin,10.0);
    if(t<=limit) return 0.0;
    const float grid = float(TERRAIN_HEIGHT_RESOLUTION);
    const float extent = 2.0*TERRAIN_HEIGHT_EXTENT_XY;
    vec2 base = (eye.xz-terrainHeightCenterXZ())/extent+0.5;
    float tau = 0.0;
    float slope = abs(dir.y);
    // Horizontal views use 2 blocks, vertical views 0.8. The remaining
    // quadrature only samples horizontal variation and distance fades.
    float stepSize = 2.0/(1.0+1.5*slope);
    for(int i=0; i<58 && t>limit; ++i) {
        float dt = min(stepSize,t-limit);
        float d = t-0.5*dt;
        t -= dt;
        vec2 uv = base+dir.xz*(d/extent);
        // Center the gather on the chosen four texels. Hardware rounding
        // near a texel boundary must not disagree with our blend weights.
        vec2 texel = uv*grid-0.5;
        vec2 gatherUv = (floor(texel)+1.0)/grid;
        vec4 h = vec4(eye.y+dir.y*d)-textureGather(terrainHeightMap,gatherUv,0).wzxy;
        float edge = 0.18+0.5*dt*slope;
        if(all(greaterThan(h,vec4(1.0+edge))) || all(lessThan(h,vec4(-edge)))) continue;
        vec2 f = fract(texel);
        vec2 q = eye.xz+dir.xz*d-wind*time;
        // Band-limit the rolls to the four-block terrain footprint.
        float swell = sin(dot(q,vec2(0.51,0.24))+time*0.38);
        float body = 0.5+0.27*swell+0.23*cos(dot(q,vec2(-0.34,0.65))+swell-time*0.61);
        float top = 0.50+0.48*body;
        vec4 layer = rainLayerLength(h,top,dt,slope);
        vec2 rows = mix(layer.xz,layer.yw,f.x);
        float fade = smoothstep(10.0,15.0,d)*(1.0-smoothstep(24.0,56.0,d));
        tau += fade*mix(rows.x,rows.y,f.y)*(0.060+0.106*body);
    }
    return tau;
}
