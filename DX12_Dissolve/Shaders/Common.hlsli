// =============================================================================
// Common.hlsli
//   頂点シェーダー / ピクセルシェーダーで共有する定義
// =============================================================================

// C++ 側の ObjectConstants と同じレイアウト (16 バイト境界でパッキング)
cbuffer ObjectConstants : register(b0)
{
    float4x4 gWorld;        // ワールド行列
    float4x4 gViewProj;     // ビュー * プロジェクション行列
    float4   gBaseColor;    // 敵の本体色
    float4   gEdgeColor;    // 消え際の発光色 (rgb) と強さ (a)
    float3   gLightDir;     // 平行光源の向き (光が進む方向)
    float    gThreshold;    // ディゾルブのしきい値 (これよりノイズが小さい部分は描画しない)
    float3   gCameraPos;    // カメラ位置 (ワールド座標)
    float    gEdgeWidth;    // 発光させる境界の幅 (ノイズ値の差)
    float2   gNoiseTiling;  // ノイズテクスチャの繰り返し回数
    float    gTime;         // 経過時間 [秒]
    float    gPadding;
};

struct VSInput
{
    float3 position : POSITION;
    float3 normal   : NORMAL;
    float2 uv       : TEXCOORD0;
};

struct PSInput
{
    float4 position : SV_Position;
    float3 worldPos : TEXCOORD0;
    float3 normal   : TEXCOORD1;
    float2 uv       : TEXCOORD2;
};
