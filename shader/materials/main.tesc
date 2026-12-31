#version 450
#extension GL_ARB_separate_shader_objects : enable
#extension GL_GOOGLE_include_directive : enable

layout(vertices = 3) out;

#include "materials_common.glsl"

in gl_PerVertex {
  vec4 gl_Position;
  } gl_in[gl_MaxPatchVertices];

layout(location = 0) in  flat uint bucketIdIn[];
layout(location = 1) in  Varyings  shInp[];

layout(location = 0) out flat uint bucketId[];
layout(location = 1) out Varyings  shOut[];

#if defined(QA_EDGE)
layout(binding = 14) uniform sampler2D sceneDepth;
#endif

#if defined(QA_CLIP) || defined(QA_EDGE)
// Include every interpolated vertex and the full displacement from the
// normalized Gerstner wave weights. Leave uncertain patches on the GPU.
bool hidden(vec4 a, vec4 b, vec4 c) {
  const mat4 m = scene.viewProject;
  float amplitude = max(bucket[bucketIdIn[0]].waveMaxAmplitude,bucket[0].waveMaxAmplitude);
  float r = max(10.0,0.5*amplitude)+1.0;
  vec4 pad = r*sqrt(m[0]*m[0]+m[1]*m[1]+m[2]*m[2])+vec4(0.1);
  vec4 lo = min(min(a,b),c)-pad;
  vec4 hi = max(max(a,b),c)+pad;
  vec3 delta = vec3(m[0].w-m[0].z,m[1].w-m[1].z,m[2].w-m[2].z);
  float gap = max(max(a.w-a.z,b.w-b.z),c.w-c.z)+r*length(delta)+0.1;
  if(hi.w<0.0 || hi.z<0.0 || gap<0.0 || lo.x>hi.w || hi.x < -hi.w || lo.y>hi.w || hi.y < -hi.w)
    return true;
#if defined(QA_EDGE)
  if(lo.w<=1.0)
    return false;
  // Use the current render target. Include one pixel on each edge.
  ivec2 size = scene.screenRes;
  vec2 lower = min(lo.xy/lo.w,lo.xy/hi.w)*0.5+0.5;
  vec2 upper = max(hi.xy/lo.w,hi.xy/hi.w)*0.5+0.5;
  ivec2 start = ivec2(clamp(lower*vec2(size)-1.0,vec2(0),vec2(size-1)));
  ivec2 end   = ivec2(clamp(upper*vec2(size)+1.0,vec2(0),vec2(size-1)));
  ivec2 span  = end-start+1;
  if(span.x*span.y>4096)
    return false;
  // Bound 1-z/w directly, since z and w move together under displacement.
  float nearest = 1.0-max(0.0,gap)/lo.w-0.00001;
  for(int y=start.y; y<=end.y; ++y)
    for(int x=start.x; x<=end.x; ++x)
      if(!(texelFetch(sceneDepth,ivec2(x,y),0).x<nearest))
        return false;
  return true;
#else
  return false;
#endif
  }
#endif

const int MAX_INNER = 16;
const int MAX_OUTER = 16;

float tessFactor(vec3 a, vec3 b) {
  float l = length(a-b)+0.5;
  return l*MAX_OUTER+1;
  }

float tessInnerFactor(vec2 a, vec2 b, vec2 c) {
  a -= c;
  b -= c;
  float z = a.x*b.y - b.x*a.y;
  return (abs(z)+0.5)*MAX_INNER;
  }

float tessFactor(in vec4 a, in vec4 b) {
  return tessFactor(a.xyz/a.w, b.xyz/b.w);
  }

float tessInnerFactor(in vec4 a, in vec4 b, in vec4 c) {
  return tessInnerFactor(a.xy/a.w, b.xy/b.w, c.xy/c.w);
  }

void main() {
  if(gl_InvocationID==0) {
    vec4 pos0 = gl_in[0].gl_Position;
    vec4 pos1 = gl_in[1].gl_Position;
    vec4 pos2 = gl_in[2].gl_Position;

#if defined(QA_CLIP) || defined(QA_EDGE)
    if(hidden(pos0,pos1,pos2)) {
      gl_TessLevelInner[0] = 0.0;
      gl_TessLevelOuter[0] = 0.0;
      gl_TessLevelOuter[1] = 0.0;
      gl_TessLevelOuter[2] = 0.0;
      } else
#endif
    {
    gl_TessLevelInner[0] = tessInnerFactor(pos0,pos1,pos2);

    gl_TessLevelOuter[0] = tessFactor(pos1,pos2);
    gl_TessLevelOuter[1] = tessFactor(pos0,pos2);
    gl_TessLevelOuter[2] = tessFactor(pos0,pos1);
    }
    }

  bucketId[gl_InvocationID]           = bucketIdIn[gl_InvocationID];

  gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;
  shOut[gl_InvocationID]              = shInp[gl_InvocationID];
  }
