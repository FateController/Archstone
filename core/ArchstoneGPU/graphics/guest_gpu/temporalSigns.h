#pragma once
namespace Libs::Graphics::Pssr {
// One state per upscaler instance. Apply to a fresh copy, never to the guest packet.
struct TemporalSigns {
    unsigned jitter{}, motion{};
    template<class RequestLike>
    bool apply(RequestLike& sample, unsigned j, unsigned m) {
        const bool changed = jitter != j || motion != m;
        jitter = j;
        motion = m;
        for (unsigned i = 0; i < 2; ++i) {
            if (j & (1u << i)) sample.jitter[i] = -sample.jitter[i];
            if (m & (1u << i)) sample.motion_scale[i] = -sample.motion_scale[i];
        }
        return changed;
    }
};
}
