#pragma once
// Platform-independent timing grid, host vsync offset, and OpenVR timing ledger.
// Pure C++17: no Windows, ALVR, NVAPI, D3D, or OpenVR headers.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace vp2core {

struct TimingConfig {
	double periodSec = 1.0 / 120.0;
	double vsyncToPhotonsSec = 0.0004;
	double photonsToVblankSec = 0.007924;
	int64_t qpcFreq = 10000000;
};

struct VsyncTick {
	uint64_t seq = 0;
	int64_t vsyncQpc = 0;
	int64_t photonQpc = 0;
	double periodSec = 0.0;
};

class TimingRouter {
public:
	explicit TimingRouter(const TimingConfig& cfg) : cfg_(cfg) {
		periodTicks_ = static_cast<int64_t>(std::llround(cfg_.periodSec * static_cast<double>(cfg_.qpcFreq)));
		if (periodTicks_ < 1) periodTicks_ = 1;
		photonOffsetTicks_ = static_cast<int64_t>(std::llround(cfg_.vsyncToPhotonsSec * static_cast<double>(cfg_.qpcFreq)));
	}

	VsyncTick on_vsync_tick(int64_t observedVsQpc) {
		if (!initialized_) {
			originGridVsQpc_ = observedVsQpc;
			lastGridVsQpc_ = observedVsQpc;
			initialized_ = true;
		} else {
			// Snap to nearest slot on the fixed hardware period grid: never lags whole
			// vsync periods behind after a multi-period stall.
			const double relPeriods = static_cast<double>(observedVsQpc - originGridVsQpc_)
				/ static_cast<double>(periodTicks_);
			const int64_t k = static_cast<int64_t>(std::llround(relPeriods));
			const int64_t snapped = originGridVsQpc_ + k * periodTicks_;
			// Bound forward progress to at least one period per call and avoid moving backward.
			int64_t next = snapped;
			if (next <= lastGridVsQpc_) next = lastGridVsQpc_ + periodTicks_;
			lastGridVsQpc_ = next;
		}
		VsyncTick t;
		t.seq = ++seq_;
		t.vsyncQpc = lastGridVsQpc_;
		t.photonQpc = lastGridVsQpc_ + photonOffsetTicks_;
		t.periodSec = cfg_.periodSec;
		return t;
	}

	double host_vsync_offset_seconds(const VsyncTick& t, int64_t nowQpc) const {
		return static_cast<double>(t.vsyncQpc - nowQpc) / static_cast<double>(cfg_.qpcFreq);
	}

	// Mode-1 ALVR Present submitted right after vsync k latches at vsync k+1.
	int64_t latch_photon_qpc(const VsyncTick& t) const {
		return t.vsyncQpc + periodTicks_ + photonOffsetTicks_;
	}

	static double pose_pred_seconds(int64_t photonQpc, int64_t poseQueryNowQpc, int64_t qpcFreq) {
		return static_cast<double>(photonQpc - poseQueryNowQpc) / static_cast<double>(qpcFreq);
	}

	const TimingConfig& config() const { return cfg_; }
	int64_t period_ticks() const { return periodTicks_; }

private:
	TimingConfig cfg_;
	int64_t periodTicks_ = 0;
	int64_t photonOffsetTicks_ = 0;
	bool initialized_ = false;
	uint64_t seq_ = 0;
	int64_t originGridVsQpc_ = 0;
	int64_t lastGridVsQpc_ = 0;
};

struct FrameTimingSample {
	uint32_t framePresents = 0;
	uint32_t misPresented = 0;
	uint32_t droppedAdditionalScans = 0;
};

// Caller serializes calls (e.g. under PresentWorker mutex).
// OpenVR DriverDirectMode_FrameTiming contract:
// - m_nNumMisPresented: presented on a vsync other than originally predicted.
// - m_nNumDroppedFrames: additional times previous frame was scanned out (repeat scanout).
class TimingLedger {
public:
	void record_present(bool landedOnPlannedVsync) {
		++presents_;
		if (!landedOnPlannedVsync) ++misPresented_;
	}

	void record_repeat_scanout() {
		++repeatedScanouts_;
	}

	FrameTimingSample consume() {
		FrameTimingSample s;
		s.framePresents = clamp_u32(presents_);
		s.misPresented = clamp_u32(misPresented_);
		s.droppedAdditionalScans = clamp_u32(repeatedScanouts_);
		presents_ = 0;
		misPresented_ = 0;
		repeatedScanouts_ = 0;
		return s;
	}

private:
	static uint32_t clamp_u32(uint64_t v) {
		return v > 0xffffffffull ? 0xffffffffu : static_cast<uint32_t>(v);
	}
	uint64_t presents_ = 0;
	uint64_t misPresented_ = 0;
	uint64_t repeatedScanouts_ = 0;
};

} // namespace vp2core
