/* SPDX-License-Identifier: BSD-2-Clause */
#pragma once

#include <arpa/inet.h>
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

/*
 * audio.sock v1 (SCA1). Each message starts with six network-order words.
 * Only PCM messages have a body. Playback PCM is interleaved signed S16LE.
 *
 * Viewer -> HV: HELLO offers direction bits, SET_STATE requests a subset of
 * the negotiated directions with a new, strictly increasing nonzero tag.
 * HV -> Viewer: WELCOME selects supported directions. PLAYBACK_STATE echoes
 * the applied tag and reports guest-open in flags and the playback stream ID
 * in stream (zero when inactive). It precedes PCM on each new stream.
 * PLAYBACK_PCM uses tag for the first frame index modulo 2^32 and length for
 * the byte count. ERROR uses flags for the reason. Unused fields are zero.
 *
 * Capture is reserved for a future implementation. It requires both peers to
 * negotiate CAPTURE. Its state has its own stream ID and frame sequence:
 * HV -> Viewer CAPTURE_STATE, Viewer -> HV CAPTURE_PCM. A playback-only peer
 * must never receive either capture message.
 */
enum scorpi_audio_message {
	SCORPI_AUDIO_HELLO          = 1,
	SCORPI_AUDIO_WELCOME        = 2,
	SCORPI_AUDIO_SET_STATE      = 3,
	SCORPI_AUDIO_PLAYBACK_STATE = 4,
	SCORPI_AUDIO_PLAYBACK_PCM   = 5,
	SCORPI_AUDIO_ERROR          = 6,
	SCORPI_AUDIO_CAPTURE_STATE  = 7,
	SCORPI_AUDIO_CAPTURE_PCM    = 8,
};

enum scorpi_audio_direction {
	SCORPI_AUDIO_PLAYBACK = 1u << 0,
	SCORPI_AUDIO_CAPTURE  = 1u << 1,
};

enum {
	SCORPI_AUDIO_BUSY = 1,
	SCORPI_AUDIO_MAGIC = 0x53434131,
	SCORPI_AUDIO_RATE = 48000,
	SCORPI_AUDIO_PLAYBACK_CHANNELS = 2,
	SCORPI_AUDIO_PLAYBACK_FRAME_BYTES = 2 * SCORPI_AUDIO_PLAYBACK_CHANNELS,
	SCORPI_AUDIO_MAX_PCM = (SCORPI_AUDIO_RATE / 100) * SCORPI_AUDIO_PLAYBACK_FRAME_BYTES,
};

struct scorpi_audio_header {
	uint32_t magic, type, tag, stream, flags, length;
};
static_assert(sizeof(struct scorpi_audio_header) == 24, "SCA1 header size");

static inline struct scorpi_audio_header
scorpi_audio_encode(uint32_t type, uint32_t tag, uint32_t stream, uint32_t flags,
    uint32_t length)
{
	struct scorpi_audio_header h = {htonl(SCORPI_AUDIO_MAGIC), htonl(type),
	    htonl(tag), htonl(stream), htonl(flags), htonl(length)};
	return h;
}

/* Convert a complete wire header to host byte order before interpreting it. */
static inline bool
scorpi_audio_decode(struct scorpi_audio_header *h)
{
	h->magic = ntohl(h->magic);
	if (h->magic != SCORPI_AUDIO_MAGIC)
		return false;
	h->type = ntohl(h->type);
	h->tag = ntohl(h->tag);
	h->stream = ntohl(h->stream);
	h->flags = ntohl(h->flags);
	h->length = ntohl(h->length);
	return true;
}
