/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Alex Fishman <alex@fuse-t.org>
 */

#include <sys/param.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <support/linker_set.h>
#include <unistd.h>
#include <time.h>
#include <uuid/uuid.h>

#include <scorpi/protocol/vhost_user.h>
#include <scorpi/protocol/virtio_gpu_user.h>
#include <scorpi/protocol/virtio_gpu_system_display.h>

#include "bhyverun.h"
#include "config.h"
#include "console.h"
#include "debug.h"
#include "mevent.h"
#include "pci_emul.h"
#include "pci_virtio_vhost.h"
#include "virtio.h"
#include "virtio_gpu.h"
#include "virtio_vhost_transport.h"
#include "vmmapi.h"

#define VHOST_DEFAULT_BACKEND_ID  "gpu0"
#define VHOST_DEFAULT_DEVICE_NAME SCORPI_VIRTIO_VHOST_DEVICE_GPU
#define VHOST_DEFAULT_QUEUE_SIZE  1024
#define VHOST_GPU_QUEUE_COUNT SCORPI_VIRTIO_GPU_KERNEL_QUEUE_COUNT
#define VHOST_GPU_QUEUE_CAPACITY SCORPI_VIRTIO_VHOST_MAX_QUEUES
#define VHOST_GPU_MODERN_BAR 2
#define VHOST_GPU_F_RING_RESET 40u
#define VHOST_GPU_CTRLQ		  0
#define VHOST_GPU_COLS_MAX	  7680
#define VHOST_GPU_ROWS_MAX	  4320
#define VHOST_GPU_COLS_DEFAULT	  1024
#define VHOST_GPU_ROWS_DEFAULT	  768
#define VHOST_GPU_COLS_MIN	  640
#define VHOST_GPU_ROWS_MIN	  480
#define VHOST_GPU_SUBDEVICE	  0x4690
#define VHOST_LEGACY_CTRL_BAR	  0
#define VHOST_LEGACY_FB_BAR	  1
#define VHOST_LEGACY_CTRL_SIZE	  512
#define VHOST_LEGACY_FB_SIZE	  (128 * 1024UL * 1024UL)
#define VHOST_LEGACY_RESOURCE_ID  0xFFFFFFFF
#define VHOST_GPU_TRANSPORT_FEATURES \
	(VIRTIO_RING_F_INDIRECT_DESC | VIRTIO_F_VERSION_1)
#define VHOST_GPU_DEVICE_FEATURES                                           \
	((1ULL << VIRTIO_GPU_F_EDID) | (1ULL << VIRTIO_GPU_F_SCORPI_DX12) | \
	    (1ULL << VIRTIO_GPU_F_SCORPI_LOGS))

/* Only the vhost GPU implements the extended common configuration. Other
 * virtio devices keep their existing register layout and queue lifecycle. */
struct pci_vhost_common_cfg {
	struct virtio_pci_common_cfg base;
	uint16_t queue_notify_data;
	uint16_t queue_reset;
};
#define VHOST_GPU_COMMON_Q_RESET \
	offsetof(struct pci_vhost_common_cfg, queue_reset)
_Static_assert(VHOST_GPU_COMMON_Q_RESET == 58, "virtio queue_reset ABI");
_Static_assert(sizeof(struct pci_vhost_common_cfg) == 60,
    "virtio common config ABI");

struct pci_vhost_softc {
	struct virtio_softc vsc_vs;
	struct virtio_consts vsc_consts;
	pthread_mutex_t vsc_mtx;

	struct pci_vhost_state vhost;

	struct virtio_gpu_config gpu_config;
	uint32_t resx;
	uint32_t resy;
	uint32_t start_resx;
	uint32_t start_resy;
	bool hdpi_enabled;
	bool hardware_mouse_enabled;
	struct vqueue_info queues[VHOST_GPU_QUEUE_CAPACITY];
	int reset_fds[2];
	struct mevent *reset_event;
	bool device_reset_pending;
	/* S4 retains the live rings and renderer registries. Firmware uses the
	 * independent legacy framebuffer until the matching kernel resumes. */
	uint32_t power_cookie, power_command, power_status;
	uint64_t power_serial;
	uint8_t power_saved_status;
	bool power_send;
	uint64_t next_queue_reset;
	struct scorpi_vhost_queue_reset queue_resets[VHOST_GPU_QUEUE_CAPACITY];
	bool queue_reset_send[VHOST_GPU_QUEUE_CAPACITY];

	bool legacy_fb_direct_mapped;
	bool renderer_scanout_active;
	bool renderer_surface_active;
	bool system_display_active;
	uint64_t legacy_fb_direct_gpa;
	char legacy_fb_shm_name[PSHMNAMLEN];
	char renderer_scanout_shm_name[PSHMNAMLEN];
	int legacy_fb_shm_fd;
	uint8_t *legacy_fb_base;
	size_t legacy_fb_size;
	size_t renderer_scanout_shm_size;
};

extern uuid_t vm_uuid;

static void pci_vhost_bind_callbacks(struct pci_vhost_softc *sc);
static void pci_vhost_reset(void *vsc);
static void pci_vhost_queue_reset(void *vsc, struct vqueue_info *vq);
static void pci_vhost_wake_reset(struct pci_vhost_softc *sc);
static void pci_vhost_complete_queue_reset(struct pci_vhost_softc *sc,
    uint32_t index);
static void pci_vhost_neg_features(void *vsc, uint64_t negotiated_features);
static int pci_vhost_cfgread(void *vsc, int offset, int size, uint32_t *retval);
static int pci_vhost_cfgwrite(void *vsc, int offset, int size, uint32_t value);
static void pci_vhost_queue_notify(void *vsc, struct vqueue_info *vq);
static uint64_t pci_vhost_barread(struct pci_devinst *pi, int baridx,
    uint64_t offset, int size);
static void pci_vhost_barwrite(struct pci_devinst *pi, int baridx,
    uint64_t offset, int size, uint64_t value);
static void pci_vhost_baraddr(struct pci_devinst *pi, int baridx, int enabled,
    uint64_t address);
static void pci_vhost_backend_event(void *opaque,
    const struct scorpi_vhost_msg *msg);
static void pci_vhost_apply_renderer_scanout(struct pci_vhost_softc *sc,
    const struct scorpi_vhost_scanout *scanout);
static void pci_vhost_apply_renderer_display_surface(
    struct pci_vhost_softc *sc,
    const struct scorpi_vhost_display_surface *surface);
static void pci_vhost_apply_renderer_dirty_rect(
    const struct scorpi_vhost_dirty_rect *rect);
static void pci_vhost_apply_renderer_cursor(
    const struct scorpi_vhost_cursor *cursor);
static void pci_vhost_blank_legacy_fb(struct pci_vhost_softc *sc);
static void pci_vhost_unmap_legacy_fb(struct pci_vhost_softc *sc);
static void pci_vhost_destroy_legacy_fb(struct pci_vhost_softc *sc);
static void pci_vhost_interrupt_config(struct pci_vhost_softc *sc);
static void resize_event(int x, int y, void *arg);

static bool
pci_vhost_mode_supports_hdpi(uint32_t width, uint32_t height)
{
	return (width <= VHOST_GPU_COLS_MAX / 2 &&
	    height <= VHOST_GPU_ROWS_MAX / 2);
}

static int
pci_vhost_parse_bool(const char *name, const char *value, bool *out)
{
	if (value == NULL)
		return (0);
	if (!strcmp(value, "on") || !strcmp(value, "true") ||
	    !strcmp(value, "yes")) {
		*out = true;
		return (0);
	}
	if (!strcmp(value, "off") || !strcmp(value, "false") ||
	    !strcmp(value, "no")) {
		*out = false;
		return (0);
	}
	EPRINTLN("virtio-gpu-vhost: invalid %s value '%s'", name, value);
	return (-1);
}

static void
pci_vhost_set_effective_resolution(struct pci_vhost_softc *sc)
{
	sc->resx = sc->start_resx;
	sc->resy = sc->start_resy;
	if (sc->hdpi_enabled) {
		sc->resx *= 2;
		sc->resy *= 2;
	}
}

static struct virtio_consts vhost_consts = {
	.vc_name = "virtio-gpu-vhost",
	.vc_nvq = VHOST_GPU_QUEUE_COUNT,
	.vc_cfgsize = SCORPI_GPU_POWER_CONFIG_OFFSET + SCORPI_GPU_POWER_CONFIG_SIZE,
	.vc_reset = pci_vhost_reset,
	.vc_qnotify = pci_vhost_queue_notify,
	.vc_cfgread = pci_vhost_cfgread,
	.vc_cfgwrite = pci_vhost_cfgwrite,
	.vc_apply_features = pci_vhost_neg_features,
	.vc_hv_caps = VHOST_GPU_TRANSPORT_FEATURES,
};

static void
pci_vhost_send_display_hint(struct pci_vhost_softc *sc)
{
	char backend_id[SCORPI_VIRTIO_VHOST_NAME_MAX];
	uint32_t width, height;
	bool hdpi;

	pthread_mutex_lock(&sc->vsc_mtx);
	width = sc->resx;
	height = sc->resy;
	hdpi = sc->hdpi_enabled;
	snprintf(backend_id, sizeof(backend_id), "%s", sc->vhost.backend_id);
	pthread_mutex_unlock(&sc->vsc_mtx);
	if (virtio_vhost_transport_notify_display_hint(backend_id, width, height,
		hdpi) != 0)
		EPRINTLN("virtio-gpu-vhost: failed to send initial display hint %ux%u",
		    width, height);
}

static void
pci_vhost_device_features(void *opaque, uint64_t device_features)
{
	struct pci_vhost_softc *sc = opaque;

	/* This callback runs before backend setup is made available to guest
	 * queues, and again on reconnect. Synchronize the authored display
	 * policy now rather than waiting for a Viewer resize. */
	pci_vhost_send_display_hint(sc);
	pthread_mutex_lock(&sc->vsc_mtx);
	if (pci_vhost_features_negotiated(&sc->vhost)) {
		pthread_mutex_unlock(&sc->vsc_mtx);
		return;
	}
	sc->vsc_consts.vc_hv_caps = VHOST_GPU_TRANSPORT_FEATURES |
	    (device_features & (VHOST_GPU_DEVICE_FEATURES |
	        (1ULL << SCORPI_GPU_POWER_FEATURE_BIT) |
	        (1ULL << VIRTIO_GPU_F_SCORPI_USER_SUBMISSION) |
	        (1ULL << VIRTIO_GPU_F_SCORPI_HOST_CURSOR) |
	        (1ULL << VHOST_GPU_F_RING_RESET)));
	if (!sc->hardware_mouse_enabled)
		sc->vsc_consts.vc_hv_caps &=
		    ~(1ULL << VIRTIO_GPU_F_SCORPI_HOST_CURSOR);
	/* Keep the four-queue interface until the backend implements the full
	 * user-submission contract. Notify vectors can be shared by user queues;
	 * their native completions still use the existing kernel event queue. */
	sc->vsc_consts.vc_nvq =
	    (device_features & (1ULL << VIRTIO_GPU_F_SCORPI_USER_SUBMISSION)) ?
	    VHOST_GPU_QUEUE_CAPACITY : VHOST_GPU_QUEUE_COUNT;
	sc->vhost.queue_count = sc->vsc_consts.vc_nvq;
	pthread_mutex_unlock(&sc->vsc_mtx);

	if ((device_features & VHOST_GPU_DEVICE_FEATURES) !=
	    VHOST_GPU_DEVICE_FEATURES) {
		EPRINTLN(
		    "virtio-gpu-vhost: backend is missing required device features 0x%llx",
		    (unsigned long long)(VHOST_GPU_DEVICE_FEATURES &
			~device_features));
	}
}

static void
pci_vhost_backend_event(void *opaque, const struct scorpi_vhost_msg *msg)
{
	struct pci_vhost_softc *sc = opaque;

	pthread_mutex_lock(&sc->vsc_mtx);
	switch (msg->header.request) {
	case SCORPI_VHOST_MSG_GPU_POWER_DONE: {
		const struct scorpi_vhost_gpu_power *power = &msg->payload.gpu_power;
		if (msg->header.size != sizeof(*power) || power->reserved ||
		    power->serial != sc->power_serial ||
		    power->cookie != sc->power_cookie ||
		    power->command != sc->power_command)
			break;
		if (power->status == SCORPI_GPU_POWER_SAVED &&
		    sc->power_status == SCORPI_GPU_POWER_SAVING)
			sc->power_status = SCORPI_GPU_POWER_SAVED;
		else if (power->status == SCORPI_GPU_POWER_ACTIVE &&
		    sc->power_status == SCORPI_GPU_POWER_RESTORING) {
			sc->power_status = SCORPI_GPU_POWER_ACTIVE;
			sc->vsc_vs.vs_status = sc->power_saved_status;
		} else if (power->status == SCORPI_GPU_POWER_FAILED)
			sc->power_status = SCORPI_GPU_POWER_FAILED;
		break;
	}
	case SCORPI_VHOST_MSG_QUEUE_RESET_DONE: {
		const struct scorpi_vhost_queue_reset *reset = &msg->payload.queue_reset;
		if (msg->header.size != sizeof(*reset) ||
		    reset->index >= sc->vhost.queue_count)
			break;
		const uint32_t i = reset->index;
		if (!sc->vhost.queue_resetting[i] || !reset->serial ||
		    reset->device_generation != sc->vhost.reset_generation ||
		    reset->serial != sc->queue_resets[i].serial)
			break;
		pci_vhost_complete_queue_reset(sc, i);
		memset(&sc->queue_resets[i], 0, sizeof(sc->queue_resets[i]));
		pci_vhost_bind_callbacks(sc);
		break;
	}

	case SCORPI_VHOST_MSG_SCANOUT:
		pci_vhost_apply_renderer_scanout(sc, &msg->payload.scanout);
		break;
	case SCORPI_VHOST_MSG_DISPLAY_SURFACE: {
		struct scorpi_vhost_display_surface surface = {0};
		if (msg->header.size != offsetof(struct scorpi_vhost_display_surface, source_width) &&
		    msg->header.size != sizeof(surface))
			break;
		memcpy(&surface, &msg->payload.display_surface, msg->header.size);
		pci_vhost_apply_renderer_display_surface(sc, &surface);
		break;
	}
	case SCORPI_VHOST_MSG_DIRTY_RECT:
		if (!sc->system_display_active && (sc->renderer_scanout_active || sc->renderer_surface_active))
			pci_vhost_apply_renderer_dirty_rect(
			    &msg->payload.dirty_rect);
		break;
	case SCORPI_VHOST_MSG_CURSOR:
		if (!sc->system_display_active && sc->hardware_mouse_enabled)
			pci_vhost_apply_renderer_cursor(&msg->payload.cursor);
		break;
	default:
		break;
	}
	pthread_mutex_unlock(&sc->vsc_mtx);
}

static void
pci_vhost_set_legacy_scanout(struct pci_vhost_softc *sc)
{
	uint32_t stride;

	if (sc->legacy_fb_base == NULL) {
		console_set_scanout(false, 0, 0, 0, 0, NULL, 0, false);
		return;
	}

	stride = roundup2(sc->resx * 4, 32);
	console_set_scanout(true, sc->resx, sc->resy, stride,
	    VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM, sc->legacy_fb_shm_name,
	    sc->legacy_fb_size, true);
	console_update_scanout_rect(0, 0, sc->resx, sc->resy);
}

static void
pci_vhost_blank_legacy_fb(struct pci_vhost_softc *sc)
{
	size_t bytes;
	uint32_t stride;

	if (sc->legacy_fb_base == NULL || sc->legacy_fb_size == 0)
		return;

	stride = roundup2(sc->resx * 4, 32);
	bytes = (size_t)stride * sc->resy;
	if (bytes > sc->legacy_fb_size)
		bytes = sc->legacy_fb_size;
	memset(sc->legacy_fb_base, 0, bytes);
}

static void
pci_vhost_apply_renderer_scanout(struct pci_vhost_softc *sc,
    const struct scorpi_vhost_scanout *scanout)
{
	uint32_t stride;
	uint32_t format;

	if (sc->system_display_active) return;
	if ((scanout->flags & SCORPI_VHOST_SCANOUT_F_ENABLED) == 0 ||
	    scanout->width == 0 || scanout->height == 0) {
		const bool was_active = sc->renderer_scanout_active;
		sc->renderer_scanout_active = false;
		if (sc->renderer_surface_active)
			return;
		if (was_active)
			pci_vhost_blank_legacy_fb(sc);
		pci_vhost_set_legacy_scanout(sc);
		return;
	}
	/* Backend completions from before reset must not cover firmware output. */
	if (!(sc->vsc_vs.vs_status & VIRTIO_CONFIG_STATUS_DRIVER_OK))
		return;
	if (scanout->shm_name[0] == '\0' || scanout->shm_size == 0)
		return;

	snprintf(sc->renderer_scanout_shm_name,
	    sizeof(sc->renderer_scanout_shm_name), "%s", scanout->shm_name);
	sc->renderer_scanout_shm_size = (size_t)scanout->shm_size;
	stride = scanout->stride != 0 ? scanout->stride : scanout->width * 4;
	format = scanout->format != 0 ? scanout->format :
					VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
	PRINTLN(
	    "virtio-gpu-vhost: renderer scanout shm=%s active=%ux%u backing=%ux%u stride=%u size=%zu",
	    sc->renderer_scanout_shm_name, scanout->width, scanout->height,
	    scanout->backing_width, scanout->backing_height, stride,
	    sc->renderer_scanout_shm_size);
	/* Viewer accepts shared-memory scanouts only after IOSurface release. */
	sc->renderer_scanout_active = true;
	sc->renderer_surface_active = false;
	console_set_display_surface(false, 0, 0, 0, 0, 0, 0, 0);
	console_set_scanout(true, scanout->width, scanout->height, stride,
	    format, sc->renderer_scanout_shm_name,
	    sc->renderer_scanout_shm_size, false);
	console_update_scanout_rect(0, 0, scanout->width, scanout->height);
}

static void
pci_vhost_apply_renderer_display_surface(struct pci_vhost_softc *sc,
    const struct scorpi_vhost_display_surface *surface)
{
	const uint64_t diagnostic_sequence =
	    ((uint64_t)surface->reserved1 << 32) | surface->reserved0;
	if (sc->system_display_active) return;

	if ((surface->flags & SCORPI_VHOST_DISPLAY_SURFACE_F_ENABLED) == 0 ||
	    surface->width == 0 || surface->height == 0 ||
	    surface->surface_id == 0) {
		const bool was_active = sc->renderer_surface_active;
		sc->renderer_surface_active = false;
		console_set_display_surface(false, 0, 0, 0, 0, 0, 0,
		    diagnostic_sequence);
		if (!sc->renderer_scanout_active) {
			if (was_active)
				pci_vhost_blank_legacy_fb(sc);
			pci_vhost_set_legacy_scanout(sc);
		}
		return;
	}
	if (!(sc->vsc_vs.vs_status & VIRTIO_CONFIG_STATUS_DRIVER_OK))
		return;

	if (diagnostic_sequence != 0) {
		EPRINTLN(
		    "PRESENT_DIAG hv-receive sequence=%llu active=%ux%u format=%u handleType=%u surface=%llu fence=%llu",
		    (unsigned long long)diagnostic_sequence,
		    surface->width, surface->height, surface->format,
		    surface->handle_type,
		    (unsigned long long)surface->surface_id,
		    (unsigned long long)surface->fence_value);
	} else {
		PRINTLN(
		    "virtio-gpu-vhost: renderer display surface active=%ux%u format=%u handleType=%u surface=%llu fence=%llu",
		    surface->width, surface->height, surface->format,
		    surface->handle_type,
		    (unsigned long long)surface->surface_id,
		    (unsigned long long)surface->fence_value);
	}
	sc->renderer_surface_active = true;
	sc->renderer_scanout_active = false;
	PRINTLN(
	    "virtio-gpu-vhost: renderer display surface apply enter surface=%llu",
	    (unsigned long long)surface->surface_id);
	console_set_display_surface_viewport(true, surface->width, surface->height,
	    surface->format, surface->handle_type, surface->surface_id,
	    surface->fence_value, diagnostic_sequence,
	    surface->source_width, surface->source_height);
	PRINTLN(
	    "virtio-gpu-vhost: renderer display surface set complete surface=%llu",
	    (unsigned long long)surface->surface_id);
	console_update_scanout_rect(0, 0, surface->width, surface->height);
	PRINTLN(
	    "virtio-gpu-vhost: renderer display surface update complete surface=%llu",
	    (unsigned long long)surface->surface_id);
}

static void
pci_vhost_apply_renderer_dirty_rect(const struct scorpi_vhost_dirty_rect *rect)
{
	if (rect->width == 0 || rect->height == 0)
		return;
	console_update_scanout_rect(rect->x, rect->y, rect->width,
	    rect->height);
}

static void
pci_vhost_apply_renderer_cursor(const struct scorpi_vhost_cursor *cursor)
{
	console_set_hardware_mouse(true);
	if ((cursor->flags & SCORPI_VHOST_CURSOR_F_MOVE) != 0) {
		console_move_cursor((int32_t)cursor->x, (int32_t)cursor->y);
		return;
	}
	if ((cursor->flags & SCORPI_VHOST_CURSOR_F_VISIBLE) == 0) {
		console_set_mouse_scanout(false, 0, 0, 0, 0, 0, 0, NULL);
		return;
	}
	if (cursor->width == 0 || cursor->height == 0 || cursor->stride == 0 ||
	    cursor->shm_name[0] == '\0')
		return;
	console_move_cursor((int32_t)cursor->x, (int32_t)cursor->y);
	console_set_mouse_scanout(true, cursor->width, cursor->height,
	    cursor->stride, cursor->format, cursor->hot_x, cursor->hot_y,
	    cursor->shm_name);
}

static int
pci_vhost_create_legacy_fb(struct pci_vhost_softc *sc)
{
	uuid_string_t uuid;

	if (sc->legacy_fb_base != NULL)
		return (0);

	uuid_unparse(vm_uuid, uuid);
	uuid[20] = 0;
	snprintf(sc->legacy_fb_shm_name, sizeof(sc->legacy_fb_shm_name),
	    "/%s-%08x", uuid, VHOST_LEGACY_RESOURCE_ID);

	if (shm_unlink(sc->legacy_fb_shm_name) == -1 && errno != ENOENT) {
		EPRINTLN("virtio-gpu-vhost: shm_unlink stale %s: %s",
		    sc->legacy_fb_shm_name, strerror(errno));
		return (-1);
	}

	sc->legacy_fb_shm_fd = shm_open(sc->legacy_fb_shm_name,
	    O_CREAT | O_EXCL | O_RDWR, S_IRUSR | S_IWUSR);
	if (sc->legacy_fb_shm_fd == -1) {
		EPRINTLN("virtio-gpu-vhost: shm_open %s: %s",
		    sc->legacy_fb_shm_name, strerror(errno));
		return (-1);
	}

	sc->legacy_fb_size = VHOST_LEGACY_FB_SIZE;
	if (ftruncate(sc->legacy_fb_shm_fd, sc->legacy_fb_size) == -1) {
		EPRINTLN("virtio-gpu-vhost: ftruncate %s: %s",
		    sc->legacy_fb_shm_name, strerror(errno));
		pci_vhost_destroy_legacy_fb(sc);
		return (-1);
	}

	sc->legacy_fb_base = mmap(NULL, sc->legacy_fb_size,
	    PROT_READ | PROT_WRITE, MAP_SHARED, sc->legacy_fb_shm_fd, 0);
	if (sc->legacy_fb_base == MAP_FAILED) {
		EPRINTLN("virtio-gpu-vhost: mmap %s: %s",
		    sc->legacy_fb_shm_name, strerror(errno));
		sc->legacy_fb_base = NULL;
		pci_vhost_destroy_legacy_fb(sc);
		return (-1);
	}

	return (0);
}

static void
pci_vhost_unmap_legacy_fb(struct pci_vhost_softc *sc)
{
	if (sc->legacy_fb_direct_mapped) {
		int error;

		error = vm_munmap_memseg(sc->vsc_vs.vs_pi->pi_vmctx,
		    sc->legacy_fb_direct_gpa, VHOST_LEGACY_FB_SIZE);
		if (error != 0) {
			EPRINTLN(
			    "virtio-gpu-vhost: failed to unmap legacy framebuffer "
			    "BAR at 0x%llx size 0x%lx: %s",
			    sc->legacy_fb_direct_gpa, VHOST_LEGACY_FB_SIZE,
			    strerror(error));
		}
		sc->legacy_fb_direct_mapped = false;
		sc->legacy_fb_direct_gpa = 0;
	}
}

static void
pci_vhost_destroy_legacy_fb(struct pci_vhost_softc *sc)
{
	pci_vhost_unmap_legacy_fb(sc);
	if (sc->legacy_fb_base != NULL) {
		munmap(sc->legacy_fb_base, sc->legacy_fb_size);
		sc->legacy_fb_base = NULL;
	}
	if (sc->legacy_fb_shm_fd >= 0) {
		close(sc->legacy_fb_shm_fd);
		sc->legacy_fb_shm_fd = -1;
	}
	if (sc->legacy_fb_shm_name[0] != '\0') {
		shm_unlink(sc->legacy_fb_shm_name);
		sc->legacy_fb_shm_name[0] = '\0';
	}
	sc->legacy_fb_size = 0;
}

static uint64_t
pci_vhost_legacy_ctrl_read(struct pci_vhost_softc *sc, uint64_t offset,
    int size)
{
	uint64_t value = 0;

	if (offset + size > VHOST_LEGACY_CTRL_SIZE)
		return (0);

	switch (offset) {
    case SCORPI_SYSTEM_DISPLAY_MAGIC_OFFSET:
        return size==4 ? SCORPI_SYSTEM_DISPLAY_MAGIC : 0;
    case SCORPI_SYSTEM_DISPLAY_COMMAND_OFFSET:
        return size==4 && sc->system_display_active ? SCORPI_SYSTEM_DISPLAY_ENABLE : 0;
	case 0:
		value = VHOST_LEGACY_FB_SIZE;
		break;
	case 4:
		value = sc->resx;
		break;
	case 6:
		value = sc->resy;
		break;
	case 8:
		value = 32;
		break;
	default:
		break;
	}
	return (value);
}

static void
pci_vhost_legacy_ctrl_write(struct pci_vhost_softc *sc, uint64_t offset,
    int size, uint64_t value)
{
	if (offset + size > VHOST_LEGACY_CTRL_SIZE)
		return;

	switch (offset) {
    case SCORPI_SYSTEM_DISPLAY_COMMAND_OFFSET:
        if (size != 4 || value != SCORPI_SYSTEM_DISPLAY_ENABLE ||
            !sc->legacy_fb_base || !scorpi_system_display_layout(sc->resx, sc->resy, sc->legacy_fb_size, NULL))
            return;
        if (sc->system_display_active)
            return;
        // Invalidate a pending retention request before entering the cold-reset
        // path. Command zero cannot match a renderer power reply, even when the
        // serial has saturated. Crash takeover does not require power-feature
        // negotiation or a renderer acknowledgement.
        sc->power_command = 0;
        sc->power_cookie = 0;
        sc->power_saved_status = 0;
        sc->power_send = false;
        sc->power_status = SCORPI_GPU_POWER_ACTIVE;
        console_set_mouse_scanout(false, 0, 0, 0, 0, 0, 0, NULL);
        // This stops ring admission and posts the normal asynchronous reset
        // join. Legacy scanout is available immediately, without a GPU wait.
        pci_vhost_reset(sc);
        sc->system_display_active = true;
        break;
	case 4:
		sc->resx = (uint32_t)value;
		if (!sc->renderer_scanout_active && !sc->renderer_surface_active)
			pci_vhost_set_legacy_scanout(sc);
		break;
	case 6:
		sc->resy = (uint32_t)value;
		if (!sc->renderer_scanout_active && !sc->renderer_surface_active)
			pci_vhost_set_legacy_scanout(sc);
		break;
	default:
		break;
	}
}

static uint64_t
pci_vhost_legacy_fb_read(struct pci_vhost_softc *sc, uint64_t offset, int size)
{
	uint64_t value = UINT64_MAX;

	if (sc->legacy_fb_base == NULL || offset + size > sc->legacy_fb_size ||
	    size > (int)sizeof(value))
		return (UINT64_MAX);

	value = 0;
	memcpy(&value, sc->legacy_fb_base + offset, size);
	return (value);
}

static void
pci_vhost_legacy_fb_write(struct pci_vhost_softc *sc, uint64_t offset, int size,
    uint64_t value)
{
	if (sc->legacy_fb_base == NULL || offset + size > sc->legacy_fb_size ||
	    size > (int)sizeof(value))
		return;

	memcpy(sc->legacy_fb_base + offset, &value, size);
}

static uint64_t
pci_vhost_barread(struct pci_devinst *pi, int baridx, uint64_t offset, int size)
{
	struct pci_vhost_softc *sc = pi->pi_arg;

	switch (baridx) {
	case VHOST_LEGACY_CTRL_BAR: {
        pthread_mutex_lock(&sc->vsc_mtx);
        uint64_t result = pci_vhost_legacy_ctrl_read(sc, offset, size);
        pthread_mutex_unlock(&sc->vsc_mtx);
        return result;
    }
	case VHOST_LEGACY_FB_BAR:
		return (pci_vhost_legacy_fb_read(sc, offset, size));
	case SCORPI_GPU_USER_NOTIFY_BAR:
		return (0);
	case VHOST_GPU_MODERN_BAR:
		/* A boot-time virtio driver must not take over the retained kernel
		 * queues. Expose an uninitialized device until RESTORE or DISCARD;
		 * the power registers remain accessible without queue negotiation. */
		if (offset < 4 * 64) {
			pthread_mutex_lock(&sc->vsc_mtx);
			const bool held = sc->power_status != SCORPI_GPU_POWER_ACTIVE;
			pthread_mutex_unlock(&sc->vsc_mtx);
			if (held) return 0;
		}
		if (offset >= sizeof(struct virtio_pci_common_cfg) && offset < 64) {
			uint32_t extension = 0;
			uint64_t value = 0;
			pthread_mutex_lock(&sc->vsc_mtx);
			const uint32_t i = sc->vsc_vs.vs_curq;
			if (i < sc->vhost.queue_count &&
			    (sc->vsc_vs.vs_negotiated_caps & (1ULL << VHOST_GPU_F_RING_RESET)) &&
			    sc->vhost.queue_resetting[i])
				extension = 1u << 16;
			if (size > 0 && size <= 4 &&
			    offset + size <= sizeof(struct pci_vhost_common_cfg))
				memcpy(&value, (uint8_t *)&extension + offset -
				    sizeof(struct virtio_pci_common_cfg), size);
			pthread_mutex_unlock(&sc->vsc_mtx);
			return (value);
		}
		return (vi_pci_read_modern(pi, baridx, offset, size));
	default:
		return (vi_pci_read_modern(pi, baridx, offset, size));
	}
}

static void
pci_vhost_barwrite(struct pci_devinst *pi, int baridx, uint64_t offset,
    int size, uint64_t value)
{
	struct pci_vhost_softc *sc = pi->pi_arg;

	switch (baridx) {
	case VHOST_LEGACY_CTRL_BAR:
        pthread_mutex_lock(&sc->vsc_mtx);
		pci_vhost_legacy_ctrl_write(sc, offset, size, value);
        pthread_mutex_unlock(&sc->vsc_mtx);
		break;
	case VHOST_LEGACY_FB_BAR:
		pci_vhost_legacy_fb_write(sc, offset, size, value);
		break;
	case SCORPI_GPU_USER_NOTIFY_BAR: {
		uint32_t queue;
		/* Payload is deliberately ignored: a mapped page can notify only
		 * its own slot, never a kernel queue or another device's slot. */
		if (!scorpi_gpu_user_notify_queue(offset, (unsigned)size, &queue))
			break;
		pthread_mutex_lock(&sc->vsc_mtx);
		if (sc->power_status != SCORPI_GPU_POWER_ACTIVE) {
			pthread_mutex_unlock(&sc->vsc_mtx);
			break;
		}
		const uint8_t status_mask = VIRTIO_CONFIG_STATUS_DRIVER_OK |
		    VIRTIO_CONFIG_S_NEEDS_RESET | VIRTIO_CONFIG_STATUS_FAILED;
		if ((sc->vsc_vs.vs_negotiated_caps &
		        (1ULL << VIRTIO_GPU_F_SCORPI_USER_SUBMISSION)) &&
		    (sc->vsc_vs.vs_status & status_mask) ==
		        VIRTIO_CONFIG_STATUS_DRIVER_OK &&
		    queue < sc->vhost.queue_count &&
		    sc->queues[queue].vq_enabled && !sc->vhost.queue_resetting[queue] &&
		    vq_ring_ready(&sc->queues[queue]))
			pci_vhost_queue_notify(sc, &sc->queues[queue]);
		pthread_mutex_unlock(&sc->vsc_mtx);
		break;
	}
	case VHOST_GPU_MODERN_BAR: {
		pthread_mutex_lock(&sc->vsc_mtx);
		if (sc->power_status != SCORPI_GPU_POWER_ACTIVE && offset < 4 * 64) {
			pthread_mutex_unlock(&sc->vsc_mtx);
			break;
		}
		const uint32_t i = sc->vsc_vs.vs_curq;
		if (offset == VHOST_GPU_COMMON_Q_RESET) {
			if (size == 2 && value == 1 && i < sc->vhost.queue_count &&
			    (sc->vsc_vs.vs_negotiated_caps & (1ULL << VHOST_GPU_F_RING_RESET)) &&
			    !sc->vhost.queue_resetting[i]) {
				sc->vhost.queue_resetting[i] = true;
				pci_vhost_queue_reset(sc, &sc->queues[i]);
			}
		} else if (offset >= sizeof(struct virtio_pci_common_cfg) && offset < 64) {
			/* queue_notify_data is read-only; trailing bytes are reserved. */
		} else if (i < sc->vhost.queue_count &&
		    (sc->queues[i].vq_enabled || sc->vhost.queue_resetting[i]) &&
		    (offset == VIRTIO_PCI_COMMON_Q_SIZE ||
		     offset == VIRTIO_PCI_COMMON_Q_ENABLE ||
		     (offset >= VIRTIO_PCI_COMMON_Q_DESCLO &&
		      offset <= VIRTIO_PCI_COMMON_Q_USEDHI))) {
			/* Keep the live ring immutable until the renderer acknowledges reset. */
		} else {
			vi_pci_write_modern(pi, baridx, offset, size, value);
		}
		pthread_mutex_unlock(&sc->vsc_mtx);
		break;
	}
	default:
		vi_pci_write_modern(pi, baridx, offset, size, value);
		break;
	}
}

static void
pci_vhost_baraddr(struct pci_devinst *pi, int baridx, int enabled,
    uint64_t address)
{
	struct pci_vhost_softc *sc = pi->pi_arg;
	bool created;
	int error;
	int prot;

	if (baridx != VHOST_LEGACY_FB_BAR)
		return;

	if (!enabled) {
		/*
		 * Windows may still use the firmware framebuffer through
		 * BasicDisplay while PnP disables PCI decoding to load the native
		 * driver. Keep its RAM backing directly accessible across that
		 * handoff. This exception is only for the legacy framebuffer;
		 * device control BARs continue to follow PCI memory decoding.
		 *
		 * With decoding still enabled this callback is removing an old
		 * BAR address, so retire that mapping before the relocation.
		 */
		if ((pci_get_cfgdata16(pi, PCIR_COMMAND) & PCIM_CMD_MEMEN) != 0)
			pci_vhost_unmap_legacy_fb(sc);
		return;
	}

	/* The BAR can also have moved while memory decoding was disabled. */
	if (sc->legacy_fb_direct_mapped && sc->legacy_fb_direct_gpa != address)
		pci_vhost_unmap_legacy_fb(sc);

	created = sc->legacy_fb_base == NULL;
	if (pci_vhost_create_legacy_fb(sc) != 0) {
		EPRINTLN(
		    "virtio-gpu-vhost: failed to create legacy framebuffer");
		return;
	}

	if ((pi->pi_bar[baridx].flags & PCIBAR_F_DIRECT_MAPPED) != 0 &&
	    !sc->legacy_fb_direct_mapped) {
		prot = PROT_READ | PROT_WRITE | PROT_DONT_ALLOCATE;
		error = vm_setup_memory_segment(pi->pi_vmctx, address,
		    VHOST_LEGACY_FB_SIZE, prot,
		    (uintptr_t *)&sc->legacy_fb_base);
		if (error != 0) {
			EPRINTLN(
			    "virtio-gpu-vhost: failed to direct-map legacy "
			    "framebuffer BAR at 0x%llx size 0x%lx: %s",
			    address, VHOST_LEGACY_FB_SIZE, strerror(error));
			pci_emul_set_bar_direct_mapped(pi, baridx, 0);
		} else {
			sc->legacy_fb_direct_mapped = true;
			sc->legacy_fb_direct_gpa = address;
		}
	}

	if (created)
		memset(sc->legacy_fb_base, 0, sc->legacy_fb_size);
	pci_vhost_set_legacy_scanout(sc);
}

static void
pci_vhost_gpu_transport_info(struct pci_vhost_softc *sc,
    struct pci_vhost_transport_info *info)
{
	memset(info, 0, sizeof(*info));
	info->ready_queue = VHOST_GPU_CTRLQ;
}

static void
pci_vhost_bind_callbacks(struct pci_vhost_softc *sc)
{
	struct pci_vhost_transport_info info;

	pci_vhost_gpu_transport_info(sc, &info);
	(void)pci_vhost_bind_transport(&sc->vhost, sc->vsc_vs.vs_pi->pi_vmctx,
	    &info);
}

static void
pci_vhost_reset(void *vsc)
{
	struct pci_vhost_softc *sc = vsc;
	if (sc->power_status == SCORPI_GPU_POWER_SAVED) {
		/* vi_pci_reset cleared status before invoking us. Retain all other
		 * negotiated state, ring indices, DMA mappings and backend objects. */
		sc->vsc_vs.vs_status = sc->power_saved_status;
		sc->renderer_scanout_active = false;
		sc->renderer_surface_active = false;
		console_set_display_surface(false, 0, 0, 0, 0, 0, 0, 0);
		pci_vhost_set_legacy_scanout(sc);
		return;
	}

	sc->system_display_active = false;
	memset(sc->vhost.queue_resetting, 0, sizeof(sc->vhost.queue_resetting));
	memset(sc->queue_resets, 0, sizeof(sc->queue_resets));
	memset(sc->queue_reset_send, 0, sizeof(sc->queue_reset_send));
	pci_vhost_clear_features(&sc->vhost);
	pci_vhost_advance_reset_generation(&sc->vhost);
	sc->renderer_scanout_active = false;
	sc->renderer_surface_active = false;
	/* Firmware takes over immediately; backend reset completion is async. */
	console_set_display_surface(false, 0, 0, 0, 0, 0, 0, 0);
	pci_vhost_blank_legacy_fb(sc);
	pci_vhost_set_legacy_scanout(sc);
	vi_reset_dev(&sc->vsc_vs);
	/* Status zero releases the guest's queue memory. Keep it nonzero until
	 * the renderer has joined every reader of the old device generation. */
	sc->device_reset_pending = true;
	sc->vsc_vs.vs_status = VIRTIO_CONFIG_S_NEEDS_RESET;
	pci_vhost_bind_callbacks(sc);
	pci_vhost_wake_reset(sc);
}

static void
pci_vhost_neg_features(void *vsc, uint64_t negotiated_features)
{
	struct pci_vhost_softc *sc = vsc;

	pci_vhost_set_features(&sc->vhost, negotiated_features);
	pci_vhost_bind_callbacks(sc);
}

static int
pci_vhost_cfgread(void *vsc, int offset, int size, uint32_t *retval)
{
	struct pci_vhost_softc *sc = vsc;
	uint32_t value = 0;
	if (offset >= SCORPI_GPU_POWER_CONFIG_OFFSET && size == 4 && !(offset & 3) &&
	    offset < SCORPI_GPU_POWER_CONFIG_OFFSET + SCORPI_GPU_POWER_CONFIG_SIZE) {
		const bool supported = !!(sc->vsc_consts.vc_hv_caps &
		    (1ULL << SCORPI_GPU_POWER_FEATURE_BIT));
		switch (offset) {
		case SCORPI_GPU_POWER_MAGIC_OFFSET: value = supported ? SCORPI_GPU_POWER_MAGIC : 0; break;
		case SCORPI_GPU_POWER_COOKIE_OFFSET: value = sc->power_cookie; break;
		case SCORPI_GPU_POWER_STATUS_OFFSET: value = sc->power_status; break;
		}
		*retval = value;
		return 0;
	}

	if (offset < 0 || size <= 0 || size > (int)sizeof(value) ||
	    (size_t)offset + (size_t)size > sizeof(sc->gpu_config))
		return (EINVAL);
#ifdef __APPLE__
	if (offset >= offsetof(struct virtio_gpu_config, clock_magic)) {
		struct virtio_gpu_config snapshot = sc->gpu_config;
		const uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
		snapshot.clock_magic = 0x53435431u; /* SCT1 */
		snapshot.clock_frequency = 1000000000u;
		snapshot.clock_low = (uint32_t)ns;
		snapshot.clock_high = (uint32_t)(ns >> 32);
		memcpy(&value, ((uint8_t *)&snapshot) + offset, size);
	} else
#endif
		memcpy(&value, ((uint8_t *)&sc->gpu_config) + offset, size);
	*retval = value;
	return (0);
}

static int
pci_vhost_cfgwrite(void *vsc, int offset, int size, uint32_t value)
{
	struct pci_vhost_softc *sc = vsc;
	if (size == 4 && (sc->vsc_consts.vc_hv_caps &
	    (1ULL << SCORPI_GPU_POWER_FEATURE_BIT))) {
		if (offset == SCORPI_GPU_POWER_COOKIE_OFFSET &&
		    sc->power_status == SCORPI_GPU_POWER_ACTIVE) {
			sc->power_cookie = value;
			return 0;
		}
		if (offset == SCORPI_GPU_POWER_COMMAND_OFFSET) {
			if (sc->power_serial == UINT64_MAX) return EOVERFLOW;
			if (value == SCORPI_GPU_POWER_DISCARD) {
				/* Reuse the normal reset join. Status stays NEEDS_RESET until
				 * the renderer has released every old guest-memory reader. */
				++sc->power_serial;
				sc->power_command = value;
				sc->power_send = false;
				sc->power_status = SCORPI_GPU_POWER_ACTIVE;
				pci_vhost_reset(sc);
				return 0;
			}
			if (value == SCORPI_GPU_POWER_SAVE && sc->power_cookie &&
			    sc->power_status == SCORPI_GPU_POWER_ACTIVE &&
			    !sc->device_reset_pending &&
			    (sc->vsc_vs.vs_negotiated_caps & (1ULL << SCORPI_GPU_POWER_FEATURE_BIT)) &&
			    (sc->vsc_vs.vs_status & VIRTIO_CONFIG_STATUS_DRIVER_OK)) {
				sc->power_saved_status = sc->vsc_vs.vs_status;
				sc->power_status = SCORPI_GPU_POWER_SAVING;
			} else if (value == SCORPI_GPU_POWER_RESTORE &&
			    sc->power_status == SCORPI_GPU_POWER_SAVED) {
				sc->power_status = SCORPI_GPU_POWER_RESTORING;
			} else return 0;
			sc->power_command = value;
			++sc->power_serial;
			sc->power_send = true;
			pci_vhost_wake_reset(sc);
			return 0;
		}
	}

	if (offset == 4 && size == 4) {
		sc->gpu_config.events_read &= ~value;
		return (0);
	}
	return (0);
}

static void
pci_vhost_interrupt_config(struct pci_vhost_softc *sc)
{
	uint16_t msix_idx;
	if (sc->power_status != SCORPI_GPU_POWER_ACTIVE) return;

	msix_idx = sc->vsc_vs.vs_msix_cfg_idx;
	if (msix_idx == VIRTIO_MSI_NO_VECTOR)
		msix_idx = sc->queues[VHOST_GPU_CTRLQ].vq_msix_idx;

	vi_interrupt(&sc->vsc_vs, VIRTIO_PCI_ISR_CONFIG, msix_idx);
}

static void
resize_event(int x, int y, void *arg)
{
	struct pci_vhost_softc *sc;
	char backend_id[SCORPI_VIRTIO_VHOST_NAME_MAX];
	bool hdpi_enabled;
	bool valid;

	sc = arg;
	pthread_mutex_lock(&sc->vsc_mtx);

	valid = x >= VHOST_GPU_COLS_MIN && x <= VHOST_GPU_COLS_MAX &&
	    y >= VHOST_GPU_ROWS_MIN && y <= VHOST_GPU_ROWS_MAX;
	if (!valid || (sc->resx == (uint32_t)x && sc->resy == (uint32_t)y)) {
		pthread_mutex_unlock(&sc->vsc_mtx);
		return;
	}
	sc->resx = x;
	sc->resy = y;
	sc->gpu_config.events_read |= VIRTIO_GPU_EVENT_DISPLAY;
	hdpi_enabled = sc->hdpi_enabled;
	snprintf(backend_id, sizeof(backend_id), "%s", sc->vhost.backend_id);
	pthread_mutex_unlock(&sc->vsc_mtx);

	if (virtio_vhost_transport_notify_display_hint(backend_id, (uint32_t)x,
		(uint32_t)y, hdpi_enabled) != 0) {
		EPRINTLN("virtio-gpu-vhost: failed to send display hint %dx%d",
		    x, y);
	}

	pthread_mutex_lock(&sc->vsc_mtx);
	pci_vhost_interrupt_config(sc);
	pthread_mutex_unlock(&sc->vsc_mtx);
}

static void
pci_vhost_queue_notify(void *vsc, struct vqueue_info *vq)
{
	struct pci_vhost_softc *sc = vsc;
	struct pci_vhost_transport_info info;

	if (sc->vhost.queue_resetting[vq->vq_num])
		return;
	pci_vhost_gpu_transport_info(sc, &info);
	(void)pci_vhost_notify_queue_kick(&sc->vhost,
	    sc->vsc_vs.vs_pi->pi_vmctx, &info, vq->vq_num);
}

static void
pci_vhost_complete_queue_reset(struct pci_vhost_softc *sc, uint32_t index)
{
	struct vqueue_info *vq = &sc->queues[index];

	vq->vq_flags = 0;
	vq->vq_last_avail = 0;
	vq->vq_next_used = 0;
	vq->vq_save_used = 0;
	vq->vq_pfn = 0;
	vq->vq_msix_idx = VIRTIO_MSI_NO_VECTOR;
	if (vq->vq_maxqsize != 0)
		vq->vq_qsize = vq->vq_maxqsize;
	vq->vq_desc = NULL;
	vq->vq_avail = NULL;
	vq->vq_used = NULL;
	vq->vq_desc_gpa = 0;
	vq->vq_avail_gpa = 0;
	vq->vq_used_gpa = 0;
	vq->vq_enabled = false;
	sc->vhost.queue_resetting[index] = false;
}

static void
pci_vhost_queue_reset(void *vsc, struct vqueue_info *vq)
{
	struct pci_vhost_softc *sc = vsc;
	/* MMIO holds vsc_mtx. Never wait for transport I/O from this callback. */
	if (sc->next_queue_reset == UINT64_MAX)
		return; /* fail closed */
	const uint32_t i = vq->vq_num;
	sc->queue_resets[i] = (struct scorpi_vhost_queue_reset){
		.index = i, .device_generation = sc->vhost.reset_generation,
		.serial = ++sc->next_queue_reset,
	};
	sc->queue_reset_send[i] = true;
	pci_vhost_bind_callbacks(sc);
	pci_vhost_wake_reset(sc);
}

static void
pci_vhost_wake_reset(struct pci_vhost_softc *sc)
{
	const uint8_t byte = 1;
	ssize_t rc;
	do {
		rc = write(sc->reset_fds[1], &byte, sizeof(byte));
	} while (rc < 0 && errno == EINTR);
	if (rc < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
		EPRINTLN("virtio-gpu: queue reset wake failed: %s", strerror(errno));
}

static void
pci_vhost_send_queue_resets(int fd, enum ev_type type, void *opaque)
{
	struct pci_vhost_softc *sc = opaque;
	uint8_t bytes[64];
	(void)type;
	ssize_t nread;
	do {
		nread = read(fd, bytes, sizeof(bytes));
	} while (nread > 0 || (nread < 0 && errno == EINTR));
	pthread_mutex_lock(&sc->vsc_mtx);
	const bool reset = sc->device_reset_pending;
	const uint32_t generation = sc->vhost.reset_generation;
	const bool send_power = sc->power_send;
	const struct scorpi_vhost_gpu_power power = {
	    .serial = sc->power_serial,
	    .command = sc->power_command, .cookie = sc->power_cookie };
	sc->power_send = false;
	pthread_mutex_unlock(&sc->vsc_mtx);
	if (send_power && virtio_vhost_transport_request_gpu_power(
	    sc->vhost.backend_id, &power) != 0) {
		pthread_mutex_lock(&sc->vsc_mtx);
		if (sc->power_command == power.command && sc->power_cookie == power.cookie)
			sc->power_status = SCORPI_GPU_POWER_FAILED;
		pthread_mutex_unlock(&sc->vsc_mtx);
	}
	if (reset) {
		const int rc = virtio_vhost_transport_reset_device(
		    sc->vhost.backend_id, generation);
		pthread_mutex_lock(&sc->vsc_mtx);
		if (rc == 0 && sc->vhost.reset_generation == generation) {
			sc->device_reset_pending = false;
			sc->vsc_vs.vs_status = 0;
		}
		pthread_mutex_unlock(&sc->vsc_mtx);
		if (rc != 0)
			EPRINTLN("virtio-gpu: device reset delivery failed; reset remains pending");
	}
	for (uint32_t i = 0; i < VHOST_GPU_QUEUE_CAPACITY; ++i) {
		pthread_mutex_lock(&sc->vsc_mtx);
		const bool send = sc->queue_reset_send[i] && sc->vhost.queue_resetting[i];
		const struct scorpi_vhost_queue_reset reset = sc->queue_resets[i];
		sc->queue_reset_send[i] = false;
		pthread_mutex_unlock(&sc->vsc_mtx);
		if (send && virtio_vhost_transport_request_queue_reset(
		    sc->vhost.backend_id, &reset) != 0)
			EPRINTLN("virtio-gpu: queue %u reset delivery failed; "
			    "reset remains pending", i);
	}
}

static int
pci_vhost_extend_common_cfg(struct pci_devinst *pi)
{
	/* The capabilities were just constructed locally; do not change the
	 * generic virtio common-config size for other devices. */
	for (unsigned cap = pci_get_cfgdata8(pi, PCIR_CAP_PTR); cap != 0;
	     cap = pci_get_cfgdata8(pi, cap + 1)) {
		if (pci_get_cfgdata8(pi, cap) == PCIY_VENDOR &&
		    pci_get_cfgdata8(pi, cap + offsetof(struct virtio_pci_cap,
		        cfg_type)) == VIRTIO_PCI_CAP_COMMON_CFG &&
		    pci_get_cfgdata8(pi, cap + offsetof(struct virtio_pci_cap,
		        bar)) == VHOST_GPU_MODERN_BAR) {
			pci_set_cfgdata32(pi, cap + offsetof(struct virtio_pci_cap, length),
			    sizeof(struct pci_vhost_common_cfg));
			return (0);
		}
	}
	return (EINVAL);
}

static int
pci_vhost_init(struct pci_devinst *pi, nvlist_t *nvl)
{
	struct pci_vhost_softc *sc;
	const char *backend_id;
	const char *device_name;
	const char *socket_path;
	pthread_mutexattr_t attr;
	int err;
	const char *value;

	backend_id = get_config_value_node(nvl, "backend");
	if (backend_id == NULL)
		backend_id = VHOST_DEFAULT_BACKEND_ID;

	device_name = get_config_value_node(nvl, "backend_device");
	if (device_name == NULL)
		device_name = VHOST_DEFAULT_DEVICE_NAME;
	if (strcmp(device_name, SCORPI_VIRTIO_VHOST_DEVICE_GPU) != 0) {
		EPRINTLN("virtio-gpu-vhost: unsupported device '%s'",
		    device_name);
		return (-1);
	}
	socket_path = get_config_value_node(nvl, "socket");

	sc = calloc(1, sizeof(*sc));
	if (sc == NULL)
		return (-1);

	sc->vsc_consts = vhost_consts;
	sc->start_resx = VHOST_GPU_COLS_DEFAULT;
	sc->start_resy = VHOST_GPU_ROWS_DEFAULT;
	sc->gpu_config.num_scanouts = 1;
	sc->gpu_config.num_capsets = 0;
	sc->legacy_fb_shm_fd = -1;
	sc->hardware_mouse_enabled = true;
	value = get_config_value_node(nvl, "hardware_mouse");
	if (pci_vhost_parse_bool("hardware_mouse", value,
	    &sc->hardware_mouse_enabled) != 0) {
		free(sc);
		return (-1);
	}

	value = get_config_value_node(nvl, "hdpi");
	if (pci_vhost_parse_bool("hdpi", value, &sc->hdpi_enabled) != 0) {
		free(sc);
		return (-1);
	}
	value = get_config_value_node(nvl, "w");
	if (value != NULL)
		sc->start_resx = strtol(value, NULL, 10);
	value = get_config_value_node(nvl, "h");
	if (value != NULL)
		sc->start_resy = strtol(value, NULL, 10);
	if (sc->start_resx > VHOST_GPU_COLS_MAX ||
	    sc->start_resy > VHOST_GPU_ROWS_MAX) {
		EPRINTLN("virtio-gpu-vhost: max resolution is %ux%u",
		    VHOST_GPU_COLS_MAX, VHOST_GPU_ROWS_MAX);
		free(sc);
		return (-1);
	}
	if (sc->start_resx < VHOST_GPU_COLS_MIN ||
	    sc->start_resy < VHOST_GPU_ROWS_MIN) {
		EPRINTLN("virtio-gpu-vhost: minimum resolution is %ux%u",
		    VHOST_GPU_COLS_MIN, VHOST_GPU_ROWS_MIN);
		free(sc);
		return (-1);
	}
	if (sc->hdpi_enabled &&
	    !pci_vhost_mode_supports_hdpi(sc->start_resx, sc->start_resy)) {
		EPRINTLN(
		    "virtio-gpu-vhost: hdpi resolution %ux%u exceeds max %ux%u",
		    sc->start_resx * 2, sc->start_resy * 2, VHOST_GPU_COLS_MAX,
		    VHOST_GPU_ROWS_MAX);
		free(sc);
		return (-1);
	}
	pci_vhost_set_effective_resolution(sc);

	pthread_mutexattr_init(&attr);
	pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(&sc->vsc_mtx, &attr);
	pthread_mutexattr_destroy(&attr);

	for (uint32_t i = 0; i < VHOST_GPU_QUEUE_CAPACITY; i++) {
		sc->queues[i].vq_qsize = VHOST_DEFAULT_QUEUE_SIZE;
		sc->queues[i].vq_maxqsize = VHOST_DEFAULT_QUEUE_SIZE;
		sc->queues[i].vq_notify = pci_vhost_queue_notify;
		sc->queues[i].vq_num = i;
		sc->queues[i].vq_vs = &sc->vsc_vs;
		sc->queues[i].vq_msix_idx = VIRTIO_MSI_NO_VECTOR;
	}
	pci_vhost_state_init(&sc->vhost, &sc->vsc_vs, sc->queues,
	    VHOST_GPU_QUEUE_COUNT, backend_id, device_name);
	pci_vhost_set_device_features_cb(&sc->vhost, pci_vhost_device_features,
	    sc);
	pci_vhost_set_event_cb(&sc->vhost, pci_vhost_backend_event, sc);

	pci_set_cfgdata16(pi, PCIR_DEVICE, VIRTIO_DEV_GPU);
	pci_set_cfgdata16(pi, PCIR_VENDOR, VIRTIO_VENDOR);
	pci_set_cfgdata8(pi, PCIR_CLASS, PCIC_DISPLAY);
	pci_set_cfgdata8(pi, PCIR_SUBCLASS, PCIS_DISPLAY_OTHER);
	pci_set_cfgdata16(pi, PCIR_SUBDEV_0, VHOST_GPU_SUBDEVICE);
	pci_set_cfgdata16(pi, PCIR_SUBVEND_0, 0xFB5D);
	pci_set_cfgdata8(pi, PCIR_REVID, 1);

	vi_softc_linkup(&sc->vsc_vs, &sc->vsc_consts, sc, pi, sc->queues);
	sc->vsc_vs.vs_mtx = &sc->vsc_mtx;

	if (vi_intr_init(&sc->vsc_vs, 3, msix_supported())) {
		free(sc);
		return (1);
	}

	vi_set_mmio_bar_modern(&sc->vsc_vs, VHOST_GPU_MODERN_BAR);
	err = add_virtio10_pci_caps(&sc->vsc_vs, VHOST_GPU_MODERN_BAR);
	if (err == 0)
		err = pci_vhost_extend_common_cfg(pi);
	if (err) {
		free(sc);
		return (err);
	}

	err = pci_emul_alloc_bar(pi, VHOST_LEGACY_CTRL_BAR, PCIBAR_MEM32,
	    VHOST_LEGACY_CTRL_SIZE);
	assert(err == 0);
	err = pci_emul_alloc_bar(pi, VHOST_LEGACY_FB_BAR, PCIBAR_MEM32,
	    VHOST_LEGACY_FB_SIZE);
	assert(err == 0);
	pci_emul_set_bar_direct_mapped(pi, VHOST_LEGACY_FB_BAR, 1);
	/* Trapped MMIO only. Never directly map this aperture as guest RAM. */
	err = pci_emul_alloc_bar(pi, SCORPI_GPU_USER_NOTIFY_BAR, PCIBAR_MEM32,
	    SCORPI_GPU_USER_NOTIFY_BYTES);
	if (err)
		return (err);

	pci_vhost_bind_callbacks(sc);
	if (socket_path != NULL &&
	    virtio_vhost_transport_set_backend_socket(sc->vhost.backend_id,
		socket_path) != 0) {
		EPRINTLN(
		    "virtio-gpu-vhost: failed to configure backend socket %s",
		    socket_path);
		return (-1);
	}
	if (pipe(sc->reset_fds) != 0)
		return (-1);
	if (fcntl(sc->reset_fds[0], F_SETFL, O_NONBLOCK) != 0 ||
	    fcntl(sc->reset_fds[1], F_SETFL, O_NONBLOCK) != 0 ||
	    !(sc->reset_event = mevent_add(sc->reset_fds[0], EVF_READ,
	        pci_vhost_send_queue_resets, sc))) {
		close(sc->reset_fds[0]);
		close(sc->reset_fds[1]);
		return (-1);
	}
	console_set_hdpi(sc->hdpi_enabled);
	console_set_hardware_mouse(false);
	console_resize_register(resize_event, sc);
	return (0);
}

static const struct pci_devemu pci_de_vhost = {
	.pe_emu = "virtio-gpu-vhost",
	.pe_init = pci_vhost_init,
	.pe_barwrite = pci_vhost_barwrite,
	.pe_barread = pci_vhost_barread,
	.pe_baraddr = pci_vhost_baraddr,
	.pe_reset = vi_pci_reset,
#ifdef BHYVE_SNAPSHOT
	.pe_snapshot = vi_pci_snapshot,
	.pe_pause = vi_pci_pause,
	.pe_resume = vi_pci_resume,
#endif
};
PCI_EMUL_SET(pci_de_vhost);
