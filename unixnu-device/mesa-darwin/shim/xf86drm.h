/*
 * Darwin/macOS libdrm compatibility shim for Mesa PanVK (pac-os / stallion).
 * Replaces Linux libdrm <xf86drm.h>. Declares only the surface PanVK's lib +
 * vulkan driver actually use. Bodies live in xf86drm_darwin.c, routed to the
 * stallion Mali IOGPU user-client (component B of the Metal->Vulkan->Mali port).
 * On Linux this file does not exist; here it stands in for libdrm.
 */
#ifndef _PACOS_XF86DRM_SHIM_H_
#define _PACOS_XF86DRM_SHIM_H_

#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* ---- drm node kinds (libdrm drm.h) ---- */
#define DRM_NODE_PRIMARY 0
#define DRM_NODE_CONTROL 1
#define DRM_NODE_RENDER  2
#define DRM_NODE_MAX     3

#define DRM_BUS_PCI      0
#define DRM_BUS_PLATFORM 2

/* ---- drmVersion ---- */
typedef struct _drmVersion {
   int    version_major;
   int    version_minor;
   int    version_patchlevel;
   int    name_len;
   char  *name;
   int    date_len;
   char  *date;
   int    desc_len;
   char  *desc;
} drmVersion, *drmVersionPtr;

/* ---- drmDevice (subset PanVK touches: nodes[], available_nodes, drm.*_rdev) ---- */
typedef struct _drmPciBusInfo    { uint16_t domain; uint8_t bus, dev, func; } drmPciBusInfo, *drmPciBusInfoPtr;
typedef struct _drmPlatformBusInfo { char fullname[512]; } drmPlatformBusInfo, *drmPlatformBusInfoPtr;

typedef struct _drmDevice {
   char       **nodes;              /* DRM_NODE_MAX entries */
   int          available_nodes;    /* bitmask of 1<<DRM_NODE_* */
   int          bustype;
   union {
      drmPciBusInfoPtr      pci;
      drmPlatformBusInfoPtr platform;
   } businfo;
   union {
      void *pci;
      void *platform;
   } deviceinfo;
   struct {
      dev_t primary_rdev;
      dev_t render_rdev;
   } drm;
} drmDevice, *drmDevicePtr;

/* ---- core ---- */
extern int           drmIoctl(int fd, unsigned long request, void *arg);
extern int           drmOpenWithType(const char *name, const char *busid, int type);
extern drmVersionPtr drmGetVersion(int fd);
extern void          drmFreeVersion(drmVersionPtr v);
extern int           drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device);
extern void          drmFreeDevice(drmDevicePtr *device);

/* ---- prime / handles (stubbed on Darwin: no dmabuf) ---- */
extern int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd);
extern int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle);
extern int drmCloseBufferHandle(int fd, uint32_t handle);

/* ---- syncobj (mapped onto stallion Mali fences) ---- */
#define DRM_SYNCOBJ_CREATE_SIGNALED (1 << 0)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL         (1 << 0)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT  (1 << 1)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE   (1 << 2)

extern int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle);
extern int drmSyncobjDestroy(int fd, uint32_t handle);
extern int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t count);
extern int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t count);
extern int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd);
extern int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd);
extern int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points,
                                  unsigned num_handles, int64_t timeout_nsec,
                                  unsigned flags, uint32_t *first_signaled);
extern int drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point,
                              uint32_t src_handle, uint64_t src_point, uint32_t flags);


/* ---- drm caps ---- */
#define DRM_CAP_SYNCOBJ          0x13
#define DRM_CAP_SYNCOBJ_TIMELINE 0x14
extern int drmGetCap(int fd, uint64_t capability, uint64_t *value);

/* ---- extra syncobj entry points used by Mesa's util sync provider (src/util/u_sync_provider.c) ---- */
extern int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd);
extern int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle);
extern int drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles,
                          int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled);
extern int drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points,
                                    uint32_t handle_count);
extern int drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points,
                            uint32_t handle_count, uint32_t flags);


/* ---- multi-device enumeration (vk_instance.c) ---- */
extern int  drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices);
extern void drmFreeDevices(drmDevicePtr devices[], int count);

#if defined(__cplusplus)
}
#endif
#endif /* _PACOS_XF86DRM_SHIM_H_ */
