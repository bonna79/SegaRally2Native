// Apple MetalFX's spatial upscaler for the 3D image (macOS only; SR2_METALFX),
// or its temporal one (SR2_METALFX_TEMPORAL=1: also the depth and the motion
// vectors, the image shifted by a different sub-pixel amount each frame).
// The Vulkan driver (KosmicKrisp) keeps every image in a Metal heap, and
// VK_EXT_external_memory_metal hands that heap out: Metal textures placed at its
// start see the same pixels. The frame is submitted in two parts around the
// upscale (VkPresenter::begin_prelude), ordered through a timeline semaphore and a
// Metal shared event, relayed by the host.
#pragma once
#include <cstdint>
#include <string>

#include "volk.h"

namespace metalfx {

// VK_EXT_external_memory_metal (the bundled Vulkan headers predate it; values
// from the Khronos registry)
constexpr VkExternalMemoryHandleTypeFlagBits HANDLE_TYPE_MTLHEAP = VkExternalMemoryHandleTypeFlagBits(0x00040000);
constexpr VkStructureType STRUCTURE_TYPE_MEMORY_GET_METAL_HANDLE_INFO = VkStructureType(1000602002);
struct MemoryGetMetalHandleInfo {
    VkStructureType sType;
    const void* pNext;
    VkDeviceMemory memory;
    VkExternalMemoryHandleTypeFlagBits handleType;
};
typedef VkResult(VKAPI_PTR* PFN_GetMemoryMetalHandle)(VkDevice device, const MemoryGetMetalHandleInfo* info,
                                                      void** handle);

struct Impl;

class Spatial {
public:
    Spatial();
    ~Spatial();
    // The device must have VK_EXT_external_memory_metal and timeline semaphores
    bool init(VkInstance instance, VkPhysicalDevice gpu, VkDevice device);
    void shutdown();
    // The images to share: input (the 3D image, RGBA16F) and output (the
    // upscaled image, RGBA16F), each alone in memory exported as a Metal heap
    // (dedicated allocation). hdr: colours above 1 (HDR lighting)
    // Temporal: depth (D32_SFLOAT) and motion vectors (RG16F, pixels to where
    // each surface was in the previous image), each alone in its memory too
    bool set_images(VkDeviceMemory input, uint32_t in_w, uint32_t in_h, VkDeviceMemory output, uint32_t out_w,
                    uint32_t out_h, bool hdr, VkDeviceMemory depth = VK_NULL_HANDLE,
                    VkDeviceMemory motion = VK_NULL_HANDLE);
    bool ready() const;
    bool temporal() const;
    // Temporal, before encode: this image's sub-pixel shift (pixels, as the
    // viewport was moved), whether the images before it are to be forgotten,
    // and the part of the input drawn (dynamic resolution: its top left
    // content_w x content_h; 0: all of it)
    void set_frame(float jitter_x, float jitter_y, bool reset, uint32_t content_w = 0, uint32_t content_h = 0);
    // Whether this GPU and driver can export an image of this format and usage
    bool can_export(VkFormat format, VkImageUsageFlags usage) const;
    // After the submission that signals the semaphore at wait_value: the Metal work
    // waits for it, upscales, and signals signal_value when done. Always signals
    // signal_value, even when the upscale cannot run (the frame's last part waits for it)
    void encode(uint64_t wait_value, uint64_t signal_value);
    VkSemaphore semaphore() const;
    // Average GPU time of the upscale (ms) since the last call, and the images counted
    double take_gpu_ms(int& images);
    const std::string& problem() const;

private:
    Impl* impl_;
};

}  // namespace metalfx
