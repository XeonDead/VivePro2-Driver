#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_4.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <vector>
#include <string>
#include <algorithm>
#include <numeric>
#include <map>
#include <unordered_map>

#include "LiquidVR.h"

namespace {

using Microsoft::WRL::ComPtr;

constexpr uint64_t kAlvrVersion11 = (1ull << 48) | (11ull << 16);

template <typename Ret, typename... Args>
Ret vcall(void* obj, size_t slot, Args... args) {
	using Fn = Ret(__fastcall*)(void*, Args...);
	void** vtable = *reinterpret_cast<void***>(obj);
	return reinterpret_cast<Fn>(vtable[slot])(obj, args...);
}

double qpc_ms() {
	static LARGE_INTEGER fq{};
	if (!fq.QuadPart) QueryPerformanceFrequency(&fq);
	LARGE_INTEGER t{};
	QueryPerformanceCounter(&t);
	return static_cast<double>(t.QuadPart) * 1000.0 / static_cast<double>(fq.QuadPart);
}

struct Nv12Target {
	ComPtr<ID3D11Texture2D> tex;
	ComPtr<ID3D11RenderTargetView> rtvY;
	ComPtr<ID3D11RenderTargetView> rtvUV;
	ALVRSurface* surf = nullptr;
	uint32_t w = 0, h = 0;
};

const char* kShaderSrc = R"(
cbuffer ShiftCB : register(b0) { float2 gShift; float2 gDim; };
struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
VSOut VSMain(uint id : SV_VertexID) {
	VSOut o;
	float2 p = float2((float)((id << 1) & 2), (float)(id & 2));
	o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
	o.uv = p;
	return o;
}
float hash2(float2 p) {
	return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453);
}
float vnoise(float2 p) {
	float2 i = floor(p), f = frac(p);
	float2 u = f * f * (3.0 - 2.0 * f);
	return lerp(lerp(hash2(i), hash2(i + float2(1,0)), u.x),
	            lerp(hash2(i + float2(0,1)), hash2(i + float2(1,1)), u.x), u.y);
}
float4 PSY(VSOut i) : SV_TARGET {
	float2 p = i.uv * gDim - gShift;
	float v = 0.6 * vnoise(p / 7.0) + 0.4 * vnoise(p / 31.0);
	return float4(v, v, v, 1.0);
}
float4 PSUV(VSOut i) : SV_TARGET {
	return float4(0.5, 0.5, 0.0, 1.0);
}
)";

bool compile_shaders(ID3D11Device* dev, ComPtr<ID3D11VertexShader>& vs, ComPtr<ID3D11PixelShader>& psY, ComPtr<ID3D11PixelShader>& psUV, ComPtr<ID3D11Buffer>& shiftCb) {
	ID3DBlob* vsb = nullptr; ID3DBlob* psYb = nullptr; ID3DBlob* psUVb = nullptr; ID3DBlob* err = nullptr;
	if (FAILED(D3DCompile(kShaderSrc, strlen(kShaderSrc), nullptr, nullptr, nullptr, "VSMain", "vs_4_0", 0, 0, &vsb, &err))) { if (err) err->Release(); return false; }
	if (FAILED(D3DCompile(kShaderSrc, strlen(kShaderSrc), nullptr, nullptr, nullptr, "PSY", "ps_4_0", 0, 0, &psYb, &err))) { if (err) err->Release(); vsb->Release(); return false; }
	if (FAILED(D3DCompile(kShaderSrc, strlen(kShaderSrc), nullptr, nullptr, nullptr, "PSUV", "ps_4_0", 0, 0, &psUVb, &err))) { if (err) err->Release(); vsb->Release(); psYb->Release(); return false; }
	bool ok = SUCCEEDED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs)) &&
		SUCCEEDED(dev->CreatePixelShader(psYb->GetBufferPointer(), psYb->GetBufferSize(), nullptr, &psY)) &&
		SUCCEEDED(dev->CreatePixelShader(psUVb->GetBufferPointer(), psUVb->GetBufferSize(), nullptr, &psUV));
	vsb->Release(); psYb->Release(); psUVb->Release();

	D3D11_BUFFER_DESC cbd{};
	cbd.ByteWidth = 16;
	cbd.Usage = D3D11_USAGE_DYNAMIC;
	cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	return ok && SUCCEEDED(dev->CreateBuffer(&cbd, nullptr, &shiftCb));
}

bool make_nv12_target(ID3D11Device* dev, uint32_t w, uint32_t h, Nv12Target& t) {
	t.w = w; t.h = h;
	D3D11_TEXTURE2D_DESC td{};
	td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
	td.Format = DXGI_FORMAT_NV12;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
	if (FAILED(dev->CreateTexture2D(&td, nullptr, &t.tex))) return false;

	D3D11_RENDER_TARGET_VIEW_DESC rd{};
	rd.Format = DXGI_FORMAT_R8_UNORM;
	rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
	rd.Texture2D.MipSlice = 0;
	if (FAILED(dev->CreateRenderTargetView(t.tex.Get(), &rd, &t.rtvY))) return false;
	rd.Format = DXGI_FORMAT_R8G8_UNORM;
	if (FAILED(dev->CreateRenderTargetView(t.tex.Get(), &rd, &t.rtvUV))) return false;
	return true;
}

void render_nv12(ID3D11DeviceContext* ctx, Nv12Target& t, ID3D11VertexShader* vs, ID3D11PixelShader* psY, ID3D11PixelShader* psUV, ID3D11Buffer* cb, float dx, float dy, uint32_t w, uint32_t h, bool doFlush = true) {
	D3D11_MAPPED_SUBRESOURCE ms{};
	float v[4] = {dx, dy, static_cast<float>(w), static_cast<float>(h)};
	if (SUCCEEDED(ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
		memcpy(ms.pData, v, sizeof(v));
		ctx->Unmap(cb, 0);
	}
	D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
	ctx->RSSetViewports(1, &vp);
	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->VSSetShader(vs, nullptr, 0);
	ID3D11Buffer* cbs[1] = {cb};
	ctx->PSSetConstantBuffers(0, 1, cbs);
	ID3D11RenderTargetView* yv[1] = {t.rtvY.Get()};
	ctx->OMSetRenderTargets(1, yv, nullptr);
	ctx->PSSetShader(psY, nullptr, 0);
	ctx->Draw(3, 0);
	ID3D11RenderTargetView* uv[1] = {t.rtvUV.Get()};
	ctx->OMSetRenderTargets(1, uv, nullptr);
	ctx->PSSetShader(psUV, nullptr, 0);
	ctx->Draw(3, 0);
	ID3D11RenderTargetView* nullRtv[1] = {nullptr};
	ctx->OMSetRenderTargets(1, nullRtv, nullptr);
	if (doFlush) ctx->Flush();
}

bool open_alvr_surface_for_target(ALVRComputeContext* cc, Nv12Target& t) {
	ComPtr<IDXGIResource> xr;
	if (SUCCEEDED(t.tex.As(&xr))) {
		HANDLE h = nullptr;
		if (SUCCEEDED(xr->GetSharedHandle(&h)) && h) {
			ALVROpenSurfaceDesc osd{};
			osd.sharedHandle = h;
			osd.format = ALVR_FORMAT_NV12;
			osd.surfaceFlags = ALVR_SURFACE_SHADER_INPUT;
			osd.openFlags = ALVR_OPEN_SHARED_NONE;
			osd.shaderInputFormat = ALVR_FORMAT_UNKNOWN;
			osd.shaderOutputFormat = ALVR_FORMAT_UNKNOWN;
			osd.sliceCount = 1;
			osd.mipCount = 1;
			osd.sampleCount = 1;
			osd.type = ALVR_SURFACE_2D;
			ALVR_RESULT r = cc->OpenSharedSurface(&osd, &t.surf);
			printf("OpenSharedSurface NV12 ret=%d surf=%p\n", (int)r, (void*)t.surf);
			if (r == ALVR_OK && t.surf) {
				ID3D11Resource* p = nullptr;
				ALVR_RESULT gr = t.surf->GetApiResource(ALVR_RENDER_API_D3D11, &p);
				D3D11_TEXTURE2D_DESC got{};
				if (p) { static_cast<ID3D11Texture2D*>(p)->GetDesc(&got); static_cast<ID3D11Texture2D*>(p)->Release(); }
				printf("  surf GetApiResource(1) ret=%d ptr=%p fmt=%u (want NV12=%u) %ux%u\n", (int)gr, (void*)p, (unsigned)got.Format, (unsigned)DXGI_FORMAT_NV12, got.Width, got.Height);
				return gr == ALVR_OK && got.Format == DXGI_FORMAT_NV12;
			}
		}
	}
	return false;
}

struct MvBuf {
	ALVRBuffer* alvr = nullptr;
	ComPtr<ID3D11Buffer> d3;
	uint32_t byteWidth = 0;
	uint32_t rawSrvOk = 0;
	uint32_t typedSrvOk = 0;
};

ID3D11Buffer* get_d3d11_buffer(ALVRBuffer* b) {
	void* p = nullptr;
	ALVR_RESULT r = b->GetApiResource(ALVR_RENDER_API_D3D11, &p);
	if (r != ALVR_OK || !p) return nullptr;
	ID3D11Buffer* db = nullptr;
	if (FAILED(static_cast<IUnknown*>(p)->QueryInterface(__uuidof(ID3D11Buffer), reinterpret_cast<void**>(&db)))) {
		static_cast<IUnknown*>(p)->Release();
		return nullptr;
	}
	static_cast<IUnknown*>(p)->Release();
	return db;
}

std::vector<uint8_t> read_bytes(ID3D11DeviceContext* ctx, ComPtr<ID3D11Buffer>& staging, uint32_t stagingBytes, ID3D11Buffer* src, uint32_t srcBytes) {
	uint32_t n = (srcBytes < stagingBytes) ? srcBytes : stagingBytes;
	if (!src || n == 0 || !staging) return {};
	ctx->CopyResource(staging.Get(), src);
	ctx->Flush();
	D3D11_MAPPED_SUBRESOURCE ms{};
	if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &ms))) return {};
	std::vector<uint8_t> out(static_cast<uint8_t*>(ms.pData), static_cast<uint8_t*>(ms.pData) + n);
	ctx->Unmap(staging.Get(), 0);
	return out;
}

struct Stats2 { double mean0 = 0, mean1 = 0, min0 = 0, max0 = 0, min1 = 0, max1 = 0, med0 = 0, med1 = 0; uint32_t nonzeroRecords = 0, records = 0; };

void print_top_pairs(const std::vector<uint8_t>& bytes, uint32_t stride, uint32_t maxRecords) {
	if (stride < 4 || stride > 64) return;
	uint32_t recs = static_cast<uint32_t>(bytes.size() / stride);
	if (recs > maxRecords) recs = maxRecords;
	std::unordered_map<uint64_t, uint32_t> counts;
	uint32_t nonzero = 0;
	for (uint32_t i = 0; i < recs; ++i) {
		int16_t a = 0, b = 0;
		memcpy(&a, bytes.data() + i * stride, 2);
		memcpy(&b, bytes.data() + i * stride + 2, 2);
		if (a || b) nonzero++;
		uint64_t key = static_cast<uint64_t>(static_cast<uint16_t>(a)) | (static_cast<uint64_t>(static_cast<uint16_t>(b)) << 16);
		counts[key]++;
	}
	std::vector<std::pair<uint64_t, uint32_t>> top(counts.begin(), counts.end());
	std::sort(top.begin(), top.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
	printf("  stride=%u scanRecs=%u nonzeroRecs=%u top5(x,y in int16 raw units):", stride, recs, nonzero);
	for (int k = 0; k < 5 && k < (int)top.size(); ++k) {
		int16_t a = (int16_t)(top[k].first & 0xffff), b = (int16_t)(top[k].first >> 16);
		printf("  (%d,%d):%u(%.1f%%)", (int)a, (int)b, top[k].second, 100.0 * top[k].second / recs);
	}
	printf("\n");
}

} // namespace

int main(int argc, char** argv) {
	uint32_t width = 1224, height = 1224;
	int iters = 400;
	bool doDump = false;
	for (int i = 1; i < argc; ++i) {
		if (std::string(argv[i]) == "--dump") doDump = true;
		else if (std::string(argv[i]) == "--width" && i + 1 < argc) width = atoi(argv[++i]);
		else if (std::string(argv[i]) == "--height" && i + 1 < argc) height = atoi(argv[++i]);
		else if (std::string(argv[i]) == "--iters" && i + 1 < argc) iters = atoi(argv[++i]);
	}
	timeBeginPeriod(1);

	HMODULE hLvr = LoadLibraryA("amdlvr64.dll");
	if (!hLvr) { printf("FAIL LoadLibrary amdlvr64 err=%lu\n", GetLastError()); return 1; }
	auto fnAlvrInit = reinterpret_cast<ALVRInit_Fn>(GetProcAddress(hLvr, "ALVRInit"));
	ALVRFactory* factory = nullptr;
	if (!fnAlvrInit || fnAlvrInit(kAlvrVersion11, reinterpret_cast<void**>(&factory)) != ALVR_OK || !factory) {
		printf("FAIL ALVRInit\n"); return 1;
	}

	using HP3DFn = ALVR_RESULT(__fastcall*)(void*, void*, uint32_t, uint32_t, uint32_t, D3D_FEATURE_LEVEL*, uint32_t, uint32_t, void**, void*, void**);
	void** fvt = *reinterpret_cast<void***>(factory);
	auto hpFn = reinterpret_cast<HP3DFn>(fvt[5]);
	D3D_FEATURE_LEVEL hpLevels[1] = { D3D_FEATURE_LEVEL_11_1 };
	ID3D11Device* hpDev = nullptr; ID3D11DeviceContext* hpCtx = nullptr;
	ALVR_RESULT hpRet = hpFn(factory, nullptr, D3D_DRIVER_TYPE_HARDWARE, 0u, 0x20u, hpLevels, 1, D3D11_SDK_VERSION, reinterpret_cast<void**>(&hpDev), nullptr, reinterpret_cast<void**>(&hpCtx));
	printf("HP3D create ret=%d dev=%p ctx=%p\n", (int)hpRet, (void*)hpDev, (void*)hpCtx);

	ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx;
	if (hpRet == ALVR_OK && hpDev && hpCtx) { dev.Attach(hpDev); ctx.Attach(hpCtx); }
	else {
		D3D_FEATURE_LEVEL lv[1] = { D3D_FEATURE_LEVEL_11_0 };
		if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, lv, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
			printf("FAIL D3D11CreateDevice\n"); return 1;
		}
	}
	ComPtr<ID3D11Multithread> mt;
	if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);

	ALVRDeviceExD3D11* deviceEx = nullptr;
	if (factory->CreateALVRDeviceExD3D11(dev.Get(), nullptr, &deviceEx) != ALVR_OK || !deviceEx) {
		printf("FAIL CreateALVRDeviceExD3D11\n"); return 1;
	}

	ALVRComputeContext* cc = nullptr;
	ALVRComputeContextDesc ccDesc{};
	ccDesc.flags = 0;
	ALVR_RESULT ccr = factory->CreateComputeContext(deviceEx, 0, &ccDesc, &cc);
	printf("CreateComputeContext ret=%d ctx=%p\n", (int)ccr, (void*)cc);
	if (ccr != ALVR_OK || !cc) { printf("FAIL no compute context\n"); return 1; }

	ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> psY, psUV; ComPtr<ID3D11Buffer> shiftCb;
	if (!compile_shaders(dev.Get(), vs, psY, psUV, shiftCb)) { printf("FAIL compile shaders\n"); return 1; }

	// Build a bank of 4 identical-recipe MV ALVRBuffers via CreateBuffer.
	ALVRBufferDesc winningDesc{};
	bool haveDesc = false;
	auto make_one_mv = [&](const ALVRBufferDesc& bd, MvBuf& mb) -> bool {
		ALVRBuffer* b = nullptr;
		ALVR_RESULT r = cc->CreateBuffer(&bd, &b);
		if (r != ALVR_OK || !b) {
			printf("  CreateBuffer fl=%u api=%u stride=%zu fmt=%u failed ret=%d\n",
				bd.bufferFlags, bd.apiSupport, bd.structureStride, (unsigned)bd.format, (int)r);
			return false;
		}
		void* p3 = nullptr;
		ALVR_RESULT r3 = b->GetApiResource(static_cast<ALVR_RENDER_API>(3), &p3);
		ID3D11Buffer* d3 = get_d3d11_buffer(b);
		D3D11_BUFFER_DESC dd{};
		if (d3) d3->GetDesc(&dd);
		printf("  CreateBuffer OK fl=%u api=%u stride=%zu fmt=%u gApi3=%d ByteWidth=%u Usage=%u Bind=%u StructStride=%u Misc=0x%x\n",
			bd.bufferFlags, bd.apiSupport, bd.structureStride, (unsigned)bd.format, (int)r3,
			dd.ByteWidth, dd.Usage, dd.BindFlags, dd.StructureByteStride, dd.MiscFlags);
		if (p3) static_cast<IUnknown*>(p3)->Release();
		if (r3 != ALVR_OK || !d3) {
			if (d3) d3->Release();
			b->Release();
			return false;
		}
		mb.alvr = b; mb.d3.Attach(d3); mb.byteWidth = dd.ByteWidth;
		D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
		sd.Format = DXGI_FORMAT_R32_TYPELESS;
		sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
		sd.BufferEx.NumElements = dd.ByteWidth / 4;
		sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
		ID3D11ShaderResourceView* srv = nullptr;
		mb.rawSrvOk = SUCCEEDED(dev->CreateShaderResourceView(mb.d3.Get(), &sd, &srv)) ? 1u : 0u;
		if (srv) srv->Release();
		sd.Format = DXGI_FORMAT_R16G16_SINT;
		sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		sd.Buffer.NumElements = dd.ByteWidth / 4;
		srv = nullptr;
		mb.typedSrvOk = SUCCEEDED(dev->CreateShaderResourceView(mb.d3.Get(), &sd, &srv)) ? 1u : 0u;
		if (srv) srv->Release();
		return true;
	};

	auto create_mv_buffers = [&](size_t byteSize, std::vector<MvBuf>& out) -> bool {
		struct Try { unsigned fl; unsigned cpu; unsigned api; size_t stride; ALVR_FORMAT fmt; };
		const Try tries[] = {
			{ALVR_BUFFER_SHADER_INPUT | ALVR_BUFFER_SHADER_OUTPUT, ALVR_CPU_ACCESS_NONE, ALVR_RESOURCE_API_D3D11, 4, ALVR_FORMAT_R32_UINT},
			{ALVR_BUFFER_SHADER_INPUT | ALVR_BUFFER_SHADER_OUTPUT, ALVR_CPU_ACCESS_NONE, ALVR_RESOURCE_API_D3D11, 8, ALVR_FORMAT_R32G32_UINT},
			{ALVR_BUFFER_SHADER_INPUT | ALVR_BUFFER_SHADER_OUTPUT, ALVR_CPU_ACCESS_NONE, ALVR_RESOURCE_API_D3D11, 4, ALVR_FORMAT_UNKNOWN},
			{ALVR_BUFFER_SHADER_INPUT | ALVR_BUFFER_SHADER_OUTPUT, ALVR_CPU_ACCESS_NONE, ALVR_RESOURCE_API_MOTION_ESTIMATOR | ALVR_RESOURCE_API_D3D11, 4, ALVR_FORMAT_R32_UINT},
			{ALVR_BUFFER_SHADER_INPUT | ALVR_BUFFER_SHADER_OUTPUT, ALVR_CPU_ACCESS_READ, ALVR_RESOURCE_API_D3D11, 4, ALVR_FORMAT_R32_UINT},
		};
		for (const auto& t : tries) {
			ALVRBufferDesc bd{};
			bd.bufferFlags = t.fl; bd.cpuAccessFlags = t.cpu; bd.apiSupport = t.api;
			bd.size = byteSize - (byteSize % (t.stride ? t.stride : 1)); bd.structureStride = t.stride; bd.format = t.fmt;
			MvBuf first;
			if (!make_one_mv(bd, first)) continue;
			out.push_back(first);
			winningDesc = bd; haveDesc = true;
			for (int k = 1; k < 4; ++k) {
				MvBuf more;
				if (!make_one_mv(bd, more)) { haveDesc = false; break; }
				out.push_back(more);
			}
			if (haveDesc) return true;
			for (auto& m : out) { m.alvr->Release(); m.d3.Reset(); }
			out.clear();
		}
		return false;
	};

	uint32_t w = width, h = height;
	const size_t mvBufBytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 2; // generous headroom for probe layout discovery
	std::vector<MvBuf> mvs;
	if (!create_mv_buffers(mvBufBytes, mvs)) {
		printf("Trying OpenSharedBuffer on own raw-capable D3D11 buffers...\n");
		for (int k = 0; k < 4; ++k) {
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = static_cast<UINT>(mvBufBytes);
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			ComPtr<ID3D11Buffer> own;
			if (FAILED(dev->CreateBuffer(&bd, nullptr, &own))) continue;
			ComPtr<IDXGIResource> xr; HANDLE sh = nullptr;
			if (FAILED(own.As(&xr)) || FAILED(xr->GetSharedHandle(&sh)) || !sh) continue;
			ALVROpenBufferDesc obd{};
			obd.sharedHandle = sh; obd.bufferFlags = ALVR_BUFFER_SHADER_INPUT; obd.structureStride = 0;
			obd.format = ALVR_FORMAT_UNKNOWN; obd.openFlags = ALVR_OPEN_SHARED_NONE;
			ALVRBuffer* b = nullptr;
			ALVR_RESULT r = cc->OpenSharedBuffer(&obd, &b);
			ID3D11Buffer* d3 = b ? get_d3d11_buffer(b) : nullptr;
			printf("OpenSharedBuffer ret=%d alvr=%p d3d=%p\n", (int)r, (void*)b, (void*)d3);
			if (r == ALVR_OK && b && d3) {
				MvBuf mb; mb.alvr = b; mb.d3.Attach(d3); mb.byteWidth = static_cast<uint32_t>(mvBufBytes);
				mvs.push_back(mb);
			} else {
				if (b) b->Release();
			}
		}
	}
	if (mvs.empty()) { printf("FAIL no usable MV ALVRBuffer\n"); return 1; }
	printf("MV buffer[0] SRV support: raw=%u typedR16G16_SINT=%u byteWidth=%u\n", mvs[0].rawSrvOk, mvs[0].typedSrvOk, mvs[0].byteWidth);
	void* mapPtr = nullptr;
	ALVR_RESULT mr = mvs[0].alvr->Map(&mapPtr);
	printf("ALVRBuffer Map ret=%d ptr=%p GetSize=%zu\n", (int)mr, mapPtr, mvs[0].alvr->GetSize());
	if (mr == ALVR_OK) mvs[0].alvr->Unmap();

	// ME instance A (pConfigDesc is null-checked by binary despite header comment; contents unused)
	uint32_t meCfgDummy = 0;
	ALVRMotionEstimator* me = nullptr;
	ALVR_RESULT mer = factory->CreateMotionEstimator(deviceEx, &meCfgDummy, &me);
	printf("CreateMotionEstimator ret=%d me=%p\n", (int)mer, (void*)me);
	if (mer != ALVR_OK || !me) { printf("FAIL CreateMotionEstimator\n"); return 1; }
	ALVRMotionEstimatorConfig cfg{w, h};
	ALVR_RESULT orr = me->Open(&cfg);
	printf("me->Open(%ux%u) ret=%d\n", w, h, (int)orr);
	if (orr != ALVR_OK) { printf("FAIL me Open ret=%d (displayless not supported?)\n", (int)orr); return 1; }
	ALVRMotionEstimatorDesc desc{};
	ALVR_RESULT gdr = me->GetDesc(&desc);
	printf("GetDesc ret=%d max=%ux%u mb=%ux%u region=%ux%u precision=%u/%u\n",
		(int)gdr, desc.maxWidthInPixels, desc.maxHeightInPixels, desc.mbWidth, desc.mbHeight,
		desc.regionWidth, desc.regionHeight, desc.precision.numerator, desc.precision.denominator);

	// NV12 surfaces
	Nv12Target prevT, curT;
	if (!make_nv12_target(dev.Get(), w, h, prevT) || !make_nv12_target(dev.Get(), w, h, curT)) { printf("FAIL make_nv12_target\n"); return 1; }
	if (!open_alvr_surface_for_target(cc, prevT) || !open_alvr_surface_for_target(cc, curT)) {
		printf("FAIL OpenSharedSurface for NV12 inputs\n"); return 1;
	}

	// Staging readback
	D3D11_BUFFER_DESC sbd{};
	sbd.ByteWidth = mvs[0].byteWidth;
	sbd.Usage = D3D11_USAGE_STAGING;
	sbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	ComPtr<ID3D11Buffer> staging;
	if (FAILED(dev->CreateBuffer(&sbd, nullptr, &staging))) { printf("FAIL staging buffer\n"); return 1; }

	const int shifts[][2] = {{16, 0}, {0, 12}, {-24, 8}};
	for (auto& sh : shifts) {
		render_nv12(ctx.Get(), prevT, vs.Get(), psY.Get(), psUV.Get(), shiftCb.Get(), 0.0f, 0.0f, w, h);
		render_nv12(ctx.Get(), curT, vs.Get(), psY.Get(), psUV.Get(), shiftCb.Get(), static_cast<float>(sh[0]), static_cast<float>(sh[1]), w, h);
		int64_t jobOut = -1;
		double t0 = qpc_ms();
		ALVR_RESULT sr = me->SubmitFrames(curT.surf, prevT.surf, mvs[0].alvr, nullptr, &jobOut);
		double t1 = qpc_ms();
		int64_t doneJob = -1;
		ALVR_RESULT qr = (sr == ALVR_OK) ? me->QueryMotionVectors(&doneJob) : sr;
		double t2 = qpc_ms();
		auto bytes = read_bytes(ctx.Get(), staging, sbd.ByteWidth, mvs[0].d3.Get(), mvs[0].byteWidth);
		printf("\nSHIFT dx=%d dy=%d subRet=%d subMs=%.3f jobOut=%lld qRet=%d queryMs=%.3f doneJob=%lld bytesRead=%zu\n",
			sh[0], sh[1], (int)sr, t1 - t0, (long long)jobOut, (int)qr, t2 - t1, (long long)doneJob, bytes.size());
		if (!bytes.empty()) {
			if (doDump) {
				char dpath[256];
				snprintf(dpath, sizeof(dpath), "C:\\Temp\\vp2-captures\\mv_dump_%ux%u_%d_%d.bin", w, h, sh[0], sh[1]);
				FILE* fp = nullptr;
				if (fopen_s(&fp, dpath, "wb") == 0 && fp) { fwrite(bytes.data(), 1, bytes.size(), fp); fclose(fp); }
			}
			size_t nzBytes = 0; for (uint8_t b : bytes) if (b) nzBytes++;
			printf("  nonzeroBytes=%zu first64hex:", nzBytes);
			for (int k = 0; k < 64 && k < (int)bytes.size(); ++k) printf(" %02x", bytes[k]);
			printf("\n");
			uint32_t expectedGrid8 = ((w + 7) / 8) * ((h + 7) / 8);
			uint32_t expectedGrid16 = ((w + 15) / 16) * ((h + 15) / 16);
			print_top_pairs(bytes, 8, expectedGrid8 * 2);
			print_top_pairs(bytes, 16, expectedGrid16 * 2);
		}
	}

	// Benchmark: serial (R=1) and pipelined (R=4) on same ME, with alternating small shifts on cur rendered once per shift pair.
	render_nv12(ctx.Get(), prevT, vs.Get(), psY.Get(), psUV.Get(), shiftCb.Get(), 0.0f, 0.0f, w, h);
	// Benchmark 1: R=1 serial
	{
		double submitMsSum = 0, queryMsSum = 0, maxSub = 0, maxQ = 0;
		const int warm = 20;
		double wall0 = 0, wall1 = 0;
		for (int i = 0; i < iters + warm; ++i) {
			int64_t jo = -1, dj = -1;
			double a = qpc_ms();
			ALVR_RESULT sr = me->SubmitFrames(curT.surf, prevT.surf, mvs[0].alvr, nullptr, &jo);
			double b = qpc_ms();
			ALVR_RESULT qr = me->QueryMotionVectors(&dj);
			double c = qpc_ms();
			if (i >= warm) {
				if (i == warm) wall0 = a;
				wall1 = c;
				submitMsSum += (b - a); queryMsSum += (c - b);
				if (b - a > maxSub) maxSub = b - a;
				if (c - b > maxQ) maxQ = c - b;
			}
			(void)sr; (void)qr;
		}
		printf("\nBENCH serial R=1 %ux%u iters=%d: avgSubMs=%.4f maxSubMs=%.4f avgQueryMs=%.4f maxQueryMs=%.4f avgCycleMs=%.4f (jobsPerSec=%.1f)\n",
			w, h, iters, submitMsSum / iters, maxSub, queryMsSum / iters, maxQ, (wall1 - wall0) / iters, 1000.0 * iters / (wall1 - wall0));
	}

	// Benchmark 2: pipelined R=4 using 4 MV buffers
	if (mvs.size() >= 4) {
		const int R = 4;
		double wall0 = 0, wall1 = 0;
		double subSum = 0, qSum = 0; int subN = 0, qN = 0;
		int submitted = 0, retired = 0;
		while (retired < iters) {
			while (submitted - retired < R && submitted < iters) {
				int s = submitted % R;
				int64_t jo = -1;
				double a = qpc_ms();
				me->SubmitFrames(curT.surf, prevT.surf, mvs[s].alvr, nullptr, &jo);
				double b = qpc_ms();
				subSum += (b - a); subN++;
				if (submitted == 0) wall0 = a;
				submitted++;
			}
			int64_t dj = -1;
			double a = qpc_ms();
			me->QueryMotionVectors(&dj);
			double b = qpc_ms();
			qSum += (b - a); qN++;
			retired++;
			wall1 = b;
		}
		double spanMs = wall1 - wall0;
		printf("BENCH pipelined R=%d %ux%u iters=%d: spanMs=%.3f avgCycleMs=%.4f (jobsPerSec=%.1f) avgSubMs=%.4f avgQueryRetireMs=%.4f\n",
			R, w, h, iters, spanMs, spanMs / iters, 1000.0 * iters / spanMs, subSum / subN, qSum / qN);
	}

	// Benchmark 3: two ME instances (L+R eyes) pipelined depth R per instance
	ALVRMotionEstimator* meR = nullptr;
	if (factory->CreateMotionEstimator(deviceEx, &meCfgDummy, &meR) == ALVR_OK && meR) {
		if (meR->Open(&cfg) == ALVR_OK) {
			const int R = 2;
			double tStart = qpc_ms(), tEnd = 0;
			int subIdx[2] = {0, 0}, retIdx[2] = {0, 0};
			double totalCycleSum = 0; int cycles = 0;
			while (retIdx[0] < iters) {
				// top up both to R outstanding each
				while (subIdx[0] - retIdx[0] < R && subIdx[0] < iters) { int64_t jo; me->SubmitFrames(curT.surf, prevT.surf, mvs[subIdx[0] % mvs.size()].alvr, nullptr, &jo); subIdx[0]++; }
				while (subIdx[1] - retIdx[1] < R && subIdx[1] < iters) { int64_t jo; meR->SubmitFrames(curT.surf, prevT.surf, mvs[(subIdx[1] + 2) % mvs.size()].alvr, nullptr, &jo); subIdx[1]++; }
				double q0 = qpc_ms();
				int64_t d0 = -1, d1 = -1;
				me->QueryMotionVectors(&d0);
				double q1 = qpc_ms();
				meR->QueryMotionVectors(&d1);
				double q2 = qpc_ms();
				if (retIdx[0] == 0 && retIdx[1] == 0) tStart = q0;
				tEnd = q2;
				retIdx[0]++; retIdx[1]++;
				if (cycles < 10) printf("  dual-cycle %d: waitL=%.3f ms waitR=%.3f ms\n", cycles, q1 - q0, q2 - q1);
				cycles++;
				totalCycleSum += (q2 - q0);
			}
			printf("BENCH dual ME instances %ux%u pairs=%d: wallPerPairMs=%.4f (pairRateHz=%.1f)\n",
				w, h, iters, (tEnd - tStart) / iters, 1000.0 * iters / (tEnd - tStart));
			meR->Close(); meR->Release();
		} else { printf("meR Open failed\n"); meR->Release(); }
	}

	// Benchmark 5: RGB->NV12 Y/UV conversion pass cost via batched CPU submit time + EVENT query GPU drain wall time.
	{
		const int N = 200;
		D3D11_QUERY_DESC eqd{}; eqd.Query = D3D11_QUERY_EVENT;
		ComPtr<ID3D11Query> ev; dev->CreateQuery(&eqd, &ev);
		for (int i = 0; i < 20; ++i) render_nv12(ctx.Get(), prevT, vs.Get(), psY.Get(), psUV.Get(), shiftCb.Get(), 0.0f, 0.0f, w, h);
		ctx->GetData(ev.Get(), nullptr, 0, 0);
		double cpuSum = 0;
		double t0 = qpc_ms();
		for (int i = 0; i < N; ++i) {
			double a = qpc_ms();
			render_nv12(ctx.Get(), prevT, vs.Get(), psY.Get(), psUV.Get(), shiftCb.Get(), static_cast<float>(i % 16), 0.0f, w, h, false);
			double b = qpc_ms();
			cpuSum += (b - a);
		}
		ctx->Flush();
		ctx->End(ev.Get());
		HRESULT evHr = S_FALSE;
		int spins = 0;
		while ((evHr = ctx->GetData(ev.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH)) == S_FALSE && spins < 50000000) {
			YieldProcessor(); spins++;
		}
		double t1 = qpc_ms();
		printf("BENCH NV12 Y/UV 2-RT pass at %ux%u: avgSubmitCpuMs=%.4f batchWallPerPassMs(CPU+GPU pipelined)=%.4f (N=%d, evHr=0x%08x)\n",
			w, h, cpuSum / N, (t1 - t0) / N, N, (unsigned)evHr);
	}

	// Benchmark 4: ONE ME instance fed interleaved L and R jobs (each with its own MV ring slot).
	// QueryMotionVectors returns doneJob ID; run until all 2*iters jobs retired, pipelined depth D jobs.
	for (int D : {4, 8}) {
		const int totalJobs = iters * 2;
		int submitted = 0, retired = 0;
		double wall0 = 0, wall1 = 0;
		while (retired < totalJobs) {
			while (submitted - retired < D && submitted < totalJobs) {
				int slot = submitted % (int)mvs.size();
				int64_t jo = -1;
				me->SubmitFrames(curT.surf, prevT.surf, mvs[slot].alvr, nullptr, &jo);
				if (submitted == 0) wall0 = qpc_ms();
				submitted++;
			}
			int64_t dj = -1;
			me->QueryMotionVectors(&dj);
			retired++;
			wall1 = qpc_ms();
		}
		double spanMs = wall1 - wall0;
		printf("BENCH single-ME interleaved L/R D=%d %ux%u eyePairs=%d: wallPerPairMs=%.4f (pairRateHz=%.1f, avgJobsPerSec=%.1f)\n",
			D, w, h, iters, spanMs / iters, 1000.0 * iters / spanMs, 1000.0 * totalJobs / spanMs);
	}

	me->Close();
	me->Release();
	if (prevT.surf) prevT.surf->Release();
	if (curT.surf) curT.surf->Release();
	for (auto& mb : mvs) if (mb.alvr) mb.alvr->Release();
	cc->Release();
	deviceEx->Release();
	timeEndPeriod(1);
	return 0;
}
