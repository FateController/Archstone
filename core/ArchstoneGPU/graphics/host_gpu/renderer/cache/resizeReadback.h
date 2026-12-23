#pragma once
#include <cstdint>

namespace Libs::Graphics::ResizeReadback {
// Only a new layout at the same base address is a resize. Overlapping views
// of an atlas are not a reason to interrupt the command stream.
template<class Copies>
uint64_t LastConflict(const Copies& copies, uint64_t address, uint32_t width, uint32_t height) {
	uint64_t last = 0;
	for (const auto& copy : copies) {
		if (copy.range.address == address && (copy.width != width || copy.height != height) &&
		    copy.tick > last) {
			last = copy.tick;
		}
	}
	return last;
}

template<class Scheduler>
void Drain(Scheduler& scheduler, uint64_t tick) {
	if (!tick) return;
	// Caller is recording on the renderer thread, outside both cache locks.
	const bool submit = tick == scheduler.CurrentTick();
	const bool resume_compute = submit && scheduler.AcbOpen();
	if (submit) {
		scheduler.EndRendering();
		scheduler.Flush();
	}
	scheduler.WaitPriorityOperations(tick);
	// BeginCommand starts on graphics. Restore the queue only after the old
	// submission and its CPU copy have finished. Its dependencies are retired.
	if (resume_compute) scheduler.AcbSelect(true);
}
}
