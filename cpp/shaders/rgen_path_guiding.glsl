// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifdef ORION_K2_INDIRECT_TRACE_ONLY
// Two 512 KiB banks at the end of binding 100. See preparePathGuide in
// Sharc.cpp. A dispatch only samples the previous frame, never its own writes.
const uint GUIDE_CELLS = 16384u;
const uint GUIDE_STRIDE = 8u;

uint guideBin(vec3 d)
{
    vec3 a = abs(d);
    uint i = a.x >= max(a.y,a.z) ? 0u : (a.y >= a.z ? 1u : 2u);
    return 2u*i + (d[i] < 0.0 ? 1u : 0u);
}

// The low 12K slots hold block faces. Reserve 4K for 4x4 tiles on
// the same plane. Never round the perpendicular coordinate into the tile.
const uint GUIDE_FINE = 12288u;
uint guideKeyForFace(ivec3 cell, uint face)
{
    cell.x = cell.x*6 + int(face);
    return vliHash32(cell) | 0x80000000u;
}

uvec3 guideKeys(vec3 p, vec3 n)
{
    uint face = guideBin(n);
    uint a = (face/2u + 1u) % 3u;
    uint b = (face/2u + 2u) % 3u;
    vec3 pos = p + 0.01*n;
    ivec3 cell = ivec3(floor(pos));
    ivec3 tile = cell;
    tile[a] >>= 2;
    tile[b] >>= 2;
    // Also cover tile boundaries, without a scan of all four neighbours.
    vec3 delta = fract(pos)-0.5;
    uint edge = abs(delta[a]) > abs(delta[b]) ? a : b;
    ivec3 neighbour = cell;
    neighbour[edge] += delta[edge] < 0.0 ? -1 : 1;
    return uvec3(guideKeyForFace(cell,face), guideKeyForFace(tile,face),
                 guideKeyForFace(neighbour,face));
}

uint guideOffset(uint key, uint frame, bool sharedTile)
{
    uint bankSize = GUIDE_CELLS * GUIDE_STRIDE;
    uint slot = sharedTile ? GUIDE_FINE + (key & 4095u) : key % GUIDE_FINE;
    return uint(k2iSparseCompact.activeCoords.length()) - 2u*bankSize
         + (frame & 1u)*bankSize + slot*GUIDE_STRIDE;
}

// Cell layout: key, sample count, energy, biased XYZ first moment, peak,
// V4 sum of squared energy. 1024 samples plus a late history merge
// of 96 fit uint32 even at peak energy (3.975^2 * 131072 per sample).
uint guideCountLimit()
{
    return cam.rtSampleParams.z == 3.0 ? 1024u : 65536u;
}

// 2026-12-29 Batch 2: 2-Lobe Parallax-Aware Path Guiding (0 extra VRAM, 0 C++ resize, 0 local arrays).
// Partitions the under-utilized 4096-slot 4x4 sharedTile bank into two zero-self-collision
// horizontal half-space lobes (key and key^0x40000800u), enabling true 2-lobe energy-weighted
// guiding in two-window/corridor rooms + 3-tier concentration (8/16/32) on fine 1m parallax cells.
// Strictly unbiased 3-component folded mixture PDF with >=30% defensive cosine floor.
// Rollback: set ORION_PATH_GUIDE_2LOBE_OPT 0.
#ifndef ORION_PATH_GUIDE_2LOBE_OPT
#define ORION_PATH_GUIDE_2LOBE_OPT 1
#endif

#if ORION_PATH_GUIDE_2LOBE_OPT
uint guideSplitAxis(vec3 geomN)
{
    uint face = guideBin(geomN);
    // Split walls along their horizontal tangent (Z for +-X walls, X for +-Z walls),
    // and floors/ceilings along X. Zero dynamic vector indexing.
    return (face / 2u == 0u) ? 2u : 0u;
}

uint guideTileAltKey(uint tileKey)
{
    // Preserves bit 31 (nonzero tag), flips bit 30 (distinct key) and bit 11 (+2048 mod 4096 slot)
    // so Lobe 0 and Lobe 1 of the same tile are mathematically guaranteed never to collide.
    return tileKey ^ 0x40000800u;
}

uint guideTileLobeKey(uint tileKey, vec3 dir, uint splitAxis)
{
    bool posHalf = (splitAxis == 2u) ? (dir.z >= 0.0) : (dir.x >= 0.0);
    return posHalf ? tileKey : guideTileAltKey(tileKey);
}

float guidePowerTier(float x, uint tier)
{
    float a = max(x, 0.0);
    a *= a; // ^2
    a *= a; // ^4
    a *= a; // ^8
    if(tier == 0u) return a;
    a *= a; // ^16
    return (tier >= 2u) ? (a * a) : a;
}

float guideDensityTier(vec3 axis, uint tier, vec3 dir, vec3 mirrored)
{
    float norm = (tier >= 2u) ? 16.5 : ((tier == 1u) ? 8.5 : 4.5);
    return norm * (guidePowerTier(dot(axis, dir), tier)
                 + guidePowerTier(dot(axis, mirrored), tier));
}

float guideProposalEx(uint key, bool sharedTile, vec3 n, out vec3 axis, out uint tier, out float meanEnergy)
{
    axis = n;
    tier = 0u;
    meanEnergy = 0.0;
    uint base = guideOffset(key, cam.frameCount ^ 1u, sharedTile);
    if(k2iSparseCompact.activeCoords[base] != key) return 0.0;
    uint count = min(k2iSparseCompact.activeCoords[base+1u], guideCountLimit());
    if(count < 8u) return 0.0;
    float total = float(k2iSparseCompact.activeCoords[base+2u]);
    if(total < 2.0*float(count)) return 0.0;
    vec3 m = vec3(k2iSparseCompact.activeCoords[base+3u],
                  k2iSparseCompact.activeCoords[base+4u],
                  k2iSparseCompact.activeCoords[base+5u]) * (2.0/total) - 1.0;
    float r = length(m);
    if(r < 0.45) return 0.0;
    axis = m/r;
    float facing = dot(axis, n);
    if(facing <= 0.0) return 0.0;

    float side = length(m - n*dot(n, m));
    // Half-space tile lobes naturally carry a small sideways mean under uniform light;
    // require a stronger sideways threshold on sharedTile so uniform rooms stay cosine-dominated.
    float sideSignal = sharedTile ? smoothstep(0.28, 0.62, side) : smoothstep(0.12, 0.52, side);
    float signal = max(smoothstep(0.70, 0.94, r), sideSignal);
    float peak = float(k2iSparseCompact.activeCoords[base+6u]);
    float confidence = smoothstep(7.0, 32.0, float(count))
                     * (1.0 - smoothstep(0.35, 0.9, peak/total));
    if(!sharedTile)
    {
        tier = (r > 0.93 && confidence > 0.70) ? 2u
             : ((r > 0.85 && confidence > 0.55) ? 1u : 0u);
    }
    meanEnergy = total / float(count);
    return 0.6 * signal * confidence;
}
#endif

float guidePower(float x, bool narrow)
{
    float a = max(x, 0.0);
    a *= a;
    a *= a;
    a *= a;
    return narrow ? a*a*a*a : a;
}

// Returns an axis and a proposed mixture probability. Only read history;
// the current frame is a write-only training target until the next dispatch.
float guideProposal(uint key, bool sharedTile, vec3 n, out vec3 axis, out bool narrow)
{
    axis = n;
    narrow = false;
    uint base = guideOffset(key, cam.frameCount ^ 1u, sharedTile);
    if(k2iSparseCompact.activeCoords[base] != key) return 0.0;
    uint count = min(k2iSparseCompact.activeCoords[base+1u], guideCountLimit());
    if(count < 8u) return 0.0;
    float total = float(k2iSparseCompact.activeCoords[base+2u]);
    if(total < 2.0*float(count)) return 0.0;
    vec3 m = vec3(k2iSparseCompact.activeCoords[base+3u],
                  k2iSparseCompact.activeCoords[base+4u],
                  k2iSparseCompact.activeCoords[base+5u]) * (2.0/total) - 1.0;
    float r = length(m);
    if(r < 0.45) return 0.0;
    axis = m/r;
    float facing = dot(axis,n);
    if(facing <= 0.0) return 0.0;

    // Uniform light under cosine sampling has E[dir] = 2*n/3.
    // A sideways shift can be useful even for a moderately broad lobe.
    float side = length(m - n*dot(n,m));
    float signal = max(smoothstep(0.70,0.94,r), smoothstep(0.12,0.52,side));
    float peak = float(k2iSparseCompact.activeCoords[base+6u]);
    float confidence = smoothstep(7.0,32.0,float(count))
                     * (1.0-smoothstep(0.35,0.9,peak/total));
    narrow = !sharedTile && r > 0.93 && confidence > 0.7;
    return 0.6*signal*confidence;
}

// Fold both lobes into the receiving hemisphere. The mirror preimage
// contributes to the density even when the cosine proposal was selected.
float guideDensity(vec3 axis, bool narrow, vec3 dir, vec3 mirrored)
{
    return (narrow ? 16.5 : 4.5)*(guidePower(dot(axis,dir),narrow)
                              + guidePower(dot(axis,mirrored),narrow));
}

// Thin only genuinely stable local GI. The old bank and camera transforms
// determine the budget before sampling, independently of the new direction.
float guideKeepProbability(uint key, float localP, float distanceToHit)
{
    if(localP <= 0.10 || cam.historyValid == 0u || cam.giRayParams.y > 0.5)
        return 1.0;
    float shift = distance(cam.viewInverse[3].xyz,cam.prevViewInverse[3].xyz);
    float turn = max(distance(cam.viewInverse[2].xyz,cam.prevViewInverse[2].xyz),
                     distance(cam.viewInverse[0].xyz,cam.prevViewInverse[0].xyz));
    float motion = turn + shift/max(1.0,distanceToHit)
                 + abs(cam.projInverse[1].y-cam.prevProjInverse[1].y);
    if(motion >= 0.025 || shift >= 0.20) return 1.0;

    uint base = guideOffset(key,cam.frameCount ^ 1u,false);
    float count = float(min(k2iSparseCompact.activeCoords[base+1u],guideCountLimit()));
    float total = float(k2iSparseCompact.activeCoords[base+2u]);
    float peak = float(k2iSparseCompact.activeCoords[base+6u]);
    if(count < 32.0 || total <= 0.0 || peak >= 65126.0 || peak*8.0 > total)
        return 1.0;
    // Word 7 rounds squares upward. Dim or noisy cells therefore err on
    // the side of keeping rays. Compare variance relative to mean squared.
    float squared = float(k2iSparseCompact.activeCoords[base+7u])*2048.0;
    float cv2 = max(0.0, count*squared/(total*total)-1.0);
    float stable = smoothstep(31.0,80.0,count) * smoothstep(0.10,0.38,localP)
                 * (1.0-smoothstep(0.35,1.8,cv2))
                 * (1.0-smoothstep(0.003,0.025,motion));
    // Account for the existing near-field interleave. Quarter-rate GI
    // must not be halved again. Protect very sparse configurations too.
    float maxDrop = cam.giRayParams.x > 1.5 ? 0.25 :
                    cam.giRayParams.x > 0.5 ? 0.375 : 0.5;
    if(cam.sparseParams.y > 0.0 && cam.sparseParams.y < 25.0)
        maxDrop = min(maxDrop,0.125);
    return 1.0-maxDrop*stable;
}

float guideSample(uvec3 keys, vec3 n, uvec2 pixel, uint sampleId, vec2 u,
                  inout vec3 dir, inout float weight, out bool borrowed,
                  float distanceToHit, out float keep)
{
#if ORION_PATH_GUIDE_2LOBE_OPT
    vec3 localAxis = n;
    uint localTier = 0u;
    float localE = 0.0;
    float localP = guideProposalEx(keys.x, false, n, localAxis, localTier, localE);
    borrowed = false;
    keep = 1.0;
    if(cam.rtSampleParams.z == 3.0)
    {
        keep = guideKeepProbability(keys.x, localP, distanceToHit);
        uint h = vliHash32(ivec3(pixel, (cam.frameCount*5u+sampleId)^0xd1b54a35u));
        if(float(h >> 8u)*(1.0/16777216.0) >= keep)
        {
            keep = 0.0;
            return 0.0;
        }
    }

    vec3 axis1 = localAxis;
    uint tier1 = localTier;
    float p1 = localP;
    vec3 axis2 = n;
    uint tier2 = 0u;
    float p2 = 0.0;

    // Query both complementary 4x4 tile lobes (near-zero hash collision, broad exp=8 for parallax safety).
    vec3 t0Axis = n, t1Axis = n;
    uint t0Tier = 0u, t1Tier = 0u;
    float t0E = 0.0, t1E = 0.0;
    float t0P = guideProposalEx(keys.y, true, n, t0Axis, t0Tier, t0E);
    float t1P = guideProposalEx(guideTileAltKey(keys.y), true, n, t1Axis, t1Tier, t1E);

    if(localP >= 0.20)
    {
        // Strong fine 1m lobe provides exact local parallax as Lobe 1;
        // add an angularly distinct (>41 deg) complementary tile lobe as Lobe 2 if present.
        float sep0 = (t0P >= 0.08) ? dot(localAxis, t0Axis) : 1.0;
        float sep1 = (t1P >= 0.08) ? dot(localAxis, t1Axis) : 1.0;
        float bestCandP = 0.0;
        float bestSep = 1.0;
        vec3 bestCandAxis = n;
        if(sep0 < 0.75 && t0P >= t1P)
        {
            bestCandP = t0P; bestSep = sep0; bestCandAxis = t0Axis;
        }
        else if(sep1 < 0.75)
        {
            bestCandP = t1P; bestSep = sep1; bestCandAxis = t1Axis;
        }
        else if(sep0 < 0.75)
        {
            bestCandP = t0P; bestSep = sep0; bestCandAxis = t0Axis;
        }
        if(bestCandP > 0.0)
        {
            p2 = min(min(0.25, 0.70 - p1), bestCandP * 0.55)
               * (1.0 - smoothstep(0.45, 0.75, bestSep));
            if(p2 >= 0.03)
            {
                axis2 = bestCandAxis;
                tier2 = 0u;
                borrowed = true;
            }
            else
            {
                p2 = 0.0;
            }
        }
    }
    else if(t0P >= 0.06 && t1P >= 0.06 && dot(t0Axis, t1Axis) < 0.85)
    {
        // Bimodal corridor / two-window case where single-lobe local mean cancelled out:
        // guide with an energy-weighted 2-lobe mixture from both half-space tile lobes.
        float w0 = clamp(t0E / max(t0E + t1E, 1e-4), 0.20, 0.80);
        float w1 = 1.0 - w0;
        float totalTileP = min(0.55, max(t0P, t1P) * 0.85);
        axis1 = t0Axis; tier1 = 0u; p1 = totalTileP * w0;
        axis2 = t1Axis; tier2 = 0u; p2 = totalTileP * w1;
        borrowed = true;
    }
    else
    {
        // Single-lobe fallback: pick stronger tile lobe or tight 1m edge peer (keys.z) for doorway parallax.
        vec3 otherAxis = (t0P >= t1P) ? t0Axis : t1Axis;
        float pooled = max(t0P, t1P);
        if(pooled < 0.05 && localP < 0.10)
        {
            uint nbrTier = 0u;
            float nbrE = 0.0;
            pooled = guideProposalEx(keys.z, false, n, otherAxis, nbrTier, nbrE);
        }
        p2 = min(min(0.35, 0.65 - localP), pooled * 0.70) * (1.0 - smoothstep(0.10, 0.45, localP));
        if(p2 >= 0.025)
        {
            axis2 = otherAxis;
            tier2 = 0u;
            borrowed = true;
        }
        else
        {
            p2 = 0.0;
        }
    }

    float p = p1 + p2;
    if(p < 0.025) return 0.0;

    uint coin = vliHash32(ivec3(pixel, cam.frameCount * 5u + sampleId)) >> 8u;
    float pick = float(coin) * (1.0 / 16777216.0);
    if(pick < p)
    {
        bool pick1 = pick < p1;
        uint chosenTier = pick1 ? tier1 : tier2;
        float exponent = (chosenTier >= 2u) ? 32.0 : ((chosenTier == 1u) ? 16.0 : 8.0);
        dir = sampleHemisphereCosine2D(pick1 ? axis1 : axis2,
            vec2(u.x, 1.0 - pow(1.0 - u.y, 2.0 / (exponent + 1.0))));
        if(dot(dir, n) < 0.0) dir = reflect(dir, n);
    }
    float cosine = max(dot(n, dir), 0.0);
    vec3 mirrored = reflect(dir, n);
    float pdf = (1.0 - p) * cosine;
    if(p1 > 0.0) pdf += p1 * guideDensityTier(axis1, tier1, dir, mirrored);
    if(p2 > 0.0) pdf += p2 * guideDensityTier(axis2, tier2, dir, mirrored);
    weight = cosine / max(pdf, 1e-8);
    return p;
#else
    vec3 localAxis, otherAxis = n;
    bool sharp, unused;
    float localP = guideProposal(keys.x,false,n,localAxis,sharp);
    borrowed = false;
    keep = 1.0;
    if(cam.rtSampleParams.z == 3.0)
    {
        keep = guideKeepProbability(keys.x,localP,distanceToHit);
        // Separate stream from lobe selection and training subsampling.
        uint h = vliHash32(ivec3(pixel,(cam.frameCount*5u+sampleId)^0xd1b54a35u));
        if(float(h >> 8u)*(1.0/16777216.0) >= keep)
        {
            keep = 0.0;
            return 0.0;
        }
    }
    float sharedP = 0.0;
    // A reliable local distribution wins. Otherwise use a broad proposal
    // from the pooled patch or, at a poorly supported edge, the closest peer.
    if(localP < 0.45)
    {
        float pooled = guideProposal(keys.y,true,n,otherAxis,unused);
        if(pooled < 0.05 && localP < 0.10)
            pooled = guideProposal(keys.z,false,n,otherAxis,unused);
        // Fade out borrowing as the local estimate stabilizes. Preserve a
        // cosine floor even for conflicting local and neighbouring directions.
        sharedP = min(min(0.32,0.6-localP),pooled*0.65)*(1.0-smoothstep(0.10,0.45,localP));
        if(sharedP < 0.025) sharedP = 0.0;
    }
    borrowed = sharedP > 0.0;
    float p = localP + sharedP;
    if(p < 0.025) return 0.0;

    uint coin = vliHash32(ivec3(pixel,cam.frameCount*5u+sampleId)) >> 8u;
    float pick = float(coin)*(1.0/16777216.0);
    if(pick < p)
    {
        bool localPick = pick < localP;
        float exponent = localPick && sharp ? 32.0 : 8.0;
        dir = sampleHemisphereCosine2D(localPick ? localAxis : otherAxis,
            vec2(u.x, 1.0-pow(1.0-u.y,2.0/(exponent+1.0))));
        if(dot(dir,n) < 0.0) dir = reflect(dir,n);
    }
    float cosine = max(dot(n,dir),0.0);
    vec3 mirrored = reflect(dir,n);
    float pdf = (1.0-p)*cosine;
    if(localP > 0.0) pdf += localP*guideDensity(localAxis,sharp,dir,mirrored);
    if(borrowed) pdf += sharedP*guideDensity(otherAxis,false,dir,mirrored);
    weight = cosine / max(pdf,1e-8);
    return p;
#endif
}

void guideLearn(uvec2 keys, uvec2 pixel, uint sampleId, vec3 dir, vec3 contribution,
                float distanceToHit, float probability, vec3 geomN)
{
    // Disjoint training subsets: one path updates at most one cell.
    // Keep the fine update rate and sample the pooled tile at 1/16 or 1/8.
    uint mask = distanceToHit < 4.0 ? 7u : (distanceToHit < 10.0 ? 3u : 1u);
    // Stable, strongly directional nearby cells need fewer atomic updates.
    // Do not thin distant cells or the already sparse patch stream.
    if(probability > 0.5 && distanceToHit < 10.0) mask = 2u*mask + 1u;
    uint randomBits = vliHash32(ivec3(pixel,cam.frameCount*5u+sampleId));
    bool sharedTile = (randomBits & (distanceToHit < 10.0 ? 15u : 7u)) == 1u;
    if(!sharedTile && (randomBits & mask) != 0u) return;
#if ORION_PATH_GUIDE_2LOBE_OPT
    uint key = sharedTile ? guideTileLobeKey(keys.y, dir, guideSplitAxis(geomN)) : keys.x;
#else
    uint key = sharedTile ? keys.y : keys.x;
#endif
    float y = dot(contribution,vec3(0.2126,0.7152,0.0722));
    if(isnan(y) || isinf(y)) return;
    uint base = guideOffset(key,cam.frameCount,sharedTile);
    uint owner = atomicCompSwap(k2iSparseCompact.activeCoords[base],0u,key);
    if(owner != 0u && owner != key) return;

    // Exactly one invocation carries history forward. All additions are
    // atomic so a late owner cannot overwrite other lanes' fresh samples.
    if(owner == 0u)
    {
        uint prev = guideOffset(key,cam.frameCount ^ 1u,sharedTile);
        if(k2iSparseCompact.activeCoords[prev] == key)
        {
            uint oldCount = min(k2iSparseCompact.activeCoords[prev+1u],guideCountLimit());
            if(oldCount > 0u)
            {
                uint keep = min(96u, (oldCount*7u+7u)/8u);
                float decay = float(keep)/float(oldCount);
                atomicAdd(k2iSparseCompact.activeCoords[base+1u],keep);
                for(uint i=2u; i<=5u; ++i)
                    atomicAdd(k2iSparseCompact.activeCoords[base+i],
                        uint(round(float(k2iSparseCompact.activeCoords[prev+i])*decay)));
                if(cam.rtSampleParams.z == 3.0 && !sharedTile)
                    atomicAdd(k2iSparseCompact.activeCoords[base+7u],
                        uint(ceil(float(k2iSparseCompact.activeCoords[prev+7u])*decay)));
                atomicMax(k2iSparseCompact.activeCoords[base+6u],
                    uint(round(float(k2iSparseCompact.activeCoords[prev+6u])*decay)));
            }
        }
    }
    uint count = atomicAdd(k2iSparseCompact.activeCoords[base+1u],1u);
    if(count >= guideCountLimit()) return;
    // Four times the precision for dim GI. Only the training signal is
    // clipped; 65,536 contributions plus retained history fit in uint32.
    uint e = uint(round(clamp(y,0.0,3.975)*16384.0));
    if(e == 0u) return;
    uvec3 m = uvec3(round(clamp(dir*0.5+0.5,0.0,1.0)*float(e)));
    atomicAdd(k2iSparseCompact.activeCoords[base+2u],e);
    atomicAdd(k2iSparseCompact.activeCoords[base+3u],m.x);
    atomicAdd(k2iSparseCompact.activeCoords[base+4u],m.y);
    atomicAdd(k2iSparseCompact.activeCoords[base+5u],m.z);
    atomicMax(k2iSparseCompact.activeCoords[base+6u],e);
    if(cam.rtSampleParams.z == 3.0 && !sharedTile)
        atomicAdd(k2iSparseCompact.activeCoords[base+7u], (e*e+2047u) >> 11u);
}
#endif
