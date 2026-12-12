#version 460

// Engine alpha-text pixel shader, ported from the reference's D3D11 HLSL:
//
//   Texture2D<float> alphaImage : register(t0);
//   float4 pixelMain(Fragment f) : SV_TARGET {
//       return float4(f.color.rgb, f.color.a * alphaImage.Sample(imageSampler, f.uv));
//   }
//
// The font material is a one-byte linear alpha plane; its glyph coverage lands
// in the sampled red channel. The vertex colour carries the text tint.

layout (location = 0) in vec2 vUv;
layout (location = 1) in vec4 vColor;

layout (binding = 0) uniform sampler2D alphaImage;

layout (location = 0) out vec4 outColor;

void main()
{
    float coverage = texture(alphaImage, vUv).r;
    outColor = vec4(vColor.rgb, vColor.a * coverage);
}
