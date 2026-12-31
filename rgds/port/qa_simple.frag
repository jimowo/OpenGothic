#version 450

layout(location = 0) out vec4 outDiffuse;
layout(location = 1) out uint outNormal;

void main() {
  outDiffuse = vec4(0.5, 0.5, 0.5, 0.0);
  outNormal  = 0u;
  }
