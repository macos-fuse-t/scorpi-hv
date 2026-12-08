/* SPDX-License-Identifier: BSD-2-Clause */
#include "pci_emul.h"
#undef PCI_EMUL_SET
#define PCI_EMUL_SET(x)
#include "../src/pci_virtio_gpu_vhost.c"
#include "../src/virtio.c"

uuid_t vm_uuid;
int raw_stdio;
static bool surface_active;
static bool expect_system_cursor_hide;
static unsigned system_cursor_hides;
static uint32_t last_source_width, last_source_height;
static int last_output_width, last_output_height;
static char events[64];
static unsigned event_count;
static bool fail_reset, supersede_reset;
static struct pci_vhost_softc *reset_device;
static unsigned resets;
static struct scorpi_vhost_gpu_power last_power;
static unsigned power_requests;

int virtio_vhost_transport_request_gpu_power(const char *id,
    const struct scorpi_vhost_gpu_power *power)
{
    (void)id;
    assert(pthread_mutex_trylock(&reset_device->vsc_mtx) == 0);
    pthread_mutex_unlock(&reset_device->vsc_mtx);
    last_power = *power; ++power_requests;
    return 0;
}

int virtio_vhost_transport_reset_device(const char *backend_id,
    uint32_t generation)
{
	(void)backend_id;
	assert(pthread_mutex_trylock(&reset_device->vsc_mtx) == 0);
	pthread_mutex_unlock(&reset_device->vsc_mtx);
	assert(generation == reset_device->vhost.reset_generation);
	assert(reset_device->vsc_vs.vs_status != 0);
	++resets;
	if (supersede_reset) {
		supersede_reset = false;
		++reset_device->vhost.reset_generation;
	}
	return (fail_reset ? -1 : 0);
}

int virtio_vhost_transport_request_queue_reset(const char *backend_id,
    const struct scorpi_vhost_queue_reset *reset)
{
	(void)backend_id; (void)reset;
	assert(false);
	return (-1);
}

static void record(char event)
{
	assert(event_count < sizeof(events));
	events[event_count++] = event;
}

void console_set_hardware_mouse(bool enabled)
{
	(void)enabled; assert(false);
}

void console_move_cursor(int x, int y)
{
	(void)x; (void)y; assert(false);
}

void console_set_mouse_scanout(bool active, int w, int h, int stride,
    uint32_t format, int hot_x, int hot_y, const char *name)
{
    assert(expect_system_cursor_hide && !active && !w && !h && !stride &&
        !format && !hot_x && !hot_y && !name);
    ++system_cursor_hides;record('C');
}

void console_set_display_surface(bool active, int w, int h, uint32_t format,
    uint32_t handle_type, uint64_t id, uint64_t fence, uint64_t sequence)
{
	(void)w; (void)h; (void)format; (void)handle_type;
	(void)id; (void)fence; (void)sequence;
	surface_active = active;
	record(active ? 'I' : 'U');
}

void console_set_display_surface_viewport(bool active, int w, int h, uint32_t format,
    uint32_t handle_type, uint64_t id, uint64_t fence, uint64_t sequence,
    uint32_t source_width, uint32_t source_height)
{
	last_source_width = source_width;
	last_source_height = source_height;
	last_output_width = w;
	last_output_height = h;
	console_set_display_surface(active, w, h, format, handle_type, id, fence, sequence);
}

void console_set_scanout(bool active, int w, int h, int stride,
    uint32_t format, const char *name, size_t size, bool timer)
{
	(void)w; (void)h; (void)stride; (void)format; (void)size;
	assert(active && name);
	/* Viewer discards this notification if the old IOSurface is active. */
	assert(!surface_active);
	record(timer ? 'L' : 'S');
}

void console_update_scanout_rect(int x, int y, int w, int h)
{
	(void)x; (void)y; (void)w; (void)h;
}

void pci_vhost_clear_features(struct pci_vhost_state *state)
{
	state->features = 0;
	state->features_negotiated = false;
}

void pci_vhost_advance_reset_generation(struct pci_vhost_state *state)
{
	state->reset_generation++;
}

int pci_vhost_bind_transport(struct pci_vhost_state *state, struct vmctx *ctx,
    const struct pci_vhost_transport_info *info)
{
	(void)state; (void)ctx; (void)info;
	return (0);
}

void pci_lintr_deassert(struct pci_devinst *pi) { (void)pi; }
int pci_msix_table_bar(struct pci_devinst *pi) { (void)pi; return (3); }
int pci_msix_pba_bar(struct pci_devinst *pi) { (void)pi; return (3); }

/* Display reset must not map guest rings, kick queues, or program MSI-X. */
void *paddr_guest2host(struct vmctx *ctx, uintptr_t address, size_t size)
{
	(void)ctx; (void)address; (void)size;
	abort();
}

int pci_vhost_notify_queue_kick(struct pci_vhost_state *state, struct vmctx *ctx,
    const struct pci_vhost_transport_info *info, uint32_t index)
{
	(void)state; (void)ctx; (void)info; (void)index;
	abort();
}

int pci_emul_msix_twrite(struct pci_devinst *pi, uint64_t offset, int size,
    uint64_t value)
{
	(void)pi; (void)offset; (void)size; (void)value;
	abort();
}

uint64_t pci_emul_msix_tread(struct pci_devinst *pi, uint64_t offset, int size)
{
	(void)pi; (void)offset; (void)size;
	assert(false);
	return (0);
}

int main(void)
{
	uint8_t firmware_pixels[16];
	struct pci_devinst pi = {0};
	struct pci_vhost_softc sc = {0};
	pthread_mutexattr_t attr;
	pthread_mutexattr_init(&attr);
	pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(&sc.vsc_mtx, &attr);
	pthread_mutexattr_destroy(&attr);
	sc.vsc_consts.vc_nvq = VHOST_GPU_QUEUE_COUNT;
	sc.vsc_consts.vc_reset = pci_vhost_reset;
	sc.vsc_vs.vs_vc = &sc.vsc_consts;
	sc.vsc_vs.vs_pi = &pi;
	sc.vsc_vs.vs_queues = sc.queues;
	sc.vsc_vs.vs_mtx = &sc.vsc_mtx;
	sc.vsc_vs.vs_status = VIRTIO_CONFIG_STATUS_DRIVER_OK;
	pi.pi_arg = &sc;
	sc.legacy_fb_base = firmware_pixels;
	sc.legacy_fb_size = sizeof(firmware_pixels);
	sc.resx = sc.resy = 2;
	snprintf(sc.legacy_fb_shm_name, sizeof(sc.legacy_fb_shm_name), "legacy");
	assert(pipe(sc.reset_fds) == 0);
	assert(fcntl(sc.reset_fds[0], F_SETFL, O_NONBLOCK) == 0);
	assert(fcntl(sc.reset_fds[1], F_SETFL, O_NONBLOCK) == 0);
	sc.renderer_surface_active = surface_active = true;
	memset(firmware_pixels, 0xaa, sizeof(firmware_pixels));
	vi_pci_reset(&pi);
	/* Reset is not complete while the renderer may still read old rings. */
	assert(pci_vhost_barread(&pi, VHOST_GPU_MODERN_BAR,
	    VIRTIO_PCI_COMMON_STATUS, 1) != 0);
	reset_device = &sc;
	fail_reset = true;
	pci_vhost_send_queue_resets(sc.reset_fds[0], EVF_READ, &sc);
	assert(sc.device_reset_pending && sc.vsc_vs.vs_status != 0);
	fail_reset = false;
	supersede_reset = true;
	pci_vhost_send_queue_resets(sc.reset_fds[0], EVF_READ, &sc);
	assert(sc.device_reset_pending && sc.vsc_vs.vs_status != 0);
	pci_vhost_send_queue_resets(sc.reset_fds[0], EVF_READ, &sc);
	assert(!sc.device_reset_pending && sc.vsc_vs.vs_status == 0 && resets == 3);
	pci_vhost_send_queue_resets(sc.reset_fds[0], EVF_READ, &sc);
	assert(resets == 3);
	assert(!sc.renderer_surface_active && !sc.renderer_scanout_active);
	assert(event_count == 2 && events[0] == 'U' && events[1] == 'L');
	for (unsigned i = 0; i < sizeof(firmware_pixels); i++)
		assert(firmware_pixels[i] == 0);

	/* Late backend reset notices must preserve pixels written by firmware. */
	memset(firmware_pixels, 0x5a, sizeof(firmware_pixels));
	struct scorpi_vhost_display_surface surface = {0};
	struct scorpi_vhost_scanout scanout = {0};
	pci_vhost_apply_renderer_display_surface(&sc, &surface);
	pci_vhost_apply_renderer_scanout(&sc, &scanout);
	for (unsigned i = 0; i < sizeof(firmware_pixels); i++)
		assert(firmware_pixels[i] == 0x5a);

	/* Old frame publications cannot reclaim the display during boot. */
	unsigned before = event_count;
	surface.flags = SCORPI_VHOST_DISPLAY_SURFACE_F_ENABLED;
	surface.width = surface.height = 2;
	surface.surface_id = 1;
	scanout.flags = SCORPI_VHOST_SCANOUT_F_ENABLED;
	scanout.width = scanout.height = 2;
	scanout.shm_size = sizeof(firmware_pixels);
	snprintf(scanout.shm_name, sizeof(scanout.shm_name), "renderer");
	pci_vhost_apply_renderer_display_surface(&sc, &surface);
	pci_vhost_apply_renderer_scanout(&sc, &scanout);
	assert(event_count == before);

	/* New driver frames resume normally. IOSurface -> shared memory must
	 * also notify the source release before the replacement scanout. */
	sc.vsc_vs.vs_status = VIRTIO_CONFIG_STATUS_DRIVER_OK;
	pci_vhost_apply_renderer_display_surface(&sc, &surface);
	assert(sc.renderer_surface_active && surface_active);
	before = event_count;
	pci_vhost_apply_renderer_scanout(&sc, &scanout);
	assert(event_count == before + 2 && events[before] == 'U' &&
	    events[before + 1] == 'S');
	assert(sc.renderer_scanout_active && !sc.renderer_surface_active);
	/* A genuine renderer-to-firmware transition still clears old contents. */
	memset(firmware_pixels, 0x5a, sizeof(firmware_pixels));
	scanout.flags = 0;
	pci_vhost_apply_renderer_scanout(&sc, &scanout);
	for (unsigned i = 0; i < sizeof(firmware_pixels); i++)
		assert(firmware_pixels[i] == 0);
	pci_vhost_apply_renderer_display_surface(&sc, &surface);
	memset(firmware_pixels, 0x5a, sizeof(firmware_pixels));
	surface.flags = 0;
	pci_vhost_apply_renderer_display_surface(&sc, &surface);
	for (unsigned i = 0; i < sizeof(firmware_pixels); i++)
		assert(firmware_pixels[i] == 0);
	/* Logical scanout dimensions must not follow an application's crop. */
	struct scorpi_vhost_msg message = {0};
	message.header.request = SCORPI_VHOST_MSG_DISPLAY_SURFACE;
	message.header.size = sizeof(message.payload.display_surface);
	surface.flags = SCORPI_VHOST_DISPLAY_SURFACE_F_ENABLED;
	surface.width = 1024; surface.height = 768;
	surface.source_width = 128; surface.source_height = 96;
	message.payload.display_surface = surface;
	pci_vhost_backend_event(&sc, &message);
	assert(last_output_width == 1024 && last_output_height == 768);
	assert(last_source_width == 128 && last_source_height == 96);
	/* Legacy messages never inherit bytes beyond their frozen prefix. */
	message.header.size = offsetof(struct scorpi_vhost_display_surface, source_width);
	pci_vhost_backend_event(&sc, &message);
	assert(last_output_width == 1024 && last_output_height == 768);
	assert(last_source_width == 0 && last_source_height == 0);
	before = event_count;
	message.header.size++;
	pci_vhost_backend_event(&sc, &message);
	assert(event_count == before);

	/* S4 firmware reset must retain the live kernel/user queue contexts.
	 * A matching resume reuses them; a fresh driver explicitly discards them. */
	sc.vsc_consts.vc_hv_caps |= 1ULL << SCORPI_GPU_POWER_FEATURE_BIT;
	sc.vsc_vs.vs_negotiated_caps |= 1ULL << SCORPI_GPU_POWER_FEATURE_BIT;
	sc.vsc_vs.vs_status = 0x0f;
	sc.vsc_consts.vc_nvq = sc.vhost.queue_count = VHOST_GPU_QUEUE_CAPACITY;
	sc.queues[0].vq_enabled = sc.queues[67].vq_enabled = 1;
	sc.queues[0].vq_desc_gpa = 0x100000;
	sc.queues[67].vq_desc_gpa = 0x800000;
	sc.queues[0].vq_last_avail = 123;
	sc.queues[67].vq_last_avail = 456;
	const unsigned old_resets = resets;
	const uint32_t old_generation = sc.vhost.reset_generation;
	pci_vhost_cfgwrite(&sc, SCORPI_GPU_POWER_COOKIE_OFFSET, 4, 37);
	pci_vhost_cfgwrite(&sc, SCORPI_GPU_POWER_COMMAND_OFFSET, 4, SCORPI_GPU_POWER_SAVE);
	assert(sc.power_status == SCORPI_GPU_POWER_SAVING);
	pci_vhost_send_queue_resets(sc.reset_fds[0], EVF_READ, &sc);
	assert(power_requests == 1 && last_power.cookie == 37 &&
	    last_power.command == SCORPI_GPU_POWER_SAVE);
	message.header.request = SCORPI_VHOST_MSG_GPU_POWER_DONE;
	message.header.size = sizeof(message.payload.gpu_power);
	message.payload.gpu_power = last_power;
	message.payload.gpu_power.status = SCORPI_GPU_POWER_SAVED;
	message.payload.gpu_power.cookie++;
	pci_vhost_backend_event(&sc, &message);
	assert(sc.power_status == SCORPI_GPU_POWER_SAVING); // stale ACK cannot freeze us.
	message.payload.gpu_power.cookie--;
	message.payload.gpu_power.serial++;
	pci_vhost_backend_event(&sc, &message);
	assert(sc.power_status == SCORPI_GPU_POWER_SAVING);
	message.payload.gpu_power.serial--;
	pci_vhost_backend_event(&sc, &message);
	assert(sc.power_status == SCORPI_GPU_POWER_SAVED);
	vi_pci_reset(&pi);
	vi_pci_reset(&pi); // Firmware may reset more than once.
	assert(!sc.device_reset_pending && resets == old_resets);
	assert(sc.vhost.reset_generation == old_generation);
	assert(sc.queues[0].vq_enabled && sc.queues[67].vq_enabled);
	assert(sc.queues[0].vq_desc_gpa == 0x100000 && sc.queues[67].vq_desc_gpa == 0x800000);
	assert(sc.queues[0].vq_last_avail == 123 && sc.queues[67].vq_last_avail == 456);
	assert(pci_vhost_barread(&pi, VHOST_GPU_MODERN_BAR, VIRTIO_PCI_COMMON_STATUS, 1) == 0);
	pci_vhost_barwrite(&pi, VHOST_GPU_MODERN_BAR, VIRTIO_PCI_COMMON_STATUS, 1, 0);
	assert(sc.power_status == SCORPI_GPU_POWER_SAVED && !sc.device_reset_pending);
	pci_vhost_cfgwrite(&sc, SCORPI_GPU_POWER_COMMAND_OFFSET, 4, SCORPI_GPU_POWER_RESTORE);
	pci_vhost_send_queue_resets(sc.reset_fds[0], EVF_READ, &sc);
	message.payload.gpu_power = last_power;
	message.payload.gpu_power.status = SCORPI_GPU_POWER_ACTIVE;
	pci_vhost_backend_event(&sc, &message);
	assert(sc.power_status == SCORPI_GPU_POWER_ACTIVE && sc.vsc_vs.vs_status == 0x0f);
	assert(sc.queues[67].vq_last_avail == 456 && resets == old_resets);
	pci_vhost_cfgwrite(&sc, SCORPI_GPU_POWER_COMMAND_OFFSET, 4, SCORPI_GPU_POWER_DISCARD);
	assert(sc.power_status == SCORPI_GPU_POWER_ACTIVE && sc.device_reset_pending);
	assert(!sc.queues[0].vq_enabled && !sc.queues[67].vq_enabled);
	pci_vhost_send_queue_resets(sc.reset_fds[0], EVF_READ, &sc);
	assert(resets == old_resets + 1);

    // A CPU framebuffer takeover stops ring admission while the renderer still
    // owns an IOSurface. Drawing needs neither a reset acknowledgement nor a GPU.
    uint8_t crash_pixels[64];memset(crash_pixels,0xa5,sizeof(crash_pixels));
    sc.legacy_fb_base=crash_pixels;sc.legacy_fb_size=sizeof(crash_pixels);
    sc.resx=sc.resy=2;sc.renderer_surface_active=surface_active=true;
    sc.vsc_vs.vs_status=VIRTIO_CONFIG_STATUS_DRIVER_OK;
    assert(pci_vhost_barread(&pi,VHOST_LEGACY_CTRL_BAR,SCORPI_SYSTEM_DISPLAY_MAGIC_OFFSET,4)==SCORPI_SYSTEM_DISPLAY_MAGIC);
    assert(pci_vhost_barread(&pi,VHOST_LEGACY_CTRL_BAR,SCORPI_SYSTEM_DISPLAY_MAGIC_OFFSET,2)==0);
    assert(pci_vhost_barread(&pi,VHOST_LEGACY_CTRL_BAR,SCORPI_SYSTEM_DISPLAY_COMMAND_OFFSET,4)==0);
    before=event_count;
    pci_vhost_barwrite(&pi,VHOST_LEGACY_CTRL_BAR,SCORPI_SYSTEM_DISPLAY_COMMAND_OFFSET,2,SCORPI_SYSTEM_DISPLAY_ENABLE);
    pci_vhost_barwrite(&pi,VHOST_LEGACY_CTRL_BAR,SCORPI_SYSTEM_DISPLAY_COMMAND_OFFSET,4,99);
    assert(event_count==before && !sc.system_display_active);
    sc.resx=0;
    pci_vhost_barwrite(&pi,VHOST_LEGACY_CTRL_BAR,SCORPI_SYSTEM_DISPLAY_COMMAND_OFFSET,4,SCORPI_SYSTEM_DISPLAY_ENABLE);
    assert(event_count==before && !sc.system_display_active);sc.resx=2;
    sc.legacy_fb_size=63;
    pci_vhost_barwrite(&pi,VHOST_LEGACY_CTRL_BAR,SCORPI_SYSTEM_DISPLAY_COMMAND_OFFSET,4,SCORPI_SYSTEM_DISPLAY_ENABLE);
    assert(event_count==before && !sc.system_display_active);sc.legacy_fb_size=64;
    expect_system_cursor_hide=true;
    const unsigned crash_resets_before=resets,crash_power_before=power_requests;
    const uint32_t crash_generation=sc.vhost.reset_generation;
    // Cover a retained adapter and saturated power serial with no negotiated
    // power feature. Takeover must still request a real cold backend reset.
    sc.power_status=SCORPI_GPU_POWER_SAVED;
    sc.power_serial=UINT64_MAX;sc.power_cookie=0x1234;
    sc.power_command=SCORPI_GPU_POWER_SAVE;sc.power_send=true;
    sc.power_saved_status=VIRTIO_CONFIG_STATUS_DRIVER_OK;
    sc.vsc_consts.vc_hv_caps=0;
    sc.queues[67].vq_last_avail=456;
    pci_vhost_barwrite(&pi,VHOST_LEGACY_CTRL_BAR,SCORPI_SYSTEM_DISPLAY_COMMAND_OFFSET,4,SCORPI_SYSTEM_DISPLAY_ENABLE);
    assert(sc.device_reset_pending && sc.vsc_vs.vs_status==VIRTIO_CONFIG_S_NEEDS_RESET);
    assert(sc.vhost.reset_generation!=crash_generation && !sc.queues[67].vq_last_avail);
    assert(sc.power_status==SCORPI_GPU_POWER_ACTIVE && !sc.power_send && !sc.power_command && !sc.power_cookie && !sc.power_saved_status);
    assert(resets==crash_resets_before && power_requests==crash_power_before);
    assert(sc.system_display_active && !sc.renderer_surface_active && !sc.renderer_scanout_active && !surface_active);
    assert(event_count==before+3 && events[before]=='C' && events[before+1]=='U' && events[before+2]=='L');
    assert(system_cursor_hides==1);
    assert(pci_vhost_barread(&pi,VHOST_LEGACY_CTRL_BAR,SCORPI_SYSTEM_DISPLAY_COMMAND_OFFSET,4)==SCORPI_SYSTEM_DISPLAY_ENABLE);
    for(unsigned i=0;i<sizeof(crash_pixels);++i)assert(crash_pixels[i]==0);
    // Subsequent CPU stores need no renderer transaction or completion.
    pci_vhost_legacy_fb_write(&sc,0,4,0x00ffffffu);
    uint32_t pixel;memcpy(&pixel,crash_pixels,4);assert(pixel==0x00ffffffu);
    before=event_count;
    const uint32_t active_generation=sc.vhost.reset_generation;
    pci_vhost_barwrite(&pi,VHOST_LEGACY_CTRL_BAR,SCORPI_SYSTEM_DISPLAY_COMMAND_OFFSET,4,SCORPI_SYSTEM_DISPLAY_ENABLE);
    memcpy(&pixel,crash_pixels,4);
    assert(pixel==0x00ffffffu && event_count==before && sc.vhost.reset_generation==active_generation && system_cursor_hides==1);
    struct scorpi_vhost_msg stale_power={0};
    stale_power.header.request=SCORPI_VHOST_MSG_GPU_POWER_DONE;
    stale_power.header.size=sizeof(stale_power.payload.gpu_power);
    stale_power.payload.gpu_power.serial=UINT64_MAX;
    stale_power.payload.gpu_power.cookie=0x1234;
    stale_power.payload.gpu_power.command=SCORPI_GPU_POWER_SAVE;
    stale_power.payload.gpu_power.status=SCORPI_GPU_POWER_SAVED;
    pci_vhost_backend_event(&sc,&stale_power);
    stale_power.payload.gpu_power.status=SCORPI_GPU_POWER_FAILED;
    pci_vhost_backend_event(&sc,&stale_power);
    assert(sc.power_status==SCORPI_GPU_POWER_ACTIVE && sc.system_display_active);
    surface.flags=SCORPI_VHOST_DISPLAY_SURFACE_F_ENABLED;
    scanout.flags=SCORPI_VHOST_SCANOUT_F_ENABLED;
    pci_vhost_apply_renderer_display_surface(&sc,&surface);
    pci_vhost_apply_renderer_scanout(&sc,&scanout);
    surface.flags=scanout.flags=0;
    pci_vhost_apply_renderer_display_surface(&sc,&surface);
    pci_vhost_apply_renderer_scanout(&sc,&scanout);
    assert(event_count==before && sc.system_display_active);
    memcpy(&pixel,crash_pixels,4);assert(pixel==0x00ffffffu);
    // Completion of the asynchronous GPU reset must not erase CPU pixels or
    // relinquish crash-screen ownership. Admission remains stopped at status 0.
    pci_vhost_send_queue_resets(sc.reset_fds[0],EVF_READ,&sc);
    memcpy(&pixel,crash_pixels,4);
    assert(resets==crash_resets_before+1 && power_requests==crash_power_before);
    assert(!sc.device_reset_pending && sc.vsc_vs.vs_status==0 && sc.system_display_active && pixel==0x00ffffffu);
    // A subsequent cold driver reset, followed by fresh frames, relinquishes ownership.
    vi_pci_reset(&pi);assert(!sc.system_display_active);
    pci_vhost_send_queue_resets(sc.reset_fds[0],EVF_READ,&sc);
    sc.vsc_vs.vs_status=VIRTIO_CONFIG_STATUS_DRIVER_OK;
    surface.flags=SCORPI_VHOST_DISPLAY_SURFACE_F_ENABLED;
    pci_vhost_apply_renderer_display_surface(&sc,&surface);
    assert(sc.renderer_surface_active && surface_active);

	pthread_mutex_destroy(&sc.vsc_mtx);
	close(sc.reset_fds[0]);
	close(sc.reset_fds[1]);
	return (0);
}
