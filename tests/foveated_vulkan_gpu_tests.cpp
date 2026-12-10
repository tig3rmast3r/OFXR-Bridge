#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif

#include "foveated_engine_common.hpp"
#include "foveated_vulkan_shaders.hpp"

#include <windows.h>
#include <vulkan/vulkan.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace xrfg::foveated;
using namespace xrfg::foveated::common;

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

bool near_f(float a, float b, float eps = 1e-2f) {
    return std::fabs(a - b) <= eps;
}

} // namespace

int main() {
    // Verify SPIR-V magic numbers on all 8 embedded shaders first (always runs, even headless).
    const struct { const char* name; const std::uint32_t* words; std::size_t bytes; } shaders[] = {
        {"kPackCenterSpv", vk_shaders::kPackCenterSpv, sizeof(vk_shaders::kPackCenterSpv)},
        {"kPackMvFullSpv", vk_shaders::kPackMvFullSpv, sizeof(vk_shaders::kPackMvFullSpv)},
        {"kDownsamplePeriphSpv", vk_shaders::kDownsamplePeriphSpv, sizeof(vk_shaders::kDownsamplePeriphSpv)},
        {"kCompositeRgba16fSpv", vk_shaders::kCompositeRgba16fSpv, sizeof(vk_shaders::kCompositeRgba16fSpv)},
        {"kCompositeR11g11b10fSpv", vk_shaders::kCompositeR11g11b10fSpv, sizeof(vk_shaders::kCompositeR11g11b10fSpv)},
        {"kCompositeRgba8Spv", vk_shaders::kCompositeRgba8Spv, sizeof(vk_shaders::kCompositeRgba8Spv)},
        {"kCompositeRgb10a2Spv", vk_shaders::kCompositeRgb10a2Spv, sizeof(vk_shaders::kCompositeRgb10a2Spv)},
        {"kCompositeRgba32fSpv", vk_shaders::kCompositeRgba32fSpv, sizeof(vk_shaders::kCompositeRgba32fSpv)},
    };
    for (const auto& sh : shaders) {
        check(sh.bytes >= 20 && (sh.bytes % 4) == 0 && sh.words[0] == 0x07230203u, sh.name);
    }

    HMODULE vk_mod = LoadLibraryW(L"vulkan-1.dll");
    if (!vk_mod) {
        std::printf("SKIP: vulkan-1.dll not installed; SPIR-V header checks passed.\n");
        return g_failures ? 1 : 0;
    }
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vk_mod, "vkGetInstanceProcAddr"));
    if (!gipa) {
        std::printf("SKIP: vkGetInstanceProcAddr missing.\n");
        return g_failures ? 1 : 0;
    }

    auto create_inst = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!create_inst) return g_failures ? 1 : 0;

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "ofxr_foveated_vk_test";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    if (create_inst(&ici, nullptr, &instance) != VK_SUCCESS || !instance) {
        std::printf("SKIP: vkCreateInstance unavailable on this host.\n");
        return g_failures ? 1 : 0;
    }

    auto destroy_inst = reinterpret_cast<PFN_vkDestroyInstance>(gipa(instance, "vkDestroyInstance"));
    auto enum_pds = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(instance, "vkEnumeratePhysicalDevices"));
    auto get_qfp = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
    auto get_mem = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(gipa(instance, "vkGetPhysicalDeviceMemoryProperties"));
    auto create_dev = reinterpret_cast<PFN_vkCreateDevice>(gipa(instance, "vkCreateDevice"));
    auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(instance, "vkGetDeviceProcAddr"));

    uint32_t pd_count = 0;
    enum_pds(instance, &pd_count, nullptr);
    if (pd_count == 0) {
        destroy_inst(instance, nullptr);
        std::printf("SKIP: no Vulkan physical device.\n");
        return g_failures ? 1 : 0;
    }
    std::vector<VkPhysicalDevice> pds(pd_count);
    enum_pds(instance, &pd_count, pds.data());
    VkPhysicalDevice pd = pds[0];

    uint32_t qf_count = 0;
    get_qfp(pd, &qf_count, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qf_count);
    get_qfp(pd, &qf_count, qfs.data());
    uint32_t q_family = UINT32_MAX;
    for (uint32_t i = 0; i < qf_count; ++i) {
        if ((qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0) { q_family = i; break; }
    }
    check(q_family != UINT32_MAX, "Found Vulkan compute queue family");
    if (q_family == UINT32_MAX) { destroy_inst(instance, nullptr); return 1; }

    float q_prio = 1.0f;
    VkDeviceQueueCreateInfo dqci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    dqci.queueFamilyIndex = q_family;
    dqci.queueCount = 1;
    dqci.pQueuePriorities = &q_prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &dqci;
    VkDevice dev = VK_NULL_HANDLE;
    check(create_dev(pd, &dci, nullptr, &dev) == VK_SUCCESS && dev != VK_NULL_HANDLE, "Vulkan logical device created");
    if (!dev) { destroy_inst(instance, nullptr); return 1; }

    auto load = [&](auto& fn, const char* name) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(gdpa(dev, name));
    };
    PFN_vkDestroyDevice destroy_dev{}; load(destroy_dev, "vkDestroyDevice");
    PFN_vkGetDeviceQueue get_queue{}; load(get_queue, "vkGetDeviceQueue");
    PFN_vkCreateShaderModule create_sm{}; load(create_sm, "vkCreateShaderModule");
    PFN_vkDestroyShaderModule destroy_sm{}; load(destroy_sm, "vkDestroyShaderModule");
    PFN_vkCreateSampler create_sampler{}; load(create_sampler, "vkCreateSampler");
    PFN_vkDestroySampler destroy_sampler{}; load(destroy_sampler, "vkDestroySampler");
    PFN_vkCreateDescriptorSetLayout create_dsl{}; load(create_dsl, "vkCreateDescriptorSetLayout");
    PFN_vkDestroyDescriptorSetLayout destroy_dsl{}; load(destroy_dsl, "vkDestroyDescriptorSetLayout");
    PFN_vkCreatePipelineLayout create_pl{}; load(create_pl, "vkCreatePipelineLayout");
    PFN_vkDestroyPipelineLayout destroy_pl{}; load(destroy_pl, "vkDestroyPipelineLayout");
    PFN_vkCreateComputePipelines create_pipes{}; load(create_pipes, "vkCreateComputePipelines");
    PFN_vkDestroyPipeline destroy_pipe{}; load(destroy_pipe, "vkDestroyPipeline");
    PFN_vkCreateDescriptorPool create_dp{}; load(create_dp, "vkCreateDescriptorPool");
    PFN_vkDestroyDescriptorPool destroy_dp{}; load(destroy_dp, "vkDestroyDescriptorPool");
    PFN_vkAllocateDescriptorSets alloc_ds{}; load(alloc_ds, "vkAllocateDescriptorSets");
    PFN_vkUpdateDescriptorSets update_ds{}; load(update_ds, "vkUpdateDescriptorSets");
    PFN_vkCreateImage create_img{}; load(create_img, "vkCreateImage");
    PFN_vkDestroyImage destroy_img{}; load(destroy_img, "vkDestroyImage");
    PFN_vkGetImageMemoryRequirements get_img_req{}; load(get_img_req, "vkGetImageMemoryRequirements");
    PFN_vkCreateBuffer create_buf{}; load(create_buf, "vkCreateBuffer");
    PFN_vkDestroyBuffer destroy_buf{}; load(destroy_buf, "vkDestroyBuffer");
    PFN_vkGetBufferMemoryRequirements get_buf_req{}; load(get_buf_req, "vkGetBufferMemoryRequirements");
    PFN_vkAllocateMemory alloc_mem{}; load(alloc_mem, "vkAllocateMemory");
    PFN_vkFreeMemory free_mem{}; load(free_mem, "vkFreeMemory");
    PFN_vkBindImageMemory bind_img{}; load(bind_img, "vkBindImageMemory");
    PFN_vkBindBufferMemory bind_buf{}; load(bind_buf, "vkBindBufferMemory");
    PFN_vkMapMemory map_mem{}; load(map_mem, "vkMapMemory");
    PFN_vkUnmapMemory unmap_mem{}; load(unmap_mem, "vkUnmapMemory");
    PFN_vkCreateImageView create_iv{}; load(create_iv, "vkCreateImageView");
    PFN_vkDestroyImageView destroy_iv{}; load(destroy_iv, "vkDestroyImageView");
    PFN_vkCreateCommandPool create_cp{}; load(create_cp, "vkCreateCommandPool");
    PFN_vkDestroyCommandPool destroy_cp{}; load(destroy_cp, "vkDestroyCommandPool");
    PFN_vkAllocateCommandBuffers alloc_cb{}; load(alloc_cb, "vkAllocateCommandBuffers");
    PFN_vkBeginCommandBuffer begin_cb{}; load(begin_cb, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer end_cb{}; load(end_cb, "vkEndCommandBuffer");
    PFN_vkCmdBindPipeline cmd_bind_pipe{}; load(cmd_bind_pipe, "vkCmdBindPipeline");
    PFN_vkCmdBindDescriptorSets cmd_bind_ds{}; load(cmd_bind_ds, "vkCmdBindDescriptorSets");
    PFN_vkCmdPushConstants cmd_push{}; load(cmd_push, "vkCmdPushConstants");
    PFN_vkCmdDispatch cmd_dispatch{}; load(cmd_dispatch, "vkCmdDispatch");
    PFN_vkCmdPipelineBarrier cmd_barrier{}; load(cmd_barrier, "vkCmdPipelineBarrier");
    PFN_vkCmdCopyBufferToImage cmd_b2i{}; load(cmd_b2i, "vkCmdCopyBufferToImage");
    PFN_vkCmdCopyImageToBuffer cmd_i2b{}; load(cmd_i2b, "vkCmdCopyImageToBuffer");
    PFN_vkQueueSubmit q_submit{}; load(q_submit, "vkQueueSubmit");
    PFN_vkQueueWaitIdle q_wait{}; load(q_wait, "vkQueueWaitIdle");

    VkPhysicalDeviceMemoryProperties mp{};
    get_mem(pd, &mp);
    auto find_mem = [&](uint32_t bits, VkMemoryPropertyFlags req) -> uint32_t {
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
            if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & req) == req) return i;
        }
        return UINT32_MAX;
    };

    VkSampler sampler = VK_NULL_HANDLE;
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    check(create_sampler(dev, &sci, nullptr, &sampler) == VK_SUCCESS, "Create Vulkan sampler");

    // Validate EVERY pack & composite pipeline compiles cleanly on the real Vulkan driver.
    std::array<VkDescriptorSetLayoutBinding, 9> pack_b{};
    for (uint32_t i = 0; i < 4; ++i) pack_b[i] = {i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    for (uint32_t i = 0; i < 4; ++i) pack_b[4 + i] = {4 + i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    pack_b[8] = {8, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, &sampler};
    VkDescriptorSetLayout pack_dsl = VK_NULL_HANDLE;
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 9; dslci.pBindings = pack_b.data();
    check(create_dsl(dev, &dslci, nullptr, &pack_dsl) == VK_SUCCESS, "Create pack DSL");

    VkPushConstantRange pack_pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PackConstants)};
    VkPipelineLayout pack_pl = VK_NULL_HANDLE;
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1; plci.pSetLayouts = &pack_dsl;
    plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &pack_pcr;
    check(create_pl(dev, &plci, nullptr, &pack_pl) == VK_SUCCESS, "Create pack PL");

    std::array<VkDescriptorSetLayoutBinding, 4> comp_b{{
        {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, &sampler},
    }};
    VkDescriptorSetLayout comp_dsl = VK_NULL_HANDLE;
    dslci.bindingCount = 4; dslci.pBindings = comp_b.data();
    check(create_dsl(dev, &dslci, nullptr, &comp_dsl) == VK_SUCCESS, "Create composite DSL");

    VkPushConstantRange comp_pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(CompositeConstants)};
    VkPipelineLayout comp_pl = VK_NULL_HANDLE;
    plci.pSetLayouts = &comp_dsl; plci.pPushConstantRanges = &comp_pcr;
    check(create_pl(dev, &plci, nullptr, &comp_pl) == VK_SUCCESS, "Create composite PL");

    auto make_pipe = [&](VkPipelineLayout pl, const uint32_t* spv, size_t bytes, const char* label) -> VkPipeline {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = bytes; smci.pCode = spv;
        VkShaderModule sm = VK_NULL_HANDLE;
        check(create_sm(dev, &smci, nullptr, &sm) == VK_SUCCESS, label);
        VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", nullptr};
        cpci.layout = pl;
        VkPipeline pipe = VK_NULL_HANDLE;
        check(create_pipes(dev, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipe) == VK_SUCCESS && pipe != VK_NULL_HANDLE, label);
        if (sm) destroy_sm(dev, sm, nullptr);
        return pipe;
    };

    VkPipeline p_pack = make_pipe(pack_pl, vk_shaders::kPackCenterSpv, sizeof(vk_shaders::kPackCenterSpv), "Pipeline pack_center");
    VkPipeline p_mv = make_pipe(pack_pl, vk_shaders::kPackMvFullSpv, sizeof(vk_shaders::kPackMvFullSpv), "Pipeline pack_mv_full");
    VkPipeline p_ds = make_pipe(pack_pl, vk_shaders::kDownsamplePeriphSpv, sizeof(vk_shaders::kDownsamplePeriphSpv), "Pipeline downsample_periph");
    VkPipeline p_c16 = make_pipe(comp_pl, vk_shaders::kCompositeRgba16fSpv, sizeof(vk_shaders::kCompositeRgba16fSpv), "Pipeline composite_rgba16f");
    VkPipeline p_c11 = make_pipe(comp_pl, vk_shaders::kCompositeR11g11b10fSpv, sizeof(vk_shaders::kCompositeR11g11b10fSpv), "Pipeline composite_r11g11b10f");
    VkPipeline p_c8 = make_pipe(comp_pl, vk_shaders::kCompositeRgba8Spv, sizeof(vk_shaders::kCompositeRgba8Spv), "Pipeline composite_rgba8");
    VkPipeline p_c10 = make_pipe(comp_pl, vk_shaders::kCompositeRgb10a2Spv, sizeof(vk_shaders::kCompositeRgb10a2Spv), "Pipeline composite_rgb10a2");
    VkPipeline p_c32 = make_pipe(comp_pl, vk_shaders::kCompositeRgba32fSpv, sizeof(vk_shaders::kCompositeRgba32fSpv), "Pipeline composite_rgba32f");

    // Execute composite_rgba32f on real GPU images and verify exact feathered output!
    constexpr uint32_t kW = 32, kH = 32;
    struct ImgObj { VkImage img{}; VkDeviceMemory mem{}; VkImageView view{}; };
    auto create_gpu_img = [&](uint32_t w, uint32_t h, VkImageUsageFlags usage) -> ImgObj {
        ImgObj o{};
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D; ii.format = VK_FORMAT_R32G32B32A32_SFLOAT;
        ii.extent = {w, h, 1}; ii.mipLevels = 1; ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = usage; ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        create_img(dev, &ii, nullptr, &o.img);
        VkMemoryRequirements mr{}; get_img_req(dev, o.img, &mr);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
        alloc_mem(dev, &mai, nullptr, &o.mem);
        bind_img(dev, o.img, o.mem, 0);
        VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        iv.image = o.img; iv.viewType = VK_IMAGE_VIEW_TYPE_2D; iv.format = VK_FORMAT_R32G32B32A32_SFLOAT;
        iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        create_iv(dev, &iv, nullptr, &o.view);
        return o;
    };
    auto destroy_gpu_img = [&](ImgObj& o) {
        if (o.view) destroy_iv(dev, o.view, nullptr);
        if (o.img) destroy_img(dev, o.img, nullptr);
        if (o.mem) free_mem(dev, o.mem, nullptr);
    };

    ImgObj img_p = create_gpu_img(kW, kH, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    ImgObj img_c = create_gpu_img(16, 16, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    ImgObj img_o = create_gpu_img(kW, kH, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);

    // Staging buffer holding periph (blue), center (red), and readback area.
    const VkDeviceSize p_bytes = kW * kH * 16;
    const VkDeviceSize c_bytes = 16 * 16 * 16;
    const VkDeviceSize total_bytes = p_bytes + c_bytes + p_bytes;
    VkBuffer stage_buf = VK_NULL_HANDLE;
    VkDeviceMemory stage_mem = VK_NULL_HANDLE;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, total_bytes,
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    create_buf(dev, &bci, nullptr, &stage_buf);
    VkMemoryRequirements bmr{}; get_buf_req(dev, stage_buf, &bmr);
    VkMemoryAllocateInfo bmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, bmr.size,
        find_mem(bmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    alloc_mem(dev, &bmai, nullptr, &stage_mem);
    bind_buf(dev, stage_buf, stage_mem, 0);

    void* mapped = nullptr;
    map_mem(dev, stage_mem, 0, total_bytes, 0, &mapped);
    auto* fptr = static_cast<float*>(mapped);
    for (uint32_t i = 0; i < kW * kH; ++i) {
        fptr[i * 4 + 0] = 0.0f; fptr[i * 4 + 1] = 0.0f; fptr[i * 4 + 2] = 1.0f; fptr[i * 4 + 3] = 1.0f;
    }
    float* cptr = fptr + kW * kH * 4;
    for (uint32_t i = 0; i < 16 * 16; ++i) {
        cptr[i * 4 + 0] = 1.0f; cptr[i * 4 + 1] = 0.0f; cptr[i * 4 + 2] = 0.0f; cptr[i * 4 + 3] = 1.0f;
    }

    VkDescriptorPoolSize dps[3]{
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 1},
    };
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 3, dps};
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    create_dp(dev, &dpci, nullptr, &dpool);
    VkDescriptorSet ds = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dpool, 1, &comp_dsl};
    alloc_ds(dev, &dsai, &ds);
    VkDescriptorImageInfo dii[3]{
        {VK_NULL_HANDLE, img_p.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {VK_NULL_HANDLE, img_c.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {VK_NULL_HANDLE, img_o.view, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet wds[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
        wds[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, i, 0, 1,
            i < 2 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dii[i], nullptr, nullptr};
    }
    update_ds(dev, 3, wds, 0, nullptr);

    VkCommandPool cpool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cp_ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, q_family};
    create_cp(dev, &cp_ci, nullptr, &cpool);
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    alloc_cb(dev, &cbai, &cmd);

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin_cb(cmd, &bi);
    auto bar = [&](VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags ss, VkPipelineStageFlags ds_st, VkAccessFlags sa, VkAccessFlags da) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, sa, da, from, to,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        cmd_barrier(cmd, ss, ds_st, 0, 0, nullptr, 0, nullptr, 1, &b);
    };
    bar(img_p.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    bar(img_c.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    bar(img_o.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_WRITE_BIT);

    VkBufferImageCopy r_p{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kW, kH, 1}};
    VkBufferImageCopy r_c{p_bytes, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {16, 16, 1}};
    cmd_b2i(cmd, stage_buf, img_p.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r_p);
    cmd_b2i(cmd, stage_buf, img_c.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r_c);

    bar(img_p.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    bar(img_c.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

    CompositeConstants cc{};
    cc.eye_out_size[0] = kW; cc.eye_out_size[1] = kH;
    cc.periph_uv_extent[0] = 1.0f; cc.periph_uv_extent[1] = 1.0f;
    cc.periph_uv_min[0] = 0.5f / kW; cc.periph_uv_min[1] = 0.5f / kH;
    cc.periph_uv_max[0] = 1.0f - cc.periph_uv_min[0]; cc.periph_uv_max[1] = 1.0f - cc.periph_uv_min[1];
    cc.eval_uv_origin[0] = 0.25f; cc.eval_uv_origin[1] = 0.25f;
    cc.eval_uv_inv_size[0] = 2.0f; cc.eval_uv_inv_size[1] = 2.0f;
    cc.disp_bounds[0] = 0.25f; cc.disp_bounds[1] = 0.25f;
    cc.disp_bounds[2] = 0.75f; cc.disp_bounds[3] = 0.75f;
    cc.feather_uv[0] = 0.05f; cc.feather_uv[1] = 0.05f;

    cmd_bind_pipe(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p_c32);
    cmd_bind_ds(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, comp_pl, 0, 1, &ds, 0, nullptr);
    cmd_push(cmd, comp_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(cc), &cc);
    cmd_dispatch(cmd, (kW + 7) / 8, (kH + 7) / 8, 1);

    bar(img_o.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy r_o{p_bytes + c_bytes, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kW, kH, 1}};
    cmd_i2b(cmd, img_o.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stage_buf, 1, &r_o);
    end_cb(cmd);

    VkQueue queue = VK_NULL_HANDLE;
    get_queue(dev, q_family, 0, &queue);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
    check(q_submit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "Submit Vulkan composite test");
    q_wait(queue);

    const float* out_ptr = fptr + (kW * kH + 16 * 16) * 4;
    check(near_f(out_ptr[0], 0.0f) && near_f(out_ptr[2], 1.0f), "Vulkan composite corner is periphery (blue)");
    const float* mid = out_ptr + (16 * kW + 16) * 4;
    check(near_f(mid[0], 1.0f) && near_f(mid[2], 0.0f), "Vulkan composite center is center (red)");

    unmap_mem(dev, stage_mem);
    destroy_cp(dev, cpool, nullptr);
    destroy_dp(dev, dpool, nullptr);
    destroy_buf(dev, stage_buf, nullptr);
    free_mem(dev, stage_mem, nullptr);
    destroy_gpu_img(img_p);
    destroy_gpu_img(img_c);
    destroy_gpu_img(img_o);
    for (VkPipeline p : {p_pack, p_mv, p_ds, p_c16, p_c11, p_c8, p_c10, p_c32}) {
        if (p) destroy_pipe(dev, p, nullptr);
    }
    destroy_pl(dev, pack_pl, nullptr);
    destroy_pl(dev, comp_pl, nullptr);
    destroy_dsl(dev, pack_dsl, nullptr);
    destroy_dsl(dev, comp_dsl, nullptr);
    destroy_sampler(dev, sampler, nullptr);
    destroy_dev(dev, nullptr);
    destroy_inst(instance, nullptr);

    if (g_failures == 0) {
        std::printf("PASS: xrfg_foveated_vulkan_gpu_tests\n");
        return 0;
    }
    return 1;
}
