// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cmath>
#include <algorithm>

// https://ssd.jpl.nasa.gov/planets/approx_pos.html Table 1 (1800-2050)
// https://ssd.jpl.nasa.gov/planets/phys_par.html
namespace EndBelt {
struct Orbit {
    double epoch[6], rate[6]; // a, e, I, L, longitude of perihelion, node
    double radiusKm, spinDays, magnitude;
};
constexpr Orbit planets[] = {
    // Mercury
    {{0.38709927, 0.20563593, 7.00497902, 252.25032350, 77.45779628, 48.33076593},
     {0.00000037, 0.00001906, -0.00594749, 149472.67411175, 0.16047689, -0.12534081}, 2439.4, 58.6462, -0.6},
    // Venus
    {{0.72333566, 0.00677672, 3.39467605, 181.97909950, 131.60246718, 76.67984255},
     {0.00000390, -0.00004107, -0.00078890, 58517.81538729, 0.00268329, -0.27769418}, 6051.8, -243.018, -4.47},
    // Earth-Moon
    {{1.00000261, 0.01671123, -0.00001531, 100.46457166, 102.93768193, 0.0},
     {0.00000562, -0.00004392, -0.01294668, 35999.37244981, 0.32327364, 0.0}, 6371, 0.99726968, -3.86},
    // Mars
    {{1.52371034, 0.09339410, 1.84969142, -4.55343205, -23.94362959, 49.55953891},
     {0.00001847, 0.00007882, -0.00813131, 19140.30268499, 0.44441088, -0.29257343}, 3389.5, 1.02595676, -1.52},
    // Jupiter
    {{5.20288700, 0.04838624, 1.30439695, 34.39644051, 14.72847983, 100.47390909},
     {-0.00011607, -0.00013253, -0.00183714, 3034.74612775, 0.21252668, 0.20469106}, 69911, 0.41354, -9.4},
    // Saturn
    {{9.53667594, 0.05386179, 2.48599187, 49.95424423, 92.59887831, 113.66242448},
     {-0.00125060, -0.00050991, 0.00193609, 1222.49362201, -0.41897216, -0.28867794}, 58232, 0.44401, -8.88},
    // Uranus
    {{19.18916464, 0.04725744, 0.77263783, 313.23810451, 170.95427630, 74.01692503},
     {-0.00196176, -0.00004397, -0.00242939, 428.48202785, 0.40805281, 0.04240589}, 25362, -0.71833, -7.19},
    // Neptune
    {{30.06992276, 0.00859048, 1.77004347, -55.12002969, 44.96476227, 131.78422574},
     {0.00026291, 0.00005105, 0.00035372, 218.45945325, -0.32241464, -0.00508664}, 24622, 0.67125, -6.87},
};

// A camera tracking Uranus from a fictional inclined circular orbit.
// J2000 ecliptic frame, distances in AU unless explicitly marked km.
struct Vec {
    double x,y,z;
    Vec operator+(Vec b) const {return {x+b.x,y+b.y,z+b.z};}
    Vec operator-(Vec b) const {return {x-b.x,y-b.y,z-b.z};}
    Vec operator*(double k) const {return {x*k,y*k,z*k};}
};
inline double dot(Vec a,Vec b){return a.x*b.x+a.y*b.y+a.z*b.z;}
inline Vec cross(Vec a,Vec b){return {a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x};}
inline double length(Vec a){return std::sqrt(dot(a,a));}
inline Vec unit(Vec a){return a*(1.0/length(a));}
constexpr double pi=3.141592653589793, rad=pi/180, AUkm=149597870.7;
constexpr double epochDays=4100.0;
inline Vec heliocentric(const Orbit& p,double days){
    const double t=(epochDays+days)/36525.0;
    auto elem = [&](int k){return p.epoch[k]+t*p.rate[k];};
    const double a=elem(0), e=elem(1), inc=elem(2)*rad, node=elem(5)*rad;
    const double w=elem(4)*rad-node, m=(elem(3)-elem(4))*rad;
    double E=m;
    for(int j=0;j<5;++j) E-=(E-e*std::sin(E)-m)/(1-e*std::cos(E));
    const double x=a*(std::cos(E)-e), y=a*std::sqrt(1-e*e)*std::sin(E);
    const double u=x*std::cos(w)-y*std::sin(w), v=x*std::sin(w)+y*std::cos(w);
    return {u*std::cos(node)-v*std::cos(inc)*std::sin(node),
            u*std::sin(node)+v*std::cos(inc)*std::cos(node),v*std::sin(inc)};
}

inline double update(double days,float (&sun)[4],float (&body)[8][4],float (&photo)[8][4]){
    // Fly inside the ring system, 1395 km above the reference cloud tops.
    constexpr double orbitKm=1.055*25362.0;
    constexpr double gm=5794556.4;
    static const Vec pole=unit({-0.21199958,-0.96798903,0.13436301});
    static const Vec noon=unit(heliocentric(planets[6],0)*-1);
    static const Vec axis=unit(noon-pole*dot(noon,pole));
    static const Vec east=cross(pole,axis);
    // Enter shortly before local dawn. Keep the same inclination and rates.
    static const double dawn=std::acos(std::clamp(
        (-.034-std::sin(.27)*dot(noon,pole))/(std::cos(.27)*dot(noon,axis)),-1.,1.));
    static const Vec prime=axis*std::cos(dawn)-east*std::sin(dawn);
    static const Vec start=prime*std::cos(.27)+pole*std::sin(.27);
    static const Vec along=cross(pole,prime);
    static const Vec normal=cross(start,along);
    const double angle=days*86400*std::sqrt(gm/(orbitKm*orbitKm*orbitKm));
    const Vec radial=start*std::cos(angle)+along*std::sin(angle);
    // Put the upper limb in the northern sky. Track the projected pole
    // horizontally so the equatorial rings rise vertically. The opening
    // angle still changes naturally during the inclined orbit.
    const Vec out={0,std::sin(8*rad),std::cos(8*rad)};
    const Vec up={0,out.z,-out.y};
    const Vec projectedEast=unit(cross(pole,radial));
    const Vec projectedNorth=cross(radial,projectedEast);
    auto world=[&](Vec a){
        return out*dot(a,radial)+up*dot(a,projectedEast)
               +Vec{-1,0,0}*dot(a,projectedNorth);
    };
    const Vec center=heliocentric(planets[6],days);
    const Vec observer=center+radial*(orbitKm/AUkm);
    const double distance=length(observer);
    const Vec light=world(observer*(-1/distance));
    sun[0]=float(light.x);sun[1]=float(light.y);sun[2]=float(light.z);
    // Exposure compensation for the dark outer system, with planet eclipses.
    const double limb=std::acos(std::clamp(dot(light,out)*-1,-1.0,1.0))-std::asin(25362.0/orbitKm);
    const double visible=std::clamp(0.5+limb*distance/(2*0.00465047),0.0,1.0);
    sun[3]=float(visible*36.0/(distance*distance));
    for(int i=0;i<8;i++){
        const Vec pos=i==6 ? center : heliocentric(planets[i],days);
        const Vec offset=pos-observer;
        const double d=length(offset),r=length(pos);
        const Vec dir=world(offset*(1/d));
        body[i][0]=float(dir.x);body[i][1]=float(dir.y);body[i][2]=float(dir.z);
        body[i][3]=float(planets[i].radiusKm/(AUkm*d));
        const double a=std::acos(std::clamp(dot(pos,offset)/(r*d),-1.0,1.0));
        const double phase=(std::sin(a)+(pi-a)*std::cos(a))/pi;
        photo[i][0]=float(i==6 ? phase : std::pow(10.,-.4*planets[i].magnitude)*phase/(r*r*d*d));
        photo[i][1]=float(std::remainder(days*2*pi/planets[i].spinDays,2*pi));
        photo[i][2]=float(d);photo[i][3]=float(r);
    }
    // The other planets are unresolved points. Reuse their unused yzw
    // components for the sky basis, pole and rotating prime meridian.
    auto save=[&](int i,Vec v){
        photo[i][1]=float(v.x);photo[i][2]=float(v.y);photo[i][3]=float(v.z);
    };
    save(0,world({1,0,0}));save(1,world({0,1,0}));save(2,world({0,0,1}));
    save(3,world(pole));
    // Half-speed presentation of Uranus only. Keep burst anchors co-rotating.
    constexpr double spinRate=pi/planets[6].spinDays;
    const double spin=std::remainder(days*spinRate,2*pi);
    save(4,world(prime*std::cos(spin)+along*std::sin(spin)));
    // The resolved planet consumes only .w after saving its spin above.
    // Share one burst vector with the sky and terrain. Its length is the
    // pulse envelope, its direction the planet-fixed source in world space.
    const double weather=days*13200.;
    const double slot=std::floor(weather/32.);
    const double cycle=slot-150.*std::floor(slot/150.);
    const double peak=32.*slot+10.+5.*std::sin(cycle*13.71);
    const double age=weather-peak;
    Vec flash={0.,0.,0.};
    if(age>0. && age<1.65){
        const auto pulse=[&](double onset,double rise,double decay){
            const double u=std::max(0.,age-onset);
            return std::min(1.,u/rise)*std::exp(-std::max(0.,u-rise)/decay);
        };
        const double power=(.32*pulse(0.,.13,.14)+pulse(.22,.07,.21)
            +.68*pulse(.54,.055,.20)+.38*pulse(.88,.085,.19))
            *std::min(1.,(1.65-age)*4.);
        const double anchor=peak/13200.;
        const double a=anchor*86400*std::sqrt(gm/(orbitKm*orbitKm*orbitKm));
        const Vec facing=start*std::cos(a)+along*std::sin(a);
        const double offset=cycle*2.401+.94;
        const Vec eastAt=unit(cross(pole,facing));
        const Vec seed=unit(facing+eastAt*(.047*std::cos(offset))
                         +cross(facing,eastAt)*(.036*std::sin(offset)));
        const double rot=(days-anchor)*spinRate;
        const Vec source=seed*std::cos(rot)+cross(pole,seed)*std::sin(rot)
                         +pole*(dot(seed,pole)*(1.-std::cos(rot)));
        flash=world(source)*power;
    }
    photo[6][0]=float(flash.x);photo[6][1]=float(flash.y);photo[6][2]=float(flash.z);
    const double cycles=angle/(2*pi);
    return cycles-std::floor(cycles);
}
}
