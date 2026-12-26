#pragma once

#include <atomic>
#include <cstdint>
#include <cwchar>

namespace vp2_prio_hint {

constexpr uint32_t kMagic = 0x50564748u;
constexpr wchar_t kMappingName[] = L"Global\\VP2GamePrioHintV1";
constexpr int kImageNameMax = 64;
constexpr uint64_t kStaleMs = 5000;

// Cross-process seqlock block. Only prio-helper creates the section (with an explicit DACL
// granting LocalSystem/Administrators full control and Built-in Users read/write).
struct SharedBlock {
	volatile uint64_t seq;
	uint32_t magic;
	uint32_t pid;
	uint64_t tickMs;
	wchar_t imageName[kImageNameMax];
};

inline void write_block(SharedBlock* b, uint32_t pid, uint64_t tickMs, const wchar_t* imageName) {
	const uint64_t s0 = b->seq;
	b->seq = s0 + 1;
	std::atomic_thread_fence(std::memory_order_release);
	b->magic = kMagic;
	b->pid = pid;
	b->tickMs = tickMs;
	const size_t n = imageName ? wcsnlen_s(imageName, kImageNameMax) : 0;
	for (int i = 0; i < kImageNameMax; ++i) {
		b->imageName[i] = (static_cast<size_t>(i) < n) ? imageName[i] : L'\0';
	}
	std::atomic_thread_fence(std::memory_order_release);
	b->seq = s0 + 2;
}

inline bool read_consistent(const volatile SharedBlock* b, SharedBlock* out) {
	if (!b || !out) return false;
	for (int attempt = 0; attempt < 8; ++attempt) {
		const uint64_t s0 = b->seq;
		if (s0 & 1) continue;
		std::atomic_thread_fence(std::memory_order_acquire);
		SharedBlock tmp{};
		tmp.magic = b->magic;
		tmp.pid = b->pid;
		tmp.tickMs = b->tickMs;
		for (int i = 0; i < kImageNameMax; ++i) tmp.imageName[i] = b->imageName[i];
		std::atomic_thread_fence(std::memory_order_acquire);
		if (b->seq == s0) {
			tmp.seq = s0;
			*out = tmp;
			return true;
		}
	}
	return false;
}

} // namespace vp2_prio_hint
