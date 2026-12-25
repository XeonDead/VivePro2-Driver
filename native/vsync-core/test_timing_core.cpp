#include "timing_core.hpp"
#include "panel_backend.hpp"

#include <cstdio>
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
	PresentOutcome wait_last_present() override { PresentOutcome p; p.fenceOk = true; return p; }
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

	std::printf(failures == 0 ? "ALL_CORE_TESTS_PASSED\n" : "CORE_TESTS_FAILED count=%d\n", failures);
	return failures == 0 ? 0 : 1;
}
