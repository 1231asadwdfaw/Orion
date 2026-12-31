// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#pragma once
// CPU only. Included after the packed GPU light type and grid constants.
namespace night_budget {
constexpr uint32_t reserve[] = {65536, 26216, 13108, 13108, 7864, 5240};
static_assert(65536+26216+13108+13108+7864+5240 == kMaxFarNightLights);
static_assert(sizeof(reserve)/sizeof(reserve[0]) == kNightBins);

inline float power(const FarNightLightGpu &l) {
  return l.fluxR*0.2126f + l.fluxG*0.7152f + l.fluxB*0.0722f;
}
inline unsigned band(double d2) {
  return (d2>=900.*900.) + (d2>=1800.*1800.) + (d2>=2600.*2600.) +
         (d2>=4096.*4096.) + (d2>=8192.*8192.);
}
struct Energy {
  double input{}, selected{}, reachable{}, folded{};
  uint32_t cells{}, covered{}, live{}, merged{}, limited{}, unmatched{};
};
struct Cell {
  int x,y,z;
  unsigned category;
  bool operator==(const Cell &o) const {
    return x==o.x && y==o.y && z==o.z && category==o.category;
  }
};
struct Slot {
  Cell key;
  uint32_t first, best;
};
struct Candidate {
  uint32_t index, cell, next;
  unsigned range;
  float score;
  bool primary;
};

// Two separate instances keep scratch capacity across region and global rebuilds.
class Planner {
  std::vector<Slot> table;
  std::vector<uint32_t> slots;
  std::vector<Candidate> ranked, ordered;
  std::vector<FarNightLightGpu> pool;
  std::vector<float> room;
  std::vector<uint8_t> visible;
  bool regional{};
  unsigned kept{};
  static bool better(const Candidate &a,const Candidate &b) {
    if (a.primary!=b.primary) return a.primary;
    if (a.score!=b.score) return a.score>b.score;
    return a.index<b.index;
  }
public:
  std::array<Energy,kNightBins> energy{};
  unsigned select(std::vector<FarNightLightGpu> &lights, double camX, double camZ,
                  bool region=false) {
    regional=region;
    energy={};
    const uint32_t n=uint32_t(lights.size());
    kept=std::min(n,region?kMaxLightsPerRegion:kMaxFarNightLights);
    uint32_t size=16;
    while (size < n*2) size*=2;
    slots.assign(size,UINT32_MAX);
    table.clear();
    ranked.clear();
    unsigned count[kNightBins]{};
    for (uint32_t i=0;i<n;++i) {
      const auto &l=lights[i];
      double dx=l.posX-camX, dz=l.posZ-camZ;
      double d2=dx*dx+dz*dz;
      unsigned b=region?0:band(d2);
      unsigned kind=(l.packedMeta>>11)&7;
      bool fine=kind==0 && ((l.packedMeta>>14)&7)<=1;
      float step=fine?24.f:96.f;
      Cell key{int(std::floor(l.posX/step)),int(std::floor(l.posY/(fine?32.f:128.f))),
               int(std::floor(l.posZ/step)),(b<<4)|(kind<<1)|unsigned(fine)};
      uint32_t h=(farLightCellHash(key.x,key.y,key.z,UINT32_MAX) ^
                  (key.category*0x9e3779b9u)) & (size-1);
      while(slots[h]!=UINT32_MAX && !(table[slots[h]].key==key)) h=(h+1)&(size-1);
      if(slots[h]==UINT32_MAX) {
        slots[h]=uint32_t(table.size());
        table.push_back({key,UINT32_MAX,i});
        ++energy[b].cells;
      }
      float y=power(l);
      energy[b].input+=y;
      ++count[b];
      ranked.push_back({i,slots[h],UINT32_MAX,b,region?y:float(y/(4096.+d2)),false});
      auto &best=table[slots[h]].best;
      if(better(ranked[i],ranked[best])) best=i;
    }
    for(const auto &slot:table) ranked[slot.best].primary=true;
    if(n>kept) {
      // Reserve a floor per distance band. Vacant seats return to a common pool.
      unsigned offset[kNightBins]{};
      for(unsigned b=1;b<kNightBins;++b) offset[b]=offset[b-1]+count[b-1];
      ordered.resize(n);
      for(const auto &v:ranked) ordered[offset[v.range]++]=v;
      ranked.clear();
      for(unsigned b=0;b<kNightBins;++b) {
        auto first=ordered.begin()+offset[b]-count[b];
        auto end=first+count[b];
        auto cut=first+std::min(count[b],region?kept:reserve[b]);
        if(cut!=end) std::nth_element(first,cut,end,better);
        ranked.insert(ranked.end(),first,cut);
      }
      const unsigned fixed=unsigned(ranked.size());
      for(unsigned b=0;b<kNightBins;++b) {
        auto end=ordered.begin()+offset[b];
        ranked.insert(ranked.end(),end-count[b]+std::min(count[b],region?kept:reserve[b]),end);
      }
      // Extra seats use the previous projected-flux ranking to protect close lights.
      if(fixed<kept) {
        std::nth_element(ranked.begin()+fixed,ranked.begin()+kept,ranked.end(),
          [](const Candidate &a,const Candidate &b) {
            return a.score==b.score?a.index<b.index:a.score>b.score;
          });
      }
      pool.resize(n);
      for(unsigned i=0;i<n;++i) pool[i]=lights[ranked[i].index];
      pool.swap(lights);
    }
    visible.assign(kept,region?1:0);
    return kept;
  }
  void mark(unsigned i) {
    if (i<kept) visible[i]=1; // cy and cy-1 registration count only once
  }
  void fold(std::vector<FarNightLightGpu> &lights) {
    room.resize(kept);
    for(unsigned i=0;i<kept;++i) {
      auto &v=ranked[i];
      auto &e=energy[v.range];
      float y=power(lights[i]);
      e.selected+=y;
      if(!visible[i]) continue;
      ++e.live;
      e.reachable+=y;
      auto &head=table[v.cell].first;
      if(head==UINT32_MAX) ++e.covered;
      v.next=head; head=i;
      // Limit concentration at the representative. Do not amplify the radius.
      room[i]=y*(regional?0.25f:v.range==0?0.20f:v.range==1?0.5f:v.range==2?1.f:2.f);
    }
    for(unsigned i=0;i<ranked.size();++i) {
      if(i<kept && visible[i]) continue;
      const auto &v=ranked[i];
      auto &e=energy[v.range];
      const auto &src=lights[i];
      unsigned best=UINT32_MAX;
      float dist=std::numeric_limits<float>::max();
      for(unsigned j=table[v.cell].first;j!=UINT32_MAX;j=ranked[j].next) {
        if(room[j]<=0.f) continue;
        const auto &dst=lights[j];
        // Emissive texture lookup recolors the flux, so only combine matching tiles.
        if((src.packedMeta&0x3fffu)!=(dst.packedMeta&0x3fffu)) continue;
        float dx=src.posX-dst.posX, dy=src.posY-dst.posY, dz=src.posZ-dst.posZ;
        float d2=dx*dx+dy*dy+dz*dz;
        float r=0.5f*std::min(src.radius,dst.radius);
        if(d2<=r*r && d2<dist) { best=j; dist=d2; }
      }
      if(best==UINT32_MAX) { ++e.unmatched; continue; }
      float y=power(src);
      if(y<=0.f) continue;
      float add=std::min(y,room[best]);
      auto &dst=lights[best];
      dst.fluxR+=src.fluxR*(add/y);
      dst.fluxG+=src.fluxG*(add/y);
      dst.fluxB+=src.fluxB*(add/y);
      room[best]-=add;
      e.folded+=add;
      ++e.merged;
      if(add<y) ++e.limited;
    }
    lights.resize(kept);
  }
};
} // namespace night_budget
