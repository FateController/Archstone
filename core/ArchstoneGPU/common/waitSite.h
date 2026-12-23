#ifndef ARCH_COMMON_WAIT_SITE_H_
#define ARCH_COMMON_WAIT_SITE_H_

#include <cstdint>

// [wait-site] levier 44 : compteur par site d attente GPU (0 = inerte).
// Aps5WaitSiteBegin rend 0 quand le levier est a 0 : les deux appels sont alors sans effet
// mesurable (un test de booleen memorise par site, aucune lecture d horloge).

extern "C" uint64_t Aps5WaitSiteBegin(int site);
extern "C" void     Aps5WaitSiteEnd(int site, uint64_t t0);

namespace Common {

class WaitSiteScope {
public:
	explicit WaitSiteScope(int site) noexcept: m_site(site), m_t0(Aps5WaitSiteBegin(site)) {}
	~WaitSiteScope() { Aps5WaitSiteEnd(m_site, m_t0); }

	WaitSiteScope(const WaitSiteScope&)            = delete;
	WaitSiteScope& operator=(const WaitSiteScope&) = delete;
	WaitSiteScope(WaitSiteScope&&)                 = delete;
	WaitSiteScope& operator=(WaitSiteScope&&)      = delete;

private:
	int      m_site;
	uint64_t m_t0;
};

} // namespace Common

#endif
