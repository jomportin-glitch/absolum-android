#include "vk_present.h"

#include <algorithm>
#include <cstring>

#include "nvn/nvn_present_spirv.inc"
#include "touch_overlay_gpu.h"
#include "vk_bridge_shared.h"
#include "vk_gen.h"

namespace nx::vk {

namespace {

VkShaderModule shader(VkDevice device, const uint32_t* code, size_t bytes) {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = bytes;
    ci.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    p_vkCreateShaderModule(device, &ci, nullptr, &m);
    return m;
}

VkImageView view(VkDevice device, VkImage image, VkFormat format) {
    VkImageViewCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ci.image = image;
    ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ci.format = format;
    ci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView v = VK_NULL_HANDLE;
    p_vkCreateImageView(device, &ci, nullptr, &v);
    return v;
}

uint32_t find_mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    if (!bridge::physical()) return UINT32_MAX;
    VkPhysicalDeviceMemoryProperties mp{};
    p_vkGetPhysicalDeviceMemoryProperties(bridge::physical(), &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

void cmd_barrier(VkCommandBuffer cb, VkImage img, VkAccessFlags sa, VkAccessFlags da, VkImageLayout from,
                 VkImageLayout to, VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = sa;
    b.dstAccessMask = da;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    p_vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

bool make_render_pass(VkDevice device, VkFormat format, VkImageLayout final_layout, bool sync_shader_read,
                      VkRenderPass* out) {
    VkAttachmentDescription color{};
    color.format = format;
    color.samples = VK_SAMPLE_COUNT_1_BIT;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    color.finalLayout = final_layout;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkSubpassDependency deps[2]{};
    uint32_t dep_n = 1;
    if (sync_shader_read) {
        dep_n = 2;
        deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
        deps[0].dstSubpass = 0;
        deps[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[1].srcSubpass = 0;
        deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    } else {
        deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
        deps[0].dstSubpass = 0;
        deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    }
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &color;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    rpi.dependencyCount = dep_n;
    rpi.pDependencies = deps;
    return p_vkCreateRenderPass(device, &rpi, nullptr, out) == VK_SUCCESS;
}

bool make_pipe(VkDevice device, VkRenderPass rp, VkPipelineLayout lo, const uint32_t* vs_code, size_t vs_bytes,
               const uint32_t* fs_code, size_t fs_bytes, bool premul_blend, VkPipeline* out) {
    VkShaderModule vs = shader(device, vs_code, vs_bytes);
    VkShaderModule fs = shader(device, fs_code, fs_bytes);
    VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                 {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs;
    stages[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blend{};
    blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    if (premul_blend) {
        blend.blendEnable = VK_TRUE;
        blend.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        blend.colorBlendOp = VK_BLEND_OP_ADD;
        blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        blend.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &blend;
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gp.stageCount = 2;
    gp.pStages = stages;
    gp.pVertexInputState = &vin;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms;
    gp.pColorBlendState = &cb;
    gp.pDynamicState = &ds;
    gp.layout = lo;
    gp.renderPass = rp;
    VkResult r = p_vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gp, nullptr, out);
    p_vkDestroyShaderModule(device, vs, nullptr);
    p_vkDestroyShaderModule(device, fs, nullptr);
    return r == VK_SUCCESS;
}

}  // namespace

bool PresentPass::init(VkDevice device, VkFormat format, const std::vector<VkImage>& game_images, VkExtent2D src_extent,
                       bool scaled) {
    device_ = device;
    format_ = format;
    src_extent_ = src_extent;
    src_images_ = game_images;

    if (!make_render_pass(device, format, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, false, &render_pass_)) return false;

    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = (scaled || plat::instant_replay_active()) ? VK_FILTER_LINEAR : VK_FILTER_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (p_vkCreateSampler(device, &si, nullptr, &sampler_) != VK_SUCCESS) return false;

    VkDescriptorSetLayoutBinding b[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, &sampler_},
        {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dli.bindingCount = 2;
    dli.pBindings = b;
    if (p_vkCreateDescriptorSetLayout(device, &dli, nullptr, &set_layout_) != VK_SUCCESS) return false;
    VkPushConstantRange push{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PresentPush)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &set_layout_;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &push;
    if (p_vkCreatePipelineLayout(device, &pli, nullptr, &layout_) != VK_SUCCESS) return false;

    if (!make_pipe(device, render_pass_, layout_, kPresentVertex, sizeof kPresentVertex, kFragment, sizeof kFragment, false,
                   &pipeline_)) {
        pipeline_ = VK_NULL_HANDLE;
        return false;
    }
    if (!make_pipe(device, render_pass_, layout_, kOverlayVertex, sizeof kOverlayVertex, kOverlayFragment,
                   sizeof kOverlayFragment, true, &overlay_pipeline_)) {
        overlay_pipeline_ = VK_NULL_HANDLE;
    }
    if (!make_pipe(device, render_pass_, layout_, kPresentVertex, sizeof kPresentVertex, kFragmentYuv, sizeof kFragmentYuv,
                   false, &pipeline_yuv_)) {
        pipeline_yuv_ = VK_NULL_HANDLE;
        log("vk: YUV replay present pipeline unavailable");
    }
    if (make_render_pass(device, VK_FORMAT_R8_UNORM, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, true,
                         &hist_encode_pass_)) {
        if (!make_pipe(device, hist_encode_pass_, layout_, kPresentVertex, sizeof kPresentVertex, kHistEncodeYuv,
                       sizeof kHistEncodeYuv, false, &hist_encode_pipeline_)) {
            hist_encode_pipeline_ = VK_NULL_HANDLE;
        }
    }

    // Ring UBO buffer for per-frame touch overlay uniforms (and binding 1 completeness).
    uint32_t ubo_bytes = uint32_t(sizeof(OverlayShapeGpu) * kOverlayMax);
    overlay_stride_ = (ubo_bytes + 255u) & ~255u;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = VkDeviceSize(overlay_stride_) * kOverlaySlots;
    bci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (p_vkCreateBuffer(device, &bci, nullptr, &overlay_buf_) == VK_SUCCESS) {
        VkMemoryRequirements mr{};
        p_vkGetBufferMemoryRequirements(device, overlay_buf_, &mr);
        uint32_t mem_idx = find_mem_type(mr.memoryTypeBits,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mem_idx;
        void* mapped = nullptr;
        if (mem_idx != UINT32_MAX && p_vkAllocateMemory(device, &mai, nullptr, &overlay_mem_) == VK_SUCCESS &&
            p_vkBindBufferMemory(device, overlay_buf_, overlay_mem_, 0) == VK_SUCCESS &&
            p_vkMapMemory(device, overlay_mem_, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS) {
            overlay_ptr_ = static_cast<uint8_t*>(mapped);
        }
    }
    if (!overlay_ptr_) return false;

    const uint32_t total_sets = kOverlaySlots * 2;
    VkDescriptorPoolSize pool_sizes[2] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, total_sets},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, total_sets},
    };
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = total_sets;
    dpi.poolSizeCount = 2;
    dpi.pPoolSizes = pool_sizes;
    if (p_vkCreateDescriptorPool(device, &dpi, nullptr, &pool_) != VK_SUCCESS) return false;

    std::vector<VkDescriptorSetLayout> layouts(total_sets, set_layout_);
    std::vector<VkDescriptorSet> all_sets(total_sets);
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = pool_;
    dai.descriptorSetCount = total_sets;
    dai.pSetLayouts = layouts.data();
    if (p_vkAllocateDescriptorSets(device, &dai, all_sets.data()) != VK_SUCCESS) return false;
    present_sets_.assign(all_sets.begin(), all_sets.begin() + kOverlaySlots);
    hist_encode_sets_.assign(all_sets.begin() + kOverlaySlots, all_sets.end());

    for (uint32_t k = 0; k < uint32_t(game_images.size()); k++) src_views_.push_back(view(device, game_images[k], format));
    return true;
}

bool PresentPass::set_targets(const std::vector<VkImage>& host_images, VkExtent2D extent,
                              VkSurfaceTransformFlagBitsKHR transform) {
    destroy_targets();
    extent_ = extent;
    transform_ = transform;
    for (VkImage img : host_images) {
        VkImageView v = view(device_, img, format_);
        dst_views_.push_back(v);
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = render_pass_;
        fi.attachmentCount = 1;
        fi.pAttachments = &v;
        fi.width = extent.width;
        fi.height = extent.height;
        fi.layers = 1;
        VkFramebuffer fb = VK_NULL_HANDLE;
        if (p_vkCreateFramebuffer(device_, &fi, nullptr, &fb) != VK_SUCCESS) return false;
        framebuffers_.push_back(fb);
    }
    return true;
}

void PresentPass::destroy_history() {
    if (!device_) return;
    for (auto& hi : hist_imgs_) {
        if (hi.fb) p_vkDestroyFramebuffer(device_, hi.fb, nullptr);
        if (hi.view) p_vkDestroyImageView(device_, hi.view, nullptr);
        if (hi.image) p_vkDestroyImage(device_, hi.image, nullptr);
    }
    hist_imgs_.clear();
    for (VkDeviceMemory m : hist_mems_) {
        if (m) p_vkFreeMemory(device_, m, nullptr);
    }
    hist_mems_.clear();
    hist_yuv_ = false;
    hist_cap_ = 0;
    hist_req_quality_ = -1;
    hist_w_ = 0;
    hist_h_ = 0;
    hist_head_ = 0;
    hist_count_ = 0;
    hist_total_seq_ = 0;
    plat::set_frame_history_info(0, 0, 0, 0, false);
    plat::reset_frame_rewind();
}

bool PresentPass::try_alloc_history(int want_frames, uint32_t w, uint32_t h, int req_quality, bool use_yuv) {
    w &= ~1u;
    h &= ~1u;
    const uint32_t img_h = use_yuv ? (h + h / 2u) : h;

    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = use_yuv ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {w, img_h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = use_yuv ? (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)
                       : (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);

    hist_imgs_.assign(size_t(want_frames), HistImage{});
    VkMemoryRequirements req{};
    for (int i = 0; i < want_frames; i++) {
        if (p_vkCreateImage(device_, &ci, nullptr, &hist_imgs_[size_t(i)].image) != VK_SUCCESS) {
            destroy_history();
            return false;
        }
        if (i == 0) p_vkGetImageMemoryRequirements(device_, hist_imgs_[0].image, &req);
    }
    const uint64_t align = std::max<uint64_t>(req.alignment, 4096);
    const uint64_t stride = (req.size + align - 1) & ~(align - 1);
    const uint64_t est_total = stride * uint64_t(want_frames);
    const uint64_t budget = history_memory_budget_bytes();
    if (est_total > budget) {
        destroy_history();
        return false;
    }
    const uint32_t mem_idx = find_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mem_idx == UINT32_MAX) {
        destroy_history();
        return false;
    }
    constexpr uint64_t kMaxChunkBytes = 64ull << 20;
    const int per_chunk = std::max(1, int(kMaxChunkBytes / std::max<uint64_t>(stride, 1)));
    uint64_t total_bytes = 0;

    for (int base = 0; base < want_frames; base += per_chunk) {
        int cnt = std::min(per_chunk, want_frames - base);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = stride * uint64_t(cnt);
        ai.memoryTypeIndex = mem_idx;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (p_vkAllocateMemory(device_, &ai, nullptr, &mem) != VK_SUCCESS) {
            destroy_history();
            return false;
        }
        hist_mems_.push_back(mem);
        total_bytes += ai.allocationSize;
        for (int j = 0; j < cnt; j++) {
            HistImage& hi = hist_imgs_[size_t(base + j)];
            if (p_vkBindImageMemory(device_, hi.image, mem, stride * uint64_t(j)) != VK_SUCCESS) {
                destroy_history();
                return false;
            }
            hi.view = view(device_, hi.image, ci.format);
            if (!hi.view) {
                destroy_history();
                return false;
            }
            if (use_yuv) {
                VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
                fi.renderPass = hist_encode_pass_;
                fi.attachmentCount = 1;
                fi.pAttachments = &hi.view;
                fi.width = w;
                fi.height = img_h;
                fi.layers = 1;
                if (p_vkCreateFramebuffer(device_, &fi, nullptr, &hi.fb) != VK_SUCCESS) {
                    destroy_history();
                    return false;
                }
            }
        }
    }
    hist_yuv_ = use_yuv;
    hist_cap_ = want_frames;
    hist_req_quality_ = req_quality;
    hist_w_ = w;
    hist_h_ = h;
    hist_head_ = 0;
    hist_count_ = 0;
    hist_total_seq_ = 0;
    hist_failed_cap_ = 0;
    hist_failed_qual_ = -1;
    plat::set_frame_history_info(0, 0, w, h, use_yuv);
    log("vk: replay history ring allocated (%d frames @ %ux%u %s, %.1f MB in %zu chunk(s), budget %.0f MB)",
        want_frames, w, h, use_yuv ? "YUV420" : "RGBA8", double(total_bytes) / (1024.0 * 1024.0), hist_mems_.size(),
        double(budget) / (1024.0 * 1024.0));
    return true;
}

void PresentPass::sync_history(int want_frames, int want_quality) {
    want_quality = std::clamp(want_quality, 0, 3);
    if (want_frames <= 0) {
        if (!hist_mems_.empty()) {
            p_vkDeviceWaitIdle(device_);
            destroy_history();
        }
        hist_failed_cap_ = 0;
        hist_failed_qual_ = -1;
        return;
    }
    if (!hist_mems_.empty() && hist_cap_ == want_frames && hist_req_quality_ == want_quality) return;
    if (hist_mems_.empty() && hist_failed_cap_ == want_frames && hist_failed_qual_ == want_quality) return;
    if (!hist_mems_.empty()) {
        p_vkDeviceWaitIdle(device_);
        destroy_history();
    }
    if (!device_ || src_extent_.width == 0 || src_extent_.height == 0) return;

    const bool use_yuv = (hist_encode_pipeline_ != VK_NULL_HANDLE && pipeline_yuv_ != VK_NULL_HANDLE);
    uint32_t max_w = std::max(2u, src_extent_.width & ~1u);
    uint32_t max_h = std::max(2u, src_extent_.height & ~1u);
    uint32_t tier_w[4] = {std::min(640u, max_w), std::min(960u, max_w), std::min(1280u, max_w), std::min(1920u, max_w)};
    uint32_t tier_h[4] = {std::min(360u, max_h), std::min(540u, max_h), std::min(720u, max_h), std::min(1080u, max_h)};
    if (src_extent_.width <= 1360u) {
        tier_w[3] = std::min(1280u, max_w);
        tier_h[3] = std::min(720u, max_h);
    }
    for (int q = want_quality; q >= 0; q--) {
        if (q < want_quality && tier_w[q] == tier_w[q + 1] && tier_h[q] == tier_h[q + 1]) continue;
        if (try_alloc_history(want_frames, tier_w[q], tier_h[q], want_quality, use_yuv)) {
            if (q < want_quality)
                log("vk: replay history stepped down from tier %d to %ux%u", want_quality, tier_w[q], tier_h[q]);
            return;
        }
    }
    if (try_alloc_history(want_frames, 480u, 270u, want_quality, use_yuv)) return;
    hist_failed_cap_ = want_frames;
    hist_failed_qual_ = want_quality;
    log("vk: frame history allocation failed (%d frames, quality %d)", want_frames, want_quality);
}

void PresentPass::record(VkCommandBuffer cb, uint32_t src, uint32_t dst, uint32_t slot, bool is_paused_redraw) {
    const uint32_t ov_slot = slot % kOverlaySlots;
    const uint32_t ubo_bytes = uint32_t(sizeof(OverlayShapeGpu) * kOverlayMax);
    uint8_t* dst_ubo = overlay_ptr_ + size_t(ov_slot) * overlay_stride_;

    bool src_in_shader_layout = false;
    if (!is_paused_redraw) {
        cmd_barrier(cb, src_images_[src], VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                    VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        src_in_shader_layout = true;

        if (!hist_mems_.empty() && hist_cap_ > 0 && hist_yuv_ && hist_encode_pipeline_) {
            HistImage& hdst = hist_imgs_[size_t(hist_head_)];
            VkDescriptorImageInfo hii{sampler_, src_views_[src], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkDescriptorBufferInfo hbi{overlay_buf_, VkDeviceSize(ov_slot) * overlay_stride_, ubo_bytes};
            VkWriteDescriptorSet hw[2] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET},
            };
            hw[0].dstSet = hist_encode_sets_[ov_slot];
            hw[0].dstBinding = 0;
            hw[0].descriptorCount = 1;
            hw[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            hw[0].pImageInfo = &hii;
            hw[1].dstSet = hist_encode_sets_[ov_slot];
            hw[1].dstBinding = 1;
            hw[1].descriptorCount = 1;
            hw[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            hw[1].pBufferInfo = &hbi;
            p_vkUpdateDescriptorSets(device_, 2, hw, 0, nullptr);

            PresentPush hp{};
            hp.crop[0] = 0.0f;
            hp.crop[1] = 0.0f;
            hp.crop[2] = 1.0f;
            hp.crop[3] = 1.0f;
            hp.extra[0] = float(hist_w_);
            hp.extra[1] = float(hist_h_);

            const uint32_t img_h = hist_h_ + hist_h_ / 2u;
            VkRenderPassBeginInfo hrb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            hrb.renderPass = hist_encode_pass_;
            hrb.framebuffer = hdst.fb;
            hrb.renderArea = {{0, 0}, {hist_w_, img_h}};
            p_vkCmdBeginRenderPass(cb, &hrb, VK_SUBPASS_CONTENTS_INLINE);
            VkViewport hvp{0, 0, float(hist_w_), float(img_h), 0, 1};
            VkRect2D hsc{{0, 0}, {hist_w_, img_h}};
            p_vkCmdSetViewport(cb, 0, 1, &hvp);
            p_vkCmdSetScissor(cb, 0, 1, &hsc);
            p_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, hist_encode_pipeline_);
            p_vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &hist_encode_sets_[ov_slot], 0,
                                      nullptr);
            p_vkCmdPushConstants(cb, layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof hp,
                                 &hp);
            p_vkCmdDraw(cb, 3, 1, 0, 0);
            p_vkCmdEndRenderPass(cb);

            hist_head_ = (hist_head_ + 1) % hist_cap_;
            if (hist_count_ < hist_cap_) hist_count_++;
            hist_total_seq_++;
            plat::set_frame_history_info(hist_count_, hist_total_seq_, hist_w_, hist_h_, true);
        }
    }

    VkImageView show_view = src_views_[src];
    uint32_t show_w = src_extent_.width, show_h = src_extent_.height;
    bool use_yuv = false;
    if (is_paused_redraw && !hist_mems_.empty() && hist_count_ > 0) {
        if (plat::instant_replay_active()) {
            int off = std::clamp(plat::instant_replay_history_offset(), 0, hist_count_ - 1);
            int idx = (hist_head_ - 1 - off + hist_cap_ * 2) % hist_cap_;
            show_view = hist_imgs_[size_t(idx)].view;
            show_w = hist_w_;
            show_h = hist_h_;
            use_yuv = hist_yuv_ && pipeline_yuv_ != VK_NULL_HANDLE;
        } else if (int off = plat::frame_rewind_offset(); off > 0 && off < hist_count_) {
            int idx = (hist_head_ - 1 - off + hist_cap_ * 2) % hist_cap_;
            show_view = hist_imgs_[size_t(idx)].view;
            show_w = hist_w_;
            show_h = hist_h_;
            use_yuv = hist_yuv_ && pipeline_yuv_ != VK_NULL_HANDLE;
        }
    }
    if (!src_in_shader_layout && show_view == src_views_[src]) {
        cmd_barrier(cb, src_images_[src], VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                    VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        src_in_shader_layout = true;
    }

    std::memset(dst_ubo, 0, ubo_bytes);
    size_t ov_count = fill_touch_overlay_ubo(dst_ubo, is_paused_redraw);

    VkDescriptorImageInfo pii{sampler_, show_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorBufferInfo pbi{overlay_buf_, VkDeviceSize(ov_slot) * overlay_stride_, ubo_bytes};
    VkWriteDescriptorSet pw[2] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET},
    };
    pw[0].dstSet = present_sets_[ov_slot];
    pw[0].dstBinding = 0;
    pw[0].descriptorCount = 1;
    pw[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    pw[0].pImageInfo = &pii;
    pw[1].dstSet = present_sets_[ov_slot];
    pw[1].dstBinding = 1;
    pw[1].descriptorCount = 1;
    pw[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    pw[1].pBufferInfo = &pbi;
    p_vkUpdateDescriptorSets(device_, 2, pw, 0, nullptr);

    static const float kRot[4][6] = {{1, 0, 0, 1, 0, 0}, {0, -1, 1, 0, 0, 1}, {-1, 0, 0, -1, 1, 1}, {0, 1, -1, 0, 1, 0}};
    int r_disp = transform_ == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR    ? 1
                 : transform_ == VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR ? 2
                 : transform_ == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR ? 3
                                                                         : 0;
    float replay_zoom = 1.0f, replay_cx = 0.5f, replay_cy = 0.5f;
    int replay_rot = 0;
    const bool replay_on = plat::instant_replay_active();
    if (replay_on) plat::instant_replay_camera(replay_zoom, replay_cx, replay_cy, &replay_rot);
    int r = (r_disp + replay_rot) & 3;
    PresentPush p{};
    std::memcpy(p.rot, kRot[r], 4 * sizeof(float));
    p.off[0] = kRot[r][4];
    p.off[1] = kRot[r][5];
    bool sideways = (r == 1 || r == 3);
    float tw = float(sideways ? extent_.height : extent_.width);
    float th = float(sideways ? extent_.width : extent_.height);
    const int fill = replay_on ? 0 : plat::present_stretch_mode();

    float cw = float(show_w), ch = float(show_h);
    p.crop[0] = 0.0f;
    p.crop[1] = 0.0f;
    p.crop[2] = 1.0f;
    p.crop[3] = 1.0f;
    if (fill == 2 && tw > 0.0f && th > 0.0f && cw > 0.0f && ch > 0.0f) {
        const float over = std::max(tw / cw, th / ch);
        const float fx = std::min(1.0f, tw / (cw * over));
        const float fy = std::min(1.0f, th / (ch * over));
        p.crop[0] = (1.0f - fx) * 0.5f;
        p.crop[1] = (1.0f - fy) * 0.5f;
        p.crop[2] = fx;
        p.crop[3] = fy;
        cw *= fx;
        ch *= fy;
    }
    p.extra[0] = float(hist_w_);
    p.extra[1] = float(hist_h_);

    float base_scale = (cw > 0.0f && ch > 0.0f) ? std::min(tw / cw, th / ch) : 1.0f;
    float bw = fill ? 1.0f : (cw * base_scale / std::max(tw, 1.0f));
    float bh = fill ? 1.0f : (ch * base_scale / std::max(th, 1.0f));
    if (replay_on && replay_zoom > 1.001f) {
        const float mag_w = cw * base_scale * replay_zoom;
        const float mag_h = ch * base_scale * replay_zoom;
        bw = std::min(1.0f, mag_w / std::max(tw, 1.0f));
        bh = std::min(1.0f, mag_h / std::max(th, 1.0f));
        const float vw = std::min(1.0f, (bw * tw) / std::max(mag_w, 1.0f));
        const float vh = std::min(1.0f, (bh * th) / std::max(mag_h, 1.0f));
        const float cx = std::clamp(replay_cx, 0.5f * vw, 1.0f - 0.5f * vw);
        const float cy = std::clamp(replay_cy, 0.5f * vh, 1.0f - 0.5f * vh);
        p.crop[0] += p.crop[2] * (cx - 0.5f * vw);
        p.crop[1] += p.crop[3] * (cy - 0.5f * vh);
        p.crop[2] *= vw;
        p.crop[3] *= vh;
    }
    p.box[0] = (1.0f - bw) * 0.5f;
    p.box[1] = (1.0f - bh) * 0.5f;
    p.box[2] = bw;
    p.box[3] = bh;
    p.off[2] = float(ov_count);
    p.off[3] = th > 0.0f ? (tw / th) : (16.0f / 9.0f);

    VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rb.renderPass = render_pass_;
    rb.framebuffer = framebuffers_[dst];
    rb.renderArea = {{0, 0}, extent_};
    p_vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport v{0, 0, float(extent_.width), float(extent_.height), 0, 1};
    VkRect2D sc{{0, 0}, extent_};
    p_vkCmdSetViewport(cb, 0, 1, &v);
    p_vkCmdSetScissor(cb, 0, 1, &sc);
    VkPipeline main_pipe = use_yuv ? pipeline_yuv_ : pipeline_;
    p_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, main_pipe);
    p_vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &present_sets_[ov_slot], 0, nullptr);
    p_vkCmdPushConstants(cb, layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
    p_vkCmdDraw(cb, 3, 1, 0, 0);
    if (ov_count > 0 && overlay_pipeline_) {
        if (replay_rot != 0) {
            bool dside = (r_disp == 1 || r_disp == 3);
            float dtw = float(dside ? extent_.height : extent_.width);
            float dth = float(dside ? extent_.width : extent_.height);
            PresentPush op{};
            std::memcpy(op.rot, kRot[r_disp], 4 * sizeof(float));
            op.off[0] = kRot[r_disp][4];
            op.off[1] = kRot[r_disp][5];
            op.off[2] = float(ov_count);
            op.off[3] = dth > 0.0f ? (dtw / dth) : (16.0f / 9.0f);
            p_vkCmdPushConstants(cb, layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof op,
                                 &op);
        }
        p_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, overlay_pipeline_);
        p_vkCmdDraw(cb, 6, uint32_t(ov_count), 0, 0);
    }
    p_vkCmdEndRenderPass(cb);

    if (src_in_shader_layout) {
        cmd_barrier(cb, src_images_[src], VK_ACCESS_SHADER_READ_BIT,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    }
}

void PresentPass::destroy_targets() {
    for (VkFramebuffer f : framebuffers_) p_vkDestroyFramebuffer(device_, f, nullptr);
    for (VkImageView v : dst_views_) p_vkDestroyImageView(device_, v, nullptr);
    framebuffers_.clear();
    dst_views_.clear();
}

void PresentPass::destroy() {
    if (!device_) return;
    destroy_targets();
    destroy_history();
    for (VkImageView v : src_views_) p_vkDestroyImageView(device_, v, nullptr);
    src_views_.clear();
    if (pool_) p_vkDestroyDescriptorPool(device_, pool_, nullptr);
    if (hist_encode_pipeline_) p_vkDestroyPipeline(device_, hist_encode_pipeline_, nullptr);
    if (hist_encode_pass_) p_vkDestroyRenderPass(device_, hist_encode_pass_, nullptr);
    if (overlay_pipeline_) p_vkDestroyPipeline(device_, overlay_pipeline_, nullptr);
    if (pipeline_yuv_) p_vkDestroyPipeline(device_, pipeline_yuv_, nullptr);
    if (pipeline_) p_vkDestroyPipeline(device_, pipeline_, nullptr);
    if (layout_) p_vkDestroyPipelineLayout(device_, layout_, nullptr);
    if (set_layout_) p_vkDestroyDescriptorSetLayout(device_, set_layout_, nullptr);
    if (overlay_buf_) p_vkDestroyBuffer(device_, overlay_buf_, nullptr);
    if (overlay_mem_) {
        if (overlay_ptr_) p_vkUnmapMemory(device_, overlay_mem_);
        p_vkFreeMemory(device_, overlay_mem_, nullptr);
    }
    if (sampler_) p_vkDestroySampler(device_, sampler_, nullptr);
    if (render_pass_) p_vkDestroyRenderPass(device_, render_pass_, nullptr);
    *this = PresentPass{};
}

}  // namespace nx::vk
