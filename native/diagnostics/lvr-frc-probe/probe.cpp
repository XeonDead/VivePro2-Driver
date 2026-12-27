#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
#include <map>

using Microsoft::WRL::ComPtr;

namespace {

template <typename Ret, typename... Args>
Ret vcall(void* obj, size_t slot, Args... args) {
	using Fn = Ret(__fastcall*)(void*, Args...);
	void** vtable = *reinterpret_cast<void***>(obj);
	return reinterpret_cast<Fn>(vtable[slot])(obj, args...);
}

struct Variant {
	int32_t type;
	int32_t pad;
	uint64_t v0;
	uint64_t v1;
};

Variant VarInt(int64_t x) { Variant v{}; v.type = 2; v.v0 = static_cast<uint64_t>(x); return v; }
Variant VarBool(bool b) { Variant v{}; v.type = 1; v.v0 = b ? 1 : 0; return v; }
int SetI(void* obj, const wchar_t* name, int64_t x) { Variant v = VarInt(x); return vcall<int>(obj, 3, name, v); }
int SetB(void* obj, const wchar_t* name, bool b) { Variant v = VarBool(b); return vcall<int>(obj, 3, name, v); }
void ReleaseAmf(void* p) { if (p) vcall<uint32_t>(p, 1); }

double qpc_ms() {
	static LARGE_INTEGER fq{};
	if (!fq.QuadPart) QueryPerformanceFrequency(&fq);
	LARGE_INTEGER t{};
	QueryPerformanceCounter(&t);
	return static_cast<double>(t.QuadPart) * 1000.0 / static_cast<double>(fq.QuadPart);
}

const uint32_t kBgPx = 80 | (80u << 8) | (80u << 16) | 0xff000000u;

void DrawFrameCpu(std::vector<uint8_t>& buf, int W, int H, int k, int dxPerFrame) {
	int pitch = W * 4;
	// fill bg
	for (int y = 0; y < H; ++y) {
		uint32_t* row = reinterpret_cast<uint32_t*>(buf.data() + static_cast<size_t>(y) * pitch);
		for (int x = 0; x < W; ++x) row[x] = kBgPx;
	}
	// barcode bits of k at top-left: bar b at x = 20 + b*30, width 20, y 10..50 -> white 240 if bit set else 0
	for (int b = 0; b < 8; ++b) {
		bool bit = ((k >> b) & 1) != 0;
		uint32_t c = bit ? 0xff00f0f0u : 0xff000000u; // bright vs black (avoid blue channel for bg measure)
		for (int y = 10; y < 50; ++y) {
			uint32_t* row = reinterpret_cast<uint32_t*>(buf.data() + static_cast<size_t>(y) * pitch);
			for (int x = 20 + b * 30; x < 40 + b * 30; ++x) row[x] = c;
		}
	}
	// moving square: center = 300 + dxPerFrame*k, size 100x100, white 240, blue channel 240
	int sqX = 300 + dxPerFrame * k;
	for (int y = H / 2 - 50; y < H / 2 + 50; ++y) {
		uint32_t* row = reinterpret_cast<uint32_t*>(buf.data() + static_cast<size_t>(y) * pitch);
		for (int x = sqX - 50; x < sqX + 50; ++x) {
			if (x >= 0 && x < W) row[x] = 0xfff0f0f0u;
		}
	}
}

struct FrameInfo {
	double pts = -1; // in input frame units: input k had SetPts((k+1)*83333)
	int kFromBars = -1;
	double barBit0Val = 0, barBgVal = 0;
	double sqCx = -1, brightCnt = 0;
	int memType = -1, fmt = -1, dupRet = -999;
};

FrameInfo ReadFrameInfo(void* data, int W, int H, int dxPerFrame) {
	FrameInfo fi{};
	fi.pts = static_cast<double>(vcall<int64_t>(data, 20)) / 83333.0 - 1.0;
	fi.memType = vcall<int>(data, 13);
	fi.fmt = vcall<int>(data, 23);
	void* hs = nullptr;
	void* src = data;
	if (fi.memType != 1) {
		fi.dupRet = vcall<int>(data, 14, 1, &hs);
		if (fi.dupRet != 0 || !hs) return fi;
		src = hs;
	}
	void* plane = vcall<void*>(src, 25, static_cast<size_t>(0));
	if (!plane) { if (hs) ReleaseAmf(hs); return fi; }
	uint8_t* base = static_cast<uint8_t*>(vcall<void*>(plane, 4));
	int hp = vcall<int>(plane, 10);
	if (base && hp >= W * 4) {
		// read 8 bar centers at y=30
		int kbits = 0;
		int bitVals[8];
		const uint32_t* r30 = reinterpret_cast<const uint32_t*>(base + 30 * hp);
		for (int b = 0; b < 8; ++b) {
			int v = static_cast<int>(r30[20 + b * 30 + 10] & 0xff); // blue channel = 240 when set
			bitVals[b] = v;
			if (v > 120) kbits |= (1 << b);
		}
		fi.barBit0Val = bitVals[0];
		fi.barBgVal = r30[500] & 0xff;
		fi.kFromBars = kbits;

		double sx = 0, sy = 0;
		int n = 0;
		for (int y = H / 2 - 80; y < H / 2 + 80; y += 2) {
			const uint32_t* row = reinterpret_cast<const uint32_t*>(base + y * hp);
			for (int x = 0; x < W; x += 2) {
				if ((row[x] & 0xff) > 170) { sx += x; sy += y; ++n; }
			}
		}
		fi.brightCnt = static_cast<double>(n * 4);
		fi.sqCx = n ? (sx / n) : -1;
	}
	if (hs) ReleaseAmf(hs);
	(void)dxPerFrame;
	return fi;
}

void RunDecode(void* fac, void* ctx, ID3D11Device* d3d, int eng, bool adv, int mode, bool useFuture, int frcRenderMode, int W, int H, int numFrames, int dxPerFrame) {
	printf("\n=== DECODE eng=%d adv=%d mode=%d fut=%d renderMode=%d %dx%d n=%d dx=%d ===\n",
		eng, (int)adv, mode, (int)useFuture, frcRenderMode, W, H, numFrames, dxPerFrame);

	void* comp = nullptr;
	if (vcall<int>(fac, 1, ctx, L"AMFFRC", &comp) != 0 || !comp) return;
	SetI(comp, L"FRCEngineType", eng);
	SetB(comp, L"FRCAlgorithmAdvanced", adv);
	SetI(comp, L"FRCMode", mode);
	SetB(comp, L"FRCUseFutureFrame", useFuture);
	if (frcRenderMode >= 0) SetI(comp, L"FRCRenderMode", frcRenderMode);

	int ri = vcall<int>(comp, 17, 3, W, H);
	printf("Init ret=%d\n", ri);
	if (ri != 0) { ReleaseAmf(comp); return; }

	const int kTex = 64;
	std::vector<ComPtr<ID3D11Texture2D>> texs(kTex);
	ComPtr<ID3D11DeviceContext> imm;
	d3d->GetImmediateContext(&imm);
	std::vector<uint8_t> buf(static_cast<size_t>(W) * H * 4);
	for (int k = 0; k < kTex; ++k) {
		D3D11_TEXTURE2D_DESC td{};
		td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
		td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		d3d->CreateTexture2D(&td, nullptr, &texs[k]);
		DrawFrameCpu(buf, W, H, k, dxPerFrame);
		imm->UpdateSubresource(texs[k].Get(), 0, nullptr, buf.data(), W * 4, 0);
	}
	imm->Flush();
	imm->Release();

	// Expected square center for input k is 300 + dxPerFrame*k (pixel centroid ~ -0.5)
	double tSubFirst[64];
	for (int i = 0; i < 64; ++i) tSubFirst[i] = -1;
	int outIdx = 0;
	for (int step = 0; step < numFrames; ++step) {
		void* wrap = nullptr;
		vcall<int>(ctx, 49, texs[step % kTex].Get(), &wrap, nullptr);
		vcall<void>(wrap, 19, static_cast<int64_t>((step + 1) * 83333));
		int rs = -1;
		double tFirstTry = 0;
		for (int attempt = 0; attempt < 200; ++attempt) {
			double ta = qpc_ms();
			rs = vcall<int>(comp, 22, wrap);
			double tb = qpc_ms();
			if (attempt == 0) tFirstTry = tb - ta;
			if (rs != 25) break; // 25 = AMF_INPUT_FULL -> retry (outputs drained below on next outer iter, or inline drain)
			// drain one output inline when INPUT_FULL to unblock
			void* o2 = nullptr;
			int rq2 = vcall<int>(comp, 23, &o2);
			if (rq2 == 0 && o2) {
				if (step < 32 && outIdx < 48) {
					FrameInfo ofi = ReadFrameInfo(o2, W, H, dxPerFrame);
					printf("  [inline drain] out#%d ptsFr=%.2f barsK=%d(bar0=%.0f) sqCx=%.1f cnt=%.0f FB=%d\n",
						outIdx, ofi.pts, ofi.kFromBars, ofi.barBit0Val, ofi.sqCx, ofi.brightCnt, (int)(ofi.barBgVal != 80));
				}
				++outIdx;
				ReleaseAmf(o2);
			}
		}
		if (step < 64) tSubFirst[step] = tFirstTry;
		if (step < 20 && rs != 0) printf("  SubmitInput step=%d ret=%d\n", step, rs);
		ReleaseAmf(wrap);

		for (int q = 0; q < 8; ++q) {
			void* out = nullptr;
			int rq = vcall<int>(comp, 23, &out);
			if (rq != 0 || !out) { if (out) ReleaseAmf(out); break; }
			Variant vfb{};
			int rfb = vcall<int>(out, 4, L"FRCFallbackOutput", &vfb);
			bool hasFb = (rfb == 0 && vfb.type == 12 && vfb.v0 != 0);
			FrameInfo fi = ReadFrameInfo(out, W, H, dxPerFrame);
			printf("  [normal] out#%d step=%2d ptsFr=%.2f barsK=%2d(bar0=%3.0f bg=%3.0f) sqCx=%6.1f cnt=%6.0f mem=%d | FB=%d",
				outIdx, step, fi.pts, fi.kFromBars, fi.barBit0Val, fi.barBgVal, fi.sqCx, fi.brightCnt, fi.memType, hasFb ? 1 : 0);
			if (hasFb) {
				void* fbData = reinterpret_cast<void*>(vfb.v0);
				struct { uint32_t d1; uint16_t d2, d3; uint8_t b[8]; } iidSurf = {0x3075dbe3, 0x8718, 0x4cfa, {0x86,0xfb,0x21,0x14,0xc0,0xa5,0xa4,0x51}};
				void* fbSurf = nullptr;
				int rqi = vcall<int>(fbData, 2, &iidSurf, &fbSurf);
				if (rqi == 0 && fbSurf) {
					FrameInfo ffi = ReadFrameInfo(fbSurf, W, H, dxPerFrame);
					printf(" | fbSurf(ptsFr=%.2f mem=%d fmt=%d dupRet=%d barsK=%d sqCx=%.1f)", ffi.pts, ffi.memType, ffi.fmt, ffi.dupRet, ffi.kFromBars, ffi.sqCx);
					ReleaseAmf(fbSurf);
				} else {
					printf(" | fbQI ret=%d", rqi);
				}
			}
			printf("\n");
			++outIdx;
			ReleaseAmf(out);
		}
	}
	double sumT0 = 0; int nT0 = 0;
	for (int i = 0; i < numFrames && i < 64; ++i) if (tSubFirst[i] >= 0) { sumT0 += tSubFirst[i]; ++nT0; }
	printf("  avgSubmitFirstAttemptMs=%.3f over %d frames\n", nT0 ? sumT0 / nT0 : -1.0, nT0);
	printf("  compFRCInfo final: ");
	Variant vi{}; int rc = vcall<int>(comp, 4, L"FRCInfo", &vi);
	printf("ret=%d type=%d val=%lld\n", rc, vi.type, (long long)vi.v0);
	fflush(stdout);

	vcall<int>(comp, 19);
	ReleaseAmf(comp);
}

} // namespace

int main() {
	setvbuf(stdout, nullptr, _IONBF, 0);
	ComPtr<IDXGIFactory1> factory;
	CreateDXGIFactory1(__uuidof(IDXGIFactory1), &factory);
	ComPtr<IDXGIAdapter1> chosen;
	for (UINT i = 0;; ++i) {
		ComPtr<IDXGIAdapter1> ad;
		if (FAILED(factory->EnumAdapters1(i, &ad))) break;
		DXGI_ADAPTER_DESC1 d{};
		ad->GetDesc1(&d);
		if (d.VendorId == 0x1002 && !chosen) chosen = ad;
	}
	ComPtr<ID3D11Device> dev;
	ComPtr<ID3D11DeviceContext> imm;
	D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
	if (FAILED(D3D11CreateDevice(chosen.Get(), chosen ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
		&fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &imm))) return 1;

	HMODULE hAmf = LoadLibraryA("amfrt64.dll");
	if (!hAmf) return 1;
	auto AMFInitFn = reinterpret_cast<int(__fastcall*)(uint64_t, void**)> (GetProcAddress(hAmf, "AMFInit"));
	void* fac = nullptr;
	if (AMFInitFn(0x1000300000006ull, &fac) != 0 || !fac) return 1;
	void* ctx = nullptr;
	if (vcall<int>(fac, 0, &ctx) != 0 || !ctx) return 1;
	if (vcall<int>(ctx, 18, dev.Get(), 110) != 0) return 1;

	const int W = 1280, H = 960;
	RunDecode(fac, ctx, dev.Get(), 1, false, 3, true, -1, W, H, 16, 20);  // x2 PRESENT, useFuture=true
	RunDecode(fac, ctx, dev.Get(), 1, false, 3, false, -1, W, H, 16, 20); // x2 PRESENT, useFuture=false (extrapolation?)
	printf("DONE\n");
	return 0;
}
