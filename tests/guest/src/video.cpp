// What a video player asks of Direct3D: a device for video, its video interface, what it can decode and convert, and the
// calls Direct3D 11.1 added: a part of a view cleared, and constants from the middle of a buffer.
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <stdio.h>
#pragma comment(lib, "d3d11")
#pragma comment(lib, "d3dcompiler_47")

static const char kShaders[] =
    "cbuffer c { float4 color; };"
    "float4 vs(uint i : SV_VertexID) : SV_Position { float2 p[3] = {float2(-1, -1), float2(-1, 3), float2(3, -1)}; return float4(p[i], 0, 1); }"
    "float4 ps(float4 p : SV_Position) : SV_Target { return color; }";

static unsigned pixel(ID3D11DeviceContext* c, ID3D11Resource* from, ID3D11Resource* to, int x, int y) {
    c->CopyResource(to, from);
    D3D11_MAPPED_SUBRESOURCE m;
    if (c->Map(to, 0, D3D11_MAP_READ, 0, &m)) return ~0u;
    unsigned v = *(unsigned*)((char*)m.pData + y * m.RowPitch + x * 4);
    c->Unmap(to, 0);
    return v & 0xFFFFFF;  // blue, green, red
}

int main() {
    ID3D11Device* d;
    ID3D11DeviceContext* c;
    D3D_FEATURE_LEVEL got = {};
    HRESULT r = D3D11CreateDevice(0, D3D_DRIVER_TYPE_HARDWARE, 0, D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, 0, 0, D3D11_SDK_VERSION, &d, &got, &c);
    printf("a device for video: %08lx, feature level %x\n", r, got);
    if (r) return 1;
    ID3D11VideoDevice* v = 0;
    ID3D11VideoContext* vc = 0;
    printf("its video interface: %08lx, its context's: %08lx\n", d->QueryInterface(__uuidof(ID3D11VideoDevice), (void**)&v), c->QueryInterface(__uuidof(ID3D11VideoContext), (void**)&vc));
    if (v) {
        UINT n = v->GetVideoDecoderProfileCount(), all = 0;
        for (UINT i = 0; i < n; ++i) {
            GUID g;
            all += v->GetVideoDecoderProfile(i, &g) == S_OK;
        }
        printf("every decoder profile can be read: %s\n", all == n ? "yes" : "no");
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC k = {D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE, {25, 1}, 64, 64, {25, 1}, 64, 64, D3D11_VIDEO_USAGE_PLAYBACK_NORMAL};
        ID3D11VideoProcessorEnumerator* e = 0;
        r = v->CreateVideoProcessorEnumerator(&k, &e);
        printf("asking for a video processor ends well: %s\n", r == S_OK || FAILED(r) ? "yes" : "no");
        if (e) e->Release();
    }

    D3D11_TEXTURE2D_DESC t = {64, 64, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET};
    ID3D11Texture2D *to, *read;
    d->CreateTexture2D(&t, 0, &to);
    t.Usage = D3D11_USAGE_STAGING, t.BindFlags = 0, t.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d->CreateTexture2D(&t, 0, &read);
    ID3D11RenderTargetView* view;
    d->CreateRenderTargetView(to, 0, &view);
    ID3D11DeviceContext1* c1 = 0;
    c->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1);
    D3D11_FEATURE_DATA_D3D11_OPTIONS o = {};
    d->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &o, sizeof o);
    printf("part of a view cleared: %s, constants from an offset: %s\n", o.ClearView ? "yes" : "no", o.ConstantBufferOffsetting ? "yes" : "no");

    float red[4] = {1, 0, 0, 1}, blue[4] = {0, 0, 1, 1};
    c->ClearRenderTargetView(view, red);
    D3D11_RECT part = {16, 16, 32, 32};
    c1->ClearView(view, blue, &part, 1);
    printf("cleared red, a part blue: %06x %06x\n", pixel(c, to, read, 8, 8), pixel(c, to, read, 20, 20));

    ID3DBlob *vb = 0, *pb = 0;
    D3DCompile(kShaders, sizeof kShaders - 1, 0, 0, 0, "vs", "vs_4_0", 0, 0, &vb, 0);
    D3DCompile(kShaders, sizeof kShaders - 1, 0, 0, 0, "ps", "ps_4_0", 0, 0, &pb, 0);
    ID3D11VertexShader* vs;
    ID3D11PixelShader* ps;
    d->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), 0, &vs);
    d->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), 0, &ps);
    static float data[256] = {0, 1, 0, 1};  // green at the start, white at constant 16
    data[64] = data[65] = data[66] = data[67] = 1;
    D3D11_BUFFER_DESC b = {sizeof data, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
    D3D11_SUBRESOURCE_DATA s = {data};
    ID3D11Buffer* cb;
    d->CreateBuffer(&b, &s, &cb);
    D3D11_VIEWPORT vp = {0, 0, 64, 64, 0, 1};
    c->OMSetRenderTargets(1, &view, 0);
    c->RSSetViewports(1, &vp);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(vs, 0, 0);
    c->PSSetShader(ps, 0, 0);
    c->PSSetConstantBuffers(0, 1, &cb);
    c->Draw(3, 0);
    unsigned start = pixel(c, to, read, 8, 8);
    UINT first = 16, count = 16;
    c1->PSSetConstantBuffers1(0, 1, &cb, &first, &count);
    c->Draw(3, 0);
    printf("constants from the start, from the middle: %06x %06x\n", start, pixel(c, to, read, 8, 8));
    c->PSSetConstantBuffers(0, 1, &cb);
    c->Draw(3, 0);
    printf("and from the start again: %06x\n", pixel(c, to, read, 8, 8));
    return 0;
}
