#pragma once

namespace Libs::Graphics {
// One producer per stream. Keep the state only within a single command buffer.
template<class Handle>
class ComputeBinding {
	Handle current{};
public:
	void Invalidate() noexcept { current = Handle{}; }
	bool NeedsBind(Handle pipeline) noexcept {
		if (pipeline && current == pipeline) return false;
		current = pipeline;
		return true;
	}
};
}
