// [greffe2] Claude 23/12 : ce que le moteur KytyPS5-DSW demande et que notre port n'utilise pas, ou fait deja ailleurs.
// Reponses neutres et honnetes : « rien d'ouvert », « rien a faire », « refuse ». Aucune ne pretend avoir reussi.
#include "common/archive.h"
#include "common/logging/log.h"
#include "kernel/pthread.h"
#include "libs/controller.h"
#include "libs/dialog.h"
#include "libs/ime.h"
#include "libs/imeDialog.h"
#include "loader/demonsSoulsHdOutput.h"
#include "loader/demonsSoulsRenderSize.h"
#include "loader/demonsSoulsWarp.h"
#include "loader/runtimeLinker.h"
#include "loader/systemContent.h"
#include "local/fsr4-linux.h"

#include <atomic>
#include <cstdio>

// --- archives .zar : notre jeu est un dossier, jamais une archive
namespace Common {
struct ArchiveFile::Private {};
ArchiveFile::ArchiveFile(std::unique_ptr<Private> p): m_p(std::move(p)) {}
ArchiveFile::~ArchiveFile() = default;
uint64_t ArchiveFile::Size() const { return 0; }
uint64_t ArchiveFile::Tell() const { return 0; }
bool     ArchiveFile::Seek(uint64_t) { return false; }
void     ArchiveFile::Read(void*, uint32_t, uint32_t* lus) { if (lus != nullptr) *lus = 0; }
uint32_t ArchiveFile::ReadAt(uint64_t, void*, uint32_t) const { return 0; }
std::filesystem::path MakeArchivePath(const std::filesystem::path& archive, const std::filesystem::path&) { return archive; }
bool IsSupportedArchive(const std::filesystem::path&) { return false; }
bool IsArchivePath(const std::filesystem::path&) { return false; }
std::optional<File::Info>    GetArchiveInfo(const std::filesystem::path&) { return std::nullopt; }
std::vector<File::DirEntry>  GetArchiveDirEntries(const std::filesystem::path&) { return {}; }
std::filesystem::path        GetArchiveHostPath(const std::filesystem::path& chemin) { return chemin; }
std::unique_ptr<ArchiveFile> OpenArchiveFile(const std::filesystem::path&) { return nullptr; }
}   // namespace Common

// --- manettes : libScePad du port les lit ; le moteur n'en fournit aucune
namespace Libs::Controller {
void EmergencyShutdown() {}
void Connect(int) {}
void Disconnect(int) {}
void SetButton(int, uint32_t, bool, uint32_t) {}
void SetAxis(int, Axis, int) {}
void SetRightStick(int, int, int) {}
void SetTouchPad(int, int, bool, float, float) {}
void ResetInputState() {}
void SetScriptedInput(int, int, int, int, uint32_t, double) {}
}   // namespace Libs::Controller

// --- dialogues systeme : ceux du port (libSceVideoOut) ; ici, jamais rien d'ouvert
namespace Libs::Dialog::SaveDataDialog {
bool        GetHostSnapshot(HostSnapshot*) { return false; }
VisualState GetVisualState() noexcept { return {}; }
void        SetVisibilityCallback(void (*)()) {}
bool        HostSelect(uint64_t, size_t) { return false; }
bool        HostCancel(uint64_t) { return false; }
}   // namespace Libs::Dialog::SaveDataDialog
namespace Libs::Dialog::ErrorDialog {
bool        GetHostSnapshot(HostSnapshot*) { return false; }
VisualState GetVisualState() noexcept { return {}; }
void        SetVisibilityCallback(void (*)()) {}
bool        HostAccept(uint64_t) { return false; }
}   // namespace Libs::Dialog::ErrorDialog
#define CLAVIER_ABSENT                                                                                                                  \
	VisualState GetVisualState() noexcept { return {}; }                                                                                \
	void        SetVisibilityCallback(VisibilityCallback) noexcept {}                                                                   \
	bool        GetHostSnapshot(HostSnapshot*) { return false; }                                                                        \
	bool        HostInsertText(uint64_t, std::u16string_view) { return false; }                                                         \
	bool        HostBackspace(uint64_t) { return false; }                                                                               \
	bool        HostAccept(uint64_t) { return false; }                                                                                  \
	bool        HostCancel(uint64_t) { return false; }                                                                                  \
	bool        HostQueueExternalInput(uint64_t, ExternalInput) { return false; }
namespace Libs::Ime { CLAVIER_ABSENT }
namespace Libs::Dialog::ImeDialog { CLAVIER_ABSENT }
#undef CLAVIER_ABSENT

// --- FSR 4 sous Linux seulement
namespace Libs::Graphics::Fsr4Linux {
bool Requested() { return false; }
void AddDeviceExtensions(const std::vector<vk::ExtensionProperties>&, std::vector<const char*>&) {}
bool Upscale(GraphicContext&, vk::CommandBuffer, const FrameGen::UpscaleInputs&) { return false; }
}   // namespace Libs::Graphics::Fsr4Linux

namespace Loader {
// --- sorties speciales de leur chargeur : le port regle la taille lui-meme (RenderSizeAtLoad.cpp). Sortie normale 3840x2160, 16:9
namespace DemonsSoulsHdOutput {
bool     Active() { return false; }
bool     InterfaceAtOutput() { return false; }
bool     InterfaceScaled() { return false; }
uint32_t UpscaledWidth() { return DemonsSoulsRenderSize::OutputWidth; }
uint32_t UpscaledHeight() { return DemonsSoulsRenderSize::OutputHeight; }
}   // namespace DemonsSoulsHdOutput
namespace DemonsSoulsRenderSize {
double   WideAspect() { return 0.0; }
uint32_t WideOutputWidth() { return 0; }
}   // namespace DemonsSoulsRenderSize
// --- outil de teleportation de leur equipe : pas branche
namespace DemonsSoulsWarp {
const std::vector<Spawn>& Spawns() { static const std::vector<Spawn> rien; return rien; }
uint32_t    RecordedWaypoints() { return 0; }
bool        PlayerPlace(float[3], float*) { return false; }
bool        Place(float, float, float, float) { return false; }
void        ShowNotice(std::string texte, int) { std::fprintf(stderr, "[greffe2] avis du moteur : %s\n", texte.c_str()); }
double      Glide(float, float, float, float) { return -1.0; }
bool        QueueCommand(std::string_view) { return false; }
bool        QueueKill(float, KillMode) { return false; }
std::string Strike(float) { return "pas branche"; }
std::string Sweep(double, float) { return "pas branche"; }
bool        Arm(std::string_view, std::string_view) { return false; }
void        Disarm() {}
std::string HudText() { return {}; }
}   // namespace DemonsSoulsWarp
std::string DescribeGuestAddressForDiagnostics(uint64_t adresse) {
	char texte[32];
	std::snprintf(texte, sizeof(texte), "0x%llx", static_cast<unsigned long long>(adresse));
	return texte;
}
}   // namespace Loader
