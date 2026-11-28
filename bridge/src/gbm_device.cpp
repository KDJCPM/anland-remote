#include "gbm_device.h"

#include <dirent.h>
#include <fcntl.h>
#include <gbm.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "log.h"
#include "types.h"

namespace alr {
namespace {

std::vector<std::string> candidate_nodes() {
    std::vector<std::string> nodes;
    const char* env = std::getenv("ALR_DRM_DEVICE");
    if (env != nullptr && *env != '\0') nodes.emplace_back(env);
    nodes.emplace_back("/dev/dri/renderD128");
    nodes.emplace_back("/dev/dri/renderD129");
    nodes.emplace_back("/dev/dri/renderD130");
    nodes.emplace_back("/dev/dri/renderD131");

    DIR* dir = ::opendir("/dev/dri");
    if (dir != nullptr) {
        std::vector<std::string> found;
        struct dirent* entry;
        while ((entry = ::readdir(dir)) != nullptr) {
            if (std::strncmp(entry->d_name, "renderD", 7) == 0)
                found.emplace_back(std::string("/dev/dri/") + entry->d_name);
        }
        ::closedir(dir);
        std::sort(found.begin(), found.end());
        for (const std::string& path : found) nodes.push_back(path);
    }
    /* De-duplicate while preserving order. */
    std::vector<std::string> unique;
    for (const std::string& node : nodes) {
        if (std::find(unique.begin(), unique.end(), node) == unique.end())
            unique.push_back(node);
    }
    return unique;
}

}  // namespace

GbmDevice::~GbmDevice() { close(); }

bool GbmDevice::open(std::string& error) {
    close();
    std::string last_error = "no DRM render node found (/dev/dri/renderD*)";
    for (const std::string& node : candidate_nodes()) {
        int fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            last_error = node + ": " + std::strerror(errno);
            continue;
        }
        struct gbm_device* gbm = gbm_create_device(fd);
        if (gbm == nullptr) {
            last_error = node + ": gbm_create_device failed";
            ::close(fd);
            continue;
        }
        fd_ = fd;
        gbm_ = gbm;
        node_path_ = node;
        logf("capture: DRM render node %s", node.c_str());
        return true;
    }
    error = "cannot open a DRM render node (" + last_error +
            "); the bridge needs a GPU render node with linear dmabuf support "
            "(set ALR_DRM_DEVICE to override)";
    return false;
}

void GbmDevice::close() {
    if (gbm_ != nullptr) {
        gbm_device_destroy(gbm_);
        gbm_ = nullptr;
    }
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    node_path_.clear();
}

bool GbmDevice::allocate(uint32_t width, uint32_t height, uint32_t drm_format,
                         int count, std::vector<Buffer>& out, std::string& error) {
    release(out);
    out.clear();
    if (gbm_ == nullptr) {
        error = "GBM device is not open";
        return false;
    }
    if (count <= 0 || count > 8) {
        error = "invalid buffer count " + std::to_string(count);
        return false;
    }
    if (width == 0 || height == 0 || width > 16384 || height > 16384) {
        error = "invalid capture geometry " + std::to_string(width) + "x" +
                std::to_string(height);
        return false;
    }
    const uint32_t flags = GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING;
    if (!gbm_device_is_format_supported(gbm_, drm_format, flags)) {
        char message[128];
        std::snprintf(message, sizeof(message),
                      "GBM format 0x%08x is not supported for linear rendering on %s",
                      drm_format, node_path_.c_str());
        error = message;
        return false;
    }

    out.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        struct gbm_bo* bo = gbm_bo_create(gbm_, width, height, drm_format, flags);
        if (bo == nullptr) {
            error = "gbm_bo_create failed for a " + std::to_string(width) + "x" +
                    std::to_string(height) + " linear buffer";
            release(out);
            out.clear();
            return false;
        }
        Buffer buffer;
        buffer.bo = bo;
        buffer.stride = gbm_bo_get_stride(bo);
        if (buffer.stride < width * 4u) {
            error = "GBM stride " + std::to_string(buffer.stride) +
                    " is smaller than " + std::to_string(width * 4u) + " bytes";
            gbm_bo_destroy(bo);
            release(out);
            out.clear();
            return false;
        }
        static const bool force_gbm_map = [] {
            const char* v = std::getenv("ALR_GBM_FORCE_MAP");
            return v != nullptr && *v != '\0' && std::strcmp(v, "0") != 0;
        }();
        /* Prefer mmap()ing the exported dmabuf over gbm_bo_map(): some
         * Mesa-for-Android/KGSL builds crash in dri_flush() when a mapped
         * GBM BO is unmapped during a resolution change.  A direct CPU mapping
         * has identical semantics for our read-only capture and is torn down
         * with plain munmap(). */
        const size_t map_size = static_cast<size_t>(buffer.stride) * height;
        int dmabuf_fd = force_gbm_map ? -1 : gbm_bo_get_fd(bo);
        if (dmabuf_fd >= 0) {
            void* mapped = ::mmap(nullptr, map_size, PROT_READ, MAP_SHARED,
                                  dmabuf_fd, 0);
            const int mmap_errno = errno;
            ::close(dmabuf_fd);
            if (mapped != MAP_FAILED) {
                buffer.map = mapped;
                buffer.map_size = map_size;
                buffer.mmap_backed = true;
            } else {
                logf("capture: dmabuf mmap(%zu) failed: %s; using gbm_bo_map fallback",
                     map_size, std::strerror(mmap_errno));
            }
        } else if (!force_gbm_map) {
            logf("capture: gbm_bo_get_fd failed; using gbm_bo_map fallback");
        }
        if (buffer.map == nullptr) {
            uint32_t stride = 0;
            void* map_data = nullptr;
            void* mapped = gbm_bo_map(bo, 0, 0, width, height, GBM_BO_TRANSFER_READ,
                                      &stride, &map_data);
            if (mapped == nullptr) {
                error = "cannot map a linear GBM buffer (mmap and gbm_bo_map failed)";
                gbm_bo_destroy(bo);
                release(out);
                out.clear();
                return false;
            }
            buffer.map = mapped;
            buffer.stride = stride;
            buffer.mmap_backed = false;
        }
        out.push_back(buffer);
    }
    return true;
}

void GbmDevice::release(std::vector<Buffer>& buffers) {
    for (Buffer& buffer : buffers) {
        if (buffer.bo == nullptr) continue;
        if (buffer.map != nullptr) {
            if (buffer.mmap_backed) {
                ::munmap(buffer.map, buffer.map_size);
            } else {
                /* Mesa-for-Android/KGSL 27 can crash inside gbm_bo_unmap()'s
                 * dri_flush() when the BO was handed to a producer.  The
                 * mapping is released with the BO below; deliberately do not
                 * call the broken unmap path. */
                logf("capture: releasing gbm_bo_map fallback without gbm_bo_unmap");
            }
            buffer.map = nullptr;
        }
        gbm_bo_destroy(buffer.bo);
        buffer.bo = nullptr;
    }
    buffers.clear();
}

}  // namespace alr
