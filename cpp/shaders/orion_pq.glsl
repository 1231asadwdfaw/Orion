// SPDX-License-Identifier: Apache-2.0
// Shared by the original display transform and Linux UI presentation.
const float POST_PQ_PEAK_NITS = 10000.0;
const mat3 REC709_TO_REC2020 = mat3(
    0.6274040, 0.0690970, 0.0163916,
    0.3292820, 0.9195400, 0.0880132,
    0.0433136, 0.0113612, 0.8955950);

const float PQ_M1 = 0.1593017578125;
const float PQ_M2 = 78.84375;
const float PQ_C1 = 0.8359375;
const float PQ_C2 = 18.8515625;
const float PQ_C3 = 18.6875;

vec3 encodePQ(vec3 linearNits)
{
    vec3 y = clamp(linearNits / POST_PQ_PEAK_NITS, vec3(0.0), vec3(1.0));
    vec3 n = pow(y, vec3(PQ_M1));
    return pow((vec3(PQ_C1) + PQ_C2 * n) / (vec3(1.0) + PQ_C3 * n), vec3(PQ_M2));
}
