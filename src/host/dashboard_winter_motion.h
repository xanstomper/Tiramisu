#pragma once
#include <cmath>
#include <cstdint>

namespace longan::winter_motion {
// All motion is in seconds. The bulb coordinates track the printed garlands in
// christmas.jpg, in original illustration pixels, independent of UI scale.
struct point { float x,y; };
inline constexpr point bulbs[]={
    {1432,423},{1452,416},{1473,406},{1487,398},{1502,387},
    {1555,578},{1538,591},{1519,601},{1502,610},{1484,617},{1462,624},{1438,632},{1418,638},
    {1405,735},{1430,728},{1453,718},{1476,707},{1500,695},{1524,681}};
inline constexpr point star{1460.5f,185.f};
inline constexpr float period=16.f, tau=6.2831853f;
inline float angle(float time) { return time*(tau/period); }
inline float light(float a,int i) {
  // A warm wave travels back and forth along the three strings.
  const float wave=.5f+.5f*std::cos(4*a-.58f*i+.55f*std::sin(3*a+1.4f*i));
  return .13f+.87f*wave*wave;
}

struct flake { float x,y,radius,opacity; };
constexpr float noise(std::uint32_t seed) {
  seed=(seed^(seed>>16))*0x7feb352du;
  seed=(seed^(seed>>15))*0x846ca68bu;
  return float((seed^(seed>>16))&65535u)/65536.f;
}
inline flake snow(float a,int index) {
  const auto n=std::uint32_t(4*index+1);
  const float phase=tau*noise(n);
  const int depth=index%5==0?2:index%5<=2?1:0;
  const float y=std::fmod(noise(n+1)*840.f+840.f*a/tau*(depth==2?2.f:1.f),840.f)-15.f;
  const float gust=(9+depth*7)*std::sin(a+phase)+5*std::sin(3*a+phase*2);
  const float x=std::fmod(1480.f*noise(n+2)+gust+1500.f,1480.f)-20.f;
  return {x,y,.69f+depth*.56f+noise(n+3)*.62f,
          .27f+.21f*depth+.13f*std::sin(2*a+phase)};
}
} // namespace longan::winter_motion
