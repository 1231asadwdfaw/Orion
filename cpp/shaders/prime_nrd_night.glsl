// The scene caps (diffuse + subpixel emission) per channel. Reserve the
// visible emission first, then attenuate only the remaining diffuse once.
vec3 primeNightDiffuse(vec3 cacheAdd, vec3 emission, float transmittance) {
    return max(cacheAdd - max(emission, vec3(0)), vec3(0)) * transmittance;
}

vec4 primeNightSignal(vec4 base, vec3 added, vec3 scene) {
    vec4 result = primeLodSignal(base.rgb + added, scene);
    if (result.a == PRIME_LOD_DIFFUSE) result.a = PRIME_LOD_NIGHT_CACHE;
    return result;
}
