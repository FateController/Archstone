#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_VIDEOOUT_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_VIDEOOUT_H_

#include "common/common.h"

#include "common/abi.h"
#include "kernel/eventQueue.h"

#include <memory>

namespace Libs::Graphics {
class CommandBuffer;
class Presenter;
}

namespace Libs::VideoOut {

struct VideoOutBufferAttribute2;
struct VideoOutFlipStatus;
struct VideoOutVblankStatus;
struct VideoOutOutputStatus;
struct VideoOutOutputOptions;
struct VideoOutBuffers;
struct VideoOutColorSettings;

class VideoOutDriver final {
public:
	struct Impl;

	VideoOutDriver(uint32_t width, uint32_t height, Graphics::Presenter& presenter);
	~VideoOutDriver();
	ARCH_CLASS_NO_COPY(VideoOutDriver);

	void FlipAnticipe(int handle, int index, int64_t flip_arg);   // [flip-tot]
	int  SubmitFlipFromGpu(Graphics::CommandBuffer& buffer, int handle, int index, int flip_mode,
	                       int64_t flip_arg, uint64_t& request_id);
	void PrepareFlip(uint64_t request_id, Graphics::CommandBuffer& buffer);
	void CompleteFlip(uint64_t request_id);
	void WaitForSubmitSlot(int handle);
	void WaitFlipDone(const uint64_t* label);

	[[nodiscard]] Impl& State() noexcept;

private:
	std::unique_ptr<Impl> m_impl;
};

[[nodiscard]] VideoOutDriver& VideoOutInit(uint32_t width, uint32_t height,
                                           Graphics::Presenter& presenter);
void                          VideoOutShutdown();
uint64_t* VideoOutGetBufferLabels(int handle, int* bus);

ARCH_SYSV_ABI int  VideoOutOpen(int user_id, int bus_type, int index, const void* param);
ARCH_SYSV_ABI int  VideoOutClose(int handle);
ARCH_SYSV_ABI int  VideoOutSetFlipMaster(int slave_handle, int master_handle);
ARCH_SYSV_ABI void VideoOutAddBufferAttributeOption(VideoOutBufferAttribute2* attribute,
                                                   uint64_t option);
ARCH_SYSV_ABI void VideoOutSetBufferAttribute2(VideoOutBufferAttribute2* attribute,
                                               uint64_t pixel_format, uint32_t tiling_mode,
                                               uint32_t width, uint32_t height, uint64_t option,
                                               uint32_t dcc_control,
                                               uint64_t dcc_cb_register_clear_color);
ARCH_SYSV_ABI int  VideoOutSetFlipRate(int handle, int rate);
ARCH_SYSV_ABI int  VideoOutAddFlipEvent(LibKernel::EventQueue::KernelEqueue eq, int handle,
                                        void* udata);
ARCH_SYSV_ABI int  VideoOutAddVblankEvent(LibKernel::EventQueue::KernelEqueue eq, int handle,
                                          void* udata);
ARCH_SYSV_ABI int VideoOutAddPreVblankStartEvent(LibKernel::EventQueue::KernelEqueue eq, int handle,
                                                 void* udata);
ARCH_SYSV_ABI int VideoOutAddOutputModeEvent(LibKernel::EventQueue::KernelEqueue eq, int handle,
                                             void* udata);
ARCH_SYSV_ABI int VideoOutDeleteFlipEvent(LibKernel::EventQueue::KernelEqueue eq, int handle);
ARCH_SYSV_ABI int VideoOutDeleteVblankEvent(LibKernel::EventQueue::KernelEqueue eq, int handle);
ARCH_SYSV_ABI int VideoOutDeletePreVblankStartEvent(LibKernel::EventQueue::KernelEqueue eq,
                                                    int                                 handle);
ARCH_SYSV_ABI int VideoOutRegisterBuffers2(int handle, int set_index, int buffer_index_start,
                                           const VideoOutBuffers* buffers, int buffer_num,
                                           const VideoOutBufferAttribute2* attribute, int category,
                                           void* option);
ARCH_SYSV_ABI int VideoOutSubmitChangeBufferAttribute2(int handle, int set_index,
                                                       const VideoOutBufferAttribute2* attribute,
                                                       void*                           option);
ARCH_SYSV_ABI int VideoOutUnregisterBuffers(int handle, int set_index);
ARCH_SYSV_ABI int VideoOutSubmitFlip(int handle, int index, int flip_mode, int64_t flip_arg);
ARCH_SYSV_ABI int VideoOutGetFlipStatus(int handle, VideoOutFlipStatus* status);
ARCH_SYSV_ABI int VideoOutIsFlipPending(int handle);
ARCH_SYSV_ABI int VideoOutGetVblankStatus(int handle, VideoOutVblankStatus* status);
ARCH_SYSV_ABI int VideoOutGetEventId(const LibKernel::EventQueue::KernelEvent* ev);
ARCH_SYSV_ABI int VideoOutGetEventData(const LibKernel::EventQueue::KernelEvent* ev, int64_t* data);
ARCH_SYSV_ABI int VideoOutGetEventCount(const LibKernel::EventQueue::KernelEvent* ev);
ARCH_SYSV_ABI int VideoOutWaitVblank(int handle);
ARCH_SYSV_ABI int VideoOutGetOutputStatus(int handle, VideoOutOutputStatus* status);
ARCH_SYSV_ABI int VideoOutAllowOutputResolutionWqhdDetection(int handle);
ARCH_SYSV_ABI int VideoOutVrrPegToFixedRate(int handle, uint64_t arg1, uint64_t arg2);
ARCH_SYSV_ABI int VideoOutVrrUnpegFromFixedRate(int handle);
ARCH_SYSV_ABI int VideoOutInitializeOutputOptions(VideoOutOutputOptions* options);
ARCH_SYSV_ABI int VideoOutIsOutputSupported(int handle, uint64_t mode,
                                            const VideoOutOutputOptions* options,
                                            void* reserved_ptr, uint64_t reserved);
ARCH_SYSV_ABI int VideoOutConfigureOutput(int handle, uint64_t mode,
                                          const VideoOutOutputOptions* options, void* reserved_ptr,
                                          uint64_t reserved);
ARCH_SYSV_ABI int VideoOutSetWindowModeMargins(int handle, int top, int bottom);
ARCH_SYSV_ABI int VideoOutLatencyControlWaitBeforeInput(int handle);
ARCH_SYSV_ABI int VideoOutLatencyMeasureSetStartPoint(int handle, uint32_t point);
ARCH_SYSV_ABI int VideoOutColorSettingsSetGamma(VideoOutColorSettings* settings, float gamma);
ARCH_SYSV_ABI int VideoOutAdjustColor(int handle, const VideoOutColorSettings* settings);

}

#endif
