// Dear ImGui Direct3D 11 vertex and pixel shaders (from deps/imgui/backends/imgui_impl_dx11.cpp).
//
// Precompiled with Microsoft's HLSL compiler for vs_4_0_level_9_1 / ps_4_0_level_9_1
// into imgui_impl_dx11_shaders.h so the Windows exe needs no D3DCOMPILER_XX.dll at runtime
// and runs on every Direct3D 11 feature level from 9_1 through 11_0+.
//
// Equivalent Microsoft fxc.exe commands:
//   fxc /T vs_4_0_level_9_1 /E VSMain /O3 /Ges /Vn g_imgui_dx11_vs_blob /Fh imgui_dx11_vs.h imgui_impl_dx11_shaders.hlsl
//   fxc /T ps_4_0_level_9_1 /E PSMain /O3 /Ges /Vn g_imgui_dx11_ps_blob /Fh imgui_dx11_ps.h imgui_impl_dx11_shaders.hlsl

cbuffer vertexBuffer : register(b0)
{
    float4x4 ProjectionMatrix;
};

struct VS_INPUT
{
    float2 pos : POSITION;
    float4 col : COLOR0;
    float2 uv  : TEXCOORD0;
};

struct PS_INPUT
{
    float4 pos : SV_POSITION;
    float4 col : COLOR0;
    float2 uv  : TEXCOORD0;
};

PS_INPUT VSMain(VS_INPUT input)
{
    PS_INPUT output;
    output.pos = mul(ProjectionMatrix, float4(input.pos.xy, 0.f, 1.f));
    output.col = input.col;
    output.uv  = input.uv;
    return output;
}

sampler sampler0;
Texture2D texture0;

float4 PSMain(PS_INPUT input) : SV_Target
{
    float4 out_col = input.col * texture0.Sample(sampler0, input.uv);
    return out_col;
}
