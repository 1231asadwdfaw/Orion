// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Direct sunlight in fog only. Preserve the solar/lunar handover and the
// diffuse sky contribution. skyParams1.z fades from 1 to 0 for dry overcast.
float fogDirectSunAmount(float sunElevation)
{
    return skyDirectSunAmount(sunElevation) * cam.skyParams1.z;
}
