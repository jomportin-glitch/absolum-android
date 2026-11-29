// The present pass of a virtual swapchain: draws the game's image (a virtual swapchain image) into the host
// swapchain image rotated to the display's own orientation, manages the YUV 4:2:0 frame-history ring for Instant Replay
// and frame rewind, and draws the touch control overlay.
#pragma once

#include <vector>

#include "vk_bridge.h"

namespace nx::vk {

class PresentPass {
public:
    // Pipelines, descriptor pool, and sampling views for each virtual game image.
    bool init(VkDevice device, VkFormat format, const std::vector<VkImage>& game_images, VkExtent2D src_extent,
              bool scaled);
    // Views and framebuffers of the host images, and the mapping for `transform` (the swapchain's preTransform).
    bool set_targets(const std::vector<VkImage>& host_images, VkExtent2D extent, VkSurfaceTransformFlagBitsKHR transform);
    // Allocates or resizes (or frees) the YUV 4:2:0 frame history ring; must be called outside an active command buffer.
    void sync_history(int want_frames, int want_quality);
    // Draws game image `src` (or a buffered replay/rewind frame when `is_paused_redraw`) into host image `dst`.
    void record(VkCommandBuffer cb, uint32_t src, uint32_t dst, uint32_t slot = 0, bool is_paused_redraw = false);
    void destroy_targets();
    void destroy_history();
    void destroy();
    bool ready() const { return pipeline_ != VK_NULL_HANDLE; }
    bool has_history() const { return !hist_mems_.empty() && hist_cap_ > 0; }

private:
    struct HistImage {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkFramebuffer fb = VK_NULL_HANDLE;
    };

    bool try_alloc_history(int want_frames, uint32_t w, uint32_t h, int req_quality, bool use_yuv);

    static constexpr uint32_t kOverlaySlots = 3;
    VkDevice device_ = VK_NULL_HANDLE;
    VkFormat format_ = VK_FORMAT_UNDEFINED;
    VkExtent2D src_extent_{};
    VkRenderPass render_pass_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkPipeline pipeline_yuv_ = VK_NULL_HANDLE;
    VkPipeline overlay_pipeline_ = VK_NULL_HANDLE;
    VkRenderPass hist_encode_pass_ = VK_NULL_HANDLE;
    VkPipeline hist_encode_pipeline_ = VK_NULL_HANDLE;
    VkBuffer overlay_buf_ = VK_NULL_HANDLE;
    VkDeviceMemory overlay_mem_ = VK_NULL_HANDLE;
    uint8_t* overlay_ptr_ = nullptr;
    uint32_t overlay_stride_ = 0;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    std::vector<VkImage> src_images_;
    std::vector<VkImageView> src_views_;
    std::vector<VkDescriptorSet> present_sets_;
    std::vector<VkDescriptorSet> hist_encode_sets_;
    std::vector<VkImageView> dst_views_;
    std::vector<VkFramebuffer> framebuffers_;
    VkExtent2D extent_{};
    VkSurfaceTransformFlagBitsKHR transform_ = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    // Frame history ring for Instant Replay & visual rewind.
    std::vector<VkDeviceMemory> hist_mems_;
    std::vector<HistImage> hist_imgs_;
    bool hist_yuv_ = false;
    int hist_cap_ = 0;
    int hist_req_quality_ = -1;
    uint32_t hist_w_ = 0, hist_h_ = 0;
    int hist_head_ = 0;
    int hist_count_ = 0;
    uint64_t hist_total_seq_ = 0;
    int hist_failed_cap_ = 0;
    int hist_failed_qual_ = -1;
};

}  // namespace nx::vk
