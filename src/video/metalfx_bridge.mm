// MetalFX's spatial upscaler between two parts of a Vulkan frame (metalfx_bridge.h).
// Built on macOS only, with ARC (CMakeLists.txt)
#include "metalfx_bridge.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>

#include <cstdio>
#include <mutex>

namespace metalfx {

struct Impl {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    PFN_GetMemoryMetalHandle get_handle = nullptr;
    VkSemaphore timeline = VK_NULL_HANDLE;
    id<MTLDevice> mtl = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLSharedEvent> event = nil;
    dispatch_queue_t relay = nil;
    id<MTLHeap> in_heap = nil, out_heap = nil;
    id<MTLTexture> input = nil, output = nil, own_output = nil;   // own_output: private, where MetalFX writes
    id<MTLFXSpatialScaler> scaler = nil;
    uint32_t in_w = 0, in_h = 0, out_w = 0, out_h = 0;
    bool ready = false;
    std::string problem = "not started";
    std::mutex time_mutex;
    double gpu_ms = 0;
    int gpu_images = 0;

    void signal(uint64_t value) {
        VkSemaphoreSignalInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
        si.semaphore = timeline;
        si.value = value;
        vkSignalSemaphore(device, &si);
    }
    bool wait(uint64_t value) {
        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1;
        wi.pSemaphores = &timeline;
        wi.pValues = &value;
        return vkWaitSemaphores(device, &wi, 2000000000ull) == VK_SUCCESS;
    }
    // A Metal texture over the start of an exported image's memory
    id<MTLHeap> heap_of(VkDeviceMemory memory) {
        MemoryGetMetalHandleInfo gi{STRUCTURE_TYPE_MEMORY_GET_METAL_HANDLE_INFO, nullptr, memory, HANDLE_TYPE_MTLHEAP};
        void* handle = nullptr;
        VkResult r = get_handle(device, &gi, &handle);
        if (r != VK_SUCCESS || !handle) {
            printf("[metalfx] vkGetMemoryMetalHandleEXT failed (%d)\n", int(r));
            return nil;
        }
        return (__bridge id<MTLHeap>)handle;
    }
    id<MTLTexture> placed(id<MTLHeap> heap, uint32_t w, uint32_t h, MTLPixelFormat format, MTLTextureUsage usage,
                          const char* what) {
        if (!heap) return nil;
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                      width:w
                                                                                     height:h
                                                                                  mipmapped:NO];
        d.storageMode = heap.storageMode;
        d.cpuCacheMode = heap.cpuCacheMode;
        d.hazardTrackingMode = heap.hazardTrackingMode;
        d.usage = usage;
        MTLSizeAndAlign need = [heap.device heapTextureSizeAndAlignWithDescriptor:d];
        printf("[metalfx] %s: heap type %d, storage %d, %lu bytes; a %ux%u texture needs %lu\n", what, int(heap.type),
               int(heap.storageMode), (unsigned long)heap.size, w, h, (unsigned long)need.size);
        if (heap.type != MTLHeapTypePlacement || need.size > heap.size) return nil;
        return [heap newTextureWithDescriptor:d offset:0];
    }
};

Spatial::Spatial() : impl_(new Impl) {}
Spatial::~Spatial() {
    shutdown();
    delete impl_;
}

bool Spatial::init(VkInstance instance, VkPhysicalDevice gpu, VkDevice device) {
    Impl& m = *impl_;
    m.instance = instance, m.gpu = gpu, m.device = device;
    m.get_handle = reinterpret_cast<PFN_GetMemoryMetalHandle>(vkGetDeviceProcAddr(device, "vkGetMemoryMetalHandleEXT"));
    if (!m.get_handle) return m.problem = "the driver has no vkGetMemoryMetalHandleEXT", false;
    if (@available(macOS 13.0, *)) {
    } else {
        return m.problem = "MetalFX needs macOS 13", false;
    }
    VkSemaphoreTypeCreateInfo ti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    si.pNext = &ti;
    if (vkCreateSemaphore(device, &si, nullptr, &m.timeline) != VK_SUCCESS)
        return m.problem = "no timeline semaphore", false;
    m.relay = dispatch_queue_create("sr2.metalfx.relay", DISPATCH_QUEUE_SERIAL);
    m.problem = "no images yet";
    return true;
}

void Spatial::shutdown() {
    Impl& m = *impl_;
    if (m.relay) dispatch_sync(m.relay, ^{});   // the relays sent
    if (m.queue) {   // the last upscale done
        id<MTLCommandBuffer> cb = [m.queue commandBuffer];
        [cb commit];
        [cb waitUntilCompleted];
    }
    m.scaler = nil;
    m.input = m.output = m.own_output = nil;
    m.in_heap = m.out_heap = nil;
    m.event = nil;
    m.queue = nil;
    m.mtl = nil;
    m.relay = nil;
    if (m.timeline) vkDestroySemaphore(m.device, m.timeline, nullptr);
    m.timeline = VK_NULL_HANDLE;
    m.ready = false;
}

bool Spatial::can_export(VkFormat format, VkImageUsageFlags usage) const {
    Impl& m = *impl_;
    VkPhysicalDeviceExternalImageFormatInfo ei{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
    ei.handleType = HANDLE_TYPE_MTLHEAP;
    VkPhysicalDeviceImageFormatInfo2 fi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
    fi.pNext = &ei;
    fi.format = format;
    fi.type = VK_IMAGE_TYPE_2D;
    fi.tiling = VK_IMAGE_TILING_OPTIMAL;
    fi.usage = usage;
    VkExternalImageFormatProperties ep{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 fp{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
    fp.pNext = &ep;
    if (vkGetPhysicalDeviceImageFormatProperties2(m.gpu, &fi, &fp) != VK_SUCCESS) return false;
    return (ep.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) != 0;
}

bool Spatial::set_images(VkDeviceMemory input, uint32_t in_w, uint32_t in_h, VkDeviceMemory output, uint32_t out_w,
                         uint32_t out_h, bool hdr, bool light) {
    const MTLPixelFormat out_format = light ? MTLPixelFormatRG11B10Float : MTLPixelFormatRGBA16Float;
    Impl& m = *impl_;
    m.ready = false;
    if (!m.timeline) return false;
    if (@available(macOS 13.0, *)) {
        @autoreleasepool {
            m.in_heap = m.heap_of(input);
            m.out_heap = m.heap_of(output);
            if (!m.in_heap || !m.out_heap) return m.problem = "the images' memory gave no Metal heap", false;
            if (!m.mtl) {
                m.mtl = m.in_heap.device;
                printf("[metalfx] Metal device: %s\n", m.mtl.name.UTF8String);
                if (![MTLFXSpatialScalerDescriptor supportsDevice:m.mtl]) return m.problem = "this GPU has no MetalFX", false;
                m.queue = [m.mtl newCommandQueue];
                m.event = [m.mtl newSharedEvent];
                if (!m.queue || !m.event) return m.problem = "no Metal queue or shared event", false;
            }
            MTLFXSpatialScalerDescriptor* d = [MTLFXSpatialScalerDescriptor new];
            d.inputWidth = in_w;
            d.inputHeight = in_h;
            d.outputWidth = out_w;
            d.outputHeight = out_h;
            d.colorTextureFormat = MTLPixelFormatRGBA16Float;
            d.outputTextureFormat = out_format;
            d.colorProcessingMode =
                hdr ? MTLFXSpatialScalerColorProcessingModeHDR : MTLFXSpatialScalerColorProcessingModePerceptual;
            m.scaler = [d newSpatialScalerWithDevice:m.mtl];
            if (!m.scaler) return m.problem = "MetalFX made no spatial scaler", false;
            m.input = m.placed(m.in_heap, in_w, in_h, MTLPixelFormatRGBA16Float,
                               m.scaler.colorTextureUsage | MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget,
                               "input");
            m.output = m.placed(m.out_heap, out_w, out_h, out_format, MTLTextureUsageShaderRead, "output");
            if (!m.input || !m.output) return m.problem = "no Metal texture over the images' memory", false;
            MTLTextureDescriptor* od = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:out_format
                                                                                           width:out_w
                                                                                          height:out_h
                                                                                       mipmapped:NO];
            od.storageMode = MTLStorageModePrivate;
            od.usage = m.scaler.outputTextureUsage | MTLTextureUsageShaderRead;
            m.own_output = [m.mtl newTextureWithDescriptor:od];
            if (!m.own_output) return m.problem = "no texture for MetalFX's output", false;
            m.in_w = in_w, m.in_h = in_h, m.out_w = out_w, m.out_h = out_h;
            m.ready = true;
            m.problem.clear();
            printf("[metalfx] spatial upscale %ux%u -> %ux%u (%s, output %s)\n", in_w, in_h, out_w, out_h,
                   hdr ? "HDR" : "perceptual", light ? "RG11B10F" : "RGBA16F");
            return true;
        }
    }
    return false;
}

bool Spatial::ready() const { return impl_->ready; }
VkSemaphore Spatial::semaphore() const { return impl_->timeline; }
const std::string& Spatial::problem() const { return impl_->problem; }

double Spatial::take_gpu_ms(int& images) {
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.time_mutex);
    images = m.gpu_images;
    double ms = m.gpu_images ? m.gpu_ms / m.gpu_images : 0;
    m.gpu_ms = 0, m.gpu_images = 0;
    return ms;
}

void Spatial::encode(uint64_t wait_value, uint64_t signal_value) {
    Impl* m = impl_;
    if (@available(macOS 13.0, *)) {
        @autoreleasepool {
            id<MTLCommandBuffer> cb = m->ready ? [m->queue commandBuffer] : nil;
            if (cb) {
                cb.label = @"MetalFX spatial upscale";
                [cb encodeWaitForEvent:m->event value:wait_value];
                m->scaler.colorTexture = m->input;
                m->scaler.outputTexture = m->own_output;
                m->scaler.inputContentWidth = m->in_w;
                m->scaler.inputContentHeight = m->in_h;
                [m->scaler encodeToCommandBuffer:cb];
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit copyFromTexture:m->own_output toTexture:m->output];
                [blit endEncoding];
                [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
                    double ms = (done.GPUEndTime - done.GPUStartTime) * 1000.0;
                    {
                        std::lock_guard<std::mutex> lock(m->time_mutex);
                        m->gpu_ms += ms;
                        m->gpu_images++;
                    }
                    m->signal(signal_value);
                }];
                [cb commit];
            }
            // The host relays the first part's end to Metal (or, without an upscale,
            // straight on to the frame's last part)
            id<MTLSharedEvent> event = cb ? m->event : nil;
            dispatch_async(m->relay, ^{
                for (int tries = 0; !m->wait(wait_value); tries++)   // (never ahead of it: the values only rise)
                    if (tries == 0) printf("[metalfx] the frame's first part is taking over 2 s\n");
                if (event) event.signaledValue = wait_value;
                else m->signal(signal_value);
            });
            return;
        }
    }
    m->signal(signal_value);
}

}  // namespace metalfx
