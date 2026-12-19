// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include <array>

#include "common/logging/log.h"
#include "core/3ds.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/screen_capture.h"
#include "video_core/renderer_vulkan/renderer_vulkan.h"
#include "video_core/renderer_vulkan/vk_screen_capture.h"

#include <vk_mem_alloc.h>

namespace Vulkan {

namespace {
constexpr u32 kSlotCount = 2;
constexpr u32 kMaxCaptureScale = 2;
} // namespace

struct ScreenCapture::Impl {
    struct Slot {
        Frame frame{};
        vk::Buffer staging_buffer{};
        VmaAllocation staging_alloc{};
        u8* mapped_ptr = nullptr;
        u64 finish_tick = 0;
    };

    const Instance& instance;
    Scheduler& scheduler;
    PresentWindow& present_window;

    std::array<Slot, kSlotCount> slots{};
    u32 head = 0;
    u32 tail = 0;
    u32 count = 0;
    u32 cur_w = 0;
    u32 cur_h = 0;
    bool allocated = false;

    Impl(const Instance& instance_, Scheduler& scheduler_, PresentWindow& present_window_)
        : instance{instance_}, scheduler{scheduler_}, present_window{present_window_} {}

    void WaitInFlight() {
        while (count > 0) {
            scheduler.Wait(slots[head].finish_tick);
            head = (head + 1) % kSlotCount;
            count--;
        }
        head = 0;
        tail = 0;
    }

    void DestroySlot(Slot& slot) {
        const vk::Device device = instance.GetDevice();
        const VmaAllocator allocator = instance.GetAllocator();
        if (slot.frame.framebuffer) {
            device.destroyFramebuffer(slot.frame.framebuffer);
            slot.frame.framebuffer = vk::Framebuffer{};
        }
        if (slot.frame.image_view) {
            device.destroyImageView(slot.frame.image_view);
            slot.frame.image_view = vk::ImageView{};
        }
        if (slot.frame.image) {
            vmaDestroyImage(allocator, slot.frame.image, slot.frame.allocation);
            slot.frame.image = vk::Image{};
            slot.frame.allocation = nullptr;
        }
        slot.frame.width = 0;
        slot.frame.height = 0;
        if (slot.staging_buffer) {
            vmaDestroyBuffer(allocator, slot.staging_buffer, slot.staging_alloc);
            slot.staging_buffer = vk::Buffer{};
            slot.staging_alloc = nullptr;
        }
        slot.mapped_ptr = nullptr;
        slot.finish_tick = 0;
    }

    void DestroyResources() {
        WaitInFlight();
        for (auto& slot : slots) {
            DestroySlot(slot);
        }
        cur_w = 0;
        cur_h = 0;
        allocated = false;
    }

    bool AllocateResources(u32 width, u32 height) {
        DestroyResources();

        const u64 buffer_size = static_cast<u64>(width) * height * 4;
        const vk::BufferCreateInfo staging_buffer_info = {
            .size = buffer_size,
            .usage = vk::BufferUsageFlagBits::eTransferDst,
        };
        const VkBufferCreateInfo unsafe_buffer_info =
            static_cast<VkBufferCreateInfo>(staging_buffer_info);

        const VmaAllocationCreateInfo alloc_create_info = {
            .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                     VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
            .requiredFlags = 0,
            .preferredFlags = 0,
            .pool = VK_NULL_HANDLE,
            .pUserData = nullptr,
        };

        const VmaAllocator allocator = instance.GetAllocator();
        for (auto& slot : slots) {
            VkBuffer unsafe_buffer{};
            VmaAllocation allocation{};
            VmaAllocationInfo alloc_info{};
            const VkResult result =
                vmaCreateBuffer(allocator, &unsafe_buffer_info, &alloc_create_info, &unsafe_buffer,
                                &allocation, &alloc_info);
            if (result != VK_SUCCESS || !alloc_info.pMappedData) {
                if (result == VK_SUCCESS) {
                    vmaDestroyBuffer(allocator, unsafe_buffer, allocation);
                }
                LOG_ERROR(Render_Vulkan,
                          "ScreenCapture: failed to allocate {}x{} staging buffer (VkResult={})",
                          width, height, static_cast<s32>(result));
                DestroyResources();
                return false;
            }
            slot.staging_buffer = vk::Buffer{unsafe_buffer};
            slot.staging_alloc = allocation;
            slot.mapped_ptr = static_cast<u8*>(alloc_info.pMappedData);
            present_window.RecreateFrame(&slot.frame, width, height);
        }

        cur_w = width;
        cur_h = height;
        allocated = true;
        return true;
    }

    void Capture(RendererVulkan& renderer) {
        auto sink = renderer.GetRenderWindow().GetBottomScreenCaptureSink();
        if (!sink || !sink->IsCaptureActive()) {
            if (allocated) {
                DestroyResources();
            }
            return;
        }

        // Retire completed FIFO slots unconditionally.
        scheduler.GetMasterSemaphore()->Refresh();
        const auto format = present_window.GetSurfaceFormat() == vk::Format::eR8G8B8A8Unorm
                                ? Frontend::CapturePixelFormat::RGBA8
                                : Frontend::CapturePixelFormat::BGRA8;
        const VmaAllocator allocator = instance.GetAllocator();
        while (count > 0 && scheduler.IsFree(slots[head].finish_tick)) {
            auto& slot = slots[head];
            vmaInvalidateAllocation(allocator, slot.staging_alloc, 0, VK_WHOLE_SIZE);
            sink->OnBottomScreenFrame(slot.mapped_ptr, cur_w, cur_h, cur_w * 4, format);
            head = (head + 1) % kSlotCount;
            count--;
        }

        // Lazily allocate or resize capture targets.
        const u32 scale = std::clamp(renderer.GetResolutionScaleFactor(), 1u, kMaxCaptureScale);
        const u32 target_w = Core::kScreenBottomWidth * scale;
        const u32 target_h = Core::kScreenBottomHeight * scale;
        if (!allocated || target_w != cur_w || target_h != cur_h) {
            if (!AllocateResources(target_w, target_h)) {
                return;
            }
        }

        // Submit new capture if a FIFO slot is free.
        if (count >= kSlotCount) {
            return;
        }

        auto& slot = slots[tail];
        renderer.DrawBottomScreenToFrame(&slot.frame, cur_w, cur_h);

        const u32 width = cur_w;
        const u32 height = cur_h;
        const vk::Image source_image = slot.frame.image;
        const vk::Buffer staging_buffer = slot.staging_buffer;
        scheduler.Record([width, height, source_image, staging_buffer](vk::CommandBuffer cmdbuf) {
            const vk::ImageMemoryBarrier pre_copy_barrier = {
                .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = source_image,
                .subresourceRange =
                    {
                        .aspectMask = vk::ImageAspectFlagBits::eColor,
                        .baseMipLevel = 0,
                        .levelCount = 1,
                        .baseArrayLayer = 0,
                        .layerCount = 1,
                    },
            };

            const vk::BufferImageCopy region = {
                .bufferOffset = 0,
                .bufferRowLength = 0,
                .bufferImageHeight = 0,
                .imageSubresource =
                    {
                        .aspectMask = vk::ImageAspectFlagBits::eColor,
                        .mipLevel = 0,
                        .baseArrayLayer = 0,
                        .layerCount = 1,
                    },
                .imageOffset = {0, 0, 0},
                .imageExtent = {width, height, 1},
            };

            const vk::BufferMemoryBarrier post_copy_barrier = {
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = vk::AccessFlagBits::eHostRead,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = staging_buffer,
                .offset = 0,
                .size = VK_WHOLE_SIZE,
            };

            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                   vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags{}, {},
                                   {}, pre_copy_barrier);
            cmdbuf.copyImageToBuffer(source_image, vk::ImageLayout::eTransferSrcOptimal,
                                     staging_buffer, region);
            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                                   vk::PipelineStageFlagBits::eHost, vk::DependencyFlags{}, {},
                                   post_copy_barrier, {});
        });

        slot.finish_tick = scheduler.CurrentTick();
        tail = (tail + 1) % kSlotCount;
        count++;
    }
};

ScreenCapture::ScreenCapture(const Instance& instance, Scheduler& scheduler,
                             PresentWindow& present_window)
    : impl{std::make_unique<Impl>(instance, scheduler, present_window)} {}

ScreenCapture::~ScreenCapture() {
    Release();
}

void ScreenCapture::Capture(RendererVulkan& renderer) {
    impl->Capture(renderer);
}

void ScreenCapture::Release() {
    if (impl && impl->allocated) {
        impl->DestroyResources();
    }
}

} // namespace Vulkan
