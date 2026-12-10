#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif

#include "foveated_engine_common.hpp"
#include "foveated_openxr_layer.hpp"
#include "foveated_vulkan_shaders.hpp"

#include "xrfg/foveated_dlss.hpp"
#include "xrfg/foveated_math.hpp"

#include <windows.h>
#include <vulkan/vulkan.h>
#include <nvsdk_ngx_vk.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace xrfg::foveated {
namespace {

using namespace xrfg::foveated::common;

constexpr wchar_t kVkDiagLogFile[] = L"ofxr_foveated_vulkan.log";
constexpr std::uint32_t kVkRingSlots = 64;
constexpr std::uint32_t kTimingRingSlots = 16;

// ---- Dynamic Vulkan Device Dispatch -----------------------------------------

struct VkDispatch {
    VkInstance instance{VK_NULL_HANDLE};
    VkPhysicalDevice physical_device{VK_NULL_HANDLE};
    VkDevice device{VK_NULL_HANDLE};
    VkPhysicalDeviceMemoryProperties mem_props{};
    float timestamp_period_ns{};
    bool timestamp_supported{};

    PFN_vkCreateShaderModule create_shader_module{};
    PFN_vkDestroyShaderModule destroy_shader_module{};
    PFN_vkCreateDescriptorSetLayout create_dsl{};
    PFN_vkDestroyDescriptorSetLayout destroy_dsl{};
    PFN_vkCreatePipelineLayout create_pipeline_layout{};
    PFN_vkDestroyPipelineLayout destroy_pipeline_layout{};
    PFN_vkCreateComputePipelines create_compute_pipelines{};
    PFN_vkDestroyPipeline destroy_pipeline{};
    PFN_vkCreateSampler create_sampler{};
    PFN_vkDestroySampler destroy_sampler{};
    PFN_vkCreateDescriptorPool create_descriptor_pool{};
    PFN_vkDestroyDescriptorPool destroy_descriptor_pool{};
    PFN_vkAllocateDescriptorSets alloc_descriptor_sets{};
    PFN_vkUpdateDescriptorSets update_descriptor_sets{};
    PFN_vkCreateImage create_image{};
    PFN_vkDestroyImage destroy_image{};
    PFN_vkGetImageMemoryRequirements get_image_mem_req{};
    PFN_vkAllocateMemory alloc_memory{};
    PFN_vkFreeMemory free_memory{};
    PFN_vkBindImageMemory bind_image_memory{};
    PFN_vkCreateImageView create_image_view{};
    PFN_vkDestroyImageView destroy_image_view{};
    PFN_vkCreateQueryPool create_query_pool{};
    PFN_vkDestroyQueryPool destroy_query_pool{};
    PFN_vkGetQueryPoolResults get_query_pool_results{};

    PFN_vkCmdBindPipeline cmd_bind_pipeline{};
    PFN_vkCmdBindDescriptorSets cmd_bind_descriptor_sets{};
    PFN_vkCmdPushConstants cmd_push_constants{};
    PFN_vkCmdDispatch cmd_dispatch{};
    PFN_vkCmdPipelineBarrier cmd_pipeline_barrier{};
    PFN_vkCmdCopyImage cmd_copy_image{};
    PFN_vkCmdBlitImage cmd_blit_image{};
    PFN_vkCmdResetQueryPool cmd_reset_query_pool{};
    PFN_vkCmdWriteTimestamp cmd_write_timestamp{};

    bool load(const VulkanNgxDispatch& ngx) noexcept {
        if (!ngx.device || !ngx.physical_device || !ngx.instance) return false;
        auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(ngx.vk_get_instance_proc_addr);
        auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(ngx.vk_get_device_proc_addr);
        if (!gipa) {
            if (const HMODULE loader = GetModuleHandleW(L"vulkan-1.dll")) {
                gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                    GetProcAddress(loader, "vkGetInstanceProcAddr"));
            }
        }
        if (!gipa) return false;
        if (!gdpa) {
            gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
                gipa(ngx.instance, "vkGetDeviceProcAddr"));
        }
        if (!gdpa) return false;

        auto get_mem = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            gipa(ngx.instance, "vkGetPhysicalDeviceMemoryProperties"));
        auto get_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
            gipa(ngx.instance, "vkGetPhysicalDeviceProperties"));
        if (!get_mem || !get_props) return false;

        instance = ngx.instance;
        physical_device = ngx.physical_device;
        device = ngx.device;
        get_mem(physical_device, &mem_props);
        VkPhysicalDeviceProperties props{};
        get_props(physical_device, &props);
        timestamp_period_ns = props.limits.timestampPeriod;
        timestamp_supported = (props.limits.timestampComputeAndGraphics == VK_TRUE && timestamp_period_ns > 0.0f);

        auto load_dev = [&](auto& fn, const char* name) -> bool {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(gdpa(device, name));
            return fn != nullptr;
        };

        return load_dev(create_shader_module, "vkCreateShaderModule") &&
               load_dev(destroy_shader_module, "vkDestroyShaderModule") &&
               load_dev(create_dsl, "vkCreateDescriptorSetLayout") &&
               load_dev(destroy_dsl, "vkDestroyDescriptorSetLayout") &&
               load_dev(create_pipeline_layout, "vkCreatePipelineLayout") &&
               load_dev(destroy_pipeline_layout, "vkDestroyPipelineLayout") &&
               load_dev(create_compute_pipelines, "vkCreateComputePipelines") &&
               load_dev(destroy_pipeline, "vkDestroyPipeline") &&
               load_dev(create_sampler, "vkCreateSampler") &&
               load_dev(destroy_sampler, "vkDestroySampler") &&
               load_dev(create_descriptor_pool, "vkCreateDescriptorPool") &&
               load_dev(destroy_descriptor_pool, "vkDestroyDescriptorPool") &&
               load_dev(alloc_descriptor_sets, "vkAllocateDescriptorSets") &&
               load_dev(update_descriptor_sets, "vkUpdateDescriptorSets") &&
               load_dev(create_image, "vkCreateImage") &&
               load_dev(destroy_image, "vkDestroyImage") &&
               load_dev(get_image_mem_req, "vkGetImageMemoryRequirements") &&
               load_dev(alloc_memory, "vkAllocateMemory") &&
               load_dev(free_memory, "vkFreeMemory") &&
               load_dev(bind_image_memory, "vkBindImageMemory") &&
               load_dev(create_image_view, "vkCreateImageView") &&
               load_dev(destroy_image_view, "vkDestroyImageView") &&
               load_dev(create_query_pool, "vkCreateQueryPool") &&
               load_dev(destroy_query_pool, "vkDestroyQueryPool") &&
               load_dev(get_query_pool_results, "vkGetQueryPoolResults") &&
               load_dev(cmd_bind_pipeline, "vkCmdBindPipeline") &&
               load_dev(cmd_bind_descriptor_sets, "vkCmdBindDescriptorSets") &&
               load_dev(cmd_push_constants, "vkCmdPushConstants") &&
               load_dev(cmd_dispatch, "vkCmdDispatch") &&
               load_dev(cmd_pipeline_barrier, "vkCmdPipelineBarrier") &&
               load_dev(cmd_copy_image, "vkCmdCopyImage") &&
               load_dev(cmd_blit_image, "vkCmdBlitImage") &&
               load_dev(cmd_reset_query_pool, "vkCmdResetQueryPool") &&
               load_dev(cmd_write_timestamp, "vkCmdWriteTimestamp");
    }

    [[nodiscard]] std::uint32_t find_device_local_memory(std::uint32_t type_bits) const noexcept {
        std::uint32_t fallback = UINT32_MAX;
        for (std::uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
            if ((type_bits & (1u << i)) == 0) continue;
            if ((mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
                return i;
            }
            if (fallback == UINT32_MAX) fallback = i;
        }
        return fallback;
    }
};

// ---- Vulkan format helpers --------------------------------------------------

[[nodiscard]] bool is_depth_vk_format(VkFormat fmt) noexcept {
    switch (fmt) {
    case VK_FORMAT_D16_UNORM:
    case VK_FORMAT_X8_D24_UNORM_PACK32:
    case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D16_UNORM_S8_UINT:
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] VkImageAspectFlags sampled_aspect_for_vk_format(VkFormat fmt) noexcept {
    return is_depth_vk_format(fmt) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
}

[[nodiscard]] VkImageAspectFlags barrier_aspect_for_vk_format(VkFormat fmt) noexcept {
    switch (fmt) {
    case VK_FORMAT_D16_UNORM_S8_UINT:
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    case VK_FORMAT_D16_UNORM:
    case VK_FORMAT_X8_D24_UNORM_PACK32:
    case VK_FORMAT_D32_SFLOAT:
        return VK_IMAGE_ASPECT_DEPTH_BIT;
    default:
        return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

// ---- Vulkan Scratch Image ---------------------------------------------------

struct VkScratchImage {
    VkImage image{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    VkImageView view{VK_NULL_HANDLE};
    VkFormat format{VK_FORMAT_UNDEFINED};
    std::uint32_t width{};
    std::uint32_t height{};
    VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
    NVSDK_NGX_Resource_VK ngx_res{};

    bool matches(std::uint32_t w, std::uint32_t h, VkFormat fmt) const noexcept {
        return image != VK_NULL_HANDLE && view != VK_NULL_HANDLE &&
               width == w && height == h && format == fmt;
    }

    bool ensure(
        const VkDispatch& vk,
        std::uint32_t w,
        std::uint32_t h,
        VkFormat fmt,
        bool ngx_read_write,
        std::vector<VkScratchImage>& retire_bag) noexcept {
        if (matches(w, h, fmt)) {
            ngx_res.ReadWrite = ngx_read_write;
            return true;
        }
        if (image != VK_NULL_HANDLE || view != VK_NULL_HANDLE || memory != VK_NULL_HANDLE) {
            retire_bag.push_back(*this);
            *this = {};
        }

        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = fmt;
        ici.extent = {w, h, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        if (vk.create_image(vk.device, &ici, nullptr, &image) != VK_SUCCESS) {
            *this = {};
            return false;
        }

        VkMemoryRequirements req{};
        vk.get_image_mem_req(vk.device, image, &req);
        const std::uint32_t mem_type = vk.find_device_local_memory(req.memoryTypeBits);
        if (mem_type == UINT32_MAX) {
            destroy(vk);
            return false;
        }

        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = mem_type;
        if (vk.alloc_memory(vk.device, &mai, nullptr, &memory) != VK_SUCCESS ||
            vk.bind_image_memory(vk.device, image, memory, 0) != VK_SUCCESS) {
            destroy(vk);
            return false;
        }

        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = fmt;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vk.create_image_view(vk.device, &vci, nullptr, &view) != VK_SUCCESS) {
            destroy(vk);
            return false;
        }

        width = w;
        height = h;
        format = fmt;
        layout = VK_IMAGE_LAYOUT_UNDEFINED;

        ngx_res = {};
        ngx_res.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
        ngx_res.ReadWrite = ngx_read_write;
        ngx_res.Resource.ImageViewInfo.ImageView = view;
        ngx_res.Resource.ImageViewInfo.Image = image;
        ngx_res.Resource.ImageViewInfo.SubresourceRange = vci.subresourceRange;
        ngx_res.Resource.ImageViewInfo.Format = fmt;
        ngx_res.Resource.ImageViewInfo.Width = w;
        ngx_res.Resource.ImageViewInfo.Height = h;
        return true;
    }

    void transition(
        const VkDispatch& vk,
        VkCommandBuffer cmd,
        VkImageLayout target,
        VkPipelineStageFlags src_stage,
        VkPipelineStageFlags dst_stage,
        VkAccessFlags src_access,
        VkAccessFlags dst_access) noexcept {
        if (image == VK_NULL_HANDLE) return;
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = (layout == VK_IMAGE_LAYOUT_UNDEFINED) ? 0u : src_access;
        b.dstAccessMask = dst_access;
        b.oldLayout = layout;
        b.newLayout = target;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk.cmd_pipeline_barrier(
            cmd,
            (layout == VK_IMAGE_LAYOUT_UNDEFINED) ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : src_stage,
            dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
        layout = target;
    }

    void destroy(const VkDispatch& vk) noexcept {
        if (view != VK_NULL_HANDLE) vk.destroy_image_view(vk.device, view, nullptr);
        if (image != VK_NULL_HANDLE) vk.destroy_image(vk.device, image, nullptr);
        if (memory != VK_NULL_HANDLE) vk.free_memory(vk.device, memory, nullptr);
        *this = {};
    }
};

// ---- Vulkan Retired Resources & Sub-Features --------------------------------

struct VkRetiredItem {
    std::uint64_t retire_after_eval{};
    ULONGLONG retire_after_ms{};
    NVSDK_NGX_Handle* ngx_handle{};
    VulkanNgxDispatch::ReleaseFn release_fn{};
    NVSDK_NGX_Parameter* ngx_params{};
    std::vector<VkScratchImage> images;
};

struct VkSubFeature {
    NVSDK_NGX_Handle* handle{};
    VulkanNgxDispatch::ReleaseFn release_fn{};
    NVSDK_NGX_Parameter* params{};

    std::uint32_t created_in_w{};
    std::uint32_t created_in_h{};
    std::uint32_t created_out_w{};
    std::uint32_t created_out_h{};
    int created_flags{};
    int created_perf_quality{};
    std::uint32_t created_preset{};
    bool created_is_rr{};
    bool needs_reset{true};

    VkScratchImage scratch_color;
    VkScratchImage scratch_depth;
    VkScratchImage scratch_mv;
    VkScratchImage scratch_bias;
    VkScratchImage scratch_output;
    std::array<VkScratchImage, kRrAuxCount> scratch_rr_aux;
    float cropped_view_to_clip[16]{};

    bool matches_contract(
        std::uint32_t in_w,
        std::uint32_t in_h,
        std::uint32_t out_w,
        std::uint32_t out_h,
        int flags,
        int perf_quality,
        std::uint32_t preset,
        bool is_rr) const noexcept {
        // Allow DRS render dims <= created_in dims without recreating the feature.
        return handle && params &&
               in_w <= created_in_w && in_h <= created_in_h &&
               in_w >= (created_in_w / 2u) && in_h >= (created_in_h / 2u) &&
               created_out_w == out_w && created_out_h == out_h &&
               created_flags == flags && created_perf_quality == perf_quality &&
               created_preset == preset && created_is_rr == is_rr;
    }

    void retire(std::vector<VkRetiredItem>& queue, std::uint64_t current_eval) noexcept {
        bool any_rr = false;
        for (const auto& aux : scratch_rr_aux) {
            if (aux.image != VK_NULL_HANDLE) { any_rr = true; break; }
        }
        if (!handle && !params &&
            scratch_color.image == VK_NULL_HANDLE && scratch_depth.image == VK_NULL_HANDLE &&
            scratch_mv.image == VK_NULL_HANDLE && scratch_bias.image == VK_NULL_HANDLE &&
            scratch_output.image == VK_NULL_HANDLE && !any_rr) {
            return;
        }
        VkRetiredItem item{};
        item.retire_after_eval = current_eval + kRetireDelayEvals;
        item.retire_after_ms = GetTickCount64() + 500u;
        item.ngx_handle = handle;
        item.release_fn = release_fn;
        item.ngx_params = params;
        auto push_img = [&](VkScratchImage& img) {
            if (img.image != VK_NULL_HANDLE || img.view != VK_NULL_HANDLE || img.memory != VK_NULL_HANDLE) {
                item.images.push_back(img);
                img = {};
            }
        };
        push_img(scratch_color);
        push_img(scratch_depth);
        push_img(scratch_mv);
        push_img(scratch_bias);
        push_img(scratch_output);
        for (auto& aux : scratch_rr_aux) push_img(aux);
        queue.push_back(std::move(item));

        handle = nullptr;
        release_fn = nullptr;
        params = nullptr;
        created_in_w = created_in_h = created_out_w = created_out_h = 0;
        created_flags = created_perf_quality = 0;
        created_preset = 0;
        created_is_rr = false;
        needs_reset = true;
    }
};

struct VkEyeLane {
    VkSubFeature center;
    VkSubFeature periph;
    LaneDebounceState debounce;
};

// ---- Vulkan Compute Pipelines, Descriptor Ring & Timing Pool ----------------

struct VkRingEntry {
    VkDescriptorSet pack_set{VK_NULL_HANDLE};
    VkDescriptorSet mv_set{VK_NULL_HANDLE};
    VkDescriptorSet periph_pack_set{VK_NULL_HANDLE};
    VkDescriptorSet periph_mv_set{VK_NULL_HANDLE};
    VkDescriptorSet composite_set{VK_NULL_HANDLE};
    std::array<VkImageView, 5> temp_views{};
};

struct VkTimingSlot {
    bool in_use{};
    bool ended{};
    bool is_baseline{};
};

struct VkDeviceContext {
    VkDispatch vk;
    bool initialized{};

    VkSampler linear_sampler{VK_NULL_HANDLE};
    VkDescriptorSetLayout pack_dsl{VK_NULL_HANDLE};
    VkPipelineLayout pack_layout{VK_NULL_HANDLE};
    VkPipeline pack_center_pipe{VK_NULL_HANDLE};
    VkPipeline pack_mv_full_pipe{VK_NULL_HANDLE};
    VkPipeline downsample_periph_pipe{VK_NULL_HANDLE};

    VkDescriptorSetLayout comp_dsl{VK_NULL_HANDLE};
    VkPipelineLayout comp_layout{VK_NULL_HANDLE};
    VkPipeline comp_rgba16f{VK_NULL_HANDLE};
    VkPipeline comp_r11g11b10f{VK_NULL_HANDLE};
    VkPipeline comp_rgba8{VK_NULL_HANDLE};
    VkPipeline comp_rgb10a2{VK_NULL_HANDLE};
    VkPipeline comp_rgba32f{VK_NULL_HANDLE};

    VkDescriptorPool desc_pool{VK_NULL_HANDLE};
    std::array<VkRingEntry, kVkRingSlots> ring{};
    std::uint32_t ring_cursor{};

    VkScratchImage dummy_img;

    VkQueryPool timing_pool{VK_NULL_HANDLE};
    std::array<VkTimingSlot, kTimingRingSlots> timing_slots{};
    std::uint32_t timing_cursor{};

    [[nodiscard]] bool timing_ready() const noexcept {
        return initialized && timing_pool != VK_NULL_HANDLE && vk.timestamp_supported;
    }

    [[nodiscard]] VkPipeline composite_pipeline_for(VkFormat fmt) const noexcept {
        switch (fmt) {
        case VK_FORMAT_R16G16B16A16_SFLOAT:      return comp_rgba16f;
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:  return comp_r11g11b10f;
        case VK_FORMAT_R8G8B8A8_UNORM:           return comp_rgba8;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return comp_rgb10a2;
        case VK_FORMAT_R32G32B32A32_SFLOAT:      return comp_rgba32f;
        default:                                 return VK_NULL_HANDLE;
        }
    }

    bool create_pipe(VkPipelineLayout layout, const std::uint32_t* spv, std::size_t bytes, VkPipeline& out) noexcept {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = bytes;
        smci.pCode = spv;
        VkShaderModule mod = VK_NULL_HANDLE;
        if (vk.create_shader_module(vk.device, &smci, nullptr, &mod) != VK_SUCCESS) return false;

        VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpci.stage.module = mod;
        cpci.stage.pName = "main";
        cpci.layout = layout;

        const VkResult r = vk.create_compute_pipelines(vk.device, VK_NULL_HANDLE, 1, &cpci, nullptr, &out);
        vk.destroy_shader_module(vk.device, mod, nullptr);
        return r == VK_SUCCESS && out != VK_NULL_HANDLE;
    }

    bool ensure(const VulkanNgxDispatch& ngx) noexcept {
        if (initialized && vk.device == ngx.device) return true;
        reset();
        if (!vk.load(ngx)) return false;

        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = VK_FILTER_LINEAR;
        sci.minFilter = VK_FILTER_LINEAR;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.maxLod = 1.0f;
        if (vk.create_sampler(vk.device, &sci, nullptr, &linear_sampler) != VK_SUCCESS) {
            reset();
            return false;
        }

        // Pack DSL: 4 sampled images (0..3), 4 storage images (4..7), 1 immutable sampler (8).
        std::array<VkDescriptorSetLayoutBinding, 9> pack_b{};
        for (std::uint32_t i = 0; i < 4; ++i) {
            pack_b[i] = {i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        for (std::uint32_t i = 0; i < 4; ++i) {
            pack_b[4 + i] = {4 + i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        pack_b[8] = {8, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, &linear_sampler};

        VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dslci.bindingCount = static_cast<std::uint32_t>(pack_b.size());
        dslci.pBindings = pack_b.data();
        if (vk.create_dsl(vk.device, &dslci, nullptr, &pack_dsl) != VK_SUCCESS) {
            reset();
            return false;
        }

        VkPushConstantRange pack_pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PackConstants)};
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        plci.setLayoutCount = 1;
        plci.pSetLayouts = &pack_dsl;
        plci.pushConstantRangeCount = 1;
        plci.pPushConstantRanges = &pack_pcr;
        if (vk.create_pipeline_layout(vk.device, &plci, nullptr, &pack_layout) != VK_SUCCESS) {
            reset();
            return false;
        }

        // Composite DSL: 2 sampled images (0..1), 1 storage image (2), 1 immutable sampler (3).
        std::array<VkDescriptorSetLayoutBinding, 4> comp_b{};
        comp_b[0] = {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        comp_b[1] = {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        comp_b[2] = {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        comp_b[3] = {3, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, &linear_sampler};

        dslci.bindingCount = static_cast<std::uint32_t>(comp_b.size());
        dslci.pBindings = comp_b.data();
        if (vk.create_dsl(vk.device, &dslci, nullptr, &comp_dsl) != VK_SUCCESS) {
            reset();
            return false;
        }

        VkPushConstantRange comp_pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(CompositeConstants)};
        plci.pSetLayouts = &comp_dsl;
        plci.pPushConstantRanges = &comp_pcr;
        if (vk.create_pipeline_layout(vk.device, &plci, nullptr, &comp_layout) != VK_SUCCESS) {
            reset();
            return false;
        }

        // Create all compute pipelines from embedded SPIR-V.
        if (!create_pipe(pack_layout, vk_shaders::kPackCenterSpv, sizeof(vk_shaders::kPackCenterSpv), pack_center_pipe) ||
            !create_pipe(pack_layout, vk_shaders::kPackMvFullSpv, sizeof(vk_shaders::kPackMvFullSpv), pack_mv_full_pipe) ||
            !create_pipe(pack_layout, vk_shaders::kDownsamplePeriphSpv, sizeof(vk_shaders::kDownsamplePeriphSpv), downsample_periph_pipe) ||
            !create_pipe(comp_layout, vk_shaders::kCompositeRgba16fSpv, sizeof(vk_shaders::kCompositeRgba16fSpv), comp_rgba16f) ||
            !create_pipe(comp_layout, vk_shaders::kCompositeR11g11b10fSpv, sizeof(vk_shaders::kCompositeR11g11b10fSpv), comp_r11g11b10f) ||
            !create_pipe(comp_layout, vk_shaders::kCompositeRgba8Spv, sizeof(vk_shaders::kCompositeRgba8Spv), comp_rgba8) ||
            !create_pipe(comp_layout, vk_shaders::kCompositeRgb10a2Spv, sizeof(vk_shaders::kCompositeRgb10a2Spv), comp_rgb10a2) ||
            !create_pipe(comp_layout, vk_shaders::kCompositeRgba32fSpv, sizeof(vk_shaders::kCompositeRgba32fSpv), comp_rgba32f)) {
            reset();
            return false;
        }

        // Pre-allocate ring descriptor sets (4 pack sets + 1 composite set per ring slot).
        const std::uint32_t total_sets = kVkRingSlots * 5u;
        std::array<VkDescriptorPoolSize, 3> sizes{{
            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kVkRingSlots * (4u * 4u + 2u)},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kVkRingSlots * (4u * 4u + 1u)},
            {VK_DESCRIPTOR_TYPE_SAMPLER, kVkRingSlots * 5u},
        }};
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpci.maxSets = total_sets;
        dpci.poolSizeCount = static_cast<std::uint32_t>(sizes.size());
        dpci.pPoolSizes = sizes.data();
        if (vk.create_descriptor_pool(vk.device, &dpci, nullptr, &desc_pool) != VK_SUCCESS) {
            reset();
            return false;
        }

        for (auto& entry : ring) {
            VkDescriptorSetLayout layouts[5]{pack_dsl, pack_dsl, pack_dsl, pack_dsl, comp_dsl};
            VkDescriptorSet sets[5]{};
            VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dsai.descriptorPool = desc_pool;
            dsai.descriptorSetCount = 5;
            dsai.pSetLayouts = layouts;
            if (vk.alloc_descriptor_sets(vk.device, &dsai, sets) != VK_SUCCESS) {
                reset();
                return false;
            }
            entry.pack_set = sets[0];
            entry.mv_set = sets[1];
            entry.periph_pack_set = sets[2];
            entry.periph_mv_set = sets[3];
            entry.composite_set = sets[4];
        }

        // 1x1 dummy image for optional unused bindings.
        std::vector<VkScratchImage> dummy_retire;
        if (!dummy_img.ensure(vk, 1, 1, VK_FORMAT_R32_SFLOAT, false, dummy_retire)) {
            reset();
            return false;
        }

        // Optional GPU timestamp query pool.
        if (vk.timestamp_supported) {
            VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qpci.queryCount = kTimingRingSlots * 2u;
            if (vk.create_query_pool(vk.device, &qpci, nullptr, &timing_pool) != VK_SUCCESS) {
                timing_pool = VK_NULL_HANDLE;
            }
        }

        initialized = true;
        return true;
    }

    VkRingEntry& acquire_ring_slot() noexcept {
        auto& entry = ring[ring_cursor];
        ring_cursor = (ring_cursor + 1u) % kVkRingSlots;
        for (auto& v : entry.temp_views) {
            if (v != VK_NULL_HANDLE) {
                vk.destroy_image_view(vk.device, v, nullptr);
                v = VK_NULL_HANDLE;
            }
        }
        return entry;
    }

    int begin_timing(VkCommandBuffer cmd, bool is_baseline) noexcept {
        if (!timing_ready() || cmd == VK_NULL_HANDLE) return -1;
        for (std::uint32_t i = 0; i < kTimingRingSlots; ++i) {
            const std::uint32_t idx = (timing_cursor + i) % kTimingRingSlots;
            auto& slot = timing_slots[idx];
            if (!slot.in_use) {
                slot.in_use = true;
                slot.ended = false;
                slot.is_baseline = is_baseline;
                timing_cursor = (idx + 1u) % kTimingRingSlots;
                vk.cmd_reset_query_pool(cmd, timing_pool, idx * 2u, 2u);
                vk.cmd_write_timestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, timing_pool, idx * 2u);
                return static_cast<int>(idx);
            }
        }
        return -1;
    }

    void end_timing(VkCommandBuffer cmd, int token) noexcept {
        if (!timing_ready() || cmd == VK_NULL_HANDLE || token < 0 ||
            token >= static_cast<int>(kTimingRingSlots)) {
            return;
        }
        auto& slot = timing_slots[static_cast<std::size_t>(token)];
        if (!slot.in_use || slot.ended) return;
        vk.cmd_write_timestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timing_pool,
            static_cast<std::uint32_t>(token) * 2u + 1u);
        slot.ended = true;
    }

    void harvest(P25TimingTracker& tracker) noexcept {
        if (!timing_ready()) return;
        for (std::uint32_t i = 0; i < kTimingRingSlots; ++i) {
            auto& slot = timing_slots[i];
            if (!slot.in_use || !slot.ended) continue;
            // {t0, avail0, t1, avail1}
            std::uint64_t data[4]{};
            const VkResult r = vk.get_query_pool_results(
                vk.device, timing_pool, i * 2u, 2u, sizeof(data), data, sizeof(std::uint64_t) * 2u,
                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            if (r == VK_NOT_READY) continue;
            if (r != VK_SUCCESS) {
                slot.in_use = false;
                slot.ended = false;
                continue;
            }
            if (data[1] == 0 || data[3] == 0) continue;
            slot.in_use = false;
            slot.ended = false;
            if (data[2] > data[0]) {
                const float ms = static_cast<float>(
                    static_cast<double>(data[2] - data[0]) * static_cast<double>(vk.timestamp_period_ns) * 1e-6);
                tracker.push_sample(slot.is_baseline, ms);
            }
        }
    }

    void reset() noexcept {
        if (vk.device != VK_NULL_HANDLE) {
            for (auto& entry : ring) {
                for (auto& v : entry.temp_views) {
                    if (v != VK_NULL_HANDLE && vk.destroy_image_view) {
                        vk.destroy_image_view(vk.device, v, nullptr);
                    }
                    v = VK_NULL_HANDLE;
                }
                entry.pack_set = entry.mv_set = entry.periph_pack_set =
                    entry.periph_mv_set = entry.composite_set = VK_NULL_HANDLE;
            }
            dummy_img.destroy(vk);
            if (timing_pool != VK_NULL_HANDLE && vk.destroy_query_pool) {
                vk.destroy_query_pool(vk.device, timing_pool, nullptr);
            }
            if (desc_pool != VK_NULL_HANDLE && vk.destroy_descriptor_pool) {
                vk.destroy_descriptor_pool(vk.device, desc_pool, nullptr);
            }
            auto destroy_pipe = [&](VkPipeline& p) {
                if (p != VK_NULL_HANDLE && vk.destroy_pipeline) vk.destroy_pipeline(vk.device, p, nullptr);
                p = VK_NULL_HANDLE;
            };
            destroy_pipe(pack_center_pipe);
            destroy_pipe(pack_mv_full_pipe);
            destroy_pipe(downsample_periph_pipe);
            destroy_pipe(comp_rgba16f);
            destroy_pipe(comp_r11g11b10f);
            destroy_pipe(comp_rgba8);
            destroy_pipe(comp_rgb10a2);
            destroy_pipe(comp_rgba32f);
            if (pack_layout != VK_NULL_HANDLE && vk.destroy_pipeline_layout) {
                vk.destroy_pipeline_layout(vk.device, pack_layout, nullptr);
            }
            if (comp_layout != VK_NULL_HANDLE && vk.destroy_pipeline_layout) {
                vk.destroy_pipeline_layout(vk.device, comp_layout, nullptr);
            }
            if (pack_dsl != VK_NULL_HANDLE && vk.destroy_dsl) {
                vk.destroy_dsl(vk.device, pack_dsl, nullptr);
            }
            if (comp_dsl != VK_NULL_HANDLE && vk.destroy_dsl) {
                vk.destroy_dsl(vk.device, comp_dsl, nullptr);
            }
            if (linear_sampler != VK_NULL_HANDLE && vk.destroy_sampler) {
                vk.destroy_sampler(vk.device, linear_sampler, nullptr);
            }
        }
        timing_pool = VK_NULL_HANDLE;
        desc_pool = VK_NULL_HANDLE;
        pack_layout = comp_layout = VK_NULL_HANDLE;
        pack_dsl = comp_dsl = VK_NULL_HANDLE;
        linear_sampler = VK_NULL_HANDLE;
        for (auto& slot : timing_slots) slot = {};
        timing_cursor = 0;
        ring_cursor = 0;
        vk = {};
        initialized = false;
    }
};

// ---- Engine State -----------------------------------------------------------

struct VkEngineState {
    std::mutex mutex;
    RuntimeConfig config{};
    NgxParamApi ngx_params{
        "NVSDK_NGX_VULKAN_GetCapabilityParameters",
        "NVSDK_NGX_VULKAN_AllocateParameters",
        "NVSDK_NGX_VULKAN_DestroyParameters"};
    VkDeviceContext dev_ctx;

    std::unordered_map<std::uint32_t, SourceFeatureInfo> source_features;
    std::unordered_map<std::uint64_t, VkEyeLane> lanes;
    std::unordered_map<std::uint32_t, common::HandleEyeBinding> handle_eye_assignment;
    int next_auto_eye{};
    std::uint32_t last_eye_assign_out_w{};
    std::uint32_t last_eye_assign_out_h{};
    bool sbs_input_atlas_seen{};
    std::vector<VkRetiredItem> retired;
    std::uint64_t eval_counter{};

    bool driver_override_checked{};
    bool driver_override{};

    P25TimingTracker timing;
    std::uint32_t passes_per_frame{1u};

    bool active{};
    bool fallback{};
    bool eye_tracking_active{};
    float gaze_u{0.5f};
    float gaze_v{0.5f};
    std::uint32_t eye_width{};
    std::uint32_t eye_height{};
    std::uint32_t center_width_px{};
    std::uint32_t center_height_px{};
    std::uint32_t periph_width_px{};
    std::uint32_t periph_height_px{};
    std::string message;

    FoveatedDiagLog diag;
};

VkEngineState& engine() {
    static auto* s = new VkEngineState();
    return *s;
}

void collect_retired(VkEngineState& s, bool force_all = false) noexcept {
    const ULONGLONG now_ms = GetTickCount64();
    auto it = s.retired.begin();
    while (it != s.retired.end()) {
        const bool time_ready = it->retire_after_ms != 0 && now_ms >= it->retire_after_ms;
        if (force_all || s.eval_counter >= it->retire_after_eval || time_ready) {
            if (it->ngx_handle && it->release_fn) {
                static_cast<void>(it->release_fn(it->ngx_handle));
            }
            if (it->ngx_params) {
                s.ngx_params.release(it->ngx_params);
            }
            if (s.dev_ctx.initialized) {
                for (auto& img : it->images) img.destroy(s.dev_ctx.vk);
            }
            it->images.clear();
            it = s.retired.erase(it);
        } else {
            ++it;
        }
    }
}

void set_fallback_status(VkEngineState& s, const char* reason) noexcept {
    s.fallback = true;
    s.active = false;
    s.message = reason ? reason : "Fallback to original Vulkan DLSS";
    s.diag.log(kVkDiagLogFile, "fallback", s.eval_counter);
}

const NVSDK_NGX_Resource_VK* get_vk_resource(const NVSDK_NGX_Parameter* p, const char* name) noexcept {
    void* ptr = nullptr;
    if (!p || NVSDK_NGX_FAILED(p->Get(name, &ptr)) || !ptr) return nullptr;
    const auto* res = static_cast<const NVSDK_NGX_Resource_VK*>(ptr);
    if (res->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW) return nullptr;
    if (res->Resource.ImageViewInfo.Image == VK_NULL_HANDLE ||
        res->Resource.ImageViewInfo.ImageView == VK_NULL_HANDLE ||
        res->Resource.ImageViewInfo.Width == 0 ||
        res->Resource.ImageViewInfo.Height == 0) {
        return nullptr;
    }
    return res;
}

bool create_2d_view_for_game(
    const VkDispatch& vk,
    const NVSDK_NGX_ImageViewInfo_VK& info,
    VkImageView& out) noexcept {
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = info.Image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = info.Format;
    vci.subresourceRange.aspectMask = sampled_aspect_for_vk_format(info.Format);
    vci.subresourceRange.baseMipLevel = info.SubresourceRange.baseMipLevel;
    vci.subresourceRange.levelCount = 1;
    vci.subresourceRange.baseArrayLayer = info.SubresourceRange.baseArrayLayer;
    vci.subresourceRange.layerCount = 1;
    return vk.create_image_view(vk.device, &vci, nullptr, &out) == VK_SUCCESS && out != VK_NULL_HANDLE;
}

bool ensure_subfeature(
    VkEngineState& s,
    VkCommandBuffer cmd,
    const VulkanNgxDispatch& ngx,
    VkSubFeature& sub,
    std::uint32_t in_w,
    std::uint32_t in_h,
    std::uint32_t out_w,
    std::uint32_t out_h,
    int flags,
    int perf_quality,
    std::uint32_t ngx_preset,
    bool need_input_scratch,
    bool mv_low_res,
    bool need_bias_scratch,
    const SourceFeatureInfo& meta,
    bool* out_created = nullptr) noexcept {
    if (!sub.matches_contract(in_w, in_h, out_w, out_h, flags, perf_quality, ngx_preset, meta.is_ray_reconstruction)) {
        if (out_created) *out_created = true;
        sub.retire(s.retired, s.eval_counter);

        NVSDK_NGX_Parameter* params = s.ngx_params.allocate();
        if (!params) return false;

        params->Set(NVSDK_NGX_Parameter_Width, in_w);
        params->Set(NVSDK_NGX_Parameter_Height, in_h);
        params->Set(NVSDK_NGX_Parameter_OutWidth, out_w);
        params->Set(NVSDK_NGX_Parameter_OutHeight, out_h);
        params->Set(NVSDK_NGX_Parameter_PerfQualityValue, perf_quality);
        params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
        params->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);
        if (meta.is_ray_reconstruction) {
            copy_rr_create_params(params, meta);
            apply_rr_preset_hints(params, ngx_preset);
        } else {
            apply_preset_hints(params, ngx_preset);
        }

        NVSDK_NGX_Handle* created = nullptr;
        const int feat_type = meta.is_ray_reconstruction
            ? static_cast<int>(NVSDK_NGX_Feature_RayReconstruction)
            : static_cast<int>(NVSDK_NGX_Feature_SuperSampling);
        const int res = ngx.create1
            ? ngx.create1(ngx.device, cmd, feat_type, params, &created)
            : (ngx.create ? ngx.create(cmd, feat_type, params, &created) : NVSDK_NGX_Result_Fail);
        if (NVSDK_NGX_FAILED(res) || !created) {
            s.diag.log(kVkDiagLogFile, "subfeature_create_failed", static_cast<std::uint32_t>(res),
                (std::uint64_t(in_w) << 32) | in_h, (std::uint64_t(out_w) << 32) | out_h);
            s.ngx_params.release(params);
            return false;
        }
        sub.handle = created;
        sub.release_fn = ngx.release;
        sub.params = params;
        sub.created_in_w = in_w;
        sub.created_in_h = in_h;
        sub.created_out_w = out_w;
        sub.created_out_h = out_h;
        sub.created_flags = flags;
        sub.created_perf_quality = perf_quality;
        sub.created_preset = ngx_preset;
        sub.created_is_rr = meta.is_ray_reconstruction;
        sub.needs_reset = true;
        s.diag.log(kVkDiagLogFile, "subfeature_created", ngx_preset,
            (std::uint64_t(in_w) << 32) | in_h, (std::uint64_t(out_w) << 32) | out_h);
    }

    std::vector<VkScratchImage> retire_bag;
    if (!sub.scratch_output.ensure(s.dev_ctx.vk, out_w, out_h, VK_FORMAT_R16G16B16A16_SFLOAT, true, retire_bag)) {
        return false;
    }
    if (need_input_scratch) {
        const std::uint32_t mv_w = mv_low_res ? in_w : out_w;
        const std::uint32_t mv_h = mv_low_res ? in_h : out_h;
        if (!sub.scratch_color.ensure(s.dev_ctx.vk, in_w, in_h, VK_FORMAT_R16G16B16A16_SFLOAT, false, retire_bag) ||
            !sub.scratch_depth.ensure(s.dev_ctx.vk, in_w, in_h, VK_FORMAT_R32_SFLOAT, false, retire_bag) ||
            !sub.scratch_mv.ensure(s.dev_ctx.vk, mv_w, mv_h, VK_FORMAT_R32G32_SFLOAT, false, retire_bag)) {
            return false;
        }
        if (need_bias_scratch) {
            if (!sub.scratch_bias.ensure(s.dev_ctx.vk, in_w, in_h, VK_FORMAT_R32_SFLOAT, false, retire_bag)) {
                return false;
            }
        }
    }
    if (!retire_bag.empty()) {
        VkRetiredItem item{};
        item.retire_after_eval = s.eval_counter + kRetireDelayEvals;
        item.retire_after_ms = GetTickCount64() + 500u;
        item.images = std::move(retire_bag);
        s.retired.push_back(std::move(item));
    }
    return true;
}

void write_pack_descriptors(
    const VkDispatch& vk,
    VkDescriptorSet set,
    VkImageView src_c, VkImageLayout src_c_layout,
    VkImageView src_d, VkImageLayout src_d_layout,
    VkImageView src_m, VkImageLayout src_m_layout,
    VkImageView src_b, VkImageLayout src_b_layout,
    VkImageView dst_c,
    VkImageView dst_d,
    VkImageView dst_m,
    VkImageView dst_b,
    VkImageView dummy_view) noexcept {
    VkDescriptorImageInfo infos[8]{
        {VK_NULL_HANDLE, src_c != VK_NULL_HANDLE ? src_c : dummy_view, src_c != VK_NULL_HANDLE ? src_c_layout : VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, src_d != VK_NULL_HANDLE ? src_d : dummy_view, src_d != VK_NULL_HANDLE ? src_d_layout : VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, src_m != VK_NULL_HANDLE ? src_m : dummy_view, src_m != VK_NULL_HANDLE ? src_m_layout : VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, src_b != VK_NULL_HANDLE ? src_b : dummy_view, src_b != VK_NULL_HANDLE ? src_b_layout : VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, dst_c != VK_NULL_HANDLE ? dst_c : dummy_view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, dst_d != VK_NULL_HANDLE ? dst_d : dummy_view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, dst_m != VK_NULL_HANDLE ? dst_m : dummy_view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, dst_b != VK_NULL_HANDLE ? dst_b : dummy_view, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet writes[8]{};
    for (std::uint32_t i = 0; i < 8; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = (i < 4) ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[i].pImageInfo = &infos[i];
    }
    vk.update_descriptor_sets(vk.device, 8, writes, 0, nullptr);
}

void write_composite_descriptors(
    const VkDispatch& vk,
    VkDescriptorSet set,
    VkImageView periph_view, VkImageLayout periph_layout,
    VkImageView center_view, VkImageLayout center_layout,
    VkImageView out_view) noexcept {
    VkDescriptorImageInfo infos[3]{
        {VK_NULL_HANDLE, periph_view, periph_layout},
        {VK_NULL_HANDLE, center_view, center_layout},
        {VK_NULL_HANDLE, out_view, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet writes[3]{};
    for (std::uint32_t i = 0; i < 3; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = (i < 2) ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[i].pImageInfo = &infos[i];
    }
    vk.update_descriptor_sets(vk.device, 3, writes, 0, nullptr);
}

} // namespace

void vulkan_configure(const RuntimeConfig* config) noexcept {
    if (!config || config->size < sizeof(RuntimeConfig)) return;
    try {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        const bool was_enabled = s.config.enabled;
        const bool mode_changed = (s.config.mode != config->mode) || (s.config.swap_eyes != config->swap_eyes);
        const bool diag_changed = (s.config.diagnostics != config->diagnostics);
        s.config = *config;
        s.diag.enabled = config->diagnostics;
        if (diag_changed && !config->diagnostics) {
            s.diag.close();
        }
        if (was_enabled && !config->enabled) {
            s.active = false;
            s.fallback = false;
            s.eye_tracking_active = false;
            s.message.clear();
            for (auto& [k, lane] : s.lanes) {
                lane.center.retire(s.retired, s.eval_counter);
                lane.periph.retire(s.retired, s.eval_counter);
            }
            s.lanes.clear();
        } else if (mode_changed) {
            for (auto& [k, lane] : s.lanes) {
                lane.debounce.gaze_filter = GazeFilterState{};
                lane.debounce.has_prev_layout = false;
            }
        }
    } catch (...) {
    }
}

void vulkan_query_status(RuntimeTelemetry* out) noexcept {
    if (!out || out->size < sizeof(RuntimeTelemetry)) return;
    try {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        if (!s.retired.empty()) collect_retired(s, false);
        out->layer_loaded = true;
        out->active = s.active;
        out->fallback = s.fallback;
        out->driver_override = s.driver_override;
        out->eye_tracking_active = s.eye_tracking_active;
        out->gaze_u = s.gaze_u;
        out->gaze_v = s.gaze_v;
        out->eye_width = s.eye_width;
        out->eye_height = s.eye_height;
        out->center_width_px = s.center_width_px;
        out->center_height_px = s.center_height_px;
        out->periph_width_px = s.periph_width_px;
        out->periph_height_px = s.periph_height_px;
        out->evaluations = s.eval_counter;
        out->baseline_valid = s.timing.baseline_valid;
        out->gpu_timing_valid = s.timing.baseline_valid && s.timing.foveated_valid;
        out->dlss_baseline_ms = s.timing.baseline_ms;
        out->dlss_foveated_ms = s.timing.foveated_ms;
        out->passes_per_frame = s.passes_per_frame;
        out->dlss_eval_interval_ms = s.timing.eval_interval_ms;
        std::memset(out->message, 0, sizeof(out->message));
        if (!s.message.empty()) {
            std::strncpy(out->message, s.message.c_str(), sizeof(out->message) - 1);
        }
    } catch (...) {
    }
}

void vulkan_on_create(const SourceFeatureInfo* info) noexcept {
    if (!info || info->handle_id == 0) return;
    try {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        s.source_features[info->handle_id] = *info;
        s.diag.log(kVkDiagLogFile, "on_create", info->handle_id,
            (std::uint64_t(info->width) << 32) | info->height,
            (std::uint64_t(info->out_width) << 32) | info->out_height);
    } catch (...) {
    }
}

void vulkan_on_release(std::uint32_t handle_id) noexcept {
    if (handle_id == 0) return;
    try {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        s.source_features.erase(handle_id);
        s.handle_eye_assignment.erase(handle_id);
        for (int eye = 0; eye < 2; ++eye) {
            const std::uint64_t key = (static_cast<std::uint64_t>(handle_id) << 2) | static_cast<std::uint64_t>(eye);
            if (const auto it = s.lanes.find(key); it != s.lanes.end()) {
                it->second.center.retire(s.retired, s.eval_counter);
                it->second.periph.retire(s.retired, s.eval_counter);
                s.lanes.erase(it);
            }
        }
        s.diag.log(kVkDiagLogFile, "on_release", handle_id);
    } catch (...) {
    }
}

int vulkan_begin_baseline_timing(
    VkCommandBuffer_T* cmd_raw,
    const SourceFeatureInfo* info,
    const NVSDK_NGX_Parameter* caller_params,
    const VulkanNgxDispatch* ngx) noexcept {
    if (!cmd_raw || !caller_params || !ngx) return -1;
    try {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        if (!s.dev_ctx.ensure(*ngx) || !s.dev_ctx.timing_ready()) return -1;

        s.timing.record_eval_interval();
        s.dev_ctx.harvest(s.timing);

        const auto* color_res = get_vk_resource(caller_params, NVSDK_NGX_Parameter_Color);
        const auto* out_res = get_vk_resource(caller_params, NVSDK_NGX_Parameter_Output);
        if (!color_res || !out_res) return -1;

        std::uint32_t render_w = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, 0u);
        std::uint32_t render_h = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, 0u);
        if (!render_w) render_w = (info && info->width) ? info->width : color_res->Resource.ImageViewInfo.Width;
        if (!render_h) render_h = (info && info->height) ? info->height : color_res->Resource.ImageViewInfo.Height;
        const std::uint32_t out_w = (info && info->out_width) ? info->out_width : out_res->Resource.ImageViewInfo.Width;
        const std::uint32_t out_h = (info && info->out_height) ? info->out_height : out_res->Resource.ImageViewInfo.Height;

        s.timing.ensure_resolution(render_w, render_h, out_w, out_h);
        const bool is_sbs = (out_w >= out_h * 2u) && ((out_w % 2u) == 0u) &&
                            (render_w >= render_h * 2u) && ((render_w % 2u) == 0u);
        s.passes_per_frame = ((info && info->luke_detected) || is_sbs) ? 1u : 2u;

        const int tok = s.dev_ctx.begin_timing(static_cast<VkCommandBuffer>(cmd_raw), true);
        if (tok >= 0) ++s.timing.baseline_queued;
        return tok;
    } catch (...) {
        return -1;
    }
}

void vulkan_end_baseline_timing(
    VkCommandBuffer_T* cmd_raw,
    int slot_token) noexcept {
    if (!cmd_raw || slot_token < 0) return;
    try {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        s.dev_ctx.end_timing(static_cast<VkCommandBuffer>(cmd_raw), slot_token);
    } catch (...) {
    }
}

bool vulkan_evaluate(
    VkCommandBuffer_T* cmd_raw,
    const SourceFeatureInfo* info,
    const NVSDK_NGX_Parameter* caller_params,
    const VulkanNgxDispatch* ngx,
    int* out_ngx_result) noexcept {
    if (!cmd_raw || !caller_params || !ngx || (!ngx->create && !ngx->create1) ||
        !ngx->evaluate || !ngx->release) {
        return false;
    }
    const auto cmd = static_cast<VkCommandBuffer>(cmd_raw);
    try {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        if (!s.retired.empty()) collect_retired(s, false);
        if (!s.config.enabled) {
            s.active = false;
            return false;
        }
        ++s.eval_counter;
        collect_retired(s, false);

        if (!s.driver_override_checked) {
            s.driver_override_checked = true;
            s.driver_override = detect_driver_dlss_sr_override_cached();
        }

        if (!s.dev_ctx.ensure(*ngx)) {
            set_fallback_status(s, "Fallback: Vulkan compute pipeline init failed");
            return false;
        }
        if (!s.ngx_params.resolve()) {
            set_fallback_status(s, "Fallback: _nvngx Vulkan parameter allocator unavailable");
            return false;
        }

        SourceFeatureInfo meta{};
        if (info) meta = *info;
        if (meta.handle_id != 0) {
            if (const auto it = s.source_features.find(meta.handle_id); it != s.source_features.end()) {
                if (!meta.flags_known && it->second.flags_known) {
                    meta.create_flags = it->second.create_flags;
                    meta.flags_known = true;
                }
                if (!meta.width) meta.width = it->second.width;
                if (!meta.height) meta.height = it->second.height;
                if (!meta.out_width) meta.out_width = it->second.out_width;
                if (!meta.out_height) meta.out_height = it->second.out_height;
                if (!meta.perf_quality_known && it->second.perf_quality_known) {
                    meta.perf_quality = it->second.perf_quality;
                    meta.perf_quality_known = true;
                }
                if (!meta.is_ray_reconstruction && it->second.is_ray_reconstruction) {
                    meta.is_ray_reconstruction = true;
                }
                if (!meta.rr_params_known && it->second.rr_params_known) {
                    meta.rr_denoise_mode = it->second.rr_denoise_mode;
                    meta.rr_roughness_mode = it->second.rr_roughness_mode;
                    meta.rr_use_hw_depth = it->second.rr_use_hw_depth;
                    meta.rr_params_known = true;
                }
            }
        }
        if (meta.is_ray_reconstruction &&
            get_vk_resource(caller_params, NVSDK_NGX_Parameter_DLSSD_OutputAlpha) != nullptr) {
            set_fallback_status(s, "Fallback: Vulkan RR OutputAlpha pass not foveated");
            return false;
        }

        const auto* color_res = get_vk_resource(caller_params, NVSDK_NGX_Parameter_Color);
        const auto* depth_res = get_vk_resource(caller_params, NVSDK_NGX_Parameter_Depth);
        const auto* mv_res = get_vk_resource(caller_params, NVSDK_NGX_Parameter_MotionVectors);
        const auto* out_res = get_vk_resource(caller_params, NVSDK_NGX_Parameter_Output);
        const auto* bias_res = get_vk_resource(caller_params, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask);
        if (!color_res || !depth_res || !mv_res || !out_res || !out_res->ReadWrite) {
            set_fallback_status(s, "Fallback: missing Vulkan Color/Depth/MV/Output image");
            return false;
        }

        const auto& c_info = color_res->Resource.ImageViewInfo;
        const auto& d_info = depth_res->Resource.ImageViewInfo;
        const auto& m_info = mv_res->Resource.ImageViewInfo;
        const auto& o_info = out_res->Resource.ImageViewInfo;
        const VkPipeline comp_pipe = s.dev_ctx.composite_pipeline_for(o_info.Format);
        if (comp_pipe == VK_NULL_HANDLE) {
            set_fallback_status(s, "Fallback: unsupported Vulkan DLSS output VkFormat");
            return false;
        }

        const std::uint32_t c_sub_x = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, 0u);
        const std::uint32_t c_sub_y = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, 0u);
        const std::uint32_t d_sub_x = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, 0u);
        const std::uint32_t d_sub_y = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, 0u);
        const std::uint32_t m_sub_x = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, 0u);
        const std::uint32_t m_sub_y = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, 0u);
        const std::uint32_t b_sub_x = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_X, 0u);
        const std::uint32_t b_sub_y = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_Y, 0u);
        const std::uint32_t o_sub_x = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, 0u);
        const std::uint32_t o_sub_y = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, 0u);

        std::uint32_t render_w = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, 0u);
        std::uint32_t render_h = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, 0u);
        if (!render_w) render_w = meta.width ? meta.width : c_info.Width;
        if (!render_h) render_h = meta.height ? meta.height : c_info.Height;

        const std::uint32_t out_w = meta.out_width ? meta.out_width : o_info.Width;
        const std::uint32_t out_h = meta.out_height ? meta.out_height : o_info.Height;

        if (c_sub_x + render_w > c_info.Width || c_sub_y + render_h > c_info.Height ||
            o_sub_x + out_w > o_info.Width || o_sub_y + out_h > o_info.Height ||
            render_w < 128u || render_h < 128u || out_w < 128u || out_h < 128u) {
            set_fallback_status(s, "Fallback: Vulkan DLSS dimensions out of supported range");
            return false;
        }

        const bool is_sbs = (out_w >= out_h * 2u) && ((out_w % 2u) == 0u) &&
                            (render_w >= render_h * 2u) && ((render_w % 2u) == 0u);
        const int eye_count = is_sbs ? 2 : 1;

        const auto xr_geom = current_xr_eye_geometry();
        const int create_flags = meta.flags_known
            ? meta.create_flags
            : (NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_IsHDR);
        const int perf_quality = meta.perf_quality_known
            ? meta.perf_quality
            : infer_perf_quality(is_sbs ? (render_w / 2u) : render_w, is_sbs ? (out_w / 2u) : out_w);
        const bool mv_low_res = (create_flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) != 0;

        int single_eye_slot = 0;
        if (!is_sbs) {
            if (out_w != s.last_eye_assign_out_w || out_h != s.last_eye_assign_out_h) {
                s.last_eye_assign_out_w = out_w;
                s.last_eye_assign_out_h = out_h;
                s.next_auto_eye = 0;
                s.sbs_input_atlas_seen = false;
            }
            const bool is_right_subrect = subrects_indicate_right_eye(
                o_sub_x, out_w, c_sub_x, render_w, d_sub_x, m_sub_x, mv_low_res ? render_w : out_w);
            if (is_right_subrect) s.sbs_input_atlas_seen = true;
            const int proj_eye = common::infer_eye_from_ngx_params(caller_params, xr_geom);
            int explicit_eye = -1;
            std::uint64_t bind_source = 0u;
            if (proj_eye == 0 || proj_eye == 1) {
                explicit_eye = proj_eye;
                bind_source = 3u;
            } else if (meta.eye_hint == 0 || meta.eye_hint == 1) {
                explicit_eye = meta.eye_hint;
                bind_source = 1u;
            } else if (is_right_subrect) {
                explicit_eye = 1;
                bind_source = 2u;
            } else if (s.sbs_input_atlas_seen) {
                explicit_eye = 0;
                bind_source = 2u;
            }
            if (explicit_eye >= 0) {
                single_eye_slot = explicit_eye;
                auto& binding = s.handle_eye_assignment[meta.handle_id];
                const bool was_auto_only = !binding.explicit_seen && binding.logged_mask == 0u;
                if (was_auto_only && binding.last_eye != single_eye_slot) {
                    const std::uint64_t old_key =
                        (static_cast<std::uint64_t>(meta.handle_id) << 2) | static_cast<std::uint64_t>(binding.last_eye);
                    const std::uint64_t new_key =
                        (static_cast<std::uint64_t>(meta.handle_id) << 2) | static_cast<std::uint64_t>(single_eye_slot);
                    if (s.lanes.find(new_key) == s.lanes.end()) {
                        if (auto lit = s.lanes.find(old_key); lit != s.lanes.end()) {
                            VkEyeLane moved = std::move(lit->second);
                            moved.debounce.has_prev_layout = false;
                            moved.center.needs_reset = true;
                            moved.periph.needs_reset = true;
                            s.lanes.erase(lit);
                            s.lanes.emplace(new_key, std::move(moved));
                        }
                    }
                }
                binding.last_eye = single_eye_slot;
                binding.explicit_seen = true;
                binding.out_w = out_w;
                binding.out_h = out_h;
                const std::uint8_t bit = static_cast<std::uint8_t>(1u << single_eye_slot);
                if ((binding.logged_mask & bit) == 0u) {
                    binding.logged_mask |= bit;
                    s.diag.log(kVkDiagLogFile, "eye_hint_bound", meta.handle_id,
                        static_cast<std::uint64_t>(single_eye_slot), bind_source);
                }
            } else {
                auto it = s.handle_eye_assignment.find(meta.handle_id);
                if (it == s.handle_eye_assignment.end()) {
                    // When both stereo eyes lack an explicit eye hint and the higher
                    // handle_id (Right eye) is evaluated before the lower handle_id
                    // (Left eye) on the first frame, swap the earlier auto-only
                    // assignment to eye 1 so creation order maps lower -> Left (0),
                    // higher -> Right (1).
                    std::uint32_t swap_other_id = 0u;
                    bool eye1_occupied = false;
                    for (const auto& [other_id, ob] : s.handle_eye_assignment) {
                        if (other_id == meta.handle_id) continue;
                        if (ob.out_w != out_w || ob.out_h != out_h) continue;
                        if (ob.last_eye == 1) {
                            eye1_occupied = true;
                        } else if (ob.last_eye == 0 && !ob.explicit_seen && other_id > meta.handle_id) {
                            swap_other_id = other_id;
                        }
                    }
                    if (swap_other_id != 0u && !eye1_occupied) {
                        auto& other_binding = s.handle_eye_assignment[swap_other_id];
                        const std::uint64_t old_key =
                            (static_cast<std::uint64_t>(swap_other_id) << 2) | 0ull;
                        const std::uint64_t new_key =
                            (static_cast<std::uint64_t>(swap_other_id) << 2) | 1ull;
                        if (s.lanes.find(new_key) == s.lanes.end()) {
                            if (auto lit = s.lanes.find(old_key); lit != s.lanes.end()) {
                                VkEyeLane moved = std::move(lit->second);
                                moved.debounce.has_prev_layout = false;
                                moved.center.needs_reset = true;
                                moved.periph.needs_reset = true;
                                s.lanes.erase(lit);
                                s.lanes.emplace(new_key, std::move(moved));
                            }
                        }
                        other_binding.last_eye = 1;
                        s.diag.log(kVkDiagLogFile, "eye_hint_bound", swap_other_id, 1u, 4u);
                        single_eye_slot = 0;
                        s.next_auto_eye = 1;
                    } else {
                        single_eye_slot = common::pick_auto_eye_slot(
                            s.handle_eye_assignment, meta.handle_id, out_w, out_h, s.next_auto_eye);
                    }
                    s.handle_eye_assignment[meta.handle_id] =
                        common::HandleEyeBinding{single_eye_slot, false, 0u, out_w, out_h};
                    s.diag.log(kVkDiagLogFile, "eye_hint_bound", meta.handle_id,
                        static_cast<std::uint64_t>(single_eye_slot), 0u);
                } else {
                    it->second.out_w = out_w;
                    it->second.out_h = out_h;
                    single_eye_slot = it->second.last_eye;
                }
            }
        }
        const float mv_scale_x = get_or<float>(caller_params, NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
        const float mv_scale_y = get_or<float>(caller_params, NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);
        const bool has_bias = (bias_res != nullptr);

        const ULONGLONG now_ms = GetTickCount64();
        s.timing.record_eval_interval();
        s.dev_ctx.harvest(s.timing);
        s.timing.ensure_resolution(render_w, render_h, out_w, out_h);
        s.passes_per_frame = (meta.luke_detected || is_sbs) ? 1u : 2u;

        // Auto-calibrate 8 baseline frames on first enable or resolution change.
        if (s.dev_ctx.timing_ready() && !s.timing.baseline_valid &&
            s.timing.baseline_queued < 8u && s.timing.baseline_calibrate_attempts < 20u) {
            ++s.timing.baseline_calibrate_attempts;
            s.fallback = false;
            s.message = "Measuring baseline Vulkan DLSS GPU time...";
            return false;
        }

        struct EyePassPrep {
            int eye_idx{};
            VkEyeLane* lane{};
            ResolvedEyePlan plan{};
            bool run_periph_dlss{};
            bool periph_needs_pack{};
        };
        EyePassPrep preps[2]{};
        bool any_created_or_reset = (get_or<int>(caller_params, NVSDK_NGX_Parameter_Reset, 0) != 0);

        // Phase A: resolve geometry & ensure sub-features BEFORE GPU timer starts.
        for (int pass = 0; pass < eye_count; ++pass) {
            const int eye_idx = is_sbs ? pass : single_eye_slot;
            const std::uint64_t lane_key =
                (static_cast<std::uint64_t>(meta.handle_id) << 2) | static_cast<std::uint64_t>(eye_idx);
            VkEyeLane& lane = s.lanes[lane_key];

            const bool caller_reset = (get_or<int>(caller_params, NVSDK_NGX_Parameter_Reset, 0) != 0);
            ResolvedEyePlan plan = resolve_eye_plan(
                lane.debounce, s.config, meta, xr_geom,
                c_sub_x, c_sub_y, render_w, render_h,
                o_sub_x, o_sub_y, out_w, out_h,
                eye_idx, eye_count,
                mv_scale_x, mv_scale_y,
                caller_reset || lane.center.needs_reset, now_ms);
            if (plan.committed_rebuilt) s.timing.reset_foveated();
            if (!plan.layout.valid) {
                set_fallback_status(s, "Fallback: invalid Vulkan foveated crop geometry");
                return false;
            }
            if (pass == 0) {
                s.eye_tracking_active = plan.eye_tracking_active;
                s.gaze_u = plan.gaze_u;
                s.gaze_v = plan.gaze_v;
            }

            const std::uint32_t center_ngx_preset = meta.is_ray_reconstruction
                ? rr_center_preset_to_ngx(lane.debounce.committed_center_preset)
                : center_preset_to_ngx(lane.debounce.committed_center_preset);
            const std::uint32_t periph_ngx_preset = meta.is_ray_reconstruction
                ? rr_periphery_preset_to_ngx(lane.debounce.committed_periph_preset)
                : periphery_preset_to_ngx(lane.debounce.committed_periph_preset);
            const bool run_periph_dlss = (lane.debounce.committed_periph_preset > 0);
            const bool periph_needs_pack =
                run_periph_dlss &&
                (lane.debounce.committed_periph_scale < 100 || is_sbs ||
                 c_sub_x != 0u || c_sub_y != 0u || d_sub_x != 0u || d_sub_y != 0u ||
                 m_sub_x != 0u || m_sub_y != 0u);

            bool center_created = false;
            if (!ensure_subfeature(
                    s, cmd, *ngx, lane.center,
                    plan.layout.center_render_w, plan.layout.center_render_h,
                    plan.layout.center_out_w, plan.layout.center_out_h,
                    create_flags, perf_quality, center_ngx_preset,
                    true, mv_low_res, has_bias, meta, &center_created)) {
                set_fallback_status(s, meta.is_ray_reconstruction
                    ? "Fallback: Vulkan center DLSS RR sub-feature creation failed"
                    : "Fallback: Vulkan center DLSS sub-feature creation failed");
                return false;
            }
            if (center_created) lane.debounce.has_prev_layout = false;
            if (center_created || lane.center.needs_reset) any_created_or_reset = true;

            if (run_periph_dlss) {
                bool periph_created = false;
                if (!ensure_subfeature(
                        s, cmd, *ngx, lane.periph,
                        plan.layout.periph_render_w, plan.layout.periph_render_h,
                        plan.layout.periph_out_w, plan.layout.periph_out_h,
                        create_flags, perf_quality, periph_ngx_preset,
                        periph_needs_pack, mv_low_res, has_bias && periph_needs_pack, meta, &periph_created)) {
                    set_fallback_status(s, meta.is_ray_reconstruction
                        ? "Fallback: Vulkan periphery DLSS RR sub-feature creation failed"
                        : "Fallback: Vulkan periphery DLSS sub-feature creation failed");
                    return false;
                }
                if (periph_created || lane.periph.needs_reset) any_created_or_reset = true;
            } else if (lane.periph.handle || lane.periph.scratch_output.image != VK_NULL_HANDLE) {
                lane.periph.retire(s.retired, s.eval_counter);
            }

            preps[pass] = {eye_idx, &lane, plan, run_periph_dlss, periph_needs_pack};
        }

        // Transition dummy image to GENERAL once on first use.
        if (s.dev_ctx.dummy_img.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
            s.dev_ctx.dummy_img.transition(
                s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                0u, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        }

        const VkImageLayout c_layout = color_res->ReadWrite ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        const VkImageLayout d_layout = depth_res->ReadWrite ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        const VkImageLayout m_layout = mv_res->ReadWrite ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        const VkImageLayout b_layout = (has_bias && bias_res->ReadWrite) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        void* exposure_ptr = get_or<void*>(caller_params, NVSDK_NGX_Parameter_ExposureTexture, nullptr);

        // Phase B: bracket steady-state foveated GPU work.
        const int fov_timing_tok = any_created_or_reset ? -1 : s.dev_ctx.begin_timing(cmd, false);
        int final_ngx_result = NVSDK_NGX_Result_Success;

        for (int pass = 0; pass < eye_count; ++pass) {
            const auto& prep = preps[pass];
            VkEyeLane& lane = *prep.lane;
            const EyeFoveatedLayout& layout = prep.plan.layout;
            auto& slot = s.dev_ctx.acquire_ring_slot();

            if (!create_2d_view_for_game(s.dev_ctx.vk, c_info, slot.temp_views[0]) ||
                !create_2d_view_for_game(s.dev_ctx.vk, d_info, slot.temp_views[1]) ||
                !create_2d_view_for_game(s.dev_ctx.vk, m_info, slot.temp_views[2]) ||
                !create_2d_view_for_game(s.dev_ctx.vk, o_info, slot.temp_views[3])) {
                s.dev_ctx.end_timing(cmd, fov_timing_tok);
                set_fallback_status(s, "Fallback: failed to create 2D VkImageView for game textures");
                return false;
            }
            if (has_bias) {
                if (!create_2d_view_for_game(s.dev_ctx.vk, bias_res->Resource.ImageViewInfo, slot.temp_views[4])) {
                    slot.temp_views[4] = VK_NULL_HANDLE;
                }
            }
            const bool use_bias = (has_bias && slot.temp_views[4] != VK_NULL_HANDLE);

            const std::uint32_t eye_render_w = layout.eye_render_w;
            const std::uint32_t eye_render_h = layout.eye_render_h;
            const std::uint32_t eye_out_w = layout.eye_output_w;
            const std::uint32_t eye_out_h = layout.eye_output_h;

            const std::uint32_t rel_rx = layout.center_render_x - c_sub_x;
            const std::uint32_t rel_ry = layout.center_render_y - c_sub_y;
            const std::uint32_t eye_rel_x = layout.eye_render_x - c_sub_x;
            const std::uint32_t eye_rel_y = layout.eye_render_y - c_sub_y;
            const std::uint32_t eye_m_w = mv_low_res ? eye_render_w : eye_out_w;
            const std::uint32_t eye_m_h = mv_low_res ? eye_render_h : eye_out_h;
            const std::uint32_t eye_m_x = m_sub_x + (is_sbs ? static_cast<std::uint32_t>(pass) * eye_m_w : 0u);
            const std::uint32_t eye_m_y = m_sub_y;
            const std::uint32_t mv_crop_x = static_cast<std::uint32_t>(std::lround(layout.eval_u0 * layout.eye_output_w));
            const std::uint32_t mv_crop_y = static_cast<std::uint32_t>(std::lround(layout.eval_v0 * layout.eye_output_h));

            // 1) Transition center scratch inputs to GENERAL & pack center crop.
            lane.center.scratch_color.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
            lane.center.scratch_depth.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
            lane.center.scratch_mv.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
            if (use_bias) {
                lane.center.scratch_bias.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
            }

            PackConstants pc{};
            pc.dst_size[0] = layout.center_render_w;
            pc.dst_size[1] = layout.center_render_h;
            pc.src_color_origin[0] = layout.center_render_x;
            pc.src_color_origin[1] = layout.center_render_y;
            pc.src_depth_origin[0] = d_sub_x + rel_rx;
            pc.src_depth_origin[1] = d_sub_y + rel_ry;
            pc.src_mv_origin[0] = mv_low_res ? (m_sub_x + rel_rx) : (eye_m_x + mv_crop_x);
            pc.src_mv_origin[1] = mv_low_res ? (m_sub_y + rel_ry) : (eye_m_y + mv_crop_y);
            pc.src_bias_origin[0] = b_sub_x + rel_rx;
            pc.src_bias_origin[1] = b_sub_y + rel_ry;
            pc.src_color_extent[0] = layout.center_render_w;
            pc.src_color_extent[1] = layout.center_render_h;
            pc.src_depth_extent[0] = layout.center_render_w;
            pc.src_depth_extent[1] = layout.center_render_h;
            pc.src_mv_extent[0] = mv_low_res ? layout.center_render_w : layout.center_out_w;
            pc.src_mv_extent[1] = mv_low_res ? layout.center_render_h : layout.center_out_h;
            pc.src_bias_extent[0] = layout.center_render_w;
            pc.src_bias_extent[1] = layout.center_render_h;
            pc.src_color_max[0] = c_info.Width > 0 ? c_info.Width - 1u : 0u;
            pc.src_color_max[1] = c_info.Height > 0 ? c_info.Height - 1u : 0u;
            pc.src_depth_max[0] = d_info.Width > 0 ? d_info.Width - 1u : 0u;
            pc.src_depth_max[1] = d_info.Height > 0 ? d_info.Height - 1u : 0u;
            pc.src_mv_max[0] = m_info.Width > 0 ? m_info.Width - 1u : 0u;
            pc.src_mv_max[1] = m_info.Height > 0 ? m_info.Height - 1u : 0u;
            pc.src_bias_max[0] = (use_bias && bias_res->Resource.ImageViewInfo.Width > 0)
                ? bias_res->Resource.ImageViewInfo.Width - 1u : 0u;
            pc.src_bias_max[1] = (use_bias && bias_res->Resource.ImageViewInfo.Height > 0)
                ? bias_res->Resource.ImageViewInfo.Height - 1u : 0u;
            pc.mv_delta[0] = prep.plan.mv_delta_render_x;
            pc.mv_delta[1] = prep.plan.mv_delta_render_y;
            pc.flags = (use_bias ? 1u : 0u) | (mv_low_res ? 0u : 2u);

            write_pack_descriptors(
                s.dev_ctx.vk, slot.pack_set,
                slot.temp_views[0], c_layout,
                slot.temp_views[1], d_layout,
                slot.temp_views[2], m_layout,
                use_bias ? slot.temp_views[4] : VK_NULL_HANDLE, b_layout,
                lane.center.scratch_color.view,
                lane.center.scratch_depth.view,
                lane.center.scratch_mv.view,
                use_bias ? lane.center.scratch_bias.view : VK_NULL_HANDLE,
                s.dev_ctx.dummy_img.view);

            s.dev_ctx.vk.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.dev_ctx.pack_center_pipe);
            s.dev_ctx.vk.cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.dev_ctx.pack_layout, 0, 1, &slot.pack_set, 0, nullptr);
            s.dev_ctx.vk.cmd_push_constants(cmd, s.dev_ctx.pack_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PackConstants), &pc);
            s.dev_ctx.vk.cmd_dispatch(cmd, (pc.dst_size[0] + 7u) / 8u, (pc.dst_size[1] + 7u) / 8u, 1u);

            if (!mv_low_res) {
                PackConstants mv_pc = pc;
                mv_pc.dst_size[0] = layout.center_out_w;
                mv_pc.dst_size[1] = layout.center_out_h;
                mv_pc.mv_delta[0] = prep.plan.mv_delta_full_x;
                mv_pc.mv_delta[1] = prep.plan.mv_delta_full_y;
                write_pack_descriptors(
                    s.dev_ctx.vk, slot.mv_set,
                    slot.temp_views[0], c_layout,
                    slot.temp_views[1], d_layout,
                    slot.temp_views[2], m_layout,
                    VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL,
                    VK_NULL_HANDLE, VK_NULL_HANDLE, lane.center.scratch_mv.view, VK_NULL_HANDLE,
                    s.dev_ctx.dummy_img.view);
                s.dev_ctx.vk.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.dev_ctx.pack_mv_full_pipe);
                s.dev_ctx.vk.cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.dev_ctx.pack_layout, 0, 1, &slot.mv_set, 0, nullptr);
                s.dev_ctx.vk.cmd_push_constants(cmd, s.dev_ctx.pack_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PackConstants), &mv_pc);
                s.dev_ctx.vk.cmd_dispatch(cmd, (mv_pc.dst_size[0] + 7u) / 8u, (mv_pc.dst_size[1] + 7u) / 8u, 1u);
            }

            // Transition center scratch inputs to SHADER_READ_ONLY_OPTIMAL, output to GENERAL.
            lane.center.scratch_color.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            lane.center.scratch_depth.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            lane.center.scratch_mv.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            if (use_bias) {
                lane.center.scratch_bias.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            }
            lane.center.scratch_output.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

            // 1b) Optional Ray Reconstruction auxiliary G-buffer transfer (exact 1:1 copy or nearest blit).
            auto pack_vk_rr_aux = [&](VkSubFeature& sub, std::uint32_t dst_w, std::uint32_t dst_h,
                                      std::uint32_t base_rel_x, std::uint32_t base_rel_y,
                                      std::uint32_t src_ext_w, std::uint32_t src_ext_h,
                                      bool downsample) -> bool {
                std::vector<VkScratchImage> retire_bag;
                for (std::size_t i = 0; i < kRrAuxCount; ++i) {
                    const auto& desc = kRrAuxParams[i];
                    const auto* src_aux = get_vk_resource(caller_params, desc.resource_key);
                    if (!src_aux) {
                        sub.params->Set(desc.resource_key, static_cast<void*>(nullptr));
                        continue;
                    }
                    const auto& ai = src_aux->Resource.ImageViewInfo;
                    if (ai.Image == VK_NULL_HANDLE || ai.Format == VK_FORMAT_UNDEFINED) return false;
                    if (!sub.scratch_rr_aux[i].ensure(s.dev_ctx.vk, dst_w, dst_h, ai.Format, false, retire_bag)) {
                        return false;
                    }
                    const VkImageLayout src_orig = src_aux->ReadWrite
                        ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    const VkImageAspectFlags aspect = barrier_aspect_for_vk_format(ai.Format);
                    const std::uint32_t ax = desc.subrect_x_key ? get_or<std::uint32_t>(caller_params, desc.subrect_x_key, 0u) : c_sub_x;
                    const std::uint32_t ay = desc.subrect_y_key ? get_or<std::uint32_t>(caller_params, desc.subrect_y_key, 0u) : c_sub_y;

                    VkImageMemoryBarrier to_src{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                    to_src.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                    to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    to_src.oldLayout = src_orig;
                    to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                    to_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    to_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    to_src.image = ai.Image;
                    to_src.subresourceRange = {aspect, ai.SubresourceRange.baseMipLevel, 1, ai.SubresourceRange.baseArrayLayer, 1};
                    s.dev_ctx.vk.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_src);

                    sub.scratch_rr_aux[i].transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

                    if (!downsample) {
                        VkImageCopy region{};
                        region.srcSubresource = {sampled_aspect_for_vk_format(ai.Format), ai.SubresourceRange.baseMipLevel, ai.SubresourceRange.baseArrayLayer, 1};
                        region.srcOffset = {static_cast<std::int32_t>(ax + base_rel_x), static_cast<std::int32_t>(ay + base_rel_y), 0};
                        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                        region.dstOffset = {0, 0, 0};
                        region.extent = {dst_w, dst_h, 1};
                        s.dev_ctx.vk.cmd_copy_image(cmd, ai.Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            sub.scratch_rr_aux[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                    } else {
                        VkImageBlit blit{};
                        blit.srcSubresource = {sampled_aspect_for_vk_format(ai.Format), ai.SubresourceRange.baseMipLevel, ai.SubresourceRange.baseArrayLayer, 1};
                        blit.srcOffsets[0] = {static_cast<std::int32_t>(ax + base_rel_x), static_cast<std::int32_t>(ay + base_rel_y), 0};
                        blit.srcOffsets[1] = {static_cast<std::int32_t>(ax + base_rel_x + src_ext_w), static_cast<std::int32_t>(ay + base_rel_y + src_ext_h), 1};
                        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                        blit.dstOffsets[0] = {0, 0, 0};
                        blit.dstOffsets[1] = {static_cast<std::int32_t>(dst_w), static_cast<std::int32_t>(dst_h), 1};
                        s.dev_ctx.vk.cmd_blit_image(cmd, ai.Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            sub.scratch_rr_aux[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
                    }

                    VkImageMemoryBarrier back_src = to_src;
                    back_src.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    back_src.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                    back_src.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                    back_src.newLayout = src_orig;
                    s.dev_ctx.vk.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &back_src);

                    sub.scratch_rr_aux[i].transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
                    sub.params->Set(desc.resource_key, static_cast<void*>(&sub.scratch_rr_aux[i].ngx_res));
                }
                if (!retire_bag.empty()) {
                    VkRetiredItem item{};
                    item.retire_after_eval = s.eval_counter + kRetireDelayEvals;
                    item.images = std::move(retire_bag);
                    s.retired.push_back(std::move(item));
                }
                return true;
            };

            if (meta.is_ray_reconstruction) {
                if (!pack_vk_rr_aux(lane.center, layout.center_render_w, layout.center_render_h,
                        rel_rx, rel_ry, layout.center_render_w, layout.center_render_h, false)) {
                    s.dev_ctx.end_timing(cmd, fov_timing_tok);
                    set_fallback_status(s, "Fallback: unsupported Vulkan RR G-buffer image");
                    return false;
                }
            }

            // 2) Evaluate Center DLSS SR / RR.
            NVSDK_NGX_Parameter* cp = lane.center.params;
            cp->Set(NVSDK_NGX_Parameter_Color, static_cast<void*>(&lane.center.scratch_color.ngx_res));
            cp->Set(NVSDK_NGX_Parameter_Depth, static_cast<void*>(&lane.center.scratch_depth.ngx_res));
            cp->Set(NVSDK_NGX_Parameter_MotionVectors, static_cast<void*>(&lane.center.scratch_mv.ngx_res));
            cp->Set(NVSDK_NGX_Parameter_Output, static_cast<void*>(&lane.center.scratch_output.ngx_res));
            cp->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask,
                use_bias ? static_cast<void*>(&lane.center.scratch_bias.ngx_res) : nullptr);
            cp->Set(NVSDK_NGX_Parameter_ExposureTexture, exposure_ptr);
            copy_eval_scalars_common(cp, caller_params, 1.0f, 1.0f, 1.0f, 1.0f, lane.center.needs_reset);
            set_zero_subrects(cp, layout.center_render_w, layout.center_render_h);
            if (meta.is_ray_reconstruction) {
                set_zero_rr_subrects(cp);
                copy_rr_matrices(cp, caller_params,
                    layout.eval_u0, layout.eval_v0, layout.eval_u1, layout.eval_v1,
                    true, lane.center.cropped_view_to_clip);
            }

            const int c_res = ngx->evaluate(cmd_raw, lane.center.handle, cp, nullptr);
            if (NVSDK_NGX_FAILED(c_res)) {
                s.dev_ctx.end_timing(cmd, fov_timing_tok);
                s.diag.log(kVkDiagLogFile, "center_eval_failed", static_cast<std::uint32_t>(c_res),
                    meta.handle_id, static_cast<std::uint64_t>(prep.eye_idx));
                set_fallback_status(s, meta.is_ray_reconstruction
                    ? "Fallback: Vulkan center DLSS RR evaluation failed"
                    : "Fallback: Vulkan center DLSS evaluation failed");
                return false;
            }
            lane.center.needs_reset = false;
            lane.debounce.prev_layout = layout;
            lane.debounce.has_prev_layout = true;
            final_ngx_result = c_res;

            lane.center.scratch_output.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

            // 3) Evaluate Periphery DLSS SR (if enabled).
            if (prep.run_periph_dlss) {
                const float p_scale_x = layout.periph_mv_scale_x;
                const float p_scale_y = layout.periph_mv_scale_y;
                NVSDK_NGX_Parameter* pp = lane.periph.params;
                pp->Set(NVSDK_NGX_Parameter_Output, static_cast<void*>(&lane.periph.scratch_output.ngx_res));
                pp->Set(NVSDK_NGX_Parameter_ExposureTexture, exposure_ptr);

                if (prep.periph_needs_pack) {
                    lane.periph.scratch_color.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
                    lane.periph.scratch_depth.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
                    lane.periph.scratch_mv.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
                    if (use_bias) {
                        lane.periph.scratch_bias.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_GENERAL,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
                    }

                    PackConstants ppc{};
                    ppc.dst_size[0] = layout.periph_render_w;
                    ppc.dst_size[1] = layout.periph_render_h;
                    ppc.src_color_origin[0] = layout.eye_render_x;
                    ppc.src_color_origin[1] = layout.eye_render_y;
                    ppc.src_depth_origin[0] = d_sub_x + eye_rel_x;
                    ppc.src_depth_origin[1] = d_sub_y + eye_rel_y;
                    ppc.src_mv_origin[0] = eye_m_x;
                    ppc.src_mv_origin[1] = eye_m_y;
                    ppc.src_bias_origin[0] = b_sub_x + eye_rel_x;
                    ppc.src_bias_origin[1] = b_sub_y + eye_rel_y;
                    ppc.src_color_extent[0] = eye_render_w;
                    ppc.src_color_extent[1] = eye_render_h;
                    ppc.src_depth_extent[0] = eye_render_w;
                    ppc.src_depth_extent[1] = eye_render_h;
                    ppc.src_mv_extent[0] = eye_m_w;
                    ppc.src_mv_extent[1] = eye_m_h;
                    ppc.src_bias_extent[0] = eye_render_w;
                    ppc.src_bias_extent[1] = eye_render_h;
                    ppc.src_color_max[0] = c_info.Width > 0 ? c_info.Width - 1u : 0u;
                    ppc.src_color_max[1] = c_info.Height > 0 ? c_info.Height - 1u : 0u;
                    ppc.src_depth_max[0] = d_info.Width > 0 ? d_info.Width - 1u : 0u;
                    ppc.src_depth_max[1] = d_info.Height > 0 ? d_info.Height - 1u : 0u;
                    ppc.src_mv_max[0] = m_info.Width > 0 ? m_info.Width - 1u : 0u;
                    ppc.src_mv_max[1] = m_info.Height > 0 ? m_info.Height - 1u : 0u;
                    ppc.src_bias_max[0] = (use_bias && bias_res->Resource.ImageViewInfo.Width > 0)
                        ? bias_res->Resource.ImageViewInfo.Width - 1u : 0u;
                    ppc.src_bias_max[1] = (use_bias && bias_res->Resource.ImageViewInfo.Height > 0)
                        ? bias_res->Resource.ImageViewInfo.Height - 1u : 0u;
                    ppc.flags = (use_bias ? 1u : 0u) | (mv_low_res ? 0u : 2u);

                    write_pack_descriptors(
                        s.dev_ctx.vk, slot.periph_pack_set,
                        slot.temp_views[0], c_layout,
                        slot.temp_views[1], d_layout,
                        slot.temp_views[2], m_layout,
                        use_bias ? slot.temp_views[4] : VK_NULL_HANDLE, b_layout,
                        lane.periph.scratch_color.view,
                        lane.periph.scratch_depth.view,
                        lane.periph.scratch_mv.view,
                        use_bias ? lane.periph.scratch_bias.view : VK_NULL_HANDLE,
                        s.dev_ctx.dummy_img.view);

                    s.dev_ctx.vk.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.dev_ctx.downsample_periph_pipe);
                    s.dev_ctx.vk.cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.dev_ctx.pack_layout, 0, 1, &slot.periph_pack_set, 0, nullptr);
                    s.dev_ctx.vk.cmd_push_constants(cmd, s.dev_ctx.pack_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PackConstants), &ppc);
                    s.dev_ctx.vk.cmd_dispatch(cmd, (ppc.dst_size[0] + 7u) / 8u, (ppc.dst_size[1] + 7u) / 8u, 1u);

                    if (!mv_low_res) {
                        PackConstants mv_ppc = ppc;
                        mv_ppc.dst_size[0] = layout.periph_out_w;
                        mv_ppc.dst_size[1] = layout.periph_out_h;
                        write_pack_descriptors(
                            s.dev_ctx.vk, slot.periph_mv_set,
                            slot.temp_views[0], c_layout,
                            slot.temp_views[1], d_layout,
                            slot.temp_views[2], m_layout,
                            VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL,
                            VK_NULL_HANDLE, VK_NULL_HANDLE, lane.periph.scratch_mv.view, VK_NULL_HANDLE,
                            s.dev_ctx.dummy_img.view);
                        s.dev_ctx.vk.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.dev_ctx.pack_mv_full_pipe);
                        s.dev_ctx.vk.cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.dev_ctx.pack_layout, 0, 1, &slot.periph_mv_set, 0, nullptr);
                        s.dev_ctx.vk.cmd_push_constants(cmd, s.dev_ctx.pack_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PackConstants), &mv_ppc);
                        s.dev_ctx.vk.cmd_dispatch(cmd, (mv_ppc.dst_size[0] + 7u) / 8u, (mv_ppc.dst_size[1] + 7u) / 8u, 1u);
                    }

                    lane.periph.scratch_color.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
                    lane.periph.scratch_depth.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
                    lane.periph.scratch_mv.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
                    if (use_bias) {
                        lane.periph.scratch_bias.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
                    }

                    if (meta.is_ray_reconstruction) {
                        if (!pack_vk_rr_aux(lane.periph, layout.periph_render_w, layout.periph_render_h,
                                eye_rel_x, eye_rel_y, eye_render_w, eye_render_h, true)) {
                            s.dev_ctx.end_timing(cmd, fov_timing_tok);
                            set_fallback_status(s, "Fallback: unsupported Vulkan periphery RR G-buffer image");
                            return false;
                        }
                    }

                    pp->Set(NVSDK_NGX_Parameter_Color, static_cast<void*>(&lane.periph.scratch_color.ngx_res));
                    pp->Set(NVSDK_NGX_Parameter_Depth, static_cast<void*>(&lane.periph.scratch_depth.ngx_res));
                    pp->Set(NVSDK_NGX_Parameter_MotionVectors, static_cast<void*>(&lane.periph.scratch_mv.ngx_res));
                    pp->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask,
                        use_bias ? static_cast<void*>(&lane.periph.scratch_bias.ngx_res) : nullptr);
                    copy_eval_scalars_common(pp, caller_params, p_scale_x, p_scale_y, p_scale_x, p_scale_y, lane.periph.needs_reset);
                    set_zero_subrects(pp, layout.periph_render_w, layout.periph_render_h);
                } else {
                    if (meta.is_ray_reconstruction) {
                        for (const auto& desc : kRrAuxParams) {
                            const auto* src_aux = get_vk_resource(caller_params, desc.resource_key);
                            pp->Set(desc.resource_key, const_cast<NVSDK_NGX_Resource_VK*>(src_aux));
                        }
                    }
                    pp->Set(NVSDK_NGX_Parameter_Color, const_cast<NVSDK_NGX_Resource_VK*>(color_res));
                    pp->Set(NVSDK_NGX_Parameter_Depth, const_cast<NVSDK_NGX_Resource_VK*>(depth_res));
                    pp->Set(NVSDK_NGX_Parameter_MotionVectors, const_cast<NVSDK_NGX_Resource_VK*>(mv_res));
                    pp->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask,
                        use_bias ? const_cast<NVSDK_NGX_Resource_VK*>(bias_res) : nullptr);
                    copy_eval_scalars_common(pp, caller_params, 1.0f, 1.0f, 1.0f, 1.0f, lane.periph.needs_reset);
                    set_zero_subrects(pp, eye_render_w, eye_render_h);
                }
                if (meta.is_ray_reconstruction) {
                    set_zero_rr_subrects(pp);
                    copy_rr_matrices(pp, caller_params,
                        is_sbs ? (prep.eye_idx == 1 ? 0.5f : 0.0f) : 0.0f, 0.0f,
                        is_sbs ? (prep.eye_idx == 1 ? 1.0f : 0.5f) : 1.0f, 1.0f,
                        is_sbs, lane.periph.cropped_view_to_clip);
                }

                lane.periph.scratch_output.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

                const int p_res = ngx->evaluate(cmd_raw, lane.periph.handle, pp, nullptr);
                if (NVSDK_NGX_FAILED(p_res)) {
                    s.dev_ctx.end_timing(cmd, fov_timing_tok);
                    s.diag.log(kVkDiagLogFile, "periph_eval_failed", static_cast<std::uint32_t>(p_res),
                        meta.handle_id, static_cast<std::uint64_t>(prep.eye_idx));
                    set_fallback_status(s, "Fallback: Vulkan periphery DLSS evaluation failed");
                    return false;
                }
                lane.periph.needs_reset = false;

                lane.periph.scratch_output.transition(s.dev_ctx.vk, cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            }

            // 4) Composite center + periphery into game's Output image (in VK_IMAGE_LAYOUT_GENERAL).
            CompositeConstants cc{};
            cc.eye_out_origin[0] = layout.eye_output_x;
            cc.eye_out_origin[1] = layout.eye_output_y;
            cc.eye_out_size[0] = eye_out_w;
            cc.eye_out_size[1] = eye_out_h;

            VkImageView periph_view = VK_NULL_HANDLE;
            VkImageLayout periph_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            if (prep.run_periph_dlss) {
                periph_view = lane.periph.scratch_output.view;
                periph_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                cc.periph_uv_origin[0] = 0.0f;
                cc.periph_uv_origin[1] = 0.0f;
                cc.periph_uv_extent[0] = 1.0f;
                cc.periph_uv_extent[1] = 1.0f;
                cc.periph_uv_min[0] = 0.5f / static_cast<float>(layout.periph_out_w);
                cc.periph_uv_min[1] = 0.5f / static_cast<float>(layout.periph_out_h);
                cc.periph_uv_max[0] = 1.0f - cc.periph_uv_min[0];
                cc.periph_uv_max[1] = 1.0f - cc.periph_uv_min[1];
            } else {
                periph_view = slot.temp_views[0];
                periph_layout = c_layout;
                const float cw = static_cast<float>(c_info.Width);
                const float ch = static_cast<float>(c_info.Height);
                cc.periph_uv_origin[0] = static_cast<float>(layout.eye_render_x) / cw;
                cc.periph_uv_origin[1] = static_cast<float>(layout.eye_render_y) / ch;
                cc.periph_uv_extent[0] = static_cast<float>(eye_render_w) / cw;
                cc.periph_uv_extent[1] = static_cast<float>(eye_render_h) / ch;
                cc.periph_uv_min[0] = (static_cast<float>(layout.eye_render_x) + 0.5f) / cw;
                cc.periph_uv_min[1] = (static_cast<float>(layout.eye_render_y) + 0.5f) / ch;
                cc.periph_uv_max[0] = (static_cast<float>(layout.eye_render_x + eye_render_w) - 0.5f) / cw;
                cc.periph_uv_max[1] = (static_cast<float>(layout.eye_render_y + eye_render_h) - 0.5f) / ch;
            }

            const float eval_w = (std::max)(layout.eval_u1 - layout.eval_u0, 1e-5f);
            const float eval_h = (std::max)(layout.eval_v1 - layout.eval_v0, 1e-5f);
            cc.eval_uv_origin[0] = layout.eval_u0;
            cc.eval_uv_origin[1] = layout.eval_v0;
            cc.eval_uv_inv_size[0] = 1.0f / eval_w;
            cc.eval_uv_inv_size[1] = 1.0f / eval_h;
            cc.disp_bounds[0] = layout.disp_u0;
            cc.disp_bounds[1] = layout.disp_v0;
            cc.disp_bounds[2] = layout.disp_u1;
            cc.disp_bounds[3] = layout.disp_v1;
            cc.feather_uv[0] = layout.feather_u;
            cc.feather_uv[1] = layout.feather_v;
            cc.debug_box = s.config.debug_box ? 1u : 0u;
            cc.elliptical_mask = s.config.elliptical_mask ? 1u : 0u;

            write_composite_descriptors(
                s.dev_ctx.vk, slot.composite_set,
                periph_view, periph_layout,
                lane.center.scratch_output.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                slot.temp_views[3]);

            s.dev_ctx.vk.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, comp_pipe);
            s.dev_ctx.vk.cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s.dev_ctx.comp_layout, 0, 1, &slot.composite_set, 0, nullptr);
            s.dev_ctx.vk.cmd_push_constants(cmd, s.dev_ctx.comp_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(CompositeConstants), &cc);
            s.dev_ctx.vk.cmd_dispatch(cmd, (eye_out_w + 7u) / 8u, (eye_out_h + 7u) / 8u, 1u);

            // Make composite writes visible to the game's subsequent passes on Output.
            VkImageMemoryBarrier out_b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            out_b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            out_b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            out_b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            out_b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            out_b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            out_b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            out_b.image = o_info.Image;
            out_b.subresourceRange = {
                barrier_aspect_for_vk_format(o_info.Format),
                o_info.SubresourceRange.baseMipLevel, 1,
                o_info.SubresourceRange.baseArrayLayer, 1};
            s.dev_ctx.vk.cmd_pipeline_barrier(
                cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                0, 0, nullptr, 0, nullptr, 1, &out_b);

            s.eye_width = eye_out_w;
            s.eye_height = eye_out_h;
            s.center_width_px = layout.center_out_w;
            s.center_height_px = layout.center_out_h;
            s.periph_width_px = prep.run_periph_dlss ? layout.periph_out_w : 0u;
            s.periph_height_px = prep.run_periph_dlss ? layout.periph_out_h : 0u;
        }

        s.dev_ctx.end_timing(cmd, fov_timing_tok);
        if (s.diag.enabled && (s.eval_counter % 300u) == 0u) {
            const std::uint32_t flags =
                (s.timing.baseline_valid ? 1u : 0u) |
                (s.timing.foveated_valid ? 2u : 0u) |
                (s.dev_ctx.timing_ready() ? 4u : 0u);
            s.diag.log(kVkDiagLogFile, "timing", flags,
                static_cast<std::uint64_t>(s.timing.baseline_ms * 1000.0f),
                static_cast<std::uint64_t>(s.timing.foveated_ms * 1000.0f));
        }
        s.active = true;
        s.fallback = false;
        s.message = "Active (Vulkan)";
        if (out_ngx_result) *out_ngx_result = final_ngx_result;
        return true;
    } catch (...) {
        return false;
    }
}

void vulkan_shutdown() noexcept {
    try {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        for (auto& [k, lane] : s.lanes) {
            lane.center.retire(s.retired, s.eval_counter);
            lane.periph.retire(s.retired, s.eval_counter);
        }
        s.lanes.clear();
        s.source_features.clear();
        s.handle_eye_assignment.clear();
        collect_retired(s, true);
        s.dev_ctx.reset();
        s.timing.reset_all();
        s.active = false;
        s.fallback = false;
        s.diag.close();
    } catch (...) {
    }
}

} // namespace xrfg::foveated
