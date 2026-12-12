#version 460

// Engine opaque-colour pixel shader, ported from the reference's D3D11 HLSL:
//
//   Texture2D<float4> colorImage : register(t2);
//   float4 colorMain(Fragment f) : SV_TARGET {
//       return colorImage.Sample(imageSampler, f.uv) * f.color;
//   }
//
// The texture is decoded to RGBA8 by the observer; the vertex colour is the
// material tint (white for the opaque background/UI material).

layout (location = 0) in vec2 vUv;
layout (location = 1) in vec4 vColor;

layout (binding = 0) uniform sampler2D colorImage;

layout (location = 0) out vec4 outColor;

void main()
{
    outColor = texture(colorImage, vUv) * vColor;
}
