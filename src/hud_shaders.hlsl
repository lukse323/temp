// D3D11 vertex and pixel shaders for the FPS overlay (drawn with D3D11 rather than Direct2D so RivaTuner Statistics
// Server continues to detect D3D11 and render its overlay). Each glyph is a pixel-aligned quad sampled 1:1 from a
// premultiplied-alpha font atlas using point filtering and ONE / INV_SRC_ALPHA blending.
// hud_shaders.h is compiled from this file with Windows SDK fxc:
//   fxc /nologo /T vs_4_0 /E VS /Vn g_hudVSCode /Fh hud_shaders_vs.tmp hud_shaders.hlsl
//   fxc /nologo /T ps_4_0 /E PS /Vn g_hudPSCode /Fh hud_shaders_ps.tmp hud_shaders.hlsl
struct VSIn { float2 pos : POSITION; float2 uv : TEXCOORD0; };
struct PSIn { float4 pos : SV_Position; float2 uv : TEXCOORD0; };

PSIn VS(VSIn i) {
    PSIn o;
    o.pos = float4(i.pos, 0.0f, 1.0f);
    o.uv = i.uv;
    return o;
}

Texture2D atlas : register(t0);
SamplerState pointClamp : register(s0);

float4 PS(PSIn i) : SV_Target {
    return atlas.Sample(pointClamp, i.uv);
}
