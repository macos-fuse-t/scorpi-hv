/* SPDX-License-Identifier: BSD-2-Clause */

#include <time.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <scorpi/protocol/audio.h>

static int test_clock_gettime(clockid_t clock, struct timespec *ts);

#define clock_gettime test_clock_gettime
#define paddr_guest2host test_guest2host
#include "../src/pci_xhci.c"
#undef paddr_guest2host
#undef clock_gettime
#include "../src/usb_audio.c"

static uint8_t guest_ram[0x8000] __aligned(4096);
static uint64_t microframe;

static int
test_clock_gettime(clockid_t clock, struct timespec *ts)
{
	assert(clock == CLOCK_MONOTONIC);
	ts->tv_sec = microframe / 8000;
	ts->tv_nsec = (microframe % 8000) * 125000;
	return (0);
}

void *
test_guest2host(struct vmctx *ctx __unused, uintptr_t addr, size_t len)
{
	assert(addr <= sizeof(guest_ram) && len <= sizeof(guest_ram) - addr);
	return (guest_ram + addr);
}

static void
descriptor_test(void)
{
	struct uaudio_softc audio = {0};
	struct usb_device_request req = {
		.bmRequestType = UT_READ_DEVICE,
		.bRequest = UR_GET_DESCRIPTOR,
		.wValue = MSETW(UDESC_CONFIG << 8),
		.wLength = MSETW(255),
	};
	struct usb_data_xfer xfer = {.ureq = &req};
	uint8_t config[256] = {0};
	unsigned interfaces = 0, endpoints = 0;

	usb_data_xfer_append(&xfer, config, 13, NULL, 0);
	usb_data_xfer_append(&xfer, config + 13, 242, NULL, 0);
	assert(ue_audio.ue_request(&audio, &xfer) == USB_ERR_SHORT_XFER);
	unsigned length = UGETW(config + 2);
	assert(length == sizeof(uaudio_config));
	assert(config[4] == 2);
	assert(config[length] == 0);
	for (unsigned i = 0; i < length; i += config[i]) {
		assert(config[i] >= 2 && config[i] <= length - i);
		if (config[i + 1] == UDESC_INTERFACE)
			interfaces++;
		if (config[i + 1] == UDESC_ENDPOINT) {
			endpoints++;
			assert(config[i] == 9 && config[i + 2] == 1);
			assert(UGETW(config + i + 4) == 192);
			assert(config[i + 6] == 1);
		}
	}
	assert(interfaces == 3 && endpoints == 1);
	assert(XHCI_PS_SPEED_GET(pci_xhci_port_speed(&ue_audio)) ==
	    XHCI_PS_SPEED_FULL);
}

static void
playback_test(void)
{
	struct uaudio_softc audio = {
		.configured = true,
		.streaming = true,
		.mtx = PTHREAD_MUTEX_INITIALIZER,
		.read_pos = UAUDIO_BUFFER_BYTES - 96,
	};
	struct pci_devinst pi = {0};
	struct xhci_dcbaa dcbaa = {.dcba[1] = 0x1000};
	struct xhci_event_ring_seg segment = {
		.qwEvrsTablePtr = 0x3000,
		.dwEvrsTableSize = 16,
	};
	struct pci_xhci_softc hc = {.xsc_pi = &pi, .mf_epoch = 1000,
	    .mtx = PTHREAD_MUTEX_INITIALIZER};
	struct xhci_dev_ctx *ctx = (void *)(guest_ram + 0x1000);
	struct xhci_trb *trb = (void *)(guest_ram + 0x2000);
	struct xhci_trb *event = (void *)(guest_ram + 0x3000);
	struct pci_xhci_dev_emu dev = {.xsc = &hc, .dev_ctx = ctx,
	    .dev_ue = &ue_audio, .dev_sc = &audio,
	    .dev_slotstate = XHCI_ST_CONFIGURED, .hci.hci_address = 1};
	struct pci_xhci_dev_emu *slots[XHCI_MAX_SLOTS] = {&dev};
	struct pci_xhci_dev_emu *devices[XHCI_MAX_DEVS] = {&dev};
	struct usb_data_xfer xfer = {0};
	const uint32_t isoch = XHCI_TRB_3_TYPE_SET(XHCI_TRB_TYPE_ISOCH) |
	    XHCI_TRB_3_CYCLE_BIT;
	const uint32_t asap = isoch | XHCI_TRB_3_ISO_SIA_BIT;
	uint8_t pcm[3 * UAUDIO_PACKET_BYTES];
	AudioBufferList buffers = {.mNumberBuffers = 1,
	    .mBuffers[0] = {UAUDIO_CHANNELS, sizeof(pcm), pcm}};
	AudioUnitRenderActionFlags flags = 0;

	hc.slots = slots;
	hc.devices = devices;
	hc.opregs.dcbaa_p = &dcbaa;
	hc.rtsregs.erstba_p = &segment;
	hc.rtsregs.erst_p = event;
	hc.rtsregs.intrreg.erdp = segment.qwEvrsTablePtr;
	hc.rtsregs.event_pcs = 1;
	ctx->ctx_ep[2].dwEpCtx0 = XHCI_EPCTX_0_IVAL_SET(3) |
	    XHCI_ST_EPCTX_RUNNING;
	ctx->ctx_ep[2].dwEpCtx1 = XHCI_EPCTX_1_EPTYPE_SET(XHCI_EP_ISOCH_OUT);
	ctx->ctx_ep[2].qwEpCtx2 = 0x2001;
	dev.eps[2].ep_xfer = &xfer;
	pci_xhci_init_ep(&dev, 2);

	trb[0] = (struct xhci_trb){0x4000, 64, asap | XHCI_TRB_3_CHAIN_BIT};
	trb[1] = (struct xhci_trb){0x4040, 128, XHCI_TRB_3_CYCLE_BIT |
	    XHCI_TRB_3_TYPE_SET(XHCI_TRB_TYPE_NORMAL) | XHCI_TRB_3_IOC_BIT};
	trb[2] = (struct xhci_trb){0x5000, 192, asap | XHCI_TRB_3_IOC_BIT};
	trb[3] = (struct xhci_trb){0x6000, 192, isoch | XHCI_TRB_3_FRID_SET(4) |
	    XHCI_TRB_3_IOC_BIT};
	memset(guest_ram + 0x4000, 0x11, 64);
	memset(guest_ram + 0x4040, 0x22, 128);
	memset(guest_ram + 0x5000, 0x33, 192);
	memset(guest_ram + 0x6000, 0x44, 192);

	microframe = 1000;
	pci_xhci_device_doorbell(&hc, 1, 2, 0);
	assert(hc.rtsregs.er_events_cnt == 0);
	pci_xhci_isoch_tick(0, EVF_TIMER, &hc);
	assert(hc.rtsregs.er_events_cnt == 1);
	microframe = 1007;
	pci_xhci_isoch_tick(0, EVF_TIMER, &hc);
	assert(hc.rtsregs.er_events_cnt == 1);
	microframe = 1016;
	pci_xhci_isoch_tick(0, EVF_TIMER, &hc);
	assert(hc.rtsregs.er_events_cnt == 2);
	assert(dev.eps[2].ep_iso_next == 1032);
	assert(pci_xhci_rtsregs_read(&hc, XHCI_MFINDEX) == 16);
	microframe = 1032;
	pci_xhci_isoch_tick(0, EVF_TIMER, &hc);
	assert(hc.rtsregs.er_events_cnt == 3);
	for (unsigned i = 0; i < 3; i++)
		assert(XHCI_TRB_2_ERROR_GET(event[i].dwTrb2) ==
		    XHCI_TRB_ERROR_SUCCESS);
	microframe = 1040;
	pci_xhci_isoch_tick(0, EVF_TIMER, &hc);
	assert(dev.eps[2].ep_iso_next == 0);
	assert(hc.rtsregs.er_events_cnt == 4);
	assert(XHCI_TRB_3_TYPE_GET(event[3].dwTrb3) == XHCI_TRB_EVENT_TRANSFER);
	assert(XHCI_TRB_3_SLOT_GET(event[3].dwTrb3) == 1);
	assert(XHCI_TRB_3_EP_GET(event[3].dwTrb3) == 2);
	assert(event[3].dwTrb2 ==
	    XHCI_TRB_2_ERROR_SET(XHCI_TRB_ERROR_RING_UNDERRUN));
	assert(event[3].qwTrb0 ==
	    (ctx->ctx_ep[2].qwEpCtx2 & XHCI_EPCTX_2_TR_DQ_PTR_MASK));
	microframe = 1048;
	pci_xhci_isoch_tick(0, EVF_TIMER, &hc);
	assert(hc.rtsregs.er_events_cnt == 4);

	uaudio_render(&audio, &flags, NULL, 0, sizeof(pcm) / UAUDIO_FRAME_BYTES,
	    &buffers);
	assert(flags == 0 && audio.used == 0);
	assert(memcmp(pcm, guest_ram + 0x4000, UAUDIO_PACKET_BYTES) == 0);
	assert(memcmp(pcm + UAUDIO_PACKET_BYTES, guest_ram + 0x5000,
	    UAUDIO_PACKET_BYTES) == 0);
	assert(memcmp(pcm + 2 * UAUDIO_PACKET_BYTES, guest_ram + 0x6000,
	    UAUDIO_PACKET_BYTES) == 0);

	mevent_delete(hc.iso_timer);
	pthread_mutex_destroy(&hc.mtx);
	pthread_mutex_destroy(&audio.mtx);
}

/* Fixed v1 bytes keep changes to the shared header from silently changing
 * both ends of the protocol at once. The payload is always little-endian. */
static void
wire_compatibility_test(void)
{
	static const uint8_t v1_pcm[] = {
		'S', 'C', 'A', '1',   0, 0, 0, 5,
		0x01, 0x23, 0x45, 0x67,   0x89, 0xab, 0xcd, 0xef,
		0, 0, 0, 0,   0, 0, 0x07, 0x80,
	};
	struct scorpi_audio_header h = scorpi_audio_encode(SCORPI_AUDIO_PLAYBACK_PCM,
	    0x01234567, 0x89abcdef, 0, SCORPI_AUDIO_MAX_PCM);
	assert(sizeof(h) == sizeof(v1_pcm) && memcmp(&h, v1_pcm, sizeof(h)) == 0);
	assert(scorpi_audio_decode(&h));
	assert(h.type == 5 && h.tag == 0x01234567 && h.stream == 0x89abcdef);
	assert(h.flags == 0 && h.length == 1920);
}

static void
socket_playback_test(void)
{
	const char *tmp = getenv("TMPDIR");
	char directory[PATH_MAX];
	snprintf(directory, sizeof(directory), "%s/usb-audio-XXXXXX", tmp ? tmp : P_tmpdir);
	assert(mkdtemp(directory));
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	assert(snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/audio.sock", directory) < (int)sizeof(addr.sun_path));
	nvlist_t *options = nvlist_create(0);
	nvlist_add_string(options, "socket", addr.sun_path);
	struct uaudio_softc *audio = uaudio_init(NULL, options);
	assert(audio && audio->socket && !audio->output);
	nvlist_destroy(options);
	assert(uaudio_set_stream(audio, true) == USB_ERR_NORMAL_COMPLETION);

	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	assert(fd >= 0 && connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
	struct timeval timeout = {.tv_sec = 2};
	assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
	// Offer both directions as a future client would. HV selects playback only.
	struct scorpi_audio_header h = scorpi_audio_encode(SCORPI_AUDIO_HELLO, 0, 0,
	    SCORPI_AUDIO_PLAYBACK | SCORPI_AUDIO_CAPTURE, 0);
	assert(write(fd, &h, 3) == 3);
	assert(write(fd, (char *)&h + 3, sizeof(h) - 3) == sizeof(h) - 3);
	assert(recv(fd, &h, sizeof(h), MSG_WAITALL) == sizeof(h));
	const uint8_t v1_welcome[24] = {
		'S', 'C', 'A', '1',   0, 0, 0, 2,
		0, 0, 0, 0,   0, 0, 0, 0,
		0, 0, 0, 1,   0, 0, 0, 0,
	};
	assert(memcmp(&h, v1_welcome, sizeof(v1_welcome)) == 0);
	h = scorpi_audio_encode(SCORPI_AUDIO_SET_STATE, 1, 0, SCORPI_AUDIO_PLAYBACK, 0);
	assert(write(fd, &h, sizeof(h)) == sizeof(h));
	assert(recv(fd, &h, sizeof(h), MSG_WAITALL) == sizeof(h));
	assert(ntohl(h.type) == 4 && ntohl(h.tag) == 1 && h.stream);
	uint32_t stream = h.stream;

	uint8_t packet[UAUDIO_PACKET_BYTES], received[sizeof(packet)];
	memset(packet, 0x46, sizeof(packet));
	struct usb_data_xfer xfer = {0};
	usb_data_xfer_append(&xfer, packet, sizeof(packet), NULL, 0);
	assert(uaudio_data(audio, &xfer, USB_XFER_OUT, UAUDIO_PLAYBACK_EP) == USB_ERR_NORMAL_COMPLETION);
	assert(recv(fd, &h, sizeof(h), MSG_WAITALL) == sizeof(h));
	assert(ntohl(h.type) == SCORPI_AUDIO_PLAYBACK_PCM && h.stream == stream && ntohl(h.length) == sizeof(packet));
	assert(recv(fd, received, sizeof(received), MSG_WAITALL) == sizeof(received));
	assert(memcmp(packet, received, sizeof(packet)) == 0);

	h = scorpi_audio_encode(SCORPI_AUDIO_SET_STATE, 2, 0, 0, 0);
	assert(write(fd, &h, sizeof(h)) == sizeof(h));
	assert(recv(fd, &h, sizeof(h), MSG_WAITALL) == sizeof(h));
	assert(ntohl(h.type) == 4 && ntohl(h.tag) == 2 && !h.stream &&
	    ntohl(h.flags) == SCORPI_AUDIO_PLAYBACK);
	h = scorpi_audio_encode(SCORPI_AUDIO_SET_STATE, 3, 0, SCORPI_AUDIO_CAPTURE, 0);
	assert(write(fd, &h, sizeof(h)) == sizeof(h));
	assert(recv(fd, &h, sizeof(h), 0) == 0);
	close(fd);
	uaudio_remove(audio);
	assert(access(addr.sun_path, F_OK) == -1 && errno == ENOENT);
	assert(rmdir(directory) == 0);
}

int
main(void)
{
	wire_compatibility_test();
	descriptor_test();
	playback_test();
	socket_playback_test();
	return (0);
}
