// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522: the pictures the card has drawn or computed, read back for ryty-replay after a loop. On the recorder, after
// ReplayDrain. Those with two or more samples are named, not read. Built only with RYGT_REPLAY.

#include <algorithm>
#include <memory>
#include <mutex>
#include <vector>

#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

#include "ryty_gpu/ryty_replay_format.h"

namespace Vulkan {

int NativeRenderer::ReplayPictures(RytyReplay::PictureSink sink, void* context) {
    constexpr u64 Room = 128_MB;
    static std::unique_ptr<Native::Rhi::Buffer> buffer; // kept from loop to loop
    if (!buffer) {
        buffer = device->CreateBuffer({.size = Room, .usage = Native::Rhi::BufferUsageTransferDst, .memory = Native::Rhi::MemoryKind::Readback, .name = "replay pictures"});
        if (!buffer || !buffer->Mapped()) {
            buffer.reset();
            return 1;
        }
    }
    struct Found {
        Native::ImageEntry* entry;
        u64 newest;
    };
    std::vector<Found> found;
    {
        std::scoped_lock lock{mutex};
        registry->ForEachImage([&](Native::ImageEntry& entry) {
            if (!entry.image || entry.reused.load()) return;
            u64 newest = entry.write_version.load();
            if (const auto held = held_versions.find(&entry); held != held_versions.end()) {
                for (const auto& [part, version] : held->second) newest = std::max<u64>(newest, version); // copied from its sources
            }
            if (newest != 0) found.push_back({&entry, newest});
        });
    }
    std::ranges::sort(found, {}, [](const Found& f) { return std::pair{f.entry->info.guest_address, f.newest}; });

    struct Cut {
        RytyReplay::Picture picture;
        const Native::ImageEntry* entry;
        vk::ImageAspectFlags aspect;
        u64 at;
    };
    std::vector<Cut> cuts;
    u64 used = 0;
    const auto flush = [&] {
        if (cuts.empty()) return;
        {
            std::scoped_lock lock{mutex};
            auto& s = Begin();
            if (device->PendingImageInit()) {
                EndRendering();
                device->RecordPendingImageInit(*s.list);
            }
            GlobalBarrier();
            for (const Cut& cut : cuts) {
                const auto& p = cut.picture;
                const bool volume = cut.entry->image->Desc().dim == Native::Rhi::ImageDim::D3;
                s.cmd.copyImageToBuffer(vk::Image{Handle<VkImage_T>(cut.entry->image->NativeHandle())}, vk::ImageLayout::eGeneral,
                                        vk::Buffer{Handle<VkBuffer_T>(buffer->NativeHandle())},
                                        vk::BufferImageCopy{.bufferOffset = cut.at,
                                                            .imageSubresource{.aspectMask = cut.aspect,
                                                                              .mipLevel = p.mip,
                                                                              .baseArrayLayer = volume ? 0 : p.layer,
                                                                              .layerCount = volume ? 1 : p.layers},
                                                            .imageOffset = {0, 0, volume ? s32(p.layer) : 0},
                                                            .imageExtent = {p.width, p.height, volume ? p.layers : 1u}});
            }
            s.list->Barrier(Native::Rhi::ScopeTransfer, Native::Rhi::ScopeHost); // (the global one does not reach the CPU)
        }
        r.scheduler.Finish();
        buffer->Invalidate();
        for (Cut& cut : cuts) {
            const u8* const bytes = buffer->Mapped() + cut.at;
            cut.picture.hash = XXH3_64bits(bytes, cut.picture.bytes);
            sink(context, &cut.picture, bytes);
        }
        cuts.clear();
        used = 0;
    };
    for (const auto& [entry, newest] : found) {
        const auto& desc = entry->image->Desc();
        const auto format = static_cast<vk::Format>(desc.format);
        RytyReplay::Picture picture{.address = entry->info.guest_address, .format = u32(format), .samples = desc.samples, .target = !entry->from_cpu};
        if (desc.samples > 1) {
            picture.width = desc.width, picture.height = desc.height;
            sink(context, &picture, nullptr);
            continue;
        }
        struct Aspect {
            vk::ImageAspectFlagBits bit;
            u32 bytes, wide, high; ///< of a block
        };
        std::vector<Aspect> aspects;
        switch (format) {
        case vk::Format::eD16Unorm: aspects = {{vk::ImageAspectFlagBits::eDepth, 2, 1, 1}}; break;
        case vk::Format::eD32Sfloat: aspects = {{vk::ImageAspectFlagBits::eDepth, 4, 1, 1}}; break;
        case vk::Format::eD32SfloatS8Uint:
        case vk::Format::eD24UnormS8Uint: aspects = {{vk::ImageAspectFlagBits::eDepth, 4, 1, 1}, {vk::ImageAspectFlagBits::eStencil, 1, 1, 1}}; break;
        case vk::Format::eD16UnormS8Uint: aspects = {{vk::ImageAspectFlagBits::eDepth, 2, 1, 1}, {vk::ImageAspectFlagBits::eStencil, 1, 1, 1}}; break;
        case vk::Format::eS8Uint: aspects = {{vk::ImageAspectFlagBits::eStencil, 1, 1, 1}}; break;
        default: {
            const auto block = vk::blockExtent(format);
            aspects = {{vk::ImageAspectFlagBits::eColor, u32(vk::blockSize(format)), block[0], block[1]}};
        }
        }
        const bool volume = desc.dim == Native::Rhi::ImageDim::D3;
        for (const Aspect& aspect : aspects) {
            for (u32 mip = 0; mip < desc.mips; ++mip) {
                picture.aspect = u32(aspect.bit), picture.mip = mip;
                picture.width = std::max(desc.width >> mip, 1u), picture.height = std::max(desc.height >> mip, 1u);
                const u32 count = volume ? std::max(desc.depth >> mip, 1u) : desc.layers;
                const u64 one = u64((picture.width + aspect.wide - 1) / aspect.wide) * ((picture.height + aspect.high - 1) / aspect.high) * aspect.bytes;
                if (one > Room) {
                    picture.bytes = 0;
                    sink(context, &picture, nullptr);
                    continue;
                }
                const u32 step = u32(std::min<u64>(count, Room / one));
                for (picture.layer = 0; picture.layer < count; picture.layer += step) {
                    picture.layers = std::min(step, count - picture.layer);
                    picture.bytes = one * picture.layers;
                    u64 at = (used + 47) / 48 * 48; // (a multiple of every block's size and of four)
                    if (at + picture.bytes > Room) flush(), at = 0;
                    used = at + picture.bytes;
                    cuts.push_back({picture, entry, aspect.bit, at});
                }
            }
        }
    }
    flush();
    return 0;
}

} // namespace Vulkan