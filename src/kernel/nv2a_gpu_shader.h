#ifndef NV2A_GPU_SHADER_H
#define NV2A_GPU_SHADER_H

static const char nv2a_gpu_shader_source[] = R"HLSL(
cbuffer State : register(b0) {
 uint4 control; uint4 misc; uint4 stages[8]; uint4 finalInput;
 uint4 textureControl;
 float4 factors[18]; float4 fogColor; float4 viewport; float4 textureInfo[4];
 float4 bumpMatrix[4]; float4 bumpLuminance[4];
 float4 fogParameters;
 uint4 fogControl;
 float4 fogPlane;
 uint4 textureKey[4];
 float4 depthRange;
 float4 depthOffset;
 float4 shaderEyeVector;
 float4 vertexConstants[192];
 uint4 lightState;      /* x=lighting_enable, y=specular_enable, z=light_enable_mask, w=color_material */
 uint4 lightControl;    /* flags, normalization, skin mode, texgen viewer */
 float4 lightMaterial;  /* xyz=emission, w=alpha */
 float4 sceneAmbient;   /* xyz */
 float4 specularPower;  /* x=specular exponent */
 float4 lightAmbient[8];
 float4 lightDiffuse[8];
 float4 lightSpecular[8];
 float4 lightLocalPosition[8];    /* xyz=position, w=range */
 float4 lightLocalAttenuation[8]; /* xyz=constant/linear/quadratic */
 float4 lightInfiniteDirection[8];
 float4 lightInfiniteHalfVector[8];
 float4 lightSpotDirection[8];    /* xyz=direction, w=spot parameter */
 uint4 texgen[4]; uint4 textureMatrixEnable;
 uint4 windowClipControl; uint4 windowClipRects[8];
 float4 heatTransform[4];
 /* Temporal AA (nv2a_gpu_set_taa): xy the frame's jitter in clip units, z 1
    when previousConstants hold this draw's constants of the frame before.
    w: not 0, a caster drawn into the near shadow map (near_shadow), this
    many times larger and moved by xy. */
 float4 taa;
 /* The shadow map's light: r/q = x-y/q, q the distance from it (y 0: not known). */
 float4 shadowLight;
 /* level_shadow: the place in the shadow map (s/q, t/q) and the distance from
    the light (q), for a clip position's x, y and w. */
 float4 levelShadow[3];
 /* The near shadow map: its middle in the shadow map (0 to 1), and how many
    times finer it is spread (0: there is none). w: shadows by soft_shadow. */
 float4 shadowNearPart;
};
cbuffer Previous : register(b2) { float4 previousConstants[192]; };
#ifndef NV_WINDOW_CLIP_MODE
#define NV_WINDOW_CLIP_MODE windowClipControl.x
#endif
#ifdef NV_COMPILED
static const uint4 compiledStages[8]=NV_STAGE_WORDS;
static const uint4 compiledTextureSigns=NV_TEXTURE_SIGNS;
#define COMBINER_STAGES compiledStages
#define TEXTURE_SIGN(stage) compiledTextureSigns[stage]
#else
#define NV_STAGE_PROGRAM control.y
#define NV_STAGE_COUNT control.x
#define NV_COMBINER_CONTROL finalInput.z
#define NV_FINAL0 finalInput.x
#define NV_FINAL1 finalInput.y
#define COMBINER_STAGES stages
#define TEXTURE_SIGN(stage) textureKey[stage].w
#endif
#ifndef NV_W_DEPTH
#define NV_W_DEPTH (misc.y&0x10000)
#define NV_DEPTH_SEMANTIC SV_DEPTH
#endif
Texture2D image0 : register(t0); Texture2D image1 : register(t1);
Texture2D image2 : register(t2); Texture2D image3 : register(t3);
TextureCube cube0 : register(t4); TextureCube cube1 : register(t5);
TextureCube cube2 : register(t6);
Texture3D volume0 : register(t8); Texture3D volume1 : register(t9);
#ifdef NV_WATER
#define volume2 volume1
#define volume3 volume1
#else
Texture3D volume2 : register(t10);
#endif
/* See-through fade (nv2a_gpu_host_marker, nv2a_gpu.cpp). NV_SEE_THROUGH
   1 and 2: the draw (a see-through surface -- water, mist) records its pixels'
   distance where it shows, by its alpha or its colour; 3 and 4: the draw (a
   particle after them) fades where it is behind the nearest of them, its
   alpha or its colour too; 5: an opaque one (a gib) likewise, blended by it.
   Mist and falls (1 and 2) are kept apart from water (6 and 7, otherwise the
   same); 11 and 12 are 3 and 4 for the mist itself, drawn after the water:
   dimmed only by the water in front of it, by as much as that hides, as if
   the water had come after it. 8 and 9 are 3 and 4 for a particle that only
   adds light.
   Behind mist or falls a draw is blended as if it had come before them: they
   put the colour F over what is behind and let the part T of it through
   (seeThroughTint, F and T), so a colour C behind them shows as F + T * C.
   Dimming each draw instead let many puffs of a cloud add up to a solid one.
   Those borrow stage 2's and 3's cube slots, so a draw with a cube there never fades
   (its volume slot is the soft particles' fog). */
#ifndef NV_SEE_THROUGH
#define NV_SEE_THROUGH 0
#endif
#ifndef NV_SEE_FADE
#define NV_SEE_FADE 0.15
#endif
#define NV_SEE_FADES ((NV_SEE_THROUGH>=3 && NV_SEE_THROUGH<=5) || NV_SEE_THROUGH>=8)
#if NV_SEE_FADES
Texture2D<float4> seeThroughW : register(t7);
Texture2D<float4> seeThroughTint : register(t6);
#define cube3 cube1
#define cube2 cube1
#elif defined(NV_WATER)
#define cube3 cube1
#else
TextureCube cube3 : register(t7);
#endif
#ifndef NV_WATER
Texture3D volume3 : register(t11);
/* The shadow limit (shadow_limit_map, nv2a_gpu.cpp): how deep, from the
   light, the shadow of what is at a place in the shadow map goes -- to the
   first of the level's surfaces beyond it, and its thickness more. */
Texture2D<float> shadowLimit : register(t12);
Texture2D<float> shadowMap : register(t13);   /* the shadow map itself, for soft_shadow */
Texture2D<float> shadowNear : register(t14);  /* the part of it round the player, drawn finer */
Texture2D<float> shadowCasters : register(t15);   /* the farthest caster in each of shadowLimit's blocks, 1 none */
#else
/* The title's water, better than its own (water_surface): it has two
   dimensional textures in stages 0 to 2 alone, so the rest are free. */
cbuffer Water : register(b1) {
 float4 waterScreen[3];   /* the world to the target's pixels: x*w, y*w, w */
 float4 waterWorld[3];    /* and back, from those less waterScreen's w column */
 float4 waterEye;         /* w: the water's clock, seconds */
 float4 waterPart;        /* the view's first and last pixel */
 float4 waterMore;        /* x the frame's noise; y how rough; z the target's height */
};
Texture2D<float4> waterScene : register(t7);    /* the picture under the water */
Texture2D<float> waterFar : register(t11);      /* how far away that is */
Texture2D<float4> waterWaves : register(t12);   /* slope, height, the slope's square */
Texture2D<float> waterNearest : register(t13);  /* the nearest water */
Texture2D<float4> waterSky : register(t10);     /* the far world all round, as last seen */
#define shadowLimit waterNearest
#define shadowMap waterNearest
#define shadowNear waterNearest
#define shadowCasters waterNearest
#endif
SamplerState sampler0 : register(s0); SamplerState sampler1 : register(s1);
SamplerState sampler2 : register(s2); SamplerState sampler3 : register(s3);
struct Vertex {
 float4 position:POSITION; float4 diffuse:COLOR0; float4 specular:COLOR1;
 float4 tex0:TEXCOORD0; float4 tex1:TEXCOORD1; float4 tex2:TEXCOORD2; float4 tex3:TEXCOORD3;
 float fogCoordinate:FOG;
 float4 normal:NORMAL0;
 float4 weights:BLENDWEIGHT0;
};
struct Pixel {
 noperspective centroid float4 position:SV_POSITION; float4 diffuse:COLOR0; float4 specular:COLOR1;
 float4 tex0:TEXCOORD0; float4 tex1:TEXCOORD1; float4 tex2:TEXCOORD2; float4 tex3:TEXCOORD3;
 float depthW:TEXCOORD4;
 noperspective float depthZ:TEXCOORD5;
 float fog:TEXCOORD6;
 nointerpolation float depthSlope:TEXCOORD7;
 float depthClip:TEXCOORD8;
 /* Clip positions now (before jitter) and a frame ago: the motion target. */
 float4 motionNow:TEXCOORD9; float4 motionBefore:TEXCOORD10;
#ifdef NV_PIXEL_LIGHTING
 /* Per-pixel lighting: the vertex program's registers where the pixel
    shader takes over from it (pixel_lighting, nv2a_gpu.cpp). */
 centroid float4 lightCut[8]:TEXCOORD11;
#endif
};
float fog_factor(float distance) {
 if(textureControl.z==0)return 1;
 uint mode=textureControl.w;
 bool absolute=mode==0x802 || mode==0x803 || mode==0x804;
 float exceptional=mode==0x2601 || mode==0x804 || mode==0x800?1:0;
 if(isinf(distance))return exceptional;
 float factor;
 if(mode==0x2601 || mode==0x804)factor=fogParameters.x+distance*fogParameters.y-1;
 else if(mode==0x800 || mode==0x802)factor=fogParameters.x+exp2(distance*fogParameters.y*16)-1.5;
 else factor=fogParameters.x+exp2(-distance*distance*fogParameters.y*fogParameters.y*32)-1.5;
 if(absolute)factor=abs(factor);
 if(isnan(factor))factor=exceptional;
 return clamp(factor,-3.402823466e38,3.402823466e38);
}
float4 guest_multiply(float4 left,float4 right) {
 return float4(left.x==0||right.x==0?0:left.x*right.x,left.y==0||right.y==0?0:left.y*right.y,
               left.z==0||right.z==0?0:left.z*right.z,left.w==0||right.w==0?0:left.w*right.w);
}
/* The projective divide as the NV2A does it: s*(1/q), where zero times
 * anything is zero. Turok's shadow vertex program writes (0,0,0,0) for a
 * face turned from the light; that is a lookup at the map's corner with a
 * zero reference, not 0/0. */
float3 guest_project(float4 coordinate) {
 return guest_multiply(float4(coordinate.xyz,0),(1/coordinate.w).xxxx).xyz;
}
/* Without the level's surfaces: fades shadows that travel far enough downward to reach the
   next floor. The full-strength range includes the height of a standing
   guard, so its torso and legs can both cast a solid floor shadow. */
float2 balcony_shadow_gap(float3 projected) {
 float3 s=vertexConstants[144].xyz;
 float3 t=vertexConstants[145].xyz;
 float4 r=vertexConstants[146];
 float4 q=vertexConstants[147];
 float3 txq=cross(t,q.xyz);
 float determinant=dot(s,txq);
 if(!(abs(determinant)>1 && projected.z>0 && projected.z<65535))return 0;
 /* Invert S,T,Q to recover the drop in world Y per unit of light depth. */
 float down=-dot(float3(projected.xy,1),float3(txq.y,cross(q.xyz,s).y,cross(s,t).y))/determinant;
 if(!(down>=0.8 && down<=1.2))return 0;
 /* r/q = A-B/q. Recover q from r/q because the guest can scale all
    projective coordinates together when interpolating across a face. */
 float a=dot(r.xyz,q.xyz)/dot(q.xyz,q.xyz);
 float b=a*q.w-r.w;
 if(!(a>65535 && b>0))return 0;
 float lightDepth=b/(a-projected.z);
 float2 distance=min(float2(3.1,3.65)/down,float2(3.9,4.5));
 if(!(lightDepth>distance.y+0.01))return 0;
 return b*distance/(lightDepth*(lightDepth-distance));
}
/* The same: whether the caster shadowing this point reaches down to
   near the floor it is on -- a creature standing there, however tall (one
   taller than a guard had its upper body's shadow faded, see-through) --
   rather than standing on a floor above. From the shadowing texel (light
   depth casterDepth) walk down the caster in the map, a unit at a time to
   12 below and a unit to each side: any part of it within nearGap of the
   receiver's depth is standing here. The shadow map holds only casters, so
   a step that finds none of it has walked off the caster's bottom: a
   caster on a floor above, faded (and the walk ends early). */
#ifndef NV_SHADOW_GROUNDED
#define NV_SHADOW_GROUNDED 1
#endif
bool shadow_caster_grounded(float3 projected,float casterDepth,float nearGap,float maxDepth,float2 scale) {
 float4 s=vertexConstants[144],t=vertexConstants[145],r=vertexConstants[146],q=vertexConstants[147];
 float a=dot(r.xyz,q.xyz)/dot(q.xyz,q.xyz);
 float b=a*q.w-r.w;
 float qHead=b/(a-casterDepth);
 if(!(qHead>0) || !isfinite(qHead))return false;
 float3 head=float3(projected.xy*qHead,qHead);   /* s, t and q where the caster is */
 float2 size; image3.GetDimensions(size.x,size.y);
 [loop]for(uint step=1;step<=12;step++) {
  bool caster=false;
  [loop]for(uint side=0;side<5;side++) {
   float3 offset=float3(side==1?-1:side==2?1:0,-1.0*step,side==3?-1:side==4?1:0);
   float3 spot=head+float3(dot(s.xyz,offset),dot(t.xyz,offset),dot(q.xyz,offset));
   if(!(spot.z>0))continue;
   float2 uv=spot.xy/spot.z*scale;
   if(any(uv<0) || any(uv>=1))continue;
   float depth=image3.Load(int3(uv*size,0)).r*maxDepth;
   if(!(depth<maxDepth-0.5))continue;
   if(abs(projected.z-depth)<nearGap)return true;
   caster=true;
  }
  if(!caster)return false;
 }
 return false;
}
float guest_clip_w(float value) {
 if(!isfinite(value))return value;
 float magnitude=clamp(abs(value),5.421010862427522e-20,1.8446744073709552e19);
 return (asuint(value)&0x80000000u)?-magnitude:magnitude;
}
float4 fixed_matrix(float4 value,uint firstRow) {
 float4 result;
 [unroll]for(uint row=0;row<4;row++) {
  float4 products=guest_multiply(value,vertexConstants[firstRow+row]);
  result[row]=products.x+products.y+products.z+products.w;
 }
 return result;
}
float4 previous_matrix(float4 value,uint firstRow) {
 float4 result;
 [unroll]for(uint row=0;row<4;row++) {
  float4 products=guest_multiply(value,previousConstants[firstRow+row]);
  result[row]=products.x+products.y+products.z+products.w;
 }
 return result;
}
/* The fixed-function screen position with the frame before's matrices. */
float4 fixed_previous_position(Vertex input) {
 uint mode=lightControl.z;
 uint count=mode==0?1:(mode+3)/2;
 float remaining=1;
 float4 position=0;
 [unroll]for(uint slot=0;slot<4;slot++) {
  if(slot<count) {
   float weight=mode==0?1:((mode&1)!=0 && slot==count-1?remaining:input.weights[slot]);
   remaining-=weight;
   position+=previous_matrix(input.position,8+slot*8)*weight;
  }
 }
 float4 transformed=previous_matrix(mode==0?input.position:position,0);
 transformed.w=guest_clip_w(transformed.w);
 transformed.xyz/=transformed.w;
 transformed.xy+=previousConstants[59].xy;
 return transformed;
}
float4 screen_clip(float4 position) {
 float w=guest_clip_w(position.w);
 return float4((2*position.x/viewport.x-1)*w,(1-2*position.y/viewport.y)*w,0,w);
}
void fixed_eye_transform(Vertex input,out float4 position,out float3 normal) {
 uint mode=lightControl.z;
 uint count=mode==0?1:(mode+3)/2;
 float remaining=1;
 position=0; normal=0;
 [unroll]for(uint slot=0;slot<4;slot++) {
  if(slot<count) {
   float weight=mode==0?1:((mode&1)!=0 && slot==count-1?remaining:input.weights[slot]);
   remaining-=weight;
   position+=fixed_matrix(input.position,8+slot*8)*weight;
   normal+=fixed_matrix(float4(input.normal.xyz,0),12+slot*8).xyz*weight;
  }
 }
 if(lightControl.y!=0)normal=normalize(normal);
}
float4 fixed_texcoord(float4 coordinate,uint stage,float4 objectPosition,float4 eyePosition,float3 normal) {
 float3 reflected=reflect(normalize(eyePosition.xyz),normal);
 [unroll]for(uint component=0;component<4;component++) {
  uint mode=texgen[stage][component];
  if(mode==0x2400)coordinate[component]=dot(vertexConstants[64+stage*8+component],eyePosition);
  else if(mode==0x2401)coordinate[component]=dot(vertexConstants[64+stage*8+component],objectPosition);
  else if(mode==0x2402 && component<2)coordinate[component]=0.5+reflected[component]/(2*length(reflected+float3(0,0,1)));
  else if(mode==0x8511 && component<3)coordinate[component]=normal[component];
  else if(mode==0x8512 && component<3)coordinate[component]=reflected[component];
 }
 return textureMatrixEnable[stage]!=0?fixed_matrix(coordinate,68+stage*8):coordinate;
}
#ifndef NV_FIXED_TRANSFORM
#define NV_FIXED_TRANSFORM misc.z
#endif
/* previous: a vertex program's screen position with the frame before's
   constants (vs_guest), or this one's; fixed function finds its own. */
Pixel vs_core(Vertex input,float4 previous) {
 Pixel output;
#ifdef NV_PIXEL_LIGHTING
 [unroll]for(uint cut=0;cut<8;cut++)output.lightCut[cut]=0;
#endif
 float distance=fogControl.x==6?input.fogCoordinate:saturate(input.specular.a);
 if(NV_FIXED_TRANSFORM!=0) {
  if(taa.z!=0)previous=fixed_previous_position(input);
  float4 eyeSpacePosition;
  float3 eyeSpaceNormal;
  fixed_eye_transform(input,eyeSpacePosition,eyeSpaceNormal);
  if(textureControl.z!=0 && fogControl.x>=1 && fogControl.x<=3) {
   distance=fogControl.x==1?length(eyeSpacePosition.xyz):dot(fogPlane.xyz,eyeSpacePosition.xyz)+fogPlane.w;
   if(fogControl.x==3)distance=abs(distance);
  }
  input.tex0=fixed_texcoord(input.tex0,0,input.position,eyeSpacePosition,eyeSpaceNormal);
  input.tex1=fixed_texcoord(input.tex1,1,input.position,eyeSpacePosition,eyeSpaceNormal);
  input.tex2=fixed_texcoord(input.tex2,2,input.position,eyeSpacePosition,eyeSpaceNormal);
  input.tex3=fixed_texcoord(input.tex3,3,input.position,eyeSpacePosition,eyeSpaceNormal);
  float4 transformed=fixed_matrix(lightControl.z==0?input.position:eyeSpacePosition,0);
  if(lightState.x!=0) {
   float3 eyeSpacePos=eyeSpacePosition.xyz/eyeSpacePosition.w;
   bool localEye=(lightControl.x&0x10000)!=0;
   bool separateSpecular=(lightControl.x&1)!=0;
   float3 toEyeDirection=float3(0,0,0);
   if(localEye) {
    float4 eyeW=vertexConstants[56];
    toEyeDirection=normalize(eyeW.xyz/eyeW.w-eyeSpacePos);
   }
   uint emissionSrc=lightState.w&3,ambientSrc=(lightState.w>>2)&3,diffuseSrc=(lightState.w>>4)&3,specularSrc=(lightState.w>>6)&3;
   float sourceAlpha=diffuseSrc==0?lightMaterial.w:diffuseSrc==2?input.specular.a:input.diffuse.a;
   float3 ambientBase=ambientSrc==0?sceneAmbient.xyz:ambientSrc==2?input.specular.xyz:input.diffuse.xyz;
   float3 emissionBase=emissionSrc==0?sceneAmbient.xyz:emissionSrc==2?input.specular.xyz:input.diffuse.xyz;
   float3 accumDiffuse=ambientBase*lightMaterial.xyz+emissionBase;
   float3 accumSpecular=float3(0,0,0);
   [unroll]for(uint light=0;light<8;light++) {
    uint type=(lightState.z>>(light*2))&3;
    if(type==0)continue;
    float attenuation=1;
    float3 lightDirection=float3(0,0,0);
    bool contributes=true;
    if(type==2||type==3) {
     float3 toLight=lightLocalPosition[light].xyz-eyeSpacePos;
     float distanceToLight=length(toLight);
     if(distanceToLight>lightLocalPosition[light].w)contributes=false;
     else {
      lightDirection=distanceToLight>0?toLight/distanceToLight:toLight;
      float3 coefficients=lightLocalAttenuation[light].xyz;
      float denominator=coefficients.x+coefficients.y*distanceToLight+coefficients.z*distanceToLight*distanceToLight;
      attenuation=denominator!=0?1/denominator:0;
      if(type==3) {
       float4 spot=lightSpotDirection[light];
       float spotLength=length(spot.xyz);
       float inverseScale=spotLength>0?1/spotLength:0;
       float cosHalfPhi=-inverseScale*spot.w;
       float cosHalfTheta=inverseScale+cosHalfPhi;
       float spotDirDotVP=dot(spot.xyz,lightDirection);
       float rho=inverseScale*spotDirDotVP;
       if(rho<=cosHalfPhi)attenuation=0;
       else if(rho<=cosHalfTheta)attenuation*=spotDirDotVP+spot.w;
      }
     }
    } else lightDirection=normalize(lightInfiniteDirection[light].xyz);
    if(contributes && attenuation!=0) {
     float nDotVP=max(0,dot(eyeSpaceNormal,lightDirection));
     float3 halfVector=type==1 && !localEye?lightInfiniteHalfVector[light].xyz:
                        normalize(lightDirection+toEyeDirection);
     float nDotHV=max(0,dot(eyeSpaceNormal,halfVector));
     float pf=(lightState.y==0||nDotVP==0||nDotHV==0)?0:pow(nDotHV,specularPower.x);
     float3 lightAmbientTerm=lightAmbient[light].xyz*attenuation;
     float3 lightDiffuseTerm=lightDiffuse[light].xyz*attenuation*nDotVP;
     float3 lightSpecularTerm=lightSpecular[light].xyz*attenuation*pf;
     accumDiffuse+=lightAmbientTerm;
     accumDiffuse+=diffuseSrc==0?lightDiffuseTerm:diffuseSrc==1?input.diffuse.xyz*lightDiffuseTerm:input.specular.xyz*lightDiffuseTerm;
     accumSpecular+=specularSrc==0?lightSpecularTerm:specularSrc==1?input.diffuse.xyz*lightSpecularTerm:input.specular.xyz*lightSpecularTerm;
    }
   }
   if(lightState.y!=0 && !separateSpecular)accumDiffuse+=accumSpecular;
   else if(lightState.y!=0) {
    input.specular=float4(accumSpecular,input.specular.a);
   }
   input.diffuse=float4(accumDiffuse,sourceAlpha);
  }
  if(lightState.y==0)input.specular=float4(0,0,0,1);
  input.diffuse=saturate(input.diffuse); input.specular=saturate(input.specular);
  transformed.w=guest_clip_w(transformed.w);
  transformed.xyz/=transformed.w;
  transformed.xy+=vertexConstants[59].xy;
  input.position=transformed;
  if(taa.z==0)previous=transformed;
 }
 input.position.w=guest_clip_w(input.position.w);
 output.position=float4((2*input.position.x/viewport.x-1)*input.position.w,
                       (1-2*input.position.y/viewport.y)*input.position.w,
                       ((misc.y&0x10000)?0:input.position.z/viewport.z)*input.position.w,input.position.w);
 output.diffuse=input.diffuse; output.specular=input.specular;
 output.tex0=input.tex0; output.tex1=input.tex1; output.tex2=input.tex2; output.tex3=input.tex3;
 output.depthW=input.position.w;
 output.depthZ=input.position.z;
 output.depthClip=input.position.z*input.position.w;
 output.fog=fog_factor(distance);
 output.depthSlope=0;
 output.motionNow=float4(output.position.xy,0,output.position.w);
 output.motionBefore=screen_clip(previous);
 if(taa.w!=0)output.position.xy*=taa.w;
 output.position.xy+=taa.xy*output.position.w;
 return output;
}
Pixel vs_main(Vertex input) {
 return vs_core(input,input.position);
}
)HLSL" R"HLSL(
[maxvertexcount(3)]
void gs_main(triangle Pixel vertices[3],inout TriangleStream<Pixel> stream) {
 [unroll]for(uint vertex=0;vertex<3;vertex++)
  if(!all(isfinite(vertices[vertex].position)))return;
 float slope=0;
 if(depthOffset.x!=0 && (depthOffset.z!=0 || depthOffset.w!=0)) {
  float2 screenPoints[3];
  [unroll]for(uint vertex=0;vertex<3;vertex++) {
   float2 normalized=vertices[vertex].position.xy/vertices[vertex].position.w;
   screenPoints[vertex]=float2(normalized.x+1,1-normalized.y)*viewport.xy*0.5;
  }
  float3 depths=(misc.y&0x10000)?rcp(float3(vertices[0].depthW,vertices[1].depthW,vertices[2].depthW)):
                               float3(vertices[0].depthZ,vertices[1].depthZ,vertices[2].depthZ);
  float3 firstEdge=float3(screenPoints[1]-screenPoints[0],depths.y-depths.x);
  float3 secondEdge=float3(screenPoints[2]-screenPoints[0],depths.z-depths.x);
  float3 plane=cross(firstEdge,secondEdge);
  if(plane.z!=0)slope=max(abs(plane.x),abs(plane.y))/abs(plane.z);
  if(!isfinite(slope))slope=0;
 }
 /* Widescreen, a 2D draw: back to the middle 4:3 unless it reaches the
    screen's left or right edge. */
 float squeeze=1;
 if(viewport.w>0 && viewport.w<1) {
  bool edge=false;
  [unroll]for(uint vertex=0;vertex<3;vertex++)
   if(vertices[vertex].position.w!=0 && abs(vertices[vertex].position.x/vertices[vertex].position.w)>=0.98)edge=true;
  if(!edge)squeeze=viewport.w;
 }
 /* Over 1: laid out in the middle 4:3 as a whole, edges and all. */
 if(viewport.w>1)squeeze=viewport.w-1;
 /* Under -1: as between 0 and 1, but a small primitive that reaches an edge
    (a letter of a menu entry that slides in from the side) goes to the
    middle too; only a fill is carried on to the real edge. */
 if(viewport.w<-1) {
  float low=1e30,high=-1e30;
  [unroll]for(uint vertex=0;vertex<3;vertex++) {
   float x=vertices[vertex].position.w!=0?vertices[vertex].position.x/vertices[vertex].position.w:0;
   low=min(low,x);high=max(high,x);
  }
  if((low>-0.98 && high<0.98) || high-low<0.2)squeeze=-viewport.w-1;
 }
 /* Early depth: each pixel writes its own depth (finish_pixel), so the
    rasterised z is only the early depth test's, and for a pixel declared
    SV_DepthGreaterEqual it must never be above the depth written. That
    depth is the pixel's, worked out at its centre or centroid and rounded
    down; the test's is each sample's, up to a pixel away. So the triangle
    goes down by its depth change across four of the title's pixels (a
    rendered pixel is at most two), two depth units and 2^-18; with a
    vertex behind the camera or edge-on, all the way (no early rejection).
    A w-buffer's z is 0 already. */
 float lower=0;
 if(!(misc.y&0x10000)) {
  lower=1;
  if(vertices[0].position.w>0 && vertices[1].position.w>0 && vertices[2].position.w>0) {
   float3 points[3];
   [unroll]for(uint vertex=0;vertex<3;vertex++)
    points[vertex]=float3(vertices[vertex].position.xy/vertices[vertex].position.w*float2(squeeze,1)*viewport.xy*0.5,
                          vertices[vertex].position.z/vertices[vertex].position.w);
   float3 plane=cross(points[1]-points[0],points[2]-points[0]);
   float gradient=(abs(plane.x)+abs(plane.y))/abs(plane.z);
   if(plane.z!=0 && isfinite(gradient))lower=min(1,gradient*4+2/viewport.z+3.814697265625e-6);
  }
 }
 /* Negative viewport.w: a sprite placed by the view (a lens flare), squeezed
    about its own centre so it keeps its place and loses only the stretch. */
 float anchor=0;
 if(viewport.w<0 && viewport.w>-1) {
  /* The sprite's centre, the same for both triangles of its quad even when
     the quad is rotated: where its texture coordinates are mid-range, through
     this triangle's texture-to-screen mapping. Untextured: the box centre. */
  float3 x,u,v;
  float low=1e30,high=-1e30;
  squeeze=-viewport.w;
  [unroll]for(uint vertex=0;vertex<3;vertex++) {
   x[vertex]=vertices[vertex].position.w!=0?vertices[vertex].position.x/vertices[vertex].position.w:0;
   u[vertex]=vertices[vertex].tex0.x;v[vertex]=vertices[vertex].tex0.y;
   low=min(low,x[vertex]);high=max(high,x[vertex]);
  }
  anchor=(low+high)*0.5;
  float det=(u[1]-u[0])*(v[2]-v[0])-(u[2]-u[0])*(v[1]-v[0]);
  if(abs(det)>1e-8) {
   float a=((x[1]-x[0])*(v[2]-v[0])-(x[2]-x[0])*(v[1]-v[0]))/det;
   float b=((x[2]-x[0])*(u[1]-u[0])-(x[1]-x[0])*(u[2]-u[0]))/det;
   float uc=(min(u[0],min(u[1],u[2]))+max(u[0],max(u[1],u[2])))*0.5;
   float vc=(min(v[0],min(v[1],v[2]))+max(v[0],max(v[1],v[2])))*0.5;
   anchor=x[0]+a*(uc-u[0])+b*(vc-v[0]);
  }
 }
 [unroll]for(uint vertex=0;vertex<3;vertex++) {
  Pixel result=vertices[vertex];
  result.position.x=(result.position.x-anchor*result.position.w)*squeeze+anchor*result.position.w;
  result.position.z-=lower*result.position.w;
  result.depthSlope=slope;
  if(misc.w!=0) {result.diffuse=vertices[2].diffuse;result.specular=vertices[2].specular;}
  stream.Append(result);
 }
 stream.RestartStrip();
}
[maxvertexcount(2)]
void gs_lines_main(line Pixel vertices[2],inout LineStream<Pixel> stream) {
 [unroll]for(uint vertex=0;vertex<2;vertex++)
  if(!all(isfinite(vertices[vertex].position)))return;
 /* Widescreen, a 2D draw: as gs_main (outlines and frames around 2D panels). */
 float squeeze=1;
 if(viewport.w>0 && viewport.w<1) {
  bool edge=false;
  [unroll]for(uint vertex=0;vertex<2;vertex++)
   if(vertices[vertex].position.w!=0 && abs(vertices[vertex].position.x/vertices[vertex].position.w)>=0.98)edge=true;
  if(!edge)squeeze=viewport.w;
 }
 /* Over 1: laid out in the middle 4:3 as a whole, edges and all. */
 if(viewport.w>1)squeeze=viewport.w-1;
 /* Under -1: as between 0 and 1, but a small primitive that reaches an edge
    (a letter of a menu entry that slides in from the side) goes to the
    middle too; only a fill is carried on to the real edge. */
 if(viewport.w<-1) {
  float low=1e30,high=-1e30;
  [unroll]for(uint vertex=0;vertex<2;vertex++) {
   float x=vertices[vertex].position.w!=0?vertices[vertex].position.x/vertices[vertex].position.w:0;
   low=min(low,x);high=max(high,x);
  }
  if((low>-0.98 && high<0.98) || high-low<0.2)squeeze=-viewport.w-1;
 }
 float anchor=0;
 if(viewport.w<0 && viewport.w>-1) {
  /* The centre of its bounding box, which both triangles of a quad share. */
  float low=1e30,high=-1e30;
  squeeze=-viewport.w;
  [unroll]for(uint vertex=0;vertex<2;vertex++) {
   float x=vertices[vertex].position.w!=0?vertices[vertex].position.x/vertices[vertex].position.w:0;
   low=min(low,x);high=max(high,x);
  }
  anchor=(low+high)*0.5;
 }
 [unroll]for(uint vertex=0;vertex<2;vertex++) {
  Pixel result=vertices[vertex];
  result.position.x=(result.position.x-anchor*result.position.w)*squeeze+anchor*result.position.w;
  if(misc.w!=0) {result.diffuse=vertices[1].diffuse;result.specular=vertices[1].specular;}
  stream.Append(result);
 }
 stream.RestartStrip();
}
[maxvertexcount(1)]
void gs_points_main(point Pixel vertices[1],inout PointStream<Pixel> stream) {
 if(!all(isfinite(vertices[0].position)))return;
 Pixel result=vertices[0];
 if(viewport.w>0 && viewport.w<1) result.position.x*=viewport.w;
 if(viewport.w>1) result.position.x*=viewport.w-1;
 if(viewport.w<-1) result.position.x*=-viewport.w-1;
 stream.Append(result);
}
float4 mapped(float4 registers[16], uint encoded, bool alpha) {
 encoded &=255; float4 value=registers[encoded&15];
 if(encoded&16) value=value.aaaa; else if(alpha) value=value.bbbb;
 switch((encoded>>5)&7) {
 case 0:return max(value,0); case 1:return 1-saturate(value);
 case 2:return 2*max(value,0)-1; case 3:return 1-2*max(value,0);
 case 4:return max(value,0)-0.5; case 5:return 0.5-max(value,0);
 case 6:return value; default:return -value;
 }
}
float4 output_map(float4 value,uint encoded) {
 switch((encoded>>15)&7) {
 case 1:value-=0.5;break; case 2:value*=2;break; case 3:value=(value-0.5)*2;break;
 case 4:value*=4;break; case 6:value*=0.5;break;
 }
 return clamp(value,-1,1);
}
void products(float4 registers[16],uint input,uint output,bool alpha,bool select,
              out float4 ab,out float4 cd,out float4 sum) {
 ab=mapped(registers,input>>24,alpha)*mapped(registers,input>>16,alpha);
 cd=mapped(registers,input>>8,alpha)*mapped(registers,input,alpha);
 if(!alpha && (output&0x2000)) ab=dot(ab.rgb,float3(1,1,1));
 if(!alpha && (output&0x1000)) cd=dot(cd.rgb,float3(1,1,1));
 sum=(output&0x4000)?(select?cd:ab):ab+cd;
 ab=output_map(ab,output); cd=output_map(cd,output); sum=output_map(sum,output);
}
void store(inout float4 registers[16],uint output,bool alpha,float4 ab,float4 cd,float4 sum) {
 uint destinations[3]={(output>>4)&15,output&15,(output>>8)&15};
 float4 values[3]={ab,cd,sum};
 [unroll]for(uint product=0;product<3;product++) {
  uint destination=destinations[product]; if(!destination)continue;
  if(alpha) registers[destination].a=values[product].x;
  else {
   registers[destination].rgb=values[product].rgb;
   if(product<2 && (output&(product==0?0x80000:0x40000))) registers[destination].a=values[product].b;
  }
 }
}
bool compare_alpha(uint function,uint incoming,uint reference) {
 switch(function) {
 case 0x200:return false; case 0x201:return incoming<reference; case 0x202:return incoming==reference;
 case 0x203:return incoming<=reference; case 0x204:return incoming>reference; case 0x205:return incoming!=reference;
 case 0x206:return incoming>=reference; default:return true;
 }
}
/* motion: where this pixel was a frame ago, as a texture-coordinate offset
   (now minus then); written only with the motion target bound. */
struct PixelOutput { float4 color:SV_TARGET; float2 motion:SV_TARGET1; float depth:NV_DEPTH_SEMANTIC; uint coverage:SV_Coverage; };
float2 pixel_motion(Pixel input) {
 if(!(input.motionNow.w>0) || !(input.motionBefore.w>0))return 0;
 float2 motion=(input.motionNow.xy/input.motionNow.w-input.motionBefore.xy/input.motionBefore.w)*float2(0.5,-0.5);
 /* A mismatched previous draw, or a vertex close to the camera plane,
    can yield a finite displacement that overflows the FP16 motion target.
    Displacements over two screen extents have no usable history. */
 return all(isfinite(motion)) && all(abs(motion)<=2)?motion:0;
}
/* Alpha test on a multisampled target (MSAA on): an alpha-tested pixel is
   all in or all out, so grass, leaves and fences stayed as jagged as without
   MSAA. For the four ordered tests it now covers a share of the pixel's
   samples by how far its alpha is past the reference, measured in the
   alpha's own change across one pixel (its screen gradient): fully in or
   out a pixel away from the edge, a ramp across the edge. The pass/fail
   point is the original's, so with no gradient (or one sample) it is the
   original test. The samples taken are rotated per pixel so partial
   coverage does not form a fixed pattern. Its own setting
   (nv2a_gpu_set_alpha_coverage): bit 0x10000 of the alpha function
   (control.w) says it is on; off, the plain test. */
uint alpha_coverage(uint function,float alpha,float gradient,uint reference,float2 position) {
 uint samples=(function&0x10000u)?GetRenderTargetSampleCount():1u;
 function&=0xFFFFu;
 bool greater=function==0x204 || function==0x206, less=function==0x201 || function==0x203;
 if(samples<=1 || samples>16 || !(greater || less) || !(gradient>0))
  return compare_alpha(function,(uint)(alpha+0.5),reference)?0xFFFFFFFFu:0u;
 /* The original passes at a rounded alpha strictly beyond (or at) the
    reference: the edge is half way into the boundary value's step. */
 float edge=(float)reference+((function==0x204 || function==0x203)?0.5:-0.5);
 float distance=greater?alpha-edge:edge-alpha;
 float share=saturate(distance/gradient+0.5);
 uint count=(uint)(share*samples+0.5);
 if(count==0)return 0;
 if(count>=samples)return 0xFFFFFFFFu;
 uint2 pixel=(uint2)position;
 uint rotation=(pixel.x*7u+pixel.y*13u)%samples;
 uint full=(1u<<samples)-1u, mask=(1u<<count)-1u;
 return ((mask<<rotation)|(mask>>(samples-rotation)))&full;
}
void window_clip_pixel(float2 position) {
 if(NV_WINDOW_CLIP_MODE!=0) {
  float2 coordinate=position-0.5;
  bool contained=false;
  [unroll]for(uint rectangle=0;rectangle<8;rectangle++) {
   if(rectangle<windowClipControl.y)
    contained=contained || (all(coordinate>=float2(windowClipRects[rectangle].xy)) &&
                            all(coordinate<float2(windowClipRects[rectangle].zw)));
  }
  if((NV_WINDOW_CLIP_MODE==1 && !contained) || (NV_WINDOW_CLIP_MODE==2 && contained))discard;
 }
}
PixelOutput finish_pixel(float4 color,Pixel input,bool frontFacing) {
 color=saturate(color);
 /* before any discard, while the whole quad still runs */
 float alphaGradient=fwidth(color.a*255);
 window_clip_pixel(input.position.xy);
 uint coverage=0xFFFFFFFFu;
 if(control.z) {
  coverage=alpha_coverage(control.w,color.a*255,alphaGradient,misc.x,input.position.xy);
  if(coverage==0)discard;
 }
 PixelOutput output;
 output.color=color;
 output.coverage=coverage;
 output.motion=pixel_motion(input);
 /* The screen z of a pixel: the vertices' z*w and w, both interpolated
    with perspective, divided. That is the screen-linear z a noperspective
    interpolant gives, but it also holds on a triangle the driver has to
    clip (one that crosses the camera plane -- the ground at the player's
    feet -- or leaves its guard band): the values a clipper makes for a
    noperspective input at its new vertices are driver-dependent, and a
    wrong one put the triangle outside the depth range, a black hole for
    a frame (seen on an AMD RX 580). NV_DEPTH_SCREEN keeps the old way. */
#ifdef NV_DEPTH_SCREEN
 float screenZ=input.depthZ;
#else
 float screenZ=input.depthClip/input.depthW;
#endif
 float depth=NV_W_DEPTH?input.depthW:screenZ;
 if(NV_W_DEPTH && (!(depth>0) || !isfinite(depth)))depth=3.402823466e38;
 /* The depth range clips the primitive as it is; polygon offset comes
    after and is only clamped. Clipping the offset depth threw away decals
    seen at a grazing angle -- their slope term is large -- whole. */
 float clipDepth=depth;
 if(!(NV_W_DEPTH && depth==3.402823466e38) && (frontFacing?depthOffset.z:depthOffset.w)!=0) {
  float slopeOffset=0;
  if(depthOffset.x!=0) {
   slopeOffset=depthOffset.x*input.depthSlope;
   if(NV_W_DEPTH) {slopeOffset*=depth; slopeOffset*=depth;}
  }
  /* A decal pulled forward (Turok's blood and bullet holes: bias -1, scale
     -0.25) wins against its ground on the NV2A; here, flying low over it,
     patches of the ground won (Combat Flight). Its whole offset is taken
     depthRange.w times (RECOMP_DECAL_OFFSET_SCALE) with a z-buffer. */
  float decalScale=!NV_W_DEPTH && (depthOffset.y<0 || depthOffset.x<0)?depthRange.w:1;
  depth+=depthOffset.y*decalScale;
  depth+=slopeOffset*decalScale;
  if(NV_W_DEPTH && isnan(depth))depth=3.402823466e38;
 }
 if(depthRange.z==0 && (clipDepth<depthRange.x || clipDepth>depthRange.y))discard;
 depth=clamp(depth,depthRange.x,depthRange.y);
#if defined(NV_DEPTH_ENABLED) && !NV_DEPTH_ENABLED
 output.depth=0;
#else
 /* fogControl.w: an exact (float) shadow map keeps the depth unrounded */
 output.depth=(fogControl.w!=0?clamp(depth,0,viewport.z):floor(clamp(depth,0,viewport.z)))/viewport.z;
#endif
#if NV_SEE_THROUGH==1 || NV_SEE_THROUGH==2 || NV_SEE_THROUGH==6 || NV_SEE_THROUGH==7
 {
  float shown=NV_SEE_THROUGH==1 || NV_SEE_THROUGH==6?output.color.a:max(output.color.r,max(output.color.g,output.color.b));
  /* Mist: its distance in red (the least kept), how solid in alpha (built
     up). Water: its distance in green, how clear in blue (the least kept). */
  if(!(shown>=0.03) || !(input.depthW>0))discard;
#if NV_SEE_THROUGH<=2
  output.color=float4(input.depthW,65504,1,saturate(shown));
#else
  output.color=float4(65504,input.depthW,1-saturate(shown),0);
#endif
 }
#elif NV_SEE_FADES
 /* Behind the nearest see-through surface by more than a few percent of its
    distance: faded to NV_SEE_FADE, gradually across that margin and as what
    is in front gets more solid, so a waterfall's soft edge stays soft. 5: an
    opaque draw, blended by this alone (1 where nothing is in front). */
 {
  float4 front=seeThroughW.Load(int3(input.position.xy,0));
  float keep=1, behind=0;
  if(input.depthW>0 && front.g>0 && front.g<65000)
   behind=saturate((input.depthW-front.g*1.01)/(front.g*0.03+1e-3));
#if NV_SEE_THROUGH>=11
  keep=lerp(1,front.b,behind);
#else
  behind*=smoothstep(0,0.6,1-front.b);
  keep=lerp(1,NV_SEE_FADE,behind);
  if(input.depthW>0 && front.r>0 && front.r<65000) {
   float under=saturate((input.depthW-front.r*1.01)/(front.r*0.03+1e-3));
   float4 tint=seeThroughTint.Load(int3(input.position.xy,0));
   tint=lerp(float4(0,0,0,1),float4(tint.rgb,saturate(tint.a)),under);
#if NV_SEE_THROUGH==4
   tint.rgb*=output.color.a;   /* its colour is already times its alpha */
#elif NV_SEE_THROUGH>=8
   tint.rgb=0;
#endif
   output.color.rgb=output.color.rgb*tint.a+tint.rgb;
   behind=max(behind,under*smoothstep(0,0.6,front.a));   /* for NV_SEE_DEBUG */
  }
#endif
#ifdef NV_SEE_DEBUG
  /* RECOMP_SEE_THROUGH_DEBUG=1: what fades shown magenta, unfaded */
  output.color.rgb=lerp(output.color.rgb,float3(1,0,1),behind);
  keep=1;
#endif
#if NV_SEE_THROUGH==5
  output.color.a=keep;
#else
  output.color.a*=keep;
#endif
#if NV_SEE_THROUGH==4 || NV_SEE_THROUGH==9 || NV_SEE_THROUGH==12
  output.color.rgb*=keep;
#endif
 }
#endif
 return output;
}
PixelOutput ps_uncombined(Pixel input,bool frontFacing:SV_IsFrontFace) {
 return finish_pixel(input.diffuse,input,frontFacing);
}
float2 cube_plane_coordinates(float3 direction) {
 float3 magnitude=abs(direction);
 uint axis=magnitude.x>magnitude.y && magnitude.x>magnitude.z?0:
           magnitude.y>magnitude.x && magnitude.y>magnitude.z?1:2;
 float horizontal=axis==0?(direction.x>0?-direction.z:direction.z):
                  axis==1?direction.x:(direction.z>0?direction.x:-direction.x);
 float vertical=axis==1?(direction.y>0?-direction.z:direction.z):direction.y;
 return float2(horizontal,vertical)/magnitude[axis];
}
float3 dot_texture_channels(float4 color,uint mapping) {
 if(mapping==0)return color.rgb;
 if(mapping==4) {
  uint4 bytes=(uint4)(color*255);
  uint high=(bytes.a<<8)|bytes.r;
  uint low=(bytes.g<<8)|bytes.b;
  return float3(float(high)/65535,float(low)/65535,1);
 }
 float3 encoded=color.rgb*255;
 if(mapping==1)return (encoded-128)/127;
 float3 result;
 [unroll]for(uint component=0;component<3;component++) {
  float channel=encoded[component];
  if(mapping==2)result[component]=(channel>=128?channel-255.5:channel+0.5)/127.5;
  else result[component]=(channel>=128?channel-256:channel)/127;
 }
 return result;
}
float4 texture_color_sign(float4 color,uint mask) {
 if(mask&2)color.r=2*color.r-1;
 if(mask&4)color.g=2*color.g-1;
 if(mask&8)color.b=2*color.b-1;
 if(mask&1)color.a=2*color.a-1;
 return color;
}
/* Interpolate signed offsets after decoding each texel. Filtering their
 * unsigned bytes first interpolates through 128 at the 255/0 wrap, turning
 * a small left/right ripple into a full-strength jump. Gather uses the
 * source sampler's addressing but leaves these four texels unfiltered. */
float2 filtered_heat_offset(uint stage,float2 uv) {
 float4 green,blue;uint width,height;
 switch(stage) {
 case 0:green=image0.GatherGreen(sampler0,uv);blue=image0.GatherBlue(sampler0,uv);image0.GetDimensions(width,height);break;
 case 1:green=image1.GatherGreen(sampler1,uv);blue=image1.GatherBlue(sampler1,uv);image1.GetDimensions(width,height);break;
 case 2:green=image2.GatherGreen(sampler2,uv);blue=image2.GatherBlue(sampler2,uv);image2.GetDimensions(width,height);break;
 default:green=image3.GatherGreen(sampler3,uv);blue=image3.GatherBlue(sampler3,uv);image3.GetDimensions(width,height);break;
 }
 uint sign=TEXTURE_SIGN(stage);
 if(sign&4)green=2*green-1;
 else {green*=255;green=(green-256*step(128,green))/127;}
 if(sign&8)blue=2*blue-1;
 else {blue*=255;blue=(blue-256*step(128,blue))/127;}
 float2 blend=frac(uv*float2(width,height)-0.5);
 float2 bottom=lerp(float2(blue.w,green.w),float2(blue.z,green.z),blend.x);
 float2 top=lerp(float2(blue.x,green.x),float2(blue.y,green.y),blend.x);
 return lerp(bottom,top,blend.y);
}
/* The mean signed offset of the 2x2 texels around uv (gathered at their
 * shared corner): one texel of the map at half its resolution. */
float2 heat_block(uint stage,float2 uv) {
 float4 green,blue;
 switch(stage) {
 case 0:green=image0.GatherGreen(sampler0,uv);blue=image0.GatherBlue(sampler0,uv);break;
 case 1:green=image1.GatherGreen(sampler1,uv);blue=image1.GatherBlue(sampler1,uv);break;
 case 2:green=image2.GatherGreen(sampler2,uv);blue=image2.GatherBlue(sampler2,uv);break;
 default:green=image3.GatherGreen(sampler3,uv);blue=image3.GatherBlue(sampler3,uv);break;
 }
 uint sign=TEXTURE_SIGN(stage);
 if(sign&4)green=2*green-1;
 else {green*=255;green=(green-256*step(128,green))/127;}
 if(sign&8)blue=2*blue-1;
 else {blue*=255;blue=(blue-256*step(128,blue))/127;}
 return float2(dot(blue,0.25),dot(green,0.25));
}
/* Heat haze as the GameCube release draws it (its shimmer post-effect,
 * main.dol 0x800FBD90): the same distortion art, kept at 64x64 where the
 * Xbox's is 128x128, warps a full-resolution copy of the scene through an
 * indirect matrix of 0.05 x 2^1 -- 0.1 texel per offset step, at most 12.7
 * texels of the 640x480 frame. Here the Xbox map is read at half its
 * resolution (each texel the mean of a 2x2 block, bilinearly blended) and
 * scaled to that reach, as a fraction of the screen, in the direction the
 * Xbox's bump matrix gives it. */
float2 gamecube_heat_offset(uint stage,float2 uv) {
 uint width,height;
 switch(stage) {
 case 0:image0.GetDimensions(width,height);break;
 case 1:image1.GetDimensions(width,height);break;
 case 2:image2.GetDimensions(width,height);break;
 default:image3.GetDimensions(width,height);break;
 }
 float2 fine=float2(width,height),coarse=max(fine*0.5,1);
 float2 position=uv*coarse-0.5,base=floor(position),blend=position-base;
 float2 a=heat_block(stage,(base+float2(0.5,0.5))/coarse),b=heat_block(stage,(base+float2(1.5,0.5))/coarse);
 float2 c=heat_block(stage,(base+float2(0.5,1.5))/coarse),d=heat_block(stage,(base+float2(1.5,1.5))/coarse);
 return lerp(lerp(a,b,blend.x),lerp(c,d,blend.x),blend.y);
}
#ifdef NV_PIXEL_LIGHTING
void pixel_lighting(inout Pixel pixel);
#endif
#ifndef NV_SHADOW_TOLERANCE
#define NV_SHADOW_TOLERANCE 0.25
#endif
/* How much of its shadow a surface takes by the angle the light meets it at:
   place is a pixel's s/size, t/size and q in the light's measure. Down a wall
   the light runs along, the map's texels are drawn out into bands from top to
   bottom, and hardly any of that light falls on it for a shadow to take away.
   All of it from a quarter up (four times the length of what casts it), none
   under a twelfth. */
float light_grazing(float3 place) {
 if(!(shadowLight.z>0 && shadowLight.w>0))return 1;
 float3 at=float3((place.xy-0.5*place.z)/shadowLight.zw,place.z);
 float3 normal=cross(ddx(at),ddy(at));
 float size=dot(normal,normal)*dot(at,at);
 return size>0?smoothstep(0.08,0.25,abs(dot(normal,at))/sqrt(size)):1;
}
/* Whether the pixel's face is turned from the light: the camera and the light
   (at the origin of its own measure) on different sides of its plane. */
bool turned_from_light(float3 place) {
 float3 normal=cross(ddx(place),ddy(place)),camera=float3(levelShadow[0].w,levelShadow[1].w,levelShadow[2].w);
 return dot(normal,camera-place)*dot(normal,-place)<=0;
}
/* An enhanced shadow's soft edge: the sixteen texels round a place each
   compared, then weighed by a cubic spline. For a map at least four texels
   to a block of shadowLimit's. The four-tap blend the title's
   sampler asks for (level_shadow and the compare in ps_main had it) turns a
   slanting edge into steps, a texel each. 1 lit, 0 shadowed.
   part: the map's share of the shadow map (its middle, and how many times
   finer). A texel is lit past the limit of its own block of the shadow map;
   sixteen texels lie in at most four blocks. */
float soft_compare(Texture2D<float> map,float2 uv,float3 part,float reference,float beyond,float4 limits,float2 firstBlock,float2 blocks) {
 float2 size;
 map.GetDimensions(size.x,size.y);
 float2 at=((uv-part.xy)*part.z+0.5)*size-0.5,first=floor(at),f=at-first,g=1-f;
 float2 weights[4]={g*g*g/6,(4-6*f*f+3*f*f*f)/6,(4-6*g*g+3*g*g*g)/6,f*f*f/6};
 float lit=0;
 [unroll]for(uint row=0;row<4;row++)
  [unroll]for(uint column=0;column<4;column++) {
   float2 texel=clamp(first+float2(column,row)-1,0,size-1);
   float2 block=floor((((texel+0.5)/size-0.5)/part.z+part.xy)*blocks)-firstBlock;
   float limit=block.y>0.5?(block.x>0.5?limits.w:limits.z):(block.x>0.5?limits.y:limits.x);
   if(map.Load(int3(texel,0))>reference || beyond>limit)lit+=weights[column].x*weights[row].y;
  }
 return lit;
}
/* reference, beyond: of the map's whole depth. */
float soft_shadow(float2 uv,float reference,float beyond) {
 if(!all(isfinite(uv)))return 1;
 float2 size,blocks;
 shadowMap.GetDimensions(size.x,size.y); shadowLimit.GetDimensions(blocks.x,blocks.y);
 float2 firstBlock=floor((floor(uv*size-0.5)-0.5)*blocks/size);
 float4 limits;
 bool any_caster=false;
 [unroll]for(uint corner=0;corner<4;corner++) {
  int3 block=int3(clamp(firstBlock+float2(corner&1,corner>>1),0,blocks-1),0);
  limits[corner]=shadowLimit.Load(block);
  if(shadowCasters.Load(block)<1)any_caster=true;
 }
 [branch]if(!any_caster)return 1;
 /* The near map, and across the last tenth of it over to the other. */
 float near=0,lit=0;
 if(shadowNearPart.z>0) {
  float2 off=abs((uv-shadowNearPart.xy)*shadowNearPart.z);
  near=1-smoothstep(0.4,0.49,max(off.x,off.y));
 }
 [branch]if(near>0)lit=near*soft_compare(shadowNear,uv,shadowNearPart.xyz,reference,beyond,limits,firstBlock,blocks);
 [branch]if(near<1)lit+=(1-near)*soft_compare(shadowMap,uv,float3(0.5,0.5,1),reference,beyond,limits,firstBlock,blocks);
 return lit;
}
#ifdef NV_LEVEL_SHADOW
/* The shadow on a level surface whose four textures leave no stage for the
   shadow map (level_shadow_rows, nv2a_gpu.cpp): the compare the title's other
   surfaces make in stage 3 (below), at the place found from the screen's.
   1 lit, 0 shadowed. A surface turned from the light takes none, as in the
   title's terrain programs. */
float level_shadow(Pixel input) {
 float4 at=float4(input.motionNow.xy,input.motionNow.w,1);
 float3 place=float3(dot(levelShadow[0],at),dot(levelShadow[1],at),dot(levelShadow[2],at));
 float grazing=light_grazing(place);
 bool turned=turned_from_light(place);
 if(!(place.z>0) || turned)return 1;
 float2 uv=place.xy/place.z;
 if(any(uv<=0) || any(uv>=1))return 1;
 float left=shadowLight.y/place.z,depth=shadowLight.x-left;
 float reference=min(depth+max(NV_SHADOW_TOLERANCE*left*left/shadowLight.y,0.012),65534.5);
 float2 size,limitSize;
 shadowMap.GetDimensions(size.x,size.y); shadowLimit.GetDimensions(limitSize.x,limitSize.y);
 [branch]if(shadowNearPart.w!=0)return lerp(1,soft_shadow(uv,reference/65535,depth/65535),grazing);
 float2 first=floor(uv*size-0.5),blend=frac(uv*size-0.5);
 float4 lit;
 [unroll]for(uint corner=0;corner<4;corner++) {
  float2 texel=clamp(first+float2(corner&1,corner>>1),0,size-1);
  lit[corner]=shadowMap.Load(int3(texel,0))*65535>reference ||
              depth>shadowLimit.Load(int3(texel*limitSize/size,0))*65535?1:0;
 }
 return lerp(1,lerp(lerp(lit.x,lit.y,blend.x),lerp(lit.z,lit.w,blend.x),blend.y),grazing);
}
#endif
)HLSL" R"HLSL(
#ifdef NV_WATER
/* The title's water, better than its own (nv2a_gpu_set_water; water_scene in
   nv2a_gpu.cpp). 1: its own colours, clear where shallow and soft at the
   shore, with the sky on it. 2: what is under it bent by the waves and
   dimmed by its depth, and the world mirrored in it. */
float3 water_to_screen(float3 at,float one) {
 float4 p=float4(at,one);
 return float3(dot(waterScreen[0],p),dot(waterScreen[1],p),dot(waterScreen[2],p));
}
float water_far(float2 pixel) {
 return waterFar.Load(int3(clamp(pixel,waterPart.xy,waterPart.zw),0));
}
float3 water_scene_at(float2 pixel) {
 float2 size; waterScene.GetDimensions(size.x,size.y);
 float2 from=clamp(pixel,waterPart.xy+0.5,waterPart.zw+0.5)-0.5,part=frac(from);
 int3 at=int3(from,0); int2 last=int2(waterPart.zw);
 float3 a=waterScene.Load(at).rgb,b=waterScene.Load(int3(min(at.x+1,last.x),at.y,0)).rgb;
 float3 c=waterScene.Load(int3(at.x,min(at.y+1,last.y),0)).rgb,d=waterScene.Load(int3(min(at.xy+1,last),0)).rgb;
 return lerp(lerp(a,b,part.x),lerp(c,d,part.x),part.y);
}
/* The far world that way (the upper half of the sphere, folded flat), or
   `otherwise` where nobody has looked yet. */
float3 water_sky(float3 way,float3 otherwise) {
 way.y=max(way.y,0); way/=abs(way.x)+way.y+abs(way.z);
 float2 at=float2(way.x+way.z,way.x-way.z)*0.5+0.5;
 float4 seen=0;
 float2 size; waterSky.GetDimensions(size.x,size.y);
 float2 from=clamp(at*size,0.5,size-0.5)-0.5,part=frac(from); int2 pixel=int2(from);
 [unroll]for(int i=0;i<4;i++) {
  int2 step=int2(i&1,i>>1);
  seen+=waterSky.Load(int3(min(pixel+step,int2(size)-1),0))*(step.x?part.x:1-part.x)*(step.y?part.y:1-part.y);
 }
 float known=saturate(seen.a*1.5);
 return lerp(otherwise,seen.rgb/max(seen.a,1e-3),known);
}
/* The surface's slope from two sizes of the same waves going across each
   other; how much of it is too fine to see here in z. */
float3 water_slope(float2 at,float2 flow) {
 float t=waterEye.w;
 float2 turned=float2(at.x*0.8-at.y*0.6,at.x*0.6+at.y*0.8);
 float4 a=waterWaves.SampleBias(sampler3,at/9.0+float2(0.031,0.019)*t-flow*t/9,0);
 float4 b=waterWaves.SampleBias(sampler3,turned/23.0+float2(-0.011,0.017)*t,0);
 float4 c=waterWaves.SampleBias(sampler3,turned.yx/4.1+float2(0.043,-0.057)*t,0);
 float2 sa=a.rg*2-1,sb=b.rg*2-1,sc=c.rg*2-1;
 sb=float2(sb.x*0.8+sb.y*0.6,-sb.x*0.6+sb.y*0.8);
 sc=float2(sc.y*0.8+sc.x*0.6,-sc.y*0.6+sc.x*0.8);
 float lost=saturate(a.a-dot(a.rg*2-1,a.rg*2-1))+saturate(b.a-dot(b.rg*2-1,b.rg*2-1))*0.8+saturate(c.a-dot(c.rg*2-1,c.rg*2-1))*0.2;
 return float3(sa*0.45+sb*0.42+sc*0.16,lost);
}
/* What the ray from `at` meets in the picture; w: how sure. `last`: the
   last of the picture behind it on its way, for want of anything better. */
float4 water_mirror(float3 at,float3 way,float noise,inout float3 last) {
 float3 from=water_to_screen(at,1),along=water_to_screen(way,0);
 const int STEPS=28; const float REACH=90;
 float before=0; float2 passed=-1;
 [loop]for(int i=0;i<STEPS;i++) {
  float part=(i+noise)/STEPS,t=REACH*part*part*part+part*0.6+0.02;
  float3 q=from+along*t;
  if(!(q.z>0.05))break;
  float2 pixel=q.xy/q.z;
  if(any(pixel<waterPart.xy)||any(pixel>waterPart.zw+1))break;
  float there=waterFar.Load(int3(pixel,0));
  if(q.z<=there)passed=pixel;
  if(q.z>there) {
   float low=before,high=t;
   [unroll]for(int k=0;k<6;k++) {
    float middle=(low+high)*0.5; q=from+along*middle;
    if(q.z>water_far(q.xy/q.z))high=middle; else low=middle;
   }
   q=from+along*high; pixel=q.xy/q.z; there=water_far(pixel);
   /* Past it by more than a thing's thickness: behind it, not at it. */
   if(q.z-there<0.25+0.03*there+abs(along.z)*(high-low)*2) {
    float2 border=min(pixel-waterPart.xy,waterPart.zw-pixel)/waterMore.z;
    float sure=saturate(min(border.x*12,border.y*20))*saturate((REACH-high)/(REACH*0.3));
    return float4(water_scene_at(pixel),sure);
   }
  }
  before=t;
 }
 if(passed.x>=0)last=water_scene_at(passed);
 return 0;
}
/* The surface from under it. What is above shows through only within a cone
   overhead (from water, light at a lower angle than some 41 degrees does not get
   out), bent outwards; round that the surface is a mirror of the water below.
   `between`: how far it is from the surface to what is behind it. */
float3 water_from_below(float4 game,float3 body,float3 at,float3 sight,float3 normal,float between,float blur,float noise) {
 float2 pixel; float3 seen,q;
 float along=saturate(dot(sight,normal));
#if NV_WATER==2
 float mirrored=0;
 [unroll]for(int i=0;i<3;i++) {     /* evened out where the waves are too fine to see */
  float c=saturate(along+(i-1)*blur),k=1-1.777*(1-c*c),out_=sqrt(max(k,0));
  float s=(1.333*c-out_)/(1.333*c+out_),p=(1.333*out_-c)/(1.333*out_+c);
  mirrored+=k>0?(s*s+p*p)/6:1.0/3;
 }
 float leaves=sqrt(max(1-1.777*(1-along*along),0));
 float3 way=normalize(1.333*sight+(leaves-1.333*along)*normal);
 way.y=max(way.y,0.03); way=normalize(way);
#else
 float mirrored=0.75*pow(1-along,3);
 float3 way=sight+float3(normal.x,0,normal.z)*1.3; way.y=max(way.y,0.02); way=normalize(way);
#endif
 q=water_to_screen(at+way*clamp(between,0.5,80),1); pixel=q.xy/max(q.z,1e-3);
 float3 straight=water_to_screen(at,1);
 bool shown=q.z>0.05 && all(pixel>=waterPart.xy) && all(pixel<=waterPart.zw+1) && water_far(pixel)>straight.z;
 float3 behind=water_scene_at(straight.xy/straight.z);
 float2 border=min(pixel-waterPart.xy,waterPart.zw-pixel)/waterMore.z;
 seen=water_sky(way,behind);
 [branch]if(shown)seen=lerp(seen,water_scene_at(pixel),saturate(min(border.x,border.y)*12));
#if NV_WATER==2
 float3 down=reflect(sight,-normal); down.y=min(down.y,-0.03); down=normalize(down);
 float3 last=body; float4 hit=water_mirror(at-float3(0,0.02,0),down,noise,last);
 float3 mirror=lerp(lerp(body,last,0.5),hit.rgb,hit.a*0.8);
 return lerp(seen*lerp(1,body/max(max(body.r,max(body.g,body.b)),1e-3),0.35),mirror,mirrored);
#else
 return lerp(seen,game.rgb,saturate(game.a*0.55+mirrored));
#endif
}
float4 water_surface(float4 game,float4 fog,Pixel input) {
 float w=input.depthW;
 float2 pixel=input.position.xy;
 if(w>waterNearest.Load(int3(pixel,0))*1.002+0.02)discard;   /* another sheet of it is in front */
 float3 off=float3(pixel*w,w)-float3(waterScreen[0].w,waterScreen[1].w,waterScreen[2].w);
 float3 at=float3(dot(waterWorld[0].xyz,off),dot(waterWorld[1].xyz,off),dot(waterWorld[2].xyz,off));
 float3 face=normalize(cross(ddx(at),ddy(at)));
 if(face.y<0)face=-face;
 if(!(face.y>0.2)||face.y>0.985)face=float3(0,1,0);
 float3 sight=at-waterEye.xyz; float away=length(sight); sight/=max(away,1e-4);
 bool below=dot(sight,face)>0;
 float2 flow=face.xz/face.y*1.5;
 float3 slope=water_slope(at.xz,flow);
 /* Under a leaf's edge the picture's depth is the leaf's: the farthest of
    those around is the water's own. */
 float there=water_far(pixel);
 [branch]if(there<w)there=max(max(water_far(pixel+float2(1,0)),water_far(pixel-float2(1,0))),max(water_far(pixel+float2(0,1)),water_far(pixel-float2(0,1))));
 float ray=away/max(w,1e-3);                      /* along the sight, for each of w */
 float thick=max(there-w,0)*ray,deep=thick*abs(sight.y);
 float shore=saturate(deep/0.22); shore*=shore*(3-2*shore);
 float rough=waterMore.y*lerp(0.35,1,saturate(deep*1.2));
 float3 normal=normalize(face-float3(slope.x,0,slope.y)*rough);
 float3 under=water_scene_at(pixel);
#if NV_WATER==2
 /* The title's picture on it, evened out: a colour, not leaves of light. */
 float4 even=0;
 [unroll]for(int tile=0;tile<9;tile++)even+=image0.SampleLevel(sampler0,input.tex0.xy/input.tex0.w+(float2(tile%3,tile/3)+0.5)/3,2)/9;
 float3 body=lerp(fog.rgb,saturate(even.rgb*input.diffuse.rgb*1.05),fog.a);
 float noise=waterMore.x<0?0.5:frac(52.9829189*frac(dot(pixel+5.588238*waterMore.x,float2(0.06711056,0.00583715))));
#else
 float3 body=game.rgb; float noise=0;
#endif
 [branch]if(below) {
  float3 above=water_from_below(game,body,at,sight,normal,thick,sqrt(slope.z)*rough*0.5,noise);
  above*=max(1+dot(slope.xy,float2(0.6,0.8))*rough*(NV_WATER==1?1.1:0.5),0);   /* light through the waves */
  return float4(lerp(under,above,smoothstep(0,0.2,game.a)),1);
 }
#if NV_WATER==2
 /* Bent by the waves: seen where the bed would be from a slope like this. */
 float3 bed=at+sight*min(thick,6)+float3(normal.x-face.x,0,normal.z-face.z)*min(deep,2.5)*0.4;
 float3 bent=water_to_screen(bed,1);
 float2 moved=bent.xy/max(bent.z,1e-3);
 float farther=water_far(moved);
 if(bent.z>0.05 && farther>w+0.02 && all(moved>=waterPart.xy) && all(moved<=waterPart.zw+1)) {
  under=water_scene_at(moved);
  thick=max(farther-w,0)*ray;
 }
#endif
 float facing=saturate(dot(-sight,normal));
 /* Fine waves tilt every which way, so far water mirrors less than glass. */
#if NV_WATER==2
 float mirrored=0.03+0.97*pow(1-facing,4)/(1+slope.z*rough*rough*2);
#else
 float mirrored=0.02+0.98*pow(1-facing,5)/(1+slope.z*rough*rough*6);
#endif
 float3 mirror_normal=normalize(face-float3(slope.x,0,slope.y)*rough*0.55);
 float3 way=reflect(sight,mirror_normal);
 way.y=max(way.y,0.02); way=normalize(way);
#if NV_WATER==1
 float3 seen=water_sky(way,game.rgb);
#endif
#if NV_WATER==2
 float3 seen=fog.rgb;
 float3 last=game.rgb;                           /* nothing passed: the title's own */
 float4 hit=water_mirror(at+face*0.02,way,noise,last);
 seen=lerp(water_sky(way,last),hit.rgb,hit.a);
 seen=lerp(fog.rgb,seen,lerp(1,fog.a,0.5));
 /* Water takes red first; the title's own colour here is what is lost to. */
 float3 tint=body/max(max(body.r,max(body.g,body.b)),1e-3);
 float3 left=exp(-thick*0.3*(1.25-tint*0.9))*(1-0.25*game.a);
 float3 color=under*left+body*(1-left);
 color=lerp(color,seen,mirrored);
#else
 float clear=exp(-thick*0.45);
 float solid=saturate(game.a*lerp(1.15,0.35,clear));
 float3 color=lerp(under,game.rgb,solid);
 float lit=dot(slope.xy,float2(0.6,0.8))*rough;
 color*=1+lit*0.35;
 color=lerp(color,seen,mirrored*0.6);
#endif
 /* Where the title's own fades out (its shores), so does this. */
 return float4(lerp(under,color,shore*smoothstep(0,0.2,game.a)),1);
}
#endif
#ifdef NV_WATER_NEAREST
float ps_water_nearest(Pixel input):SV_TARGET {return input.depthW>0?input.depthW:60000.0;}
#endif
PixelOutput ps_main(Pixel input,bool frontFacing:SV_IsFrontFace) {
#ifdef NV_PIXEL_LIGHTING
 pixel_lighting(input);
#endif
 float4 registers[16]; [unroll]for(uint index=0;index<16;index++)registers[index]=0;
 registers[4]=input.diffuse; registers[5]=input.specular; registers[3]=float4(fogColor.rgb,saturate(input.fog));
 float4 coordinates[4]={input.tex0,input.tex1,input.tex2,input.tex3};
 float dotValues[4]={0,0,0,0};
 float hazeCoverage=1;
 [unroll]for(uint stage=0;stage<4;stage++) {
  uint mode=(NV_STAGE_PROGRAM>>(stage*5))&31;
  /* A stage with no texture reads (0,0,0,1). Not xemu's 0: Turok Evolution's
   * heat ripples (the dark matter explosion's quads take diffuse alpha times
   * an unused t1's) vanish with alpha 0, and they show on the console. */
  float4 coordinate=coordinates[stage]; float4 value=float4(0,0,0,1);
  if(mode==4)value=coordinate;
  if(mode==9 || mode==11 || mode==12 || mode==14 || mode==17 || mode==18) {
   uint sourceStage=stage==1?0:(textureControl.x>>(stage*4+8))&15;
   uint mapping=(textureControl.y>>((stage-1)*4))&15;
  dotValues[stage]=dot(coordinate.xyz,dot_texture_channels(registers[8+sourceStage],mapping));
  if(mode==11) {
   uint nextSource=(textureControl.x>>20)&15;
   uint nextMapping=(textureControl.y>>8)&15;
  dotValues[3]=dot(coordinates[3].xyz,dot_texture_channels(registers[8+nextSource],nextMapping));
  }
   if(mode==17)value=0;
  }
  if(mode==5) {
   [unroll]for(uint component=0;component<4;component++) {
    bool nonnegative=(finalInput.w&(1u<<(stage*4+component)))!=0;
    if(nonnegative?coordinate[component]>=0:coordinate[component]<0)discard;
   }
   value=0;
  }
  uint textureFlags=(uint)textureInfo[stage].w;
  float3 sampleDirection=coordinate.xyz;
  if(mode==11 || mode==12 || mode==14 || mode==18) {
   sampleDirection=float3(dotValues[1],dotValues[2],dotValues[3]);
  if(mode==12 || mode==18) {
   float3 eye=mode==18?shaderEyeVector.xyz:float3(coordinates[1].w,coordinates[2].w,coordinates[3].w);
    sampleDirection=2*sampleDirection*dot(sampleDirection,eye)/dot(sampleDirection,sampleDirection)-eye;
   }
  }
  if((mode==1 || mode==3 || mode==6 || mode==7 || mode==9 || mode==11 || mode==12 || mode==14 || mode==15 || mode==16 || mode==18) && !(textureFlags&2)) {
   float2 uv=mode==3 || mode==11 || mode==12 || mode==14 || mode==18?cube_plane_coordinates(sampleDirection):coordinate.xy/coordinate.w;
     if(mode==6 || mode==7) {
        uint sourceStage=stage==1?0:(textureControl.x>>(stage*4+8))&15;
        float2 perturbation=dot_texture_channels(registers[8+sourceStage],3).bg;
        uint sourceSign=TEXTURE_SIGN(sourceStage);
        if(sourceSign&8)perturbation.x=registers[8+sourceStage].b;
        if(sourceSign&4)perturbation.y=registers[8+sourceStage].g;
        float2 displacement=float2(dot(bumpMatrix[stage].xz,perturbation),dot(bumpMatrix[stage].yw,perturbation));
        uv=coordinate.xy+displacement;
        if(bumpLuminance[stage].z>0 && bumpLuminance[stage].w>0) {
         /* Explicit selection keeps FXC's generic shader from dynamically
          * indexing an input-signature register. */
         float4 sourceCoordinate=sourceStage==0?input.tex0:sourceStage==1?input.tex1:sourceStage==2?input.tex2:input.tex3;
         float2 particleUV=sourceCoordinate.xy;
         if(sourceCoordinate.w!=0)particleUV/=sourceCoordinate.w;
         if(textureInfo[sourceStage].z!=0)particleUV/=textureInfo[sourceStage].xy;
         if(textureFlags&65536) {
          perturbation=gamecube_heat_offset(sourceStage,particleUV);
          float4 matrixSize=abs(bumpMatrix[stage]);
          float reach=max(max(matrixSize.x,matrixSize.y),max(matrixSize.z,matrixSize.w));
          displacement=float2(dot(bumpMatrix[stage].xz,perturbation),dot(bumpMatrix[stage].yw,perturbation));
          displacement=(reach>0?displacement/reach:perturbation)*float2(12.7/640,12.7/480);
         } else {
          perturbation=filtered_heat_offset(sourceStage,particleUV);
          displacement=2*float2(dot(bumpMatrix[stage].xz,perturbation),dot(bumpMatrix[stage].yw,perturbation));
         }
         /* A rounded, feathered footprint avoids trading a hard square for
          * a soft square. Both displacement and blend vanish at its border. */
         float2 centred=particleUV*2-1;
         float coverage=1-smoothstep(0.81,1,dot(centred,centred));
         /* The combiner already applies particle alpha. Applying it again
          * hides the rocket launcher's deliberately faint barrel haze. */
         hazeCoverage*=coverage;
         if(textureInfo[stage].z!=0 && !(textureFlags&65536))displacement/=textureInfo[stage].xy;
         float2 screenUV=input.position.xy*bumpLuminance[stage].zw;
         if(textureFlags&8192) {
          float2 capturedUV=coordinate.xy;
          if(textureInfo[stage].z!=0)capturedUV/=textureInfo[stage].xy;
          float2 warpedUV=(capturedUV+displacement)*heatTransform[stage].xy+heatTransform[stage].zw;
          uv=lerp(screenUV,warpedUV,coverage);
         } else uv=screenUV+displacement*coverage;
        }
     }
   if(mode==9)uv=float2(dotValues[stage-1],dotValues[stage]);
   if(mode==15 || mode==16) {
    uint sourceStage=stage==1?0:(textureControl.x>>(stage*4+8))&15;
    uv=mode==15?registers[8+sourceStage].ar:registers[8+sourceStage].gb;
   }
   if(textureInfo[stage].z!=0 && !(bumpLuminance[stage].z>0 && bumpLuminance[stage].w>0))uv/=textureInfo[stage].xy;
  float2 gradientX=ddx(uv),gradientY=ddy(uv);
  if(textureFlags&4)uv.x=saturate(uv.x);
  if(textureFlags&8)uv.y=saturate(uv.y);
   switch(stage) {
  case 0:value=image0.SampleGrad(sampler0,uv,gradientX,gradientY);break;
  case 1:value=image1.SampleGrad(sampler1,uv,gradientX,gradientY);break;
  case 2:value=image2.SampleGrad(sampler2,uv,gradientX,gradientY);break;
  default:value=image3.SampleGrad(sampler3,uv,gradientX,gradientY);break;
   }
  }
  if((mode==1 || mode==3 || mode==11 || mode==12 || mode==14 || mode==18) && (textureFlags&2)) {
   float3 direction=mode==1?float3(1,coordinate.y/coordinate.w,-coordinate.x/coordinate.w):sampleDirection;
   switch(stage) {
  case 0:value=cube0.Sample(sampler0,direction);break;
  case 1:value=cube1.Sample(sampler1,direction);break;
  case 2:value=cube2.Sample(sampler2,direction);break;
  default:value=cube3.Sample(sampler3,direction);break;
   }
  }
  if(mode==2 && (textureFlags&64)) {
   float3 uvw=guest_project(coordinate);
   float2 uv=uvw.xy;
   if(textureInfo[stage].z!=0)uv/=textureInfo[stage].xy;
   /* 262144: a level surface (level_shadow_placed, nv2a_gpu.cpp). Its own
    * coordinate is no place in the map on a face partly turned from the
    * light, but its q is the true one's share turned to it. A placed thing
    * (a door, a pillar: stage 2) has its true place wherever it is turned.
    * Its own dark side keeps its own shadow; what comes through it from the
    * other side is ended below (turned). */
   float facing=1;
   bool turned=false;
   if((textureFlags&262144) && stage>=2) {
    float4 at=float4(input.motionNow.xy,input.motionNow.w,1);
    float3 place=float3(dot(levelShadow[0],at),dot(levelShadow[1],at),dot(levelShadow[2],at));
    float grazing=light_grazing(place),share=place.z>0?coordinate.w/place.z:0;
    turned=turned_from_light(place);
    if(stage==3) {
     facing=grazing*saturate(share);
     if(facing>0) {
      uv=place.xy/place.z;
      uvw.z=shadowLight.x-shadowLight.y/place.z;
     }
    }
    else if(abs(share-1)>0.01)turned=false;   /* not where it was taken to be */
    else if(!turned)facing=grazing;
   }
   float maxDepth=(textureFlags&128)?16777215.0:65535.0;
   float reference=clamp(uvw.z,0,maxDepth);   /* stored OP reference, as xemu does */
   uint func=(textureFlags>>8)&7;
   /* An exact (float) map resolves depth to float noise: where a body lies
    * on the ground the two meet within it, and the shadow broke up in
    * blotches. A little counts as touching -- in shadow -- for
    * GREATER/GEQUAL (lit while the stored depth is beyond the reference;
    * Turok's): NV_SHADOW_TOLERANCE of the light's units
    * (RECOMP_SHADOW_TOLERANCE, a diagnostic), or a few of the map's own
    * float steps where those are more. A light that is not known: a
    * twentieth of a 16-bit step, which was several units under a far light
    * -- surfaces that far above a creature took its shadow. */
   if((textureFlags&4096) && (func==4 || func==6)) {
    float left=shadowLight.x-uvw.z;   /* y/q */
    reference+=shadowLight.y>0 && left>0?max(NV_SHADOW_TOLERANCE*left*left/shadowLight.y,0.012):0.05;
   }
   /* At or near the end of the light's depth range (the sky, a distant
    * backdrop) the reference clamps to the map's maximum, which is also what
    * a texel no caster reached holds, so GREATER failed and the far sky
    * darkened over the map's footprint. 16384: a reference within half a
    * step of the maximum passes where nothing was drawn (a caster's texel,
    * always nearer, still shadows it). After the exact map's tolerance, or
    * the band it lifts to the maximum stays dark (a contour on the sky). */
   if((textureFlags&16384) && reference>=maxDepth-0.5 && (func==4 || func==6))reference=maxDepth-0.5;
   /* A linear filter compares the four texels of the bilinear footprint and
    * blends the results (percentage-closer filtering), as the NV2A does;
    * point sampling compares one texel. */
   /* 524288: an enhanced shadow with the level's limits (soft_shadow). */
   [branch]if(textureFlags&524288) {
    float beyond=uvw.z;
    if(turned && shadowLight.y>0 && beyond<shadowLight.x)
     beyond=min(shadowLight.x-shadowLight.y/(shadowLight.y/(shadowLight.x-beyond)+1.1),maxDepth);
    value=lerp(1,soft_shadow(uv,reference/maxDepth,beyond/maxDepth),facing);
   } else {
   float4 stored; float2 size;
   switch(stage) {
   case 0:image0.GetDimensions(size.x,size.y);stored=(textureFlags&2048)?image0.GatherRed(sampler0,uv):image0.SampleLevel(sampler0,uv,0).rrrr;break;
   case 1:image1.GetDimensions(size.x,size.y);stored=(textureFlags&2048)?image1.GatherRed(sampler1,uv):image1.SampleLevel(sampler1,uv,0).rrrr;break;
   case 2:image2.GetDimensions(size.x,size.y);stored=(textureFlags&2048)?image2.GatherRed(sampler2,uv):image2.SampleLevel(sampler2,uv,0).rrrr;break;
   default:image3.GetDimensions(size.x,size.y);stored=(textureFlags&2048)?image3.GatherRed(sampler3,uv):image3.SampleLevel(sampler3,uv,0).rrrr;break;
   }
   stored*=maxDepth;
   float4 lit;
   float2 gap=0;
   if((textureFlags&32768) && (func==4 || func==6) && coordinate.w>0)
    gap=balcony_shadow_gap(uvw);
   if(gap.y>gap.x) {
    float nearest=min(min(stored.x,stored.y),min(stored.z,stored.w));
    if(NV_SHADOW_GROUNDED && nearest<maxDepth-0.5 && uvw.z-nearest>gap.x &&
       shadow_caster_grounded(uvw,nearest,gap.x,maxDepth,textureInfo[stage].z!=0?1/textureInfo[stage].xy:float2(1,1)))gap=0;
   }
   [unroll]for(uint tap=0;tap<4;tap++) {
    float depth=stored[tap];
    lit[tap]=(func==1?depth<reference:func==2?depth==reference:func==3?depth<=reference:
              func==4?depth>reference:func==5?depth!=reference:func==6?depth>=reference:func==7)?1:0;
    if(gap.y>gap.x)lit[tap]=max(lit[tap],smoothstep(gap.x,gap.y,uvw.z-depth));
   }
   if(textureFlags&131072) {
    /* Each of the four texels against the limit of its own block. That is
     * the first surface beyond the caster and kShadowReach (1, nv2a_gpu.cpp)
     * more, for the surface itself to take the shadow. A face turned from
     * the light is never that surface: down a pillar's far side the shadow
     * on its top went on for the reach. */
    float beyond=uvw.z;
    if(turned && shadowLight.y>0 && beyond<shadowLight.x)
     beyond=min(shadowLight.x-shadowLight.y/(shadowLight.y/(shadowLight.x-beyond)+1.1),maxDepth);
    float2 limitSize;
    shadowLimit.GetDimensions(limitSize.x,limitSize.y);
    float2 first=floor(uv*size-0.5);
    bool ended=false;
    [unroll]for(uint corner=0;corner<4;corner++) {
     float2 texel=clamp(first+float2(corner==1||corner==2,corner<2),0,size-1);
     if(lit[corner]<1 && beyond>shadowLimit.Load(int3(texel*limitSize/size,0))*maxDepth) {lit[corner]=1;ended=true;}
    }
#ifdef NV_SHADOW_LIMIT_SHOW
    if(ended)discard;
#endif
   }
   float2 blend=frac(uv*size-0.5);   /* gather order: x (0,1) y (1,1) z (1,0) w (0,0) */
   if(!all(isfinite(blend)))blend=0;   /* q == 0 with a nonzero s or t */
   value=lerp(lerp(lit.w,lit.z,blend.x),lerp(lit.x,lit.y,blend.x),blend.y);
   value=lerp(1,value,facing);
   }
  }
  else if(mode==2) {
   float3 uvw=guest_project(coordinate);
   float3 gradientX=ddx(uvw),gradientY=ddy(uvw);
   if(textureFlags&4)uvw.x=saturate(uvw.x);
   if(textureFlags&8)uvw.y=saturate(uvw.y);
   if(textureFlags&32)uvw.z=saturate(uvw.z);
   switch(stage) {
   case 0:value=volume0.SampleGrad(sampler0,uvw,gradientX,gradientY);break;
   case 1:value=volume1.SampleGrad(sampler1,uvw,gradientX,gradientY);break;
   case 2:value=volume2.SampleGrad(sampler2,uvw,gradientX,gradientY);break;
   default:value=volume3.SampleGrad(sampler3,uvw,gradientX,gradientY);break;
   }
  }
    if(textureFlags&1)value.a=1;
    value=texture_color_sign(value,TEXTURE_SIGN(stage));
    if(mode==7) {
     uint sourceStage=stage==1?0:(textureControl.x>>(stage*4+8))&15;
     value*=registers[8+sourceStage].r*bumpLuminance[stage].x+bumpLuminance[stage].y;
    }
    if(mode==1 || mode==2 || mode==3 || mode==6 || mode==7 || mode==9 || mode==11 || mode==12 || mode==14 || mode==15 || mode==16 || mode==18) {
     if((textureFlags&16) && value.a==0)discard;
      uint keyMode=textureKey[stage].z;
      if(keyMode!=0) {
       uint4 channels=(uint4)(saturate(value)*255+0.5);
       uint encoded=(channels.a<<24)|(channels.r<<16)|(channels.g<<8)|channels.b;
       uint mask=textureKey[stage].y;
       if((encoded&mask)==(textureKey[stage].x&mask)) {
        if(keyMode==3)discard;
        else if(keyMode==2)value=0;
        else value.a=0;
       }
      }
    }
  registers[8+stage]=value;
 }
 registers[12].a=registers[8].a;
 [unroll]for(uint stage=0;stage<NV_STAGE_COUNT;stage++) {
  registers[1]=factors[((NV_COMBINER_CONTROL&0x1000)?stage:0)*2];
  registers[2]=factors[((NV_COMBINER_CONTROL&0x10000)?stage:0)*2+1];
  bool select=(NV_COMBINER_CONTROL&0x100)?registers[12].a>=0.5:(((uint)(saturate(registers[12].a)*255)&1)!=0);
  float4 rgbAB,rgbCD,rgbSum,alphaAB,alphaCD,alphaSum;
  products(registers,COMBINER_STAGES[stage].x,COMBINER_STAGES[stage].z,false,select,rgbAB,rgbCD,rgbSum);
  products(registers,COMBINER_STAGES[stage].y,COMBINER_STAGES[stage].w,true,select,alphaAB,alphaCD,alphaSum);
  store(registers,COMBINER_STAGES[stage].z,false,rgbAB,rgbCD,rgbSum);
  store(registers,COMBINER_STAGES[stage].w,true,alphaAB,alphaCD,alphaSum);
 }
#ifdef NV_LEVEL_SHADOW
 registers[12].rgb*=0.5+0.5*level_shadow(input);   /* half the light, as the title's own */
#endif
 registers[1]=factors[16];registers[2]=factors[17];
 float4 specular=registers[5],temporary=registers[12];
 if(NV_FINAL1&0x40)specular=1-specular;
 if(NV_FINAL1&0x20)temporary=1-temporary;
 registers[14]=specular+temporary; if(NV_FINAL1&0x80)registers[14]=saturate(registers[14]);
 registers[15]=mapped(registers,NV_FINAL1>>24,false)*mapped(registers,NV_FINAL1>>16,false);
 registers[14].a=0;registers[15].a=0;
 if(NV_FINAL0==0 && NV_FINAL1==0) {
  float4 result=registers[NV_STAGE_COUNT?12:4];result.a*=hazeCoverage;
  return finish_pixel(result,input,frontFacing);
 }
 float4 aa=mapped(registers,NV_FINAL0>>24,false);
 float4 result=aa*mapped(registers,NV_FINAL0>>16,false)+(1-aa)*mapped(registers,NV_FINAL0>>8,false)+mapped(registers,NV_FINAL0,false);
 result.a=mapped(registers,NV_FINAL1>>8,true).x; result=saturate(result);
 result.a*=hazeCoverage;
#ifdef NV_WATER
 result=water_surface(result,registers[3],input);
#endif
 return finish_pixel(result,input,frontFacing);
}
)HLSL";

#endif
