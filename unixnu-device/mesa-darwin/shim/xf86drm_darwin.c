/*
 * xf86drm_darwin.c -- Darwin/macOS libdrm replacement for Mesa PanVK (pac-os / stallion).
 * Implements the <xf86drm.h> surface (see xf86drm.h shim) against the stallion Mali IOGPU
 * user-client over IOKit, per NativeMaliABI.h. Component B of the Metal->Vulkan->Mali port.
 *
 * Status: SKELETON. Dispatch + device/version fabrication wired; ioctl bodies route to
 * IOConnectCallStructMethod(selector = panthor ioctl id). Array-pointer translation for
 * VM_BIND/GROUP_SUBMIT/BO_SYNC is the remaining work (see NativeMaliABI.h wrinkle).
 */
#include "xf86drm.h"
#include "NativeMaliABI.h"
#include "drm-uapi/drm.h"            /* DRM_COMMAND_BASE */
#include <sys/ioccom.h>             /* macOS/BSD ioctl encoding: IOCPARM_LEN, cmd nr = (req & 0xff) -- Mesa builds panthor reqs with this same header */

#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <sys/stat.h>
#include <IOKit/IOKitLib.h>

/* One Mali connection per process (PanVK opens a single render node). fd is a token index. */
static io_connect_t g_mali_conn = MACH_PORT_NULL;

static io_connect_t
mali_conn(void)
{
   if (g_mali_conn != MACH_PORT_NULL)
      return g_mali_conn;
   io_service_t svc = IOServiceGetMatchingService(
      kIOMainPortDefault, IOServiceMatching(kStallionMaliServiceClass));
   if (!svc)
      return MACH_PORT_NULL;
   /* type 0 -> StallionAcceleratorClient (newUserClient type<0x50 path) */
   kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &g_mali_conn);
   IOObjectRelease(svc);
   if (kr != KERN_SUCCESS)
      g_mali_conn = MACH_PORT_NULL;
   return g_mali_conn;
}

/* ---- device open / version ---- */

int
drmOpenWithType(const char *name, const char *busid, int type)
{
   (void)name; (void)busid; (void)type;
   return mali_conn() != MACH_PORT_NULL ? 3 /* pseudo-fd token */ : -1;
}

drmVersionPtr
drmGetVersion(int fd)
{
   (void)fd;
   drmVersionPtr v = calloc(1, sizeof(*v));
   if (!v) return NULL;
   /* pan_kmod selects the panthor (CSF) backend when name == "panthor" */
   static char name[] = "panthor";
   static char date[] = "20231101";
   static char desc[] = "stallion-mali-csf";
   v->version_major = 1; v->version_minor = 5; v->version_patchlevel = 0;
   v->name = name; v->name_len = sizeof(name) - 1;
   v->date = date; v->date_len = sizeof(date) - 1;
   v->desc = desc; v->desc_len = sizeof(desc) - 1;
   return v;
}

void
drmFreeVersion(drmVersionPtr v) { free(v); }

/* ---- device enumeration (fabricate a single render node) ---- */

int
drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device)
{
   (void)fd; (void)flags;
   drmDevicePtr d = calloc(1, sizeof(*d));
   char **nodes = calloc(DRM_NODE_MAX, sizeof(char *));
   if (!d || !nodes) { free(d); free(nodes); return -ENOMEM; }
   nodes[DRM_NODE_RENDER]  = strdup("/dev/stallion-mali");   /* placeholder path; never opened on Darwin */
   d->nodes = nodes;
   d->available_nodes = (1 << DRM_NODE_RENDER);
   d->bustype = DRM_BUS_PLATFORM;
   d->drm.render_rdev  = makedev(226, 128);
   d->drm.primary_rdev = makedev(226, 0);
   *device = d;
   return 0;
}

void
drmFreeDevice(drmDevicePtr *device)
{
   if (!device || !*device) return;
   drmDevicePtr d = *device;
   if (d->nodes) { for (int i = 0; i < DRM_NODE_MAX; i++) free(d->nodes[i]); free(d->nodes); }
   free(d); *device = NULL;
}

/* ---- the core: panthor ioctl -> IOConnectCall(selector = id) ---- */

int
drmIoctl(int fd, unsigned long request, void *arg)
{
   (void)fd;
   io_connect_t c = mali_conn();
   if (c == MACH_PORT_NULL) { errno = ENODEV; return -1; }

   unsigned nr = (unsigned)(request & 0xff);   /* BSD _IOWR stores the cmd number in the low 8 bits */
   if (nr < DRM_COMMAND_BASE) { errno = EINVAL; return -1; }
   uint32_t id = (uint32_t)(nr - DRM_COMMAND_BASE);
   if (id >= STALLION_MALI_SELECTOR_COUNT) { errno = EINVAL; return -1; }
   uint32_t selector = STALLION_MALI_SEL_BASE + id;   /* keep clear of IOGPU/Metal selectors */

   size_t sz = IOCPARM_LEN(request);      /* all panthor ioctls are IOWR: one in/out struct */

   /* DEV_QUERY (id 0) carries a host `pointer` to a sub-struct the kernel fills.
    * We run in the caller's address space, so resolve it here: ask the kernel for
    * the sub-struct in a local buffer, then copy it to the user pointer and update
    * the reported size. (drm_panthor_dev_query = { u32 type; u32 size; u64 pointer; }) */
   if (id == STALLION_MALI_DEV_QUERY) {
      struct { uint32_t type; uint32_t size; uint64_t pointer; } *q = arg;
      unsigned char outbuf[512];
      size_t outsz = sizeof(outbuf);
      kern_return_t kr = IOConnectCallStructMethod(c, selector, q, sizeof(*q), outbuf, &outsz);
      if (kr != KERN_SUCCESS) { errno = EIO; return -1; }
      if (q->pointer != 0 && outsz > 0) {
         size_t n = q->size < outsz ? q->size : outsz;
         memcpy((void *)(uintptr_t)q->pointer, outbuf, n);
      }
      q->size = (uint32_t)outsz;          /* actual sub-struct size, per the uapi contract */
      return 0;
   }

   size_t outsz = sz;
   /* TODO(component A wrinkle): VM_BIND(3)/GROUP_SUBMIT(9)/BO_SYNC(15) embed OBJ_ARRAY user pointers;
    * flatten here (pack arrays after head + rewrite ptr->offset) before the call. For now pass head only. */
   kern_return_t kr = IOConnectCallStructMethod(c, selector, arg, sz, arg, &outsz);
   if (kr != KERN_SUCCESS) { errno = EIO; return -1; }
   return 0;
}

/* ---- prime / dmabuf: unsupported on Darwin (no cross-process BO sharing yet) ---- */
int drmPrimeHandleToFD(int fd, uint32_t h, uint32_t fl, int *pf){(void)fd;(void)h;(void)fl;(void)pf;errno=ENOSYS;return -1;}
int drmPrimeFDToHandle(int fd, int pf, uint32_t *h){(void)fd;(void)pf;(void)h;errno=ENOSYS;return -1;}
int drmCloseBufferHandle(int fd, uint32_t h){(void)fd;(void)h;return 0;}

/* ---- syncobj: host-side table; fences resolved via BO_SYNC/GROUP_SUBMIT completion.
 * Minimal placeholder: hand out monotonically increasing handles, waits succeed immediately.
 * Real impl ties handle -> Mali queue seqno and blocks on stallion_mali completion. ---- */
static uint32_t g_syncobj_next = 1;
int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle){(void)fd;(void)flags;*handle=g_syncobj_next++;return 0;}
int drmSyncobjDestroy(int fd, uint32_t handle){(void)fd;(void)handle;return 0;}
int drmSyncobjReset(int fd, const uint32_t *h, uint32_t n){(void)fd;(void)h;(void)n;return 0;}
int drmSyncobjSignal(int fd, const uint32_t *h, uint32_t n){(void)fd;(void)h;(void)n;return 0;}
int drmSyncobjExportSyncFile(int fd, uint32_t h, int *sf){(void)fd;(void)h;*sf=-1;return 0;}
int drmSyncobjImportSyncFile(int fd, uint32_t h, int sf){(void)fd;(void)h;(void)sf;return 0;}
int drmSyncobjTimelineWait(int fd, uint32_t *h, uint64_t *p, unsigned n, int64_t to, unsigned fl, uint32_t *first)
{(void)fd;(void)h;(void)p;(void)n;(void)to;(void)fl; if(first)*first=0; return 0;}
int drmSyncobjTransfer(int fd, uint32_t dh, uint64_t dp, uint32_t sh, uint64_t sp, uint32_t fl)
{(void)fd;(void)dh;(void)dp;(void)sh;(void)sp;(void)fl;return 0;}


/* ---- eventfd shim (sys/eventfd.h): macOS has none; pipe-backed. Only the unused JM
 * backend (panfrost_kmod.c) references these; the CSF/panthor path never calls them. ---- */
#include <sys/eventfd.h>
#include <unistd.h>
int eventfd(unsigned int initval, int flags)
{
   (void)flags;
   int fds[2];
   if (pipe(fds) != 0) return -1;
   for (unsigned i = 0; i < initval; i++) { uint64_t one = 1; (void)write(fds[1], &one, sizeof(one)); }
   /* return the read end; write end leaks but the JM path is never taken on stallion */
   return fds[0];
}
int eventfd_read(int fd, eventfd_t *value)
{
   eventfd_t v = 0; ssize_t n = read(fd, &v, sizeof(v));
   if (value) *value = v;
   return n == (ssize_t)sizeof(v) ? 0 : -1;
}
int eventfd_write(int fd, eventfd_t value)
{
   ssize_t n = write(fd, &value, sizeof(value));
   return n == (ssize_t)sizeof(value) ? 0 : -1;
}

/* ---- extra syncobj + cap bodies (Mesa util sync provider). Placeholder semantics like the rest:
 * fences resolve immediately; real impl ties handles to Mali queue seqnos. ---- */
int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd){(void)fd;(void)handle; if(obj_fd)*obj_fd=-1; return 0;}
int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle){(void)fd;(void)obj_fd; if(handle)*handle=g_syncobj_next++; return 0;}
int drmSyncobjWait(int fd, uint32_t *h, unsigned n, int64_t to, unsigned fl, uint32_t *first)
{(void)fd;(void)h;(void)n;(void)to;(void)fl; if(first)*first=0; return 0;}
int drmSyncobjTimelineSignal(int fd, const uint32_t *h, uint64_t *p, uint32_t n){(void)fd;(void)h;(void)p;(void)n;return 0;}
int drmSyncobjQuery2(int fd, uint32_t *h, uint64_t *p, uint32_t n, uint32_t fl){(void)fd;(void)h;(void)fl; for(uint32_t i=0;i<n&&p;i++)p[i]=0; return 0;}
int drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
   (void)fd;
   /* advertise syncobj + timeline so vk-runtime installs the timeline paths our placeholder handles */
   if (value) *value = (capability == DRM_CAP_SYNCOBJ || capability == DRM_CAP_SYNCOBJ_TIMELINE) ? 1 : 0;
   return 0;
}

/* ---- multi-device enumeration: we expose exactly one node (the stallion Mali) ---- */
int drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices)
{
   (void)flags;
   if (devices == NULL || max_devices <= 0)
      return 1;                       /* count query */
   drmDevicePtr d = NULL;
   if (drmGetDevice2(0, 0, &d) != 0)
      return -1;
   devices[0] = d;
   return 1;
}
void drmFreeDevices(drmDevicePtr devices[], int count)
{
   if (!devices) return;
   for (int i = 0; i < count; i++)
      if (devices[i]) drmFreeDevice(&devices[i]);
}
