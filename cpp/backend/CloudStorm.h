// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include <cmath>
#include <cstring>

namespace cloud_storm {
struct Event {
  int kind{}, seed{};
  float age{}, x{}, y{}, z{}, fx{}, fz{};
};
struct Stroke {float start, power, branch, decay;};
// Same envelopes as cloud_lab/twilight/v14/storm.py.
inline void pack(float (&out)[4][4], const Event &e, float base, float thickness,
                 float strength, float rain, float thunder, float dimension) {
  std::memset(out,0,sizeof(out));
  if (e.kind < 1 || e.kind > 4 || dimension != 1.f || rain <= .01f ||
      thunder <= .01f || strength <= 0 || e.age < -.155f || e.age >= 1.5f) return;
  constexpr Stroke strokes[3][4] = {
    {{0,1,.62f,.072f},{.133f,.62f,1,.048f},{.331f,.78f,.33f,.089f},{}},
    {{0,.85f,.94f,.06f},{.178f,.97f,.31f,.067f},{.367f,.52f,.21f,.045f},{}},
    {{0,1,1,.052f},{.092f,.60f,.38f,.042f},{.263f,.81f,.17f,.064f},{.488f,.36f,.14f,.038f}}
  };
  const float reach=std::clamp((e.age+.155f)/.155f,0.f,1.f);
  float *pulse=out[2];
  if(e.age<0) {
    pulse[0]=.11f*reach; pulse[1]=.16f*reach;
    pulse[2]=.045f*reach; pulse[3]=.06f*reach;
  } else for(const auto &s: strokes[std::min(2,e.kind-1)]) {
    const float d=e.age-s.start;
    if(s.power==0 || d<0 || d>1.22f) continue;
    pulse[0]+=s.power*(.87f*std::exp(-d/s.decay)+.13f*std::exp(-d/.21f));
    pulse[1]+=s.power*s.branch*std::exp(-d/(s.decay*1.21f));
    pulse[2]+=s.power*std::exp(-d/(s.decay*.55f));
    pulse[3]+=s.power*s.branch*std::exp(-d/(s.decay*.48f));
  }
  const float gain=std::clamp(strength,0.f,3.f)*.72f*thunder;
  for(float &v:out[2])v*=gain;
  if(pulse[0]<.001f){std::memset(out,0,sizeof(out));return;}
  base=std::max(base,96.f); thickness=std::max(thickness,256.f);
  const float span=std::clamp(thickness*.52f,370.f,1650.f);
  const float range=std::clamp(std::fabs(base-e.y)*1.95f+span,1600.f,7400.f);
  float *a=out[0],*b=out[1];
  a[3]=float(e.kind); b[3]=float(e.seed);
  a[1]=base+.36f*thickness;
  if(e.kind>=3){
    b[0]=e.x; b[1]=e.y; b[2]=e.z;
    a[0]=e.x+e.fx*span*.55f; a[2]=e.z+e.fz*span*.55f;
    a[1]=std::max(a[1],e.y+160.f);
  }else{
    const float extent=span*(e.kind==2?1.55f:.72f);
    a[0]=e.x+range*e.fx-extent*e.fz; a[2]=e.z+range*e.fz+extent*e.fx;
    b[0]=e.x+range*e.fx+extent*e.fz; b[2]=e.z+range*e.fz-extent*e.fx;
    b[1]=base+(e.kind==2?.21f:.55f)*thickness;
  }
  out[3][0]=reach; out[3][1]=span; out[3][2]=e.fx; out[3][3]=e.fz;
}
}
