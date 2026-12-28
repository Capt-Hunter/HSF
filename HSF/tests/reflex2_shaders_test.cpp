// Runs two of Reflex 2's shaders (src/reflex2/shaders.h) on the graphics card with made-up pictures: kHudSteady, which tells HUD from scenery while the camera turns, and
// kBend, HSF's own warp. No game. reflex2_shaders_test.exe; exit code 0 = passed.
#include "../src/reflex2/shaders.h"

#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <vector>

#include <DirectXMath.h>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

using Microsoft::WRL::ComPtr;

namespace {
int g_failed = 0;
void Check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}
void Must(HRESULT hr, const char* what) {
    if (SUCCEEDED(hr)) return;
    std::printf("FAIL %s (0x%08lX)\n", what, hr);
    ExitProcess(1);
}

constexpr UINT W = 1280, H = 720;
struct Float4 {
    float x = 0, y = 0, z = 0, w = 0;
};

struct Gpu {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12RootSignature> rs;
    std::vector<ComPtr<ID3D12Resource>> keep;
    UINT64 value = 0;
    UINT inc = 0;

    void Start() {
        Must(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)), "a device");
        D3D12_COMMAND_QUEUE_DESC q{};
        Must(dev->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)), "a queue");
        Must(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "an allocator");
        Must(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "a list");
        Must(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "a fence");
        D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        Must(dev->CreateDescriptorHeap(&h, IID_PPV_ARGS(&heap)), "a heap");
        inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    void Run() {
        Must(list->Close(), "closing the list");
        ID3D12CommandList* l[] = {list.Get()};
        queue->ExecuteCommandLists(1, l);
        queue->Signal(fence.Get(), ++value);
        const HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(value, e);
        if (WaitForSingleObject(e, 20000) != WAIT_OBJECT_0) Must(E_FAIL, "the GPU's answer");
        CloseHandle(e);
        Must(dev->GetDeviceRemovedReason(), "the device after the run");
        Must(allocator->Reset(), "resetting");
        Must(list->Reset(allocator.Get(), nullptr), "resetting");
    }
    ComPtr<ID3D12Resource> Buffer(UINT64 size, D3D12_HEAP_TYPE type, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = type;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = size;
        d.Height = d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = flags;
        ComPtr<ID3D12Resource> r;
        Must(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)), "a buffer");
        keep.push_back(r);
        return r;
    }
    ComPtr<ID3D12Resource> Texture(DXGI_FORMAT f, bool uav) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = W;
        d.Height = H;
        d.DepthOrArraySize = d.MipLevels = 1;
        d.Format = f;
        d.SampleDesc.Count = 1;
        d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> r;
        Must(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, uav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&r)),
             "a texture");
        keep.push_back(r);
        return r;
    }
    void Barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        D3D12_RESOURCE_BARRIER x{};
        x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
        list->ResourceBarrier(1, &x);
    }
    void Uavs() {
        D3D12_RESOURCE_BARRIER x{};
        x.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        list->ResourceBarrier(1, &x);
    }
    // A picture of floats per pixel (`n` 1 or 4).
    ComPtr<ID3D12Resource> Picture(int n, const std::function<Float4(UINT, UINT)>& at) {
        const DXGI_FORMAT f = n == 4 ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R32_FLOAT;
        const UINT pitch = (W * n * 4 + 255) & ~255u;
        auto up = Buffer(UINT64(pitch) * H, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        uint8_t* p = nullptr;
        Must(up->Map(0, nullptr, reinterpret_cast<void**>(&p)), "mapping");
        for (UINT y = 0; y < H; ++y)
            for (UINT x = 0; x < W; ++x) {
                const Float4 v = at(x, y);
                std::memcpy(p + y * pitch + x * n * 4, &v, n * 4);
            }
        up->Unmap(0, nullptr);
        auto t = Texture(f, false);
        D3D12_TEXTURE_COPY_LOCATION s{up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}}, d{t.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        s.PlacedFootprint.Footprint = {f, W, H, 1, pitch};
        list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
        Barrier(t.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        return t;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE Cpu(UINT i) { return {heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * inc}; }
    D3D12_GPU_DESCRIPTOR_HANDLE At(UINT i) { return {heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i) * inc}; }
    void Srv(UINT i, ID3D12Resource* r, DXGI_FORMAT f = DXGI_FORMAT_R32_FLOAT) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = r ? r->GetDesc().Format : f;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(r, &d, Cpu(i));
    }
    void Uav(UINT i, ID3D12Resource* r) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(r, nullptr, &d, Cpu(i));
    }
    void Raw(UINT i, ID3D12Resource* r) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format = DXGI_FORMAT_R32_TYPELESS;
        d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        d.Buffer.NumElements = r ? UINT(r->GetDesc().Width / 4) : 1;
        d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        dev->CreateUnorderedAccessView(r, nullptr, &d, Cpu(i));
    }
    ComPtr<ID3D12PipelineState> Shader(const char* source, const char* entry) {
        ComPtr<ID3DBlob> code, errors;
        if (FAILED(D3DCompile(source, std::strlen(source), entry, nullptr, nullptr, entry, "cs_5_1", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors))) {
            std::printf("FAIL %s: %s\n", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
            ExitProcess(1);
        }
        if (!rs) Must(dev->CreateRootSignature(0, code->GetBufferPointer(), code->GetBufferSize(), IID_PPV_ARGS(&rs)), "a root signature");
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = rs.Get();
        d.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        ComPtr<ID3D12PipelineState> p;
        Must(dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&p)), "a pipeline");
        return p;
    }
    void Bind() {
        ID3D12DescriptorHeap* h[] = {heap.Get()};
        list->SetDescriptorHeaps(1, h);
        list->SetComputeRootSignature(rs.Get());
    }
    std::vector<Float4> Read(ID3D12Resource* t) {
        const UINT pitch = W * 16;
        auto back = Buffer(UINT64(pitch) * H, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        Barrier(t, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION s{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, d{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        d.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, W, H, 1, pitch};
        list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
        Run();
        std::vector<Float4> out(W * H);
        void* p = nullptr;
        Must(back->Map(0, nullptr, &p), "mapping");
        std::memcpy(out.data(), p, out.size() * 16);
        back->Unmap(0, nullptr);
        return out;
    }
} g;

const float kFov = 1.0f, kTy = std::tan(0.5f), kTx = kTy * float(W) / float(H);
constexpr float kNear = 0.1f, kFar = 1000.0f;

// As warp.cpp build_matrix: the shown view (turned by yaw and pitch, its eye moved) to the drawn picture's clip space, and back.
void Cameras(float out[32], float yaw, float pitch, float move_x) {
    using namespace DirectX;
    const XMMATRIX proj = XMMatrixPerspectiveFovLH(kFov, float(W) / float(H), kNear, kFar);
    const XMVECTOR up = XMVectorSet(0, 1, 0, 0);
    const XMMATRIX drawn = XMMatrixLookToLH(XMVectorZero(), XMVectorSet(0, 0, 1, 0), up);
    const XMMATRIX target = XMMatrixLookToLH(XMVectorSet(move_x, 0, 0, 0), XMVectorSet(std::sin(yaw) * std::cos(pitch), std::sin(pitch), std::cos(yaw) * std::cos(pitch), 0), up);
    const XMMATRIX m = XMMatrixInverse(nullptr, target * proj) * (drawn * proj);
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out), m);
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out + 16), XMMatrixInverse(nullptr, m));
}
float DepthOf(float distance) { return kFar / (kFar - kNear) * (1.0f - kNear / distance); }

// The drawn picture holds its own coordinates as colours, so the result says where each pixel came from.
std::vector<Float4> Bend(float yaw, float pitch, float move_x, const std::function<bool(UINT, UINT)>& still, const std::function<float(UINT, UINT)>& distance) {
    static ComPtr<ID3D12PipelineState> pso = g.Shader(hsf::reflex2::shaders::kBend, "main");
    const UINT cw = (W + 3) / 4, ch = (H + 3) / 4;
    auto colour = g.Picture(4, [](UINT x, UINT y) { return Float4{x + 0.5f, y + 0.5f, 0, 1}; });
    auto depth = g.Picture(1, [&](UINT x, UINT y) { return Float4{DepthOf(distance(x, y))}; });
    auto mask = g.Picture(1, [&](UINT x, UINT y) { return Float4{still(x, y) ? 1.0f : 0.0f}; });
    auto out = g.Texture(DXGI_FORMAT_R32G32B32A32_FLOAT, true);
    ComPtr<ID3D12Resource> cells[2];
    for (auto& c : cells) c = g.Buffer(cw * ch * 20, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    auto cameras = g.Buffer(128, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    auto up = g.Buffer(128, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    void* p = nullptr;
    Must(up->Map(0, nullptr, &p), "mapping");
    float m[32];
    Cameras(m, yaw, pitch, move_x);
    std::memcpy(p, m, 128);
    up->Unmap(0, nullptr);
    g.Barrier(cameras.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    g.list->CopyBufferRegion(cameras.Get(), 0, up.Get(), 0, 128);
    g.Barrier(cameras.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.Srv(0, colour.Get());
    g.Srv(1, nullptr, DXGI_FORMAT_R32G32B32A32_FLOAT);
    g.Srv(2, depth.Get());
    g.Srv(3, mask.Get());
    for (UINT k = 0; k < 2; ++k) {
        g.Uav(4 + 4 * k, out.Get());
        g.Raw(5 + 4 * k, cells[k].Get());
        g.Raw(6 + 4 * k, cells[k ^ 1].Get());
        g.Raw(7 + 4 * k, cameras.Get());
    }
    g.Bind();
    g.list->SetPipelineState(pso.Get());
    g.list->SetComputeRootDescriptorTable(1, g.At(0));
    UINT table = 0;
    const auto pass = [&](UINT stage, UINT step) {
        struct {
            UINT w, h, cw, ch, stage, step;
            float stretch;
            UINT ui;
        } c{W, H, cw, ch, stage, step, 0.5f, 0};
        g.list->SetComputeRoot32BitConstants(0, 8, &c, 0);
        g.list->SetComputeRootDescriptorTable(2, g.At(4 + 4 * table));
        g.list->Dispatch(((stage == 3 ? W : cw) + 7) / 8, ((stage == 3 ? H : ch) + 7) / 8, 1);
        g.Uavs();
        table ^= 1;
    };
    pass(0, 0);
    for (const UINT step : hsf::reflex2::shaders::kBendSteps) pass(1, step);
    pass(2, 0);
    pass(3, 0);
    auto r = g.Read(out.Get());
    g.keep.clear();
    return r;
}

// The most two neighbours' source places are apart, and how many pairs run backwards.
void Tears(const std::vector<Float4>& r, float& most, int& back) {
    most = 0;
    back = 0;
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x + 1 < W; ++x) {
            const float dx = r[y * W + x + 1].x - r[y * W + x].x;
            most = std::max(most, dx);
            back += dx < 0.0f;
        }
    for (UINT y = 0; y + 1 < H; ++y)
        for (UINT x = 0; x < W; ++x) {
            const float dy = r[(y + 1) * W + x].y - r[y * W + x].y;
            most = std::max(most, dy);
            back += dy < 0.0f;
        }
}

void BendTests() {
    const auto nothing = [](UINT, UINT) { return false; };
    const auto far_away = [](UINT, UINT) { return 900.0f; };
    {
        const auto r = Bend(0, 0, 0, nothing, far_away);
        float off = 0;
        for (UINT y = 0; y < H; ++y)
            for (UINT x = 0; x < W; ++x) off = std::max({off, std::fabs(r[y * W + x].x - x - 0.5f), std::fabs(r[y * W + x].y - y - 0.5f)});
        Check(off < 0.01f, "no turn: the picture as it is");
    }
    const float yaw = 0.03f, px = std::tan(yaw) / kTx * W * 0.5f;
    {
        const auto r = Bend(yaw, 0, 0, nothing, far_away);
        const Float4 c = r[H / 2 * W + W / 2];
        std::printf("     a turn of %.1f pixels moved the middle by %.2f, %.2f\n", px, c.x - W / 2 - 0.5f, c.y - H / 2 - 0.5f);
        Check(std::fabs(c.x - W / 2 - 0.5f - px) < 0.3f && std::fabs(c.y - H / 2 - 0.5f) < 0.1f, "a turn to the right shows what is further right, by the right amount");
        const Float4 e = r[H / 2 * W + W - 1], b = r[H / 2 * W + W - 1 - UINT(px)];
        float most;
        int back;
        Tears(r, most, back);
        Check(e.x <= W && e.x > b.x && most < 1.6f && back == 0, "the edge it would uncover is stretched, not repeated");
        const auto up = Bend(0, 0.02f, 0, nothing, far_away);
        Check(up[H / 2 * W + W / 2].y < H / 2 - 5.0f, "a turn up shows what is higher up");
    }
    {
        const auto body = [](UINT x, UINT y) { return x >= 560 && x < 720 && y >= 250; };
        const auto world = [&](UINT x, UINT y) { return body(x, y) ? 3.0f : 900.0f; };
        const auto r = Bend(yaw, 0, 0, body, world);
        float off = 0;
        int taken = 0;
        for (UINT y = 0; y < H; ++y)
            for (UINT x = 0; x < W; ++x) {
                const Float4 c = r[y * W + x];
                if (body(x, y)) off = std::max({off, std::fabs(c.x - x - 0.5f), std::fabs(c.y - y - 0.5f)});
                else if (body(UINT(c.x), UINT(c.y))) ++taken;
            }
        Check(off < 0.01f, "the character stays where it is, to the pixel");
        Check(taken == 0, "and is not seen twice");
        float most;
        int back;
        Tears(r, most, back);
        std::printf("     neighbours at most %.2f pixels apart, %d pairs backwards\n", most, back);
        Check(most < 1.75f && back == 0, "the scenery beside it is stretched and never torn");
        Check(std::fabs(r[H / 2 * W + 200].x - 200.5f - px * (1 + std::pow((200.0f / W * 2 - 1) * kTx, 2.0f))) < 1.0f, "away from it the scenery turns in full");
    }
    {
        // The eye moves sideways past a near post in front of a far wall.
        const auto world = [](UINT x, UINT) { return x >= 600 && x < 680 ? 5.0f : 500.0f; };
        const auto r = Bend(0, 0, 0.1f, nothing, world);
        float most;
        int back;
        Tears(r, most, back);
        const float wall = r[H / 2 * W + 200].x - 200.5f, post = r[H / 2 * W + 640].x - 640.5f;
        std::printf("     the post moved %.2f, the wall %.2f, neighbours at most %.2f apart, %d backwards\n", post, wall, most, back);
        Check(std::fabs(wall) < 0.5f && post > 8.0f, "a near post moves, the far wall does not");
        Check(most < 1.75f && back == 0, "and nothing tears between them");
    }
}

// Plays frames through kHudSteady: `drawn(frame, x, y)` is what is drawn after the copy, the camera turned by yaw and pitch from each frame to the next. The cells' sureness.
struct Played {
    std::vector<float> steady;
    UINT cw = (W + 3) / 4, ch = (H + 3) / 4, now = 0, held = 0;
    // The share of the cells in this box of pixels that are held still.
    float Held(UINT x0, UINT y0, UINT x1, UINT y1) const {
        UINT n = 0, on = 0;
        for (UINT y = y0 / 4; y < y1 / 4; ++y)
            for (UINT x = x0 / 4; x < x1 / 4; ++x) ++n, on += steady[y * cw + x] >= 0.5f;
        return n ? float(on) / n : 0.0f;
    }
};
Played Play(int frames, const std::function<bool(int, UINT, UINT)>& drawn, float yaw, float pitch, float rest = 0.0f, int again = 1) {  // again: how often the passes run
    static ComPtr<ID3D12PipelineState> mark = g.Shader(hsf::reflex2::shaders::kHudSteady, "mark_main"), block = g.Shader(hsf::reflex2::shaders::kHudSteady, "block_main"),
                                       label = g.Shader(hsf::reflex2::shaders::kHudSteady, "label_main"), link = g.Shader(hsf::reflex2::shaders::kHudSteady, "link_main"),
                                       tally = g.Shader(hsf::reflex2::shaders::kHudSteady, "tally_main"), settle = g.Shader(hsf::reflex2::shaders::kHudSteady, "settle_main"),
                                       hold = g.Shader(hsf::reflex2::shaders::kHudSteady, "hold_main");
    Played r;
    const UINT cells_bytes = r.cw * r.ch * 4, bw = (r.cw + 7) / 8, bh = (r.ch + 7) / 8, sums_bytes = 16 + bw * bh * 16;
    const auto scene = [](UINT x, UINT y) { return Float4{0.2f + 0.001f * (x % 97), 0.3f + 0.002f * (y % 61), 3.0f, 1}; };
    const auto raw = [](UINT bytes) { return g.Buffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON); };
    ComPtr<ID3D12Resource> cells[2] = {raw(cells_bytes), raw(cells_bytes)}, steady = raw(hsf::reflex2::shaders::kHudSteadyParts * cells_bytes), sums;
    for (int f = 0; f < frames; ++f) {
        sums = raw(sums_bytes);  // new ones are 0
        auto before = g.Picture(4, scene);
        auto after = g.Picture(4, [&](UINT x, UINT y) {
            Float4 c = scene(x, y);
            if (drawn(f, x, y)) c.x += 0.4f;
            return c;
        });
        g.Srv(0, before.Get());
        g.Srv(1, after.Get());
        g.Srv(2, nullptr);
        g.Srv(3, nullptr);
        g.Raw(4, cells[f & 1].Get());
        g.Raw(5, cells[(f & 1) ^ 1].Get());
        g.Raw(6, steady.Get());
        g.Raw(7, sums.Get());
        const UINT compare = f && (yaw != 0 || pitch != 0);
        struct {
            UINT w, h, cw, ch;
            float tx, ty, yaw, pitch;
            UINT compare;
            float rest;
            UINT pad[2];
        } c{W, H, r.cw, r.ch, kTx, kTy, yaw, pitch, compare, compare ? 0.0f : rest, {}};
        g.Bind();
        g.list->SetComputeRoot32BitConstants(0, 12, &c, 0);
        g.list->SetComputeRootDescriptorTable(1, g.At(0));
        g.list->SetComputeRootDescriptorTable(2, g.At(4));
        for (auto* pso : {mark.Get(), block.Get(), label.Get(), link.Get(), tally.Get(), settle.Get(), hold.Get()}) {
            if (pso == block.Get() && !compare) continue;
            g.list->SetPipelineState(pso);
            g.list->Dispatch(bw, bh, 1);
            g.Uavs();
        }
        for (int k = 1; k < again; ++k)
            for (auto* pso : {label.Get(), link.Get(), tally.Get(), settle.Get(), hold.Get()}) {
                g.list->SetPipelineState(pso);
                g.list->Dispatch(bw, bh, 1);
                g.Uavs();
            }
        if (f + 1 < frames) g.Run();
    }
    auto back = g.Buffer(cells_bytes + 16, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    g.Barrier(steady.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.Barrier(sums.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->CopyBufferRegion(back.Get(), 0, sums.Get(), 0, 16);
    g.list->CopyBufferRegion(back.Get(), 16, steady.Get(), 0, cells_bytes);
    g.Run();
    void* p = nullptr;
    Must(back->Map(0, nullptr, &p), "mapping");
    r.now = static_cast<const UINT*>(p)[0];
    r.held = static_cast<const UINT*>(p)[1];
    r.steady.resize(r.cw * r.ch);
    std::memcpy(r.steady.data(), static_cast<const uint8_t*>(p) + 16, cells_bytes);
    back->Unmap(0, nullptr);
    g.keep.clear();
    return r;
}

void SteadyTests() {
    const float yaw = 0.05f, pitch = 0.02f;
    // A thin line of text at the left edge, a panel, and a piece at the right edge.
    const auto hud = [](UINT x, UINT y) {
        return (x >= 80 && x < 300 && y >= 600 && y < 660) || (x >= 500 && x < 900 && y >= 20 && y < 60) || (x >= 1180 && x < 1270 && y >= 640 && y < 660);
    };
    const auto pieces = [](const Played& r) { return std::min({r.Held(80, 600, 300, 660), r.Held(500, 20, 900, 60), r.Held(1180, 640, 1268, 660)}); };
    // Something in the world, given in directions of the first view: where it is on the screen after `f` turns.
    const auto world = [&](int f, UINT x, UINT y, float x0, float x1, float y0, float y1) {
        float dx = ((x + 0.5f) / W * 2 - 1) * kTx, dy = (1 - (y + 0.5f) / H * 2) * kTy, dz = 1;
        const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
        for (int k = 0; k < f; ++k) {
            const float y1_ = dy * cp + dz * sp, z1 = dz * cp - dy * sp;
            dx = dx * cy + z1 * sy, dz = z1 * cy - (dx - z1 * sy) / cy * sy, dy = y1_;
        }
        const float nx = dx / dz / kTx, ny = dy / dz / kTy;
        return nx > x0 && nx < x1 && ny > y0 && ny < y1;
    };
    const auto held = [](const Played& r) { return 100.0f * r.held / (r.cw * r.ch); };
    {
        const Played r = Play(4, [&](int, UINT x, UINT y) { return hud(x, y); }, yaw, pitch);
        std::printf("     HUD: at least %.0f%% of each piece held after 3 turns\n", 100 * pieces(r));
        Check(pieces(r) > 0.98f, "a HUD is held still, at the screen's edges too");
    }
    {
        const auto smoke = [&](int f, UINT x, UINT y) { return world(f, x, y, -0.2f, 0.25f, -0.3f, 0.2f) || world(f, x, y, 0.5f, 0.54f, 0.3f, 0.34f); };
        const Played r = Play(5, smoke, yaw, pitch);
        std::printf("     smoke and a marker in the world: %.2f%% of the screen drawn, %.3f%% held\n", 100.0f * r.now / (r.cw * r.ch), held(r));
        Check(r.now > 1500 && r.held < r.now / 50, "smoke and a marker over a thing in the world go with the scenery");
        const Played both = Play(5, [&](int f, UINT x, UINT y) { return hud(x, y) || smoke(f, x, y); }, yaw, pitch);
        std::printf("     both: at least %.0f%% of each HUD piece held\n", 100 * pieces(both));
        Check(pieces(both) > 0.95f && both.held < both.now / 2, "both at once: only the HUD is held");
    }
    {
        // The HUD is known, then a vignette covers everything for two turns.
        const Played r = Play(11, [&](int f, UINT x, UINT y) { return hud(x, y) || f >= 5; }, yaw, pitch);
        std::printf("     under a vignette: at least %.0f%% of each HUD piece held, %.1f%% of the screen\n", 100 * pieces(r), held(r));
        Check(pieces(r) > 0.95f && held(r) < 4.0f, "a vignette over it: the HUD stays held, the rest is not");
    }
    {
        const auto bar = [](int, UINT x, UINT y) { return x >= 60 && x < 760 && y >= 600 && y < 660; };
        const Played r = Play(10, bar, 0.06f, 0);
        std::printf("     a long bar: %.0f%% held\n", 100 * r.Held(60, 600, 760, 660));
        Check(r.Held(60, 600, 760, 660) > 0.98f, "a long bar is held in full, its middle too");
        const auto cloud = [&](int f, UINT x, UINT y) { return world(f, x, y, -0.55f, 0.45f, -0.5f, 0.2f); };
        const Played c = Play(6, cloud, yaw, pitch);
        std::printf("     a big cloud: %.2f%% of the screen held\n", held(c));
        Check(held(c) < 0.5f, "a big cloud in the world is not");
    }
    {
        const Played r = Play(8, [&](int, UINT x, UINT y) { return hud(x, y); }, 0, 0, 0.1f);
        Check(pieces(r) > 0.98f, "with the camera at rest, what stays there for a while is taken for HUD");
        const Played none = Play(3, [](int, UINT, UINT) { return false; }, yaw, pitch);
        Check(none.now == 0 && none.held == 0, "nothing drawn, nothing held");
    }
    {
        // A HUD that comes and goes: seen for 10 turns, gone for 30, and back in the last frame.
        const Played back = Play(41, [&](int f, UINT x, UINT y) { return (f < 10 || f == 40) && hud(x, y); }, yaw, pitch);
        std::printf("     back after 30 turns: at least %.0f%% of each HUD piece held at once\n", 100 * pieces(back));
        Check(pieces(back) > 0.95f, "a HUD that comes back to its place is held still from its first frame on");
        // Small signs (digits, a crosshair) never seen before. A panel wider than the turn overlaps itself, so it takes a second turn.
        const auto sign = [](UINT x, UINT y) { return (x >= 640 && x < 660 && y >= 360 && y < 380) || (x >= 200 && x < 220 && y >= 600 && y < 620); };
        const Played fresh = Play(12, [&](int f, UINT x, UINT y) { return f >= 10 && sign(x, y); }, yaw, pitch);
        const float least = std::min(fresh.Held(640, 360, 660, 380), fresh.Held(200, 600, 220, 620));
        std::printf("     small signs never seen before: at least %.0f%% held after one turn\n", 100 * least);
        Check(least > 0.95f, "a small sign never seen before is held after one clear turn");
        const Played panel = Play(13, [&](int f, UINT x, UINT y) { return f >= 10 && x >= 500 && x < 900 && y >= 20 && y < 60; }, yaw, pitch);
        std::printf("     a panel never seen before: %.0f%% held after two turns\n", 100 * panel.Held(500, 20, 900, 60));
        Check(panel.Held(500, 20, 900, 60) > 0.95f, "and a wide panel after two");
        // A marker in the world: "15.8" in strokes, over the places of a HUD that was there before. In every picture it is held as a whole or not at all, and soon not.
        const auto marker = [&](int f, UINT x, UINT y) {
            for (int k = 0; k < 4; ++k) {
                const float at = -0.30f + 0.045f * k;
                if (world(f, x, y, at, at + 0.012f, 0.30f, 0.42f) || world(f, x, y, at, at + 0.035f, 0.35f, 0.365f)) return true;
            }
            return false;
        };
        const auto under = [](UINT x, UINT y) { return x >= 440 && x < 520 && y >= 200 && y < 240; };
        int torn = 0, late = 0;
        for (int frames = 13; frames <= 19; ++frames) {
            const Played m = Play(frames, [&](int f, UINT x, UINT y) { return hud(x, y) || (f < 10 ? under(x, y) : marker(f - 10, x, y)); }, yaw, pitch);
            const Played alone = Play(frames, [&](int f, UINT x, UINT y) { return hud(x, y) || (f < 10 && under(x, y)); }, yaw, pitch);
            const int cells_of = int(m.now) - int(alone.now), held_of = int(m.held) - int(alone.held);
            torn += held_of > cells_of / 10 && held_of < cells_of * 9 / 10;
            late += frames >= 15 && held_of > cells_of / 10;
            std::printf("     a marker after %d turns: %d of %d cells held\n", frames - 11, held_of, cells_of);
            Check(pieces(m) > 0.95f, "the HUD beside it stays held");
        }
        Check(torn == 0 && late == 0, "a marker in the world is never torn, and goes with the scenery");
        // What the pieces cost, at most: a solid thing over just under a sixth of the screen, one as big as Village's HUD, and the whole screen. For 3440 x 1440 (5.4 times the cells).
        for (const UINT wide : {64u, 200u, W}) {
            const auto solid = [&](int, UINT x, UINT) { return x < wide; };
            double ms[2] = {};
            for (int k = 0; k < 2; ++k) {
                const auto t = std::chrono::steady_clock::now();
                Play(2, solid, yaw, pitch, 0.0f, k ? 201 : 1);
                ms[k] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
            }
            const double each = (ms[1] - ms[0]) / 400.0 * 5.375;
            std::printf("     the pieces with %u%% of the screen drawn: about %.2f ms at 3440 x 1440\n", 100 * wide / W, each);
        }
        // Smoke drifts over the places of a HUD that is gone.
        const auto smoke = [&](int f, UINT x, UINT y) { return world(f - 14, x, y, -0.35f, 0.45f, 0.6f, 0.99f); };
        const Played over = Play(18, [&](int f, UINT x, UINT y) { return f < 10 ? hud(x, y) : f >= 14 && smoke(f, x, y); }, yaw, pitch);
        std::printf("     smoke over the places of a HUD that is gone: %u cells drawn, %u held\n", over.now, over.held);
        Check(over.now > 500 && over.held < over.now / 20, "smoke over the places of a HUD that is gone goes with the scenery");
    }
}
}  // namespace

// The HUD mask (kCoverage) of a wide see-through panel whose edges fade out: held in full when it is known to be HUD, and never beside it.
void SoftHudTest() {
    auto cover = g.Shader(hsf::reflex2::shaders::kCoverage, "main");
    const auto scene = [](UINT x, UINT y) { return Float4{0.4f + 0.1f * std::sin(x * 0.02f), 0.5f, 0.3f + 0.2f * y / H, 1}; };
    const auto alpha = [](UINT x, UINT y) {
        const float dx = std::fabs(float(x) - 640.0f) / 300.0f, dy = std::fabs(float(y) - 360.0f) / 150.0f;
        return 0.5f * std::clamp(2.0f - 2.0f * std::max(dx, dy), 0.0f, 1.0f);
    };
    float share[2] = {};
    UINT beside = 0;
    for (UINT known = 0; known < 2; ++known) {
        auto less = g.Picture(4, scene), frame = g.Picture(4, [&](UINT x, UINT y) {
            const Float4 c = scene(x, y);
            const float k = 1 - alpha(x, y);
            return Float4{c.x * k, c.y * k, c.z * k, 1};
        });
        auto out = g.Texture(DXGI_FORMAT_R32G32B32A32_FLOAT, true);
        auto stats = g.Buffer(512, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        g.Srv(0, frame.Get());
        g.Srv(1, less.Get());
        g.Srv(2, nullptr);
        g.Srv(3, nullptr);
        g.Uav(4, nullptr);
        g.Raw(5, stats.Get());
        g.Uav(6, out.Get());
        g.Raw(7, nullptr);
        g.Bind();
        struct {
            UINT w, h;
            float threshold;
            UINT radius, mode, strict, known, unused;
        } c{W, H, known ? 0.01f : 0.03f, 1, 1, known ? 0u : 1u, known, 0};
        g.list->SetComputeRoot32BitConstants(0, 8, &c, 0);
        g.list->SetComputeRootDescriptorTable(1, g.At(0));
        g.list->SetComputeRootDescriptorTable(2, g.At(4));
        g.list->SetPipelineState(cover.Get());
        g.list->Dispatch((W + 15) / 16, (H + 15) / 16, 1);
        g.Uavs();
        const auto r = g.Read(out.Get());
        g.keep.clear();
        UINT n = 0, on = 0;
        for (UINT y = 0; y < H; ++y)
            for (UINT x = 0; x < W; ++x) {
                const float a = alpha(x, y);
                if (a > 0.05f) ++n, on += r[y * W + x].w > 0.5f;
                if (known && x > 2 && x + 3 < W && (x < 335 || x > 945 || y < 205 || y > 515) && r[y * W + x].w > 0.5f) ++beside;
            }
        share[known] = float(on) / n;
    }
    std::printf("     a soft panel: %.0f%% of it in the mask by the old check, %.0f%% once it is known to be HUD\n", 100 * share[0], 100 * share[1]);
    Check(share[1] > 0.99f && beside == 0, "a soft panel known to be HUD is held in full, and nothing beside it");
}

// The HUD-less picture rebuilt in the screen's colours (kForeign): behind the HUD the scene must come out as the last pass would have shown it.
// `scenery`: nothing is known to stay on the screen, so what was drawn belongs to the scenery and must be left in.
void RebuildTest(bool scenery) {
    auto clear = g.Shader(hsf::reflex2::shaders::kForeign, "clear_main"), gather = g.Shader(hsf::reflex2::shaders::kForeign, "gather_main"),
         build = g.Shader(hsf::reflex2::shaders::kForeign, "build_main");
    const auto scene = [](UINT x, UINT y) { return Float4{0.02f + 4.0f * x / W, 0.1f + 2.0f * y / H, 0.5f + 0.3f * std::sin(x * 0.01f), 1}; };
    const auto hud = [](UINT x, UINT y) { return x >= 100 && x < 500 && y >= 100 && y < 300; };
    const auto own = [&](UINT x, UINT y) { return hud(x, y) ? Float4{6, 6, 0.2f, 1} : scene(x, y); };
    const auto tone = [](Float4 c) { return Float4{c.x / (1 + c.x), c.y / (1 + c.y), c.z / (1 + c.z), 1}; };
    auto before = g.Picture(4, scene), after = g.Picture(4, own), shown = g.Picture(4, [&](UINT x, UINT y) { return tone(own(x, y)); });
    auto out = g.Texture(DXGI_FORMAT_R32G32B32A32_FLOAT, true);
    auto bins = g.Buffer(3 * 256 * 8, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    g.Srv(0, before.Get());
    g.Srv(1, after.Get());
    g.Srv(2, shown.Get());
    g.Srv(3, nullptr);
    g.Uav(4, out.Get());
    g.Raw(5, bins.Get());
    auto steady = g.Buffer(((W + 3) / 4) * ((H + 3) / 4) * 4, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    g.Raw(6, steady.Get());
    g.Raw(7, nullptr);
    g.Bind();
    const UINT size[3] = {W, H, scenery ? 1u : 0u};
    g.list->SetComputeRoot32BitConstants(0, 3, size, 0);
    g.list->SetComputeRootDescriptorTable(1, g.At(0));
    g.list->SetComputeRootDescriptorTable(2, g.At(4));
    g.list->SetPipelineState(clear.Get());
    g.list->Dispatch(6, 1, 1);
    g.Uavs();
    g.list->SetPipelineState(gather.Get());
    g.list->Dispatch((W / 2 + 16) / 16, (H / 2 + 16) / 16, 1);
    g.Uavs();
    g.list->SetPipelineState(build.Get());
    g.list->Dispatch((W + 15) / 16, (H + 15) / 16, 1);
    const auto r = g.Read(out.Get());
    g.keep.clear();
    float off = 0;
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W; ++x) {
            const Float4 want = tone(scenery ? own(x, y) : scene(x, y)), got = r[y * W + x];
            off = std::max({off, std::fabs(got.x - want.x), std::fabs(got.y - want.y), std::fabs(got.z - want.z)});
        }
    if (scenery) {
        Check(off < 0.0001f, "what goes with the scenery is left in the HUD-less picture");
        return;
    }
    std::printf("     the rebuilt scene is off by %.4f at most; behind the HUD %.3f, wanted %.3f, the HUD itself %.3f\n", off, r[200 * W + 300].x, tone(scene(300, 200)).x, tone(own(300, 200)).x);
    Check(off < 0.01f, "the scene behind the HUD is rebuilt in the screen's colours");
}

int main() {
    g.Start();
    RebuildTest(false);
    RebuildTest(true);
    SteadyTests();
    SoftHudTest();
    BendTests();
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
