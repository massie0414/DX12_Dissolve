// =============================================================================
// DissolveVS.hlsl
//   頂点をワールド空間・クリップ空間へ変換するだけのシンプルな頂点シェーダー
// =============================================================================
#include "Common.hlsli"

PSInput main(VSInput input)
{
    PSInput output;

    float4 worldPos = mul(float4(input.position, 1.0f), gWorld);
    output.position = mul(worldPos, gViewProj);
    output.worldPos = worldPos.xyz;

    // 均一スケールのみ使用しているので、ワールド行列の回転部分で法線を変換してよい
    output.normal = mul(input.normal, (float3x3)gWorld);
    output.uv     = input.uv;

    return output;
}
