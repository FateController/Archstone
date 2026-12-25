#ifndef EMULATOR_SRC_LOCAL_TABLE_FURTHER_H_
#define EMULATOR_SRC_LOCAL_TABLE_FURTHER_H_
// KYTY_TABLE_NEEDED_ONLY (PipelineCache::TableNeededOnly): the further table forms a dispatch pair waits for, each with its
// own state (RenderExecutor::TableDispatchForm, table-xpr.inc; the GPU thread's).
//
// Why. A pair's image sets may need other forms of its program than its own (RenderExecutor::TableInterchangeable: an image
// of another dimension), and each was translated and its pipeline compiled at the first dispatch that met it. But a game
// binds a stand-in while a texture loads: coming into one hall of Demon's Souls, about 110 particle programs that sample a
// volume find a 4x4 2D texture there for as long as the hall's volume takes to load (3 to 7 frames, 56 to 109 ms on a fast
// disk), and never again. Their 110 translations, the hall's slowest, went ahead of all the hall needed.
//
// The rule. A form that binds a flat texture where the code declares a volume and the pair's own form has one (or the
// reverse) is asked for once it has been met for SettleUs; every other one at once. Until then, and while a form is made,
// the dispatches that need it take the normal path, which draws the same. In ms, as a load lasts: the same on a fast PC and
// a slow one. The game also binds a flat texture there for good, so a form is made late, not never: holding those
// dispatches costs a first visit about 2 ms a frame, so a second of it costs what making them would.
//
// The time. Each frame a form is met in adds the time since the last such frame, at most FrameUs (a freeze is one frame),
// so a form settles in ten frames at the soonest. After more than NearUs without it, an eighth of the gap is taken off: a
// stand-in of 0.1 s is forgotten in a second, and a form in use for more than a ninth of the time still settles, met in the
// same frames as the pair's own or in turn with it.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <vector>

namespace TableFurther {

inline constexpr uint64_t SettleUs = 1'000'000;
inline constexpr uint64_t FrameUs = 100'000; // the most one frame adds
inline constexpr uint64_t NearUs  = 250'000; // a longer gap is time without the form

struct Form {
	uint64_t                form = 0; // its specialization's hash (PipelineCache::TableMiss; a pipeline's wait: its words')
	std::array<uint64_t, 4> words {}; // the image words that needed it last, by hash: held on by them without a lookup
	uint32_t                next_words = 0;
	uint32_t                frame      = 0; // the frame it was met in last, and when
	uint64_t                at_us      = 0;
	uint64_t                met_us     = 0; // how long it has been met
	bool                    flat       = false; // must settle
	// Asked for: what makes it, its translation or its pipeline, is done once this is set.
	std::shared_ptr<const std::atomic<bool>> wait;
};
using Forms = std::vector<Form>;

inline uint64_t NowUs() {
	return static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// The form met at `now_us` in `frame`, once a frame.
inline void Meet(Form& form, uint32_t frame, uint64_t now_us) {
	const uint64_t gap = form.at_us == 0 ? 0 : now_us - form.at_us;
	if (gap <= NearUs || frame == form.frame + 1) form.met_us += std::min(gap, FrameUs);
	else form.met_us -= std::min(form.met_us, gap / 8);
	form.frame = frame;
	form.at_us = now_us;
}

// Whether the form is not to be asked for yet: it settles, or it is being made. (One made, or settled: asked for.)
inline bool Holds(const Form& form) {
	if (form.wait != nullptr) return !form.wait->load(std::memory_order_acquire);
	return form.flat && form.met_us < SettleUs;
}

// The form that `words` needed last.
inline Form* Find(Forms& forms, uint64_t words) {
	for (auto& form: forms)
		for (const auto held: form.words)
			if (held == words) return &form;
	return nullptr;
}

// The form `id`, needed by `words`: the one known, else a new one. (A new one first lets those go that would start anew at
// their next meeting: nothing makes them, or it is done, and their time has run out.)
inline Form& Take(Forms& forms, uint64_t id, uint64_t words, bool flat, uint64_t now_us) {
	for (auto& form: forms)
		if (form.form == id) {
			if (std::ranges::find(form.words, words) == form.words.end()) form.words[form.next_words++ % form.words.size()] = words;
			return form;
		}
	for (size_t i = forms.size(); i-- > 0;) {
		const auto& old = forms[i];
		if (old.wait != nullptr && !old.wait->load(std::memory_order_acquire)) continue;
		if (now_us - old.at_us > NearUs + 8 * old.met_us) forms.erase(forms.begin() + static_cast<std::ptrdiff_t>(i));
	}
	auto& form      = forms.emplace_back();
	form.form       = id;
	form.words[0]   = words;
	form.next_words = 1;
	form.flat       = flat;
	return form;
}

// The form that `words` needed is in memory (or refused): its state goes.
inline void Drop(Forms& forms, uint64_t words) {
	for (size_t i = forms.size(); i-- > 0;)
		if (std::ranges::find(forms[i].words, words) != forms[i].words.end()) forms.erase(forms.begin() + static_cast<std::ptrdiff_t>(i));
}

} // namespace TableFurther

#endif // EMULATOR_SRC_LOCAL_TABLE_FURTHER_H_
