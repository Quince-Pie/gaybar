#include "points.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xf86drm.h>
static int io(int ret)
{
    return ret < 0 ? (ret == -1 ? -errno : ret) : 0;
}
int gb_gpu_sync_status(int fd, uint64_t *timestamp)
{
    if (timestamp)
        *timestamp = 0;
    if (fd < 0)
        return fd == -1 ? 0 : -EINVAL;
    struct sync_fence_info fences[4];
    struct sync_file_info info = {};
    if (timestamp) {
        info.num_fences = 4;
        info.sync_fence_info = (uintptr_t)fences;
    }
    int r;
    for (;;) {
        r = ioctl(fd, SYNC_IOC_FILE_INFO, &info);
        if (r >= 0)
            break;
        if (errno == EINTR)
            continue;
        if (errno == EINVAL && info.sync_fence_info) {
            info = (struct sync_file_info){};
            continue;
        }
        return -errno;
    }
    if (info.status <= 0)
        return info.status < 0 ? info.status : 1;
    if (timestamp && info.sync_fence_info && info.num_fences <= 4)
        for (unsigned i = 0; i < info.num_fences; ++i) {
            if (fences[i].status <= 0 || !fences[i].timestamp_ns) {
                *timestamp = 0;
                break;
            }
            if (fences[i].timestamp_ns > *timestamp)
                *timestamp = fences[i].timestamp_ns;
        }
    return 0;
}
int gb_gpu_points_open(struct gb_gpu_points *p, dev_t node)
{
    drmDevicePtr dev = nullptr;
    int r = drmGetDeviceFromDevId(node, 0, &dev);
    if (r)
        return r;
    if (!(dev->available_nodes & (1 << DRM_NODE_RENDER)))
        r = -ENODEV;
    else {
        p->drm = open(dev->nodes[DRM_NODE_RENDER], O_RDWR | O_CLOEXEC);
        if (p->drm < 0)
            r = -errno;
    }
    drmFreeDevice(&dev);
    if (r)
        return r;
    struct stat st;
    if (fstat(p->drm, &st) < 0)
        return -errno;
    if (!S_ISCHR(st.st_mode) || st.st_rdev != node ||
        drmGetNodeTypeFromFd(p->drm) != DRM_NODE_RENDER)
        return -ESTALE;
    if ((r = io(drmSyncobjCreate(p->drm, 0, &p->acquire))) ||
        (r = io(drmSyncobjCreate(p->drm, 0, &p->release))))
        return r;
    p->bridge = 0;
    return 0;
}
static int ensure_bridge(struct gb_gpu_points *p)
{
    return p->bridge ? 0 : io(drmSyncobjCreate(p->drm, 0, &p->bridge));
}
void gb_gpu_points_close(struct gb_gpu_points *p)
{
    if (p->event >= 0)
        (void)close(p->event);
    if (p->drm >= 0) {
        if (p->acquire)
            (void)drmSyncobjDestroy(p->drm, p->acquire);
        if (p->release)
            (void)drmSyncobjDestroy(p->drm, p->release);
        if (p->bridge)
            (void)drmSyncobjDestroy(p->drm, p->bridge);
        (void)close(p->drm);
    }
    *p = (struct gb_gpu_points){.drm = -1, .event = -1};
}
int gb_gpu_points_export(struct gb_gpu_points *p, bool acquire, int *fd)
{
    return io(drmSyncobjHandleToFD(p->drm, acquire ? p->acquire : p->release, fd));
}
int gb_gpu_points_ready(struct gb_gpu_points *p)
{
    if (!p->point)
        return 0;
    uint32_t handles[] = {p->acquire, p->release};
    uint64_t points[] = {p->point, p->point};
    int r = io(drmSyncobjTimelineWait(
        p->drm, handles, points, 2, 0,
        DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, nullptr));
    return r == -ETIME ? -EBUSY : r;
}
int gb_gpu_points_previous(struct gb_gpu_points *p, int *sync_file)
{
    *sync_file = -1;
    if (!p->point)
        return 0;
    int r = ensure_bridge(p);
    if (!r)
        r = io(drmSyncobjTransfer(p->drm, p->bridge, 0, p->release, p->point, 0));
    return r ? r : io(drmSyncobjExportSyncFile(p->drm, p->bridge, sync_file));
}
int gb_gpu_points_completion(struct gb_gpu_points *p, int *sync_file)
{
    if (!p->bridge)
        return -EINVAL;
    return io(drmSyncobjExportSyncFile(p->drm, p->bridge, sync_file));
}
int gb_gpu_points_release_event(struct gb_gpu_points *p, uint64_t point, int *out)
{
    if (!p || !out || !point || point != p->point)
        return -ESTALE;
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd < 0)
        return -errno;
    int r;
    do {
        r = io(drmSyncobjEventfd(p->drm, p->release, point, fd, 0));
    } while (r == -EINTR);
    if (r)
        close(fd);
    else
        *out = fd;
    return r;
}
int gb_gpu_points_publish(struct gb_gpu_points *p, int sync, uint64_t sequence, bool notify_both)
{
    if (!sequence || sequence <= p->point || (notify_both && p->event < 0))
        return -EINVAL;
    int r;
    if (sync < 0)
        r = io(drmSyncobjTimelineSignal(p->drm, &p->acquire, &sequence, 1));
    else {
        r = ensure_bridge(p);
        if (!r)
            r = io(drmSyncobjImportSyncFile(p->drm, p->bridge, sync));
        if (!r)
            r = io(drmSyncobjTransfer(p->drm, p->acquire, sequence, p->bridge, 0, 0));
    }
    if (!r && notify_both)
        r = io(drmSyncobjEventfd(p->drm, p->acquire, sequence, p->event, 0));
    if (!r && notify_both)
        r = io(drmSyncobjEventfd(p->drm, p->release, sequence, p->event, 0));
    if (!r)
        p->point = sequence;
    return r;
}
int gb_gpu_points_arm_timeline(struct gb_gpu_points *p, uint64_t sequence, bool notify_both)
{
    if (!sequence || sequence <= p->point || (notify_both && p->event < 0))
        return -EINVAL;
    int r = 0;
    if (notify_both)
        r = io(drmSyncobjEventfd(p->drm, p->acquire, sequence, p->event, 0));
    if (!r && notify_both)
        r = io(drmSyncobjEventfd(p->drm, p->release, sequence, p->event, 0));
    if (!r)
        p->point = sequence;
    return r;
}
int gb_gpu_points_acquire_status(struct gb_gpu_points *p, uint64_t *timestamp)
{
    if (timestamp)
        *timestamp = 0;
    if (!p || p->drm < 0)
        return -EINVAL;
    if (!p->point)
        return 0;
    int r = io(drmSyncobjTimelineWait(p->drm, &p->acquire, &p->point, 1, 0,
                                      DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, nullptr));
    if (r == -ETIME)
        return 1;
    if (r)
        return r;
    r = ensure_bridge(p);
    if (!r)
        r = io(drmSyncobjTransfer(p->drm, p->bridge, 0, p->acquire, p->point, 0));
    int fd = -1;
    if (!r)
        r = io(drmSyncobjExportSyncFile(p->drm, p->bridge, &fd));
    if (r)
        return r;
    r = gb_gpu_sync_status(fd, timestamp);
    (void)close(fd);
    return r;
}
