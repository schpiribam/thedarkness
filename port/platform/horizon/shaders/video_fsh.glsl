#version 460

// Engine YUV intro-video pixel shader, ported from the reference's D3D11 HLSL
// (renderer/d3d11/engine_preview.cpp, videoMain):
//
//   Texture2D<float>  alphaImage  : register(t0);   // Y plane
//   Texture2D<float2> chromaImage : register(t1);   // chroma plane
//   float y = alphaImage.Sample(imageSampler, f.uv);
//   float2 uv = chromaImage.Sample(imageSampler, f.uv).yx - 0.5;
//   float3 rgb = y * 1.164 - 0.073035294117647058823529411764044;
//   rgb += float3(1.596 * uv.y, -0.391 * uv.x - 0.813 * uv.y, 2.018 * uv.x);
//   return float4(saturate(rgb * f.color.rgb), 0);
//
// The captured decoder plane has BE A8L8 bytes V,U; the observer preserves those
// physical bytes in an RG8 texture, so `.yx` selects logical U,V. The shader
// deliberately writes alpha 0: the video material uses ONE/ZERO blend.

layout (location = 0) in vec2 vUv;
layout (location = 1) in vec4 vColor;

layout (binding = 0) uniform sampler2D lumaImage;
layout (binding = 1) uniform sampler2D chromaImage;

layout (location = 0) out vec4 outColor;

void main()
{
    float y = texture(lumaImage, vUv).r;
    vec2 uv = texture(chromaImage, vUv).yx - 0.5;
    vec3 rgb = vec3(y * 1.164 - 0.073035294117647058823529411764044);
    rgb += vec3(1.596 * uv.y, -0.391 * uv.x - 0.813 * uv.y, 2.018 * uv.x);
    outColor = vec4(clamp(rgb * vColor.rgb, 0.0, 1.0), 0.0);
}
