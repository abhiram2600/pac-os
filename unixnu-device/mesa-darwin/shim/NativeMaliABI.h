/*
 * NativeMaliABI.h -- the IOKit user-client contract shared by:
 *   component B (xf86drm_darwin.c, the Mesa-side libdrm replacement), and
 *   component A (the kernel Mali user-client, StallionAcceleratorClient::externalMethod).
 * Analogous to ForSheng's NativeAdrenoABI.h (tu-darwin-abi-dir).
 *
 * CONTRACT
 *   Service name : kStallionMaliServiceClass ("StallionAccelerator"); MetalPluginName "NativeMaliMetal".
 *   Selector     : the panthor ioctl id (enum drm_panthor_ioctl_id, 0..17) -- 1:1, no renumbering.
 *   Wire format  : IOConnectCallStructMethod(conn, selector, arg, _IOC_SIZE(req), arg, &outsz).
 *                  Every DRM_IOCTL_PANTHOR_* is DRM_IOWR(0x40+id, struct drm_panthor_<type>), so the
 *                  request and reply share one buffer (in-place) -- the exact drm_panthor_* struct from
 *                  include/drm-uapi/panthor_drm.h (which compiles unchanged on macOS; reuse it verbatim).
 *
 * POINTER-ARRAY WRINKLE (component A must handle):
 *   A few structs embed userspace pointers to sub-arrays via DRM_PANTHOR_OBJ_ARRAY(count, ptr):
 *     - drm_panthor_vm_bind.ops          (array of drm_panthor_vm_bind_op)
 *     - drm_panthor_group_submit.queue_submits (array of drm_panthor_queue_submit)
 *     - drm_panthor_queue_submit.syncs / bo_sync.ops (drm_panthor_sync_op[])
 *     - drm_panthor_dev_query pointer (pointer field) + group_create.queues
 *   IOConnectCallStructMethod cannot chase these host pointers. Options for component A:
 *     (a) the Mesa side flattens each array into its own IOConnectCall struct arg (preferred, explicit), or
 *     (b) pass the arrays as additional struct-input descriptors (IOConnectCallMethod with >1 struct via
 *         IOMemoryDescriptor). We take (a): xf86drm_darwin.c splits VM_BIND/GROUP_SUBMIT/BO_SYNC into a
 *         header selector + per-element selectors, OR packs arrays contiguously after the head struct and
 *         rewrites the embedded ptr fields to byte-offsets. Decision recorded in GPU-MALI-BRINGUP.md.
 */
#ifndef _PACOS_NATIVE_MALI_ABI_H_
#define _PACOS_NATIVE_MALI_ABI_H_

#define kStallionMaliServiceClass   "StallionAccelerator"
#define kStallionMaliMetalPlugin    "NativeMaliMetal"

/* Panthor ABI selectors arrive base-offset so they never collide with the
 * IOGPU/Metal methods the same client serves (method 7, 16, ...). Must match
 * kStallionMaliSelBase in StallionMobileDisplay.cpp. */
#define STALLION_MALI_SEL_BASE 0x1000u

/* selector == enum drm_panthor_ioctl_id; mirror it so A and B never drift */
enum stallion_mali_selector {
   STALLION_MALI_DEV_QUERY            = 0,
   STALLION_MALI_VM_CREATE            = 1,
   STALLION_MALI_VM_DESTROY           = 2,
   STALLION_MALI_VM_BIND              = 3,
   STALLION_MALI_VM_GET_STATE         = 4,
   STALLION_MALI_BO_CREATE            = 5,
   STALLION_MALI_BO_MMAP_OFFSET       = 6,
   STALLION_MALI_GROUP_CREATE         = 7,
   STALLION_MALI_GROUP_DESTROY        = 8,
   STALLION_MALI_GROUP_SUBMIT         = 9,
   STALLION_MALI_GROUP_GET_STATE      = 10,
   STALLION_MALI_TILER_HEAP_CREATE    = 11,
   STALLION_MALI_TILER_HEAP_DESTROY   = 12,
   STALLION_MALI_BO_SET_LABEL         = 13,
   STALLION_MALI_SET_USER_MMIO_OFFSET = 14,
   STALLION_MALI_BO_SYNC              = 15,
   STALLION_MALI_BO_QUERY_INFO        = 16,
   STALLION_MALI_SELECTOR_COUNT       = 17,
};

/* syncobj emulation lives host-side in xf86drm_darwin.c; these selectors (>=0x100, outside the panthor
 * id range) are used only if we choose to back fences with a kernel fence table instead of CPU waits. */
#define STALLION_MALI_SEL_FENCE_BASE 0x100

#endif /* _PACOS_NATIVE_MALI_ABI_H_ */
