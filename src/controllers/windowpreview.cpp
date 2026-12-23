// SPDX-License-Identifier: BSD-3-Clause

#include "windowpreview.h"

#include <QImage>

#include <wayland-client.h>
#include <wayland-hyprland-toplevel-export-v1-client-protocol.h>

#include <chrono>
#include <cstring>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

namespace
{
using Manager = hyprland_toplevel_export_manager_v1;
using Frame = hyprland_toplevel_export_frame_v1;

// Each one-shot capture owns its connection. A closing window can leave the
// frame request unanswered, so never dispatch it on Qt's display connection.
struct Capture
{
    wl_display *display = wl_display_connect(nullptr);
    wl_registry *registry = nullptr;
    wl_shm *shm = nullptr;
    Manager *manager = nullptr;
    Frame *frame = nullptr;
    wl_buffer *buffer = nullptr;
    void *pixels = MAP_FAILED;
    int length = 0;
    uint32_t format = 0, width = 0, height = 0, stride = 0;
    bool inverted = false;
    bool finished = false;
    bool ready = false;

    ~Capture()
    {
        if (buffer)
            wl_buffer_destroy(buffer);
        if (pixels != MAP_FAILED)
            munmap(pixels, length);
        if (frame)
            hyprland_toplevel_export_frame_v1_destroy(frame);
        if (manager)
            hyprland_toplevel_export_manager_v1_destroy(manager);
        if (shm)
            wl_shm_destroy(shm);
        if (registry)
            wl_registry_destroy(registry);
        if (display)
            wl_display_disconnect(display);
    }

    bool allocateBuffer()
    {
        // A single 8K 32-bit frame fits this bound. Reject invalid strides
        // and lengths before converting the protocol values to signed sizes.
        constexpr uint32_t maxBytes = 128 * 1024 * 1024;
        if (!width || !height || stride % 4 || width > stride / 4 || stride > maxBytes / height)
            return false;

        length = static_cast<int>(stride * height);
        const int fd = memfd_create("marina-preview", MFD_CLOEXEC);
        if (fd < 0)
            return false;
        if (ftruncate(fd, length) == 0)
            pixels = mmap(nullptr, length, PROT_READ, MAP_SHARED, fd, 0);

        if (pixels != MAP_FAILED)
        {
            auto *pool = wl_shm_create_pool(shm, fd, length);
            if (pool)
            {
                buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride, format);
                wl_shm_pool_destroy(pool);
            }
        }
        close(fd);
        return buffer != nullptr;
    }

    bool capture(uint32_t handle)
    {
        static const wl_registry_listener globals = {
            [](void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t) {
                auto &self = *static_cast<Capture *>(data);
                if (std::strcmp(interface, wl_shm_interface.name) == 0)
                    self.shm = static_cast<wl_shm *>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
                else if (std::strcmp(interface, hyprland_toplevel_export_manager_v1_interface.name) == 0)
                    self.manager = static_cast<Manager *>(wl_registry_bind(registry, name,
                        &hyprland_toplevel_export_manager_v1_interface, 1));
            },
            [](void *, wl_registry *, uint32_t) {}
        };
        static const hyprland_toplevel_export_frame_v1_listener events = {
            .buffer = [](void *data, Frame *, uint32_t format, uint32_t w, uint32_t h, uint32_t stride) {
                auto &self = *static_cast<Capture *>(data);
                self.format = format;
                self.width = w;
                self.height = h;
                self.stride = stride;
            },
            .damage = [](void *, Frame *, uint32_t, uint32_t, uint32_t, uint32_t) {},
            .flags = [](void *data, Frame *, uint32_t flags) {
                static_cast<Capture *>(data)->inverted = flags & HYPRLAND_TOPLEVEL_EXPORT_FRAME_V1_FLAGS_Y_INVERT;
            },
            .ready = [](void *data, Frame *, uint32_t, uint32_t, uint32_t) {
                auto &self = *static_cast<Capture *>(data);
                self.ready = self.finished = true;
            },
            .failed = [](void *data, Frame *) { static_cast<Capture *>(data)->finished = true; },
            .linux_dmabuf = [](void *, Frame *, uint32_t, uint32_t, uint32_t) {},
            .buffer_done = [](void *data, Frame *frame) {
                auto &self = *static_cast<Capture *>(data);
                if (self.allocateBuffer())
                    hyprland_toplevel_export_frame_v1_copy(frame, self.buffer, 1);
                else
                    self.finished = true;
            }
        };

        if (!display || !(registry = wl_display_get_registry(display)))
            return false;
        wl_registry_add_listener(registry, &globals, this);
        if (wl_display_roundtrip(display) < 0 || !manager || !shm)
            return false;

        frame = hyprland_toplevel_export_manager_v1_capture_toplevel(manager, 0, handle);
        if (!frame)
            return false;
        hyprland_toplevel_export_frame_v1_add_listener(frame, &events, this);
        using namespace std::chrono;
        const auto deadline = steady_clock::now() + seconds(1);
        pollfd socket{wl_display_get_fd(display), POLLIN, 0};
        while (!finished)
        {
            const auto remaining = duration_cast<milliseconds>(deadline - steady_clock::now()).count();
            if (remaining <= 0 || wl_display_flush(display) < 0 || poll(&socket, 1, remaining) <= 0
                || wl_display_dispatch(display) < 0)
                return false;
        }
        return ready && buffer;
    }
};

QImage::Format imageFormat(uint32_t format)
{
    switch (format)
    {
        case WL_SHM_FORMAT_ARGB8888: return QImage::Format_ARGB32_Premultiplied;
        case WL_SHM_FORMAT_XRGB8888: return QImage::Format_RGB32;
        case WL_SHM_FORMAT_ABGR8888: return QImage::Format_RGBA8888_Premultiplied;
        case WL_SHM_FORMAT_XBGR8888: return QImage::Format_RGBX8888;
        case WL_SHM_FORMAT_XRGB2101010: return QImage::Format_RGB30;
        case WL_SHM_FORMAT_XBGR2101010: return QImage::Format_BGR30;
        case WL_SHM_FORMAT_ARGB2101010: return QImage::Format_A2RGB30_Premultiplied;
        case WL_SHM_FORMAT_ABGR2101010: return QImage::Format_A2BGR30_Premultiplied;
        default: return QImage::Format_Invalid;
    }
}
}

Marina::WindowPreviewProvider::WindowPreviewProvider()
    : QQuickImageProvider(QQuickImageProvider::Image, QQmlImageProviderBase::ForceAsynchronousImageLoading)
{
}

QImage Marina::WindowPreviewProvider::requestImage(const QString &id, QSize *size, const QSize &requestedSize)
{
    bool ok = false;
    const auto address = id.toULongLong(&ok, 16);
    Capture capture;
    QImage result;
    // Hyprland identifies the window by the low 32 bits of its client address.
    if (ok && address && capture.capture(static_cast<uint32_t>(address)))
    {
        const auto format = imageFormat(capture.format);
        if (format != QImage::Format_Invalid)
        {
            const QImage source(static_cast<const uchar *>(capture.pixels), capture.width,
                                capture.height, capture.stride, format);
            const QSize target = requestedSize.isEmpty() ? source.size() : requestedSize;
            result = source.scaled(target, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            if (result.constBits() == source.constBits())
                result = source.copy();
            if (capture.inverted)
                result.flip(Qt::Vertical);
        }
    }

    // A missing or unavailable window leaves the name-only tooltip intact.
    if (result.isNull())
    {
        result = QImage(1, 1, QImage::Format_ARGB32_Premultiplied);
        result.fill(Qt::transparent);
    }
    if (size)
        *size = result.size();
    return result;
}
