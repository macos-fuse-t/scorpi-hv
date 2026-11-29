/* SPDX-License-Identifier: BSD-2-Clause */

#include <AudioToolbox/AudioToolbox.h>
#include <sys/param.h>
#include <stdbool.h>
#include <string.h>

#include <scorpi/protocol/audio.h>
#include "audio_socket.h"
#include "config.h"
#include "debug.h"
#include "usb.h"
#include "usbdi.h"
#include "usb_emul.h"

#define UAUDIO_RATE		SCORPI_AUDIO_RATE
#define UAUDIO_CHANNELS		SCORPI_AUDIO_PLAYBACK_CHANNELS
#define UAUDIO_FRAME_BYTES	(UAUDIO_CHANNELS * sizeof(int16_t))
#define UAUDIO_PACKET_BYTES	(UAUDIO_RATE / 1000 * UAUDIO_FRAME_BYTES)
#define UAUDIO_BUFFER_BYTES	(64 * UAUDIO_PACKET_BYTES)
#define UAUDIO_PRIME_BYTES	(16 * UAUDIO_PACKET_BYTES)

#define UAUDIO_CONTROL		0
#define UAUDIO_STREAM		1
#define UAUDIO_PLAYBACK_EP	1
#define UAUDIO_USB_INPUT	1
#define UAUDIO_SPEAKER		2

#define MSETW(value)		{ (uint8_t)(value), (uint8_t)((value) >> 8) }
#define UREQ(req, type)		((req) | ((type) << 8))

enum {
	UAUDIO_STR_LANG,
	UAUDIO_STR_MANUFACTURER,
	UAUDIO_STR_PRODUCT,
};

static const char *const uaudio_strings[] = {
	[UAUDIO_STR_MANUFACTURER] = "SCORPI",
	[UAUDIO_STR_PRODUCT] = "Scorpi Audio",
};

struct uaudio_config_desc {
	struct usb_config_descriptor config;
	struct usb_interface_descriptor control;
	uint8_t control_header[9];
	uint8_t input_terminal[12];
	uint8_t output_terminal[9];
	struct usb_interface_descriptor stream_idle;
	struct usb_interface_descriptor stream_active;
	uint8_t stream_general[7];
	uint8_t format[11];
	struct usb_endpoint_descriptor playback;
	uint8_t refresh;
	uint8_t sync_address;
	uint8_t playback_class[7];
} __packed;

static const struct usb_device_descriptor uaudio_device_desc = {
	.bLength = sizeof(uaudio_device_desc),
	.bDescriptorType = UDESC_DEVICE,
	.bcdUSB = MSETW(0x0110),
	.bMaxPacketSize = 64,
	.idVendor = MSETW(0xFB5D),
	.idProduct = MSETW(0x0005),
	.bcdDevice = MSETW(0x0100),
	.iManufacturer = UAUDIO_STR_MANUFACTURER,
	.iProduct = UAUDIO_STR_PRODUCT,
	.bNumConfigurations = 1,
};

static const struct uaudio_config_desc uaudio_config = {
	.config = {
		.bLength = sizeof(uaudio_config.config),
		.bDescriptorType = UDESC_CONFIG,
		.wTotalLength = MSETW(sizeof(uaudio_config)),
		.bNumInterface = 2,
		.bConfigurationValue = 1,
		.bmAttributes = UC_BUS_POWERED,
		.bMaxPower = 0x32,
	},
	.control = {
		.bLength = sizeof(uaudio_config.control),
		.bDescriptorType = UDESC_INTERFACE,
		.bInterfaceNumber = UAUDIO_CONTROL,
		.bInterfaceClass = UICLASS_AUDIO,
		.bInterfaceSubClass = UISUBCLASS_AUDIOCONTROL,
	},
	.control_header = {
		9, UDESC_CS_INTERFACE, 0x01, 0x00, 0x01, /* UAC 1.0 */
		9 + 12 + 9, 0, 1, UAUDIO_STREAM,
	},
	.input_terminal = {
		12, UDESC_CS_INTERFACE, 0x02, UAUDIO_USB_INPUT,
		0x01, 0x01, 0, UAUDIO_CHANNELS, 0x03, 0x00, 0, 0,
	},
	.output_terminal = {
		9, UDESC_CS_INTERFACE, 0x03, UAUDIO_SPEAKER,
		0x01, 0x03, 0, UAUDIO_USB_INPUT, 0,
	},
	.stream_idle = {
		.bLength = sizeof(uaudio_config.stream_idle),
		.bDescriptorType = UDESC_INTERFACE,
		.bInterfaceNumber = UAUDIO_STREAM,
		.bInterfaceClass = UICLASS_AUDIO,
		.bInterfaceSubClass = UISUBCLASS_AUDIOSTREAM,
	},
	.stream_active = {
		.bLength = sizeof(uaudio_config.stream_active),
		.bDescriptorType = UDESC_INTERFACE,
		.bInterfaceNumber = UAUDIO_STREAM,
		.bAlternateSetting = 1,
		.bNumEndpoints = 1,
		.bInterfaceClass = UICLASS_AUDIO,
		.bInterfaceSubClass = UISUBCLASS_AUDIOSTREAM,
	},
	.stream_general = {
		7, UDESC_CS_INTERFACE, 0x01, UAUDIO_USB_INPUT, 1, 0x01, 0,
	},
	.format = {
		11, UDESC_CS_INTERFACE, 0x02, 0x01, /* Type I PCM */
		UAUDIO_CHANNELS, sizeof(int16_t), 16, 1,
		UAUDIO_RATE & 0xff, (UAUDIO_RATE >> 8) & 0xff, UAUDIO_RATE >> 16,
	},
	.playback = {
		.bLength = sizeof(uaudio_config.playback) + 2,
		.bDescriptorType = UDESC_ENDPOINT,
		.bEndpointAddress = UE_DIR_OUT | UAUDIO_PLAYBACK_EP,
		.bmAttributes = UE_ISOCHRONOUS | UE_ISO_SYNC,
		.wMaxPacketSize = MSETW(UAUDIO_PACKET_BYTES),
		.bInterval = 1, /* one packet per full-speed frame */
	},
	.playback_class = { 7, UDESC_CS_ENDPOINT, 0x01, 0, 0, 0, 0 },
};

struct uaudio_softc {
	AudioUnit output;
	struct audio_socket *socket;
	bool configured;
	bool streaming;

	/* Core Audio consumes PCM on its render thread. */
	pthread_mutex_t mtx;
	uint8_t pcm[UAUDIO_BUFFER_BYTES];
	size_t read_pos;
	size_t used;
	bool primed;
};

static OSStatus
uaudio_render(void *arg, AudioUnitRenderActionFlags *flags,
    const AudioTimeStamp *time __unused, UInt32 bus __unused,
    UInt32 frames __unused, AudioBufferList *buffers)
{
	struct uaudio_softc *sc = arg;
	AudioBuffer *buffer = &buffers->mBuffers[0];
	uint8_t *dst = buffer->mData;
	size_t size = buffer->mDataByteSize;
	size_t len = 0;

	pthread_mutex_lock(&sc->mtx);
	if (sc->used >= MIN(size, UAUDIO_PRIME_BYTES))
		sc->primed = true;
	if (sc->primed) {
		len = MIN(size, sc->used);
		size_t first = MIN(len, sizeof(sc->pcm) - sc->read_pos);
		memcpy(dst, sc->pcm + sc->read_pos, first);
		memcpy(dst + first, sc->pcm, len - first);
		sc->read_pos = (sc->read_pos + len) % sizeof(sc->pcm);
		sc->used -= len;
		if (len < size)
			sc->primed = false;
	}
	pthread_mutex_unlock(&sc->mtx);

	memset(dst + len, 0, size - len);
	if (len == 0)
		*flags |= kAudioUnitRenderAction_OutputIsSilence;
	return (noErr);
}

static void *
uaudio_init(struct usb_hci *hci __unused, nvlist_t *nvl)
{
	const AudioComponentDescription desc = {
		.componentType = kAudioUnitType_Output,
		.componentSubType = kAudioUnitSubType_DefaultOutput,
		.componentManufacturer = kAudioUnitManufacturer_Apple,
	};
	const AudioStreamBasicDescription pcm = {
		.mSampleRate = UAUDIO_RATE,
		.mFormatID = kAudioFormatLinearPCM,
		.mFormatFlags = kAudioFormatFlagIsSignedInteger |
		    kAudioFormatFlagIsPacked,
		.mBytesPerPacket = UAUDIO_FRAME_BYTES,
		.mFramesPerPacket = 1,
		.mBytesPerFrame = UAUDIO_FRAME_BYTES,
		.mChannelsPerFrame = UAUDIO_CHANNELS,
		.mBitsPerChannel = 16,
	};
	struct uaudio_softc *sc;
	AudioComponent component;
	OSStatus status;

	const char *path = get_config_value_node(nvl, "socket");
	if (path != NULL) {
		sc = calloc(1, sizeof(*sc));
		if (sc == NULL)
			return NULL;
		sc->socket = audio_socket_open(path);
		if (sc->socket == NULL) {
			EPRINTLN("USB sound: cannot open %s: %s", path, strerror(errno));
			free(sc);
			return NULL;
		}
		return sc;
	}

	component = AudioComponentFindNext(NULL, &desc);
	if (component == NULL) {
		EPRINTLN("USB sound: Core Audio default output unit unavailable");
		return (NULL);
	}
	sc = calloc(1, sizeof(*sc));
	if (sc == NULL)
		return (NULL);
	if (pthread_mutex_init(&sc->mtx, NULL) != 0) {
		free(sc);
		return (NULL);
	}

	const AURenderCallbackStruct render = { uaudio_render, sc };
	status = AudioComponentInstanceNew(component, &sc->output);
	if (status == noErr)
		status = AudioUnitSetProperty(sc->output,
		    kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input,
		    0, &pcm, sizeof(pcm));
	if (status == noErr)
		status = AudioUnitSetProperty(sc->output,
		    kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input,
		    0, &render, sizeof(render));
	if (status == noErr)
		status = AudioUnitInitialize(sc->output);
	if (status != noErr) {
		EPRINTLN("USB sound: Core Audio initialization failed (%d)", status);
		if (sc->output != NULL)
			AudioComponentInstanceDispose(sc->output);
		pthread_mutex_destroy(&sc->mtx);
		free(sc);
		return (NULL);
	}

	return (sc);
}

static int
uaudio_set_stream(struct uaudio_softc *sc, bool active)
{
	OSStatus status;

	if (sc->streaming == active)
		return (USB_ERR_NORMAL_COMPLETION);
	if (sc->socket != NULL) {
		audio_socket_stream(sc->socket, active);
	} else if (active) {
		status = AudioOutputUnitStart(sc->output);
		if (status != noErr) {
			EPRINTLN("USB sound: Core Audio start failed (%d)", status);
			return (USB_ERR_STALLED);
		}
	} else {
		AudioOutputUnitStop(sc->output);
		pthread_mutex_lock(&sc->mtx);
		sc->read_pos = 0;
		sc->used = 0;
		sc->primed = false;
		pthread_mutex_unlock(&sc->mtx);
	}
	sc->streaming = active;
	return (USB_ERR_NORMAL_COMPLETION);
}

static int
uaudio_control_read(struct usb_data_xfer *xfer, uint16_t requested,
    const void *data, size_t length)
{
	const uint8_t *src = data;
	size_t remaining = MIN(requested, length);

	for (int n = 0, i = xfer->head; n < xfer->ndata;
	    n++, i = (i + 1) % USB_MAX_XFER_BLOCKS) {
		struct usb_data_xfer_block *block = &xfer->data[i];
		if (block->buf == NULL || block->blen <= 0)
			continue;
		size_t len = MIN(remaining, (size_t)block->blen);
		memcpy(block->buf, src, len);
		src += len;
		remaining -= len;
		block->bdone = len;
		block->blen -= len;
	}
	return (requested > length ? USB_ERR_SHORT_XFER :
	    USB_ERR_NORMAL_COMPLETION);
}

static int
uaudio_descriptor(struct usb_data_xfer *xfer, uint16_t value, uint16_t length)
{
	uint8_t type = value >> 8;
	uint8_t index = value & 0xff;
	uint8_t string[254]; /* largest even USB string descriptor length */

	switch (type) {
	case UDESC_DEVICE:
		if (index == 0)
			return (uaudio_control_read(xfer, length, &uaudio_device_desc,
			    sizeof(uaudio_device_desc)));
		break;
	case UDESC_CONFIG:
		if (index == 0)
			return (uaudio_control_read(xfer, length, &uaudio_config,
			    sizeof(uaudio_config)));
		break;
	case UDESC_STRING:
		if (index >= nitems(uaudio_strings))
			break;
		string[1] = UDESC_STRING;
		if (index == UAUDIO_STR_LANG) {
			string[0] = 4;
			USETW(&string[2], 0x0409);
		} else {
			const char *str = uaudio_strings[index];
			size_t chars = strlen(str);
			string[0] = 2 + 2 * chars;
			for (size_t i = 0; i < chars; i++)
				USETW(&string[2 + 2 * i], (uint8_t)str[i]);
		}
		return (uaudio_control_read(xfer, length, string, string[0]));
	}
	return (USB_ERR_STALLED);
}

static int
uaudio_request(void *arg, struct usb_data_xfer *xfer)
{
	struct uaudio_softc *sc = arg;
	const struct usb_device_request *req = xfer->ureq;
	const uint8_t status[2] = {0};
	uint16_t value, index, length;
	uint8_t reply;

	for (int n = 0, i = xfer->head; n < xfer->ndata;
	    n++, i = (i + 1) % USB_MAX_XFER_BLOCKS)
		xfer->data[i].processed = 1;

	if (req == NULL)
		return (USB_ERR_NORMAL_COMPLETION);

	value = UGETW(req->wValue);
	index = UGETW(req->wIndex);
	length = UGETW(req->wLength);

	switch (UREQ(req->bRequest, req->bmRequestType)) {
	case UREQ(UR_GET_DESCRIPTOR, UT_READ_DEVICE):
		return (uaudio_descriptor(xfer, value, length));
	case UREQ(UR_SET_ADDRESS, UT_WRITE_DEVICE):
		return (USB_ERR_NORMAL_COMPLETION);
	case UREQ(UR_GET_CONFIG, UT_READ_DEVICE):
		reply = sc->configured ? uaudio_config.config.bConfigurationValue : 0;
		return (uaudio_control_read(xfer, length, &reply, sizeof(reply)));
	case UREQ(UR_SET_CONFIG, UT_WRITE_DEVICE):
		if (index != 0 || length != 0 ||
		    value > uaudio_config.config.bConfigurationValue)
			break;
		uaudio_set_stream(sc, false);
		sc->configured = value != 0;
		return (USB_ERR_NORMAL_COMPLETION);
	case UREQ(UR_GET_INTERFACE, UT_READ_INTERFACE):
		if (!sc->configured || index > UAUDIO_STREAM)
			break;
		reply = index == UAUDIO_STREAM && sc->streaming;
		return (uaudio_control_read(xfer, length, &reply, sizeof(reply)));
	case UREQ(UR_SET_INTERFACE, UT_WRITE_INTERFACE):
		if (!sc->configured || length != 0)
			break;
		if (index == UAUDIO_CONTROL && value == 0)
			return (USB_ERR_NORMAL_COMPLETION);
		if (index == UAUDIO_STREAM && value <= 1)
			return (uaudio_set_stream(sc, value == 1));
		break;
	case UREQ(UR_GET_STATUS, UT_READ_INTERFACE):
		if (!sc->configured || index > UAUDIO_STREAM)
			break;
		return (uaudio_control_read(xfer, length, status, sizeof(status)));
	case UREQ(UR_GET_STATUS, UT_READ_ENDPOINT):
		if (index != 0 && index != UE_DIR_IN &&
		    !(sc->streaming && index == UAUDIO_PLAYBACK_EP))
			break;
		return (uaudio_control_read(xfer, length, status, sizeof(status)));
	case UREQ(UR_GET_STATUS, UT_READ_DEVICE):
		return (uaudio_control_read(xfer, length, status, sizeof(status)));
	}
	return (USB_ERR_STALLED);
}

static int
uaudio_data(void *arg, struct usb_data_xfer *xfer, int dir, int epctx)
{
	struct uaudio_softc *sc = arg;
	uint8_t packet[UAUDIO_PACKET_BYTES];
	size_t len = 0;
	int error = USB_ERR_NORMAL_COMPLETION;

	if (epctx != UAUDIO_PLAYBACK_EP || dir != USB_XFER_OUT || !sc->streaming)
		error = USB_ERR_NOT_CONFIGURED;

	for (int n = 0, i = xfer->head; n < xfer->ndata;
	    n++, i = (i + 1) % USB_MAX_XFER_BLOCKS) {
		struct usb_data_xfer_block *block = &xfer->data[i];
		if (USB_DATA_IS_PROCESSED(block))
			continue;
		block->processed = 1;
		if (block->blen == 0)
			continue;
		if (block->buf == NULL || (size_t)block->blen > sizeof(packet) - len) {
			error = USB_ERR_BAD_BUFSIZE;
			continue;
		}
		if (error == USB_ERR_NORMAL_COMPLETION) {
			memcpy(packet + len, block->buf, block->blen);
			len += block->blen;
			block->bdone = block->blen;
			block->blen = 0;
		}
	}
	if (error != USB_ERR_NORMAL_COMPLETION || len == 0)
		return (error);
	if (len % UAUDIO_FRAME_BYTES != 0)
		return (USB_ERR_BAD_BUFSIZE);

	if (sc->socket != NULL) {
		audio_socket_push(sc->socket, packet, len);
		return USB_ERR_NORMAL_COMPLETION;
	}
	pthread_mutex_lock(&sc->mtx);
	/* Isochronous transfers finish on time even if host playback falls behind. */
	if (len <= sizeof(sc->pcm) - sc->used) {
		size_t write_pos = (sc->read_pos + sc->used) % sizeof(sc->pcm);
		size_t first = MIN(len, sizeof(sc->pcm) - write_pos);
		memcpy(sc->pcm + write_pos, packet, first);
		memcpy(sc->pcm, packet + first, len - first);
		sc->used += len;
	}
	pthread_mutex_unlock(&sc->mtx);
	return (USB_ERR_NORMAL_COMPLETION);
}

static int
uaudio_stop(void *arg)
{
	struct uaudio_softc *sc = arg;

	uaudio_set_stream(sc, false);
	sc->configured = false;
	return (0);
}

static int
uaudio_remove(void *arg)
{
	struct uaudio_softc *sc = arg;

	uaudio_stop(sc);
	if (sc->socket != NULL) {
		audio_socket_close(sc->socket);
	} else {
		AudioComponentInstanceDispose(sc->output);
		pthread_mutex_destroy(&sc->mtx);
	}
	free(sc);
	return (0);
}

static struct usb_devemu ue_audio = {
	.ue_emu = "sound",
	.ue_usbver = 2,
	.ue_usbspeed = USB_SPEED_FULL,
	.ue_init = uaudio_init,
	.ue_request = uaudio_request,
	.ue_data = uaudio_data,
	.ue_reset = uaudio_stop,
	.ue_remove = uaudio_remove,
	.ue_stop = uaudio_stop,
};
USB_EMUL_SET(ue_audio);
