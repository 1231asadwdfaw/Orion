// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Optional one-frame diagnostic buffer. .xy is reserved for solar factors.
layout(buffer_reference, std430, buffer_reference_align=4) buffer CloudLodStats {
    uint counts[32];
};
bool auditCloudLod(ivec2 px)
{
    return any(notEqual(cam.lodFactorAddress.zw, uvec2(0))) &&
           all(equal(px & 7, ivec2(3)));
}
void auditCloudAdd(uint lane, uint amount)
{
    CloudLodStats stats = CloudLodStats(uint64_t(cam.lodFactorAddress.z) |
                                      (uint64_t(cam.lodFactorAddress.w) << 32));
    atomicAdd(stats.counts[lane], amount);
}
