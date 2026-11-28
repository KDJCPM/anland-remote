/*
 * Thin DRM render-node + GBM wrapper for the capture buffers.
 *
 * Every capture buffer is a linear, CPU-mappable GBM BO so the bridge can read
 * the composited desktop without EGL/GL. The BO fds are exported to the Anland
 * v3 daemon (SCM_RIGHTS) which hands them to the compositor.
 */
#ifndef ALR_GBM_DEVICE_H
#define ALR_GBM_DEVICE_H

#include <cstdint>
#include <string>
#include <vector>

struct gbm_bo;
struct gbm_device;

namespace alr {

class GbmDevice {
public:
    struct Buffer {
        struct gbm_bo* bo = nullptr;
        void* map = nullptr;
        size_t map_size = 0;
        uint32_t stride = 0;
        bool mmap_backed = false;
    };

    GbmDevice() = default;
    ~GbmDevice();

    GbmDevice(const GbmDevice&) = delete;
    GbmDevice& operator=(const GbmDevice&) = delete;

    /* Open the first usable DRM render node. Honours ALR_DRM_DEVICE. */
    bool open(std::string& error);
    void close();
    bool is_open() const { return gbm_ != nullptr; }

    int fd() const { return fd_; }
    struct gbm_device* device() const { return gbm_; }
    const std::string& node_path() const { return node_path_; }

    /* Allocate `count` linear, mappable, single-plane BOs of `drm_format`.
     * Any partially allocated state is released on failure. */
    bool allocate(uint32_t width, uint32_t height, uint32_t drm_format, int count,
                  std::vector<Buffer>& out, std::string& error);
    void release(std::vector<Buffer>& buffers);

private:
    int fd_ = -1;
    struct gbm_device* gbm_ = nullptr;
    std::string node_path_;
};

}  // namespace alr

#endif  // ALR_GBM_DEVICE_H
