// SPDX-License-Identifier: Apache-2.0
// Extended sRGB permits values above paper white (and small negative
// components from sharpening). UI blend functions keep their authored domain.
vec3 orionPqToUi(vec3 code, float white) {
    vec3 n = pow(max(code, vec3(0)), vec3(1.0 / PQ_M2));
    vec3 rgb = pow(max(n - PQ_C1, vec3(0)) / (PQ_C2 - PQ_C3 * n), vec3(1.0 / PQ_M1));
    rgb = inverse(REC709_TO_REC2020) * rgb * (POST_PQ_PEAK_NITS / max(white, 1.0));
    vec3 a = abs(rgb);
    return sign(rgb) * mix(1.055 * pow(a, vec3(1.0/2.4)) - 0.055,
                           12.92 * a, lessThanEqual(a, vec3(0.0031308)));
}
vec3 orionUiToPq(vec3 ui, float white) {
    vec3 a = abs(ui);
    vec3 linear = sign(ui) * mix(pow((a + 0.055) / 1.055, vec3(2.4)),
                                  a / 12.92, lessThanEqual(a, vec3(0.04045)));
    return encodePQ((REC709_TO_REC2020 * linear) * white);
}
