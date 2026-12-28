// Tests for pure timing/scanout helpers; includes Monado-derived BSL-1.0 helpers
// (atw_scanout.hpp, lens_lut.hpp — copyright notices in headers, LICENSES/BSL-1.0.txt).
#include "timing_core.hpp"
#include "panel_backend.hpp"
#include "atw_scanout.hpp"
#include "lens_lut.hpp"

#include <cstdio>
#include <cmath>
#include <random>
#include <vector>

using namespace vp2core;

namespace {
int failures = 0;

void check(bool cond, const char* msg) {
	if (!cond) {
		++failures;
		std::printf("FAIL: %s\n", msg);
	}
}

struct MockBackend : IPanelBackend {
	void* vsync_wait_handle() const override { return reinterpret_cast<void*>(0x1234); }
	bool last_hardware_vsync_qpc(int64_t& out) override { out = 999; return true; }
	PresentOutcome present_surface(uint32_t) override { PresentOutcome p; p.presentRet = 0; return p; }
	PresentOutcome wait_surface_ready(uint32_t) override { PresentOutcome p; p.fenceOk = true; return p; }
};
}

int main() {
	MockBackend mock;
	check(mock.vsync_wait_handle() != nullptr, "mock backend interface usable");

	TimingConfig cfg;
	cfg.periodSec = 8.3317 / 1000.0;
	cfg.vsyncToPhotonsSec = 0.0004;
	cfg.qpcFreq = 10000000;
	TimingRouter r(cfg);
	const int64_t periodTicks = r.period_ticks();
	check(periodTicks > 0, "period ticks positive");

	// Simulate hardware arrivals with +-1.5 ms jitter around an exact period grid.
	std::mt19937 rng(42);
	std::uniform_real_distribution<double> jitMs(-1.5, 1.5);
	int64_t base = 50000000;
	int64_t prevVs = 0;
	double maxAbsHostOffsetMs = 0.0;
	for (int i = 0; i < 2000; ++i) {
		const double jitterSec = jitMs(rng) / 1000.0;
		const int64_t arrival = static_cast<int64_t>(std::llround((base + i * cfg.periodSec + jitterSec) * cfg.qpcFreq));
		VsyncTick t = r.on_vsync_tick(arrival);
		if (i > 0) {
			const double ratio = static_cast<double>(t.vsyncQpc - prevVs) / static_cast<double>(periodTicks);
			check(ratio > 0.93 && ratio < 1.07, "canonical vsync grid stays within 7% of period despite jitter");
		}
		prevVs = t.vsyncQpc;
		check(t.photonQpc - t.vsyncQpc == r.config().qpcFreq * 4 / 10000, "photon QPC offset uses vsyncToPhotons config");
		// Router anchor at tick time -> host offset should be tiny negative (vsync slightly before now).
		const int64_t callNow = t.vsyncQpc + 500; // 50 us callback latency after tick
		const double offSec = r.host_vsync_offset_seconds(t, callNow);
		const double offMs = offSec * 1000.0;
		if (offMs < -maxAbsHostOffsetMs) maxAbsHostOffsetMs = -offMs;
		check(offSec < 0.0 && offMs > -0.2, "host vsync offset negative and small for sub-ms latency");
	}

	const double predSec = TimingRouter::pose_pred_seconds(1000000 + 83317, 1000000, cfg.qpcFreq);
	check(predSec > 0.0083 && predSec < 0.00834, "pose_pred_seconds computes exact seconds to target photon QPC");
	const VsyncTick lt = r.on_vsync_tick(1000000 + 5 * r.period_ticks());
	const int64_t latchPh = r.latch_photon_qpc(lt);
	check(latchPh == lt.vsyncQpc + r.period_ticks() + (int64_t)(cfg.vsyncToPhotonsSec * cfg.qpcFreq + 0.5),
		"latch_photon_qpc targets next vsync plus photon offset");
	// Stall test: 3 missed vsync periods must snap back to hardware grid without lingering lag.
	TimingRouter rs(cfg);
	const int64_t baseS = 1000000;
	rs.on_vsync_tick(baseS);
	rs.on_vsync_tick(baseS + 8 * rs.period_ticks());
	const int64_t afterStallObs = baseS + 11 * rs.period_ticks() + 1200;
	const VsyncTick st = rs.on_vsync_tick(afterStallObs);
	check(st.vsyncQpc >= baseS + 11 * rs.period_ticks() && st.vsyncQpc <= afterStallObs,
		"after 3-period stall grid lands on current hardware vsync slot, not 1 period behind");

	// Ledger: OpenVR contract maps repeats of previous frame to droppedAdditionalScans.
	TimingLedger ledger;
	ledger.record_present(true);
	ledger.record_present(true);
	ledger.record_present(false); // off-predicted vsync -> misPresented
	ledger.record_repeat_scanout();
	ledger.record_repeat_scanout(); // repeats -> droppedAdditionalScans
	FrameTimingSample s = ledger.consume();
	check(s.framePresents == 3 && s.misPresented == 1 && s.droppedAdditionalScans == 2, "ledger maps present/mis/repeat counters correctly");
	FrameTimingSample s2 = ledger.consume();
	check(s2.framePresents == 0 && s2.misPresented == 0 && s2.droppedAdditionalScans == 0, "ledger consume resets accumulators");

	// Scanout ATW span validation and homogeneous blend identity vs Monado formula.
	check(effective_scanout_span_seconds(0.0) == 0.0, "scanout span 0 ms disabled");
	check(effective_scanout_span_seconds(-5.0) == 0.0, "scanout span negative disabled");
	check(effective_scanout_span_seconds(NAN) == 0.0, "scanout span NaN disabled");
	check(std::fabs(effective_scanout_span_seconds(7.924) - 0.007924) < 1e-12, "scanout span 7.924 ms to seconds");
	check(std::fabs(effective_scanout_span_seconds(50.0) - 0.02) < 1e-12, "scanout span capped at 20 ms");

	float b20[20], e20[20];
	for (int k = 0; k < 20; ++k) {
		b20[k] = 0.1f * static_cast<float>(k + 1) + ((k % 4 == 0) ? 1.0f : 0.0f);
		e20[k] = b20[k] + 0.03f * static_cast<float>((k * 7) % 5 - 2);
	}
	b20[16] = 0.42f; b20[17] = 1.0f; b20[18] = 0.0f; b20[19] = 0.0f;
	float off32[32], on32[32];
	pack_atw_scanout_cb(b20, nullptr, off32);
	bool offOk = true, deltaZero = true;
	for (int k = 0; k < 20; ++k) if (off32[k] != b20[k]) offOk = false;
	for (int k = 20; k < 32; ++k) if (off32[k] != 0.0f) deltaZero = false;
	check(offOk && deltaZero, "scanout off pack keeps begin matrix and zero delta (pixel-identical legacy ATW)");

	pack_atw_scanout_cb(b20, e20, on32);
	bool metaPreserved = (on32[16] == b20[16] && on32[17] == b20[17]);
	check(metaPreserved, "scanout on pack preserves gM4 zNdc and enable flag");

	auto dotM = [](const float* m, int rowBase, const float* v) -> float {
		return m[rowBase] * v[0] + m[rowBase + 1] * v[1] + m[rowBase + 2] * v[2] + m[rowBase + 3] * v[3];
	};
	const int bRows[3] = {0, 4, 12};
	const int dSlots[3] = {20, 24, 28};
	const float sVals[5] = {0.0f, 0.25f, 0.5f, 0.75f, 1.0f};
	const float vTest[4] = {0.37f, -0.61f, b20[16], 1.0f};
	float maxBlendErr = 0.0f;
	for (int sIdx = 0; sIdx < 5; ++sIdx) {
		const float sFrac = sVals[sIdx];
		for (int rowIdx = 0; rowIdx < 3; ++rowIdx) {
			const float shaderQ = dotM(on32, bRows[rowIdx], vTest) + sFrac * dotM(on32, dSlots[rowIdx], vTest);
			const float monadoQ = (1.0f - sFrac) * dotM(b20, bRows[rowIdx], vTest) + sFrac * dotM(e20, bRows[rowIdx], vTest);
			const float err = std::fabs(shaderQ - monadoQ);
			if (err > maxBlendErr) maxBlendErr = err;
		}
	}
	check(maxBlendErr < 1e-5f, "scanout shader q formula matches Monado (1-s)*begin + s*end homogeneous blend");

	// LUT texel-center stretch/offset (Monado position_to_uv formula vs LUT u=i/(N-1) grid).
	check(std::fabs(vp2core::lut_logical_uv_to_texture_uv(0.0f, 128.0f) - (0.5f / 128.0f)) < 1e-7f, "lut u=0 maps to texel 0 center");
	check(std::fabs(vp2core::lut_logical_uv_to_texture_uv(1.0f, 128.0f) - (127.5f / 128.0f)) < 1e-6f, "lut u=1 maps to last texel center");
	check(std::fabs(vp2core::lut_logical_uv_to_texture_uv(0.5f, 128.0f) - 0.5f) < 1e-7f, "lut u=0.5 maps to center");

	// Bilinear sampling of a linear identity LUT generated at x = gx/(N-1) recovers exact u with
	// Monado stretch/offset, whereas unshifted uv sampling has measurable half-texel grid bias.
	const int N = 128;
	float grid[128];
	for (int i = 0; i < N; ++i) grid[i] = static_cast<float>(i) / static_cast<float>(N - 1);
	auto bilinear = [&](float uTex, float vTex) {
		auto one = [&](float t) {
			const float pos = t * static_cast<float>(N) - 0.5f;
			int i0 = static_cast<int>(std::floor(pos));
			const float f = pos - std::floor(pos);
			const int a = i0 < 0 ? 0 : (i0 >= N ? N - 1 : i0);
			const int b = (i0 + 1) < 0 ? 0 : ((i0 + 1) >= N ? N - 1 : (i0 + 1));
			return grid[a] * (1.0f - f) + grid[b] * f;
		};
		(void)vTex;
		return one(uTex);
	};
	float maxNewErr = 0.0f, maxOldErr = 0.0f;
	for (int k = 0; k <= 200; ++k) {
		const float u = static_cast<float>(k) / 200.0f;
		const float uNew = bilinear(vp2core::lut_logical_uv_to_texture_uv(u, static_cast<float>(N)), u);
		const float uOld = bilinear(u, u);
		const float en = std::fabs(uNew - u), eo = std::fabs(uOld - u);
		if (en > maxNewErr) maxNewErr = en;
		if (eo > maxOldErr) maxOldErr = eo;
	}
	std::printf("lut identity max err: unshifted=%.7f stretch-offset=%.7f\n", maxOldErr, maxNewErr);
	check(maxNewErr < 1e-6f, "stretch/offset identity LUT exact");
	check(maxOldErr > 1e-3f, "unshifted LUT bias demonstrably present");
	std::printf(failures == 0 ? "ALL_CORE_TESTS_PASSED\n" : "CORE_TESTS_FAILED count=%d\n", failures);
	return failures == 0 ? 0 : 1;
}
