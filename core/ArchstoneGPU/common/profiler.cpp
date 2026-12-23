#include "common/profiler.h"

#include "common/ThreadTag.hpp"
#include "common/emulatorConfig.h"

#include <common/TracyProtocol.hpp>
#include <common/TracyVersion.hpp>
#include <cstdio>
#include <tracy/Tracy.hpp>
#include <cstring>
#if defined(ARCHPC_ARCH)
#include <cstring>
#include <pthread.h>
#endif

namespace Profiler {

void SetThreadName(const char* name) {
	// [thread-name] Le nom part dans la description du fil (SetThreadDescription) et dans une ligne
	// `[fil] <nom> tid=<n>` : c'est exactement ce que fait deja Arch::NameCurrentThread (ThreadTag.hpp),
	// utilise par une douzaine de fils du moteur. On s'appuie dessus au lieu d'en ecrire un second.
	if (name != nullptr) {
		const char* tail = std::strncmp(name, "Thread_", 7) == 0 ? name + 7 : name;
		Arch::NameCurrentThread(tail);
	}
#if defined(ARCHPC_ARCH)
	if (name != nullptr) {
		const char* tail = std::strncmp(name, "Thread_", 7) == 0 ? name + 7 : name;
		char host_name[16] = "arch";
		std::strncat(host_name, tail, sizeof(host_name) - 1 - std::strlen(host_name));
		pthread_setname_np(pthread_self(), host_name);
	}
#endif
	if (tracy::ProfilerAvailable() && name != nullptr) {
		tracy::SetThreadName(name);
	}
}

void Initialize() {
	if (Config::ProfilerEnabled() && !tracy::ProfilerAvailable()) {
		tracy::StartupProfiler();
		TracySetProgramName("ArchGPU");
		::printf("Tracy profiler enabled: client %d.%d.%d, protocol %u, "
		         "broadcast %u, connect to 127.0.0.1:8086\n",
		         tracy::Version::Major, tracy::Version::Minor, tracy::Version::Patch,
		         tracy::ProtocolVersion, tracy::BroadcastVersion);
	}
}

void Shutdown() {
	if (tracy::ProfilerAvailable()) {
		tracy::ShutdownProfiler();
	}
}

}
