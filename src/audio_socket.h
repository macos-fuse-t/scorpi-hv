/* SPDX-License-Identifier: BSD-2-Clause */
#pragma once
#include <stdbool.h>
#include <stddef.h>

struct audio_socket;
struct audio_socket *audio_socket_open(const char *path);
void audio_socket_stream(struct audio_socket *, bool active);
void audio_socket_push(struct audio_socket *, const void *, size_t);
void audio_socket_close(struct audio_socket *);
