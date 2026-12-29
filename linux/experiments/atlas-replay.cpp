// Exercise the actual upload fast path with mock slots. No GPU or game is started.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cassert>
#include <cstdint>
#include <iostream>
using VkDescriptorSet=unsigned long;
constexpr unsigned RT_DESCRIPTOR_RING_SIZE=6;
constexpr unsigned VK_NULL_HANDLE=0;
constexpr bool JNI_TRUE=true;
unsigned g_voxyAtlasImage=1, g_voxyAtlasSize=4096;
uint64_t g_voxyAtlasContentHash=123;
VkDescriptorSet g_voxyAtlasDescriptorSet=10, g_rayTracingDescriptorSet=10;
VkDescriptorSet g_rtDescriptorRingSets[]={10,11,12,13,14,15};
VkDescriptorSet atlasBoundRing[]={10,11,12,13,14,15};
int atlasMipLevels=13;
bool g_rtDescriptorRingReady=true;
unsigned g_rtDescriptorRingLiveIndex=0;

bool reuse(uint64_t contentHash,unsigned extent,int mipLevels) {
#include "atlas-decision.inc"
    return false;
}
int main() {
    for(unsigned slot : {2,5,1,1,3}) {
        g_rtDescriptorRingLiveIndex=slot;
        g_rayTracingDescriptorSet=g_rtDescriptorRingSets[slot];
        if(!reuse(123,4096,13)) {
            std::cerr << "unchanged image would be destroyed at slot " << slot << '\n';
            return 1;
        }
    }
    assert(!reuse(567,4096,13));
    assert(!reuse(123,2048,13));
    assert(!reuse(123,4096,12));
    g_voxyAtlasImage=0;
    assert(!reuse(123,4096,13));
    g_voxyAtlasImage=1;
    g_rtDescriptorRingSets[0]=99;
    assert(!reuse(123,4096,13));
    g_rtDescriptorRingSets[0]=10;
    g_rtDescriptorRingReady=false;
    assert(!reuse(123,4096,13));
    std::cout << "PASS: five slot transitions, changed image, size, mips, release, new ring, no ring\n";
}
