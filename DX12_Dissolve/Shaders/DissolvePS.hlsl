// =============================================================================
// DissolvePS.hlsl
//   ディゾルブ (Dissolve) エフェクトのピクセルシェーダー
//
//   1. ノイズテクスチャから 0～1 の値を読む
//   2. ノイズ値 < しきい値 のピクセルは clip() で捨てる (= 穴が開く)
//   3. しきい値を時間で動かすと、ノイズの模様に沿ってまだらに消えていく
//   4. ノイズ値がしきい値に近い (境界付近の) ピクセルを発光色で塗ると、
//      消え際が光って見える
// =============================================================================
#include "Common.hlsli"

Texture2D    gNoiseTexture : register(t0);
SamplerState gSampler      : register(s0);

float4 main(PSInput input, bool isFrontFace : SV_IsFrontFace) : SV_Target
{
    // -------------------------------------------------------------------------
    // ディゾルブ判定
    // -------------------------------------------------------------------------
    float noise = gNoiseTexture.Sample(gSampler, input.uv * gNoiseTiling).r;

    // しきい値との差。負なら「もう消えた部分」
    float diff = noise - gThreshold;

    // diff < 0 のピクセルを破棄する
    clip(diff);

    // -------------------------------------------------------------------------
    // 通常のライティング (ランバート + ブリン・フォン + リムライト)
    // -------------------------------------------------------------------------
    // 穴から裏面 (内側) が見えるので、裏面は法線を反転して扱う
    float3 N = normalize(input.normal) * (isFrontFace ? 1.0f : -1.0f);
    float3 L = normalize(-gLightDir);
    float3 V = normalize(gCameraPos - input.worldPos);
    float3 H = normalize(L + V);

    float  diffuse  = saturate(dot(N, L));
    float  specular = pow(saturate(dot(N, H)), 32.0f) * 0.35f;
    float  rim      = pow(1.0f - saturate(dot(N, V)), 3.0f) * 0.4f;

    float3 color = gBaseColor.rgb * (0.2f + diffuse * 0.8f)
                 + specular
                 + gBaseColor.rgb * rim;

    // 内側は少し暗くして「中身が見えている」感を出す
    if (!isFrontFace)
    {
        color *= 0.35f;
    }

    // -------------------------------------------------------------------------
    // 消え際の発光
    // -------------------------------------------------------------------------
    // edge : 境界ちょうど (diff = 0) で 1、diff >= gEdgeWidth で 0
    float edge = 1.0f - saturate(diff / max(gEdgeWidth, 1e-4f));

    // 境界に近いほど白く (高温っぽく)、外側ほど発光色そのものに
    float3 glowColor = lerp(gEdgeColor.rgb, float3(1.0f, 1.0f, 0.95f), edge * edge * edge);
    glowColor *= gEdgeColor.a;

    // ちらつきを少し加えて炎っぽさを出す
    float flicker = 0.85f + 0.15f * sin(gTime * 30.0f + noise * 50.0f);

    color = lerp(color, glowColor * flicker, smoothstep(0.0f, 0.35f, edge));

    return float4(color, 1.0f);
}
