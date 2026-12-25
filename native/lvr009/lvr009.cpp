// Self-owned IVRDriverDirectModeComponent_009 + AMD LiquidVR panel presenter for Vive Pro 2.
// Built with MSVC against Valve's openvr_driver.h and AMD's LiquidVR.h so C++ vtable layout and
// interface method signatures match natively (no Rust macro / transmute vtable layer).
// Vendor D2D slots for hidden display manager/open/present are verified against this machine's
// amdlvr64.dll (same sequence as native/diagnostics/amdlvr-panel-probe/probe.cpp).

#include <windows.h>
#include <timeapi.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#pragma warning(push)
#pragma warning(disable: 4100)
#include "openvr_driver.h"
#pragma warning(pop)
#include "LiquidVR.h"

using Microsoft::WRL::ComPtr;
using LayerPerEye = vr::IVRDriverDirectModeComponent::SubmitLayerPerEye_t;

namespace {

using LogFn = void(__cdecl*)(int level, const char* msg);
LogFn g_logFn = nullptr;
using LumFn = void(__cdecl*)(float meanLum, float brightFrac);
LumFn g_lumFn = nullptr;
using VsyncFn = void(__cdecl*)(double offsetSeconds);
VsyncFn g_vsyncFn = nullptr;
using PoseFn = int(__cdecl*)(float predSeconds, float* outMat12, float* outMeta6);
PoseFn g_poseFn = nullptr;
float g_atwParam = 0.0f;
std::atomic<int> g_hpDeviceEnabled{1};
std::atomic<int> g_htcVsyncEnabled{1};
std::atomic<double> g_lastVsFenceQpc{0.0};

void log_msg(int level, const char* fmt, ...) {
	char buf[2048];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	buf[sizeof(buf) - 1] = '\0';
	if (g_logFn) g_logFn(level, buf);
}

constexpr uint64_t kAlvrVersion11 = (1ull << 48) | (11ull << 16);
constexpr int kAlvrOk = ALVR_OK;
constexpr uint32_t kAlvrVisibilityHidden = 2;
constexpr uint32_t kPresentModeVsync = 1;
constexpr double kWarmupSeconds = 3.0;
constexpr size_t kMaxQueuedLayers = 64;
constexpr uint32_t kWindowPresents = 300;

template <typename Ret, typename... Args>
Ret vcall(void* obj, size_t slot, Args... args) {
	using Fn = Ret(__fastcall*)(void*, Args...);
	void** vtable = *reinterpret_cast<void***>(obj);
	return reinterpret_cast<Fn>(vtable[slot])(obj, args...);
}

uint32_t release_iface(void* p) {
	return p ? vcall<uint32_t>(p, 2) : 0;
}

struct AlvrDisplayMode {
	uint32_t sourceW;
	uint32_t sourceH;
	uint64_t pixelClockKHz;
	uint32_t hActive;
	uint32_t hBlank;
	uint32_t hSyncOffset;
	uint32_t hSyncWidth;
	uint8_t hPosPolarity;
	uint8_t pad0[3];
	uint32_t vActive;
	uint32_t vBlank;
	uint32_t vSyncOffset;
	uint32_t vSyncWidth;
	uint8_t vPosPolarity;
	uint8_t pad1[3];
	uint32_t colorDepth;
	uint32_t pixelEncoding;
	uint8_t scalingEnabled;
	uint8_t pad2[3];
	uint32_t destW;
	uint32_t destH;
	int32_t offsetX;
	int32_t offsetY;
	uint32_t flag;
};
static_assert(sizeof(AlvrDisplayMode) == 0x58, "AlvrDisplayMode size");
static_assert(offsetof(AlvrDisplayMode, pixelClockKHz) == 0x08, "AlvrDisplayMode clock offset");
static_assert(offsetof(AlvrDisplayMode, vActive) == 0x24, "AlvrDisplayMode vActive offset");
static_assert(offsetof(AlvrDisplayMode, flag) == 0x54, "AlvrDisplayMode flag offset");

struct PresentSurfaceDesc {
	uint32_t format;
	uint32_t surfaceFlags;
	uint32_t apiSupport;
	uint32_t field3;
	uint32_t field4;
};
static_assert(sizeof(PresentSurfaceDesc) == 20, "PresentSurfaceDesc size");

const char* kShaderSource = R"(
cbuffer BoundsCB : register(b0) { float4 gBounds; };
Texture2D gSrc : register(t0);
Texture2D gLut : register(t1);
Texture2D gLutCa : register(t2);
SamplerState gSamp : register(s0);

struct VSOut {
	float4 pos : SV_POSITION;
	float2 uv : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID) {
	VSOut o;
	float2 p = float2((float)((id << 1) & 2), (float)(id & 2));
	o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
	o.uv = p;
	return o;
}

float4 PSLayer(VSOut i) : SV_TARGET {
	float2 uv = float2(gBounds.x + i.uv.x * (gBounds.z - gBounds.x),
	                   gBounds.y + i.uv.y * (gBounds.w - gBounds.y));
	return gSrc.Sample(gSamp, uv);
}

float4 PSLens(VSOut i) : SV_TARGET {
	float2 gUv = gLut.Sample(gSamp, i.uv).xy;
	float4 rbUv = gLutCa.Sample(gSamp, i.uv);
	float r = gSrc.Sample(gSamp, rbUv.xy).r;
	float g = gSrc.Sample(gSamp, gUv).g;
	float b = gSrc.Sample(gSamp, rbUv.zw).b;
	return float4(r, g, b, 1.0);
}

cbuffer AtwCB : register(b1) {
	float4 gM0;
	float4 gM1;
	float4 gM2;
	float4 gM3;
	float4 gM4;
};

float4 PSAtw(VSOut i) : SV_TARGET {
	float4 v = float4(i.uv.x * 2.0 - 1.0, 1.0 - i.uv.y * 2.0, gM4.x, 1.0);
	float qx = dot(gM0, v);
	float qy = dot(gM1, v);
	float qw = dot(gM3, v);
	if (abs(qw) < 1e-6) return gSrc.Sample(gSamp, i.uv);
	float2 uvSrc = float2((qx / qw) * 0.5 + 0.5, 0.5 - (qy / qw) * 0.5);
	uvSrc = clamp(uvSrc, 0.0, 1.0);
	return gSrc.Sample(gSamp, uvSrc);
}

float3 SrgbToLinear(float3 c) {
	float3 lo = c / 12.92;
	float3 hi = pow(max((c + 0.055) / 1.055, 0.0), 2.4);
	return lerp(lo, hi, step(0.04045, c));
}

float4 PSLum(VSOut i) : SV_TARGET {
	const float cell = 1.0 / 64.0;
	const float2 offs[4] = { float2(-0.25, -0.25), float2(0.25, -0.25), float2(-0.25, 0.25), float2(0.25, 0.25) };
	float lumSum = 0.0;
	float brightCount = 0.0;
	for (int k = 0; k < 4; ++k) {
		float3 srgb = gSrc.Sample(gSamp, i.uv + offs[k] * cell).rgb;
		float3 lin = SrgbToLinear(srgb);
		float lum = dot(lin, float3(0.2126, 0.7152, 0.0722));
		lumSum += lum;
		brightCount += (lum > 0.8) ? 1.0 : 0.0;
	}
	return float4(lumSum * 0.25, brightCount * 0.25, 0.0, 1.0);
}
)";

ComPtr<ID3DBlob> compile_blob(const char* entry, const char* target, std::string& err) {
	ID3DBlob* code = nullptr;
	ID3DBlob* errors = nullptr;
	HRESULT hr = D3DCompile(kShaderSource, strlen(kShaderSource), "lvr009.hlsl", nullptr, nullptr,
		entry, target, 0, 0, &code, &errors);
	if (FAILED(hr) || !code) {
		if (errors) {
			err.assign(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
			errors->Release();
		} else {
			err = "unknown D3DCompile error";
		}
		if (code) code->Release();
		return nullptr;
	}
	if (errors) errors->Release();
	ComPtr<ID3DBlob> out;
	out.Attach(code);
	return out;
}

struct OwnedSet {
	uint32_t pid = 0;
	uint32_t nextIndex = 1;
	uint64_t handles[3] = {0, 0, 0};
	ComPtr<ID3D11Texture2D> tex[3];
	ComPtr<ID3D11ShaderResourceView> srv[3];
};

struct SyncEntry {
	ComPtr<ID3D11Texture2D> tex;
	ComPtr<IDXGIKeyedMutex> mutex;
};

struct PresentWorker {
	void* display = nullptr;
	ALVRSurface* surfaces[4] = {nullptr, nullptr, nullptr, nullptr};
	ALVRFence* fences[4] = {nullptr, nullptr, nullptr, nullptr};
	std::mutex mtx;
	std::condition_variable cv;
	int slotState[4] = {0, 0, 0, 0}; // 0=free, 1=queued, 2=in-flight, 3=drawing, 4=held
	uint64_t slotSeq[4] = {0, 0, 0, 0};
	double slotTargetQpc[4] = {0.0, 0.0, 0.0, 0.0};
	uint64_t queuedSeq = 0;
	double vsyncPeriodSec = 1.0 / 120.0;
	uint64_t winDone = 0;
	uint64_t winAlvrPresents = 0;
	uint64_t winSuperseded = 0;
	ALVRFence* presentFence = nullptr;
	HANDLE vsyncEvent = nullptr;
	int vsyncEventOk = 0;
	int htcVsync = 1;
	int holdIdx = -1;
	uint64_t winRePresents = 0;
	double lastFtQpc = 0.0;
	uint32_t lastMis = 0;
	uint32_t lastDrop = 0;
	uint64_t winLoopTotal = 0;
	uint64_t ftLastReportedLoop = 0;
	uint64_t winFtMis = 0;
	uint64_t winFtDrop = 0;
	uint64_t ftPendQueries = 0;
	uint64_t winRenderErr = 0;
	uint64_t winPresentErr = 0;
	uint64_t winVsyncErr = 0;
	double winRenderMs = 0.0;
	double winVsyncMs = 0.0;
};

void present_worker_main(PresentWorker* w);
double pose_qpc_sec();

struct PoseProbeShared {
	std::atomic<double> atomicLayerQpcSec{0.0};
	std::atomic<double> atomicLayerPredSec{0.0};
};

PoseProbeShared& pose_shared() {
	static PoseProbeShared* s = new PoseProbeShared();
	return *s;
}

struct LvrObjects {
	void* display = nullptr;       // vendor D2D hidden display (IUnknown)
	ALVRDeviceExD3D11* deviceEx = nullptr;
	ALVRFence* fences[4] = {nullptr, nullptr, nullptr, nullptr};
	ALVRSurface* surfaces[4] = {nullptr, nullptr, nullptr, nullptr};
	ComPtr<ID3D11RenderTargetView> rtvs[4];
	uint32_t panelW = 4896;
	uint32_t panelH = 2448;
	PresentWorker* worker = nullptr;
};

struct State {
	std::mutex mutex;

	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> ctx;
	ComPtr<ID3D11VertexShader> vs;
	ComPtr<ID3D11PixelShader> psLayer;
	ComPtr<ID3D11PixelShader> psLens;
	ComPtr<ID3D11PixelShader> psLum;
	ComPtr<ID3D11PixelShader> psAtw;
	ComPtr<ID3D11Buffer> atwCb;
	ComPtr<ID3D11Texture2D> lumTex;
	ComPtr<ID3D11RenderTargetView> lumRtv;
	ComPtr<ID3D11Texture2D> lumStaging[2];
	bool lumPending[2] = {false, false};
	int lumWriteIdx = 0;
	ComPtr<ID3D11RasterizerState> rs;
	ComPtr<ID3D11SamplerState> sampler;
	ComPtr<ID3D11BlendState> blend;
	ComPtr<ID3D11Buffer> boundsCb;

	ComPtr<ID3D11Texture2D> eyeTex[2];
	ComPtr<ID3D11RenderTargetView> eyeRtv[2];
	ComPtr<ID3D11ShaderResourceView> eyeSrv[2];
	ComPtr<ID3D11Texture2D> atwTex[2];
	ComPtr<ID3D11RenderTargetView> atwRtv[2];
	ComPtr<ID3D11ShaderResourceView> atwSrv[2];
	float cachedP[2][16] = {};
	float cachedInvP[2][16] = {};
	bool cachedPValid[2] = {false, false};
	float smRot[9] = {1.0f,0,0,0,1.0f,0,0,0,1.0f};
	float smT[3] = {0.0f, 0.0f, 0.0f};
	bool smInit = false;
	double smLastQpc = 0.0;
	std::unordered_map<uint32_t, bool> pidIsCompCache;
	uint64_t winAtwSkippedComp = 0;
	double atwMatL[16] = {1.0,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
	float atwMatF[2][20] = {{1.0f,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1,1.0f,0,0,0},{1.0f,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1,1.0f,0,0,0}};
	bool atwReady[2] = {false, false};
	bool atwAngleOk[2] = {false, false};
	double lastSubmitQpcSec = 0.0;
	uint64_t winAtwN = 0, atwDiagLogged = 0;
	double winAtwAngleSum = 0.0, winAtwAngleMax = 0.0, winAtwPosMmSum = 0.0, winAtwVelSum = 0.0, winAtwPredMsSum = 0.0;
	uint32_t eyeW = 0;
	uint32_t eyeH = 0;

	ComPtr<ID3D11Texture2D> lutTex[2];
	ComPtr<ID3D11ShaderResourceView> lutSrv[2];
	ComPtr<ID3D11Texture2D> lutCaTex[2];
	ComPtr<ID3D11ShaderResourceView> lutCaSrv[2];
	bool lensEnabled = true;
	int layerMode = 0;
	uint32_t layerModeNextCheck = 0;
	uint32_t dumpCounter = 0;

	std::atomic<bool> d3d_ready{false};
	std::atomic<bool> lvr_ready{false};     // surfaces + fence ready (set before warm-up completes)
	uint32_t modeW = 4896;
	uint32_t modeH = 2448;
	uint32_t lvr_attempts = 0;
	uint64_t last_lvr_attempt_call = 0;

	LvrObjects lvr;

	std::vector<OwnedSet> sets;
	std::vector<std::array<LayerPerEye, 2>> queues;
	std::atomic<bool> init_started{false};
	std::unordered_map<uint64_t, SyncEntry> syncCache;
	std::unordered_map<uint64_t, ComPtr<ID3D11ShaderResourceView>> externalSrv;

	uint64_t presentCalls = 0;
	uint64_t lastPostVsyncTick = 0;
	bool postTickInit = false;
	uint64_t postCalls = 0;
	uint64_t createCalls = 0;
	uint64_t submitCalls = 0;
	uint64_t createSetFail = 0;
	uint64_t destroySetCalls = 0;
	uint64_t getNextCalls = 0;
	uint64_t timingCalls = 0;
	uint64_t srvOpenFail = 0;

	uint32_t winPresents = 0;
	uint64_t winLayersSum = 0;
	uint32_t winMultiLayerFrames = 0;
	uint32_t winZeroLayerPresents = 0;
	double winPresentCpuMs = 0.0;
	double winPresentMaxMs = 0.0;
	double winPostCpuMs = 0.0;
	double winPostMaxMs = 0.0;
	uint64_t winLvrPresentErr = 0;
	uint64_t winFenceErr = 0;
	uint64_t winSlotSkips = 0;
	uint64_t winSyncOk = 0;
	uint64_t winSyncTimeout = 0;
	uint64_t winSyncOtherHr = 0;
	uint64_t winReleaseErr = 0;
	uint64_t winThrottledFrames = 0;
	uint64_t lastSyncHr = 0;
	uint32_t lastSampleIndexCount[2] = {0, 0};
};

State& g_state() {
	static State* s = new State();
	return *s;
}

// Caller must hold st.mutex for all functions below unless explicitly stated.

bool resize_eye_targets(State& st, uint32_t eyeW, uint32_t eyeH) {
	if (st.eyeTex[0] && st.atwTex[0] && st.eyeW == eyeW && st.eyeH == eyeH) return true;
	for (int e = 0; e < 2; ++e) {
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = eyeW;
		desc.Height = eyeH;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		ComPtr<ID3D11Texture2D> tex;
		HRESULT hr = st.device->CreateTexture2D(&desc, nullptr, &tex);
		if (FAILED(hr) || !tex) {
			log_msg(2, "lvr009c CreateTexture2D eyeRT[%d] failed hr=0x%08x", e, (unsigned)hr);
			return false;
		}
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
		rtvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
		rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		rtvDesc.Texture2D.MipSlice = 0;
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		srvDesc.Texture2D.MostDetailedMip = 0;
		ComPtr<ID3D11RenderTargetView> rtv;
		ComPtr<ID3D11ShaderResourceView> srv;
		hr = st.device->CreateRenderTargetView(tex.Get(), &rtvDesc, &rtv);
		if (SUCCEEDED(hr)) hr = st.device->CreateShaderResourceView(tex.Get(), &srvDesc, &srv);
		if (FAILED(hr) || !rtv || !srv) {
			log_msg(2, "lvr009c eye RTV/SRV[%d] failed hr=0x%08x", e, (unsigned)hr);
			return false;
		}
		st.eyeTex[e] = tex;
		st.eyeRtv[e] = rtv;
		st.eyeSrv[e] = srv;

		ComPtr<ID3D11Texture2D> atex;
		ComPtr<ID3D11RenderTargetView> artv;
		ComPtr<ID3D11ShaderResourceView> asrv;
		hr = st.device->CreateTexture2D(&desc, nullptr, &atex);
		D3D11_RENDER_TARGET_VIEW_DESC artvDesc{};
		artvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		artvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		artvDesc.Texture2D.MipSlice = 0;
		if (SUCCEEDED(hr) && atex) hr = st.device->CreateRenderTargetView(atex.Get(), &artvDesc, &artv);
		if (SUCCEEDED(hr) && atex) hr = st.device->CreateShaderResourceView(atex.Get(), &srvDesc, &asrv);
		if (FAILED(hr) || !artv || !asrv) {
			log_msg(2, "lvr009c atw RT create failed e=%d hr=0x%08x", e, (unsigned)hr);
			return false;
		}
		st.atwTex[e] = atex;
		st.atwRtv[e] = artv;
		st.atwSrv[e] = asrv;

	}
	st.eyeW = eyeW;
	st.eyeH = eyeH;
	return true;
}

static void mat4_identity(float m[16]) {
	for (int i = 0; i < 16; ++i) m[i] = (i % 5 == 0) ? 1.0f : 0.0f;
}

static void mat4_mul(const float a[16], const float b[16], float out[16]) {
	float r[16];
	for (int i = 0; i < 4; ++i) {
		for (int j = 0; j < 4; ++j) {
			float s = 0.0f;
			for (int k = 0; k < 4; ++k) s += a[i * 4 + k] * b[k * 4 + j];
			r[i * 4 + j] = s;
		}
	}
	std::memcpy(out, r, sizeof(r));
}

static bool mat4_inverse(const float m[16], float out[16]) {
	double a[4][8];
	for (int i = 0; i < 4; ++i) {
		for (int j = 0; j < 8; ++j) a[i][j] = (j < 4) ? static_cast<double>(m[i * 4 + j]) : ((j - 4 == i) ? 1.0 : 0.0);
	}
	for (int col = 0; col < 4; ++col) {
		int piv = col;
		for (int r = col + 1; r < 4; ++r) if (std::fabs(a[r][col]) > std::fabs(a[piv][col])) piv = r;
		if (std::fabs(a[piv][col]) < 1e-12) return false;
		if (piv != col) { for (int k = 0; k < 8; ++k) std::swap(a[piv][k], a[col][k]); }
		const double d = a[col][col];
		for (int k = 0; k < 8; ++k) a[col][k] /= d;
		for (int r = 0; r < 4; ++r) {
			if (r == col) continue;
			const double f = a[r][col];
			for (int k = 0; k < 8; ++k) a[r][k] -= f * a[col][k];
		}
	}
	for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) out[i * 4 + j] = static_cast<float>(a[i][j + 4]);
	return true;
}

// 3x3 row-major matrix from scaled quaternion slerp between identity and rotation matrix M (row-major 3x3)
static void mat3_scaled_rotation(const float M[9], float strength, float outR[9]) {
	float tr = M[0] + M[4] + M[8];
	float q[4];
	if (tr > 0.0f) {
		float s = std::sqrt(tr + 1.0f) * 2.0f;
		q[0] = 0.25f * s;
		q[1] = (M[7] - M[5]) / s;
		q[2] = (M[2] - M[6]) / s;
		q[3] = (M[3] - M[1]) / s;
	} else if (M[0] > M[4] && M[0] > M[8]) {
		float s = std::sqrt(1.0f + M[0] - M[4] - M[8]) * 2.0f;
		q[0] = (M[7] - M[5]) / s;
		q[1] = 0.25f * s;
		q[2] = (M[1] + M[3]) / s;
		q[3] = (M[2] + M[6]) / s;
	} else if (M[4] > M[8]) {
		float s = std::sqrt(1.0f + M[4] - M[0] - M[8]) * 2.0f;
		q[0] = (M[2] - M[6]) / s;
		q[1] = (M[1] + M[3]) / s;
		q[2] = 0.25f * s;
		q[3] = (M[5] + M[7]) / s;
	} else {
		float s = std::sqrt(1.0f + M[8] - M[0] - M[4]) * 2.0f;
		q[0] = (M[3] - M[1]) / s;
		q[1] = (M[2] + M[6]) / s;
		q[2] = (M[5] + M[7]) / s;
		q[3] = 0.25f * s;
	}
	float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
	if (n < 1e-8f) { outR[0] = outR[4] = outR[8] = 1.0f; outR[1] = outR[2] = outR[3] = outR[5] = outR[6] = outR[7] = 0.0f; return; }
	for (int i = 0; i < 4; ++i) q[i] /= n;
	if (q[0] < 0.0f) { for (int i = 0; i < 4; ++i) q[i] = -q[i]; }
	float w0 = std::max(0.0f, std::min(1.0f, q[0]));
	float half0 = std::acos(w0);
	float sin0 = std::sin(half0);
	float s = std::max(0.0f, std::min(1.0f, strength));
	float qw = std::cos(half0 * s);
	float xyzScale = (sin0 > 1e-6f) ? (std::sin(half0 * s) / sin0) : s;
	float x = q[1] * xyzScale, y = q[2] * xyzScale, z = q[3] * xyzScale;
	float nn = std::sqrt(qw * qw + x * x + y * y + z * z);
	if (nn < 1e-8f) { outR[0] = outR[4] = outR[8] = 1.0f; outR[1] = outR[2] = outR[3] = outR[5] = outR[6] = outR[7] = 0.0f; return; }
	qw /= nn; x /= nn; y /= nn; z /= nn;
	outR[0] = 1.0f - 2.0f * (y * y + z * z); outR[1] = 2.0f * (x * y - z * qw); outR[2] = 2.0f * (x * z + y * qw);
	outR[3] = 2.0f * (x * y + z * qw); outR[4] = 1.0f - 2.0f * (x * x + z * z); outR[5] = 2.0f * (y * z - x * qw);
	outR[6] = 2.0f * (x * z - y * qw); outR[7] = 2.0f * (y * z + x * qw); outR[8] = 1.0f - 2.0f * (x * x + y * y);
}

static bool upload_atw_cb(ID3D11DeviceContext* ctx, ID3D11Buffer* cb, const float* data20) {
	D3D11_MAPPED_SUBRESOURCE ms{};
	if (ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms) != S_OK || !ms.pData) return false;
	std::memcpy(ms.pData, data20, 20 * sizeof(float));
	ctx->Unmap(cb, 0);
	return true;
}

bool build_shaders(State& st) {
	std::string err;
	ComPtr<ID3DBlob> vsBlob = compile_blob("VSMain", "vs_4_0", err);
	if (!vsBlob) { log_msg(2, "lvr009c compile VS failed: %s", err.c_str()); return false; }
	ComPtr<ID3DBlob> psLayerBlob = compile_blob("PSLayer", "ps_4_0", err);
	if (!psLayerBlob) { log_msg(2, "lvr009c compile PSLayer failed: %s", err.c_str()); return false; }
	ComPtr<ID3DBlob> psLensBlob = compile_blob("PSLens", "ps_4_0", err);
	if (!psLensBlob) { log_msg(2, "lvr009c compile PSLens failed: %s", err.c_str()); return false; }
	ComPtr<ID3DBlob> psLumBlob = compile_blob("PSLum", "ps_4_0", err);
	if (!psLumBlob) { log_msg(2, "lvr009c compile PSLum failed: %s", err.c_str()); return false; }

	HRESULT hr = st.device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &st.vs);
	if (SUCCEEDED(hr)) hr = st.device->CreatePixelShader(psLayerBlob->GetBufferPointer(), psLayerBlob->GetBufferSize(), nullptr, &st.psLayer);
	if (SUCCEEDED(hr)) hr = st.device->CreatePixelShader(psLensBlob->GetBufferPointer(), psLensBlob->GetBufferSize(), nullptr, &st.psLens);
	if (SUCCEEDED(hr)) hr = st.device->CreatePixelShader(psLumBlob->GetBufferPointer(), psLumBlob->GetBufferSize(), nullptr, &st.psLum);
	if (SUCCEEDED(hr)) {
		ComPtr<ID3DBlob> psAtwBlob = compile_blob("PSAtw", "ps_4_0", err);
		if (psAtwBlob) hr = st.device->CreatePixelShader(psAtwBlob->GetBufferPointer(), psAtwBlob->GetBufferSize(), nullptr, &st.psAtw);
		else hr = E_FAIL;
	}
	if (FAILED(hr)) { log_msg(2, "lvr009c CreateShader failed hr=0x%08x", (unsigned)hr); return false; }

	D3D11_RASTERIZER_DESC rd{};
	rd.FillMode = D3D11_FILL_SOLID;
	rd.CullMode = D3D11_CULL_NONE;
	rd.DepthClipEnable = FALSE;
	hr = st.device->CreateRasterizerState(&rd, &st.rs);
	if (FAILED(hr)) { log_msg(2, "lvr009c CreateRasterizerState failed hr=0x%08x", (unsigned)hr); return false; }

	D3D11_SAMPLER_DESC sd{};
	sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sd.MaxLOD = D3D11_FLOAT32_MAX;
	hr = st.device->CreateSamplerState(&sd, &st.sampler);
	if (FAILED(hr)) { log_msg(2, "lvr009c CreateSamplerState failed hr=0x%08x", (unsigned)hr); return false; }

	D3D11_BLEND_DESC bld{};
	bld.RenderTarget[0].BlendEnable = TRUE;
	bld.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
	bld.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
	bld.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
	bld.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
	bld.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
	bld.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
	bld.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	hr = st.device->CreateBlendState(&bld, &st.blend);
	if (FAILED(hr)) { log_msg(2, "lvr009c CreateBlendState failed hr=0x%08x", (unsigned)hr); return false; }

	D3D11_BUFFER_DESC cbd{};
	cbd.ByteWidth = 16; cbd.Usage = D3D11_USAGE_DEFAULT; cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	float initBounds[4] = {0.0f, 0.0f, 1.0f, 1.0f};
	D3D11_SUBRESOURCE_DATA cbSub{}; cbSub.pSysMem = initBounds;
	hr = st.device->CreateBuffer(&cbd, &cbSub, &st.boundsCb);
	if (FAILED(hr)) { log_msg(2, "lvr009c CreateBuffer boundsCb failed hr=0x%08x", (unsigned)hr); return false; }

	D3D11_BUFFER_DESC acbd{};
	acbd.ByteWidth = 80; acbd.Usage = D3D11_USAGE_DYNAMIC; acbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	acbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	float ident[20]; mat4_identity(ident); ident[16] = 1.0f; ident[17] = ident[18] = ident[19] = 0.0f;
	D3D11_SUBRESOURCE_DATA acbSub{}; acbSub.pSysMem = ident;
	hr = st.device->CreateBuffer(&acbd, &acbSub, &st.atwCb);
	if (FAILED(hr)) { log_msg(2, "lvr009c CreateBuffer atwCb failed hr=0x%08x", (unsigned)hr); return false; }

	return true;
}

bool build_lut_srvs(State& st, const float* lutL, const float* lutR, uint32_t lutSize) {
	const float* srcs[2] = {lutL, lutR};
	const uint32_t count = lutSize * lutSize;
	std::vector<float> gVals(count * 2);
	std::vector<float> rbVals(count * 4);
	for (int e = 0; e < 2; ++e) {
		const float* in = srcs[e];
		for (uint32_t i = 0; i < count; ++i) {
			rbVals[i * 4 + 0] = in[i * 6 + 0];
			rbVals[i * 4 + 1] = in[i * 6 + 1];
			gVals[i * 2 + 0] = in[i * 6 + 2];
			gVals[i * 2 + 1] = in[i * 6 + 3];
			rbVals[i * 4 + 2] = in[i * 6 + 4];
			rbVals[i * 4 + 3] = in[i * 6 + 5];
		}
		D3D11_TEXTURE2D_DESC td{};
		td.Width = lutSize;
		td.Height = lutSize;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SUBRESOURCE_DATA sub{};
		td.Format = DXGI_FORMAT_R32G32_FLOAT;
		sub.pSysMem = gVals.data();
		sub.SysMemPitch = lutSize * sizeof(float) * 2;
		ComPtr<ID3D11Texture2D> tex;
		HRESULT hr = st.device->CreateTexture2D(&td, &sub, &tex);
		if (SUCCEEDED(hr) && tex) hr = st.device->CreateShaderResourceView(tex.Get(), nullptr, &st.lutSrv[e]);
		if (FAILED(hr) || !st.lutSrv[e]) {
			log_msg(2, "lvr009c LUT G SRV %d failed hr=0x%08x", e, (unsigned)hr);
			return false;
		}
		st.lutTex[e] = tex;

		td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		sub.pSysMem = rbVals.data();
		sub.SysMemPitch = lutSize * sizeof(float) * 4;
		ComPtr<ID3D11Texture2D> caTex;
		hr = st.device->CreateTexture2D(&td, &sub, &caTex);
		if (SUCCEEDED(hr) && caTex) hr = st.device->CreateShaderResourceView(caTex.Get(), nullptr, &st.lutCaSrv[e]);
		if (FAILED(hr) || !st.lutCaSrv[e]) {
			log_msg(2, "lvr009c LUT CA SRV %d failed hr=0x%08x", e, (unsigned)hr);
			return false;
		}
		st.lutCaTex[e] = caTex;
	}
	return true;
}

ComPtr<ID3D11ShaderResourceView> find_layer_srv(State& st, uint64_t handle) {
	if (!handle) return nullptr;
	for (auto& s : st.sets) {
		for (int i = 0; i < 3; ++i) {
			if (s.handles[i] == handle) return s.srv[i];
		}
	}
	auto it = st.externalSrv.find(handle);
	if (it != st.externalSrv.end()) return it->second;
	ComPtr<ID3D11Texture2D> tex;
	HRESULT hr = st.device->OpenSharedResource(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)), IID_PPV_ARGS(&tex));
	if (FAILED(hr) || !tex) {
		st.srvOpenFail++;
		if (st.srvOpenFail <= 8 || st.srvOpenFail % 120 == 0) {
			log_msg(2, "lvr009c external layer OpenSharedResource handle=0x%llx failed hr=0x%08x (count=%llu)",
				(unsigned long long)handle, (unsigned)hr, (unsigned long long)st.srvOpenFail);
		}
		return nullptr;
	}
	D3D11_TEXTURE2D_DESC td{};
	tex->GetDesc(&td);
	ComPtr<ID3D11ShaderResourceView> srv;
	hr = st.device->CreateShaderResourceView(tex.Get(), nullptr, &srv);
	if (FAILED(hr) || !srv) {
		st.srvOpenFail++;
		log_msg(2, "lvr009c external CreateShaderResourceView handle=0x%llx fmt=%u failed hr=0x%08x",
			(unsigned long long)handle, (unsigned)td.Format, (unsigned)hr);
		return nullptr;
	}
	log_msg(1, "lvr009c external layer texture handle=0x%llx opened %ux%u fmt=%u srvFmt=%d",
		(unsigned long long)handle, td.Width, td.Height, (unsigned)td.Format, (int)td.Format);
	st.externalSrv[handle] = srv;
	return srv;
}


uint32_t owner_pid_for_handle(const State& st, uint64_t handle) {
	for (const auto& s : st.sets) {
		for (int i = 0; i < 3; ++i) if (s.handles[i] == handle) return s.pid;
	}
	return 0;
}

size_t render_eye_layers_to_targets(State& st) {
	auto layers = std::move(st.queues);
	st.queues.clear();
	size_t count = layers.size();

	ID3D11DeviceContext* ctx = st.ctx.Get();
	const uint32_t eyeW = st.eyeW;
	const uint32_t eyeH = st.eyeH;
	const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(eyeW), static_cast<float>(eyeH), 0.0f, 1.0f};
	const float black[4] = {0.0f, 0.0f, 0.0f, 0.0f};

	ctx->OMSetRenderTargets(0, nullptr, nullptr);
	ctx->OMSetBlendState(st.blend.Get(), nullptr, 0xffffffffu);
	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->RSSetState(st.rs.Get());
	ctx->VSSetShader(st.vs.Get(), nullptr, 0);
	ID3D11SamplerState* samps[1] = {st.sampler.Get()};
	ctx->PSSetSamplers(0, 1, samps);
	ID3D11Buffer* cbs[1] = {st.boundsCb.Get()};
	ctx->PSSetConstantBuffers(0, 1, cbs);

	std::vector<size_t> order;
	for (size_t i = 0; i < layers.size(); ++i) order.push_back(i);
	if (st.layerMode == 1) {
		std::reverse(order.begin(), order.end());
	} else if (st.layerMode == 2 && order.size() > 1) {
		order.resize(1);
	} else if (st.layerMode == 3 && order.size() > 1) {
		order.erase(order.begin(), order.end() - 1);
	}

	bool sampleLog = (st.presentCalls % 120 == 1);
	for (int e = 0; e < 2; ++e) {
		ctx->OMSetRenderTargets(1, st.eyeRtv[e].GetAddressOf(), nullptr);
		ctx->RSSetViewports(1, &vp);
		ctx->ClearRenderTargetView(st.eyeRtv[e].Get(), black);
		ctx->PSSetShader(st.psLayer.Get(), nullptr, 0);
		for (size_t li : order) {
			const LayerPerEye& ly = layers[li][e];
			ComPtr<ID3D11ShaderResourceView> srv = find_layer_srv(st, ly.hTexture);
			if (!srv) {
				if (sampleLog && li < 3) log_msg(2, "lvr009c layer[%zu] eye %d MISSING srv handle=0x%llx", li, e, (unsigned long long)ly.hTexture);
				continue;
			}
			float b[4] = {ly.bounds.uMin, ly.bounds.vMin, ly.bounds.uMax, ly.bounds.vMax};
			ctx->UpdateSubresource(st.boundsCb.Get(), 0, nullptr, b, 0, 0);
			ID3D11ShaderResourceView* srvs[1] = {srv.Get()};
			ctx->PSSetShaderResources(0, 1, srvs);
			ctx->Draw(3, 0);
			if (sampleLog && e == 0 && li < 3) {
				log_msg(1, "lvr009c draw layer[%zu] L hTex=0x%llx srcPid=%u bounds=(%.3f,%.3f)-(%.3f,%.3f)",
					li, (unsigned long long)ly.hTexture, owner_pid_for_handle(st, ly.hTexture),
					ly.bounds.uMin, ly.bounds.vMin, ly.bounds.uMax, ly.bounds.vMax);
			}
		}
		ID3D11ShaderResourceView* nullSrvs[2] = {nullptr, nullptr};
		ctx->PSSetShaderResources(0, 2, nullSrvs);
	}
	return count;
}



class SelfDirectMode : public vr::IVRDriverDirectModeComponent {
public:
	void CreateSwapTextureSet(uint32_t unPid, const SwapTextureSetDesc_t* pDesc, SwapTextureSet_t* pOut) override;
	void DestroySwapTextureSet(vr::SharedTextureHandle_t sharedTextureHandle) override;
	void DestroyAllSwapTextureSets(uint32_t unPid) override;
	void GetNextSwapTextureSetIndex(vr::SharedTextureHandle_t sharedTextureHandles[2], uint32_t (*pIndices)[2]) override;
	void SubmitLayer(const SubmitLayerPerEye_t (&perEye)[2]) override;
	void Present(vr::SharedTextureHandle_t syncTexture) override;
	void PostPresent(const Throttling_t* pThrottling) override;
	void GetFrameTiming(vr::DriverDirectMode_FrameTiming* pFrameTiming) override;
};

SelfDirectMode& g_component() {
	static SelfDirectMode* c = new SelfDirectMode();
	return *c;
}

bool build_lum_targets(State& st) {
	D3D11_TEXTURE2D_DESC td{};
	td.Width = 64; td.Height = 64; td.MipLevels = 1; td.ArraySize = 1;
	td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_RENDER_TARGET;
	ComPtr<ID3D11Texture2D> tex;
	HRESULT hr = st.device->CreateTexture2D(&td, nullptr, &tex);
	if (SUCCEEDED(hr) && tex) hr = st.device->CreateRenderTargetView(tex.Get(), nullptr, &st.lumRtv);
	if (FAILED(hr) || !tex || !st.lumRtv) {
		log_msg(2, "lvr009c lumTex/RTV create failed hr=0x%08x", (unsigned)hr);
		return false;
	}
	st.lumTex = tex;

	D3D11_TEXTURE2D_DESC sd = td;
	sd.Usage = D3D11_USAGE_STAGING;
	sd.BindFlags = 0;
	sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	for (int i = 0; i < 2; ++i) {
		hr = st.device->CreateTexture2D(&sd, nullptr, &st.lumStaging[i]);
		if (FAILED(hr) || !st.lumStaging[i]) {
			log_msg(2, "lvr009c lumStaging[%d] create failed hr=0x%08x", i, (unsigned)hr);
			return false;
		}
	}
	log_msg(1, "lvr009c luminance targets built 64x64 RGBA32_FLOAT with 2-slot staging ring");
	return true;
}

bool init_d3d_only(uint32_t modeW, uint32_t modeH, const float* lutL, const float* lutR, uint32_t lutSize) {
	State& st = g_state();
	{
		std::lock_guard<std::mutex> lk(st.mutex);
		if (st.d3d_ready.load()) return true;
		MMRESULT tbr = timeBeginPeriod(1);
		log_msg(1, "lvr009c timeBeginPeriod(1) ret=%u", (unsigned)tbr);

		bool hpCreated = false;
		if (g_hpDeviceEnabled.load()) {
			HMODULE hAlvr = LoadLibraryA("amdlvr64.dll");
			auto fnInit = hAlvr ? reinterpret_cast<ALVRInit_Fn>(GetProcAddress(hAlvr, "ALVRInit")) : nullptr;
			void* hpFactory = nullptr;
			if (fnInit && fnInit(kAlvrVersion11, &hpFactory) == ALVR_OK && hpFactory) {
				using HP3DFn = ALVR_RESULT(__fastcall*)(void*, void*, uint32_t, uint32_t, uint32_t,
					D3D_FEATURE_LEVEL*, uint32_t, uint32_t, void**, void*, void**);
				void** vt = *reinterpret_cast<void***>(hpFactory);
				auto hpFn = reinterpret_cast<HP3DFn>(vt[5]);
				D3D_FEATURE_LEVEL hpLevels[1] = { D3D_FEATURE_LEVEL_11_1 };
				void* hpDev = nullptr;
				void* hpCtx = nullptr;
				ALVR_RESULT hpRet = hpFn(hpFactory, nullptr, D3D_DRIVER_TYPE_HARDWARE, 0u, 0x20u,
					hpLevels, 1, D3D11_SDK_VERSION, &hpDev, nullptr, &hpCtx);
				if (hpRet == ALVR_OK && hpDev && hpCtx) {
					st.device.Attach(static_cast<ID3D11Device*>(hpDev));
					st.ctx.Attach(static_cast<ID3D11DeviceContext*>(hpCtx));
					hpCreated = true;
				} else {
					if (hpCtx) static_cast<ID3D11DeviceContext*>(hpCtx)->Release();
					if (hpDev) static_cast<ID3D11Device*>(hpDev)->Release();
					log_msg(2, "lvr009c HP3D create failed ret=%d hpDev=%p hpCtx=%p; falling back to D3D11CreateDevice",
						(int)hpRet, hpDev, hpCtx);
				}
			} else {
				log_msg(2, "lvr009c ALVRInit for HP3D unavailable hAlvr=%p fac=%p; falling back to D3D11CreateDevice",
					(void*)hAlvr, hpFactory);
			}
		}
		log_msg(1, "lvr009c D3D11 device source=%s", hpCreated ? "ALVR_HP3D_slot5" : "D3D11CreateDevice_fallback");

		D3D_FEATURE_LEVEL levels[1] = { D3D_FEATURE_LEVEL_11_0 };
		HRESULT hr = S_OK;
		if (!hpCreated) {
			hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
				D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 1, D3D11_SDK_VERSION,
				st.device.GetAddressOf(), nullptr, st.ctx.GetAddressOf());
		}
		if (FAILED(hr) || !st.device || !st.ctx) {
			log_msg(2, "lvr009c D3D11CreateDevice failed hr=0x%08x", (unsigned)hr);
			return false;
		}
		if (!build_shaders(st) || !build_lut_srvs(st, lutL, lutR, lutSize) || !build_lum_targets(st)) {
			log_msg(2, "lvr009c shader/LUT build failed");
			return false;
		}
		resize_eye_targets(st, modeW / 2, modeH);
		st.modeW = modeW;
		st.modeH = modeH;

		ComPtr<ID3D11Texture2D> warmTex;
		ComPtr<ID3D11RenderTargetView> warmRtv;
		D3D11_TEXTURE2D_DESC wd{};
		wd.Width = 256; wd.Height = 256; wd.MipLevels = 1; wd.ArraySize = 1;
		wd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; wd.SampleDesc.Count = 1;
		wd.Usage = D3D11_USAGE_DEFAULT; wd.BindFlags = D3D11_BIND_RENDER_TARGET;
		HRESULT whr = st.device->CreateTexture2D(&wd, nullptr, &warmTex);
		if (SUCCEEDED(whr) && warmTex) whr = st.device->CreateRenderTargetView(warmTex.Get(), nullptr, &warmRtv);
		if (FAILED(whr) || !warmRtv) { log_msg(2, "lvr009c warm RT create failed"); return false; }
		st.ctx->OMSetRenderTargets(0, nullptr, nullptr);
		st.ctx->IASetInputLayout(nullptr);
		st.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		st.ctx->RSSetState(st.rs.Get());
		st.ctx->VSSetShader(st.vs.Get(), nullptr, 0);
		ID3D11SamplerState* samps[1] = {st.sampler.Get()};
		st.ctx->PSSetSamplers(0, 1, samps);
		ID3D11Buffer* cbs[1] = {st.boundsCb.Get()};
		st.ctx->PSSetConstantBuffers(0, 1, cbs);
		D3D11_VIEWPORT vp{0, 0, 256.0f, 256.0f, 0.0f, 1.0f};
		const float wc[4] = {0.0f, 0.0f, 0.0f, 1.0f};
		for (int e = 0; e < 2; ++e) {
			st.ctx->OMSetBlendState(st.blend.Get(), nullptr, 0xffffffffu);
			ID3D11RenderTargetView* wrtv[1] = {warmRtv.Get()};
			st.ctx->OMSetRenderTargets(1, wrtv, nullptr);
			st.ctx->RSSetViewports(1, &vp);
			st.ctx->ClearRenderTargetView(warmRtv.Get(), wc);
			st.ctx->PSSetShader(st.psLayer.Get(), nullptr, 0);
			ID3D11ShaderResourceView* es[1] = {st.eyeSrv[e].Get()};
			st.ctx->PSSetShaderResources(0, 1, es);
			st.ctx->Draw(3, 0);
		}
		{
			st.ctx->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
			ID3D11RenderTargetView* wrtv[1] = {warmRtv.Get()};
			st.ctx->OMSetRenderTargets(1, wrtv, nullptr);
			for (int e = 0; e < 2; ++e) {
				st.ctx->RSSetViewports(1, &vp);
				st.ctx->PSSetShader(st.psLens.Get(), nullptr, 0);
				ID3D11ShaderResourceView* ls[3] = {st.eyeSrv[e].Get(), st.lutSrv[e].Get(), st.lutCaSrv[e].Get()};
				st.ctx->PSSetShaderResources(0, 3, ls);
				st.ctx->Draw(3, 0);
			}
		}
		{
			float ident[20]; mat4_identity(ident); ident[16] = 1.0f; ident[17] = ident[18] = ident[19] = 0.0f;
			upload_atw_cb(st.ctx.Get(), st.atwCb.Get(), ident);
			ID3D11Buffer* acb[1] = {st.atwCb.Get()};
			st.ctx->PSSetConstantBuffers(1, 1, acb);
			for (int e = 0; e < 2; ++e) {
				ID3D11RenderTargetView* artv[1] = {st.atwRtv[e].Get()};
				st.ctx->OMSetRenderTargets(1, artv, nullptr);
				st.ctx->RSSetViewports(1, &vp);
				st.ctx->PSSetShader(st.psAtw.Get(), nullptr, 0);
				ID3D11ShaderResourceView* asrv[1] = {st.eyeSrv[e].Get()};
				st.ctx->PSSetShaderResources(0, 1, asrv);
				st.ctx->Draw(3, 0);
			}
		}
		{
			ID3D11RenderTargetView* lrtv[1] = {st.lumRtv.Get()};
			D3D11_VIEWPORT lvp{0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
			st.ctx->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
			st.ctx->OMSetRenderTargets(1, lrtv, nullptr);
			st.ctx->RSSetViewports(1, &lvp);
			st.ctx->PSSetShader(st.psLum.Get(), nullptr, 0);
			ID3D11ShaderResourceView* ls[3] = {st.eyeSrv[0].Get(), nullptr, nullptr};
			st.ctx->PSSetShaderResources(0, 3, ls);
			st.ctx->Draw(3, 0);
		}

		ID3D11ShaderResourceView* nulls[3] = {nullptr, nullptr, nullptr};
		st.ctx->PSSetShaderResources(0, 3, nulls);
		st.ctx->OMSetRenderTargets(0, nullptr, nullptr);
		st.ctx->Flush();
		HRESULT removed = st.device->GetDeviceRemovedReason();
		log_msg(1, "lvr009c pipeline pre-warm offscreen Flush done, GetDeviceRemovedReason=0x%08x", (unsigned)removed);
		if (FAILED(removed)) return false;

		st.d3d_ready.store(true);
	}
	log_msg(1, "lvr009c D3D11 device + pipelines built synchronously (%ux%u mode)", modeW, modeH);
	return true;
}

// Called with st.mutex already held (from Present). Initializes LiquidVR once on the 009 Present
// thread and never hands LiquidVR Present to any other thread.
bool ensure_liquidvr_locked(State& st) {
	if (st.lvr_ready.load()) return true;
	if (st.lvr_attempts > 0 && (st.presentCalls - st.last_lvr_attempt_call) < 30) return false;
	st.last_lvr_attempt_call = st.presentCalls;
	st.lvr_attempts++;

	HMODULE hLvr = LoadLibraryA("amdlvr64.dll");
	if (!hLvr) { log_msg(2, "lvr009c LoadLibraryA(amdlvr64.dll) failed err=%lu", GetLastError()); return false; }
	auto fnQueryVer = reinterpret_cast<ALVRQueryVersion_Fn>(GetProcAddress(hLvr, "ALVRQueryVersion"));
	auto fnDisplayInit = reinterpret_cast<ALVRInit_Fn>(GetProcAddress(hLvr, "ALVRDisplayInit"));
	auto fnAlvrInit = reinterpret_cast<ALVRInit_Fn>(GetProcAddress(hLvr, "ALVRInit"));
	if (!fnDisplayInit || !fnAlvrInit) { log_msg(2, "lvr009c missing ALVR exports"); return false; }
	if (fnQueryVer) {
		uint64_t ver = 0;
		if (fnQueryVer(&ver) == ALVR_OK) log_msg(1, "lvr009c ALVRQueryVersion raw=0x%llx", (unsigned long long)ver);
	}

	void* dispFactory = nullptr;
	if (fnDisplayInit(kAlvrVersion11, &dispFactory) != ALVR_OK || !dispFactory) {
		log_msg(2, "lvr009c ALVRDisplayInit failed");
		return false;
	}
	void* alvrFactoryRaw = nullptr;
	if (fnAlvrInit(kAlvrVersion11, &alvrFactoryRaw) != ALVR_OK || !alvrFactoryRaw) {
		log_msg(2, "lvr009c ALVRInit failed");
		return false;
	}
	ALVRFactory* alvrFactory = reinterpret_cast<ALVRFactory*>(alvrFactoryRaw);

	void* manager = nullptr;
	if (vcall<int32_t>(dispFactory, 0, static_cast<void*>(nullptr), &manager) != ALVR_OK || !manager) {
		log_msg(2, "lvr009c CreateManager failed");
		return false;
	}
	void* enumerator = nullptr;
	if (vcall<int32_t>(manager, 9, kAlvrVisibilityHidden, &enumerator) != ALVR_OK || !enumerator) {
		log_msg(2, "lvr009c EnumerateDisplays failed");
		release_iface(manager);
		return false;
	}
	uint64_t chosenSession = 0;
	uint64_t chosenLuid = 0;
	bool haveVive = false;
	for (int idx = 0; idx < 32; ++idx) {
		void* info = nullptr;
		vcall<void>(enumerator, 4, &info);
		if (!info) break;
		uint64_t session = vcall<uint64_t>(info, 3);
		uint32_t edidSize = 0;
		vcall<int32_t>(info, 5, &edidSize, static_cast<void*>(nullptr));
		bool isVive = false;
		if (edidSize > 0 && edidSize <= 65536) {
			std::vector<uint8_t> edid(edidSize, 0);
			vcall<int32_t>(info, 5, &edidSize, edid.data());
			if (std::string(edid.begin(), edid.end()).find("VIVE") != std::string::npos) isVive = true;
		}
		uint8_t adapterInfo[16] = {0};
		vcall<int32_t>(info, 6, adapterInfo);
		uint64_t luid = 0;
		memcpy(&luid, adapterInfo, 8);
		release_iface(info);
		if (isVive) {
			chosenSession = session;
			chosenLuid = luid;
			haveVive = true;
			break;
		}
	}
	release_iface(enumerator);
	if (!haveVive || !chosenSession) {
		log_msg(2, "lvr009c VIVE display candidate not found");
		release_iface(manager);
		return false;
	}

	ALVRDeviceExD3D11* deviceEx = nullptr;
	if (alvrFactory->CreateALVRDeviceExD3D11(st.device.Get(), nullptr, &deviceEx) != ALVR_OK || !deviceEx) {
		log_msg(2, "lvr009c CreateALVRDeviceExD3D11 failed");
		release_iface(manager);
		return false;
	}
	void* display = nullptr;
	if (vcall<int32_t>(manager, 10, chosenSession, &display) != ALVR_OK || !display) {
		log_msg(2, "lvr009c CreateHiddenDisplay failed");
		deviceEx->Release();
		release_iface(manager);
		return false;
	}
	uint32_t openDesc[4] = {0, 0, 0, 0};
	int openRet = vcall<int32_t>(display, 9, deviceEx, openDesc);
	log_msg(1, "lvr009c display->Open attempt %u ret=%d luid=0x%llx", st.lvr_attempts, openRet, (unsigned long long)chosenLuid);
	if (openRet != ALVR_OK) {
		release_iface(display);
		deviceEx->Release();
		release_iface(manager);
		return false;
	}
	release_iface(manager);

	AlvrDisplayMode dm{};
	int gmr = vcall<int32_t>(display, 11, &dm);
	uint32_t panelW = dm.sourceW ? dm.sourceW : st.modeW;
	uint32_t panelH = dm.sourceH ? dm.sourceH : st.modeH;
	log_msg(1, "lvr009c GetDisplayMode ret=%d source=%ux%u clock=%llu panel=%ux%u",
		gmr, dm.sourceW, dm.sourceH, (unsigned long long)dm.pixelClockKHz, panelW, panelH);

	ComPtr<ID3D11RenderTargetView> rtvs[4];
	ALVRSurface* surfaces[4] = {nullptr, nullptr, nullptr, nullptr};
	resize_eye_targets(st, panelW / 2, panelH);
	const bool wantHtc = g_htcVsyncEnabled.load() != 0;
	const PresentSurfaceDesc pdCandidates[2] = {
		wantHtc ? PresentSurfaceDesc{28u, 7u, 3u, 0u, 0u} : PresentSurfaceDesc{28u, 5u, 2u, 0u, 0u},
		PresentSurfaceDesc{28u, 5u, 2u, 0u, 0u}
	};
	bool surfacesOk = false;
	int usedPdIdx = 0;
	for (int cand = 0; cand < 2 && !surfacesOk; ++cand) {
		if (cand == 1 && pdCandidates[0].surfaceFlags == pdCandidates[1].surfaceFlags && pdCandidates[0].apiSupport == pdCandidates[1].apiSupport) break;
		surfacesOk = true;
		for (int j = 0; j < 4; ++j) { surfaces[j] = nullptr; rtvs[j].Reset(); }
		const PresentSurfaceDesc& pd = pdCandidates[cand];
		for (int i = 0; i < 4; ++i) {
			int sr = vcall<int32_t>(display, 13, &pd, &surfaces[i]);
			if (sr != ALVR_OK || !surfaces[i]) {
				log_msg(2, "lvr009c CreatePresentableSurface cand=%d %d ret=%d pd={%u,%u,%u,%u,%u}",
					cand, i, sr, pd.format, pd.surfaceFlags, pd.apiSupport, pd.field3, pd.field4);
				surfacesOk = false;
				break;
			}
			ALVRResourceD3D11 res{nullptr};
			int gr = surfaces[i]->GetApiResource(ALVR_RENDER_API_D3D11, &res);
			D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
			rtvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			rtvDesc.Texture2D.MipSlice = 0;
			HRESULT rhr = (gr == ALVR_OK && res.pResource)
				? st.device->CreateRenderTargetView(res.pResource, &rtvDesc, &rtvs[i]) : E_FAIL;
			if (res.pResource) res.pResource->Release();
			if (FAILED(rhr) || !rtvs[i]) {
				log_msg(2, "lvr009c CreateRenderTargetView cand=%d %d failed hr=0x%08x", cand, i, (unsigned)rhr);
				surfacesOk = false;
				break;
			}
		}
		if (surfacesOk) {
			usedPdIdx = cand;
		} else {
			for (int j = 0; j < 4; ++j) {
				if (surfaces[j]) { surfaces[j]->Release(); surfaces[j] = nullptr; }
				rtvs[j].Reset();
			}
		}
	}
	if (!surfacesOk) {
		log_msg(2, "lvr009c all presentable surface descriptors failed");
		release_iface(display);
		deviceEx->Release();
		return false;
	}
	log_msg(1, "lvr009c surfaces created with pdCand=%d htcDesc=%d", usedPdIdx, (pdCandidates[usedPdIdx].surfaceFlags == 7 && pdCandidates[usedPdIdx].apiSupport == 3) ? 1 : 0);

	ALVRFence* fences[4] = {nullptr, nullptr, nullptr, nullptr};
	for (int i = 0; i < 4; ++i) {
		if (deviceEx->CreateFence(&fences[i]) != ALVR_OK || !fences[i]) {
			log_msg(2, "lvr009c CreateFence %d failed", i);
			for (int j = 0; j <= i; ++j) if (fences[j]) fences[j]->Release();
			for (int j = 0; j < 4; ++j) if (surfaces[j]) surfaces[j]->Release();
			release_iface(display);
			deviceEx->Release();
			return false;
		}
	}
	ALVRFence* presentFence = nullptr;
	ALVR_RESULT pfr = deviceEx->CreateFence(&presentFence);
	log_msg(1, "lvr009c dedicated CreateFence presentFence ret=%d fence=%p", (int)pfr, (void*)presentFence);
	HANDLE vsEv = nullptr;
	int vsEvOk = 0;
	if (g_htcVsyncEnabled.load()) {
		vsEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		if (vsEv) {
			int vsr = vcall<int32_t>(display, 21, vsEv, 0u, static_cast<uint8_t>(1));
			vsEvOk = (vsr == ALVR_OK);
			log_msg(1, "lvr009c SetOsEventOnVsync(hEvent=%p, 0, true) ret=%d ok=%d", (void*)vsEv, vsr, vsEvOk);
			if (!vsEvOk) { CloseHandle(vsEv); vsEv = nullptr; }
		}
	}
	PresentWorker* w = new PresentWorker();
	w->display = display;
	w->presentFence = (pfr == ALVR_OK && presentFence) ? presentFence : nullptr;
	w->vsyncEvent = vsEv;
	w->vsyncEventOk = vsEvOk;
	w->htcVsync = (g_htcVsyncEnabled.load() && vsEvOk) ? 1 : 0;
	log_msg(1, "lvr009c htcVsync active=%d", w->htcVsync);
	{
		const uint32_t htotal = dm.hActive + dm.hBlank;
		const uint32_t vtotal = dm.vActive + dm.vBlank;
		if (dm.pixelClockKHz > 0 && htotal > 0 && vtotal > 0) {
			const double refreshHz = static_cast<double>(dm.pixelClockKHz) * 1000.0 / (static_cast<double>(htotal) * static_cast<double>(vtotal));
			if (refreshHz > 30.0 && refreshHz < 500.0) w->vsyncPeriodSec = 1.0 / refreshHz;
		}
	}
	log_msg(1, "lvr009c panel vsyncPeriodMs=%.4f", w->vsyncPeriodSec * 1000.0);
	for (int i = 0; i < 4; ++i) {
		w->surfaces[i] = surfaces[i];
		w->fences[i] = fences[i];
		st.lvr.surfaces[i] = surfaces[i];
		st.lvr.rtvs[i] = rtvs[i];
		st.lvr.fences[i] = fences[i];
	}
	st.lvr.display = display;
	st.lvr.deviceEx = deviceEx;
	st.lvr.worker = w;
	st.lvr.panelW = panelW;
	st.lvr.panelH = panelH;
	log_msg(1, "lvr009c worker mode fixed vsync-lock");
	std::thread(present_worker_main, w).detach();
	log_msg(1, "lvr009c created 4 presentable surfaces async-present-thread started htcVsync=%d", w->htcVsync);
	st.lvr_ready.store(true);
	log_msg(1, "lvr009c LiquidVR ready for 009 Present on attempt %u", st.lvr_attempts);
	return true;
}

double pose_qpc_sec();

double targetMinusSumMsSafe(double sumMs, uint32_t n) {
	return n ? sumMs / static_cast<double>(n) : 0.0;
}

void present_worker_htc_vsync_loop(PresentWorker* w) {
	uint64_t tickCount = 0, vsTimeoutCount = 0;
	double logWindowStartQpc = pose_qpc_sec(), prevTickQpc = 0.0;
	double minDtMs = 1e9, maxDtMs = 0.0, targetMinusSumMs = 0.0;
	uint32_t targetMinusCount = 0;

	for (;;) {
		DWORD wrEv = WaitForSingleObject(w->vsyncEvent, 50);
		const double qpcVs = pose_qpc_sec();
		if (wrEv != WAIT_OBJECT_0) {
			++vsTimeoutCount;
			log_msg(2, "lvr009c htc-vsync event wait non-object ret=0x%lx totalTimeouts=%llu", (unsigned long)wrEv, (unsigned long long)vsTimeoutCount);
		}
		++tickCount;

		if (g_vsyncFn) g_vsyncFn(0.0);
		g_lastVsFenceQpc.store(qpcVs, std::memory_order_relaxed);

		if (prevTickQpc > 0.0) {
			const double dtMs = (qpcVs - prevTickQpc) * 1000.0;
			if (dtMs < minDtMs) minDtMs = dtMs;
			if (dtMs > maxDtMs) maxDtMs = dtMs;
		}
		prevTickQpc = qpcVs;

		int idx = -1;
		bool isRePresent = false;
		double itemTargetQpc = 0.0;
		{
			std::lock_guard<std::mutex> lk(w->mtx);
			uint64_t bestSeq = ~0ULL;
			for (int j = 0; j < 4; ++j) {
				if (w->slotState[j] == 1 && w->slotSeq[j] < bestSeq) {
					bestSeq = w->slotSeq[j];
					idx = j;
				}
			}
			if (idx >= 0) {
				w->slotState[idx] = 2;
				itemTargetQpc = w->slotTargetQpc[idx];
				int oldHold = w->holdIdx;
				if (oldHold >= 0 && oldHold != idx && w->slotState[oldHold] == 4) w->slotState[oldHold] = 0;
				w->holdIdx = idx;
			} else if (w->holdIdx >= 0) {
				idx = w->holdIdx;
				isRePresent = true;
			}
		}

		if (!isRePresent && itemTargetQpc > 0.0) {
			targetMinusSumMs += (itemTargetQpc - qpcVs) * 1000.0;
			++targetMinusCount;
		}

		if (idx >= 0) {
			const auto t0 = std::chrono::steady_clock::now();
			const ALVR_RESULT wr = isRePresent ? ALVR_OK : w->fences[idx]->Wait(1000);
			const auto t1 = std::chrono::steady_clock::now();
			ALVRFence* pf = w->presentFence ? w->presentFence : w->fences[idx];
			const int pr = (wr == ALVR_OK) ? vcall<int32_t>(w->display, 15, w->surfaces[idx], kPresentModeVsync, pf) : -1;
			ALVR_RESULT pw = ALVR_OK;
			if (pr == ALVR_OK && w->presentFence) pw = pf->Wait(2000);
			const auto t3 = std::chrono::steady_clock::now();
			const double rMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
			const double vMs = std::chrono::duration<double, std::milli>(t3 - t1).count();

			std::lock_guard<std::mutex> lk(w->mtx);
			w->winDone++;
			w->winLoopTotal++;
			w->winAlvrPresents++;
			w->winRenderMs += rMs;
			w->winVsyncMs += vMs;
			if (wr != ALVR_OK) w->winRenderErr++;
			if (pr != ALVR_OK) w->winPresentErr++;
			if (pw != ALVR_OK) w->winVsyncErr++;
			if (!isRePresent) w->slotState[idx] = 4;
			else w->winRePresents++;
		} else {
			std::lock_guard<std::mutex> lk(w->mtx);
			w->winDone++;
			w->winLoopTotal++;
		}

		{
			std::lock_guard<std::mutex> lk(w->mtx);
			uint32_t mis = 0, drop = 0;
			if (w->lastFtQpc > 0.0) {
				const double dt = qpcVs - w->lastFtQpc;
				if (dt > 0.002 && dt < 0.05) {
					const double tv = w->vsyncPeriodSec;
					uint32_t k = static_cast<uint32_t>(dt / tv + 0.5);
					if (k < 1) k = 1;
					if (k > 1) { mis = 1; drop = k - 1; }
				}
			}
			w->lastFtQpc = qpcVs;
			w->lastMis = mis;
			w->lastDrop = drop;
			w->winFtMis += mis;
			w->winFtDrop += drop;
		}

		if (tickCount % 200 == 0) {
			const double nowQpc = pose_qpc_sec();
			const double el = nowQpc - logWindowStartQpc;
			const double rateHz = el > 0.0 ? 199.0 / el : 0.0;
			log_msg(1, "lvr009c htc-vsync ticks n=200 rateHz=%.2f dtMsMin=%.3f dtMsMax=%.3f timeouts=%llu targetMinusVsAvgMs=%.3f (n=%u)",
				rateHz, minDtMs, maxDtMs, (unsigned long long)vsTimeoutCount,
				targetMinusSumMsSafe(targetMinusSumMs, targetMinusCount), targetMinusCount);
			logWindowStartQpc = nowQpc;
			minDtMs = 1e9; maxDtMs = 0.0; targetMinusSumMs = 0.0; targetMinusCount = 0;
		}
	}
}

void present_worker_main(PresentWorker* w) {
	BOOL prioOk = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
	log_msg(1, "lvr009c present worker priority TIME_CRITICAL ok=%d", prioOk ? 1 : 0);
	if (w->htcVsync && w->vsyncEventOk) {
		present_worker_htc_vsync_loop(w);
		return;
	}
	uint64_t vsyncCbSent = 0;
	uint64_t phCount = 0;
	double phPresentRemSum = 0.0, phPresentRemMin = 1e9, phPresentRemMax = -1e9;
	double phVsyncRemSum = 0.0, phVsyncRemMin = 1e9, phVsyncRemMax = -1e9;
	auto hasReady = [&]() {
		for (int i = 0; i < 4; ++i) if (w->slotState[i] == 1) return true;
		return false;
	};
	for (;;) {
		int idx = -1;
		bool isRePresent = false;
		double itemTargetQpc = 0.0;
		{
			std::unique_lock<std::mutex> lk(w->mtx);
			if (w->holdIdx < 0) {
				if (!w->cv.wait_for(lk, std::chrono::milliseconds(5), hasReady)) continue;
			} else {
				w->cv.wait_for(lk, std::chrono::microseconds(1200), hasReady);
			}
			uint64_t bestSeq = ~0ULL;
			for (int j = 0; j < 4; ++j) {
				if (w->slotState[j] == 1 && w->slotSeq[j] < bestSeq) {
					bestSeq = w->slotSeq[j];
					idx = j;
				}
			}
			if (idx >= 0) {
				w->slotState[idx] = 2;
				itemTargetQpc = w->slotTargetQpc[idx];
				int oldHold = w->holdIdx;
				if (oldHold >= 0 && oldHold != idx && w->slotState[oldHold] == 4) w->slotState[oldHold] = 0;
				w->holdIdx = idx;
			} else if (w->holdIdx >= 0) {
				idx = w->holdIdx;
				isRePresent = true;
			}
		}
		if (idx < 0) continue;
		const auto t0 = std::chrono::steady_clock::now();
		const ALVR_RESULT wr = isRePresent ? ALVR_OK : w->fences[idx]->Wait(1000);
		const auto t1 = std::chrono::steady_clock::now();
		const double qpcPrePresent = pose_qpc_sec();
		const int pr = (wr == ALVR_OK) ? vcall<int32_t>(w->display, 15, w->surfaces[idx], kPresentModeVsync, w->fences[idx]) : -1;
		const auto t2 = std::chrono::steady_clock::now();
		const ALVR_RESULT wv = w->fences[idx]->Wait(100);
		if (g_vsyncFn && wv == ALVR_OK) {
			g_vsyncFn(0.0);
			vsyncCbSent++;
		}
		const double qpcAfterVsync = pose_qpc_sec();
		g_lastVsFenceQpc.store(qpcAfterVsync, std::memory_order_relaxed);
		if (!isRePresent) {
			const double targetQpc = itemTargetQpc;
			if (targetQpc > 0.0) {
				const double remPreMs = (targetQpc - qpcPrePresent) * 1000.0;
				const double remVsMs = (targetQpc - qpcAfterVsync) * 1000.0;
				phCount++;
				phPresentRemSum += remPreMs;
				phVsyncRemSum += remVsMs;
				if (remPreMs < phPresentRemMin) phPresentRemMin = remPreMs;
				if (remPreMs > phPresentRemMax) phPresentRemMax = remPreMs;
				if (remVsMs < phVsyncRemMin) phVsyncRemMin = remVsMs;
				if (remVsMs > phVsyncRemMax) phVsyncRemMax = remVsMs;
			}
			if (phCount >= 200) {
				log_msg(1, "lvr009c phase n=%llu targetMinusPresentMs avg=%.3f (min=%.3f max=%.3f) targetMinusAfterVsyncMs avg=%.3f (min=%.3f max=%.3f) periodMs=%.3f vsyncCb=%llu",
					(unsigned long long)phCount, phPresentRemSum / phCount, phPresentRemMin, phPresentRemMax,
					phVsyncRemSum / phCount, phVsyncRemMin, phVsyncRemMax,
					(qpcAfterVsync - qpcPrePresent) * 1000.0, (unsigned long long)vsyncCbSent);
				phCount = 0;
				phPresentRemSum = 0.0; phPresentRemMin = 1e9; phPresentRemMax = -1e9;
				phVsyncRemSum = 0.0; phVsyncRemMin = 1e9; phVsyncRemMax = -1e9;
			}
		}
		const auto t3 = std::chrono::steady_clock::now();
		const double rMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
		const double vMs = std::chrono::duration<double, std::milli>(t3 - t2).count();
		{
			std::lock_guard<std::mutex> lk(w->mtx);
			w->winDone++;
			w->winLoopTotal++;
			w->winRenderMs += rMs;
			w->winVsyncMs += vMs;
			if (wr != ALVR_OK) w->winRenderErr++;
			if (pr != ALVR_OK) w->winPresentErr++;
			if (wv != ALVR_OK) w->winVsyncErr++;
			if (!isRePresent) {
				w->slotState[idx] = 4;
			} else {
				w->winRePresents++;
			}
			uint32_t mis = 0, drop = 0;
			if (w->lastFtQpc > 0.0) {
				const double dt = qpcAfterVsync - w->lastFtQpc;
				if (dt > 0.002 && dt < 0.05) {
					const double tv = w->vsyncPeriodSec;
					uint32_t k = static_cast<uint32_t>(dt / tv + 0.5);
					if (k < 1) k = 1;
					if (k > 1) { mis = 1; drop = k - 1; }
				}
			}
			w->lastFtQpc = qpcAfterVsync;
			w->lastMis = mis;
			w->lastDrop = drop;
			w->winFtMis += mis;
			w->winFtDrop += drop;
		}
	}
}

double pose_qpc_sec() {
	static LARGE_INTEGER freq = []() { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return f; }();
	LARGE_INTEGER c{};
	QueryPerformanceCounter(&c);
	return static_cast<double>(c.QuadPart) / static_cast<double>(freq.QuadPart);
}

} // namespace

// ---------- C++ IVRDriverDirectModeComponent implementation ----------

void SelfDirectMode::CreateSwapTextureSet(uint32_t unPid, const SwapTextureSetDesc_t* pDesc, SwapTextureSet_t* pOut) {
	State& st = g_state();
	if (!pOut) return;
	pOut->rSharedTextureHandles[0] = 0;
	pOut->rSharedTextureHandles[1] = 0;
	pOut->rSharedTextureHandles[2] = 0;
	pOut->unTextureFlags = 0;
	if (!pDesc) return;

	// Wait briefly (bounded 500ms) for background D3D init if CreateSwapTextureSet arrives early.
	if (!st.d3d_ready.load() || !st.device) {
		st.createSetFail++;
		log_msg(2, "lvr009c CreateSwapTextureSet called but D3D not ready");
		return;
	}

	std::lock_guard<std::mutex> lk(st.mutex);
	st.createCalls++;
	DXGI_FORMAT storageFmt = static_cast<DXGI_FORMAT>(pDesc->nFormat);
	if (storageFmt == DXGI_FORMAT_R8G8B8A8_TYPELESS) storageFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
	else if (storageFmt == DXGI_FORMAT_B8G8R8A8_TYPELESS) storageFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
	else if (storageFmt == DXGI_FORMAT_B8G8R8X8_TYPELESS) storageFmt = DXGI_FORMAT_B8G8R8X8_UNORM;
	else if (storageFmt == DXGI_FORMAT_R16G16B16A16_TYPELESS) storageFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
	D3D11_TEXTURE2D_DESC td{};
	td.Width = pDesc->nWidth;
	td.Height = pDesc->nHeight;
	td.MipLevels = 1;
	td.ArraySize = 1;
	td.Format = storageFmt;
	td.SampleDesc.Count = pDesc->nSampleCount ? pDesc->nSampleCount : 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

	OwnedSet set;
	set.pid = unPid;
	bool ok = true;
	for (int i = 0; i < 3; ++i) {
		HRESULT hr = st.device->CreateTexture2D(&td, nullptr, &set.tex[i]);
		if (SUCCEEDED(hr) && set.tex[i]) {
			hr = st.device->CreateShaderResourceView(set.tex[i].Get(), nullptr, &set.srv[i]);
		}
		if (SUCCEEDED(hr) && set.srv[i]) {
			ComPtr<IDXGIResource> xr;
			hr = set.tex[i].As(&xr);
			if (SUCCEEDED(hr)) {
				HANDLE h = nullptr;
				hr = xr->GetSharedHandle(&h);
				set.handles[i] = reinterpret_cast<uint64_t>(h);
			}
		}
		if (FAILED(hr) || !set.handles[i] || !set.srv[i]) {
			log_msg(2, "lvr009c CreateSwapTextureSet texture %d failed hr=0x%08x", i, (unsigned)hr);
			ok = false;
			break;
		}
	}
	if (ok) {
		for (int i = 0; i < 3; ++i) pOut->rSharedTextureHandles[i] = set.handles[i];
		st.sets.push_back(std::move(set));
	} else {
		st.createSetFail++;
	}
	uint64_t cc = st.createCalls;
	if (cc <= 12 || cc % 64 == 0) {
		log_msg(1, "lvr009c CreateSwapTextureSet #%llu pid=%u %ux%u fmt=%u samples=%u ok=%d this=%p tid=%lu handles=[0x%llx,0x%llx,0x%llx]",
			(unsigned long long)cc, unPid, pDesc->nWidth, pDesc->nHeight, pDesc->nFormat, pDesc->nSampleCount, (int)ok,
			(void*)this, GetCurrentThreadId(),
			(unsigned long long)pOut->rSharedTextureHandles[0],
			(unsigned long long)pOut->rSharedTextureHandles[1],
			(unsigned long long)pOut->rSharedTextureHandles[2]);
	}
}

void SelfDirectMode::DestroySwapTextureSet(vr::SharedTextureHandle_t h) {
	State& st = g_state();
	std::lock_guard<std::mutex> lk(st.mutex);
	st.destroySetCalls++;
	size_t before = st.sets.size();
	st.sets.erase(std::remove_if(st.sets.begin(), st.sets.end(), [h](const OwnedSet& s) {
		return s.handles[0] == h || s.handles[1] == h || s.handles[2] == h;
	}), st.sets.end());
	size_t removed = before - st.sets.size();
	if (removed) st.externalSrv.erase(h);
	log_msg(1, "lvr009c DestroySwapTextureSet handle=0x%llx removed=%zu (tid=%lu)", (unsigned long long)h, removed, GetCurrentThreadId());
}

void SelfDirectMode::DestroyAllSwapTextureSets(uint32_t unPid) {
	State& st = g_state();
	std::lock_guard<std::mutex> lk(st.mutex);
	size_t before = st.sets.size();
	st.sets.erase(std::remove_if(st.sets.begin(), st.sets.end(), [unPid](const OwnedSet& s) {
		return s.pid == unPid;
	}), st.sets.end());
	size_t removed = before - st.sets.size();
	if (removed || st.postCalls < 20) {
		log_msg(1, "lvr009c DestroyAllSwapTextureSets pid=%u removed=%zu tid=%lu", unPid, removed, GetCurrentThreadId());
	}
}

void SelfDirectMode::GetNextSwapTextureSetIndex(vr::SharedTextureHandle_t handles[2], uint32_t (*pIndices)[2]) {
	State& st = g_state();
	std::lock_guard<std::mutex> lk(st.mutex);
	st.getNextCalls++;
	if (!pIndices) return;
	uint64_t h[2] = { handles ? handles[0] : 0, handles ? handles[1] : 0 };
	bool found[2] = {false, false};
	for (int e = 0; e < 2; ++e) {
		(*pIndices)[e] = 0;
		for (auto& set : st.sets) {
			bool hit = (set.handles[0] == h[e] || set.handles[1] == h[e] || set.handles[2] == h[e]);
			if (hit) {
				(*pIndices)[e] = set.nextIndex;
				set.nextIndex = (set.nextIndex + 1) % 3;
				found[e] = true;
				break;
			}
		}
	}
	if (st.getNextCalls <= 12 || !found[0] || !found[1]) {
		if (st.getNextCalls <= 12 || (st.getNextCalls % 120 == 0)) {
			log_msg(1, "lvr009c GetNext #%llu handles=[0x%llx,0x%llx] -> [%u,%u] found=[%d,%d] tid=%lu",
				(unsigned long long)st.getNextCalls, (unsigned long long)h[0], (unsigned long long)h[1],
				(*pIndices)[0], (*pIndices)[1], (int)found[0], (int)found[1], GetCurrentThreadId());
		}
	}
}

void SelfDirectMode::SubmitLayer(const SubmitLayerPerEye_t (&perEye)[2]) {
	State& st = g_state();
	std::lock_guard<std::mutex> lk(st.mutex);
	st.submitCalls++;
	if (st.queues.size() < kMaxQueuedLayers) {
		std::array<LayerPerEye, 2> arr{perEye[0], perEye[1]};
		st.queues.push_back(arr);
	}
	{
		PoseProbeShared& ps = pose_shared();
		ps.atomicLayerPredSec.store(static_cast<double>(perEye[0].flHmdPosePredictionTimeInSecondsFromNow), std::memory_order_relaxed);
		const double lq = pose_qpc_sec();
		ps.atomicLayerQpcSec.store(lq, std::memory_order_relaxed);
		st.lastSubmitQpcSec = lq;
	}
	if (st.submitCalls <= 12) {
		const auto& l = perEye[0];
		const auto& r = perEye[1];
		log_msg(1, "lvr009c SubmitLayer #%llu this=%p tid=%lu queues=%zu L tex=0x%llx depthTex=0x%llx bounds=(%.3f,%.3f)-(%.3f,%.3f) pred=%.5f poseT=(%.3f,%.3f,%.3f); R tex=0x%llx",
			(unsigned long long)st.submitCalls, (void*)this, GetCurrentThreadId(), st.queues.size(),
			(unsigned long long)l.hTexture, (unsigned long long)l.hDepthTexture, l.bounds.uMin, l.bounds.vMin, l.bounds.uMax, l.bounds.vMax,
			l.flHmdPosePredictionTimeInSecondsFromNow, l.mHmdPose.m[0][3], l.mHmdPose.m[1][3], l.mHmdPose.m[2][3],
			(unsigned long long)r.hTexture);
	}
}

void SelfDirectMode::Present(vr::SharedTextureHandle_t syncTexture) {
	State& st = g_state();
	std::lock_guard<std::mutex> lk(st.mutex);
	const auto tStart = std::chrono::steady_clock::now();
	st.presentCalls++;
	st.winPresents++;

	if (!st.lvr_ready.load() && st.d3d_ready.load()) {
		ensure_liquidvr_locked(st);
	}

	// Sync texture keyed mutex handling: AcquireSync(0, 10) with strict S_OK check (after LiquidVR Open).
	bool syncLocked = false;
	if (syncTexture != 0) {
		auto it = st.syncCache.find(syncTexture);
		if (it == st.syncCache.end()) {
			if (st.syncCache.size() > 32) st.syncCache.clear();
			SyncEntry se;
			HRESULT hr = st.device ? st.device->OpenSharedResource(
				reinterpret_cast<HANDLE>(static_cast<uintptr_t>(syncTexture)), IID_PPV_ARGS(&se.tex)) : E_FAIL;
			if (SUCCEEDED(hr) && se.tex) {
				hr = se.tex->QueryInterface(IID_PPV_ARGS(&se.mutex));
			}
			if (FAILED(hr) || !se.mutex) {
				if (st.winSyncOtherHr < 8) {
					log_msg(2, "lvr009c syncTexture open/mutex failed handle=0x%llx hr=0x%08x",
						(unsigned long long)syncTexture, (unsigned)hr);
				}
				st.winSyncOtherHr++;
				st.lastSyncHr = static_cast<uint32_t>(hr);
			} else {
				it = st.syncCache.emplace(syncTexture, std::move(se)).first;
			}
		}
		if (it != st.syncCache.end() && it->second.mutex) {
			HRESULT hr = it->second.mutex->AcquireSync(0, 10);
			st.lastSyncHr = static_cast<uint32_t>(hr);
			if (hr == S_OK) {
				syncLocked = true;
				st.winSyncOk++;
			} else if (static_cast<uint32_t>(hr) == 0x102u) {
				st.winSyncTimeout++;
			} else {
				st.winSyncOtherHr++;
			}
		}
	}

	size_t layerCount = 0;
	bool doAtwDraw = false;
	if (st.lvr_ready.load() && st.ctx) {
		if (g_atwParam != 0.0f && g_poseFn != nullptr && !st.queues.empty()) {
			const double nowQpc = pose_qpc_sec();
			const double vsP = (st.lvr.worker && st.lvr.worker->vsyncPeriodSec > 0.001) ? st.lvr.worker->vsyncPeriodSec : (1.0 / 120.0);
			double toVs = vsP;
			const double lastVq = g_lastVsFenceQpc.load(std::memory_order_relaxed);
			if (lastVq > 0.0 && (nowQpc - lastVq) < 0.05) {
				double ph = std::fmod(nowQpc - lastVq, vsP);
				if (ph < 0.0) ph += vsP;
				toVs = vsP - ph;
				if (toVs < 0.0005) toVs += vsP;
			}
			const float predSec = static_cast<float>(toVs + 0.0004);
			float curMat[12] = {}, meta[6] = {};
			const int pv = g_poseFn(predSec, curMat, meta);
			float eyeAngDeg = 0.0f;
			for (int e = 0; e < 2; ++e) {
				const LayerPerEye& ly = st.queues.front()[e];
				float Rr[9], Rc[9];
				for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) {
					Rr[r * 3 + c] = ly.mHmdPose.m[r][c];
					Rc[r * 3 + c] = curMat[r * 4 + c];
				}
				float Mrel[9];
				for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) {
					Mrel[i * 3 + j] = Rr[0 * 3 + i] * Rc[j] + Rr[1 * 3 + i] * Rc[3 + j] + Rr[2 * 3 + i] * Rc[6 + j];
				}
				const float ct = std::max(-1.0f, std::min(1.0f, (Mrel[0] + Mrel[4] + Mrel[8] - 1.0f) * 0.5f));
				float angleDeg = std::acos(ct) * 57.2957795f;
				if (!std::isfinite(angleDeg)) angleDeg = 0.0f;
				if (e == 0) eyeAngDeg = angleDeg;
				float P[16], invP[16], cold4[16], invCold[16], cnew4[16], Mvd[16];
				for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) {
					P[r * 4 + c] = ly.mProjection.m[r][c];
					cold4[r * 4 + c] = (r < 3 && c < 4) ? ly.mHmdPose.m[r][c] : ((r == 3 && c == 3) ? 1.0f : 0.0f);
					cnew4[r * 4 + c] = (r < 3) ? curMat[r * 4 + c] : ((c == 3) ? 1.0f : 0.0f);
				}
				const bool angleOk = std::isfinite(angleDeg) && angleDeg <= 15.0f;
				st.atwReady[e] = false;
				mat4_identity(invP);
				if (mat4_inverse(P, invP) && mat4_inverse(cold4, invCold) && pv != 0 && angleOk) {
					mat4_mul(invCold, cnew4, Mvd);
					float Rmvd[9];
					for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) Rmvd[r * 3 + c] = Mvd[r * 4 + c];
					float Rs[9];
					mat3_scaled_rotation(Rmvd, g_atwParam, Rs);
					const float sStr = std::max(0.0f, std::min(1.0f, g_atwParam));
					float T[16]; mat4_identity(T);
					for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) T[r * 4 + c] = Rs[r * 3 + c];
					T[3] = sStr * Mvd[3];
					T[7] = sStr * Mvd[7];
					T[11] = sStr * Mvd[11];
					float Ti[16], C[16];
					mat4_mul(T, invP, Ti);
					mat4_mul(P, Ti, C);
					std::memcpy(st.atwMatF[e], C, 16 * sizeof(float));
					const float dRef = 2.5f;
					float zNdc = (P[2 * 4 + 2] * (-dRef) + P[2 * 4 + 3]) / (P[3 * 4 + 2] * (-dRef));
					if (!std::isfinite(zNdc)) zNdc = 1.0f;
					st.atwMatF[e][16] = zNdc;
					st.atwMatF[e][17] = st.atwMatF[e][18] = st.atwMatF[e][19] = 0.0f;
					st.atwReady[e] = true;
				} else {
					float I20[20]; mat4_identity(I20); I20[16] = 1.0f;
					for (int k = 0; k < 20; ++k) st.atwMatF[e][k] = (k < 16) ? I20[k] : (k == 16 ? 1.0f : 0.0f);
				}
			}
			const float dx = curMat[3] - st.queues.front()[0].mHmdPose.m[0][3];
			const float dy = curMat[7] - st.queues.front()[0].mHmdPose.m[1][3];
			const float dz = curMat[11] - st.queues.front()[0].mHmdPose.m[2][3];
			st.winAtwN++;
			st.winAtwAngleSum += eyeAngDeg;
			if (eyeAngDeg > st.winAtwAngleMax) st.winAtwAngleMax = eyeAngDeg;
			st.winAtwPosMmSum += std::sqrt(dx * dx + dy * dy + dz * dz) * 1000.0f;
			st.winAtwVelSum += std::sqrt(meta[0] * meta[0] + meta[1] * meta[1] + meta[2] * meta[2]) * 57.2957795f;
			st.winAtwPredMsSum += predSec * 1000.0f;
			doAtwDraw = (g_atwParam > 0.0f) && st.atwReady[0] && st.atwReady[1] && st.psAtw && st.atwRtv[0] && st.atwRtv[1];
		}
		layerCount = render_eye_layers_to_targets(st);
		ID3D11DeviceContext* ctx = st.ctx.Get();
		int idx = static_cast<int>((st.presentCalls - 1) & 3u);
		PresentWorker* w = st.lvr.worker;
		bool claimed = false;
		if (w) {
			std::lock_guard<std::mutex> wlk(w->mtx);
			for (int k = 0; k < 4; ++k) {
				int j = (idx + k) & 3;
				if (w->slotState[j] == 0) {
					idx = j;
					w->slotState[idx] = 3;
					claimed = true;
					break;
				}
			}
		}
		if (claimed) {
		ID3D11RenderTargetView* panelRtv = st.lvr.rtvs[idx].Get();
		const uint32_t halfW = st.lvr.panelW / 2;
		const uint32_t fullH = st.lvr.panelH;

		ctx->OMSetRenderTargets(0, nullptr, nullptr);
		ctx->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
		ctx->IASetInputLayout(nullptr);
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx->RSSetState(st.rs.Get());
		ctx->VSSetShader(st.vs.Get(), nullptr, 0);
		ID3D11SamplerState* samps[1] = {st.sampler.Get()};
		ctx->PSSetSamplers(0, 1, samps);

		if (doAtwDraw) {
			ctx->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
			ctx->PSSetShader(st.psAtw.Get(), nullptr, 0);
			ID3D11Buffer* acb[1] = {st.atwCb.Get()};
			ctx->PSSetConstantBuffers(1, 1, acb);
			D3D11_VIEWPORT avp{0.0f, 0.0f, static_cast<float>(st.eyeW), static_cast<float>(st.eyeH), 0.0f, 1.0f};
			for (int e = 0; e < 2; ++e) {
				upload_atw_cb(ctx, st.atwCb.Get(), st.atwMatF[e]);
				ID3D11RenderTargetView* artv[1] = {st.atwRtv[e].Get()};
				ctx->OMSetRenderTargets(1, artv, nullptr);
				ctx->RSSetViewports(1, &avp);
				ID3D11ShaderResourceView* esrv[1] = {st.eyeSrv[e].Get()};
				ctx->PSSetShaderResources(0, 1, esrv);
				ctx->Draw(3, 0);
			}
		}

		// Re-run lens/composite pass directly to panel from eyeRT (render_eye_layers_to_targets bound eye RTVs;
		// below binds panel RT and matches run 1 draw sequence).
		const bool useLens = st.lensEnabled && st.lutSrv[0] && st.lutSrv[1] && st.lutCaSrv[0] && st.lutCaSrv[1];
		ID3D11RenderTargetView* rtvs[1] = {panelRtv};
		ctx->OMSetRenderTargets(1, rtvs, nullptr);
		for (int e = 0; e < 2; ++e) {
			D3D11_VIEWPORT vp{static_cast<float>(e * halfW), 0.0f, static_cast<float>(halfW), static_cast<float>(fullH), 0.0f, 1.0f};
			ctx->RSSetViewports(1, &vp);
			ID3D11ShaderResourceView* eyeIn = (doAtwDraw && st.atwSrv[e]) ? st.atwSrv[e].Get() : st.eyeSrv[e].Get();
			if (useLens) {
				ctx->PSSetShader(st.psLens.Get(), nullptr, 0);
				ID3D11ShaderResourceView* srvs[3] = {eyeIn, st.lutSrv[e].Get(), st.lutCaSrv[e].Get()};
				ctx->PSSetShaderResources(0, 3, srvs);
			} else {
				ctx->PSSetShader(st.psLayer.Get(), nullptr, 0);
				ID3D11ShaderResourceView* srvs[1] = {eyeIn};
				ctx->PSSetShaderResources(0, 1, srvs);
			}
			ctx->Draw(3, 0);
		}
		ID3D11ShaderResourceView* nullSrvs[3] = {nullptr, nullptr, nullptr};
		ctx->PSSetShaderResources(0, 3, nullSrvs);
		ctx->OMSetRenderTargets(0, nullptr, nullptr);

		if (g_lumFn && st.lumTex && st.lumRtv && st.psLum && (st.presentCalls % 4 == 0)) {
			const int slot = st.lumWriteIdx;
			if (st.lumPending[slot]) {
				D3D11_MAPPED_SUBRESOURCE ms{};
				HRESULT mhr = ctx->Map(st.lumStaging[slot].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &ms);
				if (mhr == S_OK) {
					const uint32_t stride = static_cast<uint32_t>(ms.RowPitch / sizeof(float));
					double sumLum = 0.0, sumBright = 0.0;
					const float* base = static_cast<const float*>(ms.pData);
					for (uint32_t y = 0; y < 64; ++y) {
						const float* row = base + y * stride;
						for (uint32_t x = 0; x < 64; ++x) {
							sumLum += row[x * 4 + 0];
							sumBright += row[x * 4 + 1];
						}
					}
					ctx->Unmap(st.lumStaging[slot].Get(), 0);
					st.lumPending[slot] = false;
					const double invN = 1.0 / (64.0 * 64.0);
					float meanLum = static_cast<float>(sumLum * invN);
					float brightFrac = static_cast<float>(sumBright * invN);
					if (meanLum < 0.0f) meanLum = 0.0f;
					if (brightFrac < 0.0f) brightFrac = 0.0f;
					if (g_lumFn) g_lumFn(meanLum, brightFrac);
				}
			}
			if (!st.lumPending[slot]) {
				ID3D11RenderTargetView* lumRtvs[1] = {st.lumRtv.Get()};
				D3D11_VIEWPORT lvp{0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
				ctx->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
				ctx->OMSetRenderTargets(1, lumRtvs, nullptr);
				ctx->RSSetViewports(1, &lvp);
				ctx->PSSetShader(st.psLum.Get(), nullptr, 0);
				ID3D11ShaderResourceView* lsrvs[3] = {st.eyeSrv[0].Get(), nullptr, nullptr};
				ctx->PSSetShaderResources(0, 3, lsrvs);
				ctx->Draw(3, 0);
				ctx->PSSetShaderResources(0, 3, nullSrvs);
				ctx->OMSetRenderTargets(0, nullptr, nullptr);
				ctx->CopyResource(st.lumStaging[slot].Get(), st.lumTex.Get());
				st.lumPending[slot] = true;
				st.lumWriteIdx ^= 1;
			}
		}
		ctx->Flush();

		const ALVR_RESULT sfr = (st.lvr.deviceEx && st.lvr.fences[idx]) ? st.lvr.deviceEx->SubmitFence(0, st.lvr.fences[idx]) : ALVR_FAIL;
		if (sfr == ALVR_OK) {
			{
				std::lock_guard<std::mutex> wlk(w->mtx);
				for (int j = 0; j < 4; ++j) {
					if (j != idx && w->slotState[j] == 1) {
						w->slotState[j] = 0;
						w->winSuperseded++;
					}
				}
				w->slotSeq[idx] = ++w->queuedSeq;
				w->slotTargetQpc[idx] = pose_shared().atomicLayerQpcSec.load(std::memory_order_relaxed) + pose_shared().atomicLayerPredSec.load(std::memory_order_relaxed);
				w->slotState[idx] = 1;
			}
			w->cv.notify_all();
		} else {
			{
				std::lock_guard<std::mutex> wlk(w->mtx);
				w->slotState[idx] = 0;
				st.winFenceErr++;
			}
		}
		} else {
			st.queues.clear();
			st.winSlotSkips++;
		}
	} else {
		layerCount = st.queues.size();
		st.queues.clear();
		st.winZeroLayerPresents++;
	}

	if (syncLocked) {
		// Find mutex again via cache iterator (we still hold st.mutex).
		auto it = st.syncCache.find(syncTexture);
		if (it != st.syncCache.end() && it->second.mutex) {
			HRESULT rhr = it->second.mutex->ReleaseSync(0);
			if (rhr != S_OK) st.winReleaseErr++;
		}
	}

	st.winLayersSum += layerCount;
	if (layerCount > 1) st.winMultiLayerFrames++;

	const double cpuMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tStart).count();
	st.winPresentCpuMs += cpuMs;
	if (cpuMs > st.winPresentMaxMs) st.winPresentMaxMs = cpuMs;

	if (st.winPresents >= kWindowPresents) {
		const double n = static_cast<double>(st.winPresents);
		uint64_t wDone = 0, wRErr = 0, wPErr = 0, wVErr = 0, wSuperseded = 0, wRePresents = 0, wFtMis = 0, wFtDrop = 0, wFtPend = 0, wAlvrPres = 0;
		double wRMs = 0.0, wVMs = 0.0;
		if (st.lvr.worker) {
			std::lock_guard<std::mutex> wlk(st.lvr.worker->mtx);
			wDone = st.lvr.worker->winDone;
			wRMs = st.lvr.worker->winRenderMs;
			wVMs = st.lvr.worker->winVsyncMs;
			wRErr = st.lvr.worker->winRenderErr;
			wPErr = st.lvr.worker->winPresentErr;
			wVErr = st.lvr.worker->winVsyncErr;
			wSuperseded = st.lvr.worker->winSuperseded;
			wRePresents = st.lvr.worker->winRePresents;
			wFtMis = st.lvr.worker->winFtMis;
			wFtDrop = st.lvr.worker->winFtDrop;
			wFtPend = st.lvr.worker->ftPendQueries;
			wAlvrPres = st.lvr.worker->winAlvrPresents;
			st.lvr.worker->winDone = 0;
			st.lvr.worker->winAlvrPresents = 0;
			st.lvr.worker->winRenderMs = 0.0;
			st.lvr.worker->winVsyncMs = 0.0;
			st.lvr.worker->winRenderErr = 0;
			st.lvr.worker->winPresentErr = 0;
			st.lvr.worker->winVsyncErr = 0;
			st.lvr.worker->winSuperseded = 0;
			st.lvr.worker->winRePresents = 0;
			st.lvr.worker->winFtMis = 0;
			st.lvr.worker->winFtDrop = 0;
			st.lvr.worker->ftPendQueries = 0;
		}
		const double wn = wDone ? static_cast<double>(wDone) : 1.0;
		log_msg(1, "lvr009c window %u presents: this=%p tid=%lu layers/frame=%.2f (>1 layers %u, emptyPresents %u), Present cpu ms avg=%.3f max=%.3f Post cpu ms avg=%.3f max=%.3f, lvrPresentErr=%llu fenceErr=%llu slotSkips=%llu superseded=%llu throttled=%llu wDone=%llu wAlvrPres=%llu wRendMs=%.3f wVsyncMs=%.3f wRendErr=%llu wPresErr=%llu wVsyncErr=%llu syncOk=%llu syncTimeout=%llu syncOther=%llu (lastHr=0x%x) releaseErr=%llu, totalCalls[create=%llu submit=%llu present=%llu post=%llu getNext=%llu timing=%llu] sets=%zu lens=%d rePresents=%llu ftMis=%llu ftDrop=%llu ftPend=%llu atwN=%llu atwAngleDeg=%.3f atwMaxDeg=%.3f atwPosMm=%.2f atwVelDps=%.2f atwPredMs=%.2f",
			st.winPresents, (void*)this, GetCurrentThreadId(),
			static_cast<double>(st.winLayersSum) / n, st.winMultiLayerFrames, st.winZeroLayerPresents,
			st.winPresentCpuMs / n, st.winPresentMaxMs, st.winPostCpuMs / n, st.winPostMaxMs,
			(unsigned long long)st.winLvrPresentErr, (unsigned long long)st.winFenceErr, (unsigned long long)st.winSlotSkips, (unsigned long long)wSuperseded, (unsigned long long)st.winThrottledFrames,
			(unsigned long long)wDone, (unsigned long long)wAlvrPres, wRMs / wn, wVMs / wn, (unsigned long long)wRErr, (unsigned long long)wPErr, (unsigned long long)wVErr,
			(unsigned long long)st.winSyncOk, (unsigned long long)st.winSyncTimeout,
			(unsigned long long)st.winSyncOtherHr, st.lastSyncHr, (unsigned long long)st.winReleaseErr,
			(unsigned long long)st.createCalls, (unsigned long long)st.submitCalls, (unsigned long long)st.presentCalls,
			(unsigned long long)st.postCalls, (unsigned long long)st.getNextCalls, (unsigned long long)st.timingCalls,
			st.sets.size(), (int)(st.lensEnabled && st.lutSrv[0] != nullptr),
			(unsigned long long)wRePresents, (unsigned long long)wFtMis, (unsigned long long)wFtDrop, (unsigned long long)wFtPend,
			(unsigned long long)st.winAtwN, st.winAtwN ? st.winAtwAngleSum / st.winAtwN : 0.0, st.winAtwAngleMax,
			st.winAtwN ? st.winAtwPosMmSum / st.winAtwN : 0.0, st.winAtwN ? st.winAtwVelSum / st.winAtwN : 0.0, st.winAtwN ? st.winAtwPredMsSum / st.winAtwN : 0.0);

		st.winPresents = 0;
		st.winLayersSum = 0;
		st.winMultiLayerFrames = 0;
		st.winZeroLayerPresents = 0;
		st.winPresentCpuMs = 0.0;
		st.winPresentMaxMs = 0.0;
		st.winPostCpuMs = 0.0;
		st.winPostMaxMs = 0.0;
		st.winLvrPresentErr = 0;
		st.winFenceErr = 0;
		st.winSlotSkips = 0;
		st.winSyncOk = 0;
		st.winSyncTimeout = 0;
		st.winSyncOtherHr = 0;
		st.winReleaseErr = 0;
		st.winThrottledFrames = 0;
		st.winAtwN = 0;
		st.winAtwAngleSum = 0.0;
		st.winAtwAngleMax = 0.0;
		st.winAtwPosMmSum = 0.0;
		st.winAtwVelSum = 0.0;
		st.winAtwPredMsSum = 0.0;
	}
}

void SelfDirectMode::PostPresent(const Throttling_t* pThrottling) {
	State& st = g_state();
	std::lock_guard<std::mutex> lk(st.mutex);
	st.postCalls++;
	if (pThrottling && pThrottling->nFramesToThrottle > 0) {
		st.winThrottledFrames++;
	}
}

void SelfDirectMode::GetFrameTiming(vr::DriverDirectMode_FrameTiming* pFrameTiming) {
	State& st = g_state();
	PresentWorker* w = nullptr;
	{
		std::lock_guard<std::mutex> lk(st.mutex);
		st.timingCalls++;
		if (st.lvr_ready.load()) w = st.lvr.worker;
	}
	if (!pFrameTiming) return;
	if (pFrameTiming->m_nSize >= 20) {
		uint32_t mis = 0, drop = 0;
		if (w) {
			std::lock_guard<std::mutex> wlk(w->mtx);
			mis = w->lastMis;
			drop = w->lastDrop;
			if (w->winLoopTotal == w->ftLastReportedLoop) w->ftPendQueries++;
			else w->ftLastReportedLoop = w->winLoopTotal;
		}
		pFrameTiming->m_nNumFramePresents = 1;
		pFrameTiming->m_nNumMisPresented = mis;
		pFrameTiming->m_nNumDroppedFrames = drop;
	}
	pFrameTiming->m_nReprojectionFlags = 0;
}

// ---------- C exports for Rust driver loader ----------

extern "C" {

__declspec(dllexport) void __cdecl lvr009_set_vsync_callback(VsyncFn cb) {
	g_vsyncFn = cb;
	log_msg(1, "lvr009c vsync callback registered enabled=%d", g_vsyncFn ? 1 : 0);
}

__declspec(dllexport) void __cdecl lvr009_set_pose_callback(PoseFn cb) {
	g_poseFn = cb;
}

__declspec(dllexport) void __cdecl lvr009_set_atw_param(float p) {
	g_atwParam = p;
	if (g_logFn) log_msg(1, "lvr009c liquidvr009Atw param set to %.4f", p);
}

__declspec(dllexport) void __cdecl lvr009_set_hp_device(int enabled) {
	g_hpDeviceEnabled.store(enabled);
}

__declspec(dllexport) void __cdecl lvr009_set_htc_vsync(int enabled) {
	g_htcVsyncEnabled.store(enabled);
}

__declspec(dllexport) void __cdecl lvr009_set_luminance_callback(LumFn cb) {
	g_lumFn = cb;
	if (g_logFn) log_msg(1, "lvr009c luminance callback registered");
}

__declspec(dllexport) void* __cdecl lvr009_create(
	const float* lutL,
	const float* lutR,
	uint32_t lutSize,
	int lensEnabled,
	uint32_t modeW,
	uint32_t modeH,
	LogFn logFn)
{
	g_logFn = logFn;
	log_msg(1, "lvr009c luminance callback present=%d", g_lumFn ? 1 : 0);
	State& st = g_state();
	{
		std::lock_guard<std::mutex> lk(st.mutex);
		st.lensEnabled = (lensEnabled != 0);
	}
	log_msg(1, "lvr009c build-tag htc-vsync-1");
	log_msg(1, "lvr009c lvr009_create called this=%p (static singleton) tid=%lu lens=%d",
		(void*)&g_component(), GetCurrentThreadId(), lensEnabled);

	if (lutL && lutR && lutSize > 1) {
		init_d3d_only(modeW, modeH, lutL, lutR, lutSize);
	}
	return static_cast<vr::IVRDriverDirectModeComponent*>(&g_component());
}

} // extern "C"

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
	if (reason == DLL_PROCESS_ATTACH) {
		DisableThreadLibraryCalls(hModule);
	}
	return TRUE;
}
