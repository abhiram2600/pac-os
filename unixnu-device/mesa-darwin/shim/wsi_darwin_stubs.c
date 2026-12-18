/*
 * wsi_darwin_stubs.c -- pac-os (macOS). The DRM/KMS WSI backend (wsi_common_drm.c)
 * is excluded on macOS (no libdrm KMS). wsi_common.c still references these DRM-WSI
 * helpers under #ifdef HAVE_LIBDRM, but they are only *called* for DRM swapchains,
 * which we never create (PanVK renders offscreen; the XNU driver scans out). Provide
 * link stubs so the dylib links; each fails safely if ever reached.
 */
#include "wsi_common_private.h"

VkResult
wsi_create_image(const struct wsi_swapchain *chain,
                 const struct wsi_image_info *info,
                 struct wsi_image *image)
{
   (void)chain; (void)info; (void)image;
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

VkResult
wsi_create_sync_for_dma_buf_wait(const struct wsi_swapchain *chain,
                                 const struct wsi_image *image,
                                 enum vk_sync_features sync_features,
                                 struct vk_sync **sync_out)
{
   (void)chain; (void)image; (void)sync_features; if (sync_out) *sync_out = NULL;
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

VkResult
wsi_create_sync_for_image_syncobj(const struct wsi_swapchain *chain,
                                  const struct wsi_image *image,
                                  enum vk_sync_features req_features,
                                  struct vk_sync **sync_out)
{
   (void)chain; (void)image; (void)req_features; if (sync_out) *sync_out = NULL;
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

void
wsi_destroy_image_explicit_sync_drm(const struct wsi_swapchain *chain,
                                    struct wsi_image *image)
{
   (void)chain; (void)image;
}

bool
wsi_device_matches_drm_fd(VkPhysicalDevice pdevice, int drm_fd)
{
   (void)pdevice; (void)drm_fd;
   return false;
}

VkResult
wsi_drm_configure_image(const struct wsi_swapchain *chain,
                        const VkSwapchainCreateInfoKHR *pCreateInfo,
                        const struct wsi_drm_image_params *params,
                        struct wsi_image_info *info)
{
   (void)chain; (void)pCreateInfo; (void)params; (void)info;
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

bool
wsi_drm_image_needs_buffer_blit(const struct wsi_device *wsi,
                                const struct wsi_drm_image_params *params)
{
   (void)wsi; (void)params;
   return false;
}

VkResult
wsi_drm_init_swapchain_implicit_sync(struct wsi_swapchain *chain)
{
   (void)chain;
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

VkResult
wsi_signal_dma_buf_from_semaphore(const struct wsi_swapchain *chain,
                                  const struct wsi_image *image)
{
   (void)chain; (void)image;
   return VK_ERROR_FEATURE_NOT_PRESENT;
}
