#pragma once
// Platform abstraction contract for vsync semaphore + present + hardware timestamps.
// Pure C++17: concrete ALVR (AMD) or NVAPI (NVIDIA) implementations live in platform layers.

#include <cstdint>

namespace vp2core {

struct PresentOutcome {
	int presentRet = 0;
	double presentCallMs = 0.0;
	double presentFenceWaitMs = 0.0;
	bool fenceOk = true;
};

class IPanelBackend {
public:
	virtual ~IPanelBackend() = default;
	// Native OS waitable handle signaled on each panel hardware vsync.
	virtual void* vsync_wait_handle() const = 0;
	// Best-effort last hardware vblank QPC tick timestamp from GPU/driver stats.
	// Returns false when unavailable so router can use vsync event wake QPC.
	virtual bool last_hardware_vsync_qpc(int64_t& outQpcTicks) = 0;
	// Issue vsync present using the fence belonging to surfaceIndex without blocking on it.
	// Pair with wait_surface_ready(surfaceIndex) before reusing that surface (ring of 4), so
	// presents can overlap and one slow present does not gate the next tick.
	virtual PresentOutcome present_surface(uint32_t surfaceIndex) = 0;
	// Wait for completion of the previous present fence for surfaceIndex, if any.
	virtual PresentOutcome wait_surface_ready(uint32_t surfaceIndex) = 0;
};

} // namespace vp2core
