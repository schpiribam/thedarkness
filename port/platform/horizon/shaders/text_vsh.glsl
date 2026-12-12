#version 460

// Engine simple-mesh vertex shader, ported from the reference's D3D11 HLSL
// (renderer/d3d11/engine_preview.cpp):
//
//   cbuffer Transform : register(b0) { row_major float4x4 projection; };
//   Fragment vertexMain(Input v) {
//       Fragment o;
//       o.position = mul(float4(v.position, 1), projection);
//       o.uv = v.uv; o.color = v.color; return o;
//   }
//
// The guest keeps the projection row-major. A GLSL mat4 stored in std140 takes
// the same bytes column by column, so loading the guest matrix unchanged makes
// `projection * vec4(pos, 1)` reproduce `mul(vec4(pos, 1), projection)` exactly.

layout (location = 0) in vec3 inPosition;
layout (location = 1) in vec2 inUv;
layout (location = 2) in vec4 inColor;

layout (location = 0) out vec2 vUv;
layout (location = 1) out vec4 vColor;

layout (std140, binding = 0) uniform Transform
{
    mat4 projection;
} u;

void main()
{
    gl_Position = u.projection * vec4(inPosition, 1.0);
    vUv = inUv;
    vColor = inColor;
}
