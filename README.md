# DX12_Dissolve

DirectX 12 で **ディゾルブ (Dissolve) エフェクト** を実装したサンプルです。
敵に見立てたトーラス（ドーナツ型）が、ノイズの模様に沿ってまだらに消え、消え際が光ります。

![screenshot](docs/screenshot.png)

## ディゾルブの仕組み

ピクセルシェーダー（[DissolvePS.hlsl](DX12_Dissolve/Shaders/DissolvePS.hlsl)）で次の処理をしています。

1. **ノイズを読む**
   ノイズテクスチャから 0～1 の値 `noise` を取得します。
2. **しきい値と比較して描画する部分を決める**
   `diff = noise - threshold` が負のピクセルは `clip()` で破棄します。
   ノイズが小さい場所から順に穴が開いていきます。
3. **しきい値を時間で動かす**
   CPU 側（`ThresholdFromPhase()`）で `threshold` を時間とともに変化させます。
   ノイズの模様に沿って、敵が **まだらに消えていき**、その後まだらに再出現します。
4. **境界付近を別の色にする**
   `diff` が `edgeWidth` 未満のピクセル（もうすぐ消える部分）を発光色で塗ります。
   境界ちょうどほど白っぽくすることで、**消え際が光って** 見えます。

```hlsl
float noise = gNoiseTexture.Sample(gSampler, input.uv * gNoiseTiling).r;
float diff  = noise - gThreshold;
clip(diff);                                           // しきい値未満は描画しない

float edge = 1.0f - saturate(diff / gEdgeWidth);      // 境界で 1、離れると 0
color = lerp(color, glowColor, smoothstep(0.0f, 0.35f, edge));
```

### しきい値のアニメーション（1 周期 5 秒）

| 区間 (周期に対する割合) | 状態 |
| --- | --- |
| 0% – 20%  | 表示されたまま |
| 20% – 60% | まだらに消えていく（境界が光る） |
| 60% – 75% | 完全に消えている |
| 75% – 100% | まだらに再出現する |

3 体の敵はタイミングと発光色（オレンジ / シアン / マゼンタ）をずらしてあります。

### その他の実装ポイント

- **ノイズテクスチャ** は起動時に CPU で生成しています（タイル可能な fBm バリューノイズ, 256×256, `R8_UNORM`）。
  格子座標を周期で割った余りでハッシュするため、繰り返し貼っても継ぎ目が出ません。
- **トーラス** は UV が両方向にループするので、タイル可能なノイズと相性が良い形状です。
- 穴から内側が見えるように **両面描画**（カリングなし）にし、裏面は `SV_IsFrontFace` で法線を反転して暗めに描いています。
- HLSL は **ビルド時に fxc でコンパイル**（Shader Model 5.1）し、バイトコードをヘッダーとして exe に埋め込んでいます。実行時にシェーダーファイルは不要です。
- 外部ライブラリ（d3dx12.h など）は使っていません。

## 操作方法

| キー | 動作 |
| --- | --- |
| `Space` | アニメーションの一時停止 / 再開 |
| `↑` / `↓` | 発光する境界の幅を増減 |
| `←` / `→` | ノイズの細かさ（タイリング）を増減 |
| `Esc` | 終了 |

ウィンドウタイトルに各敵の現在のしきい値・境界の幅・タイリングが表示されます。

## 動作環境

- Windows 10 / 11 (x64)
- DirectX 12 対応 GPU（Feature Level 11_0 以上。見つからない場合は WARP で動作）
- **Visual Studio 2026**（「C++ によるデスクトップ開発」ワークロード, プラットフォームツールセット v145）
- Windows 10/11 SDK

## ビルド方法

### Visual Studio 2026

1. `DX12_Dissolve.sln` を開く
2. 構成を `Debug` または `Release`、プラットフォームを `x64` にする
3. `F5` でビルド & 実行

### コマンドライン

```powershell
& "C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe" DX12_Dissolve.sln /p:Configuration=Release /p:Platform=x64
```

実行ファイルは `bin\x64\<構成>\DX12_Dissolve.exe` に出力されます。

## ファイル構成

```
DX12_Dissolve.sln
DX12_Dissolve/
  DX12_Dissolve.vcxproj         プロジェクト (v145 / x64)
  Main.cpp                      ウィンドウ作成, D3D12 初期化, ノイズ生成, メッシュ生成, 描画
  Shaders/
    Common.hlsli                定数バッファ・入出力構造体の共通定義
    DissolveVS.hlsl             頂点シェーダー
    DissolvePS.hlsl             ディゾルブ処理を行うピクセルシェーダー
docs/
  screenshot.png
```
