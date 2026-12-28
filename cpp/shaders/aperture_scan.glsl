// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Match binding 22/23 in rt_test.rgen (8192 linear-probed slots, 16^3 words).
// One invocation per cell, first 128 groups only. No extra dispatch or readback.
layout(std430,binding=22,set=0) readonly buffer ApertureTable { uvec4 slots[]; } apertureTable;
layout(std430,binding=23,set=0) readonly buffer AperturePages { uint words[]; } aperturePages;

int apertureBase(ivec3 section)
{
    uint h = uint(section.x)*0x8da6b343u ^ uint(section.y)*0xd8163841u ^ uint(section.z)*0xcb1ab31fu;
    h ^= h>>16u; h *= 0x7feb352du; h ^= h>>15u; h *= 0x846ca68bu; h ^= h>>16u;
    // A missed page only removes a proposal; never invent visibility.
    for(uint probe=0u; probe<16u; ++probe)
    {
        uvec4 entry = apertureTable.slots[(h+probe)&8191u];
        uint page = entry.w;
        if(page==0u) return -1;
        if(all(equal(section,ivec3(entry.xyz))))
            return int(page-1u)*4096;
    }
    return -1;
}

uint apertureClass(ivec3 p,ivec3 section,int base)
{
    ivec3 other=p>>4;
    if(any(notEqual(other,section))) base=apertureBase(other);
    if(base<0) return 4u;
    ivec3 c=p&15;
    return aperturePages.words[base+c.x+16*c.z+256*c.y]&3u;
}

void findAperture()
{
    uint groupIdx=gl_WorkGroupID.y*gl_NumWorkGroups.x+gl_WorkGroupID.x;
    if(groupIdx>=128u) return;
    uint i=groupIdx*256u+gl_LocalInvocationIndex;
    ivec3 delta=ivec3(i&31u,(i>>10u)&31u,(i>>5u)&31u)-16;
    ivec3 p=ivec3(floor(cam.viewInverse[3].xyz))+delta;
    ivec3 section=p>>4;
    int b=apertureBase(section);
    if(b<0) return;
    uint c=apertureClass(p,section,b);
    if(c!=0u && c!=3u) return;
    const ivec3 X=ivec3(1,0,0), Y=ivec3(0,1,0), Z=ivec3(0,0,1);
    uint xp=apertureClass(p+X,section,b), xm=apertureClass(p-X,section,b);
    // A framed axis must be solid on both sides or open on both sides.
    if(xp != xm || xp > 1u) return;
    uint yp=apertureClass(p+Y,section,b), ym=apertureClass(p-Y,section,b);
    bool wx=xp==1u && xm==1u, wy=yp==1u && ym==1u;
    if(yp != ym || yp > 1u || (!wx && !wy)) return;
    uint zp=apertureClass(p+Z,section,b), zm=apertureClass(p-Z,section,b);
    bool wz=zp==1u && zm==1u;
    // High bits favor the nearest framed aperture; low bits break ties
    // deterministically and encode relative x/z/y. Slot 0 belongs to glass.
    uint key=((1024u-uint(dot(vec3(delta),vec3(delta))))<<15u)|i;
    if(wy && wz && xp==0u && xm==0u) atomicMax(k2iCompact.headers[4].pad0,key);
    if(wx && wz && yp==0u && ym==0u) atomicMax(k2iCompact.headers[4].pad1,key);
    if(wx && wy && zp==0u && zm==0u) atomicMax(k2iCompact.headers[1].pad0,key);
}
