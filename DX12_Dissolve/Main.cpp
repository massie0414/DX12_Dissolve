// =============================================================================
// DX12_Dissolve
//   DirectX 12 によるディゾルブ (Dissolve) エフェクトのサンプル
//
//   - ノイズテクスチャの値としきい値を比較し、描画するピクセルを決める
//   - しきい値を時間で動かすことで、敵 (トーラス) がまだらに消えていく
//   - しきい値付近 (境界) を別の色で塗ることで、消え際が光る
//
//   操作:
//     Space      : アニメーションの一時停止 / 再開
//     ↑ / ↓      : 発光する境界の幅を増減
//     ← / →      : ノイズの細かさ (タイリング) を増減
//     Esc        : 終了
// =============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <DirectXMath.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

// FxCompile (ビルド時のシェーダーコンパイル) が生成するヘッダー
#include "DissolveVS.h"
#include "DissolvePS.h"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;
using namespace DirectX;

namespace
{
// -----------------------------------------------------------------------------
// 定数
// -----------------------------------------------------------------------------
constexpr UINT        kFrameCount  = 2;      // バックバッファ数
constexpr UINT        kWidth       = 1280;
constexpr UINT        kHeight      = 720;
constexpr UINT        kEnemyCount  = 3;      // 画面に並べる敵の数
constexpr UINT        kNoiseSize   = 256;    // ノイズテクスチャの解像度
constexpr DXGI_FORMAT kBackBufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT kDepthFormat      = DXGI_FORMAT_D32_FLOAT;
constexpr float       kCycleSeconds     = 5.0f; // 消えて現れるまでの 1 周期

// -----------------------------------------------------------------------------
// データ構造
// -----------------------------------------------------------------------------
struct Vertex
{
    XMFLOAT3 position;
    XMFLOAT3 normal;
    XMFLOAT2 uv;
};

// 定数バッファは 256 バイト境界に揃える必要がある
#pragma warning(push)
#pragma warning(disable : 4324) // alignas によるパディングは意図通り
struct alignas(256) ObjectConstants
{
    XMFLOAT4X4 world;
    XMFLOAT4X4 viewProj;
    XMFLOAT4   baseColor;
    XMFLOAT4   edgeColor;   // rgb = 発光色, a = 強さ
    XMFLOAT3   lightDir;
    float      threshold;
    XMFLOAT3   cameraPos;
    float      edgeWidth;
    XMFLOAT2   noiseTiling;
    float      time;
    float      padding;
};
#pragma warning(pop)
static_assert(sizeof(ObjectConstants) % 256 == 0, "CB size must be a multiple of 256");

struct Enemy
{
    XMFLOAT3 position;
    XMFLOAT4 baseColor;
    XMFLOAT4 edgeColor;
    float    phaseOffset;   // しきい値アニメーションの開始タイミングをずらす
    float    threshold;     // 現在のしきい値 (表示用に保持)
};

// -----------------------------------------------------------------------------
// エラーチェック
// -----------------------------------------------------------------------------
void ThrowIfFailed(HRESULT hr, const char* what)
{
    if (FAILED(hr))
    {
        char msg[256];
        std::snprintf(msg, sizeof(msg), "%s failed (HRESULT = 0x%08X)", what, static_cast<unsigned>(hr));
        throw std::runtime_error(msg);
    }
}

// -----------------------------------------------------------------------------
// d3dx12.h を使わないための小さなヘルパー
// -----------------------------------------------------------------------------
D3D12_HEAP_PROPERTIES HeapProps(D3D12_HEAP_TYPE type)
{
    D3D12_HEAP_PROPERTIES props = {};
    props.Type                 = type;
    props.CPUPageProperty      = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    props.CreationNodeMask     = 1;
    props.VisibleNodeMask      = 1;
    return props;
}

D3D12_RESOURCE_DESC BufferDesc(UINT64 size)
{
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width            = size;
    desc.Height           = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels        = 1;
    desc.Format           = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return desc;
}

D3D12_RESOURCE_DESC Texture2DDesc(DXGI_FORMAT format, UINT width, UINT height, D3D12_RESOURCE_FLAGS flags)
{
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width            = width;
    desc.Height           = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels        = 1;
    desc.Format           = format;
    desc.SampleDesc.Count = 1;
    desc.Layout           = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags            = flags;
    return desc;
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource   = resource;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter  = after;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return barrier;
}

// -----------------------------------------------------------------------------
// タイル可能な fBm バリューノイズを生成 (0～255)
//   格子の座標を周期で割った余りでハッシュするので、上下左右がシームレスにつながる。
//   → テクスチャを繰り返し貼っても継ぎ目が出ない
// -----------------------------------------------------------------------------
float Hash2D(int x, int y, uint32_t seed)
{
    uint32_t h = static_cast<uint32_t>(x) * 374761393u + static_cast<uint32_t>(y) * 668265263u + seed * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    h ^= h >> 16;
    return static_cast<float>(h & 0xFFFFFFu) / static_cast<float>(0xFFFFFFu);
}

std::vector<uint8_t> GenerateTileableNoise(UINT size)
{
    std::vector<float> values(size * size, 0.0f);

    float amplitude = 1.0f;
    int   period    = 4;                // 最初のオクターブの格子数
    for (int octave = 0; octave < 6; ++octave)
    {
        for (UINT y = 0; y < size; ++y)
        {
            for (UINT x = 0; x < size; ++x)
            {
                const float fx = static_cast<float>(x) * period / size;
                const float fy = static_cast<float>(y) * period / size;
                const int   ix = static_cast<int>(fx);
                const int   iy = static_cast<int>(fy);
                float tx = fx - ix;
                float ty = fy - iy;
                // スムーズステップ補間
                tx = tx * tx * (3.0f - 2.0f * tx);
                ty = ty * ty * (3.0f - 2.0f * ty);

                const int x0 = ix % period, x1 = (ix + 1) % period;
                const int y0 = iy % period, y1 = (iy + 1) % period;
                const uint32_t seed = static_cast<uint32_t>(octave + 1);

                const float a = Hash2D(x0, y0, seed);
                const float b = Hash2D(x1, y0, seed);
                const float c = Hash2D(x0, y1, seed);
                const float d = Hash2D(x1, y1, seed);
                const float v = (a + (b - a) * tx) + ((c + (d - c) * tx) - (a + (b - a) * tx)) * ty;

                values[y * size + x] += v * amplitude;
            }
        }
        amplitude *= 0.5f;
        period    *= 2;
    }

    // 0～1 に正規化 (しきい値 0→1 の変化で全体がちょうど消えるように)
    const auto [minIt, maxIt] = std::minmax_element(values.begin(), values.end());
    const float minV = *minIt;
    const float range = std::max(*maxIt - minV, 1e-6f);

    std::vector<uint8_t> pixels(size * size);
    for (size_t i = 0; i < values.size(); ++i)
    {
        pixels[i] = static_cast<uint8_t>(std::clamp((values[i] - minV) / range, 0.0f, 1.0f) * 255.0f + 0.5f);
    }
    return pixels;
}

// -----------------------------------------------------------------------------
// トーラス (ドーナツ) メッシュを生成
//   UV が両方向にループするので、タイル可能なノイズと相性が良い
// -----------------------------------------------------------------------------
void CreateTorus(float majorRadius, float minorRadius, UINT segU, UINT segV,
                 std::vector<Vertex>& vertices, std::vector<uint16_t>& indices)
{
    vertices.clear();
    indices.clear();

    for (UINT i = 0; i <= segU; ++i)
    {
        const float u     = static_cast<float>(i) / segU;
        const float theta = u * XM_2PI;
        const float ct = std::cos(theta), st = std::sin(theta);

        for (UINT j = 0; j <= segV; ++j)
        {
            const float v   = static_cast<float>(j) / segV;
            const float phi = v * XM_2PI;
            const float cp = std::cos(phi), sp = std::sin(phi);

            const XMFLOAT3 normal(cp * ct, sp, cp * st);
            Vertex vtx;
            vtx.position = XMFLOAT3(ct * majorRadius + normal.x * minorRadius,
                                    normal.y * minorRadius,
                                    st * majorRadius + normal.z * minorRadius);
            vtx.normal = normal;
            vtx.uv     = XMFLOAT2(u, v);
            vertices.push_back(vtx);
        }
    }

    // D3D の既定では時計回りが表面 (左手系)
    for (UINT i = 0; i < segU; ++i)
    {
        for (UINT j = 0; j < segV; ++j)
        {
            const uint16_t a = static_cast<uint16_t>(i * (segV + 1) + j);
            const uint16_t b = static_cast<uint16_t>((i + 1) * (segV + 1) + j);
            indices.insert(indices.end(), { a, static_cast<uint16_t>(a + 1), b });
            indices.insert(indices.end(), { static_cast<uint16_t>(a + 1), static_cast<uint16_t>(b + 1), b });
        }
    }
}

// -----------------------------------------------------------------------------
// しきい値アニメーション
//   phase (0～1) に対して
//     0.00-0.20 : 表示されたまま
//     0.20-0.60 : まだらに消えていく
//     0.60-0.75 : 完全に消えている
//     0.75-1.00 : まだらに再出現する
// -----------------------------------------------------------------------------
float ThresholdFromPhase(float phase, float edgeWidth)
{
    // lo : 発光帯すら出ない値 (完全に表示)、hi : ノイズ最大値を超える値 (完全に消滅)
    const float lo = -edgeWidth - 0.01f;
    const float hi = 1.01f;

    auto smooth = [](float t) { return t * t * (3.0f - 2.0f * t); };

    if (phase < 0.20f) return lo;
    if (phase < 0.60f) return lo + (hi - lo) * smooth((phase - 0.20f) / 0.40f);
    if (phase < 0.75f) return hi;
    return hi + (lo - hi) * smooth((phase - 0.75f) / 0.25f);
}

// =============================================================================
// アプリケーション本体
// =============================================================================
class DissolveApp
{
public:
    void Initialize(HWND hwnd);
    void Update();
    void Render();
    void Shutdown();
    void OnKeyDown(WPARAM key);

private:
    void CreateDeviceAndSwapChain();
    void CreateDescriptorHeapsAndTargets();
    void CreatePipeline();
    void CreateMeshAndBuffers();
    void CreateNoiseTexture();
    void ExecuteAndWait();
    void WaitForGpu();
    void UpdateTitle();

    HWND m_hwnd = nullptr;

    ComPtr<IDXGIFactory6>             m_factory;
    ComPtr<ID3D12Device>              m_device;
    ComPtr<ID3D12CommandQueue>        m_commandQueue;
    ComPtr<IDXGISwapChain3>           m_swapChain;
    ComPtr<ID3D12CommandAllocator>    m_commandAllocator;
    ComPtr<ID3D12GraphicsCommandList> m_commandList;

    ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
    ComPtr<ID3D12DescriptorHeap> m_dsvHeap;
    ComPtr<ID3D12DescriptorHeap> m_srvHeap;
    UINT                         m_rtvDescriptorSize = 0;
    ComPtr<ID3D12Resource>       m_renderTargets[kFrameCount];
    ComPtr<ID3D12Resource>       m_depthBuffer;
    UINT                         m_frameIndex = 0;

    ComPtr<ID3D12RootSignature> m_rootSignature;
    ComPtr<ID3D12PipelineState> m_pipelineState;

    ComPtr<ID3D12Resource>   m_vertexBuffer;
    ComPtr<ID3D12Resource>   m_indexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_vbView = {};
    D3D12_INDEX_BUFFER_VIEW  m_ibView = {};
    UINT                     m_indexCount = 0;

    ComPtr<ID3D12Resource> m_constantBuffer;
    ObjectConstants*       m_mappedConstants = nullptr;

    ComPtr<ID3D12Resource> m_noiseTexture;

    ComPtr<ID3D12Fence> m_fence;
    UINT64              m_fenceValue = 0;
    HANDLE              m_fenceEvent = nullptr;

    D3D12_VIEWPORT m_viewport = {};
    D3D12_RECT     m_scissor  = {};

    // アニメーション / パラメータ
    Enemy         m_enemies[kEnemyCount] = {};
    LARGE_INTEGER m_qpcFrequency = {};
    LARGE_INTEGER m_qpcLast      = {};
    float         m_time         = 0.0f;   // 一時停止中は進まない
    float         m_wallTime     = 0.0f;   // タイトル更新用
    float         m_lastTitleTime = -1.0f;
    bool          m_paused       = false;
    float         m_edgeWidth    = 0.10f;
    float         m_noiseTiling  = 2.0f;
};

void DissolveApp::Initialize(HWND hwnd)
{
    m_hwnd = hwnd;

    m_viewport = { 0.0f, 0.0f, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.0f, 1.0f };
    m_scissor  = { 0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight) };

    CreateDeviceAndSwapChain();
    CreateDescriptorHeapsAndTargets();
    CreatePipeline();

    ThrowIfFailed(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_commandAllocator)),
                  "CreateCommandAllocator");
    ThrowIfFailed(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_commandAllocator.Get(),
                                              m_pipelineState.Get(), IID_PPV_ARGS(&m_commandList)),
                  "CreateCommandList");

    ThrowIfFailed(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)), "CreateFence");
    m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!m_fenceEvent) ThrowIfFailed(HRESULT_FROM_WIN32(GetLastError()), "CreateEvent");

    CreateMeshAndBuffers();
    CreateNoiseTexture();   // コマンドリストにコピー命令を積み、実行して完了を待つ

    // 敵の配置と色 (本体色, 発光色)
    m_enemies[0] = { XMFLOAT3(-3.2f, 0.0f, 0.0f), XMFLOAT4(0.45f, 0.20f, 0.65f, 1.0f), XMFLOAT4(1.00f, 0.45f, 0.05f, 1.0f), 0.00f, 0.0f }; // 紫 / 炎のオレンジ
    m_enemies[1] = { XMFLOAT3( 0.0f, 0.0f, 0.0f), XMFLOAT4(0.20f, 0.55f, 0.30f, 1.0f), XMFLOAT4(0.10f, 0.80f, 1.00f, 1.0f), 0.15f, 0.0f }; // 緑 / シアン
    m_enemies[2] = { XMFLOAT3( 3.2f, 0.0f, 0.0f), XMFLOAT4(0.65f, 0.18f, 0.15f, 1.0f), XMFLOAT4(1.00f, 0.15f, 0.85f, 1.0f), 0.30f, 0.0f }; // 赤 / マゼンタ

    QueryPerformanceFrequency(&m_qpcFrequency);
    QueryPerformanceCounter(&m_qpcLast);
}

void DissolveApp::CreateDeviceAndSwapChain()
{
    UINT factoryFlags = 0;
#if defined(_DEBUG)
    // デバッグレイヤー (Graphics Tools がインストールされていれば有効になる)
    {
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
        {
            debug->EnableDebugLayer();
            factoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
        }
    }
#endif
    ThrowIfFailed(CreateDXGIFactory2(factoryFlags, IID_PPV_ARGS(&m_factory)), "CreateDXGIFactory2");

    // 高性能な GPU を優先して選ぶ
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; m_factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                           IID_PPV_ARGS(&adapter)) != DXGI_ERROR_NOT_FOUND; ++i)
    {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device)))) break;
    }
    // 見つからなければ WARP (ソフトウェア) で動かす
    if (!m_device)
    {
        ComPtr<IDXGIAdapter> warp;
        ThrowIfFailed(m_factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), "EnumWarpAdapter");
        ThrowIfFailed(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device)), "D3D12CreateDevice");
    }

    D3D12_COMMAND_QUEUE_DESC queueDesc = {};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ThrowIfFailed(m_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&m_commandQueue)), "CreateCommandQueue");

    DXGI_SWAP_CHAIN_DESC1 scDesc = {};
    scDesc.Width            = kWidth;
    scDesc.Height           = kHeight;
    scDesc.Format           = kBackBufferFormat;
    scDesc.SampleDesc.Count = 1;
    scDesc.BufferUsage      = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount      = kFrameCount;
    scDesc.SwapEffect       = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    ComPtr<IDXGISwapChain1> swapChain1;
    ThrowIfFailed(m_factory->CreateSwapChainForHwnd(m_commandQueue.Get(), m_hwnd, &scDesc, nullptr, nullptr, &swapChain1),
                  "CreateSwapChainForHwnd");
    m_factory->MakeWindowAssociation(m_hwnd, DXGI_MWA_NO_ALT_ENTER);
    ThrowIfFailed(swapChain1.As(&m_swapChain), "IDXGISwapChain3");
    m_frameIndex = m_swapChain->GetCurrentBackBufferIndex();
}

void DissolveApp::CreateDescriptorHeapsAndTargets()
{
    // RTV
    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc = {};
    rtvHeapDesc.NumDescriptors = kFrameCount;
    rtvHeapDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    ThrowIfFailed(m_device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&m_rtvHeap)), "CreateDescriptorHeap(RTV)");
    m_rtvDescriptorSize = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < kFrameCount; ++i)
    {
        ThrowIfFailed(m_swapChain->GetBuffer(i, IID_PPV_ARGS(&m_renderTargets[i])), "GetBuffer");
        m_device->CreateRenderTargetView(m_renderTargets[i].Get(), nullptr, rtvHandle);
        rtvHandle.ptr += m_rtvDescriptorSize;
    }

    // DSV
    D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc = {};
    dsvHeapDesc.NumDescriptors = 1;
    dsvHeapDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    ThrowIfFailed(m_device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&m_dsvHeap)), "CreateDescriptorHeap(DSV)");

    const D3D12_HEAP_PROPERTIES defaultHeap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const D3D12_RESOURCE_DESC   depthDesc   = Texture2DDesc(kDepthFormat, kWidth, kHeight, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    D3D12_CLEAR_VALUE depthClear = {};
    depthClear.Format             = kDepthFormat;
    depthClear.DepthStencil.Depth = 1.0f;
    ThrowIfFailed(m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
                                                    D3D12_RESOURCE_STATE_DEPTH_WRITE, &depthClear,
                                                    IID_PPV_ARGS(&m_depthBuffer)),
                  "CreateCommittedResource(Depth)");
    m_device->CreateDepthStencilView(m_depthBuffer.Get(), nullptr, m_dsvHeap->GetCPUDescriptorHandleForHeapStart());

    // SRV (シェーダーから見えるヒープ。ノイズテクスチャ 1 枚分)
    D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc = {};
    srvHeapDesc.NumDescriptors = 1;
    srvHeapDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srvHeapDesc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ThrowIfFailed(m_device->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&m_srvHeap)), "CreateDescriptorHeap(SRV)");
}

void DissolveApp::CreatePipeline()
{
    // ---- ルートシグネチャ ----
    //   [0] ルート CBV (b0)            : オブジェクトごとの定数
    //   [1] ディスクリプタテーブル (t0) : ノイズテクスチャ
    //   静的サンプラー (s0)            : リニア + ラップ
    D3D12_DESCRIPTOR_RANGE srvRange = {};
    srvRange.RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors                    = 1;
    srvRange.BaseShaderRegister                = 0;
    srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility          = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges   = &srvRange;
    params[1].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC sampler = {};
    sampler.Filter           = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU         = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.AddressV         = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.AddressW         = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.ComparisonFunc   = D3D12_COMPARISON_FUNC_NEVER;
    sampler.MaxLOD           = D3D12_FLOAT32_MAX;
    sampler.ShaderRegister   = 0;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
    rsDesc.NumParameters     = _countof(params);
    rsDesc.pParameters       = params;
    rsDesc.NumStaticSamplers = 1;
    rsDesc.pStaticSamplers   = &sampler;
    rsDesc.Flags             = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ComPtr<ID3DBlob> signature, error;
    HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error);
    if (FAILED(hr) && error)
    {
        OutputDebugStringA(static_cast<const char*>(error->GetBufferPointer()));
    }
    ThrowIfFailed(hr, "D3D12SerializeRootSignature");
    ThrowIfFailed(m_device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(),
                                                IID_PPV_ARGS(&m_rootSignature)),
                  "CreateRootSignature");

    // ---- パイプラインステート ----
    const D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(Vertex, position), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(Vertex, normal),   D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, offsetof(Vertex, uv),       D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso = {};
    pso.InputLayout    = { inputLayout, _countof(inputLayout) };
    pso.pRootSignature = m_rootSignature.Get();
    pso.VS             = { g_DissolveVS, sizeof(g_DissolveVS) };
    pso.PS             = { g_DissolvePS, sizeof(g_DissolvePS) };

    // 穴から内側が見えるように両面描画
    pso.RasterizerState.FillMode              = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode              = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.FrontCounterClockwise = FALSE;
    pso.RasterizerState.DepthClipEnable       = TRUE;

    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    pso.DepthStencilState.DepthEnable    = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pso.DepthStencilState.DepthFunc      = D3D12_COMPARISON_FUNC_LESS;

    pso.SampleMask            = UINT_MAX;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets      = 1;
    pso.RTVFormats[0]         = kBackBufferFormat;
    pso.DSVFormat             = kDepthFormat;
    pso.SampleDesc.Count      = 1;

    ThrowIfFailed(m_device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&m_pipelineState)), "CreateGraphicsPipelineState");
}

void DissolveApp::CreateMeshAndBuffers()
{
    std::vector<Vertex>   vertices;
    std::vector<uint16_t> indices;
    CreateTorus(1.0f, 0.42f, 96, 48, vertices, indices);
    m_indexCount = static_cast<UINT>(indices.size());

    // サンプルを簡潔にするため、頂点/インデックスはアップロードヒープに直接置く
    const D3D12_HEAP_PROPERTIES uploadHeap = HeapProps(D3D12_HEAP_TYPE_UPLOAD);
    auto createUploadBuffer = [&](const void* data, UINT64 size, ComPtr<ID3D12Resource>& out, const char* name) {
        const D3D12_RESOURCE_DESC desc = BufferDesc(size);
        ThrowIfFailed(m_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&out)),
                      name);
        void* mapped = nullptr;
        const D3D12_RANGE noRead = { 0, 0 };
        ThrowIfFailed(out->Map(0, &noRead, &mapped), "Map");
        std::memcpy(mapped, data, static_cast<size_t>(size));
        out->Unmap(0, nullptr);
    };

    const UINT vbSize = static_cast<UINT>(vertices.size() * sizeof(Vertex));
    const UINT ibSize = static_cast<UINT>(indices.size() * sizeof(uint16_t));
    createUploadBuffer(vertices.data(), vbSize, m_vertexBuffer, "CreateCommittedResource(VB)");
    createUploadBuffer(indices.data(), ibSize, m_indexBuffer, "CreateCommittedResource(IB)");

    m_vbView.BufferLocation = m_vertexBuffer->GetGPUVirtualAddress();
    m_vbView.SizeInBytes    = vbSize;
    m_vbView.StrideInBytes  = sizeof(Vertex);

    m_ibView.BufferLocation = m_indexBuffer->GetGPUVirtualAddress();
    m_ibView.SizeInBytes    = ibSize;
    m_ibView.Format         = DXGI_FORMAT_R16_UINT;

    // 定数バッファ (敵の数だけ 256 バイトずつ並べる)。毎フレーム GPU 完了を待つので 1 セットで足りる
    const D3D12_RESOURCE_DESC cbDesc = BufferDesc(sizeof(ObjectConstants) * kEnemyCount);
    ThrowIfFailed(m_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
                                                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                    IID_PPV_ARGS(&m_constantBuffer)),
                  "CreateCommittedResource(CB)");
    const D3D12_RANGE noRead = { 0, 0 };
    ThrowIfFailed(m_constantBuffer->Map(0, &noRead, reinterpret_cast<void**>(&m_mappedConstants)), "Map(CB)");
}

void DissolveApp::CreateNoiseTexture()
{
    const std::vector<uint8_t> pixels = GenerateTileableNoise(kNoiseSize);

    // GPU 専用 (DEFAULT ヒープ) のテクスチャ
    const D3D12_HEAP_PROPERTIES defaultHeap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const D3D12_RESOURCE_DESC   texDesc     = Texture2DDesc(DXGI_FORMAT_R8_UNORM, kNoiseSize, kNoiseSize, D3D12_RESOURCE_FLAG_NONE);
    ThrowIfFailed(m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
                                                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                    IID_PPV_ARGS(&m_noiseTexture)),
                  "CreateCommittedResource(NoiseTexture)");

    // アップロード用バッファ (行ピッチは 256 バイト境界に揃える必要がある)
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
    UINT   numRows    = 0;
    UINT64 rowSize    = 0;
    UINT64 uploadSize = 0;
    m_device->GetCopyableFootprints(&texDesc, 0, 1, 0, &footprint, &numRows, &rowSize, &uploadSize);

    ComPtr<ID3D12Resource> uploadBuffer;
    const D3D12_HEAP_PROPERTIES uploadHeap = HeapProps(D3D12_HEAP_TYPE_UPLOAD);
    const D3D12_RESOURCE_DESC   upDesc     = BufferDesc(uploadSize);
    ThrowIfFailed(m_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
                                                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                    IID_PPV_ARGS(&uploadBuffer)),
                  "CreateCommittedResource(NoiseUpload)");

    uint8_t* mapped = nullptr;
    const D3D12_RANGE noRead = { 0, 0 };
    ThrowIfFailed(uploadBuffer->Map(0, &noRead, reinterpret_cast<void**>(&mapped)), "Map(NoiseUpload)");
    for (UINT y = 0; y < numRows; ++y)
    {
        std::memcpy(mapped + footprint.Offset + static_cast<size_t>(y) * footprint.Footprint.RowPitch,
                    pixels.data() + static_cast<size_t>(y) * kNoiseSize,
                    static_cast<size_t>(rowSize));
    }
    uploadBuffer->Unmap(0, nullptr);

    // コピー → シェーダーリソース状態へ遷移
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource        = m_noiseTexture.Get();
    dst.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0;

    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource       = uploadBuffer.Get();
    src.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = footprint;

    m_commandList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    const D3D12_RESOURCE_BARRIER barrier = Transition(m_noiseTexture.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    m_commandList->ResourceBarrier(1, &barrier);

    // GPU の処理が終わるまで待つ (uploadBuffer はこの関数を抜けると解放されるため)
    ExecuteAndWait();

    // SRV を作成
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Format                  = DXGI_FORMAT_R8_UNORM;
    srvDesc.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels     = 1;
    m_device->CreateShaderResourceView(m_noiseTexture.Get(), &srvDesc, m_srvHeap->GetCPUDescriptorHandleForHeapStart());
}

void DissolveApp::ExecuteAndWait()
{
    ThrowIfFailed(m_commandList->Close(), "Close");
    ID3D12CommandList* lists[] = { m_commandList.Get() };
    m_commandQueue->ExecuteCommandLists(1, lists);
    WaitForGpu();
}

void DissolveApp::WaitForGpu()
{
    const UINT64 value = ++m_fenceValue;
    ThrowIfFailed(m_commandQueue->Signal(m_fence.Get(), value), "Signal");
    if (m_fence->GetCompletedValue() < value)
    {
        ThrowIfFailed(m_fence->SetEventOnCompletion(value, m_fenceEvent), "SetEventOnCompletion");
        WaitForSingleObject(m_fenceEvent, INFINITE);
    }
}

void DissolveApp::Update()
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = static_cast<float>(now.QuadPart - m_qpcLast.QuadPart) / static_cast<float>(m_qpcFrequency.QuadPart);
    m_qpcLast = now;
    dt = std::min(dt, 0.1f);   // ウィンドウ移動などで止まった後に大きく飛ばないように

    m_wallTime += dt;
    if (!m_paused) m_time += dt;

    // カメラ
    const XMVECTOR eye    = XMVectorSet(0.0f, 2.2f, -8.0f, 1.0f);
    const XMVECTOR target = XMVectorSet(0.0f, 0.0f, 0.0f, 1.0f);
    const XMVECTOR up     = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
    const XMMATRIX view   = XMMatrixLookAtLH(eye, target, up);
    const XMMATRIX proj   = XMMatrixPerspectiveFovLH(XMConvertToRadians(45.0f),
                                                     static_cast<float>(kWidth) / kHeight, 0.1f, 100.0f);
    const XMMATRIX viewProj = view * proj;

    XMFLOAT3 lightDir;
    XMStoreFloat3(&lightDir, XMVector3Normalize(XMVectorSet(-0.4f, -1.0f, 0.6f, 0.0f)));
    XMFLOAT3 cameraPos;
    XMStoreFloat3(&cameraPos, eye);

    for (UINT i = 0; i < kEnemyCount; ++i)
    {
        Enemy& enemy = m_enemies[i];

        // しきい値を時間で動かす → まだらに消える / 現れる
        float phase = std::fmod(m_time / kCycleSeconds + enemy.phaseOffset, 1.0f);
        enemy.threshold = ThresholdFromPhase(phase, m_edgeWidth);

        // 敵はゆっくり回転しながら上下に揺れる
        const float spin  = m_time * 0.6f + i * 1.3f;
        const float bob   = std::sin(m_time * 1.5f + i) * 0.15f;
        const XMMATRIX world = XMMatrixRotationY(spin)
                             * XMMatrixRotationX(XMConvertToRadians(-60.0f))
                             * XMMatrixTranslation(enemy.position.x, enemy.position.y + bob, enemy.position.z);

        ObjectConstants cb = {};
        XMStoreFloat4x4(&cb.world, XMMatrixTranspose(world));       // HLSL は列優先なので転置して渡す
        XMStoreFloat4x4(&cb.viewProj, XMMatrixTranspose(viewProj));
        cb.baseColor   = enemy.baseColor;
        cb.edgeColor   = enemy.edgeColor;
        cb.lightDir    = lightDir;
        cb.threshold   = enemy.threshold;
        cb.cameraPos   = cameraPos;
        cb.edgeWidth   = m_edgeWidth;
        cb.noiseTiling = XMFLOAT2(m_noiseTiling * 2.5f, m_noiseTiling); // トーラスの外周と断面の長さ比に合わせる
        cb.time        = m_time;
        m_mappedConstants[i] = cb;
    }

    if (m_wallTime - m_lastTitleTime > 0.2f)
    {
        UpdateTitle();
        m_lastTitleTime = m_wallTime;
    }
}

void DissolveApp::UpdateTitle()
{
    wchar_t title[256];
    swprintf_s(title, L"DX12 Dissolve  |  threshold = %.2f / %.2f / %.2f  |  edge width = %.3f  |  tiling = %.1f%s"
                      L"  |  [Space] pause  [Up/Down] edge  [Left/Right] tiling",
               std::clamp(m_enemies[0].threshold, 0.0f, 1.0f),
               std::clamp(m_enemies[1].threshold, 0.0f, 1.0f),
               std::clamp(m_enemies[2].threshold, 0.0f, 1.0f),
               m_edgeWidth, m_noiseTiling, m_paused ? L"  (PAUSED)" : L"");
    SetWindowTextW(m_hwnd, title);
}

void DissolveApp::Render()
{
    ThrowIfFailed(m_commandAllocator->Reset(), "CommandAllocator::Reset");
    ThrowIfFailed(m_commandList->Reset(m_commandAllocator.Get(), m_pipelineState.Get()), "CommandList::Reset");

    m_commandList->SetGraphicsRootSignature(m_rootSignature.Get());
    ID3D12DescriptorHeap* heaps[] = { m_srvHeap.Get() };
    m_commandList->SetDescriptorHeaps(_countof(heaps), heaps);
    m_commandList->RSSetViewports(1, &m_viewport);
    m_commandList->RSSetScissorRects(1, &m_scissor);

    ID3D12Resource* backBuffer = m_renderTargets[m_frameIndex].Get();
    D3D12_RESOURCE_BARRIER toRT = Transition(backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    m_commandList->ResourceBarrier(1, &toRT);

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(m_frameIndex) * m_rtvDescriptorSize;
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = m_dsvHeap->GetCPUDescriptorHandleForHeapStart();

    const float clearColor[] = { 0.03f, 0.04f, 0.08f, 1.0f };
    m_commandList->ClearRenderTargetView(rtv, clearColor, 0, nullptr);
    m_commandList->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    m_commandList->OMSetRenderTargets(1, &rtv, FALSE, &dsv);

    m_commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m_commandList->IASetVertexBuffers(0, 1, &m_vbView);
    m_commandList->IASetIndexBuffer(&m_ibView);
    m_commandList->SetGraphicsRootDescriptorTable(1, m_srvHeap->GetGPUDescriptorHandleForHeapStart());

    const D3D12_GPU_VIRTUAL_ADDRESS cbBase = m_constantBuffer->GetGPUVirtualAddress();
    for (UINT i = 0; i < kEnemyCount; ++i)
    {
        m_commandList->SetGraphicsRootConstantBufferView(0, cbBase + static_cast<UINT64>(i) * sizeof(ObjectConstants));
        m_commandList->DrawIndexedInstanced(m_indexCount, 1, 0, 0, 0);
    }

    D3D12_RESOURCE_BARRIER toPresent = Transition(backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    m_commandList->ResourceBarrier(1, &toPresent);

    ThrowIfFailed(m_commandList->Close(), "Close");
    ID3D12CommandList* lists[] = { m_commandList.Get() };
    m_commandQueue->ExecuteCommandLists(1, lists);

    ThrowIfFailed(m_swapChain->Present(1, 0), "Present");

    // サンプルを簡潔にするため、毎フレーム GPU の完了を待つ
    WaitForGpu();
    m_frameIndex = m_swapChain->GetCurrentBackBufferIndex();
}

void DissolveApp::OnKeyDown(WPARAM key)
{
    switch (key)
    {
    case VK_SPACE: m_paused = !m_paused; break;
    case VK_UP:    m_edgeWidth = std::min(m_edgeWidth + 0.01f, 0.30f); break;
    case VK_DOWN:  m_edgeWidth = std::max(m_edgeWidth - 0.01f, 0.0f); break;
    case VK_RIGHT: m_noiseTiling = std::min(m_noiseTiling + 0.5f, 8.0f); break;
    case VK_LEFT:  m_noiseTiling = std::max(m_noiseTiling - 0.5f, 0.5f); break;
    case VK_ESCAPE: PostMessageW(m_hwnd, WM_CLOSE, 0, 0); break;
    default: break;
    }
    UpdateTitle();
}

void DissolveApp::Shutdown()
{
    if (m_commandQueue && m_fence && m_fenceEvent)
    {
        WaitForGpu();
    }
    if (m_constantBuffer && m_mappedConstants)
    {
        m_constantBuffer->Unmap(0, nullptr);
        m_mappedConstants = nullptr;
    }
    if (m_fenceEvent)
    {
        CloseHandle(m_fenceEvent);
        m_fenceEvent = nullptr;
    }
}

DissolveApp g_app;

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_KEYDOWN:
        g_app.OnKeyDown(wParam);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}
} // namespace

int WINAPI wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int nCmdShow)
{
    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInstance;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"DX12DissolveWindow";
    RegisterClassExW(&wc);

    // サイズ変更なしのウィンドウ (スワップチェーンのリサイズ処理を省略するため)
    const DWORD style = WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX);
    RECT rect = { 0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight) };
    AdjustWindowRect(&rect, style, FALSE);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"DX12 Dissolve", style,
                                CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top,
                                nullptr, nullptr, hInstance, nullptr);
    if (!hwnd) return -1;

    try
    {
        g_app.Initialize(hwnd);
        ShowWindow(hwnd, nCmdShow);

        MSG msg = {};
        while (msg.message != WM_QUIT)
        {
            if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            else
            {
                g_app.Update();
                g_app.Render();
            }
        }

        g_app.Shutdown();
        return static_cast<int>(msg.wParam);
    }
    catch (const std::exception& e)
    {
        g_app.Shutdown();
        MessageBoxA(hwnd, e.what(), "DX12 Dissolve - Error", MB_OK | MB_ICONERROR);
        return -1;
    }
}
