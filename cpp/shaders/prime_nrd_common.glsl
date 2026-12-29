// Adapted from RTest src/main/resources/prime/shaders/nrd_motion.comp
// (GPL-3.0, see META-INF/licenses/rtest/LICENSE in the Linux build).
// Orion RR already supplies base*(1-metallic) and rrEnvBRDFApprox2(F0).
// Use the same factors in both directions without re-evaluating Fresnel.
void primeFactors(vec3 base, vec3 env, float roughness, out vec3 diff, out vec3 spec) {
    env = clamp(env, 0.0, 1.0);
    diff = mix(vec3(0.02), vec3(1.0), (1.0 - env) * clamp(base, 0.0, 1.0));
    spec = mix(vec3(0.02), vec3(1.0), env * mix(0.1, 1.0, clamp(roughness, 0.0, 1.0)));
}

float primeNormHit(float hit, float z, float roughness) {
    if (!(hit > 0.0) || isinf(hit)) return 1.0;
    float spread = (1.0 - exp2(-200.0 * roughness * roughness)) * sqrt(roughness);
    float scale = (3.0 + 0.1 * z) * mix(20.0, 1.0, spread);
    return clamp(hit / scale, 1.0 / 65504.0, 1.0);
}

float primeLuma(vec3 rgb) { return dot(rgb, vec3(0.2126, 0.7152, 0.0722)); }

vec3 primeSoftLimit(vec3 rgb) {
    // RTest's 256 linear knee, using natural log for unit slope at the join.
    // Scale all channels together before conversion to FP16 YCoCg.
    float luma = primeLuma(rgb);
    if (luma > 256.0)
        rgb *= 256.0 * (1.0 + log(luma / 256.0)) / luma;
    return min(rgb, vec3(65504.0));
}
