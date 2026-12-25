// [greffe2] std::atomic::wait / notify de ce module par WaitOnAddress de Windows, comme la version Windows de KytyPS5-DSW.
// La bibliotheque du compilateur les fait avec un verrou et une condition : 20 % du fil de rendu en attentes et reveils (partie7).
// Ces quatre fonctions remplacent, dans ce module seulement, celles de libstdc++-6.dll (contrat : bits/atomic_wait.h de GCC 16.2).
#include <atomic>
#include <chrono>
#include <semaphore>
#include <cstdint>
#include <cstring>
#include <windows.h>
#include <immintrin.h>
static_assert(_GLIBCXX_RELEASE == 16, "contrat a relire pour une autre version de libstdc++");

namespace std _GLIBCXX_VISIBILITY(default) {
_GLIBCXX_BEGIN_NAMESPACE_VERSION
namespace __detail {
namespace {
// Types sans attente directe (taille inconnue) : un compteur partage par adresse.
struct alignas(64) Relais { std::uint64_t compte = 0; };
Relais g_relais[64];
std::uint64_t* RelaisDe(const void* p) { return &g_relais[(reinterpret_cast<std::uintptr_t>(p) >> 4u) * 0x9e3779b97f4a7c15ull >> 58u].compte; }
std::uint64_t Lit(const void* p, unsigned taille, int ordre) {
	switch (taille) {
		case 1: return __atomic_load_n(static_cast<const std::uint8_t*>(p), ordre);
		case 2: return __atomic_load_n(static_cast<const std::uint16_t*>(p), ordre);
		case 4: return __atomic_load_n(static_cast<const std::uint32_t*>(p), ordre);
		default: return __atomic_load_n(static_cast<const std::uint64_t*>(p), ordre);
	}
}
__wait_result_type Attend(__wait_args_base& a, DWORD ms, bool* expire) {
	const unsigned taille = a._M_obj_size;
	const auto lire = [&] { return Lit(a._M_obj, taille, a._M_order == __ATOMIC_RELAXED ? __ATOMIC_RELAXED : __ATOMIC_ACQUIRE); };
	auto v = lire();
	if (a & __wait_flags::__do_spin) {
		for (int i = 0; i < 16 && v == a._M_old; ++i) { if (i < 12) _mm_pause(); else ::SwitchToThread(); v = lire(); }
		if (v != a._M_old) return {v, true, false, 0};
		if (a & __wait_flags::__spin_only) return {v, true, true, 0};
	}
	while (v == a._M_old) {
		const auto vieux = a._M_old;   // les octets bas : Windows est petit-boutiste
		if (!::WaitOnAddress(const_cast<void*>(a._M_obj), const_cast<std::uint64_t*>(&vieux), taille, ms) && ::GetLastError() == ERROR_TIMEOUT) { if (expire != nullptr) *expire = true; v = lire(); break; }
		v = lire();
		if (v == a._M_old) return {v, true, false, 0};   // reveil sans changement : l'appelant relit son predicat
	}
	return {v, true, false, 0};
}
}

bool __wait_args::_M_setup_proxy_wait(const void* addr) {
	if (addr != nullptr && _M_obj_size != 0) return false;   // 1, 2, 4 ou 8 octets : attente directe
	if (addr != nullptr) { _M_obj = RelaisDe(addr); _M_obj_size = sizeof(std::uint64_t); }
	_M_old = __atomic_load_n(static_cast<const std::uint64_t*>(_M_obj), __ATOMIC_SEQ_CST);
	return true;
}
__wait_result_type __wait_impl(const void*, __wait_args_base& a) { return Attend(a, INFINITE, nullptr); }
void __notify_impl(const void* addr, bool all, const __wait_args_base& a) {
	if (a._M_obj_size == 0) { auto* r = RelaisDe(addr); __atomic_fetch_add(r, 1, __ATOMIC_SEQ_CST); ::WakeByAddressAll(r); return; }
	std::atomic_thread_fence(std::memory_order_seq_cst);
	if (all) ::WakeByAddressAll(const_cast<void*>(addr)); else ::WakeByAddressSingle(const_cast<void*>(addr));
}
__wait_result_type __wait_until_impl(const void*, __wait_args_base& a, const __wait_clock_t::duration& fin) {
	const auto reste = fin - __wait_clock_t::now().time_since_epoch();
	if (reste <= __wait_clock_t::duration::zero()) { const auto v = Lit(a._M_obj, a._M_obj_size, __ATOMIC_ACQUIRE); return {v, true, v == a._M_old, 0}; }
	bool expire = false;
	const auto ms = std::chrono::ceil<std::chrono::milliseconds>(reste).count();
	auto r = Attend(a, ms > 0x7ffffffe ? 0x7ffffffeu : static_cast<DWORD>(ms), &expire);
	r._M_timeout = expire && r._M_val == a._M_old && __wait_clock_t::now().time_since_epoch() >= fin;
	return r;
}
}   // namespace __detail
_GLIBCXX_END_NAMESPACE_VERSION
}
