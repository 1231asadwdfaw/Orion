// Linux K2-I trace -> compose -> prepare. Reserve only the open (0.5, 1)
// interval of FP16 alpha. LOD training tests >0.5, aperture tags start at 2,
// STGI/debug use negatives. 0 = bypass, 1 = split with no distance.
// Uniform log steps keep the half-float rounding error small over long rays.
// Final K1 diffuse alpha only. A value below 0.5 keeps the raw bypass.
const float PRIME_LOD_BYPASS = 0.25;
// This tag is local to the final NRD diffuse image, never k2GiTraceImage.
const float PRIME_LOD_DIFFUSE = 2.0;
// Same channel after adding a nonzero night cache diffuse contribution.
const float PRIME_LOD_NIGHT_CACHE = 3.0;

bool primeLodFresh(ivec2 pixel, uint frame, float spp) {
    return spp >= 1.0 || ((uint(pixel.x + pixel.y) + frame) & 1u) == 0u;
}

bool primeLodMaterial(int material) { return material == 0 || material == 2; }
vec4 primeLodSignal(vec3 diffuse, vec3 scene) {
    if (any(isnan(diffuse)) || any(isinf(diffuse)) ||
        any(isnan(scene)) || any(isinf(scene)))
        return vec4(0,0,0,PRIME_LOD_BYPASS);
    return vec4(clamp(diffuse, vec3(0), clamp(scene, 0.0, 65504.0)), PRIME_LOD_DIFFUSE);
}
float primeHitTag(float distanceToHit) {
    if (!(distanceToHit > 0.0) || isinf(distanceToHit)) return 1.0;
    return 0.5 + clamp(log2(1.0 + distanceToHit) / 32.0, 1.0/2048.0, 0.5-1.0/2048.0);
}
bool primeHasHit(float tag) { return tag > 0.5 && tag < 1.0; }
float primeHitDistance(float tag) { return exp2((tag - 0.5) * 32.0) - 1.0; }
