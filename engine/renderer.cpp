#include "sacrifice/renderer.hpp"
#include "post_process.hpp"
#include <array>
#include <optional>
#include <chrono>
#include "renderer_shared.hpp"
#include "sky_profile.hpp"
#include "sacrifice/skinned_replacement.hpp"
#include "sacrifice/widgets.hpp"
#include <DirectXMath.h>
#include <algorithm>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_5.h>
#include <format>
#include <fstream>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <memory>
#include <wrl/client.h>

namespace sacrifice {
using Microsoft::WRL::ComPtr;
using namespace DirectX;
namespace {
void hr(HRESULT h, std::string_view operation) {
    if (FAILED(h))
        throw Error(std::format("{} failed: HRESULT 0x{:08x}", operation, static_cast<unsigned>(h)));
}
constexpr char shader[] = R"(
cbuffer Scene : register(b0) {float4x4 view_projection;float4x4 world;float4 options;uint4 material;
 float4 eye;float4 fog;float4 fog_color;float4 ambient;float4 sun_direction;float4 sun_color;float4 view_dir;
 float4 bump;float4 detail_light;float4 windows[6];float4 model_reveal;uint4 point_options;float4 remaster;float4 weather;
 float4x4 shadow_matrix;float4 shadow;float4 wind;float4 grass;float4 contact;float4 air;};
struct PointSource {float4 position_range;float4 color;float4 land_position_range;float4 land_color;};
StructuredBuffer<PointSource> point_sources:register(t5);
float3 point_lighting(float3 position,float3 normal,bool land) {
 float3 total=0;
 [loop] for(uint i=0;i<point_options.x;++i) {
   PointSource light=point_sources[i];
   float4 p=land?light.land_position_range:light.position_range;
   float3 color=land?light.land_color.rgb:light.color.rgb;
   float3 delta=p.xyz-position;float d2=dot(delta,delta);float r2=p.w*p.w;
   if(d2<=r2)total+=color*saturate(dot(normal,delta)*rsqrt(max(d2,1e-12)))/(1+3*d2/r2);
 }
 return total;
}
// Light reaching a raindrop or flake (air.y draws) from nearby glows; it has no facing.
float3 drop_lighting(float3 position) {
 float3 total=0;
 [loop] for(uint i=0;i<point_options.x;++i) {
   float4 p=point_sources[i].position_range;float3 delta=p.xyz-position;
   float near=saturate(1-dot(delta,delta)/max(p.w*p.w,1e-3));
   total+=point_sources[i].color.rgb*near*near;
 }
 return total;
}
float3 lighting(float3 n,float3 points) {
 if(sun_color.w>0) return saturate(ambient.rgb+sun_color.rgb*saturate(dot(normalize(n),sun_direction.xyz))+points);
 return saturate((0.4+0.6*saturate(dot(normalize(n),normalize(float3(0.3,1,-0.5))))).xxx+points);
}
// Remastered foliage vertices (widgets.hpp foliage_layer): tile 0x40000000 with the height above the plant's
// root in 1/16 units (bits 8..19) and a per-plant hash (bits 0..7); 0x20000000 when the colour is the
// ground's baked light (the grass layer). Only widget-pass draws carry them.
bool is_foliage(uint tile){return remaster.x>0 && material.w!=0 && (tile&0xC0000000)==0x40000000;}
float foliage_height(uint tile){return ((tile>>8)&0xfff)/16.0;}
// Wind (wind = time, strength, direction X/Z): a lean with slow gusts rolling across the map, plus a sway
// per plant; it grows with height, so roots stay put.
float3 foliage_wind(float3 w,uint tile){
 float h=foliage_height(tile);
 if(h==0)return 0;
 float t=wind.x;float phase=dot(w.xz,float2(0.13,0.09))+(tile&0xff)*0.0246;
 float gust=0.55+0.45*sin(t*0.6-dot(w.xz,wind.zw)*0.035);
 // Narrow travelling ripples ride the broad gust. Wet stems flex less under load.
 float wave=sin(t*2.35-dot(w.xz,wind.zw)*0.36);
 float sway=sin(t*1.9+phase)*0.26+wave*(0.16+0.38*gust);
 float bend=WIND_BEND*pow(h,0.6)*wind.y*(1-0.18*weather.x-0.28*weather.y);
 float3 disp=float3(wind.z,0,wind.w)*bend*(gust+sway)+float3(-wind.w,0,wind.z)*bend*0.3*sin(t*2.7+phase*1.3);
 // All vertices of a plant use its root for contact, so opposing edges stay together.
 if(contact.w>0){
   float3 d=w-contact.xyz;
   float f=saturate(1-dot(d,d)*contact.w);
   float push=f*f*min(h,1.25);
   disp.xz+=d.xz*(0.54*push*rsqrt(0.40+dot(d.xz,d.xz)));
   disp.y-=0.28*push;
 }
 disp.y-=0.18*dot(disp.xz,disp.xz)/max(h,0.25);
 return disp;
}
struct In {float3 p:POSITION;float3 n:NORMAL;float2 uv:TEXCOORD;float4 c:COLOR;uint tile:LAYER;};
// Remastered static grass (grass = camera X/Z, reach, enabled): the vertex's tuft root is in n, its rank in
// uv.x, and its root-to-tip fraction in uv.y. As TerrainView::grass does on the CPU, tufts thin out past
// FLORA_THIN_START and shrink to their roots as their rank passes the thinning line and at the edge; a shrunk
// tuft is degenerate and draws nothing. Thinned tufts widen by up to FOLIAGE_FILL, so the ground stays covered.
In grass_vertex(In v){float3 root=v.n;float3 rel=v.p-root;float t=length(root.xz-grass.xy)/grass.z;
 float keep=t<FLORA_THIN_START?1.1:1.1-(t-FLORA_THIN_START)/(1-FLORA_THIN_START)*(1.1-FLORA_FAR_KEEP);float g=t>=1?0:min(1,(1-t)*5)*saturate((keep-v.uv.x)*8);
 float fill=1+FOLIAGE_FILL*(1-min(keep,1));
 v.p=root+rel*g*float3(fill,1,fill);uint h=(uint)(((v.tile>>8)&0xfff)*g);v.tile=(v.tile&~0xfff00u)|(h<<8);
 // Widgets already carry anchor lighting. Cached grass samples the chunk's nearby effects.
 [loop] for(uint j=1;j<=3;++j){
   if(point_options[j]==0)break;
   PointSource source=point_sources[point_options[j]-1];
   float3 delta=source.position_range.xyz-root;
   float range=source.position_range.w;
   float attenuation=saturate(1-dot(delta,delta)/max(range*range,0.001));
   // The glow tints the blade by its own colour (a fierce one no longer bleaches it), tips most.
   float3 glow=source.color.rgb*(attenuation*attenuation)*g;
   v.c.rgb+=glow*(v.c.rgb*(0.6+1.4*v.uv.y)+0.03+0.12*v.uv.y);
 }
 // Accent colours are applied only in the cached grass pass. Keep them out of the
 // general model pixel shader and fade them with the same factor as the geometry.
 if((v.tile&0x100000u)!=0)v.c.rgb+=float3(1.3,0.24,0.035)*smoothstep(0.55,1.0,v.uv.y)*g;
 if((v.tile&0x200000u)!=0)v.c.rgb+=float3(0.35,0.06,0.19)*smoothstep(0.25,0.54,rel.y)*g;
 v.n=normalize(float3(rel.x*1.4,max(rel.y,0.25)+0.45,rel.z*1.4));v.uv=float2(0,v.uv.y);return v;}
// The construction reveal below, as a fraction of a model-space height that has risen.
float reveal_alpha(float height) {
 if(model_reveal.w<=0 || model_reveal.z==1)return 1;
 float extent=model_reveal.y-model_reveal.x;
 float band=max(extent*0.25,5.0);
 float top=band+model_reveal.y-(band+extent)*saturate(1-model_reveal.z);
 return saturate((top-height)/band);
}
struct Out {float4 p:SV_POSITION;float3 n:NORMAL;float2 uv:TEXCOORD;float4 c:COLOR;nointerpolation uint tile:LAYER;float3 w:TEXCOORD1;nointerpolation float3 anchor:TEXCOORD2;float detail:TEXCOORD3;float3 points:TEXCOORD4;float3 point_only:TEXCOORD5;};
Out scene_vertex(In v,float3 root) {Out o;
 if(grass.w>0 && is_foliage(v.tile))v=grass_vertex(v);
 float4 w=mul(float4(v.p,1),world);
 if(is_foliage(v.tile)){w.xyz+=foliage_wind(root,v.tile);
  w.y-=SNOW_BURY*weather.y*(0.7+0.3*sin(root.x*0.31+1.7*sin(root.z*0.23)));} // Settled snow buries the stems.
 if(remaster.y>0)w.xyz=v.p+eye.xyz;
 o.p=mul(w,view_projection);o.w=w.xyz;o.anchor=v.n;o.n=normalize(mul(v.n,(float3x3)world));o.uv=v.uv;o.c=v.c;o.tile=v.tile;
 // Fixed-function D3D7 lighting is evaluated at vertices, before texture modulation and fog.
 bool land=material.y==0 && options.y>0.5;
 o.points=(material.z==0 && material.w==0)?point_lighting(w.xyz,land && v.tile!=0x80000006?float3(0,1,0):o.n,land):0;
 if(air.y>0)o.points=drop_lighting(w.xyz);
 o.point_only=o.points;
 if(material.y!=0 && material.z==0 && material.w==0)o.points=lighting(o.n,o.points);
 // MRMINSTANCE::FillVertexBuffer 0x1601d5c0: construction reveals from bottom to top, with a
 // max(quarter height,5) fade band and byte-quantized vertex alpha. Collision bounds do not scale.
 if(model_reveal.w>0 && model_reveal.z!=1)o.c.a=floor(reveal_alpha(v.p.y)*255.0)/255.0;
 // Detail light, lit per vertex by D3D7 (3d_d3d 0x180124f0): a point light with range and attenuation
 // 1 + 3 d^2 / range^2 from the outer range that sub_1603B080 scaled by 1.25 along with the colour. The near
 // batches (sub_1603A070) give every vertex the normal (0, 0, 1) (up here) and diffuse white; the ambient is 0.
 float3 to_light=detail_light.xyz-w.xyz;float d=length(to_light);float range=options.w*1.25;
 o.detail=d>range?0:saturate(1.25*saturate(to_light.y/max(d,1e-3))/(1+3*d*d/(range*range)));
 if(is_foliage(v.tile))o.detail=foliage_height(v.tile); // Models don't use the detail light.
 return o;}
// Static grass rides height-only land edits: land_lift holds each grid point's rise since the tufts were placed
// (TerrainView::grass_lift), read bilinearly at the tuft's root as TerrainView::lift_at does.
Texture2D<float> land_lift:register(t8);
float land_lift_at(float2 xz){uint w,h;land_lift.GetDimensions(w,h);if(w<2||h<2)return 0;
 float2 g=clamp(xz/10,0,float2(w-1,h-1));int2 i=min((int2)g,int2(w-2,h-2));float2 f=g-i;
 float a=land_lift.Load(int3(i,0)),b=land_lift.Load(int3(i+int2(1,0),0)),c=land_lift.Load(int3(i+int2(0,1),0)),d=land_lift.Load(int3(i+1,0));
 return lerp(lerp(a,b,f.x),lerp(c,d,f.x),f.y);}
Out vs_main(In v){if(grass.w>0){float l=land_lift_at(v.n.xz);v.n.y+=l;v.p.y+=l;}
 return scene_vertex(v,grass.w>0?v.n:v.p);}
// Remastered sun shadows: the shadow map (t6) seen from the sun through shadow_matrix; shadow = enabled,
// sampling spread, depth bias, model strength. 3x3 filtered comparisons, fading out at the square's edge.
Texture2D<float> shadow_map:register(t6);SamplerComparisonState shadow_sampler:register(s1);
float sun_visibility(float3 w) {
 if(shadow.x<=0) return 1;
 float4 s=mul(float4(w,1),shadow_matrix);float2 uv=s.xy*float2(0.5,-0.5)+0.5;
 float2 edge=saturate((0.5-abs(uv-0.5))*10);float fade=min(edge.x,edge.y);
 if(fade<=0 || s.z>=1) return 1;
 float lit=0;
 [unroll] for(int y=-1;y<=1;y++) [unroll] for(int x=-1;x<=1;x++)
   lit+=shadow_map.SampleCmpLevelZero(shadow_sampler,uv+float2(x,y)*shadow.y,s.z-shadow.z);
 return lerp(1,lit/9,fade);
}
// Weather on the sun: a storm (weather.z) overcasts it, dimming it and fading its shadows; a lightning
// flash (weather.w) lights the scene from the sun's side, bringing the shadows back for its moment.
// Snowfall (air.x), ash (air.z) and embers (air.w) overcast it more gently; embers warm it.
float shadow_amount(){return saturate(1-max(max(STORM_SHADOW_FADE*weather.z,SNOW_SHADOW_FADE*air.x),ASH_SHADOW_FADE*max(air.z,0.4*air.w))+LIGHTNING_SHADOW*weather.w);}
float3 sun_light(){return sun_color.rgb*(1-max(max(STORM_SUN_DIM*weather.z,SNOW_SUN_DIM*air.x),ASH_SUN_DIM*max(air.z,0.4*air.w)))
 *lerp(float3(1,1,1),float3(1.12,0.84,0.62),0.6*air.w)+float3(0.8,0.87,1)*LIGHTNING_LIGHT*weather.w;}
// A flash seen in the sky along `dir`: a glow gathered on the side it lights from (the sun's, raised to the
// shadow map's lowest elevation, so it agrees with the shadows), over a faint flicker everywhere.
float lightning_glow(float3 dir){
 float3 from=normalize(float3(sun_direction.x,max(sun_direction.y,SHADOW_MIN_ELEVATION),sun_direction.z));
 return weather.w*pow(saturate(0.5+0.5*dot(dir,from)),LIGHTNING_SKY_FOCUS);}
// The fog colour under a storm (weather.z): darker and greyer, matching the storm sky's horizon.
float3 storm_fog_color(){float3 f=fog_color.rgb*(1-STORM_FOG_DARKEN*weather.z);
 return lerp(f,dot(f,float3(0.299,0.587,0.114)).xxx,STORM_FOG_GREY*weather.z);}
// The rain mist's colour: a blue-grey lit by the scene's light (ambient and the storm-dimmed sun), so it
// reads as pale haze on any map, whatever its fog colour.
float3 rain_fog_color(){
 float l=dot(ambient.rgb+sun_color.rgb*(1-STORM_SUN_DIM*weather.z),float3(0.299,0.587,0.114));
 return float3(0.86,0.9,1)*l*RAIN_FOG_LIGHT;}
// The snow haze: a pale, nearly neutral veil that darkens with the scene. The sky's horizon uses it too.
float3 snow_fog_color(){
 float l=dot(ambient.rgb+sun_color.rgb,float3(0.299,0.587,0.114));
 return float3(0.72,0.78,0.85)*saturate(0.5+0.45*l);}
// Smoke in the air: ash (air.z) is a grey-brown pall, embers (air.w) light it orange from below. `up` runs
// from the horizon to overhead; the land's haze uses the horizon's colour.
float smoke_amount(){return saturate(air.z+EMBER_SMOKE*air.w);}
float3 smoke_color(float up){
 float heat=air.w/max(air.z+air.w,1e-3);
 float3 ash=lerp(float3(0.69,0.645,0.59),float3(0.38,0.365,0.35),up);
 float3 fire=lerp(float3(0.84,0.42,0.12),float3(0.27,0.155,0.095),up);
 float l=dot(ambient.rgb+sun_color.rgb,float3(0.299,0.587,0.114));
 return lerp(ash,fire,heat)*saturate(0.28+0.42*l);}
// Smooth 2D value noise in 0..1 (drawing-only patterns).
float noise_hash(float2 p){return frac(sin(dot(p,float2(127.1,311.7)))*43758.5453);}
float value_noise(float2 p){float2 i=floor(p),f=frac(p);f=f*f*(3-2*f);
 return lerp(lerp(noise_hash(i),noise_hash(i+float2(1,0)),f.x),lerp(noise_hash(i+float2(0,1)),noise_hash(i+float2(1,1)),f.x),f.y);}
// Curtains of heavier and lighter rain drifting around the horizon, around 1. The sky and the land share them.
float rain_sheets(float3 dir){
 float flat_length=length(dir.xz);
 float2 p=dir.xz/max(flat_length,1e-3);float2 slide=wind.zw*wind.x;
 float n=0.62*value_noise(p*4.5+slide*0.07+dir.y*float2(1.5,-1.1)+20)+0.38*value_noise(p*13+slide*0.16+dir.y*float2(3.1,-2.2)+50);
 return 1+RAIN_SHEETS*(2.4*n-1.2)*saturate(2*flat_length-0.6);}
// Remastered Look (remaster.x): fog that eases in over the map's own range, mist that pools below the
// floor height (remaster.z) with falloff remaster.w, fog lit towards the sun, and rain mist that thickens
// with distance past a clear area around the camera while it rains or hails (weather.z) or snows (air.x), and smoke.
float3 remastered_fog(float3 rgb,float3 w,bool additive,float original) {
 float3 ray=w-eye.xyz;float dist=length(ray);float3 dir=ray/max(dist,1e-3);
 float t=max(dist-fog.x,0)/max(fog.y-fog.x,1e-3);
 float visible=fog.w!=0?original:exp(-FOG_EASE*t*t);
 float f=max(remaster.w,1);float x=clamp(dir.y*dist/f,-20,60);
 float g=abs(x)>1e-3?(1-exp(-x))/x:1-0.5*x;
 float mist=min(MIST_DENSITY/max(fog.y,1)*dist*exp(clamp((remaster.z-eye.y)/f,-60,4))*g,40);
 visible*=1-MIST_STRENGTH*(1-exp(-mist));
 float rain=weather.z>0?1-exp(-weather.z*rain_sheets(dir)*max(dist-RAIN_FOG_START,0)/RAIN_FOG_DISTANCE):0;
 float3 sun=sun_color.rgb*FOG_SUN_TINT*pow(saturate(dot(dir,sun_direction.xyz)),FOG_SUN_FOCUS)*(1-weather.z);
 float3 flash=fog_color.rgb*LIGHTNING_FOG*lightning_glow(dir);
 float snow=1-exp(-air.x*max(dist-SNOW_FOG_START,0)/SNOW_FOG_DISTANCE);
 float smoke=1-exp(-smoke_amount()*max(dist-SMOKE_FOG_START,0)/SMOKE_FOG_DISTANCE);
 if(additive)return rgb*visible*(1-rain)*(1-snow)*(1-smoke);
 float3 haze=lerp(storm_fog_color()+sun,smoke_color(0),0.85*smoke_amount())+flash; // The map's own haze turns to smoke.
 float3 clear=lerp(lerp(haze,rgb,visible),snow_fog_color(),snow);
 return lerp(lerp(clear,smoke_color(0),smoke),rain_fog_color()+flash,rain);
}
Texture2D cloud_noise:register(t7);
SamplerState ground_sampler:register(s2);
// Adjacent slices are packed into RG by renderer_shared::cloud_noise_image.
float sky_noise(float3 p) {
    float3 cell = floor(p);
    float3 f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float2 uv = (cell.xy + cell.z * float2(37.0, 113.0) + f.xy + 0.5) / 256.0;
    float2 n = cloud_noise.SampleLevel(ground_sampler, uv, 0).rg;
    return lerp(n.x, n.y, f.z);
}
float cloud_body(float3 p) {
    return 0.63 * sky_noise(p) + 0.37 * sky_noise(p.zxy * 2.13 + 13.2);
}
float cloud_profile(float height) {
    float d = height - 0.46;
    return 0.94 * d * d;
}
// Blend densities only while a front passes. Both light and view rays use the same field.
float weather_body(float3 fair, float3 front, float cover) {
    if (cover >= 1.0) { return cloud_body(front); }
    if (cover <= 0.0) { return cloud_body(fair); }
    return lerp(cloud_body(fair), cloud_body(front), cover);
}
float cloud_detail(float3 p, float3 drift, float3 weights) {
    float3 q = p.yzx * 4.37 - drift * 0.43;
    return 0.21 * weights.x * (sky_noise(q) - 0.5) + 0.105 * weights.y * (sky_noise(q.zxy * 2.17) - 0.5)
         + 0.055 * weights.z * (sky_noise(q * 4.63) - 0.5);
}
float3 remastered_sky(float3 w) {
    float3 dir = normalize(w - eye.xyz);
    float storm = weather.z;
    // The sky pass receives falling snow in weather.y. Reuse the cloud volume with a
    // softer, lighter ceiling and leave storm lighting and lightning on their own controls.
    float snow = saturate(weather.y) * (1.0 - storm);
    float smoke = smoke_amount() * (1.0 - storm) * (1.0 - snow);
    float overcast = max(max(smoothstep(0.0, 0.48, storm), smoothstep(0.0, 0.85, snow)), smoothstep(0.0, 0.6, smoke));
    float h = pow(1.0 - abs(dir.y), HORIZON_FOCUS) * HORIZON_HAZE;
    float rain = pow(1.0 - abs(dir.y), 2.0) * RAIN_SKY_HAZE * storm;
    if (storm > 0.0) rain = saturate(rain * (0.35 + 0.65 * rain_sheets(dir)));
    float flash = lightning_glow(dir);
    float lit = 1.0 - STORM_SKY_DARKEN * 0.59 * storm + LIGHTNING_SKY_AMBIENT * weather.w + STORM_CLOUD_FLASH * flash;
    float3 sun = normalize(float3(sun_direction.x, max(0.18, sun_direction.y), sun_direction.z));
    float angle = length(dir - sun);
    float direct = saturate(dot(dir, sun));
    // The map's horizon, middle sky and zenith are independent of its ground fog.
    float2 seed = windows[5].xy;
    float style = windows[5].z;
    float fire = style == 2.0 ? 1.0 : 0.0;
    float gold = style == 1.0 ? 1.0 : 0.0;
    float elevation = max(dir.y, 0.0);
    float3 low = lerp(windows[0].rgb, windows[1].rgb, smoothstep(0.0, 0.31 - 0.08 * gold, elevation));
    float3 gradient = lerp(low, windows[2].rgb, smoothstep(0.19, 0.78, elevation));
    // Sample the upper haze on the viewing sphere. Keep it faint and
    // isotropic so clear patches stay open, including straight overhead.
    float3 high = dir * 4.8 + float3(seed.x, 3.4, seed.y)
                - float3(wind.z, 0.0, wind.w) * (0.017 * wind.x);
    float curl = cloud_body(high) - 0.5;
    float haze = smoothstep(0.0, 0.36, curl) * windows[4].w;
    float3 painted = lerp(gradient, windows[4].rgb, haze * 0.085);
    // Keep the broken sheet of smaller clouds close to the horizon.
    float skySlope = 0.5 * (dir.y + sqrt(dir.y * dir.y + 0.09));
    float2 uv = dir.xz / (0.18 + skySlope) + seed - wind.zw * (0.004 * wind.x);
    float3 ripples = float3(uv.x * 8.6, uv.y * 8.6, 9.2) + float3(curl, -curl, curl);
    float fine = cloud_body(ripples.zxy * 2.41) - 0.5;
    float waves = cloud_body(ripples) + fine * 0.43 + 0.14 * (sky_noise(ripples * 6.1) - 0.5);
    float mask = smoothstep(0.39, 0.64, waves + 0.54 * curl);
    float edgeLight = smoothstep(0.22, 0.70, cloud_body(ripples + sun * 0.39) - 0.32 * fine);
    float3 pearl = lerp(windows[3].rgb, windows[4].rgb * 1.22, 1.0 - edgeLight * 0.84);
    float altitude = smoothstep(0.015, 0.19, elevation) * (1.0 - smoothstep(0.28, 0.62, elevation));
    float sheetWeight = altitude * mask * (0.32 + 0.41 * gold - 0.16 * fire);
    float3 layered = lerp(painted, pearl, sheetWeight);
    // Looking over the islands, distant cloud banks merge into the world's
    // haze. Project from the view ray so the horizon wraps without a seam.
    float below = max(-dir.y, 0.0);
    // The lower shell curves away continuously even above eye level.
    float seaSlope = 0.5 * (sqrt(dir.y * dir.y + 0.16) - dir.y);
    float2 seaUV = dir.xz / seaSlope + seed - wind.zw * (0.015 * wind.x);
    float3 sea = float3(seaUV.x, 3.7, seaUV.y);
    float swell = cloud_body(sea * 1.75);
    float foam = cloud_body(sea.zxy * 6.4 + swell * 2.8);
    float billowLight = smoothstep(0.23, 0.82, swell + 0.36 * (foam - 0.5));
    float3 mist = lerp(fog_color.rgb, windows[1].rgb, 0.36);
    float3 abyss = lerp(windows[3].rgb, mist, 0.38 + 0.37 * billowLight);
    float3 seaLight = lerp(abyss, windows[0].rgb, 0.38 * billowLight);
    float3 under = lerp(seaLight, windows[3].rgb * 0.56, smoothstep(0.13, 0.93, below));
    // Pyro: a broken incandescent rim over a deep bed of ash.
    float plume = smoothstep(-0.13, 0.12, dir.y + (swell - 0.5) * 0.14 + (foam - 0.5) * 0.065);
    float cinders = smoothstep(0.52, 0.87, swell + 0.34 * (foam - 0.5));
    float3 ash = lerp(windows[3].rgb * 0.35, windows[2].rgb, billowLight)
               + windows[4].rgb * cinders * (0.37 - 0.26 * below);
    float3 ember = lerp(ash, layered * (0.78 + 0.40 * billowLight), plume);
    float3 horizon = lerp(under, layered, smoothstep(-0.14, 0.055, dir.y));
    float3 groundSky = lerp(horizon, ember, fire * (1.0 - smoothstep(0.09, 0.32, dir.y)));
    float3 base = groundSky + windows[0].rgb * gold * 0.29 * exp2(-165.0 * (dir.y - 0.075) * (dir.y - 0.075));
    // Storms keep a muted reflection of the world's horizon in the cloud base.
    float3 stormTint = lerp(float3(0.50, 0.61, 0.73), gradient, 0.49 + 0.23 * fire);
    float3 palette = lerp(base, stormTint, 0.78 * storm * smoothstep(-0.15, 0.18, dir.y));
    float3 tint = lerp(palette, float3(1.0, 1.0, 1.0) * dot(palette, float3(0.299, 0.587, 0.114)), STORM_FOG_GREY * 0.65 * storm);
    float3 light = lerp(float3(1.0, 0.79, 0.55), sun_color.rgb, 0.52);
    float3 winter = lerp(float3(0.78, 0.84, 0.91), float3(0.46, 0.54, 0.66), saturate(dir.y));
    winter = lerp(winter, gradient, 0.14);
    tint = lerp(tint, winter, snow);
    stormTint = lerp(stormTint, winter, snow);
    light = lerp(light, float3(0.91, 0.95, 1.0), snow);
    // Ash and embers hang the same deck as a smoke pall, its folds lit from the horizon.
    float3 pall = lerp(smoke_color(saturate(1.6 * dir.y)), gradient * dot(smoke_color(0.5), float3(0.4, 0.4, 0.2)), 0.12);
    tint = lerp(tint, pall, smoke);
    stormTint = lerp(stormTint, pall, smoke);
    light = lerp(light, smoke_color(0.0) * 1.3, smoke);
    float3 sky = tint;
    float trans = 1.0;
    float deck = lerp(smoothstep(-0.035, 0.235, dir.y), smoothstep(-0.12, 0.025, dir.y), overcast);
    if (deck > 0.0) {
        // March a curved deck from base to crown. The effective elevation bounds
        // the path at grazing angles and keeps the horizon continuous.
        float slope = 0.52 * (dir.y + sqrt(dir.y * dir.y + 0.14));
        float3 ray = float3(dir.x / slope, 1.0, dir.z / slope);
        float3 drift = float3(wind.z, 0.0, wind.w) * (0.038 * wind.x);
        float3 offset = float3(seed.x, 0.0, seed.y);
        float3 shape = float3(windows[2].w, 1.0, 1.0);
        float3 origin = (ray * windows[1].w - drift) * shape + offset;
        float3 bankRay = ray * shape * (0.31 + 0.52 * windows[3].w);
        // Broad weather cells group smaller billows into banks with open sky between.
        float bank = sky_noise(origin * 0.43 + 7.4) - 0.5;
        // Filter each octave by the distance between successive samples in
        // noise cells. Shallow rays otherwise alias fine detail into stripes.
        float stepSize = 1.0 / 40.0;
        float3 frequencies = float3(1.0, 2.17, 4.63) * (4.37 * stepSize);
        float3 fairWeights = 1.0 - smoothstep(0.35, 1.35, frequencies * length(bankRay));
        float3 rainWeights = 1.0 - smoothstep(0.35, 1.35, frequencies * length(ray) * 0.72);
        float threshold = windows[0].w + 0.065 * elevation * windows[4].w - 0.24 * bank;
        // A continuous upper deck replaces the open sky behind the lower volume.
        // Its slower drift and broad folds remain visible through breaks in the scud.
        float3 backdrop = tint;
        float3 rainOrigin = origin;
        float rainThreshold = threshold;
        float rainBase = 1.0;
        if (overcast > 0.0) {
            float3 top = ray * 3.6 - drift * 0.68 + 21.3 + offset;
            float fold = cloud_body(top * 0.43);
            float3 curl = top + float3(fold, -fold, fold) * 1.65;
            float billow = cloud_body(curl * 1.62);
            float veil = sky_noise(curl.zxy * 8.5);
            float depth = saturate(0.55 * fold + 0.34 * billow + 0.11 * veil);
            rainBase = 0.64 - 0.48 * depth;
            float3 ceilingLight = lerp(tint, stormTint, 0.58);
            float3 stratus = ceilingLight * (1.48 - 0.92 * depth + 0.18 * (billow - veil));
            backdrop = lerp(tint, stratus, overcast);
            // A lower, faster frontal layer grows in independently of the fair-weather clouds.
            rainOrigin = ray * 1.91 - drift * 1.85 + offset + float3(8.7, 17.4, 3.1);
            rainThreshold = 0.46 - 0.075 * storm - 0.16 * (fold - 0.5);
        }
        float cutoff = lerp(threshold, rainThreshold, overcast);
        float3 shadow = tint * lerp(float3(0.39, 0.44, 0.56), float3(0.53, 0.47, 0.49), overcast);
        float3 bright = lerp(tint, light, 0.32 - 0.21 * storm) * (1.20 + 0.66 * pow(direct, 9.0) * (1.0 - overcast));
        float3 scatter = float3(0.0, 0.0, 0.0);
        // Midpoints keep the sampling pattern independent of screen pixels.
        [loop] for (int i = 0; i < 40; ++i) {
            float height = (float(i) + 0.5) * stepSize;
            float3 fair = origin + bankRay * height;
            float3 front = rainOrigin + ray * (height * 0.72);
            float coarse = weather_body(fair, front, overcast) - cutoff - cloud_profile(height);
            // Join the two layers with a continuous, uneven underside in rain.
            // Even the thinnest part of a front has optical depth above its base.
            float sheet = overcast * smoothstep(rainBase - 0.17, rainBase + 0.16, height);
            if (coarse < -0.19 && sheet <= 0.0) { continue; }
            float detail = cloud_detail(overcast >= 1.0 ? front : fair, drift, overcast >= 1.0 ? rainWeights : fairWeights);
            if (overcast > 0.0 && overcast < 1.0) {
                detail = lerp(detail, cloud_detail(front, drift, rainWeights), overcast);
            }
            float billows = smoothstep(-0.035, 0.21, coarse + detail);
            float fill = sheet * (0.85 + detail);
            float density = billows + (1.0 - billows) * fill;
            if (density <= 0.0) { continue; }
            // Short and long optical paths give lobes a silver edge and dark core.
            float nearSun = weather_body(fair + sun * 0.17, front + sun * 0.17, overcast)
                          - cutoff - cloud_profile(height + sun.y * 0.15);
            float farSun = weather_body(fair + sun * 0.49, front + sun * 0.49, overcast)
                         - cutoff - cloud_profile(height + sun.y * 0.44);
            float diffuse = overcast * smoothstep(rainBase - 0.3, rainBase + 0.1, height);
            float illumination = exp2(-9.0 * max(0.0, nearSun + detail * 0.55) - 6.0 * max(0.0, farSun)
                                      - diffuse * (1.05 - 2.0 * detail));
            float3 source = shadow * (0.78 + height + 0.46 * storm) + bright * (illumination * (0.82 + 0.09 * storm) + 0.13 * height);
            // Shadow colours come from the painted world. Grazing sunlight
            // catches the fine edges, with a warmer glow on the underside.
            float rim = illumination * (1.0 - 0.62 * density);
            float3 bounce = lerp(windows[3].rgb, tint, 0.19 + 0.24 * height);
            float3 glow = windows[4].rgb * (1.02 + 0.28 * pow(direct, 7.0) + 0.45 * fire);
            float3 cloud = lerp(bounce, glow, 0.64 * illumination + 0.32 * rim) * (1.0 + detail * 0.64);
            float3 scatterLight = lerp(cloud, source, overcast);
            float opacity = 1.0 - exp2(-density * ((11.0 * stepSize) * lerp(windows[3].w, 1.0, overcast) / slope));
            scatter += scatterLight * (trans * opacity);
            trans *= 1.0 - opacity;
            if (trans < 0.002) { break; }
        }
        sky = lerp(tint, backdrop * trans + scatter, deck * lerp(0.88 - 0.18 * windows[4].w, 1.0, overcast));
    }
    // A compact luminous disc, inner corona and diffuse aureole behind the cloud deck.
    float disc = 1.0 - smoothstep(0.031, 0.034, angle);
    float corona = exp2(-36.0 * abs(angle - 0.031));
    float halo = SUN_CORE * pow(direct, SUN_CORE_FOCUS) + SUN_HALO * pow(direct, SUN_HALO_FOCUS);
    float visible = (1.0 - overcast) * (1.0 - overcast);
    sky += light * visible * ((3.8 * disc + 0.69 * corona) * trans + halo * (0.14 + 0.86 * trans));
    // The sun survives as a dull red disc in thin smoke.
    sky += float3(0.95, 0.36, 0.14) * smoke * (0.5 * disc + 0.22 * pow(direct, 90.0)) * (0.35 + 0.65 * trans);
    // Diffuse sky light through the snow curtain, strongest at the horizon.
    float luminance = dot(sky, float3(0.299, 0.587, 0.114));
    float3 diffuseSky = float3(0.82, 0.90, 1.0) * (0.25 + 0.60 * luminance + 0.08 * direct);
    sky = lerp(sky, diffuseSky, snow);
    sky = lerp(sky, winter, snow * (1.0 - smoothstep(0.0, 0.33, abs(dir.y))) * 0.78);
    sky = lerp(sky, storm_fog_color(), h * lerp(1.0, 0.32 + 0.68 * overcast, smoothstep(-0.09, 0.01, dir.y)));
    sky = lerp(sky, snow_fog_color(), pow(1.0 - abs(dir.y), 3.0) * SNOW_SKY_HAZE * snow);
    sky = lerp(sky, smoke_color(0.0), pow(1.0 - abs(dir.y), 3.0) * SMOKE_SKY_HAZE * smoke);
    return lerp(sky, rain_fog_color(), rain) * lit;
}
// Light on settled snow: mostly the sky's, so it stays near white under strongly coloured lamps and suns.
float3 snow_light(float3 light,float keep){
 float l=dot(light,float3(0.299,0.587,0.114));
 return lerp(float3(0.96,0.98,1.0)*l,light,keep);}
// Remastered model lighting per pixel: a soft terminator, sky/ground ambient and a rim on the sun's side.
float3 remastered_light(float3 n,float3 points,float3 w,float3 albedo) {
 n=normalize(n);float3 v=normalize(eye.xyz-w);float ndl=dot(n,sun_direction.xyz);
 float diffuse=saturate((ndl+LIGHT_WRAP)/(1+LIGHT_WRAP));
 float3 sky=ambient.rgb*(SKY_AMBIENT_BASE+SKY_AMBIENT_UP*(n.y*0.5+0.5));
 float rim=pow(1-saturate(dot(n,v)),3)*saturate(0.5-0.5*dot(v,sun_direction.xyz));
 float lit=lerp(1-shadow.w*shadow_amount(),1,sun_visibility(w));
 float3 spec=0;
 // Match scene.wgsl. Bounded highlights for the game's display-space lighting.
 if((material.y&2u)!=0) {
   float rough=((material.y>>8)&255u)/255.0;
   float metal=((material.y>>16)&255u)/255.0;
   float gloss=1-rough;
   float3 h=v+sun_direction.xyz;
   float nh=saturate(dot(n,h)*rsqrt(max(dot(h,h),1e-6)));
   float lobe=pow(nh,4+124*gloss*gloss);
   float3 tint=lerp(float3(.14,.14,.14),albedo,metal);
   spec=tint*lobe*gloss*saturate(ndl)*sun_light()*lit*MODEL_BRIGHTNESS;
   diffuse*=1-.45*metal;
   rim*=.25+.75*gloss;
 }
 float3 light=min((sky+sun_light()*(diffuse+rim*RIM_LIGHT)*lit)*MODEL_BRIGHTNESS+points,LIGHT_MAX);
 // Models out in the weather: material.y bit 2 stands still, bit 3 moves. Glows stay as they are.
 if((material.y&12u)!=0 && (material.x&0x7f00)!=0x2000 && weather.x+weather.y>0) {
   bool mover=(material.y&8u)!=0;
   float3 luma=float3(0.299,0.587,0.114);
   float tone=dot(albedo,luma);
   // Rain soaks every face but the undersides: a darker surface with a film that mirrors the sky.
   float wet=weather.x*saturate(0.7+0.6*n.y);
   float3 r=reflect(-v,n);
   float film=0.10+0.75*pow(1-saturate(dot(n,v)),3);
   float3 above=float3(0.82,0.91,1.0)*dot(ambient.rgb+sun_light(),luma);
   float glint=pow(saturate(dot(r,sun_direction.xyz)),48)*(1-weather.z)*lit;
   albedo*=1-WET_MODEL_DARKEN*wet;
   spec+=wet*WET_MODEL_SHINE*(0.4+1.2*tone)*(above*film*saturate(0.35+0.75*r.y)+sun_light()*glint*0.6);
   // Snow takes the flattest faces first, then spreads down the slopes. Dark cracks hold out longest.
   float uneven=mover?0:0.42*(value_noise(w.xz*0.8+w.y*0.37)-0.5)+0.2*(value_noise(w.xz*3.1-w.y*1.3)-0.5);
   // Creatures shake it off all but their shoulders and backs.
   float start=mover?1.35-0.8*weather.y:0.62-0.52*weather.y;
   float cover=saturate(2.5*weather.y)*smoothstep(start,start+0.4,n.y+uneven+(mover?0.1:0.3)*(tone-0.35));
   cover*=mover?SNOW_MOVERS:SNOW_MODELS;
   albedo=lerp(albedo,float3(0.88,0.92,0.97)*(0.9+0.16*tone),cover);
   light=lerp(light,snow_light(light,0.25),cover);
   spec*=1-0.85*cover;
 }
 return albedo*light+spec;
}
// Snow uses the same surface relief and shadowed light as the exposed ground. `level` is 1 on flat ground,
// where water can stand.
float3 remastered_ground(float3 albedo,float3 light,float3 w,float3 normal,float roughness,float2 drift,float level) {
 float vis=sun_visibility(w);
 light*=GROUND_BRIGHTNESS*lerp(1-SHADOW_GROUND*shadow_amount(),1,vis)*(1+LIGHTNING_LIGHT*weather.w*vis);
 float3 luma=float3(0.299,0.587,0.114);
 float3 ground=albedo*light;
 if(weather.x>0) {
  float wet=weather.x;
  float3 v=eye.xyz-w;float dist=length(v);v/=max(dist,1e-3);
  // Puddles gather in world-fixed patches of flat, sheltered ground and spread as it soaks.
  float basin=0.5*value_noise(w.xz/PUDDLE_SIZE)+0.28*value_noise(w.xz/(PUDDLE_SIZE*0.31)+7)+0.3*drift.x;
  float brim=1-PUDDLE_COVER*(0.4+0.6*wet);
  float pool=level*saturate(2*wet)*smoothstep(brim,brim+0.07,basin)*(1-0.75*smoothstep(90,260,dist));
  float3 n=normalize(lerp(float3(0,1,0),normal,lerp(0.28,0.015,pool)));
  float3 r=reflect(-v,n);float away=1-saturate(dot(n,v));
  // The cloud deck they mirror: broken light and shade in the map's own hue, flaring with lightning.
  float3 hue=storm_fog_color();
  float3 storm_sky=rain_fog_color()*1.6;
  storm_sky=lerp(storm_sky,hue*dot(storm_sky,luma)/max(dot(hue,luma),0.02),0.5);
  float3 above=lerp(lerp(fog_color.rgb,float3(0.52,0.64,0.82),0.45),storm_sky,weather.z);
  above*=0.62+0.76*value_noise(r.xz/max(r.y,0.12)*1.3+wind.zw*wind.x*0.02)+1.5*weather.w;
  float film=wet*(0.03+0.34*away*away*away)*(1.25-roughness);
  float mirror=0.16+0.70*away*away*away;
  ground*=1-WET_DARKEN*wet*(1+0.8*pool);
  ground=lerp(ground,above,saturate(lerp(film,mirror,pool)*PUDDLE_SHINE));
  // The sun mirrors in the puddles, and not while the storm overcasts it.
  float glint=sun_color.w>0?pow(saturate(dot(r,sun_direction.xyz)),WET_GLOSS)*WET_SHINE*(1.4-0.6*roughness)*wet*vis*(1-weather.z)*pool:0;
  ground+=sun_color.rgb*glint;
 }
 if(weather.y<=0 || drift.x<=0) return ground;
 // Sheltered pockets fill first, then the snow closes over everything but the steep faces.
 float amount=weather.y;
 bool ice=bump.x==4.0;
 float cover=SNOW_COVER*(ice?amount*smoothstep(0.05,0.81,drift.x+0.45*amount)
  :saturate(4*amount)*smoothstep(0.72-0.70*amount,1.02-0.72*amount,drift.x));
 float brightness=dot(albedo,luma);
 // A deep layer hides the soil's colour and most of its grain.
 float powder=ice?0.42+0.59*brightness+drift.y:lerp(0.6,0.83,amount)+lerp(0.4,0.12,amount)*brightness+drift.y*lerp(1,0.5,amount);
 // Keep the blue sky bounce on Stratos. Other worlds have strongly coloured baked light.
 float3 lit=ice?lerp(light,dot(light,luma).xxx,0.14):0.32+0.90*snow_light(light,0.1);
 return lerp(ground,float3(0.92,0.95,1.0)*powder*lit,cover);
}
// Remastered foliage shading: wrapped directional sunlight from the plant's normal, sky/ground hemisphere
// softness, sun shadows and lightning flash, subsurface backlight, sunlit sheen, per-plant tint, and root AO.
float3 foliage(float3 rgb,float3 w,float3 n,uint tile,float h,float uv_y) {
 n=normalize(n);
 float vis=sun_visibility(w);float sun=sun_color.w>0?1:0;
 bool baked=(tile&0x20000000)!=0;
 bool rigid=baked && h==0;
 float ndl=dot(n,sun_direction.xyz);
 float wrap=saturate((ndl+0.65)/1.65);
 float3 sl=sun_light();
 float sun_luma=dot(sl,float3(0.299,0.587,0.114));
 float hemi=0.92+0.14*(n.y*0.5+0.5);
 rgb*=lerp(1-SHADOW_GROUND*shadow_amount()*(baked?1:0.65),1,vis)*(1+LIGHTNING_LIGHT*weather.w*vis);
 if(!baked)
  rgb*=hemi*(0.78+0.28*wrap+FOLIAGE_SUN*vis*sun*sun_luma*(0.35+0.95*wrap));
 else
  rgb*=lerp(1.0,lerp(0.84,1.18,wrap),vis*sun)*(0.94+0.1*(n.y*0.5+0.5));
 float leaf_up=rigid?0:(baked?saturate(uv_y):saturate(h/FOLIAGE_ROOT_HEIGHT));
 float3 vdir=normalize(w-eye.xyz);
 float back=pow(saturate(dot(vdir,sun_direction.xyz)),4)*FOLIAGE_BACKLIGHT*vis*sun*leaf_up;
 rgb+=rgb*sl*back*float3(1,1.12,0.65);
 float3 hv=normalize(sun_direction.xyz-vdir);
 float sheen=pow(saturate(dot(n,hv)),18.0)*FOLIAGE_SHEEN*vis*sun*leaf_up;
 // Water darkens the diffuse leaf and sharpens its sky reflection. Snow gathers on upper faces.
 rgb*=1-0.15*weather.x*leaf_up;
 rgb+=sl*sheen*(1+2.4*weather.x)*lerp(rgb,float3(1,1,0.9),0.35);
 if(weather.y>0){
   // Tips and upper faces whiten first; a thin frost mutes the rest.
   // Leaves are two-sided, so their normal may point either way.
   float cover=weather.y*saturate(0.42+smoothstep(0.1,0.75,rigid?n.y:abs(n.y))*(rigid?1:0.3+0.7*leaf_up));
   rgb=lerp(rgb,float3(0.80,0.87,0.96)*(0.42+0.46*lerp(1,vis,shadow_amount())*sun_luma),cover*0.86);
 }
 float k1=(tile&15)/15.0-0.5,k2=((tile>>4)&15)/15.0-0.5;
 rgb*=(1+FOLIAGE_TINT*2*k1)*(1+FOLIAGE_TINT*float3(k2,-0.4*k2,-k2));
 if(!baked)rgb*=lerp(FOLIAGE_ROOT,1,leaf_up);
 else if(!rigid)rgb*=lerp(0.76,1.0,saturate(uv_y*1.4));
 return rgb;
}
float3 fogged(float3 rgb,float3 w,bool additive) {
 if(fog.z<=0 || material.z!=0) return rgb;
 float d=dot(w-eye.xyz,view_dir.xyz);
 float f=fog.w!=0?exp(-d*view_dir.w):saturate((fog.y-d)/max(fog.y-fog.x,1e-3));
 if(remaster.x>0) return remastered_fog(rgb,w,additive,f);
 return additive?rgb*f:lerp(fog_color.rgb,rgb,f);
}
Texture2D image:register(t0);SamplerState image_sampler:register(s0);
Texture2DArray terrain_tiles:register(t1);Texture2DArray terrain_details:register(t2);
cbuffer TerrainDetails:register(b1) {uint4 tile_details[64];};
Texture2DArray terrain_windows:register(t3);Texture2D terrain_edge:register(t4);

// Same integer hash as renderer_shared::hash2d so grass follows the meadow boundaries.
float land_hash(float2 q) {
    uint2 a = uint2(q);
    uint h = (a.x * 374761393u) ^ (a.y * 668265263u);
    uint k = (h ^ (h >> 13u)) * 1274126177u;
    return float((k ^ (k >> 16u)) & 65535u) / 65535.0;
}
float land_field(float2 p) {
    float2 i = floor(p);
    float2 f = smoothstep(0.0, 1.0, frac(p));
    return lerp(lerp(land_hash(i), land_hash(i + float2(1,0)), f.x),
                lerp(land_hash(i + float2(0,1)), land_hash(i + float2(1,1)), f.x), f.y);
}
float4 ground_sample(float2 uv, int slot, float2 dx, float2 dy) {
    return terrain_details.SampleGrad(ground_sampler,float3(uv,slot),dx,dy);
}
float3 ground_marks(Out v, float3 dx, float3 dy, float3 colour, float detail, float4 stain, float4 rock, float3 stone,
                    float3 tip) {
    // A near cell (bit 13) with a scar carries its scar layer (bits 3-12) and base tile (bits 16-23). The scar
    // against its untouched base tile leaves only the marks (burns, craters), never the legacy tile art.
    // Faces above cell level darken by an interpolated weight of damage in adjacent cells instead.
    uint scar = (v.tile >> 3) & 0x3ffu;
    if (scar >= 256u) {
        float2 cell_uv = 0.0078125 + frac(v.w.xz * 0.1) * 0.984375; // Texels 0.5..63.5, as near tiles.
        float2 gx = dx.xz * 0.0984375, gy = dy.xz * 0.0984375;
        float3 marked = terrain_tiles.SampleGrad(image_sampler, float3(cell_uv, scar), gx, gy).rgb;
        float3 clean = terrain_tiles.SampleGrad(image_sampler, float3(cell_uv, (v.tile >> 16) & 0xffu), gx, gy).rgb;
        colour *= clamp(marked / max(clean, 0.03), 0.0, 1.2);
    } else if ((v.tile & 0x2000u) == 0u) {
        float damage = smoothstep(0.08, 0.72, 1.0 - v.c.a + (stain.r - 0.5) * 0.30);
        colour *= 1.0 - damage * detail * 0.55;
    }
    float radius = length(v.uv);
    float court = (1.0 - smoothstep(13.0, 19.0, radius + 3.7 * (stain.r - 0.5))) * detail;
    if (court > 0.0) {
        float spoke = abs(sin(atan2(v.uv.y, v.uv.x + 0.0001) * 8.0));
        float ring = min(abs(radius - 7.8), abs(radius - 12.3));
        float joint = (1.0 - smoothstep(0.03, 0.09, spoke)) * smoothstep(6.7, 7.8, radius);
        float rim = 1.0 - smoothstep(0.06, 0.24, ring);
        float diamond = abs(radius - 10.1) + spoke * 1.7;
        float filigree = 1.0 - smoothstep(0.07, 0.23, abs(diamond - 1.18));
        float jewel = 1.0 - smoothstep(0.19, 0.68, diamond);
        float3 inlay = lerp(stone, float3(0.19, 0.29, 0.33), 0.65) * (0.52 + rock.r - joint * 0.33);
        float3 brass = float3(0.57, 0.39, 0.16) * (rim + 0.83 * filigree);
        colour = lerp(colour, inlay + brass + tip * jewel * 0.86, court);
    }
    return colour;
}
float3 ground_material(Out v, float3 dx, float3 dy, float3 light) {
    float3 w = v.w;
    float3 n = normalize(v.n);
    float style = bump.x;
    float dist = distance(eye.xyz, w);
    float detail = 1.0 - smoothstep(65.0, 245.0, dist);
    // The field and a second, finer band break up the contours of each slope.
    float field = land_field(w.xz / 47.0);
    float patchiness = land_field(w.xz / 13.0);
    float region = field * 0.62 + patchiness * 0.38;
    float2 warp = float2(field, patchiness) - 0.5;
    float2 p = w.xz + warp * 2.4;
    float slope = 1.0 - abs(n.y);
    float cliff = smoothstep(0.07, 0.39, slope);
    float elevation = smoothstep(-30.0, 100.0, w.y - remaster.z);
    float4 stain = ground_sample(p / 47.3, 20, dx.xz / 47.3, dy.xz / 47.3);
    if (style == 4.0) {
        // Stratos. Cross two softly warped scales of powder so no single
        // direction forms long bands when viewed across a hillside.
        float bend = land_field(w.xz / 5.2);
        float2 q = p + float2(1.7 * bend, 2.4 * patchiness);
        float2 crosswind = float2(dot(q, float2(0.8, 0.6)), dot(q, float2(-0.6, 0.8))) + float2(4096.0, 4096.0);
        float bank = land_field(crosswind / float2(7.5, 5.4));
        float ripple = land_field((q + float2(bank, bend)) / float2(1.65, 2.1));
        float dust = land_field(crosswind / 0.38) - 0.5;
        float ice = smoothstep(0.14, 0.48, slope + 0.18 * (region - 0.5) + 0.09 * (bank - 0.5));
        float3 powder = lerp(float3(0.81, 0.89, 0.99), float3(0.99, 0.985, 0.99), region);
        float3 base = lerp(powder, float3(0.46, 0.69, 0.84), ice);
        // Fade individual crystals before the pixel footprint exceeds their size.
        float footprint = max(length(dx.xz), length(dy.xz));
        float fine = 1.0 - smoothstep(0.025, 0.13, footprint);
        float crystal = land_field(w.xz * 16.0);
        float frost = fine * ((crystal - 0.5) * 0.105 + 0.34 * smoothstep(0.94, 1.0, crystal));
        float soft = (bank - 0.5) * 0.068 + (ripple - 0.5) * 0.049;
        float relief = (soft + dust * 0.052 * (1.0 - smoothstep(0.10, 0.38, footprint))) * detail + frost;
        float4 slab = ground_sample(p / 22.0, 18, dx.xz / 22.0, dy.xz / 22.0);
        float3 snow = base + float3(1.0, 0.86, 0.65) * relief;
        float pocket = region + 0.38 * (land_field(w.xz / 2.8) - 0.5);
        float shelter = smoothstep(0.94,0.99,n.y) * smoothstep(20.0,30.0,length(v.uv)) * smoothstep(0.7,1.0,v.c.a);
        if (grass.z > 0.0) snow *= 1.0 - 0.32 * grass.z * smoothstep(grass.x,grass.y,pocket) * shelter * detail;
        float3 marked = ground_marks(v, dx, dy, snow, detail, stain, slab, float3(0.44, 0.49, 0.66), float3(0.99, 0.98, 1.0));
        float deposit = (1.0 - ice) * (0.32 + 0.48 * (1.0 - bank));
        return remastered_ground(marked, light, w, n, 0.85, float2(deposit, relief * 0.38), 0.0);
    }
    float variation = clamp(region + 0.67 * (stain.r - 0.5), 0.0, 1.0);
    // Each world has its own substrate, top layer, highlights and exposed rock.
    float3 soil = float3(0.44, 0.29, 0.15);
    float3 top = float3(0.24, 0.37, 0.17);
    float3 tip = float3(0.56, 0.64, 0.28);
    float3 stone = float3(0.39, 0.39, 0.36);
    float cover = variation + 0.09 - slope * 0.72;
    float scale = 7.0;
    float seams = 0.0;
    if (style == 1.0) {
        soil = float3(0.62, 0.34, 0.17);
        top = float3(0.74, 0.51, 0.27);
        tip = float3(0.96, 0.81, 0.51);
        stone = float3(0.60, 0.37, 0.26);
        cover = variation - 0.02;
        scale = 12.0;
    } else if (style == 2.0) {
        soil = float3(0.42, 0.27, 0.23);
        top = float3(0.28, 0.24, 0.27);
        tip = float3(0.59, 0.51, 0.51);
        stone = float3(0.29, 0.25, 0.28);
        seams = smoothstep(0.41, 0.69, 1.0 - variation + 0.08 * (1.0 - elevation));
    } else if (style == 3.0) {
        soil = float3(0.37, 0.15, 0.18);
        top = float3(0.56, 0.28, 0.19);
        tip = float3(0.84, 0.65, 0.39);
        stone = float3(0.38, 0.29, 0.32);
        seams = smoothstep(0.22, 0.63, patchiness);
        scale = 9.0;
    } else if (style == 5.0) {
        soil = float3(0.33, 0.45, 0.64);
        top = float3(0.55, 0.58, 0.83);
        tip = float3(0.93, 0.91, 1.0);
        stone = float3(0.51, 0.52, 0.74);
        seams = 0.46;
        scale = 18.0;
    }
    float4 moss = ground_sample(p / scale, 16, dx.xz / scale, dy.xz / scale);
    float4 earth = ground_sample((p + warp) / 5.3, 17, dx.xz / 5.3, dy.xz / 5.3);
    float4 vein = ground_sample(p / 16.0, 19, dx.xz / 16.0, dy.xz / 16.0);
    float4 rock = ground_sample(p / 22.0, 18, dx.xz / 22.0, dy.xz / 22.0);
    if (cliff > 0.0) {
        // Offset the vertical projections independently so long cliffs have no regular rows.
        float2 shear = float2(sin(w.y * 0.057 + field * 4.0), cos(w.y * 0.043 + patchiness * 2.0));
        float2 offset = 6.0 * warp + 3.4 * shear;
        float4 side = ground_sample((w.zy + offset) / 27.1, 18, dx.zy / 27.1, dy.zy / 27.1);
        float4 front = ground_sample((w.xy - offset.yx) / 31.7, 18, dx.xy / 31.7, dy.xy / 31.7);
        rock = lerp(rock, lerp(front, side, n.x*n.x / max(0.001, dot(n.xz,n.xz))), cliff);
    }
    // Height blends leave earth in the low spaces between stones and cushions of moss.
    float growth = smoothstep(0.31, 0.63, cover + (moss.r - earth.r) * 0.89);
    float4 low = lerp(earth, moss, growth);
    float exposure = smoothstep(0.35, 0.71, cliff + 0.24 * elevation + 0.17 * (1.0 - region) + (rock.r - low.r) * 0.91);
    float4 surface = lerp(lerp(low, vein, seams), rock, exposure);
    float4 leaf = ground_sample((p + warp) / 5.8, 21, dx.xz / 5.8, dy.xz / 5.8);
    float leaf_cover = growth * detail * (1.0 - exposure) * (1.0 - step(1.5, style));
    float sparkle = (leaf.r - 0.48) * leaf_cover;
    float fleck = smoothstep(0.23, 0.93, variation + 1.1 * (moss.r - 0.5) + sparkle);
    float3 canopy = lerp(top, tip, fleck);
    float3 ground_tone = soil * (0.74 + earth.r * 0.42 + stain.r * 0.15);
    float strata = sin(w.y * 0.52 + rock.r * 2.4 + field * 8.0 + patchiness * 3.0);
    float3 mineral = stone * (0.97 + (rock.r - 0.5) * (0.25 + 0.37 * detail) + 0.18 * field + strata * 0.07 * detail);
    float3 colour = lerp(lerp(ground_tone, canopy, growth), mineral, exposure);
    colour *= 0.87 + field * 0.17 + patchiness * 0.10 + (stain.r - 0.5) * 0.39 + sparkle * 0.83;
    // Soft contact shade under groups of tufts. Reconstruct the placement field without
    // a shadow draw or a coverage texture. Keep the stone courts and scars clear.
    if (grass.z > 0.0) {
        float local = region + 0.38 * (land_field(w.xz / 2.8) - 0.5);
        float density = grass.z * smoothstep(grass.x,grass.y,local);
        density *= smoothstep(0.69,0.94,n.y) * smoothstep(0.7,1.0,v.c.a) * smoothstep(20.0,30.0,length(v.uv));
        colour *= 1.0 - 0.17 * density * detail;
        if (style == 0.0) {
            // Temper coloured baked light on meadows, retaining the fountain glow.
            float luma = dot(light,float3(0.299,0.587,0.114));
            light = lerp(light,luma.xxx,0.26 * growth * (1.0 - exposure));
            colour = lerp(colour,float3(0.37,0.50,0.21),0.28 * density * (1.0 - exposure));
        }
    }
    colour = ground_marks(v, dx, dy, colour, detail, stain, rock, stone, tip);
    float softness = 1.0 - 0.63 * (1.0 - cliff) * step(3.5, style);
    // Two scales of broken soil crust. The fine band disappears first as the pixel footprint grows.
    float4 crust = ground_sample((p + 1.8 * warp) / 8.6, 20, dx.xz / 8.6, dy.xz / 8.6);
    float4 grit = ground_sample((p.yx - warp) / 3.9, 20, dx.zx / 3.9, dy.zx / 3.9);
    float fine = 1.0 - smoothstep(25.0, 105.0, dist);
    float texture_gain = (1.0 - 0.52 * cliff) * (1.0 - 0.46 * seams);
    float grain = ((crust.r - 0.5) * 0.69 + (grit.r - 0.5) * fine * 0.76) * texture_gain;
    float2 slope_noise = (crust.gb - 0.5) * 0.52 + (grit.bg - 0.5) * fine * 0.38;
    float2 grad = (surface.gb - 0.5 + slope_noise * texture_gain) * (2.6 * bump.y * detail);
    float3 normal = normalize(n + float3(grad.x, 0.0, grad.y));
    float relief = dot(normal - n, sun_direction.xyz) * 0.85;
    float3 albedo = colour * (0.91 + detail * softness * clamp((surface.r - 0.51) * 0.67 + grain + relief, -0.46, 0.56));
    float deposit = smoothstep(0.54, 0.94, n.y) *
                    (0.32 * field + 0.51 * patchiness + 0.35 * (0.5 - surface.r) + 0.08);
    // A fountain's warmth keeps its stone court partly clear, so the rings stay readable.
    deposit *= 1.0 - 0.68 * (1.0 - smoothstep(11.0, 20.0, length(v.uv)));
    float powder_detail = detail * (0.21 * grain + 0.13 * (moss.r - 0.5) + 0.12 * relief);
    float3 result = remastered_ground(albedo, light, w, normal, surface.a, float2(deposit, powder_detail), smoothstep(0.955, 0.992, n.y));
    float fissure = (1.0 - smoothstep(0.22, 0.36, vein.r)) * seams * (1.0 - exposure) * detail;
    if (style == 2.0) {
        result += float3(1.35, 0.36, 0.045) * fissure;
    } else if (style == 3.0) {
        result *= 1.0 - float3(0.24, 0.65, 0.56) * fissure;
    } else if (style == 5.0) {
        result += float3(0.26, 0.46, 0.63) * fissure;
    }
    return result;
}
// Remastered soft particles (options.z): a copy of the scene depth (reversed Z, near .1, far 30000).
Texture2D scene_depth:register(t5);
float scene_view_z(float d){return 3000/(0.1+d*29999.9);}
// A 4x4 ordered dither threshold in (0, 1).
float bayer4(uint2 q){const uint m[16]={0,8,2,10,12,4,14,6,3,11,1,9,15,7,13,5};return (m[q.y*4+q.x]+0.5)/16;}
float4 ps_main(Out v):SV_TARGET {
 if(remaster.y>0) return float4(remastered_sky(v.w),1);
 if(material.y!=0) {
   uint flags=material.x;
   float4 tex=(flags&0x10000)!=0 && options.x>0.5?image.Sample(image_sampler,v.uv):float4(1,1,1,1);
   if(options.y>0.5)tex.rgb=dot(tex.rgb,float3(0.299,0.587,0.114)).xxx;
   float3 rgb=v.c.rgb;float alpha=v.c.a;
   // WIDGET's BSP, anchor lighting, range and byte alpha are prepared together before submission.
   if((flags&0x10000)!=0) {
     float3 diffuse=(flags&4)!=0?v.c.aaa:v.c.rgb;
     rgb=(flags&1)!=0?tex.rgb*diffuse:(flags&2)!=0?tex.rgb+diffuse:tex.rgb;
     alpha=(flags&8)!=0?tex.a*alpha:tex.a;
   }
   alpha*=options.w;
   if(air.y>3.5) { // Remastered molten column (ParticleBatch::Look::lava): the texture's brightness as heat,
     // hottest where the column faces the eye, with bands rising through it; past 1 it feeds the bloom.
     float3 to_eye=eye.xyz-v.w;float across=length(to_eye.xz);float3 n=normalize(v.n);
     float facing=lerp(1,abs(dot(n.xz,to_eye.xz/max(across,1e-3))),saturate(1.5*across/max(length(to_eye),1e-3)));
     float heat=saturate((dot(tex.rgb,float3(0.299,0.587,0.114))-0.3)/0.65);
     heat+=LAVA_FLOW*sin(v.w.y*0.07-wind.x*3.1+2.3*n.x)*sin(v.w.y*0.043-wind.x*1.7+1.9*n.z+1.3);
     heat=saturate(heat*(1-LAVA_RIM+LAVA_RIM*facing));
     float3 ramp=heat<0.4?lerp(float3(0.30,0.03,0.01),float3(1.0,0.32,0.04),heat/0.4)
       :heat<0.75?lerp(float3(1.0,0.32,0.04),float3(1.0,0.72,0.2),(heat-0.4)/0.35)
       :lerp(float3(1.0,0.72,0.2),float3(1.0,0.95,0.78),(heat-0.75)/0.25);
     // Only the hottest core goes past 1: brighter orange would be bleached towards pink by the tone map.
     rgb=ramp*(0.55+0.45*heat)*lerp(1,LAVA_BRIGHTNESS,heat*heat*heat);
   } else if(air.y>0) { // Ash, rain, hail and snow take the scene's light, a lightning flash and nearby glows.
     float3 luma=float3(0.299,0.587,0.114);
     float day=dot(ambient.rgb+sun_light(),luma);
     rgb=rgb*min((flags&0x10000)!=0?0.72+0.42*day:0.42+0.62*day,1.5)+v.points*0.55;
     if(air.y>2.5)rgb=tex.rgb*v.c.rgb*EMBER_GLOW;
     else if(air.y>1.5)rgb=float3(0.95,0.92,0.87)*v.c.r*min(0.36+0.55*day,1.15)+v.points*0.45; // Grey flakes.
     else alpha=saturate(alpha*(1+0.9*dot(v.points,luma)+0.6*weather.w));
   }
   // Remastered plants switching detail level: the near (opaque) pass dissolves each model by its alpha.
   if(material.w==1 && is_foliage(v.tile) && alpha<0.999){
     uint2 q=uint2(v.p.xy)&3;
     clip(alpha-bayer4(q));
   }
   if((flags&0x20000000)==0)clip(alpha-1.0/255.0);
   if(options.z>0) {
     float fade=saturate((scene_view_z(scene_depth.Load(int3(v.p.xy,0)).r)-scene_view_z(v.p.z))/SOFT_PARTICLE_RANGE);
     alpha*=fade;
     if((flags&0x7f00)==0x400)rgb*=fade; // Darkening blends by colour, not alpha.
   }
   if((flags&1)!=0 && material.z==0 && material.w==0)
     rgb=remaster.x>0 && sun_color.w>0?remastered_light(v.n,v.point_only,v.w,rgb):rgb*v.points;
   if(is_foliage(v.tile))rgb=foliage(rgb,v.w,v.n,v.tile,v.detail,v.uv.y);
   return float4(fogged(rgb,v.w,(flags&0x7f00)==0x2000),alpha);
 }
 bool tiled=options.y>0.5 && v.tile!=0xffffffff;
 float3 dx=ddx(v.w),dy=ddy(v.w);
 if(tiled && bump.w==2) {
   // Glows (spells, souls) keep half of what would pass white, so a fierce one still pools on lit ground.
   float3 light=v.c.rgb+v.points;
   float3 colour=ground_material(v,dx,dy,min(saturate(light)+0.5*max(light-1,0),1.6));
   return float4(fogged(colour,v.w,false),1);
 }
 uint layer=7;
 // Land view faces of quads above cell level sample their texture window; cell faces draw as near tiles.
 if(tiled && (v.tile&0x80000000)!=0) layer=v.tile&7;
 float4 base=!tiled?(options.x>0.5?image.Sample(image_sampler,v.uv):float4(0.55,0.62,0.53,1))
   :layer==7?terrain_tiles.Sample(image_sampler,float3(v.uv,v.tile&0xffff))
   :layer==6?terrain_edge.Sample(image_sampler,v.uv)
   :terrain_windows.Sample(image_sampler,float3((v.w.xz-windows[layer].xy)*windows[layer].z,layer));
 float light=tiled?1.0:0.4+0.6*saturate(dot(normalize(v.n),normalize(float3(0.3,1,-0.5))));
 float3 diffuse=tiled?saturate(v.c.rgb+v.points):v.c.rgb*light;
 float3 rgb=fogged(remaster.x>0?remastered_ground(base.rgb,diffuse,v.w,float3(0,1,0),0.7,float2(0,0),0):base.rgb*diffuse,v.w,false);
 if(tiled && layer==7 && options.w>0) {
   // Detail pass sub_1603AE60, unfogged with src ZERO / dest INVSRCCOLOR, scaled by the diffuse of a point
   // light at the eye. Material 0x16110608 (bump): (1 - DOTPRODUCT3(normal map, texture factor)) x diffuse;
   // 0x16110604: DT intensity x diffuse. The cell's base tile picks the DT.
   uint t=v.tile>>16;uint slot=tile_details[t>>2][t&3]&255u;
   float4 dt=terrain_details.Sample(image_sampler,float3(v.uv,slot));
   // Missing DT slots (all zero; packed normals always have blue >= 131) leave the frame unchanged.
   float k=dt.b==0?0:bump.w>0?1-saturate(4*dot(dt.rgb-0.5,bump.rgb-0.5)):dt.a;
   rgb*=1-k*v.detail;
 }
 return float4(rgb,base.a);
}
// Remastered sun shadow pass: depth seen from the sun; textured materials cut their alpha shapes (foliage).
struct ShadowOut {float4 p:SV_POSITION;float2 uv:TEXCOORD;float a:COLOR;float reveal:TEXCOORD1;};
ShadowOut vs_shadow(In v) {ShadowOut o;o.p=mul(mul(float4(v.p,1),world),shadow_matrix);o.uv=v.uv;o.a=v.c.a;o.reveal=reveal_alpha(v.p.y);return o;}
// Remastered instanced flora (widgets.hpp FloraInstance): the model-space vertex placed, turned and sized
// per plant, its albedo lit by the plant's anchor colour, and the foliage layer built as foliage_layer does.
struct Inst {float4 place:PLACE;float2 turn:TURN;float4 c:TINT;uint hash:HASH;};
In flora_vertex(In v,Inst i){In o=v;float3 m=v.p;float3 n=v.n;float s=i.place.w;
 o.p=float3((m.x*i.turn.x+m.y*i.turn.y)*s+i.place.x,m.z*s+i.place.y,i.place.z+(m.y*i.turn.x-m.x*i.turn.y)*s);
 o.n=float3(n.x*i.turn.x+n.y*i.turn.y,n.z,n.y*i.turn.x-n.x*i.turn.y);
 o.c=float4(v.c.rgb*i.c.rgb,i.c.a);
 uint h=v.tile!=0?0:(uint)clamp(m.z*s*16,0,4095);
 o.tile=0x40000000u|(v.tile!=0?0x20000000u:0u)|(h<<8)|(i.hash&0xff);return o;}
Out vs_flora(In v,Inst i){return scene_vertex(flora_vertex(v,i),i.place.xyz);}
ShadowOut vs_shadow_flora(In v,Inst i){return vs_shadow(flora_vertex(v,i));}
void ps_shadow(ShadowOut v) {
 clip(v.reveal-0.5); // A building under construction casts only the part that has risen.
 if(options.x>0.5 && (material.x&0x10000)!=0) {
   float a=image.Sample(image_sampler,v.uv).a;if((material.x&8)!=0)a*=v.a;clip(a-0.5);
 }
})";
struct Constants {
    XMFLOAT4X4 view_projection;
    XMFLOAT4X4 world;
    XMFLOAT4 options;
    XMUINT4 material{};
    XMFLOAT4 eye{}, fog{}, fog_color{}, ambient{}, sun_direction{}, sun_color{}, view_dir{};
    XMFLOAT4 bump{};         // Bump detail texture factor (RGB), w set when the bump path draws.
    XMFLOAT4 detail_light{}; // Detail light position (renderer space).
    XMFLOAT4 windows[6]{};   // Origin (world X/Z), 1 / extent; [0].w enables them, [5].w is the map size.
    XMFLOAT4 model_reveal{}; // Class min/max height, construction reveal, sticky material override.
    XMUINT4 point_options{};
    XMFLOAT4 remaster{}; // Remastered Look: enabled, sky layer, mist floor height and falloff.
    XMFLOAT4 weather{};  // Remastered weather: ground wetness, settled snow, storm, lightning flash.
    XMFLOAT4X4 shadow_matrix{}; // Remastered sun shadows: world to shadow map.
    XMFLOAT4 shadow{};          // Enabled, sampling spread, depth bias, model strength.
    XMFLOAT4 wind{};            // Remastered plant wind: time (s), strength, direction X/Z.
    XMFLOAT4 grass{};           // Terrain: start, full, density, 0. Grass draw: camera X/Z, reach, 1.
    XMFLOAT4 contact{};         // Wizard X, height, Z and inverse radius squared (zero disables).
    XMFLOAT4 air{};             // Remastered weather in the air: snowfall now (weather.y is what has
                                //  settled), the weather batch drawn (ParticleBatch::Weather), ash, embers.
};
using renderer_shared::detail_range;
// Port diagnostics: GPU timestamps per frame, each attributed to the section named at the mark before it.
struct GpuTimer {
    enum Section : int { other, shadow, land, models, foliage, effects, post, count };
    static constexpr unsigned depth = 5, capacity = 512;
    struct Frame {
        ComPtr<ID3D11Query> disjoint;
        std::vector<ComPtr<ID3D11Query>> stamps = std::vector<ComPtr<ID3D11Query>>(capacity);
        std::vector<int> sections = std::vector<int>(capacity);
        unsigned used{};
        bool open{}, pending{};
    };
    std::array<Frame, depth> frames;
    unsigned index{};
    ID3D11Device* device{};
    ID3D11DeviceContext* context{};
    std::array<double, count> sums{};
    double total{};
    unsigned resolved{};
    void collect(Frame& frame) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
        if (context->GetData(frame.disjoint.Get(), &disjoint, sizeof disjoint, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
            return;
        frame.pending = false;
        if (disjoint.Disjoint || !disjoint.Frequency || frame.used < 2)
            return;
        std::vector<UINT64> times(frame.used);
        for (unsigned i = 0; i < frame.used; ++i)
            if (context->GetData(frame.stamps[i].Get(), &times[i], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
                return;
        const double scale = 1000.0 / static_cast<double>(disjoint.Frequency);
        for (unsigned i = 0; i + 1 < frame.used; ++i)
            if (frame.sections[i] >= 0 && times[i + 1] >= times[i])
                sums[frame.sections[i]] += static_cast<double>(times[i + 1] - times[i]) * scale;
        if (times[frame.used - 1] >= times[0])
            total += static_cast<double>(times[frame.used - 1] - times[0]) * scale;
        ++resolved;
    }
    void begin(ID3D11Device* d, ID3D11DeviceContext* c) {
        device = d;
        context = c;
        for (auto& frame : frames)
            if (frame.pending)
                collect(frame);
        auto& frame = frames[index];
        frame.pending = false; // Still unresolved after a full ring: dropped.
        if (!frame.disjoint) {
            D3D11_QUERY_DESC desc{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            if (FAILED(device->CreateQuery(&desc, &frame.disjoint)))
                return;
        }
        context->Begin(frame.disjoint.Get());
        frame.used = 0;
        frame.open = true;
        mark(other);
    }
    void mark(int section) {
        if (!context)
            return;
        auto& frame = frames[index];
        if (!frame.open || frame.used >= capacity)
            return;
        auto& stamp = frame.stamps[frame.used];
        if (!stamp) {
            D3D11_QUERY_DESC desc{D3D11_QUERY_TIMESTAMP, 0};
            if (FAILED(device->CreateQuery(&desc, &stamp)))
                return;
        }
        context->End(stamp.Get());
        frame.sections[frame.used++] = section;
    }
    void end() {
        auto& frame = frames[index];
        if (!frame.open)
            return;
        mark(-1);
        context->End(frame.disjoint.Get());
        frame.open = false;
        frame.pending = true;
        index = (index + 1) % depth;
    }
};
// Adds the time of its scope to `sum` (milliseconds).
struct CpuTimer {
    double& sum;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~CpuTimer() { sum += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); }
};
XMFLOAT4 d3dcolor(std::uint32_t color) {
    return {static_cast<float>(color >> 16 & 255) / 255, static_cast<float>(color >> 8 & 255) / 255,
            static_cast<float>(color & 255) / 255, 1};
}
} // namespace
struct Renderer::Impl : renderer_shared::TerrainView {
    RenderDetail detail;
    bool widgets{true};
    int terrain_detail{2}; // 0 off, 1 detail textures, 2 bump detail maps.
    std::optional<Terrain> widget_terrain;
    std::vector<PointLight> widget_lights;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain1> swap;
    UINT swap_flags{}; // ALLOW_TEARING where supported, so that VSync off never waits for a refresh.
    ComPtr<ID3D11RenderTargetView> target;
    ComPtr<ID3D11DepthStencilView> depth;
    ComPtr<ID3D11ShaderResourceView> depth_view; // Readable depth for later remaster passes.
    // The depth buffer and the copy that remastered soft particles read while depth stays bound.
    ComPtr<ID3D11Texture2D> depth_texture, depth_copy;
    ComPtr<ID3D11ShaderResourceView> depth_copy_view;
    // Remastered look (post_process.hpp): the half-float scene target, its bloom chain and the passes.
    bool remastered{}, scene_drawn{}, scene_environment{};
    WeatherLook weather;
    XMFLOAT4 contact{};
    ComPtr<ID3D11RenderTargetView> hdr_target;
    ComPtr<ID3D11ShaderResourceView> hdr_view;
    struct BloomLevel {
        ComPtr<ID3D11RenderTargetView> target;
        ComPtr<ID3D11ShaderResourceView> view;
        unsigned width{}, height{};
    };
    std::vector<BloomLevel> bloom;
    ComPtr<ID3D11VertexShader> post_vs;
    ComPtr<ID3D11PixelShader> post_down, post_up, post_ao, post_composite;
    ComPtr<ID3D11RenderTargetView> ao_target;
    ComPtr<ID3D11ShaderResourceView> ao_view;
    float view_tan[2]{1, 1}; // The last draw's horizontal and vertical half-angle tangents.
    ComPtr<ID3D11Buffer> post_constants;
    ComPtr<ID3D11SamplerState> post_sampler;
    ComPtr<ID3D11BlendState> post_add;
    ID3D11RenderTargetView* scene_target() const { return remastered ? hdr_target.Get() : target.Get(); }
    void post_process();
    // The camera an effect pass expands its quads for.
    struct EffectView {
        Camera camera;
        XMFLOAT3 r, u, f;
        float near_plane;
        bool wireframe;
    };
    void draw_effects(std::span<const ParticleBatch> list, const EffectView& view, Constants& c, bool allow_soft);
    // The last draw's unit HUDs and its constants, drawn by end() once the post passes are done.
    std::optional<std::pair<EffectView, Constants>> pending_huds;
    void draw_pending_huds();
    void use_ui_sampler(ImDrawData& data);
    // Remastered title screen (draw_backdrop): its shaders, a growing vertex buffer and a white texel.
    ComPtr<ID3D11VertexShader> backdrop_vs;
    ComPtr<ID3D11PixelShader> backdrop_ps;
    ComPtr<ID3D11InputLayout> backdrop_layout;
    ComPtr<ID3D11Buffer> backdrop_vertices, backdrop_constants;
    ComPtr<ID3D11ShaderResourceView> backdrop_white, cloud_noise;
    std::size_t backdrop_capacity{};
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11InputLayout> layout;
    // Remastered instanced flora: vertex stream 0 is the model, stream 1 the FloraInstance records.
    ComPtr<ID3D11VertexShader> flora_vs, flora_shadow_vs;
    ComPtr<ID3D11InputLayout> flora_layout;
    ComPtr<ID3D11Buffer> vertices, indices, constants;
    ComPtr<ID3D11SamplerState> sampler, model_sampler;
    std::array<ComPtr<ID3D11SamplerState>, 3> clamp_samplers, wrap_samplers;
    // Remastered Look: the interface sampler. ImGui's own reads only the top mip (MaxLOD 0), which aliases
    // replacement art drawn several times smaller than its size; this one filters through the mip chain.
    ComPtr<ID3D11SamplerState> ui_sampler;
    ComPtr<ID3D11ShaderResourceView> image, terrain_tiles, terrain_details;
    ComPtr<ID3D11Texture2D> terrain_tile_array; // terrain_tiles' texture, layers 256 + the scar pool.
    UINT terrain_tile_capacity{};
    void upload_terrain_tiles(const TerrainMaterials& materials, const Terrain& terrain, bool full);
    ComPtr<ID3D11Buffer> tile_details;
    ComPtr<ID3D11Texture2D> window_texture;
    ComPtr<ID3D11ShaderResourceView> terrain_windows, terrain_edge;
    ComPtr<ID3D11Buffer> lod_vertices;
    std::size_t lod_capacity{};
    ComPtr<ID3D11RasterizerState> solid, wire, model_solid, model_wire;
    // Remastered sun shadows: the map, its comparison sampler, the pass's states and shaders, and the casters
    // recorded during the last scene draw. They are drawn from the sun at the start of the next scene draw,
    // so the shadows trail moving casters by one frame.
    ComPtr<ID3D11DepthStencilView> shadow_target;
    ComPtr<ID3D11ShaderResourceView> shadow_view;
    ComPtr<ID3D11SamplerState> shadow_sampler;
    ComPtr<ID3D11RasterizerState> shadow_raster;
    ComPtr<ID3D11DepthStencilState> shadow_depth;
    ComPtr<ID3D11VertexShader> shadow_vs;
    ComPtr<ID3D11PixelShader> shadow_ps;
    struct ShadowCaster {
        ComPtr<ID3D11Buffer> vertices, indices; // No indices: a plain Draw.
        UINT first{}, count{};
        XMFLOAT4X4 world{};
        ComPtr<ID3D11ShaderResourceView> texture;
        std::uint32_t flags{};
        XMFLOAT4 reveal{0, 0, 1, 0}; // model_reveal: a rising building's shadow grows with it.
        // Instanced flora: the instance stream and range, and the model's base vertex.
        ComPtr<ID3D11Buffer> instances;
        UINT instance_first{}, instance_count{};
        INT base_vertex{};
    };
    std::vector<ShadowCaster> casters;
    bool shadow_recording{};
    // Frame timing (Renderer::timings).
    GpuTimer gpu_timer;
    double cpu_draw{}, cpu_widgets{}, cpu_grass{}, cpu_end{};
    double stat_widget_vertices{}, stat_widget_triangles{}, stat_grass_vertices{}, stat_grass_triangles{}, caster_count{};
    unsigned timed_frames{};
    // Remastered static grass (TerrainView::grass_chunk): chunks built once near the camera, kept while in reach.
    struct GrassChunk {
        ComPtr<ID3D11Buffer> vertices, indices;
        UINT index_count{}, far_count{};
        DXGI_FORMAT format{DXGI_FORMAT_R32_UINT};
        std::array<unsigned, 17> rank_indices{}, far_ranks{}; // TerrainView::grass_chunk.
        float low{}, high{};                     // Height range of its vertices, for frustum culling.
    };
    std::unordered_map<std::int64_t, GrassChunk> grass_chunks;
    ComPtr<ID3D11Texture2D> lift_texture; // TerrainView::grass_lift, for the grass vertex shader (t8).
    ComPtr<ID3D11ShaderResourceView> lift_view;
    unsigned grass_chunk_generation{~0u};
    std::vector<Vertex> grass_vertex_data;
    std::vector<std::uint32_t> grass_index_data;
    TerrainView::FarGrass distant_grass;
    std::vector<std::uint16_t> compact_indices;
    ComPtr<ID3D11BlendState> alpha_blend, additive_blend, darken_blend;
    ComPtr<ID3D11DepthStencilState> depth_write, depth_read, depth_off;
    struct Material {
        std::uint32_t flags{};
        unsigned first{}, count{};
        ComPtr<ID3D11ShaderResourceView> texture;
        std::uint32_t surface{1};
    };
    std::vector<Material> materials;
    struct SceneBatch {
        ComPtr<ID3D11Buffer> vertices, indices;
        ComPtr<ID3D11ShaderResourceView> texture_override;
        bool grayscale{};
        std::vector<Material> materials;
        std::vector<XMFLOAT4X4> worlds;
        std::vector<bool> visible;
        std::vector<float> reveal;
        std::vector<float> opacity;
        std::vector<bool> reveal_blend;
        float reveal_min{}, reveal_max{};
        bool screen_oriented{}; // Rotation replaced by the camera's at draw time.
        bool soul{};            // Drawn after the other scene models (see the scene loop).
        std::uint32_t exposure{}; // Remastered weather on the model (material.y bits): 4 still, 8 moving, 0 none.
        std::uint8_t look_mode{}; // 0 = always, 1 = classic look only, 2 = remastered look only.
        std::size_t vertex_count{};
        std::size_t index_capacity{};
        std::vector<std::uint32_t> dynamic_indices;
        bool dynamic_mesh{};
        float widget_range{};
        std::uint32_t widget_fade_flags{};
        std::shared_ptr<const WidgetField> widget_field;
        std::vector<WidgetField::Sample> plant_samples;
        // Remastered instanced flora: the field's models (uploaded on first use) and the instance stream.
        ComPtr<ID3D11Buffer> flora_vertices, flora_indices, flora_instances;
        std::vector<FloraMesh::Range> flora_models;
        std::size_t flora_instance_capacity{};
        // MRMINSTANCE automatic detail (MRM models only): MODEL::SetDetailLevel 0x1601ae10 radius, the
        // model-space box, and per placement the UpdateLod 0x1601cf30 state with its own face list.
        struct Lod {
            unsigned vertices{};
            int pending{};
            ComPtr<ID3D11Buffer> indices;
            std::vector<Material> materials;
        };
        std::shared_ptr<const MrmGeometry> mrm;
        float detail_radius{};
        XMFLOAT3 box_min{}, box_max{};
        std::vector<Lod> lods;
        // Remastered replacements (no MRM data): drawn only where their box can show or cast a shadow.
        bool bounded{};
        void bound(std::span<const Vertex> vertices) {
            box_min = {FLT_MAX, FLT_MAX, FLT_MAX};
            box_max = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
            for (const auto& v : vertices) {
                box_min = {std::min(box_min.x, v.position.x), std::min(box_min.y, v.position.y),
                           std::min(box_min.z, v.position.z)};
                box_max = {std::max(box_max.x, v.position.x), std::max(box_max.y, v.position.y),
                           std::max(box_max.z, v.position.z)};
            }
            bounded = !vertices.empty();
        }
    };
    SceneBatch make_batch(const SceneModel& model, const ModelAsset& asset, bool skinned = false);
    std::size_t add_twin(const SceneModel& model, std::size_t original);
    static XMFLOAT4X4 placed_world(const Placement& placement);
    std::vector<SceneBatch> scene;
    std::vector<SceneBatch> decorations; // Drawing-only props outside the map's scene (FestiveDecor).
    std::vector<ParticleBatch> particles;
    std::vector<ParticleBatch> unit_huds;
    ComPtr<ID3D11Buffer> particle_vertices, particle_indices;
    std::size_t particle_capacity{};
    struct PointSource {
        XMFLOAT4 position_range, color, land_position_range, land_color;
    };
    std::vector<PointSource> point_sources;
    ComPtr<ID3D11Buffer> point_buffer;
    ComPtr<ID3D11ShaderResourceView> point_view;
    std::size_t point_capacity{};
    std::vector<std::size_t> scene_batch; // Batch index of each scene model (SIZE_MAX when not drawn).
    std::vector<std::size_t> scene_twin;  // Its Remastered Look replacement's batch (SIZE_MAX when none).
    std::optional<SceneBatch> sky;
    std::size_t sky_vertex_count{};
    std::vector<unsigned> sky_slots; // ENVI slot of each sky material ("sky0".."sky4").
    std::optional<Environment> environment;
    static std::vector<Material> prepare_model(ID3D11Device* device, ID3D11DeviceContext* context,
                                               const ModelAsset& model, Mesh& grouped);
    std::vector<Mesh::Material> model_signatures;
    std::vector<std::uint32_t> model_indices, model_triangle_materials;
    unsigned vertex_count{};
    unsigned width{}, height{}, index_count{};
    std::string ini_file;
    void resize(unsigned w, unsigned h) {
        if (!w || !h || (width == w && height == h))
            return;
        context->OMSetRenderTargets(0, nullptr, nullptr);
        target.Reset();
        depth.Reset();
        depth_view.Reset();
        depth_texture.Reset();
        depth_copy.Reset();
        depth_copy_view.Reset();
        hdr_target.Reset();
        hdr_view.Reset();
        ao_target.Reset();
        ao_view.Reset();
        bloom.clear();
        hr(swap->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, swap_flags), "ResizeBuffers");
        ComPtr<ID3D11Texture2D> back;
        hr(swap->GetBuffer(0, IID_PPV_ARGS(&back)), "GetBuffer");
        hr(device->CreateRenderTargetView(back.Get(), nullptr, &target), "CreateRenderTargetView");
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        // Reversed-Z float depth: the 24-bit buffer with near 0.1 left nearby faces of statues and buildings
        // fighting at a distance; 1 at the near plane, 0 at the far plane keeps precision nearly uniform.
        desc.Format = DXGI_FORMAT_R32_TYPELESS;
        desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> tex;
        hr(device->CreateTexture2D(&desc, nullptr, &tex), "CreateDepthTexture");
        D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
        dsv.Format = DXGI_FORMAT_D32_FLOAT;
        dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        hr(device->CreateDepthStencilView(tex.Get(), &dsv, &depth), "CreateDepthStencilView");
        D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_FLOAT;
        srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;
        hr(device->CreateShaderResourceView(tex.Get(), &srv, &depth_view), "CreateDepthView");
        depth_texture = tex;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        hr(device->CreateTexture2D(&desc, nullptr, &depth_copy), "CreateDepthCopy");
        hr(device->CreateShaderResourceView(depth_copy.Get(), &srv, &depth_copy_view), "CreateDepthCopyView");
        const auto color_target = [&](unsigned cw, unsigned ch, ComPtr<ID3D11RenderTargetView>& rtv,
                                      ComPtr<ID3D11ShaderResourceView>& view) {
            D3D11_TEXTURE2D_DESC color{};
            color.Width = cw;
            color.Height = ch;
            color.MipLevels = color.ArraySize = 1;
            color.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            color.SampleDesc.Count = 1;
            color.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            ComPtr<ID3D11Texture2D> texture;
            hr(device->CreateTexture2D(&color, nullptr, &texture), "CreatePostTarget");
            hr(device->CreateRenderTargetView(texture.Get(), nullptr, &rtv), "CreatePostTargetView");
            hr(device->CreateShaderResourceView(texture.Get(), nullptr, &view), "CreatePostView");
        };
        color_target(w, h, hdr_target, hdr_view);
        color_target(w, h, ao_target, ao_view);
        bloom.resize(post::bloom_levels(w, h));
        for (unsigned i = 0; i < bloom.size(); ++i) {
            bloom[i].width = post::level_size(w, i);
            bloom[i].height = post::level_size(h, i);
            color_target(bloom[i].width, bloom[i].height, bloom[i].target, bloom[i].view);
        }
        width = w;
        height = h;
    }
};
Renderer::Renderer(HWND window) : impl_(std::make_unique<Impl>()) {
    auto& p = *impl_;
    p.grass_follows_land = true;
    D3D_FEATURE_LEVEL level{};
    D3D_FEATURE_LEVEL requested[] = {D3D_FEATURE_LEVEL_11_0};
    auto result =
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                          requested, 1, D3D11_SDK_VERSION, &p.device, &level, &p.context);
    if (FAILED(result))
        result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   requested, 1, D3D11_SDK_VERSION, &p.device, &level, &p.context);
    hr(result, "D3D11CreateDevice");
    ComPtr<IDXGIDevice> dxgi;
    hr(p.device.As(&dxgi), "IDXGIDevice");
    ComPtr<IDXGIAdapter> adapter;
    hr(dxgi->GetAdapter(&adapter), "GetAdapter");
    ComPtr<IDXGIFactory2> factory;
    hr(adapter->GetParent(IID_PPV_ARGS(&factory)), "GetFactory");
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    // Three buffers: with two, a frame that misses a refresh has no free buffer until the next one, which
    // locked 144 Hz displays to 72 FPS even with VSync off.
    desc.BufferCount = 3;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    BOOL tearing = FALSE;
    if (ComPtr<IDXGIFactory5> factory5; SUCCEEDED(factory.As(&factory5)) &&
        SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof tearing)) && tearing)
        p.swap_flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    desc.Flags = p.swap_flags;
    hr(factory->CreateSwapChainForHwnd(p.device.Get(), window, &desc, nullptr, nullptr, &p.swap),
       "CreateSwapChain");
    factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);
    ComPtr<ID3DBlob> vs, ps, errors;
    auto compile = [&](const char* entry, const char* profile, ComPtr<ID3DBlob>& blob) {
        static const auto source = tuning::shader_constants(false) + shader; // remaster_tuning.hpp values.
        auto h = D3DCompile(source.data(), source.size(), "scene.hlsl", nullptr, nullptr, entry, profile,
                            D3DCOMPILE_ENABLE_STRICTNESS, 0, &blob, &errors);
        if (FAILED(h) && errors)
            throw Error(std::string(static_cast<char*>(errors->GetBufferPointer()), errors->GetBufferSize()));
        hr(h, "CompileShader");
    };
    compile("vs_main", "vs_5_0", vs);
    compile("ps_main", "ps_5_0", ps);
    hr(p.device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &p.vs),
       "CreateVertexShader");
    hr(p.device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &p.ps),
       "CreatePixelShader");
    {
        ComPtr<ID3DBlob> shadow_vs, shadow_ps;
        compile("vs_shadow", "vs_5_0", shadow_vs);
        compile("ps_shadow", "ps_5_0", shadow_ps);
        hr(p.device->CreateVertexShader(shadow_vs->GetBufferPointer(), shadow_vs->GetBufferSize(), nullptr,
                                        &p.shadow_vs),
           "CreateShadowVertexShader");
        hr(p.device->CreatePixelShader(shadow_ps->GetBufferPointer(), shadow_ps->GetBufferSize(), nullptr,
                                       &p.shadow_ps),
           "CreateShadowPixelShader");
        const auto size = static_cast<UINT>(tuning::shadow_map_size);
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = desc.Height = size;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R32_TYPELESS;
        desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> texture;
        hr(p.device->CreateTexture2D(&desc, nullptr, &texture), "CreateShadowMap");
        D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
        dsv.Format = DXGI_FORMAT_D32_FLOAT;
        dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        hr(p.device->CreateDepthStencilView(texture.Get(), &dsv, &p.shadow_target), "CreateShadowTarget");
        D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_FLOAT;
        srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;
        hr(p.device->CreateShaderResourceView(texture.Get(), &srv, &p.shadow_view), "CreateShadowView");
        D3D11_SAMPLER_DESC compare{};
        compare.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
        compare.AddressU = compare.AddressV = compare.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
        compare.BorderColor[0] = compare.BorderColor[1] = compare.BorderColor[2] = compare.BorderColor[3] = 1;
        compare.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
        compare.MaxLOD = D3D11_FLOAT32_MAX;
        hr(p.device->CreateSamplerState(&compare, &p.shadow_sampler), "CreateShadowSampler");
        D3D11_RASTERIZER_DESC raster{};
        raster.FillMode = D3D11_FILL_SOLID;
        raster.CullMode = D3D11_CULL_NONE;
        raster.DepthClipEnable = TRUE;
        raster.SlopeScaledDepthBias = 1.5f;
        hr(p.device->CreateRasterizerState(&raster, &p.shadow_raster), "CreateShadowRaster");
        D3D11_DEPTH_STENCIL_DESC depth{};
        depth.DepthEnable = TRUE;
        depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
        hr(p.device->CreateDepthStencilState(&depth, &p.shadow_depth), "CreateShadowDepth");
    }
    {
        auto compile_post = [&](const char* entry, const char* profile) {
            ComPtr<ID3DBlob> blob;
            static const auto source = tuning::shader_constants(false) + post::hlsl;
            auto h = D3DCompile(source.data(), source.size(), "post.hlsl", nullptr, nullptr, entry, profile,
                                D3DCOMPILE_ENABLE_STRICTNESS, 0, &blob, &errors);
            if (FAILED(h) && errors)
                throw Error(std::string(static_cast<char*>(errors->GetBufferPointer()), errors->GetBufferSize()));
            hr(h, "CompilePostShader");
            return blob;
        };
        const auto post_vs = compile_post("vs_post", "vs_5_0");
        hr(p.device->CreateVertexShader(post_vs->GetBufferPointer(), post_vs->GetBufferSize(), nullptr, &p.post_vs),
           "CreatePostVertexShader");
        for (auto [entry, shader] : {std::pair{"ps_down", p.post_down.GetAddressOf()}, std::pair{"ps_up", p.post_up.GetAddressOf()}, std::pair{"ps_ao", p.post_ao.GetAddressOf()},
                                     std::pair{"ps_composite", p.post_composite.GetAddressOf()}}) {
            const auto blob = compile_post(entry, "ps_5_0");
            hr(p.device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, shader),
               "CreatePostPixelShader");
        }
        D3D11_BUFFER_DESC pc{};
        pc.ByteWidth = sizeof(post::Constants);
        pc.Usage = D3D11_USAGE_DEFAULT;
        pc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        hr(p.device->CreateBuffer(&pc, nullptr, &p.post_constants), "CreatePostConstants");
        D3D11_SAMPLER_DESC ps_desc{};
        ps_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        ps_desc.AddressU = ps_desc.AddressV = ps_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        ps_desc.MaxLOD = D3D11_FLOAT32_MAX;
        hr(p.device->CreateSamplerState(&ps_desc, &p.post_sampler), "CreatePostSampler");
        D3D11_BLEND_DESC add{};
        add.RenderTarget[0].BlendEnable = TRUE;
        add.RenderTarget[0].SrcBlend = add.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        add.RenderTarget[0].DestBlend = add.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
        add.RenderTarget[0].BlendOp = add.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        add.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        hr(p.device->CreateBlendState(&add, &p.post_add), "CreatePostAdd");
    }
    const D3D11_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"LAYER", 0, DXGI_FORMAT_R32_UINT, 0, 36, D3D11_INPUT_PER_VERTEX_DATA, 0}};
    static_assert(sizeof(Vertex) == 40);
    hr(p.device->CreateInputLayout(elements, 5, vs->GetBufferPointer(), vs->GetBufferSize(), &p.layout),
       "CreateInputLayout");
    {
        // Remastered title screen (modern addition): view-space or screen-space triangles. The clip depth
        // z - .05 against w = z clips at the near plane and interpolates the texture with perspective.
        static constexpr char backdrop_hlsl[] = R"(
cbuffer Backdrop:register(b0){float4 view;};
Texture2D image:register(t0);SamplerState wrap:register(s0);
struct BV{float4 p:SV_POSITION;float2 uv:TEXCOORD;float4 c:COLOR;float3 g:GAIN;float3 h:HAZE;};
BV vs_backdrop(float3 p:POSITION,float3 n:NORMAL,float2 uv:TEXCOORD,float4 c:COLOR,uint l:LAYER){BV o;
 if(view.x>0)o.p=float4(p.x/view.x,p.y/view.y,p.z-0.05,p.z);
 else o.p=float4(p.x*view.z-1,1-p.y*view.w,0,1);
 o.uv=uv;o.c=c;o.g=n;o.h=float3(l&255,(l>>8)&255,(l>>16)&255)/255;return o;}
float4 ps_backdrop(BV v):SV_TARGET{float4 t=image.Sample(wrap,v.uv)*v.c;return float4(t.rgb*v.g+v.h,t.a);}
)";
        const auto compile_backdrop = [&](const char* entry, const char* profile) {
            ComPtr<ID3DBlob> blob;
            auto h = D3DCompile(backdrop_hlsl, sizeof(backdrop_hlsl) - 1, "backdrop.hlsl", nullptr, nullptr, entry,
                                profile, D3DCOMPILE_ENABLE_STRICTNESS, 0, &blob, &errors);
            if (FAILED(h) && errors)
                throw Error(std::string(static_cast<char*>(errors->GetBufferPointer()), errors->GetBufferSize()));
            hr(h, "CompileBackdropShader");
            return blob;
        };
        const auto bvs = compile_backdrop("vs_backdrop", "vs_5_0"), bps = compile_backdrop("ps_backdrop", "ps_5_0");
        hr(p.device->CreateVertexShader(bvs->GetBufferPointer(), bvs->GetBufferSize(), nullptr, &p.backdrop_vs),
           "CreateBackdropVertexShader");
        hr(p.device->CreatePixelShader(bps->GetBufferPointer(), bps->GetBufferSize(), nullptr, &p.backdrop_ps),
           "CreateBackdropPixelShader");
        hr(p.device->CreateInputLayout(elements, 5, bvs->GetBufferPointer(), bvs->GetBufferSize(),
                                       &p.backdrop_layout),
           "CreateBackdropLayout");
        D3D11_BUFFER_DESC bc{};
        bc.ByteWidth = 16;
        bc.Usage = D3D11_USAGE_DEFAULT;
        bc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        hr(p.device->CreateBuffer(&bc, nullptr, &p.backdrop_constants), "CreateBackdropConstants");
    }
    {
        ComPtr<ID3DBlob> flora_vs, flora_shadow_vs;
        compile("vs_flora", "vs_5_0", flora_vs);
        compile("vs_shadow_flora", "vs_5_0", flora_shadow_vs);
        hr(p.device->CreateVertexShader(flora_vs->GetBufferPointer(), flora_vs->GetBufferSize(), nullptr, &p.flora_vs),
           "CreateFloraVertexShader");
        hr(p.device->CreateVertexShader(flora_shadow_vs->GetBufferPointer(), flora_shadow_vs->GetBufferSize(), nullptr,
                                        &p.flora_shadow_vs),
           "CreateFloraShadowVertexShader");
        const D3D11_INPUT_ELEMENT_DESC flora_elements[] = {
            elements[0], elements[1], elements[2], elements[3], elements[4],
            {"PLACE", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1},
            {"TURN", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1},
            {"TINT", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 24, D3D11_INPUT_PER_INSTANCE_DATA, 1},
            {"HASH", 0, DXGI_FORMAT_R32_UINT, 1, 28, D3D11_INPUT_PER_INSTANCE_DATA, 1}};
        hr(p.device->CreateInputLayout(flora_elements, 9, flora_vs->GetBufferPointer(), flora_vs->GetBufferSize(),
                                       &p.flora_layout),
           "CreateFloraInputLayout");
    }
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(Constants);
    cb.Usage = D3D11_USAGE_DEFAULT;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    hr(p.device->CreateBuffer(&cb, nullptr, &p.constants), "CreateConstants");
    D3D11_SAMPLER_DESC sd{};
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    constexpr std::array<D3D11_FILTER, 3> filters{D3D11_FILTER_MIN_MAG_MIP_POINT,
        D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT, D3D11_FILTER_MIN_MAG_MIP_LINEAR};
    for (unsigned i = 0; i < filters.size(); ++i) {
        sd.Filter = filters[i];
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        hr(p.device->CreateSamplerState(&sd, &p.clamp_samplers[i]), "CreateSampler");
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        hr(p.device->CreateSamplerState(&sd, &p.wrap_samplers[i]), "CreateModelSampler");
    }
    p.sampler = p.clamp_samplers[1];
    p.model_sampler = p.wrap_samplers[1];
    sd.Filter = D3D11_FILTER_ANISOTROPIC;
    sd.MaxAnisotropy = 8;
    sd.MipLODBias = -.5f; // the generated mips are box-filtered and soft; lean half a level sharper
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    hr(p.device->CreateSamplerState(&sd, &p.ui_sampler), "CreateUiSampler");
    D3D11_RASTERIZER_DESC rs{};
    rs.FillMode = D3D11_FILL_SOLID;
    rs.CullMode = D3D11_CULL_NONE;
    rs.DepthClipEnable = true;
    hr(p.device->CreateRasterizerState(&rs, &p.solid), "CreateRasterizer");
    rs.FillMode = D3D11_FILL_WIREFRAME;
    hr(p.device->CreateRasterizerState(&rs, &p.wire), "CreateWireframe");
    rs.CullMode = D3D11_CULL_BACK;
    hr(p.device->CreateRasterizerState(&rs, &p.model_wire), "CreateModelWireframe");
    rs.FillMode = D3D11_FILL_SOLID;
    hr(p.device->CreateRasterizerState(&rs, &p.model_solid), "CreateModelSolid");
    D3D11_BLEND_DESC blend{};
    auto& target = blend.RenderTarget[0];
    target.BlendEnable = TRUE;
    target.SrcBlend = D3D11_BLEND_SRC_ALPHA;
    target.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    target.BlendOp = target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    target.SrcBlendAlpha = D3D11_BLEND_ONE;
    target.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    hr(p.device->CreateBlendState(&blend, &p.alpha_blend), "CreateAlphaBlend");
    target.DestBlend = target.DestBlendAlpha = D3D11_BLEND_ONE;
    hr(p.device->CreateBlendState(&blend, &p.additive_blend), "CreateAdditiveBlend");
    target.SrcBlend = target.SrcBlendAlpha = D3D11_BLEND_ZERO;
    target.DestBlend = D3D11_BLEND_INV_SRC_COLOR;
    target.DestBlendAlpha = D3D11_BLEND_ONE;
    hr(p.device->CreateBlendState(&blend, &p.darken_blend), "CreateDarkenBlend");
    D3D11_DEPTH_STENCIL_DESC ds{};
    ds.DepthEnable = TRUE;
    ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    ds.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
    hr(p.device->CreateDepthStencilState(&ds, &p.depth_write), "CreateDepthWrite");
    ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    hr(p.device->CreateDepthStencilState(&ds, &p.depth_read), "CreateDepthRead");
    ds.DepthEnable = FALSE;
    hr(p.device->CreateDepthStencilState(&ds, &p.depth_off), "CreateDepthOff");
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    p.ini_file = utf8(application_data() / "inspector.ini");
    ImGui::GetIO().IniFilename = p.ini_file.c_str();
    ImGui::StyleColorsDark();
    if (!ImGui_ImplWin32_Init(window) || !ImGui_ImplDX11_Init(p.device.Get(), p.context.Get()))
        throw Error("ImGui initialization failed");
    log("Direct3D 11 renderer initialized; original game DLLs are not used");
}
Renderer::~Renderer() {
    if (ImGui::GetCurrentContext()) {
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
    }
}
void Renderer::set_mesh(const Mesh& mesh) {
    auto& p = *impl_;
    p.lod.reset();
    p.vertices.Reset();
    p.indices.Reset();
    p.index_count = 0;
    p.materials.clear();
    p.model_signatures.clear();
    p.model_indices.clear();
    p.model_triangle_materials.clear();
    p.vertex_count = 0;
    if (mesh.vertices.empty() || mesh.indices.empty())
        return;
    if (mesh.vertices.size() > UINT_MAX / sizeof(Vertex) ||
        mesh.indices.size() > UINT_MAX / sizeof(std::uint32_t))
        throw Error("Mesh exceeds GPU buffer limit");
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = static_cast<UINT>(mesh.vertices.size() * sizeof(Vertex));
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA data{mesh.vertices.data()};
    hr(p.device->CreateBuffer(&desc, &data, &p.vertices), "UploadVertices");
    p.vertex_count = static_cast<unsigned>(mesh.vertices.size());
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.CPUAccessFlags = 0;
    desc.ByteWidth = static_cast<UINT>(mesh.indices.size() * sizeof(std::uint32_t));
    desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    data.pSysMem = mesh.indices.data();
    hr(p.device->CreateBuffer(&desc, &data, &p.indices), "UploadIndices");
    p.index_count = static_cast<unsigned>(mesh.indices.size());
}
// Groups triangles by material in first-encounter order and uploads each material texture.
std::vector<Renderer::Impl::Material> Renderer::Impl::prepare_model(ID3D11Device* device,
                                                                    ID3D11DeviceContext* context,
                                                                    const ModelAsset& model, Mesh& grouped) {
    const auto ranges = renderer_shared::group_model(model, grouped);
    std::vector<Renderer::Impl::Material> materials;
    for (std::size_t i = 0; i < ranges.size(); ++i) {
        Renderer::Impl::Material material;
        material.flags = ranges[i].flags;
        material.surface = ranges[i].surface;
        material.first = ranges[i].first;
        material.count = ranges[i].count;
        if (model.textures[i]) {
            const auto& texture = *model.textures[i];
            const auto& image = texture.image;
            if (!image.width || !image.height ||
                image.rgba.size() != static_cast<std::size_t>(image.width) * image.height)
                throw Error("Invalid model texture");
            const bool mipmaps = (texture.header.flags & 0x18) == 0;
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = image.width;
            desc.Height = image.height;
            desc.ArraySize = 1;
            desc.MipLevels = mipmaps ? 0 : 1;
            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (mipmaps ? D3D11_BIND_RENDER_TARGET : 0);
            desc.MiscFlags = mipmaps ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0;
            ComPtr<ID3D11Texture2D> gpu;
            hr(device->CreateTexture2D(&desc, nullptr, &gpu), "CreateModelTexture");
            context->UpdateSubresource(gpu.Get(), 0, nullptr, image.rgba.data(), image.width * 4, 0);
            hr(device->CreateShaderResourceView(gpu.Get(), nullptr, &material.texture),
               "CreateModelTextureView");
            if (mipmaps)
                context->GenerateMips(material.texture.Get());
        }
        materials.push_back(std::move(material));
    }
    if (grouped.indices.size() != model.mesh.indices.size())
        throw Error("Invalid triangle material index");
    return materials;
}
void Renderer::set_model(const ModelAsset& model) {
    Mesh grouped;
    auto materials = Impl::prepare_model(impl_->device.Get(), impl_->context.Get(), model, grouped);
    set_mesh(grouped);
    impl_->materials = std::move(materials);
    impl_->model_signatures = model.mesh.materials;
    impl_->model_indices = model.mesh.indices;
    impl_->model_triangle_materials = model.mesh.triangle_materials;
}
void Renderer::update_model_mesh(const Mesh& mesh) {
    auto& p = *impl_;
    if (mesh.materials != p.model_signatures || !p.vertices || mesh.vertices.empty() ||
        mesh.vertices.size() > UINT_MAX / sizeof(Vertex) || mesh.indices.size() % 3 ||
        mesh.triangle_materials.size() != mesh.indices.size() / 3)
        throw Error("Model pose does not match uploaded model");
    if (mesh.vertices.size() != p.vertex_count) {
        // Skeletal detail changes the generated vertex count; keep textures and materials.
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = static_cast<UINT>(mesh.vertices.size() * sizeof(Vertex));
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        ComPtr<ID3D11Buffer> buffer;
        hr(p.device->CreateBuffer(&desc, nullptr, &buffer), "ResizeModelVertices");
        p.vertices = std::move(buffer);
        p.vertex_count = static_cast<unsigned>(mesh.vertices.size());
        p.model_indices.clear();
    }
    if (mesh.indices != p.model_indices || mesh.triangle_materials != p.model_triangle_materials) {
        std::vector<std::uint32_t> indices;
        std::vector<std::pair<unsigned, unsigned>> ranges;
        indices.reserve(mesh.indices.size());
        for (std::size_t material = 0; material < p.materials.size(); ++material) {
            const auto first = static_cast<unsigned>(indices.size());
            for (std::size_t face = 0; face < mesh.triangle_materials.size(); ++face)
                if (mesh.triangle_materials[face] == material) {
                    for (unsigned corner = 0; corner < 3; ++corner) {
                        auto index = mesh.indices[face * 3 + corner];
                        if (index >= p.vertex_count)
                            throw Error("Model pose index outside vertices");
                        indices.push_back(index);
                    }
                }
            ranges.emplace_back(first, static_cast<unsigned>(indices.size()) - first);
        }
        if (indices.size() != mesh.indices.size() || indices.size() > UINT_MAX / sizeof(std::uint32_t))
            throw Error("Invalid model pose topology");
        ComPtr<ID3D11Buffer> buffer;
        if (!indices.empty()) {
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = static_cast<UINT>(indices.size() * sizeof(std::uint32_t));
            desc.Usage = D3D11_USAGE_IMMUTABLE;
            desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
            D3D11_SUBRESOURCE_DATA data{indices.data()};
            hr(p.device->CreateBuffer(&desc, &data, &buffer), "UploadModelDetail");
        }
        p.indices = std::move(buffer);
        p.index_count = static_cast<unsigned>(indices.size());
        for (std::size_t i = 0; i < ranges.size(); ++i) {
            p.materials[i].first = ranges[i].first;
            p.materials[i].count = ranges[i].second;
        }
        p.model_indices = mesh.indices;
        p.model_triangle_materials = mesh.triangle_materials;
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr(p.context->Map(p.vertices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "MapModelPose");
    std::memcpy(mapped.pData, mesh.vertices.data(), mesh.vertices.size() * sizeof(Vertex));
    p.context->Unmap(p.vertices.Get(), 0);
}
void Renderer::set_image(const Image& image) {
    auto view = upload_ui_image(image);
    impl_->image = static_cast<ID3D11ShaderResourceView*>(view.get());
}
std::shared_ptr<void> Renderer::upload_ui_image(const Image& image, bool mipmaps) {
    if (!image.width || !image.height ||
        image.rgba.size() != static_cast<std::size_t>(image.width) * image.height)
        throw Error("Invalid image");
    auto& p = *impl_;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = image.width;
    d.Height = image.height;
    d.MipLevels = mipmaps ? 0 : 1; // 0: the full chain, filled by GenerateMips.
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = mipmaps ? D3D11_USAGE_DEFAULT : D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (mipmaps ? D3D11_BIND_RENDER_TARGET : 0);
    d.MiscFlags = mipmaps ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0;
    D3D11_SUBRESOURCE_DATA data{image.rgba.data(), image.width * 4, 0};
    ComPtr<ID3D11Texture2D> texture;
    hr(p.device->CreateTexture2D(&d, mipmaps ? nullptr : &data, &texture), "UploadImage");
    ComPtr<ID3D11ShaderResourceView> view;
    hr(p.device->CreateShaderResourceView(texture.Get(), nullptr, &view), "CreateImageView");
    if (mipmaps) {
        p.context->UpdateSubresource(texture.Get(), 0, nullptr, image.rgba.data(), image.width * 4, 0);
        p.context->GenerateMips(view.Get());
    }
    return {view.Detach(), [](void* resource) { static_cast<ID3D11ShaderResourceView*>(resource)->Release(); }};
}
void Renderer::draw_backdrop(const BackdropDraw& draw) {
    auto& p = *impl_;
    if (!p.width || !p.height)
        return;
    auto* target = p.scene_target();
    if (draw.clear) {
        const float colour[] = {draw.clear_colour[0], draw.clear_colour[1], draw.clear_colour[2], 1};
        p.context->ClearRenderTargetView(target, colour);
    }
    p.scene_drawn = true; // The post passes run without a world: neutral grade, no fog.
    p.scene_environment = false;
    if (!draw.mesh || draw.mesh->indices.empty())
        return;
    if (!p.backdrop_white) {
        Image white{1, 1, {0xffffffffu}};
        auto view = upload_ui_image(white);
        p.backdrop_white = static_cast<ID3D11ShaderResourceView*>(view.get());
    }
    const auto count = draw.mesh->indices.size();
    if (count > p.backdrop_capacity) {
        p.backdrop_capacity = std::max<std::size_t>(count + count / 2, 4096);
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = static_cast<UINT>(p.backdrop_capacity * sizeof(Vertex));
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        p.backdrop_vertices.Reset();
        hr(p.device->CreateBuffer(&desc, nullptr, &p.backdrop_vertices), "CreateBackdropVertices");
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr(p.context->Map(p.backdrop_vertices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "MapBackdrop");
    auto* out = static_cast<Vertex*>(mapped.pData);
    for (const auto index : draw.mesh->indices)
        *out++ = draw.mesh->vertices[index];
    p.context->Unmap(p.backdrop_vertices.Get(), 0);
    const float view[4]{draw.tan_width, draw.tan_height, 2.0f / static_cast<float>(p.width),
                        2.0f / static_cast<float>(p.height)};
    p.context->UpdateSubresource(p.backdrop_constants.Get(), 0, nullptr, view, 0, 0);
    p.context->OMSetRenderTargets(1, &target, nullptr);
    D3D11_VIEWPORT vp{0, 0, static_cast<float>(p.width), static_cast<float>(p.height), 0, 1};
    p.context->RSSetViewports(1, &vp);
    const UINT stride = sizeof(Vertex), offset = 0;
    auto* buffer = p.backdrop_vertices.Get();
    p.context->IASetVertexBuffers(0, 1, &buffer, &stride, &offset);
    p.context->IASetInputLayout(p.backdrop_layout.Get());
    p.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    p.context->VSSetShader(p.backdrop_vs.Get(), nullptr, 0);
    p.context->PSSetShader(p.backdrop_ps.Get(), nullptr, 0);
    auto* constants = p.backdrop_constants.Get();
    p.context->VSSetConstantBuffers(0, 1, &constants);
    auto* texture = draw.texture ? static_cast<ID3D11ShaderResourceView*>(draw.texture) : p.backdrop_white.Get();
    p.context->PSSetShaderResources(0, 1, &texture);
    auto* sampler = (draw.clamp ? p.clamp_samplers[2] : p.wrap_samplers[2]).Get();
    p.context->PSSetSamplers(0, 1, &sampler);
    p.context->RSSetState(p.solid.Get());
    p.context->OMSetDepthStencilState(p.depth_off.Get(), 0);
    p.context->OMSetBlendState(draw.additive ? p.additive_blend.Get() : p.alpha_blend.Get(), nullptr, 0xffffffff);
    p.context->Draw(static_cast<UINT>(count), 0);
    auto* depth = p.depth.Get();
    p.context->OMSetRenderTargets(1, &target, depth);
}
void Renderer::clear_image() {
    impl_->image.Reset();
}
void Renderer::ui_additive(ImDrawList& list) {
    list.AddCallback([](const ImDrawList*, const ImDrawCmd* command) {
        auto& p = *static_cast<Impl*>(command->UserCallbackData);
        p.context->OMSetBlendState(p.additive_blend.Get(), nullptr, 0xffffffff);
    }, impl_.get());
}
void Renderer::Impl::upload_terrain_tiles(const TerrainMaterials& materials, const Terrain& terrain, bool full) {
    const auto layers = 256 + materials.scars.size();
    if (layers > D3D11_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION)
        throw Error("Too many scarred terrain tiles");
    const auto changed = update_tiles(materials, terrain, full);
    const auto source_of = [&](std::size_t tile) -> const TerrainTile* {
        if (tile >= layers)
            return nullptr;
        return tile < 256 ? (materials.tiles[tile] ? &*materials.tiles[tile] : nullptr) : &materials.scars[tile - 256];
    };
    std::array<std::vector<std::uint32_t>, 7> defaults;
    for (unsigned level = 0; level < 7; ++level)
        defaults[level].resize((64u >> level) * (64u >> level), 0xff000000u);
    const auto pixels = [&](const TerrainTile* source, unsigned level) -> const std::uint32_t* {
        const auto width = 64u >> level;
        if (!source)
            return defaults[level].data();
        const auto& image = source->mipmaps[level];
        if (image.width != width || image.height != width || image.rgba.size() != width * width)
            throw Error("Invalid terrain mip dimensions");
        return image.rgba.data();
    };
    if (!full && terrain_tile_array && layers <= terrain_tile_capacity) {
        // Scars redraw a few layers at a time; re-sending the whole array stalls the frame.
        for (const auto tile : changed)
            for (unsigned level = 0; level < 7; ++level)
                context->UpdateSubresource(terrain_tile_array.Get(),
                                           D3D11CalcSubresource(level, static_cast<UINT>(tile), 7), nullptr,
                                           pixels(source_of(tile), level), (64u >> level) * 4, 0);
        return;
    }
    // Room for the whole scar pool ('mscr', at most 256), so later scars fit without a new array.
    const auto capacity = static_cast<UINT>(std::min<std::size_t>(
        std::max<std::size_t>(layers, 256 + materials.scar_limit), D3D11_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION));
    std::vector<D3D11_SUBRESOURCE_DATA> data;
    data.reserve(capacity * 7);
    for (std::size_t tile = 0; tile < capacity; ++tile)
        for (unsigned level = 0; level < 7; ++level)
            data.push_back({pixels(source_of(tile), level), (64u >> level) * 4, 0});
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = 64;
    desc.MipLevels = 7;
    desc.ArraySize = capacity;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> texture;
    hr(device->CreateTexture2D(&desc, data.data(), &texture), "UploadTerrainTiles");
    ComPtr<ID3D11ShaderResourceView> view;
    hr(device->CreateShaderResourceView(texture.Get(), nullptr, &view), "CreateTerrainTileView");
    terrain_tile_array = std::move(texture);
    terrain_tile_capacity = capacity;
    terrain_tiles = std::move(view);
}
void Renderer::update_terrain_tiles(const TerrainMaterials& materials, const Terrain& terrain) {
    impl_->upload_terrain_tiles(materials, terrain, false);
}
void Renderer::set_terrain_materials(const TerrainMaterials& materials) {
    impl_->upload_terrain_tiles(materials, {}, true);
    auto& p = *impl_;
    D3D11_TEXTURE2D_DESC desc{};
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    // DT00..DT15 with box-filtered mips: alpha holds the intensity (missing slots 0, which leaves the frame
    // unchanged) and RGB the bump normal map. MipMapsFadeOut's per-mip fade (SetMipMapFade with mask 8 from
    // LAND::UpdateDetailTextureFade) only lowers alpha toward 0 by 25/256 a level, which neither the detail
    // blend nor its >= 16 alpha test can see on these alpha-less textures, so it is not applied.
    const auto levels = renderer_shared::detail_mips(materials);
    std::vector<D3D11_SUBRESOURCE_DATA> detail_data;
    for (std::size_t i = 0; i < levels.size(); ++i)
        detail_data.push_back({levels[i].data(), (256u >> (i % 9)) * 4, 0});
    desc.Width = desc.Height = 256;
    desc.MipLevels = 9;
    desc.ArraySize = static_cast<UINT>(levels.size() / 9);
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    ComPtr<ID3D11Texture2D> details;
    hr(p.device->CreateTexture2D(&desc, detail_data.data(), &details), "UploadTerrainDetails");
    ComPtr<ID3D11ShaderResourceView> detail_view;
    hr(p.device->CreateShaderResourceView(details.Get(), nullptr, &detail_view), "CreateTerrainDetailView");
    p.terrain_details = std::move(detail_view);
    const auto slots = renderer_shared::terrain_slots(materials);
    D3D11_BUFFER_DESC buffer{sizeof(slots), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA initial{slots.data(), 0, 0};
    p.tile_details.Reset();
    hr(p.device->CreateBuffer(&buffer, &initial, &p.tile_details), "CreateTileDetails");
}
void Renderer::set_terrain_edge(const ModelAsset::Texture* texture) {
    auto& p = *impl_;
    p.terrain_edge.Reset();
    if (!texture)
        return;
    const auto& image = texture->image;
    if (!image.width || !image.height ||
        image.rgba.size() != static_cast<std::size_t>(image.width) * image.height)
        throw Error("Invalid edge texture");
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = image.width;
    desc.Height = image.height;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    ComPtr<ID3D11Texture2D> gpu;
    hr(p.device->CreateTexture2D(&desc, nullptr, &gpu), "CreateEdgeTexture");
    p.context->UpdateSubresource(gpu.Get(), 0, nullptr, image.rgba.data(), image.width * 4, 0);
    hr(p.device->CreateShaderResourceView(gpu.Get(), nullptr, &p.terrain_edge), "CreateEdgeTextureView");
    p.context->GenerateMips(p.terrain_edge.Get());
}
void Renderer::set_terrain_lod(const Terrain& terrain) {
    auto& p = *impl_;
    for (auto& batch : p.scene)
        batch.plant_samples.clear();
    p.widget_terrain = terrain;
    p.reset(terrain);
    if (!p.lod) return;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = 256;
    desc.MipLevels = 1;
    desc.ArraySize = 6;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    p.window_texture.Reset();
    p.terrain_windows.Reset();
    hr(p.device->CreateTexture2D(&desc, nullptr, &p.window_texture), "CreateTerrainWindows");
    hr(p.device->CreateShaderResourceView(p.window_texture.Get(), nullptr, &p.terrain_windows),
       "CreateTerrainWindowView");

}
void Renderer::update_terrain(const Terrain& terrain) {
    auto& p = *impl_;
    // The tiled mesh only draws without a land view (Renderer::draw); with one, the view is patched in place.
    if (p.lod && p.terrain_tiles && p.widget_terrain && p.refresh(terrain)) {
        for (auto& batch : p.scene)
            batch.plant_samples.clear();
        p.widget_terrain = terrain;
        return;
    }
    set_mesh(terrain.mesh(true));
    set_terrain_lod(terrain);
}
void Renderer::set_scene(const MapScene& scene) {
    clear_scene();
    append_scene(scene);
}
// A placement's world matrix.
XMFLOAT4X4 Renderer::Impl::placed_world(const Placement& placement) {
    // Original Z rotation (x' = cx - sy, y' = sx + cy) expressed in renderer X/Z.
    const float c = std::cos(placement.yaw) * placement.scale, s = std::sin(placement.yaw) * placement.scale,
                k = placement.scale;
    return {c, 0, s, 0, 0, k, 0, 0, -s, 0, c, 0, placement.position.x, placement.position.y, placement.position.z, 1};
}
// One model's draw batch from `asset`: the model's own, or its Remastered Look replacement. A character's
// `skinned` replacement keeps its own triangles; only its vertices are rewritten as it moves.
Renderer::Impl::SceneBatch Renderer::Impl::make_batch(const SceneModel& model, const ModelAsset& asset, bool skinned) {
    SceneBatch batch;
    batch.visible = model.visible;
    if (!batch.visible.empty() && batch.visible.size() != model.placements.size())
        throw Error("Scene placement visibility size mismatch");
    batch.reveal = model.reveal;
    batch.reveal.resize(model.placements.size(), 1);
    batch.reveal_blend.resize(model.placements.size());
    batch.reveal_min = asset.geometry.bounds.minimum.z;
    batch.reveal_max = asset.geometry.bounds.maximum.z;
    Mesh grouped;
    batch.materials = prepare_model(device.Get(), context.Get(), asset, grouped);
    if (model.widget_field) { // Room for the Remastered Look's flora and drawing-only plant copies.
        const auto copies = static_cast<unsigned>(tuning::widget_copies);
        // Flora is instanced (FloraInstance), so only the original model's expanded vertices need room.
        grouped.vertices.resize(std::max(grouped.vertices.size(), model.widget_field->vertex_capacity(copies, false)));
        grouped.indices.resize(std::max(grouped.indices.size(), model.widget_field->index_capacity(copies, false)));
    }
    if (grouped.vertices.size() > UINT_MAX / sizeof(Vertex) ||
        grouped.indices.size() > UINT_MAX / sizeof(std::uint32_t))
        throw Error("Scene model exceeds GPU buffer limit");
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = static_cast<UINT>(grouped.vertices.size() * sizeof(Vertex));
    const bool dynamic =
        model.soul || model.character || model.summon || model.widget_field || model.spell_visual;
    desc.Usage = dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    desc.CPUAccessFlags = dynamic ? D3D11_CPU_ACCESS_WRITE : 0;
    D3D11_SUBRESOURCE_DATA data{grouped.vertices.data()};
    hr(device->CreateBuffer(&desc, &data, &batch.vertices), "UploadSceneVertices");
    batch.vertex_count = grouped.vertices.size();
    batch.dynamic_mesh = !skinned &&
        (model.character.has_value() || model.summon.has_value() || model.spell_visual.has_value());
    batch.index_capacity = skinned ? grouped.indices.size() :
        model.character ? model.character->topology->triangles.size() * 3 :
        model.summon ? model.summon->topology->triangles.size() * 3 : grouped.indices.size();
    if (batch.index_capacity > UINT_MAX / sizeof(std::uint32_t))
        throw Error("Dynamic scene index capacity exceeds GPU buffer limit");
    const bool dynamic_indices =
        !skinned && (model.character || model.summon || model.widget_field || model.spell_visual);
    desc.Usage = dynamic_indices ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_IMMUTABLE;
    desc.CPUAccessFlags = dynamic_indices ? D3D11_CPU_ACCESS_WRITE : 0;
    desc.ByteWidth =
        static_cast<UINT>(std::max(batch.index_capacity, std::size_t{1}) * sizeof(std::uint32_t));
    desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    auto padded_indices = grouped.indices;
    padded_indices.resize(std::max(batch.index_capacity, std::size_t{1}));
    data.pSysMem = padded_indices.data();
    hr(device->CreateBuffer(&desc, &data, &batch.indices), "UploadSceneIndices");
    if (batch.dynamic_mesh)
        batch.dynamic_indices = grouped.indices;
    batch.screen_oriented = model.screen_oriented;
    batch.soul = static_cast<bool>(model.soul);
    if (model.character || model.summon)
        batch.exposure = 8;
    else if (!model.soul && !model.spell_visual && !model.screen_oriented && !model.widget_field)
        batch.exposure = 4;
    batch.look_mode = model.look_mode;
    batch.widget_range = model.widget_range;
    batch.widget_fade_flags = model.widget_fade_flags;
    batch.widget_field = model.widget_field;
    const auto& geometry = asset.geometry;
    if (!geometry.frames.empty() && !model.soul && !model.screen_oriented && model.widget_range == 0 &&
        geometry.minimum_vertices < geometry.frames[0].size()) {
        batch.mrm = std::make_shared<const MrmGeometry>(geometry);
        XMFLOAT3 low{FLT_MAX, FLT_MAX, FLT_MAX}, high{-FLT_MAX, -FLT_MAX, -FLT_MAX};
        for (const auto& v : geometry.frames[0]) {
            low = {std::min(low.x, v.position.x), std::min(low.y, v.position.y),
                   std::min(low.z, v.position.z)};
            high = {std::max(high.x, v.position.x), std::max(high.y, v.position.y),
                    std::max(high.z, v.position.z)};
        }
        batch.box_min = low;
        batch.box_max = high;
        // SetDetailLevel takes the serialized class box at MRMDATA+44, not the posed vertex box.
        const auto& native_box = geometry.bounds;
        batch.detail_radius =
            std::sqrt(std::min(0.4f * std::max({native_box.maximum.x - native_box.minimum.x,
                native_box.maximum.y - native_box.minimum.y, native_box.maximum.z - native_box.minimum.z}), 10.0f));
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
        desc.ByteWidth = static_cast<UINT>(grouped.indices.size() * sizeof(std::uint32_t));
        batch.lods.resize(model.placements.size());
        for (auto& lod : batch.lods) {
            hr(device->CreateBuffer(&desc, nullptr, &lod.indices), "CreateSceneLodIndices");
            lod.materials = batch.materials;
        }
    }
    for (const auto& placement : model.placements)
        batch.worlds.push_back(placed_world(placement));
    batch.opacity.assign(batch.worlds.size(), 1);
    return batch;
}
void Renderer::append_scene(const MapScene& scene) {
    auto& p = *impl_;
    p.set_clearings(scene.clearings);
    if (scene.models.size() < p.scene_batch.size())
        throw Error("Dynamic scene model list shrank without a scene reset");
    const auto first = p.scene_batch.size();
    p.scene_batch.reserve(scene.models.size());
    p.scene_twin.reserve(scene.models.size());
    for (std::size_t m = first; m < scene.models.size(); ++m) {
        const auto& model = scene.models[m];
        if (model.placements.empty() || (model.asset.mesh.indices.empty() && !model.character && !model.summon)) {
            p.scene_batch.push_back(SIZE_MAX);
            p.scene_twin.push_back(SIZE_MAX);
            continue;
        }
        p.scene_batch.push_back(p.scene.size());
        p.scene.push_back(p.make_batch(model, model.asset));
        p.scene_twin.push_back(p.add_twin(model, p.scene_batch.back()));
    }
}
// A replacement model gets its own batch for the Remastered Look; the original draws only in the Classic Look.
// Both share the placements, and every visibility or transform update goes to both. SIZE_MAX without one.
std::size_t Renderer::Impl::add_twin(const SceneModel& model, std::size_t original) {
    const ModelAsset* asset = nullptr;
    if (model.look_mode == 0 && model.character)
        asset = model.character->remastered ? &model.character->remastered->glb.asset : nullptr;
    else if (model.look_mode == 0 && !model.summon && !model.soul && !model.widget_field)
        asset = model.remastered_asset.get();
    if (!asset || (!model.character && asset->mesh.indices.empty()))
        return SIZE_MAX;
    auto twin = make_batch(model, *asset, model.character.has_value());
    twin.bound(asset->mesh.vertices); // A character's is fitted again to each pose.
    twin.look_mode = 2;
    scene[original].look_mode = 1;
    scene.push_back(std::move(twin));
    return scene.size() - 1;
}
void Renderer::reload_replacements(const MapScene& scene) {
    auto& p = *impl_;
    for (std::size_t m = 0; m < p.scene_batch.size() && m < scene.models.size(); ++m) {
        const auto original = p.scene_batch[m];
        if (original == SIZE_MAX)
            continue;
        if (auto& twin = p.scene_twin[m]; twin != SIZE_MAX) {
            p.scene[twin] = {}; // No placements: nothing to draw.
            p.scene[original].look_mode = scene.models[m].look_mode;
            twin = SIZE_MAX;
        }
        const auto twin = p.scene_twin[m] = p.add_twin(scene.models[m], original);
        if (twin == SIZE_MAX)
            continue;
        const auto& from = p.scene[original]; // The placements as the match has changed them.
        auto& to = p.scene[twin];
        to.worlds = from.worlds;
        to.visible = from.visible;
        to.reveal = from.reveal;
        to.opacity = from.opacity;
        to.reveal_blend = from.reveal_blend;
        to.texture_override = from.texture_override;
        to.grayscale = from.grayscale;
    }
}
void Renderer::set_decorations(std::span<const SceneModel> models) {
    auto& p = *impl_;
    p.decorations.clear();
    for (const auto& model : models) {
        p.decorations.push_back(p.make_batch(model, model.asset));
        p.decorations.back().bound(model.asset.mesh.vertices);
    }
}
void Renderer::update_decorations(std::span<const std::vector<Placement>> placements) {
    auto& decorations = impl_->decorations;
    for (std::size_t i = 0; i < decorations.size(); ++i) {
        auto& batch = decorations[i];
        batch.worlds.clear();
        if (i < placements.size())
            for (const auto& placement : placements[i])
                batch.worlds.push_back(Impl::placed_world(placement));
        batch.visible.clear(); // Empty: all of them.
        batch.reveal.assign(batch.worlds.size(), 1);
        batch.reveal_blend.assign(batch.worlds.size(), false);
        batch.opacity.assign(batch.worlds.size(), 1);
    }
}
void Renderer::clear_scene() {
    impl_->scene.clear();
    impl_->scene_batch.clear();
    impl_->scene_twin.clear();
    update_decorations({}); // Until they are placed on the next map.
}
void Renderer::update_scene_texture(std::size_t model, void* texture, bool grayscale) {
    auto& p = *impl_;
    if (model >= p.scene_batch.size() || p.scene_batch[model] == SIZE_MAX)
        return;
    for (const auto index : {p.scene_batch[model], p.scene_twin[model]}) {
        if (index == SIZE_MAX)
            continue;
        p.scene[index].texture_override = static_cast<ID3D11ShaderResourceView*>(texture);
        p.scene[index].grayscale = grayscale;
    }
}
void Renderer::update_scene_visibility(std::size_t model, std::size_t placement, bool visible, float reveal,
                                       float opacity) {
    auto& p = *impl_;
    if (model >= p.scene_batch.size() || p.scene_batch[model] == SIZE_MAX)
        return;
    for (const auto index : {p.scene_batch[model], p.scene_twin[model]}) {
        if (index == SIZE_MAX)
            continue;
        auto& batch = p.scene[index];
        if (placement >= batch.worlds.size())
            throw Error("Scene visibility placement outside model");
        if (batch.visible.empty())
            batch.visible.resize(batch.worlds.size(), true);
        batch.visible[placement] = visible;
        batch.reveal[placement] = reveal;
        batch.opacity[placement] = opacity;
    }
}
void Renderer::update_scene_transform(std::size_t model, const ObjectMotion& motion) {
    update_scene_transform(model, 0, motion);
}
void Renderer::update_scene_transform(std::size_t model, std::size_t placement, const ObjectMotion& motion,
                                      float scale) {
    auto& p = *impl_;
    if (model >= p.scene_batch.size() || p.scene_batch[model] == SIZE_MAX)
        return;
    const auto& m = motion.orientation;
    const auto& v = motion.position;
    for (const auto index : {p.scene_batch[model], p.scene_twin[model]}) {
        if (index == SIZE_MAX)
            continue;
        auto& batch = p.scene[index];
        if (placement >= batch.worlds.size())
            throw Error("Scene transform placement outside model");
        batch.worlds[placement] = {
            m[0] * scale, m[2] * scale, m[1] * scale, 0, m[6] * scale, m[8] * scale, m[7] * scale, 0,
            m[3] * scale, m[5] * scale, m[4] * scale, 0, v.x,          v.z,          v.y,          1};
    }
}
void Renderer::update_scene_model(std::size_t model, const std::vector<Vertex>& vertices) {
    auto& p = *impl_;
    if (model >= p.scene_batch.size() || p.scene_batch[model] == SIZE_MAX)
        return;
    auto& batch = p.scene[p.scene_batch[model]];
    if (vertices.size() != batch.vertex_count)
        throw Error("Scene model vertex count changed");
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr(p.context->Map(batch.vertices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "MapSceneModel");
    std::memcpy(mapped.pData, vertices.data(), vertices.size() * sizeof(Vertex));
    p.context->Unmap(batch.vertices.Get(), 0);
}
void Renderer::update_scene_replacement(std::size_t model, const std::vector<Vertex>& vertices) {
    auto& p = *impl_;
    if (model >= p.scene_twin.size() || p.scene_twin[model] == SIZE_MAX)
        return;
    auto& batch = p.scene[p.scene_twin[model]];
    if (vertices.size() != batch.vertex_count)
        throw Error("Scene replacement vertex count changed");
    batch.bound(vertices);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr(p.context->Map(batch.vertices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "MapSceneReplacement");
    std::memcpy(mapped.pData, vertices.data(), vertices.size() * sizeof(Vertex));
    p.context->Unmap(batch.vertices.Get(), 0);
}
void Renderer::update_scene_model(std::size_t model, const Mesh& mesh) {
    auto& p = *impl_;
    if (model >= p.scene_batch.size() || p.scene_batch[model] == SIZE_MAX)
        return;
    auto& batch = p.scene[p.scene_batch[model]];
    if (!batch.dynamic_mesh || mesh.materials.size() != batch.materials.size() || mesh.indices.size() % 3 ||
        mesh.triangle_materials.size() != mesh.indices.size() / 3 ||
        mesh.indices.size() > batch.index_capacity)
        throw Error("Invalid dynamic scene topology");
    std::vector<std::uint32_t> indices;
    auto materials = batch.materials;
    for (std::size_t m = 0; m < materials.size(); ++m) {
        materials[m].first = static_cast<unsigned>(indices.size());
        for (std::size_t t = 0; t < mesh.triangle_materials.size(); ++t)
            if (mesh.triangle_materials[t] == m)
                indices.insert(indices.end(), mesh.indices.begin() + t * 3, mesh.indices.begin() + t * 3 + 3);
        materials[m].count = static_cast<unsigned>(indices.size()) - materials[m].first;
    }
    if (indices.size() != mesh.indices.size())
        throw Error("Invalid dynamic scene material index");
    update_scene_model(model, mesh.vertices);
    if (indices != batch.dynamic_indices) {
        if (!indices.empty()) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            hr(p.context->Map(batch.indices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped),
               "MapSceneIndices");
            std::memcpy(mapped.pData, indices.data(), indices.size() * sizeof(std::uint32_t));
            p.context->Unmap(batch.indices.Get(), 0);
        }
        batch.dynamic_indices = std::move(indices);
        batch.materials = std::move(materials);
    }
}
void Renderer::update_environment(const Environment& environment) { impl_->environment = environment; }
void Renderer::set_environment(const Environment& environment, const ModelAsset& sky) {
    auto& p = *impl_;
    p.sky.reset();
    p.environment = environment;
    if (sky.mesh.indices.empty())
        return;
    Impl::SceneBatch batch;
    Mesh grouped;
    batch.materials = Impl::prepare_model(p.device.Get(), p.context.Get(), sky, grouped);
    p.sky_slots.clear();
    for (const auto& material : sky.mesh.materials)
        p.sky_slots.push_back(material.texture.value ? material.texture.value - 0x736b7930u : UINT_MAX);
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = static_cast<UINT>(grouped.vertices.size() * sizeof(Vertex));
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    D3D11_SUBRESOURCE_DATA data{grouped.vertices.data()};
    hr(p.device->CreateBuffer(&desc, &data, &batch.vertices), "UploadSkyVertices");
    p.sky_vertex_count = grouped.vertices.size();
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.CPUAccessFlags = 0;
    desc.ByteWidth = static_cast<UINT>(grouped.indices.size() * sizeof(std::uint32_t));
    desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    data.pSysMem = grouped.indices.data();
    hr(p.device->CreateBuffer(&desc, &data, &batch.indices), "UploadSkyIndices");
    p.sky = std::move(batch);
}
void Renderer::update_sky(const std::vector<Vertex>& vertices) {
    auto& p = *impl_;
    if (!p.sky)
        return;
    if (vertices.size() != p.sky_vertex_count)
        throw Error("Sky vertex count changed");
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr(p.context->Map(p.sky->vertices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "MapSky");
    std::memcpy(mapped.pData, vertices.data(), vertices.size() * sizeof(Vertex));
    p.context->Unmap(p.sky->vertices.Get(), 0);
}
void Renderer::update_sky_texture(unsigned slot, const Image& image) {
    auto& p = *impl_;
    if (!p.sky)
        return;
    for (std::size_t i = 0; i < p.sky->materials.size(); ++i) {
        const auto& view = p.sky->materials[i].texture;
        if (p.sky_slots[i] != slot || !view)
            continue;
        ComPtr<ID3D11Resource> resource;
        view->GetResource(&resource);
        ComPtr<ID3D11Texture2D> texture;
        hr(resource.As(&texture), "SkyTexture");
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        if (desc.Width != image.width || desc.Height != image.height ||
            image.rgba.size() != static_cast<std::size_t>(image.width) * image.height)
            throw Error("Sky video frame size changed");
        p.context->UpdateSubresource(texture.Get(), 0, nullptr, image.rgba.data(), image.width * 4, 0);
        if (desc.MipLevels != 1)
            p.context->GenerateMips(view.Get());
    }
}
void Renderer::clear_environment() {
    impl_->sky.reset();
    impl_->environment.reset();
}
void* Renderer::image_handle() const {
    return impl_->image.Get();
}
const RenderDetail& Renderer::detail() const {
    return impl_->detail;
}
void Renderer::set_detail(RenderDetail detail, bool widgets, int texture_filter, int terrain_detail) {
    impl_->detail = detail;
    impl_->terrain_detail = terrain_detail;
    impl_->widgets = widgets;
    const auto filter = std::clamp(texture_filter, 0, 2);
    impl_->sampler = impl_->clamp_samplers[filter];
    impl_->model_sampler = impl_->wrap_samplers[filter];
}
void Renderer::begin(unsigned w, unsigned h) {
    auto& p = *impl_;
    p.resize(w, h);
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    if (!w || !h)
        return;
    constexpr float clear[] = {0.055f, 0.075f, 0.095f, 1};
    p.context->ClearRenderTargetView(p.target.Get(), clear);
    if (p.remastered)
        p.context->ClearRenderTargetView(p.hdr_target.Get(), clear);
    p.scene_drawn = false;
    p.pending_huds.reset();
    p.gpu_timer.begin(p.device.Get(), p.context.Get());
    p.context->ClearDepthStencilView(p.depth.Get(), D3D11_CLEAR_DEPTH, 0, 0);
    auto* target = p.scene_target();
    p.context->OMSetRenderTargets(1, &target, p.depth.Get());
    D3D11_VIEWPORT vp{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
    p.context->RSSetViewports(1, &vp);
}
void Renderer::draw(const Camera& camera, bool wireframe, bool model_materials, bool scene,
                    bool environment) {
    auto& p = *impl_;
    const CpuTimer draw_timer{p.cpu_draw};
    const auto* env = environment && p.environment ? &*p.environment : nullptr;
    if ((!p.index_count && (!scene || p.scene.empty())) || !p.width || !p.height)
        return;
    const float half_angle_width = 45.0f * std::min(1.0f, 0.75f * p.width / p.height),
                half_angle_height = 45.0f * std::min(static_cast<float>(p.height) / p.width, 0.75f);
    p.view_tan[0] = std::tan(XMConvertToRadians(half_angle_width));
    p.view_tan[1] = std::tan(XMConvertToRadians(half_angle_height));
    auto eye = XMVectorSet(camera.position.x, camera.position.y, camera.position.z, 1);
    auto direction = XMVectorSet(std::sin(camera.yaw) * std::cos(camera.pitch), std::sin(camera.pitch),
                                 std::cos(camera.yaw) * std::cos(camera.pitch), 0);
    auto view = XMMatrixLookToLH(eye, direction, XMVectorSet(0, 1, 0, 0));
    // Sacrifice.exe 0x47fb30 sets the RENDERWINDOW half-angles from 45 degrees: horizontal 45 x min(1,
    // 0.75 w / h), vertical 45 x min(h / w, 0.75), linear in degrees. The engine projects (GetRay 0x18006430)
    // and clips with their tangents independently, so pixels are not square.
    const float aspect = static_cast<float>(p.height) / p.width,
                half_width = 45.0f * std::min(1.0f, 0.75f / aspect),
                half_height = 45.0f * std::min(aspect, 0.75f);
    // Sacrifice.exe 0x40ad20 gives the game window near 0.1 (RENDERWINDOW +32; far 2500 at +36). The earlier
    // 0.01 (_3dngn's default window) cost the 24-bit depth buffer a factor of ten, and capes, statues and
    // effects just inside models flickered through at a distance.
    const float near_plane = 0.1f, tan_width = std::tan(XMConvertToRadians(half_width)) * near_plane,
                tan_height = std::tan(XMConvertToRadians(half_height)) * near_plane;
    const float shift_x = camera.centre_offset.x * 2 * tan_width / static_cast<float>(p.width),
                shift_y = camera.centre_offset.y * 2 * tan_height / static_cast<float>(p.height);
    auto projection = XMMatrixPerspectiveOffCenterLH(-tan_width - shift_x, tan_width - shift_x,
                                                     -tan_height + shift_y, tan_height + shift_y, near_plane,
                                                     30000.0f) *
                      // Reversed Z (z' = w - z): 1 at the near plane, 0 at the far plane.
                      XMMATRIX(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1, 0, 0, 0, 1, 1);
    Constants c;
    c.point_options.x = scene ? static_cast<UINT>(p.point_sources.size()) : 0;
    if (c.point_options.x) {
        ID3D11ShaderResourceView* empty = nullptr;
        p.context->VSSetShaderResources(5, 1, &empty);
        if (p.point_sources.size() > p.point_capacity) {
            p.point_capacity = std::max(p.point_sources.size(), p.point_capacity * 2);
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = static_cast<UINT>(p.point_capacity * sizeof(Impl::PointSource));
            desc.Usage = D3D11_USAGE_DYNAMIC;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            desc.StructureByteStride = sizeof(Impl::PointSource);
            p.point_view.Reset();
            p.point_buffer.Reset();
            hr(p.device->CreateBuffer(&desc, nullptr, &p.point_buffer), "CreatePointLights");
            D3D11_SHADER_RESOURCE_VIEW_DESC view_desc{};
            view_desc.Format = DXGI_FORMAT_UNKNOWN;
            view_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            view_desc.Buffer.NumElements = static_cast<UINT>(p.point_capacity);
            hr(p.device->CreateShaderResourceView(p.point_buffer.Get(), &view_desc, &p.point_view),
               "CreatePointLightView");
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        hr(p.context->Map(p.point_buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "MapPointLights");
        std::memcpy(mapped.pData, p.point_sources.data(), p.point_sources.size() * sizeof(Impl::PointSource));
        p.context->Unmap(p.point_buffer.Get(), 0);
    }
    auto* points = c.point_options.x ? p.point_view.Get() : nullptr;
    p.context->VSSetShaderResources(5, 1, &points);
    float detail_outer = detail_range;
    XMStoreFloat4x4(&c.view_projection, XMMatrixTranspose(view * projection));
    XMStoreFloat4x4(&c.world, XMMatrixIdentity());
    c.options = {p.image ? 1.0f : 0.0f, p.terrain_tiles ? 1.0f : 0.0f, 0,
                 p.terrain_details && p.terrain_detail ? detail_range : 0};
    c.eye = {camera.position.x, camera.position.y, camera.position.z, 1};
    if (env) {
        // 0x456b80/0x456e40: ambient color x intensity, a directional sun of the ENVI color x intensity
        // shining along the negated ENVI vector, and LAND::SetFogging distances with a D3DCOLOR fog color.
        // 3d_d3d.dll 0x18003e80 sets D3D table fog: LINEAR for mode 0 (every stock map), EXP with the density
        // otherwise, over eye depth (W fog) rather than range.
        const auto& e = *env;
        c.fog = {e.fog_start, e.fog_end, 1, e.fog_mode ? 1.0f : 0.0f};
        XMStoreFloat4(&c.view_dir, XMVector3Normalize(direction));
        c.view_dir.w = e.fog_density;
        c.fog_color = d3dcolor(e.fog_color);
        c.ambient = {e.ambient.x * e.ambient_intensity, e.ambient.y * e.ambient_intensity,
                     e.ambient.z * e.ambient_intensity, 1};
        XMStoreFloat4(&c.sun_direction, XMVector3Normalize(XMVectorSet(e.sun_direction.x, e.sun_direction.z,
                                                                       e.sun_direction.y, 0)));
        c.sun_color = {e.sun_color.x * e.sun_intensity, e.sun_color.y * e.sun_intensity,
                       e.sun_color.z * e.sun_intensity, 1};
        // ILANDVIEW hands the LAND sky color to the device with the view (0x1603b500); used as clear color.
        const auto clear = d3dcolor(e.sky_color);
        p.context->ClearRenderTargetView(p.scene_target(), &clear.x);
        if (p.remastered) {
            const auto fog = renderer_shared::remaster_constants(p.widget_terrain ? &*p.widget_terrain : nullptr);
            c.remaster = {fog.enabled, fog.sky, fog.floor, fog.falloff};
            c.weather = {p.weather.wet, p.weather.snow, p.weather.storm, p.weather.flash};
            c.air.x = p.weather.snowfall;
            c.air.z = p.weather.ash;
            c.air.w = p.weather.ember;
            c.wind = renderer_shared::wind_constants(p.weather);
            const auto& profile = renderer_shared::meadow_profile(renderer_shared::biome_for(p.ground_tileset));
            c.wind.y *= profile.wind;
            c.contact = p.contact;
            if (p.widgets && tuning::grass_density > 0)
                c.grass = {profile.start, profile.full, profile.density, 0};
        }
    }
    // Remastered sun shadows: last scene draw's casters, drawn from this frame's sun view.
    const bool shadows = scene && env && p.remastered && c.sun_color.w > 0 && p.shadow_target;
    c.shadow = {};
    if (shadows) {
        const float ground = p.widget_terrain ? terrain_height(*p.widget_terrain, camera.position.x, camera.position.z)
                                              : camera.position.y - 40;
        XMStoreFloat4x4(&c.shadow_matrix,
                        XMMatrixTranspose(renderer_shared::sun_shadow_matrix(c.sun_direction, camera, ground)));
        c.shadow = renderer_shared::shadow_constants();
        ID3D11ShaderResourceView* none = nullptr;
        p.context->PSSetShaderResources(6, 1, &none);
        ComPtr<ID3D11RenderTargetView> old_target;
        ComPtr<ID3D11DepthStencilView> old_depth;
        p.context->OMGetRenderTargets(1, &old_target, &old_depth);
        UINT viewports = 1;
        D3D11_VIEWPORT old_viewport{};
        p.context->RSGetViewports(&viewports, &old_viewport);
        p.gpu_timer.mark(GpuTimer::shadow);
        p.caster_count += static_cast<double>(p.casters.size());
        p.context->OMSetRenderTargets(0, nullptr, p.shadow_target.Get());
        p.context->ClearDepthStencilView(p.shadow_target.Get(), D3D11_CLEAR_DEPTH, 1, 0);
        const D3D11_VIEWPORT viewport{0, 0, tuning::shadow_map_size, tuning::shadow_map_size, 0, 1};
        p.context->RSSetViewports(1, &viewport);
        p.context->RSSetState(p.shadow_raster.Get());
        p.context->OMSetDepthStencilState(p.shadow_depth.Get(), 0);
        p.context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        p.context->IASetInputLayout(p.layout.Get());
        p.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        p.context->VSSetShader(p.shadow_vs.Get(), nullptr, 0);
        p.context->PSSetShader(p.shadow_ps.Get(), nullptr, 0);
        auto* constants = p.constants.Get();
        p.context->VSSetConstantBuffers(0, 1, &constants);
        p.context->PSSetConstantBuffers(0, 1, &constants);
        auto* wrap = p.model_sampler.Get();
        p.context->PSSetSamplers(0, 1, &wrap);
        UINT caster_stride = sizeof(Vertex), caster_offset = 0;
        bool flora_state = false;
        for (const auto& caster : p.casters) {
            if (flora_state != static_cast<bool>(caster.instances)) {
                flora_state = static_cast<bool>(caster.instances);
                p.context->IASetInputLayout(flora_state ? p.flora_layout.Get() : p.layout.Get());
                p.context->VSSetShader(flora_state ? p.flora_shadow_vs.Get() : p.shadow_vs.Get(), nullptr, 0);
            }
            auto* vertices = caster.vertices.Get();
            p.context->IASetVertexBuffers(0, 1, &vertices, &caster_stride, &caster_offset);
            if (caster.instances) {
                auto* instances = caster.instances.Get();
                UINT instance_stride = sizeof(FloraInstance), instance_offset = 0;
                p.context->IASetVertexBuffers(1, 1, &instances, &instance_stride, &instance_offset);
            }
            auto* texture = caster.texture.Get();
            p.context->PSSetShaderResources(0, 1, &texture);
            auto k = c;
            k.world = caster.world;
            k.model_reveal = caster.reveal;
            k.options = {texture ? 1.0f : 0.0f, 0, 0, 1};
            k.material = {caster.flags, 1, 0, 0};
            p.context->UpdateSubresource(p.constants.Get(), 0, nullptr, &k, 0, 0);
            if (caster.instances) {
                p.context->IASetIndexBuffer(caster.indices.Get(), DXGI_FORMAT_R32_UINT, 0);
                p.context->DrawIndexedInstanced(caster.count, caster.instance_count, caster.first, caster.base_vertex,
                                                caster.instance_first);
            } else if (caster.indices) {
                p.context->IASetIndexBuffer(caster.indices.Get(), DXGI_FORMAT_R32_UINT, 0);
                p.context->DrawIndexed(caster.count, caster.first, 0);
            } else
                p.context->Draw(caster.count, caster.first);
        }
        if (flora_state) {
            p.context->IASetInputLayout(p.layout.Get());
            p.context->VSSetShader(p.shadow_vs.Get(), nullptr, 0);
        }
        auto* target = old_target.Get();
        p.context->OMSetRenderTargets(1, &target, old_depth.Get());
        p.context->RSSetViewports(1, &old_viewport);
        p.casters.clear(); // Other draws (previews, no environment) keep the scene's casters.
    }
    p.shadow_recording = shadows;
    p.scene_drawn = true;
    p.scene_environment = env != nullptr;
    UINT stride = sizeof(Vertex), offset = 0;
    p.context->IASetInputLayout(p.layout.Get());
    p.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    p.context->VSSetShader(p.vs.Get(), nullptr, 0);
    p.context->PSSetShader(p.ps.Get(), nullptr, 0);
    auto* cb = p.constants.Get();
    p.context->VSSetConstantBuffers(0, 1, &cb);
    ID3D11Buffer* buffers[] = {cb, p.tile_details.Get()};
    p.context->PSSetConstantBuffers(0, 2, buffers);
    if (shadows) {
        auto* view = p.shadow_view.Get();
        p.context->PSSetShaderResources(6, 1, &view);
        auto* compare = p.shadow_sampler.Get();
        p.context->PSSetSamplers(1, 1, &compare);
    }
    if (p.lod && p.terrain_tiles) {
        p.range = p.remastered ? tuning::terrain_detail_range : detail_range;
        const bool rebuilt = p.update(camera, half_width, half_height, p.remastered || p.terrain_edge, p.remastered);
        for (unsigned i = 0; i < 6; ++i)
            if (p.window_dirty[i])
                p.context->UpdateSubresource(p.window_texture.Get(), i, nullptr, p.window_pixels[i].data(), 256 * 4, 0);
        if (rebuilt) {
            if (p.lod_faces.size() > p.lod_capacity) {
                p.lod_capacity = p.lod_faces.size() * 2;
                D3D11_BUFFER_DESC desc{};
                desc.ByteWidth = static_cast<UINT>(p.lod_capacity * sizeof(Vertex));
                desc.Usage = D3D11_USAGE_DYNAMIC;
                desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
                p.lod_vertices.Reset();
                hr(p.device->CreateBuffer(&desc, nullptr, &p.lod_vertices), "CreateLandVertices");
            }
            if (!p.lod_faces.empty()) {
                D3D11_MAPPED_SUBRESOURCE mapped{};
                hr(p.context->Map(p.lod_vertices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped),
                   "MapLandVertices");
                std::memcpy(mapped.pData, p.lod_faces.data(), p.lod_faces.size() * sizeof(Vertex));
                p.context->Unmap(p.lod_vertices.Get(), 0);
            }
        }
        for (unsigned i = 0; i < 6; ++i) {
            const auto& w = p.composed[i];
            c.windows[i] = {w.x * 10.0f, w.y * 10.0f, 1.0f / (w.cells * 10.0f), 0};
        }
        c.windows[0].w = 1;
        c.windows[5].w = static_cast<float>(p.lod->size);
        // The detail light's outer range is 1/256 / view+100, i.e. the ramped range.
        // The Remastered Look's wider full-detail mesh keeps the original's detail texture fade, so the
        // overlay doesn't darken (and hide the tile colours of) ground further out than the original did.
        detail_outer = std::min(p.land.range, detail_range);
        c.options.w = p.terrain_details && p.terrain_detail ? detail_outer : 0;
    }
    {
        // LAND::EnableBumpMapping 0x16042450 (called by the detail pass with the camera rows): the horizontal
        // light 0.5 x right - forward, scaled to length 0.7071, goes to the texture factor as red and green
        // bytes (x 127.5 + 128) with blue 218, so it rises 45 degrees. The 'bmap' option enables the bump
        // path.
        const float sin_yaw = std::sin(camera.yaw), cos_yaw = std::cos(camera.yaw),
                    cos_pitch = std::cos(camera.pitch);
        float x = cos_yaw * 0.5f - sin_yaw * cos_pitch, y = -sin_yaw * 0.5f - cos_yaw * cos_pitch;
        if (const float length = std::sqrt(x * x + y * y); length != 0) {
            x *= 0.70709997f / length;
            y *= 0.70709997f / length;
        }
        const auto byte = [](float v) {
            return static_cast<float>(static_cast<int>(v * 127.5f + 128.0f)) / 255;
        };
        c.bump = {byte(x), byte(y), 218.0f / 255, p.terrain_detail == 2 ? 1.0f : 0.0f};
        if (p.remastered)
            c.bump = renderer_shared::ground_style(p.ground_tileset);
        // sub_1603AE60 places the light at the eye; sub_1603B080 raises it to at least the ground below plus
        // half the (unscaled) outer range.
        float ground = camera.position.y - detail_outer;
        if (p.lod && p.lod->size) {
            const auto n = static_cast<float>(p.lod->size);
            const auto pitch = p.lod->size + 1;
            const float gx = std::clamp(camera.position.x * 0.1f, 0.0f, n),
                        gy = std::clamp(camera.position.z * 0.1f, 0.0f, n);
            const auto x0 = std::min(static_cast<unsigned>(gx), p.lod->size - 1),
                       y0 = std::min(static_cast<unsigned>(gy), p.lod->size - 1);
            const float fx = gx - x0, fy = gy - y0;
            const auto h = [&](unsigned x, unsigned y) { return p.lod->heights[y * pitch + x]; };
            ground = (h(x0, y0) * (1 - fx) + h(x0 + 1, y0) * fx) * (1 - fy) +
                     (h(x0, y0 + 1) * (1 - fx) + h(x0 + 1, y0 + 1) * fx) * fy;
        }
        c.detail_light = {camera.position.x, std::max(camera.position.y, ground + detail_outer * 0.5f),
                          camera.position.z, 1};
    }
    ID3D11ShaderResourceView* images[] = {
        p.image.Get(), p.terrain_tiles.Get(), p.terrain_details.Get(), // Remastered ground reads its scars.
        p.lod && !p.remastered ? p.terrain_windows.Get() : nullptr, p.remastered ? nullptr : p.terrain_edge.Get()};
    p.context->PSSetShaderResources(0, 5, images);
    auto* ground_sampler = p.wrap_samplers[2].Get();
    p.context->PSSetSamplers(2, 1, &ground_sampler);
    auto* sampler = p.sampler.Get();
    p.context->PSSetSamplers(0, 1, &sampler);
    p.context->RSSetState(wireframe ? p.wire.Get() : p.solid.Get());
    p.context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    p.context->OMSetDepthStencilState(p.depth_write.Get(), 0);
    // Same first-encounter material order as MRMCLASS::ConvertMaterials/MRMINSTANCE::Draw.
    // `widget_pass` 1/2 draws a widget field's near/fading list; the fading list uses `fade_flags`.
    // Remastered sun shadows: keep a drawn (or shadow-only) material as a caster for the next frame's map.
    const auto record_caster = [&](const Impl::Material& material, ID3D11ShaderResourceView* texture) {
        if (!p.shadow_recording || !renderer_shared::casts_shadow(material.flags))
            return;
        Impl::ShadowCaster caster;
        UINT bound_stride{}, bound_offset{}, index_offset{};
        DXGI_FORMAT format{};
        p.context->IAGetVertexBuffers(0, 1, caster.vertices.GetAddressOf(), &bound_stride, &bound_offset);
        p.context->IAGetIndexBuffer(caster.indices.GetAddressOf(), &format, &index_offset);
        caster.first = material.first;
        caster.count = material.count;
        caster.world = c.world;
        caster.texture = texture;
        caster.flags = material.flags;
        caster.reveal = c.model_reveal;
        if (caster.vertices && caster.indices)
            p.casters.push_back(std::move(caster));
    };
    std::uint32_t exposure = 0; // The batch's weather bits while the Remastered Look is on.
    // `shadow_only` records the materials as sun shadow casters without drawing them (off-screen models).
    const auto draw_materials = [&](std::span<const Impl::Material> materials, unsigned widget_pass = 0,
                                    float widget_range = 0, std::uint32_t fade_flags = 0, float opacity = 1,
                                    ID3D11ShaderResourceView* texture_override = nullptr, bool grayscale = false,
                                    bool shadow_only = false) {
        auto* wrap = p.model_sampler.Get();
        p.context->PSSetSamplers(0, 1, &wrap);
        for (const auto& source : materials) {
            auto material = source;
            if (widget_pass == 2)
                material.flags = fade_flags;
            if (c.model_reveal.w > 0)
                material.flags |= (material.flags & 0x2000) ? 8 : 0x1008;
            if (opacity < 1)
                material.flags = (material.flags & ~0x7f00u) | 0x1008;
            auto* texture = texture_override ? texture_override : material.texture.Get();
            if (shadow_only) {
                if (opacity >= 1)
                    record_caster(material, texture);
                continue;
            }
            p.context->PSSetShaderResources(0, 1, &texture);
            c.options = {texture ? 1.0f : 0.0f, grayscale ? 1.f : 0.f, widget_range * widget_range, opacity};
            c.material = {material.flags, material.surface | exposure, 0, widget_pass};
            p.context->UpdateSubresource(p.constants.Get(), 0, nullptr, &c, 0, 0);
            auto mode = material.flags & 0x7f00;
            if (mode && mode != 0x1000 && mode != 0x2000)
                throw Error("Unsupported model blend mode");
            p.context->OMSetBlendState(mode == 0x1000   ? p.alpha_blend.Get()
                                       : mode == 0x2000 ? p.additive_blend.Get()
                                                        : nullptr,
                                       nullptr, 0xffffffff);
            p.context->OMSetDepthStencilState(material.flags & 0x04000000   ? p.depth_off.Get()
                                              : material.flags & 0x02000000 ? p.depth_read.Get()
                                                                            : p.depth_write.Get(),
                                              0);
            const bool two_sided = (material.flags & 0x08000000) != 0;
            p.context->RSSetState(wireframe ? (two_sided ? p.wire.Get() : p.model_wire.Get())
                                            : (two_sided ? p.solid.Get() : p.model_solid.Get()));
            p.context->DrawIndexed(material.count, material.first, 0);
            if (opacity >= 1)
                record_caster(material, texture);
        }
    };
    // Remastered instanced flora (WidgetField::Frame::instances): per model, the near plants opaque, then the
    // fade band blended, as the expanded path's two widget passes; each range is kept as a sun shadow caster.
    const auto draw_flora = [&](Impl::SceneBatch& batch, const WidgetField::Frame& frame) {
        if (!batch.flora_vertices) {
            const auto mesh = batch.widget_field->flora_mesh();
            if (mesh.indices.empty())
                return;
            D3D11_BUFFER_DESC desc{static_cast<UINT>(mesh.vertices.size() * sizeof(Vertex)), D3D11_USAGE_IMMUTABLE,
                                   D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
            D3D11_SUBRESOURCE_DATA data{mesh.vertices.data()};
            hr(p.device->CreateBuffer(&desc, &data, &batch.flora_vertices), "UploadFloraVertices");
            desc.ByteWidth = static_cast<UINT>(mesh.indices.size() * sizeof(std::uint32_t));
            desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
            data.pSysMem = mesh.indices.data();
            hr(p.device->CreateBuffer(&desc, &data, &batch.flora_indices), "UploadFloraIndices");
            batch.flora_models = mesh.models;
        }
        if (frame.instances.size() > batch.flora_instance_capacity || !batch.flora_instances) {
            batch.flora_instance_capacity = std::max(frame.instances.size(), batch.flora_instance_capacity * 2);
            D3D11_BUFFER_DESC desc{static_cast<UINT>(batch.flora_instance_capacity * sizeof(FloraInstance)),
                                   D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
            batch.flora_instances.Reset();
            hr(p.device->CreateBuffer(&desc, nullptr, &batch.flora_instances), "CreateFloraInstances");
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        hr(p.context->Map(batch.flora_instances.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "MapFloraInstances");
        std::memcpy(mapped.pData, frame.instances.data(), frame.instances.size() * sizeof(FloraInstance));
        p.context->Unmap(batch.flora_instances.Get(), 0);
        ID3D11Buffer* streams[] = {batch.flora_vertices.Get(), batch.flora_instances.Get()};
        const UINT strides[] = {sizeof(Vertex), sizeof(FloraInstance)}, offsets[] = {0, 0};
        p.context->IASetVertexBuffers(0, 2, streams, strides, offsets);
        p.context->IASetIndexBuffer(batch.flora_indices.Get(), DXGI_FORMAT_R32_UINT, 0);
        p.context->IASetInputLayout(p.flora_layout.Get());
        p.context->VSSetShader(p.flora_vs.Get(), nullptr, 0);
        ID3D11ShaderResourceView* no_texture = nullptr;
        p.context->PSSetShaderResources(0, 1, &no_texture);
        c.model_reveal = {0, 0, 1, 0};
        c.options = {0, 0, 0, 1};
        p.context->RSSetState(wireframe ? p.wire.Get() : p.solid.Get()); // Two-sided (0x08000000).
        for (unsigned pass = 1; pass <= 2; ++pass) {
            const std::uint32_t flags = pass == 1 ? 0x08000001u : 0x08001009u;
            c.material = {flags, 1, 0, pass};
            p.context->UpdateSubresource(p.constants.Get(), 0, nullptr, &c, 0, 0);
            p.context->OMSetBlendState(pass == 1 ? nullptr : p.alpha_blend.Get(), nullptr, 0xffffffff);
            p.context->OMSetDepthStencilState(p.depth_write.Get(), 0);
            for (std::size_t m = 0; m < frame.models.size() && m < batch.flora_models.size(); ++m) {
                const auto& group = frame.models[m];
                const auto& range = batch.flora_models[m];
                const UINT first = pass == 1 ? group.first : group.first + group.near_count,
                           count = pass == 1 ? group.near_count : group.fading_count;
                if (!count || !range.index_count)
                    continue;
                p.context->DrawIndexedInstanced(range.index_count, count, range.first_index, range.base_vertex, first);
                if (p.shadow_recording && tuning::flora_shadows > 0 && renderer_shared::casts_shadow(flags)) {
                    Impl::ShadowCaster caster;
                    caster.vertices = batch.flora_vertices;
                    caster.indices = batch.flora_indices;
                    caster.instances = batch.flora_instances;
                    caster.first = range.first_index;
                    caster.count = range.index_count;
                    caster.base_vertex = range.base_vertex;
                    caster.instance_first = first;
                    caster.instance_count = count;
                    caster.world = c.world;
                    caster.flags = flags;
                    p.casters.push_back(std::move(caster));
                }
            }
        }
        p.context->IASetInputLayout(p.layout.Get());
        p.context->VSSetShader(p.vs.Get(), nullptr, 0);
        ID3D11Buffer* none[] = {nullptr};
        const UINT zero = 0;
        p.context->IASetVertexBuffers(1, 1, none, &zero, &zero);
    };
    if (env && p.sky) {
        if (p.remastered) {
            if (!p.cloud_noise) {
                auto noise = upload_ui_image(renderer_shared::cloud_noise_image(), false);
                p.cloud_noise = static_cast<ID3D11ShaderResourceView*>(noise.get());
            }
            p.context->PSSetShaderResources(7, 1, p.cloud_noise.GetAddressOf());
        }
        // LAND::DrawSky runs before the terrain without lighting or fog; all its materials disable depth.
        auto* vb = p.sky->vertices.Get();
        p.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        p.context->IASetIndexBuffer(p.sky->indices.Get(), DXGI_FORMAT_R32_UINT, 0);
        auto* wrap = p.model_sampler.Get();
        p.context->PSSetSamplers(0, 1, &wrap);
        auto sky_constants = c;
        if (p.remastered) {
            renderer_shared::sky_profile(sky_constants.windows, p.ground_tileset, env->map_id);
            sky_constants.remaster.y = 1;
            sky_constants.weather.y = p.weather.snowfall;
        }
        for (const auto& material : p.sky->materials) {
            auto* texture = material.texture.Get();
            p.context->PSSetShaderResources(0, 1, &texture);
            sky_constants.options = {texture ? 1.0f : 0.0f, 0, 0, 1};
            sky_constants.material = {material.flags, 1, 1, 0};
            p.context->UpdateSubresource(p.constants.Get(), 0, nullptr, &sky_constants, 0, 0);
            const auto mode = material.flags & 0x7f00;
            p.context->OMSetBlendState(mode == 0x1000   ? p.alpha_blend.Get()
                                       : mode == 0x2000 ? p.additive_blend.Get()
                                                        : nullptr,
                                       nullptr, 0xffffffff);
            p.context->OMSetDepthStencilState(p.depth_off.Get(), 0);
            // 0x1800a210 sets D3DCULL_NONE for 0x08000000 (UNDR) and CCW culling otherwise.
            const bool two_sided = (material.flags & 0x08000000) != 0;
            p.context->RSSetState(wireframe ? (two_sided ? p.wire.Get() : p.model_wire.Get())
                                            : (two_sided ? p.solid.Get() : p.model_solid.Get()));
            p.context->DrawIndexed(material.count, material.first, 0);
        }
        c.options = {p.image ? 1.0f : 0.0f, p.terrain_tiles ? 1.0f : 0.0f, 0,
                     p.terrain_details && p.terrain_detail ? detail_outer : 0};
        c.material = {};
        c.remaster.y = 0;
        p.context->PSSetShaderResources(0, 5, images);
        p.context->PSSetSamplers(0, 1, &sampler);
        p.context->RSSetState(wireframe ? p.wire.Get() : p.solid.Get());
        p.context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        p.context->OMSetDepthStencilState(p.depth_write.Get(), 0);
    }
    if (p.index_count) {
        auto* vb = p.vertices.Get();
        p.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        p.context->IASetIndexBuffer(p.indices.Get(), DXGI_FORMAT_R32_UINT, 0);
        if (model_materials && !p.materials.empty())
            draw_materials(p.materials);
        else {
            // The neutral comparison view must not accidentally sample a previously selected preview image.
            if (!p.materials.empty()) {
                c.options = {};
                ID3D11ShaderResourceView* empty = nullptr;
                p.context->PSSetShaderResources(0, 1, &empty);
            }
            p.context->UpdateSubresource(p.constants.Get(), 0, nullptr, &c, 0, 0);
            p.gpu_timer.mark(GpuTimer::land);
            if (p.lod && p.terrain_tiles) {
                auto* land = p.lod_vertices.Get();
                p.context->IASetVertexBuffers(0, 1, &land, &stride, &offset);
                p.context->Draw(static_cast<UINT>(p.lod_faces.size()), 0);
                if (p.shadow_recording && tuning::terrain_shadows > 0)
                    p.casters.push_back({p.lod_vertices, nullptr, 0, static_cast<UINT>(p.lod_faces.size()), c.world,
                                         nullptr, 0});
            } else {
                p.context->DrawIndexed(p.index_count, 0, 0);
                if (p.shadow_recording && tuning::terrain_shadows > 0)
                    p.casters.push_back({p.vertices, p.indices, 0, p.index_count, c.world, nullptr, 0});
            }
        }
    }
    p.gpu_timer.mark(GpuTimer::other);
    if (!scene)
        return;
    p.gpu_timer.mark(GpuTimer::models);
    // Camera basis as XMMatrixLookToLH derives it, for screen-oriented models (FLAG::Draw copies the view
    // rotation and keeps the model position).
    const auto right = XMVector3Normalize(XMVector3Cross(XMVectorSet(0, 1, 0, 0), direction));
    const auto up = XMVector3Cross(direction, right);
    const auto view_projection = view * projection;
    // The view's side planes (left, right, bottom, top) in renderer space, normals inwards and unit length,
    // for culling foliage (Gribb and Hartmann, row-vector form: column 4 plus or minus column 1 or 2).
    std::array<std::array<float, 4>, 4> view_planes{};
    {
        XMFLOAT4X4 m;
        XMStoreFloat4x4(&m, view_projection);
        for (int i = 0; i < 4; ++i) {
            const int column = i / 2;
            const float sign = i % 2 ? -1.0f : 1.0f;
            auto& plane = view_planes[i];
            for (int k = 0; k < 4; ++k)
                plane[k] = m.m[k][3] + sign * m.m[k][column];
            const float length = std::sqrt(plane[0] * plane[0] + plane[1] * plane[1] + plane[2] * plane[2]);
            for (auto& value : plane)
                value /= std::max(length, 1e-6f);
        }
    }
    // Where a remastered replacement's placed box can show: on screen (not wholly outside a side plane or behind
    // the camera), and in the sun's shadowed square, which the next frame draws from a slightly moved camera.
    struct Reach {
        bool seen{}, shadowed{};
    };
    const auto sun_view = XMMatrixTranspose(XMLoadFloat4x4(&c.shadow_matrix));
    const auto replacement_reach = [&](const Impl::SceneBatch& batch, FXMMATRIX world) {
        constexpr float margin = 1.5f, square = 1.15f;
        std::array<int, 5> outside{};
        XMFLOAT3 low{FLT_MAX, FLT_MAX, 0}, high{-FLT_MAX, -FLT_MAX, 0};
        for (unsigned corner = 0; corner < 8; ++corner) {
            const auto placed = XMVector3TransformCoord(XMVectorSet(corner & 1 ? batch.box_max.x : batch.box_min.x,
                                                                    corner & 2 ? batch.box_max.y : batch.box_min.y,
                                                                    corner & 4 ? batch.box_max.z : batch.box_min.z, 1),
                                                        world);
            XMFLOAT3 at;
            XMStoreFloat3(&at, placed);
            for (int k = 0; k < 4; ++k) {
                const auto& plane = view_planes[k];
                outside[k] += plane[0] * at.x + plane[1] * at.y + plane[2] * at.z + plane[3] < -margin;
            }
            outside[4] += XMVectorGetX(XMVector3Dot(XMVectorSubtract(placed, eye), direction)) < -margin;
            if (p.shadow_recording) {
                XMFLOAT3 sun;
                XMStoreFloat3(&sun, XMVector3TransformCoord(placed, sun_view));
                low = {std::min(low.x, sun.x), std::min(low.y, sun.y), 0};
                high = {std::max(high.x, sun.x), std::max(high.y, sun.y), 0};
            }
        }
        return Reach{std::ranges::find(outside, 8) == outside.end(),
                     p.shadow_recording && low.x <= square && high.x >= -square && low.y <= square && high.y >= -square};
    };
    // Souls blend without writing depth, so they draw after every model that does; otherwise vegetation
    // or buildings behind a soul, drawn later, would cover it.
    // Remastered grass layer: two-sided untextured foliage triangles in the widget pass, drawn with the
    // scene models before the souls. It casts no shadow.
    bool grass_drawn = !p.remastered || !p.widgets || !p.widget_terrain || tuning::grass_density <= 0;
    const auto draw_grass = [&] {
        grass_drawn = true;
        const CpuTimer grass_timer{p.cpu_grass};
        p.gpu_timer.mark(GpuTimer::foliage);
        struct Back {
            GpuTimer& timer;
            ~Back() { timer.mark(GpuTimer::models); }
        } back{p.gpu_timer};
        if (!p.grass_ready())
            return;
        if (p.grass_chunk_generation != p.grass_generation()) {
            p.grass_chunks.clear();
            p.grass_chunk_generation = p.grass_generation();
        }
        for (const auto key : p.take_dirty_grass_chunks()) // Land edits (Bore, scars) rebuild only their chunks.
            p.grass_chunks.erase(key);
        if (auto& d = p.grass_lift_dirty; d[2] >= d[0] && d[3] >= d[1]) { // Upload the risen or sunk ground.
            const auto pitch = static_cast<UINT>(p.grass_size() + 1);
            D3D11_TEXTURE2D_DESC have{};
            if (p.lift_texture)
                p.lift_texture->GetDesc(&have);
            if (have.Width != pitch || have.Height != pitch) {
                D3D11_TEXTURE2D_DESC desc{pitch, pitch, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                          D3D11_BIND_SHADER_RESOURCE, 0, 0};
                p.lift_view.Reset();
                p.lift_texture.Reset();
                hr(p.device->CreateTexture2D(&desc, nullptr, &p.lift_texture), "CreateLandLift");
                hr(p.device->CreateShaderResourceView(p.lift_texture.Get(), nullptr, &p.lift_view), "CreateLandLiftView");
                d = {0, 0, static_cast<int>(pitch) - 1, static_cast<int>(pitch) - 1};
            }
            const D3D11_BOX box{static_cast<UINT>(d[0]), static_cast<UINT>(d[1]), 0, static_cast<UINT>(d[2] + 1),
                                static_cast<UINT>(d[3] + 1), 1};
            p.context->UpdateSubresource(p.lift_texture.Get(), 0, &box,
                                         p.grass_lift.data() + static_cast<std::size_t>(d[1]) * pitch + d[0],
                                         pitch * sizeof(float), 0);
            d = {0, 0, -1, -1};
        }
        auto* lift = p.lift_view.Get();
        p.context->VSSetShaderResources(8, 1, &lift);
        constexpr int cells = renderer_shared::TerrainView::grass_chunk_cells;
        const float reach = tuning::grass_range, span = cells * 10.0f;
        const float ex = camera.position.x, ez = camera.position.z;
        const float fx = std::sin(camera.yaw), fz = std::cos(camera.yaw);
        const int chunks = (p.grass_size() + cells - 1) / cells;
        // Forget chunks well out of reach, so the cache stays the size of the view.
        for (auto it = p.grass_chunks.begin(); it != p.grass_chunks.end();) {
            const float x = (static_cast<float>(it->first % 65536) + .5f) * span - ex,
                        z = (static_cast<float>(it->first / 65536) + .5f) * span - ez;
            const float keep = reach * 2 + span;
            it = x * x + z * z > keep * keep ? p.grass_chunks.erase(it) : std::next(it);
        }
        const int x0 = std::max(0, static_cast<int>(std::floor((ex - reach) / span))),
                  x1 = std::min(chunks - 1, static_cast<int>(std::floor((ex + reach) / span))),
                  y0 = std::max(0, static_cast<int>(std::floor((ez - reach) / span))),
                  y1 = std::min(chunks - 1, static_cast<int>(std::floor((ez + reach) / span)));
        XMStoreFloat4x4(&c.world, XMMatrixIdentity());
        c.model_reveal = {0, 0, 1, 0};
        c.grass = {ex, ez, reach, 1};
        const bool recording = p.shadow_recording;
        p.shadow_recording = false;
        for (int cy = y0; cy <= y1; ++cy)
            for (int cx = x0; cx <= x1; ++cx) {
                // Nearest point of the chunk to the camera; beyond the reach nothing in it shows.
                const float lx = cx * span, lz = cy * span;
                const float nx = std::clamp(ex, lx, lx + span) - ex, nz = std::clamp(ez, lz, lz + span) - ez;
                if (nx * nx + nz * nz >= reach * reach)
                    continue;
                bool ahead = nx * nx + nz * nz < 400;
                for (int k = 0; k < 4 && !ahead; ++k)
                    ahead = (lx + (k & 1) * span - ex) * fx + (lz + (k >> 1) * span - ez) * fz >= -10;
                if (!ahead)
                    continue; // Behind the camera.
                const auto key = static_cast<std::int64_t>(cy) * 65536 + cx;
                auto found = p.grass_chunks.find(key);
                if (found == p.grass_chunks.end()) {
                    Impl::GrassChunk chunk;
                    p.grass_chunk(*p.widget_terrain, cx, cy, p.grass_vertex_data, p.grass_index_data,
                                  chunk.rank_indices, &p.distant_grass);
                    if (!p.grass_index_data.empty()) {
                        D3D11_BUFFER_DESC desc{static_cast<UINT>(p.grass_vertex_data.size() * sizeof(Vertex)),
                                               D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
                        D3D11_SUBRESOURCE_DATA data{p.grass_vertex_data.data()};
                        hr(p.device->CreateBuffer(&desc, &data, &chunk.vertices), "UploadGrassChunk");
                        // Both detail levels share one immutable buffer and one vertex stream.
                        chunk.index_count = static_cast<UINT>(p.grass_index_data.size());
                        const auto& distant = p.distant_grass.indices;
                        chunk.far_count = static_cast<UINT>(distant.size());
                        chunk.far_ranks = p.distant_grass.ranks;
                        auto& all = p.grass_index_data;
                        all.insert(all.end(), distant.begin(), distant.end());
                        desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
                        if (p.grass_vertex_data.size() <= UINT16_MAX) {
                            chunk.format = DXGI_FORMAT_R16_UINT;
                            p.compact_indices.resize(all.size());
                            std::ranges::transform(all, p.compact_indices.begin(),
                                [](auto i) { return static_cast<std::uint16_t>(i); });
                            desc.ByteWidth = static_cast<UINT>(all.size() * sizeof(std::uint16_t));
                            data.pSysMem = p.compact_indices.data();
                        } else {
                            desc.ByteWidth = static_cast<UINT>(all.size() * sizeof(std::uint32_t));
                            data.pSysMem = all.data();
                        }
                        hr(p.device->CreateBuffer(&desc, &data, &chunk.indices), "UploadGrassChunkIndices");
                        chunk.low = FLT_MAX;
                        chunk.high = -FLT_MAX;
                        for (const auto& vertex : p.grass_vertex_data) {
                            chunk.low = std::min(chunk.low, vertex.position.y);
                            chunk.high = std::max(chunk.high, vertex.position.y);
                        }
                    }
                    found = p.grass_chunks.emplace(key, std::move(chunk)).first;
                }
                const auto& chunk = found->second;
                // The box rides the land's lift (land_lift) like its tufts.
                float low = chunk.low, high = chunk.high;
                if (p.grass_lift_low < 0 || p.grass_lift_high > 0) {
                    float down = 0, up = 0;
                    const int pitch = p.grass_size() + 1;
                    for (int gy = cy * cells; gy <= std::min((cy + 1) * cells, pitch - 1); ++gy)
                        for (int gx = cx * cells; gx <= std::min((cx + 1) * cells, pitch - 1); ++gx) {
                            const float lift = p.grass_lift[static_cast<std::size_t>(gy) * pitch + gx];
                            down = std::min(down, lift);
                            up = std::max(up, lift);
                        }
                    low += down;
                    high += up;
                }
                // Frustum culling: skipped when the box (widened for wind and fill) is outside a side plane.
                bool outside = false;
                for (const auto& plane : view_planes) {
                    const float x = plane[0] >= 0 ? lx + span : lx, y = plane[1] >= 0 ? high : low,
                                z = plane[2] >= 0 ? lz + span : lz;
                    outside = outside || plane[0] * x + plane[1] * y + plane[2] * z + plane[3] < -1.5f;
                }
                if (outside)
                    continue;
                // Only tufts ranked below the thinning line at the chunk's nearest point can show.
                const float nearest = std::sqrt(nx * nx + nz * nz);
                const float keep = renderer_shared::TerrainView::grass_keep(nearest / reach);
                const bool distant = nearest >= tuning::grass_lod_distance;
                const auto& ranks = distant ? chunk.far_ranks : chunk.rank_indices;
                const UINT count = keep >= 1 ? (distant ? chunk.far_count : chunk.index_count)
                    : ranks[std::clamp(static_cast<int>(std::ceil(keep * 16)), 0, 16)];
                if (!count)
                    continue;
                // Use the existing point buffer. Zero terminates the one-based list, with three
                // slots available in the scene constants. Reject lights outside this root box and keep the
                // strongest, so passing lava balls or souls never push a big glow out for a frame.
                unsigned lights[3]{};
                float strengths[3]{};
                for (unsigned i = 0; i < c.point_options.x; ++i) {
                    const auto& light = p.point_sources[i].position_range;
                    const auto& colour = p.point_sources[i].color;
                    const float dx = light.x - std::clamp(light.x, lx, lx + span);
                    const float dy = light.y - std::clamp(light.y, low, high);
                    const float dz = light.z - std::clamp(light.z, lz, lz + span);
                    const float near_share = 1 - (dx * dx + dy * dy + dz * dz) / (light.w * light.w);
                    if (near_share <= 0)
                        continue;
                    float strength = std::max({colour.x, colour.y, colour.z}) * near_share * near_share;
                    unsigned index = i + 1;
                    for (unsigned slot = 0; slot < 3; ++slot)
                        if (strength > strengths[slot]) {
                            std::swap(strength, strengths[slot]);
                            std::swap(index, lights[slot]);
                        }
                }
                c.point_options.y = lights[0];
                c.point_options.z = lights[1];
                c.point_options.w = lights[2];
                p.stat_grass_triangles += count / 3.0;
                auto* chunk_vertices = chunk.vertices.Get();
                p.context->IASetVertexBuffers(0, 1, &chunk_vertices, &stride, &offset);
                p.context->IASetIndexBuffer(chunk.indices.Get(), chunk.format, 0);
                const Impl::Material grass{0x08000000u | 1, distant ? chunk.index_count : 0, count, nullptr};
                draw_materials({&grass, 1}, 1);
            }
        c.grass = {};
        p.shadow_recording = recording;
    };
    std::vector<Impl::SceneBatch*> shown;
    shown.reserve(p.scene.size() + p.decorations.size());
    for (auto* list : {&p.scene, &p.decorations})
        for (auto& batch : *list)
            shown.push_back(&batch);
    for (const bool souls : {false, true})
    for (auto* shown_batch : shown) {
        auto& batch = *shown_batch;
        if (souls && !grass_drawn)
            draw_grass();
        if (batch.soul != souls)
            continue;
        if ((batch.look_mode == 1 && p.remastered) || (batch.look_mode == 2 && !p.remastered))
            continue;
        exposure = p.remastered ? batch.exposure : 0;
        auto* vb = batch.vertices.Get();
        p.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        for (std::size_t i = 0; i < batch.worlds.size(); ++i) {
            if (!batch.visible.empty() && !batch.visible[i])
                continue;
            auto matrix = XMLoadFloat4x4(&batch.worlds[i]);
            if (batch.screen_oriented)
                matrix = XMMATRIX(right, up, XMVector3Normalize(direction), matrix.r[3]);
            XMStoreFloat4x4(&c.world, XMMatrixTranspose(matrix));
            const auto reveal_material = [&] {
                if (batch.reveal[i] != 1)
                    batch.reveal_blend[i] = true; // FillVertexBuffer leaves material +204 set after reveal.
                c.model_reveal = {batch.reveal_min, batch.reveal_max, batch.reveal[i],
                                  batch.reveal_blend[i] ? 1.0f : 0.0f};
            };
            if (batch.widget_field) {
                if (!p.widgets || !p.widget_terrain)
                    continue;
                const CpuTimer widget_timer{p.cpu_widgets};
                p.gpu_timer.mark(GpuTimer::foliage);
                struct Back {
                    GpuTimer& timer;
                    ~Back() { timer.mark(GpuTimer::models); }
                } back{p.gpu_timer};
                const Vec3 at{camera.position.x, camera.position.z, camera.position.y},
                           forward{std::sin(camera.yaw) * std::cos(camera.pitch),
                                   std::cos(camera.yaw) * std::cos(camera.pitch), std::sin(camera.pitch)};
                WidgetField::Extras extras{tuning::widget_range_scale,
                                                 static_cast<unsigned>(tuning::widget_copies),
                                                 tuning::widget_copy_max_height, tuning::widget_copy_spread, true,
                                                 true, tuning::widget_min_range, true, true};
                extras.samples = &batch.plant_samples;
                // Map space swaps the renderer's Y (height) and Z (map Y).
                for (int i = 0; i < 4; ++i)
                    extras.frustum[i] = {view_planes[i][0], view_planes[i][2], view_planes[i][1], view_planes[i][3]};
                const auto frame = batch.widget_field->draw(*p.widget_terrain, at, forward, p.detail.minimum,
                                                            p.widget_lights, p.remastered ? &extras : nullptr);
                p.stat_widget_vertices += static_cast<double>(frame.vertices.size());
                p.stat_widget_triangles += static_cast<double>(frame.triangles);
                if (!frame.instances.empty()) {
                    draw_flora(batch, frame);
                    continue;
                }
                if (frame.indices.empty())
                    continue;
                if (frame.vertices.size() > batch.vertex_count || frame.indices.size() > batch.index_capacity)
                    throw Error("Widget frame exceeds its placement capacity");
                D3D11_MAPPED_SUBRESOURCE mapped{};
                hr(p.context->Map(batch.vertices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "MapWidgetVertices");
                std::memcpy(mapped.pData, frame.vertices.data(), frame.vertices.size() * sizeof(Vertex));
                p.context->Unmap(batch.vertices.Get(), 0);
                hr(p.context->Map(batch.indices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "MapWidgetIndices");
                std::memcpy(mapped.pData, frame.indices.data(), frame.indices.size() * sizeof(std::uint32_t));
                p.context->Unmap(batch.indices.Get(), 0);
                p.context->IASetIndexBuffer(batch.indices.Get(), DXGI_FORMAT_R32_UINT, 0);
                c.model_reveal = {0, 0, 1, 0};
                auto lists = batch.materials;
                // Flora models are untextured and opaque, fading out blended.
                if (frame.flora)
                    lists[0].flags = 0x08000001;
                lists[0].first = 0;
                lists[0].count = frame.near_indices;
                if (lists[0].count)
                    draw_materials(lists, 1);
                lists[0].first = frame.near_indices;
                lists[0].count = static_cast<unsigned>(frame.indices.size()) - frame.near_indices;
                if (lists[0].count)
                    draw_materials(lists, 2, 0, frame.flora ? 0x08001009u : batch.widget_fade_flags);
                continue;
            }
            if (batch.mrm) {
                // MODEL::IsInView 0x1601af40: the placed box's corners in view space (_3dngn::IsInView
                // 0x18005e70) give the nearest depth and, from those in front of the near plane, a screen
                // rectangle; under 3 pixels either way the model is not drawn. The main camera passes
                // its adaptive GFXDETAILINFO (0x452c60), not MODEL's DefaultGFXDetail fallback.
                float nearest = FLT_MAX, left = FLT_MAX, top = FLT_MAX, right_edge = -FLT_MAX,
                      bottom = -FLT_MAX;
                for (unsigned corner = 0; corner < 8; ++corner) {
                    const auto local = XMVectorSet(corner & 1 ? batch.box_max.x : batch.box_min.x,
                                                   corner & 2 ? batch.box_max.y : batch.box_min.y,
                                                   corner & 4 ? batch.box_max.z : batch.box_min.z, 1);
                    const auto placed = XMVector3TransformCoord(local, matrix);
                    const float depth = XMVectorGetZ(XMVector3TransformCoord(placed, view));
                    nearest = std::min(nearest, depth);
                    if (depth < near_plane)
                        continue;
                    const auto screen = XMVector3TransformCoord(placed, view_projection);
                    const float x = (XMVectorGetX(screen) * 0.5f + 0.5f) * p.width,
                                y = (0.5f - XMVectorGetY(screen) * 0.5f) * p.height;
                    left = std::min(left, x);
                    right_edge = std::max(right_edge, x);
                    top = std::min(top, y);
                    bottom = std::max(bottom, y);
                }
                // Off screen (behind the camera, say), a model near the sun's shadowed square still casts.
                const bool on_screen = right_edge - left >= 3 && bottom - top >= 3;
                float lod_depth = nearest;
                if (!on_screen) {
                    const float dx = XMVectorGetX(matrix.r[3]) - camera.position.x,
                                dz = XMVectorGetZ(matrix.r[3]) - camera.position.z,
                                reach = tuning::shadow_range * 1.5f;
                    if (!p.shadow_recording || dx * dx + dz * dz > reach * reach)
                        continue;
                    lod_depth = std::sqrt(dx * dx + dz * dz);
                }
                const float quality = p.detail.quality(lod_depth, batch.detail_radius);
                // MRMINSTANCE::Draw 0x1601d7f0 truncates min + (max - min) x quality; UpdateLod adds each
                // frame's difference from the current count and rebuilds only when the sum reaches 16.
                const auto& geometry = *batch.mrm;
                const auto maximum = static_cast<unsigned>(geometry.frames[0].size());
                const auto target = geometry.minimum_vertices +
                                    static_cast<unsigned>((maximum - geometry.minimum_vertices) * quality);
                auto& lod = batch.lods[i];
                bool rebuild = lod.vertices == 0;
                if (!rebuild) {
                    lod.pending += static_cast<int>(target) - static_cast<int>(lod.vertices);
                    rebuild = std::abs(lod.pending) >= 16;
                }
                if (rebuild) {
                    lod.pending = 0;
                    lod.vertices = target;
                    std::vector<std::vector<std::uint32_t>> groups(lod.materials.size());
                    for (const auto face : geometry.active_faces(target)) {
                        const auto& f = geometry.faces[face];
                        groups.at(f.material)
                            .insert(groups[f.material].end(), {f.vertices[0], f.vertices[2], f.vertices[1]});
                    }
                    D3D11_MAPPED_SUBRESOURCE mapped{};
                    hr(p.context->Map(lod.indices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped),
                       "MapSceneLod");
                    auto* out = static_cast<std::uint32_t*>(mapped.pData);
                    unsigned first = 0;
                    for (std::size_t m = 0; m < groups.size(); ++m) {
                        std::ranges::copy(groups[m], out + first);
                        lod.materials[m].first = first;
                        lod.materials[m].count = static_cast<unsigned>(groups[m].size());
                        first += lod.materials[m].count;
                    }
                    p.context->Unmap(lod.indices.Get(), 0);
                }
                p.context->IASetIndexBuffer(lod.indices.Get(), DXGI_FORMAT_R32_UINT, 0);
                reveal_material();
                draw_materials(lod.materials, 0, 0, 0, batch.opacity[i], batch.texture_override.Get(), batch.grayscale,
                               !on_screen);
                continue;
            }
            p.context->IASetIndexBuffer(batch.indices.Get(), DXGI_FORMAT_R32_UINT, 0);
            reveal_material();
            const auto reach = batch.bounded ? replacement_reach(batch, matrix) : Reach{true, true};
            if (!reach.seen && !reach.shadowed)
                continue;
            const bool recording = p.shadow_recording;
            p.shadow_recording = recording && reach.shadowed;
            draw_materials(batch.materials, 0, 0, 0, batch.opacity[i], batch.texture_override.Get(), batch.grayscale,
                           !reach.seen);
            p.shadow_recording = recording;
        }
    }
    // PARTICLESYSTEM::Draw 0x16020f30: camera-aligned quads, or generator-aligned
    // quads for flag 0x40000 (0x160215c0). Keep the existing screen-particle depth gates.
    p.gpu_timer.mark(GpuTimer::effects);
    XMFLOAT3 r{}, u{}, f{};
    XMStoreFloat3(&r, right);
    XMStoreFloat3(&u, up);
    XMStoreFloat3(&f, XMVector3Normalize(direction));
    const Impl::EffectView effects{camera, r, u, f, near_plane, wireframe};
    p.draw_effects(p.particles, effects, c, true);
    // Unit HUDs draw after the remastered post-process (end), so its occlusion, grade and tone map leave them
    // as plain as the original's; they still test against this frame's depth.
    p.pending_huds.reset();
    if (!p.unit_huds.empty())
        p.pending_huds.emplace(effects, c);
}
// Effect batches with the scene pipeline bound: expanded, ordered and drawn against the bound depth.
void Renderer::Impl::draw_effects(std::span<const ParticleBatch> list, const EffectView& view, Constants& c,
                                  bool allow_soft) {
    auto& p = *this;
    const UINT stride = sizeof(Vertex), offset = 0;
    std::size_t vertices = 0, indices = 0;
    for (const auto& batch : list) {
        vertices += batch.quads.size() * 4 + batch.mesh.vertices.size();
        indices += batch.quads.size() * 6 + batch.mesh.indices.size();
    }
    if (!indices)
        return;
    const auto total = std::max(vertices, indices);
    if (total > p.particle_capacity) {
        p.particle_capacity = std::max<std::size_t>(total, p.particle_capacity * 2);
        D3D11_BUFFER_DESC vd{static_cast<UINT>(p.particle_capacity * sizeof(Vertex)), D3D11_USAGE_DYNAMIC,
                             D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE};
        hr(p.device->CreateBuffer(&vd, nullptr, &p.particle_vertices), "CreateParticleVertices");
        D3D11_BUFFER_DESC id{static_cast<UINT>(p.particle_capacity * sizeof(std::uint32_t)), D3D11_USAGE_DYNAMIC,
                             D3D11_BIND_INDEX_BUFFER, D3D11_CPU_ACCESS_WRITE};
        hr(p.device->CreateBuffer(&id, nullptr, &p.particle_indices), "CreateParticleIndices");
    }
    const auto geometry = renderer_shared::expand_particles(list, view.camera,
        {view.r.x, view.r.y, view.r.z}, {view.u.x, view.u.y, view.u.z}, {view.f.x, view.f.y, view.f.z},
        view.near_plane);
    if (geometry.indices.empty())
        return;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr(p.context->Map(p.particle_vertices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "MapParticles");
    std::memcpy(mapped.pData, geometry.vertices.data(), geometry.vertices.size() * sizeof(Vertex));
    p.context->Unmap(p.particle_vertices.Get(), 0);
    const auto& ordered_indices = geometry.indices;
    const auto& draws = geometry.ranges;
    hr(p.context->Map(p.particle_indices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "MapEffectIndices");
    std::memcpy(mapped.pData, ordered_indices.data(), ordered_indices.size() * sizeof(std::uint32_t));
    p.context->Unmap(p.particle_indices.Get(), 0);
    auto* vb = p.particle_vertices.Get();
    p.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    p.context->IASetIndexBuffer(p.particle_indices.Get(), DXGI_FORMAT_R32_UINT, 0);
    XMStoreFloat4x4(&c.world, XMMatrixIdentity());
    c.model_reveal = {};
    auto* wrap = p.model_sampler.Get();
    p.context->PSSetSamplers(0, 1, &wrap);
    // Remastered soft particles read a copy of the depth so far; the depth buffer itself stays bound.
    const bool soft = allow_soft && p.remastered && p.depth_copy;
    if (soft) {
        p.context->CopyResource(p.depth_copy.Get(), p.depth_texture.Get());
        auto* copy_view = p.depth_copy_view.Get();
        p.context->PSSetShaderResources(5, 1, &copy_view);
    }
    for (const auto& range : draws) {
        const auto flags = renderer_shared::effect_flags(range.batch->flags);
        auto* texture = static_cast<ID3D11ShaderResourceView*>(range.batch->texture);
        p.context->PSSetShaderResources(0, 1, &texture);
        c.options = {texture ? 1.0f : 0.0f, 0,
                     soft && renderer_shared::soft_particles(*range.batch, flags) ? 1.0f : 0.0f, 1};
        c.air.y = !p.remastered ? 0.0f
                  : range.batch->look == ParticleBatch::Look::lava ? 4.0f
                                                                   : static_cast<float>(range.batch->weather);
        c.material = {flags, 1, 1, 0}; // Unlit and unfogged like the sky: particle colours are final.
        p.context->UpdateSubresource(p.constants.Get(), 0, nullptr, &c, 0, 0);
        const auto mode = flags & 0x7f00;
        p.context->OMSetBlendState(mode == 0x400    ? p.darken_blend.Get()
                                   : mode == 0x1000   ? p.alpha_blend.Get()
                                   : mode == 0x2000 ? p.additive_blend.Get()
                                                    : nullptr,
                                   nullptr, 0xffffffff);
        p.context->OMSetDepthStencilState(flags & 0x04000000   ? p.depth_off.Get()
                                          : flags & 0x02000000 ? p.depth_read.Get()
                                                               : p.depth_write.Get(),
                                          0);
        p.context->RSSetState(view.wireframe ? p.wire.Get() : p.solid.Get());
        p.context->DrawIndexed(range.count, range.first, 0);
    }
    if (soft) {
        ID3D11ShaderResourceView* none = nullptr;
        p.context->PSSetShaderResources(5, 1, &none);
    }
}
// MODEL::ShowHUD quads (set_unit_huds), on the final target after the post passes and before ImGui.
void Renderer::Impl::draw_pending_huds() {
    if (!pending_huds)
        return;
    auto& [view, c] = *pending_huds;
    context->IASetInputLayout(layout.Get());
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vs.Get(), nullptr, 0);
    context->PSSetShader(ps.Get(), nullptr, 0);
    auto* cb = constants.Get();
    context->VSSetConstantBuffers(0, 1, &cb);
    ID3D11Buffer* buffers[] = {cb, tile_details.Get()};
    context->PSSetConstantBuffers(0, 2, buffers);
    draw_effects(unit_huds, view, c, false);
    pending_huds.reset();
}
unsigned Renderer::scene_detail_vertices(std::size_t model, std::size_t placement) const {
    if (model < impl_->scene_batch.size()) {
        const auto batch = impl_->scene_batch[model];
        if (batch < impl_->scene.size() && placement < impl_->scene[batch].lods.size())
            return impl_->scene[batch].lods[placement].vertices;
    }
    return 0; // No previous drawn detail yet; CheckIntercept starts with full geometry.
}
void Renderer::set_particles(std::vector<ParticleBatch> batches) {
    impl_->particles = std::move(batches);
}
void Renderer::set_unit_huds(std::vector<ParticleBatch> batches) {
    impl_->unit_huds = std::move(batches);
}
void Renderer::set_point_lights(std::span<const PointLight> lights, const Terrain& terrain) {
    auto& sources = impl_->point_sources;
    sources.clear();
    impl_->widget_lights.clear();
    const auto position = [](const PointLight& light) {
        return XMFLOAT4{light.position.x, light.position.z, light.position.y, light.outer};
    };
    const auto color = [remastered = impl_->remastered](const PointLight& light) {
        const auto c = renderer_shared::point_colour(light, remastered);
        return XMFLOAT4{c.x, c.y, c.z, 0};
    };
    for (const auto& light : lights) {
        if (!light.enabled || !(light.outer > 0) || !(light.intensity > 0))
            continue;
        impl_->widget_lights.push_back(light);
        const auto ground = static_cast<float>(terrain_true_height(terrain, light.position.x, light.position.y));
        const auto land = light.for_terrain(ground);
        sources.push_back({position(light), color(light), position(land), color(land)});
    }
}
void Renderer::Impl::post_process() {
    if (!remastered || !scene_drawn || bloom.empty())
        return;
    ID3D11ShaderResourceView* none[4]{};
    context->PSSetShaderResources(0, 4, none);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(post_vs.Get(), nullptr, 0);
    context->RSSetState(solid.Get());
    context->OMSetDepthStencilState(depth_off.Get(), 0);
    auto* sampler_state = post_sampler.Get();
    context->PSSetSamplers(0, 1, &sampler_state);
    auto* constants_buffer = post_constants.Get();
    context->PSSetConstantBuffers(0, 1, &constants_buffer);
    const auto pass = [&](ID3D11RenderTargetView* out, unsigned w, unsigned h, ID3D11PixelShader* shader,
                          ID3D11ShaderResourceView* a, ID3D11ShaderResourceView* b, const post::Constants& k,
                          ID3D11BlendState* blend) {
        context->PSSetShaderResources(0, 4, none);
        context->OMSetRenderTargets(1, &out, nullptr);
        D3D11_VIEWPORT vp{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
        context->RSSetViewports(1, &vp);
        context->UpdateSubresource(post_constants.Get(), 0, nullptr, &k, 0, 0);
        context->PSSetShader(shader, nullptr, 0);
        ID3D11ShaderResourceView* views[]{a, b, depth_view.Get(), shader == post_composite.Get() ? ao_view.Get() : nullptr};
        context->PSSetShaderResources(0, 4, views);
        context->OMSetBlendState(blend, nullptr, 0xffffffff);
        context->Draw(3, 0);
    };
    pass(bloom[0].target.Get(), bloom[0].width, bloom[0].height, post_down.Get(), hdr_view.Get(), nullptr,
         post::downsample(width, height, true), nullptr);
    for (std::size_t i = 1; i < bloom.size(); ++i)
        pass(bloom[i].target.Get(), bloom[i].width, bloom[i].height, post_down.Get(), bloom[i - 1].view.Get(),
             nullptr, post::downsample(bloom[i - 1].width, bloom[i - 1].height, false), nullptr);
    for (std::size_t i = bloom.size() - 1; i > 0; --i)
        pass(bloom[i - 1].target.Get(), bloom[i - 1].width, bloom[i - 1].height, post_up.Get(),
             bloom[i].view.Get(), nullptr, post::upsample(bloom[i].width, bloom[i].height), post_add.Get());
    pass(ao_target.Get(), width, height, post_ao.Get(), nullptr, nullptr,
         post::occlusion(width, height, view_tan[0], view_tan[1]), nullptr);
    pass(target.Get(), width, height, post_composite.Get(), hdr_view.Get(), bloom[0].view.Get(),
         post::look(scene_environment && environment ? &*environment : nullptr, static_cast<unsigned>(bloom.size()),
                    width, height, weather),
         nullptr);
    context->PSSetShaderResources(0, 4, none);
}
void Renderer::set_remastered(bool remastered) { impl_->remastered = remastered; }
// Binds ui_sampler at the start of every draw list and again after each render-state reset (which rebinds
// ImGui's sampler). The callbacks draw nothing, so the lists' vertex and index offsets are unchanged.
void Renderer::Impl::use_ui_sampler(ImDrawData& data) {
    const auto bind = [](const ImDrawList*, const ImDrawCmd* command) {
        auto* sampler = static_cast<ID3D11SamplerState*>(command->UserCallbackData);
        if (auto* state = static_cast<ImGui_ImplDX11_RenderState*>(ImGui::GetPlatformIO().Renderer_RenderState))
            state->DeviceContext->PSSetSamplers(0, 1, &sampler);
    };
    const auto reset = ImGui::GetPlatformIO().DrawCallback_ResetRenderState;
    for (auto* list : data.CmdLists) {
        if (list->CmdBuffer.empty())
            continue;
        ImVector<ImDrawCmd> commands;
        commands.reserve(list->CmdBuffer.Size + 2);
        auto sampler_command = list->CmdBuffer[0];
        sampler_command.ElemCount = 0;
        sampler_command.UserCallback = bind;
        sampler_command.UserCallbackData = ui_sampler.Get();
        commands.push_back(sampler_command);
        for (const auto& command : list->CmdBuffer) {
            commands.push_back(command);
            if (command.UserCallback && command.UserCallback == reset) {
                sampler_command.ClipRect = command.ClipRect;
                commands.push_back(sampler_command);
            }
        }
        list->CmdBuffer.swap(commands);
    }
}
void Renderer::set_foliage_contact(std::optional<Vec3> position) {
    constexpr float radius = 3.8f;
    impl_->contact = position ? XMFLOAT4{position->x, position->z, position->y, 1.f / (radius * radius)}
                             : XMFLOAT4{};
}
void Renderer::set_weather(const WeatherLook& weather) { impl_->weather = weather; }
void Renderer::end(bool vsync, const std::filesystem::path& capture_path) {
    auto& p = *impl_;
    std::optional<CpuTimer> end_timer{std::in_place, p.cpu_end};
    ++p.timed_frames;
    if (p.width && p.height) {
        p.gpu_timer.mark(GpuTimer::post);
        p.post_process();
        auto* target = p.target.Get();
        p.context->OMSetRenderTargets(1, &target, p.depth.Get());
        D3D11_VIEWPORT vp{0, 0, static_cast<float>(p.width), static_cast<float>(p.height), 0, 1};
        p.context->RSSetViewports(1, &vp);
        p.draw_pending_huds();
    }
    ImGui::Render();
    if (p.remastered)
        p.use_ui_sampler(*ImGui::GetDrawData());
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    if (!capture_path.empty())
        capture(capture_path);
    p.gpu_timer.end();
    const bool tear = !vsync && (p.swap_flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
    hr(p.swap->Present(vsync ? 1 : 0, tear ? DXGI_PRESENT_ALLOW_TEARING : 0), "Present");
    end_timer.reset();
}
RenderTimings Renderer::timings(bool reset) {
    auto& p = *impl_;
    RenderTimings t;
    t.frames = p.timed_frames;
    const double n = std::max(p.timed_frames, 1u);
    t.cpu_draw = static_cast<float>(p.cpu_draw / n);
    t.cpu_widgets = static_cast<float>(p.cpu_widgets / n);
    t.cpu_grass = static_cast<float>(p.cpu_grass / n);
    t.cpu_end = static_cast<float>(p.cpu_end / n);
    t.widget_vertices = static_cast<float>(p.stat_widget_vertices / n);
    t.widget_triangles = static_cast<float>(p.stat_widget_triangles / n);
    t.grass_vertices = static_cast<float>(p.stat_grass_vertices / n);
    t.grass_triangles = static_cast<float>(p.stat_grass_triangles / n);
    t.casters = static_cast<float>(p.caster_count / n);
    auto& g = p.gpu_timer;
    t.gpu = g.resolved > 0;
    const double m = std::max(g.resolved, 1u);
    t.gpu_other = static_cast<float>(g.sums[GpuTimer::other] / m);
    t.gpu_shadow = static_cast<float>(g.sums[GpuTimer::shadow] / m);
    t.gpu_land = static_cast<float>(g.sums[GpuTimer::land] / m);
    t.gpu_models = static_cast<float>(g.sums[GpuTimer::models] / m);
    t.gpu_foliage = static_cast<float>(g.sums[GpuTimer::foliage] / m);
    t.gpu_effects = static_cast<float>(g.sums[GpuTimer::effects] / m);
    t.gpu_post = static_cast<float>(g.sums[GpuTimer::post] / m);
    t.gpu_total = static_cast<float>(g.total / m);
    if (reset) {
        p.cpu_draw = p.cpu_widgets = p.cpu_grass = p.cpu_end = 0;
        p.stat_widget_vertices = p.stat_widget_triangles = p.stat_grass_vertices = p.stat_grass_triangles = p.caster_count = 0;
        p.timed_frames = 0;
        g.sums = {};
        g.total = 0;
        g.resolved = 0;
    }
    return t;
}
Image Renderer::frame_image() {
    auto& p = *impl_;
    ComPtr<ID3D11Texture2D> back;
    hr(p.swap->GetBuffer(0, IID_PPV_ARGS(&back)), "FrameBackbuffer");
    D3D11_TEXTURE2D_DESC d{};
    back->GetDesc(&d);
    d.BindFlags = 0;
    d.MiscFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.Usage = D3D11_USAGE_STAGING;
    ComPtr<ID3D11Texture2D> staging;
    hr(p.device->CreateTexture2D(&d, nullptr, &staging), "FrameStaging");
    p.context->CopyResource(staging.Get(), back.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr(p.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "FrameMap");
    Image image{d.Width, d.Height, std::vector<std::uint32_t>(std::size_t{d.Width} * d.Height)};
    const bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    for (unsigned y = 0; y < d.Height; ++y) {
        const auto* row = reinterpret_cast<const std::uint32_t*>(static_cast<const char*>(mapped.pData) + y * mapped.RowPitch);
        for (unsigned x = 0; x < d.Width; ++x) {
            auto v = row[x];
            if (bgra)
                v = (v & 0xff00ff00u) | ((v >> 16) & 0xff) | ((v & 0xff) << 16);
            image.rgba[std::size_t{y} * d.Width + x] = v | 0xff000000u;
        }
    }
    p.context->Unmap(staging.Get(), 0);
    return image;
}
void Renderer::capture(const std::filesystem::path& path) {
    auto& p = *impl_;
    ComPtr<ID3D11Texture2D> back;
    hr(p.swap->GetBuffer(0, IID_PPV_ARGS(&back)), "CaptureBackbuffer");
    D3D11_TEXTURE2D_DESC d{};
    back->GetDesc(&d);
    d.BindFlags = 0;
    d.MiscFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.Usage = D3D11_USAGE_STAGING;
    ComPtr<ID3D11Texture2D> staging;
    hr(p.device->CreateTexture2D(&d, nullptr, &staging), "CaptureStaging");
    p.context->CopyResource(staging.Get(), back.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr(p.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "CaptureMap");
    if (path.extension() == ".tga" || path.extension() == ".TGA") {
        // 0x40aa50 names shotNNNN.tga: uncompressed 32-bit BGRA, top-left origin.
        std::array<std::uint8_t, 18> header{};
        header[2] = 2;
        header[12] = static_cast<std::uint8_t>(d.Width), header[13] = static_cast<std::uint8_t>(d.Width >> 8);
        header[14] = static_cast<std::uint8_t>(d.Height), header[15] = static_cast<std::uint8_t>(d.Height >> 8);
        header[16] = 32;
        header[17] = 0x28;
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(header.data()), header.size());
        for (unsigned y = 0; y < d.Height; ++y)
            out.write(static_cast<const char*>(mapped.pData) + y * mapped.RowPitch, d.Width * 4);
        p.context->Unmap(staging.Get(), 0);
        if (!out)
            throw Error("Cannot write capture " + utf8(path));
        return;
    }
    BITMAPFILEHEADER file{};
    file.bfType = 0x4d42;
    file.bfOffBits = sizeof(file) + sizeof(BITMAPINFOHEADER);
    file.bfSize = file.bfOffBits + d.Width * d.Height * 4;
    BITMAPINFOHEADER info{};
    info.biSize = sizeof(info);
    info.biWidth = d.Width;
    info.biHeight = -static_cast<LONG>(d.Height);
    info.biPlanes = 1;
    info.biBitCount = 32;
    info.biCompression = BI_RGB;
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(&file), sizeof(file));
    out.write(reinterpret_cast<const char*>(&info), sizeof(info));
    for (unsigned y = 0; y < d.Height; ++y)
        out.write(static_cast<const char*>(mapped.pData) + y * mapped.RowPitch, d.Width * 4);
    p.context->Unmap(staging.Get(), 0);
    if (!out)
        throw Error("Cannot write capture " + utf8(path));
}
} // namespace sacrifice
