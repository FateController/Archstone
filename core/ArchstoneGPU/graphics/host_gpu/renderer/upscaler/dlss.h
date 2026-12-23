#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UPSCALER_DLSS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UPSCALER_DLSS_H_

#include "graphics/guest_gpu/pssr.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace Libs::Graphics {
struct GraphicContext;
}

namespace Libs::Graphics::Dlss {

struct D3D11Resource;
struct D3D12Resource;
struct Feature;

class Parameter {
public:
    // NGX on Windows is built with MSVC, which reverses each overload group.
    // MinGW emits declaration order. Match the provider, including pointer slots.
#if defined(_WIN32) && !defined(_MSC_VER)
	virtual void Set(const char* name, void* value)                     = 0;
	virtual void Set(const char* name, D3D12Resource* value)            = 0;
	virtual void Set(const char* name, D3D11Resource* value)            = 0;
	virtual void Set(const char* name, int value)                       = 0;
	virtual void Set(const char* name, unsigned int value)              = 0;
	virtual void Set(const char* name, double value)                    = 0;
	virtual void Set(const char* name, float value)                     = 0;
	virtual void Set(const char* name, unsigned long long value)        = 0;
	virtual int  Get(const char* name, void** value) const              = 0;
	virtual int  Get(const char* name, D3D12Resource** value) const     = 0;
	virtual int  Get(const char* name, D3D11Resource** value) const     = 0;
	virtual int  Get(const char* name, int* value) const                = 0;
	virtual int  Get(const char* name, unsigned int* value) const       = 0;
	virtual int  Get(const char* name, double* value) const             = 0;
	virtual int  Get(const char* name, float* value) const              = 0;
	virtual int  Get(const char* name, unsigned long long* value) const = 0;
#else
	virtual void Set(const char* name, unsigned long long value)        = 0;
	virtual void Set(const char* name, float value)                     = 0;
	virtual void Set(const char* name, double value)                    = 0;
	virtual void Set(const char* name, unsigned int value)              = 0;
	virtual void Set(const char* name, int value)                       = 0;
	virtual void Set(const char* name, D3D11Resource* value)            = 0;
	virtual void Set(const char* name, D3D12Resource* value)            = 0;
	virtual void Set(const char* name, void* value)                     = 0;
	virtual int  Get(const char* name, unsigned long long* value) const = 0;
	virtual int  Get(const char* name, float* value) const              = 0;
	virtual int  Get(const char* name, double* value) const             = 0;
	virtual int  Get(const char* name, unsigned int* value) const       = 0;
	virtual int  Get(const char* name, int* value) const                = 0;
	virtual int  Get(const char* name, D3D11Resource** value) const     = 0;
	virtual int  Get(const char* name, D3D12Resource** value) const     = 0;
	virtual int  Get(const char* name, void** value) const              = 0;
#endif
	virtual void Reset()                                                = 0;

protected:
	~Parameter() = default;
};

struct Resource {
	VkImageView             view;
	VkImage                 image;
	VkImageSubresourceRange range;
	VkFormat                format;
	uint32_t                width;
	uint32_t                height;
	int32_t                 type;
	uint8_t                 read_write;
};

struct Inputs {
	Resource  color;
	Resource  depth;
	Resource  motion;
	Resource* exposure;
	Resource  output;
	// Keep Resource binary-compatible with direct NGX. Captured by value for deferred recording.
	struct Metadata {
		VkImageUsageFlags usage;
		VkImageCreateFlags flags;
	};
	Metadata metadata[5]{}; // color, depth, motion, output, exposure
};

struct Creation {
	uint32_t output_width;
	uint32_t output_height;
	uint32_t flags;
	int32_t  mode;
	uint32_t min_width;
	uint32_t min_height;
	uint32_t max_width;
	uint32_t max_height;

	bool use_fsr = false;
	int requested_mode = 0;
	int requested_preset = 0;   // [modes] modele DLSS : 0 recommande, K, L, M
	bool operator==(const Creation&) const = default;
};

inline constexpr uint32_t FIXED_FLAGS = Pssr::kReverseDepth | Pssr::kAutoExposure;

[[nodiscard]] bool                    Accepts(const Pssr::Request& request);
[[nodiscard]] bool                    Takes(const Creation& creation, const Pssr::Request& request,
                                            const Inputs& inputs);
[[nodiscard]] std::optional<Creation> Choose(Parameter& capabilities, const Pssr::Request& request,
                                             const Inputs& inputs);
void SetCreation(Parameter& parameters, const Creation& creation, uint32_t preset);
void SetEvaluation(Parameter& parameters, const Pssr::Request& request, Inputs& inputs, bool reset);

void Load();
void AppendExtensions(std::vector<const char*>&                   out,
                      const std::vector<vk::ExtensionProperties>& available, bool device);
[[nodiscard]] bool HasDeviceExtensions();

// Extensions de peripherique que NGX a demandees (journal de demarrage).
const std::vector<const char*>& AddedDeviceExtensions();
bool DropDeviceExtensions(std::vector<const char*>& out);
bool DropDeviceExtension(std::vector<const char*>& out, std::string_view name);
void Init(const GraphicContext& graphics, PFN_vkGetInstanceProcAddr get_instance_proc_addr,
          PFN_vkGetDeviceProcAddr get_device_proc_addr);
void                     Shutdown();
[[nodiscard]] Parameter* Capabilities();

[[nodiscard]] Feature* CreateFeature(vk::CommandBuffer command, const Creation& creation);
[[nodiscard]] bool     Evaluate(vk::CommandBuffer command, const Feature* feature,
                                const Pssr::Request& request, Inputs& inputs, bool reset);
void                   ReleaseFeature(Feature* feature);

}

#endif
