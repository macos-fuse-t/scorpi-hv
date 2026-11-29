/* SPDX-License-Identifier: BSD-2-Clause */
#include "audio_socket.h"
#include <scorpi/protocol/audio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct audio_socket {
	int listener, wake[2];
	char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
	pthread_t worker;
	pthread_mutex_t mutex;
	bool guest_open, subscribed;
	uint32_t generation, next_frame;
	uint8_t ring[8 * SCORPI_AUDIO_MAX_PCM];
	size_t read_at, used;
};

static void
advance_stream(struct audio_socket *s)
{
	if (++s->generation == 0)
		s->generation++;
	s->used = s->read_at = s->next_frame = 0;
}

void
audio_socket_stream(struct audio_socket *s, bool active)
{
	pthread_mutex_lock(&s->mutex);
	if (active != s->guest_open) {
		s->guest_open = active;
		advance_stream(s);
		/* Wake an idle worker; a pending byte covers additional changes. */
		char wake = 1;
		ssize_t n;
		do {
			n = write(s->wake[1], &wake, 1);
		} while (n < 0 && errno == EINTR);
	}
	pthread_mutex_unlock(&s->mutex);
}

void
audio_socket_push(struct audio_socket *s, const void *pcm, size_t len)
{
	pthread_mutex_lock(&s->mutex);
	if (s->guest_open && s->subscribed && len <= sizeof(s->ring)) {
		size_t end = (s->read_at + s->used) % sizeof(s->ring);
		size_t first = sizeof(s->ring) - end;
		if (first > len)
			first = len;
		memcpy(s->ring + end, pcm, first);
		memcpy(s->ring, (const uint8_t *)pcm + first, len - first);
		s->next_frame += len / SCORPI_AUDIO_PLAYBACK_FRAME_BYTES;
		s->used += len;
		if (s->used > sizeof(s->ring)) {
			s->read_at = (s->read_at + s->used) % sizeof(s->ring);
			s->used = sizeof(s->ring);
		}
	}
	pthread_mutex_unlock(&s->mutex);
}

static bool
write_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = buf;
	while (len > 0) {
		ssize_t n = send(fd, p, len, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return false;
		p += n;
		len -= n;
	}
	return true;
}

struct session {
	int fd;
	struct scorpi_audio_header in;
	size_t received;
	bool hello, state_due;
	uint32_t seq, generation;
	time_t handshake_deadline;
};

static bool
read_control(struct audio_socket *s, struct session *c)
{
	ssize_t n = recv(c->fd, (char *)&c->in + c->received,
	    sizeof(c->in) - c->received, 0);
	if (n <= 0)
		return n < 0 && errno == EINTR;
	c->received += n;
	if (c->received < sizeof(c->in))
		return true;
	c->received = 0;
	if (!scorpi_audio_decode(&c->in) || c->in.length || c->in.stream)
		return false;
	uint32_t tag = c->in.tag, flags = c->in.flags;
	if (!c->hello) {
		if (c->in.type != SCORPI_AUDIO_HELLO || !(flags & SCORPI_AUDIO_PLAYBACK))
			return false;
		c->hello = true;
		struct scorpi_audio_header reply = scorpi_audio_encode(SCORPI_AUDIO_WELCOME, 0, 0,
		    SCORPI_AUDIO_PLAYBACK, 0);
		return write_all(c->fd, &reply, sizeof(reply));
	}
	if (c->in.type != SCORPI_AUDIO_SET_STATE || tag <= c->seq ||
	    (flags & ~SCORPI_AUDIO_PLAYBACK))
		return false;
	c->seq = tag;
	c->state_due = true;
	pthread_mutex_lock(&s->mutex);
	if (s->subscribed != (flags != 0)) {
		s->subscribed = flags != 0;
		advance_stream(s);
	}
	pthread_mutex_unlock(&s->mutex);
	return true;
}

static bool
deliver(struct audio_socket *s, struct session *c)
{
	struct {
		struct scorpi_audio_header header;
		uint8_t pcm[SCORPI_AUDIO_MAX_PCM];
	} packet;
	size_t bytes = 0;
	pthread_mutex_lock(&s->mutex);
	bool active = s->guest_open && s->subscribed;
	if (c->state_due || c->generation != s->generation) {
		c->generation = s->generation;
		c->state_due = false;
		packet.header = scorpi_audio_encode(SCORPI_AUDIO_PLAYBACK_STATE, c->seq,
		    active ? s->generation : 0, s->guest_open ? SCORPI_AUDIO_PLAYBACK : 0, 0);
	} else if (active && s->used) {
		bytes = s->used < sizeof(packet.pcm) ? s->used : sizeof(packet.pcm);
		uint32_t first_frame = s->next_frame - s->used / SCORPI_AUDIO_PLAYBACK_FRAME_BYTES;
		packet.header = scorpi_audio_encode(SCORPI_AUDIO_PLAYBACK_PCM,
		    first_frame, c->generation, 0, bytes);
		size_t first = sizeof(s->ring) - s->read_at;
		if (first > bytes)
			first = bytes;
		memcpy(packet.pcm, s->ring + s->read_at, first);
		memcpy(packet.pcm + first, s->ring, bytes - first);
		s->read_at = (s->read_at + bytes) % sizeof(s->ring);
		s->used -= bytes;
	} else {
		pthread_mutex_unlock(&s->mutex);
		return true;
	}
	pthread_mutex_unlock(&s->mutex);
	return write_all(c->fd, &packet, sizeof(packet.header) + bytes);
}

static void *
socket_worker(void *arg)
{
	struct audio_socket *s = arg;
	struct session c = {.fd = -1};
	for (;;) {
		struct pollfd fds[] = {{s->wake[0], POLLIN, 0}, {s->listener, POLLIN, 0},
		    {c.fd, POLLIN, 0}};
		int timeout = -1;
		if (c.fd >= 0) {
			pthread_mutex_lock(&s->mutex);
			if (!c.seq)
				timeout = 500;
			else if (s->guest_open && s->subscribed)
				timeout = 8;
			pthread_mutex_unlock(&s->mutex);
		}
		int n = poll(fds, 3, timeout);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 || (fds[0].revents & (POLLHUP | POLLERR)))
			break;
		if (fds[0].revents & POLLIN) {
			char signals[64];
			if (read(s->wake[0], signals, sizeof(signals)) == 0)
				break;
		}
		if (fds[1].revents & POLLIN) {
			int fd = accept(s->listener, NULL, NULL);
			if (fd >= 0) {
				int yes = 1, buffer = 8192;
				struct timeval timeout = {.tv_usec = 100000};
				fcntl(fd, F_SETFD, FD_CLOEXEC);
				setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
				setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
				setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer));
				if (c.fd >= 0) {
					struct scorpi_audio_header busy = scorpi_audio_encode(SCORPI_AUDIO_ERROR, 0, 0, SCORPI_AUDIO_BUSY, 0);
					write_all(fd, &busy, sizeof(busy));
					close(fd);
				} else {
					c = (struct session){.fd = fd, .handshake_deadline = time(NULL) + 3};
				}
			}
		}
		if (c.fd < 0)
			continue;
		if ((fds[2].revents & (POLLHUP | POLLERR | POLLNVAL)) ||
		    ((fds[2].revents & POLLIN) && !read_control(s, &c)) ||
		    (!c.seq && time(NULL) > c.handshake_deadline) ||
		    (c.seq && !deliver(s, &c))) {
			close(c.fd);
			c.fd = -1;
			pthread_mutex_lock(&s->mutex);
			s->subscribed = false;
			advance_stream(s);
			pthread_mutex_unlock(&s->mutex);
		}
	}
	if (c.fd >= 0)
		close(c.fd);
	return NULL;
}

struct audio_socket *
audio_socket_open(const char *path)
{
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	if (!path[0] || strlcpy(addr.sun_path, path, sizeof(addr.sun_path)) >= sizeof(addr.sun_path)) {
		errno = ENAMETOOLONG;
		return NULL;
	}
	struct audio_socket *s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	if (pthread_mutex_init(&s->mutex, NULL))
		goto fail;
	if (pipe(s->wake) < 0)
		goto mutex;
	if (fcntl(s->wake[1], F_SETFL, O_NONBLOCK) < 0)
		goto pipes;
	fcntl(s->wake[0], F_SETFD, FD_CLOEXEC);
	fcntl(s->wake[1], F_SETFD, FD_CLOEXEC);
	s->listener = socket(AF_UNIX, SOCK_STREAM, 0);
	if (s->listener < 0)
		goto pipes;
	fcntl(s->listener, F_SETFD, FD_CLOEXEC);
	if (bind(s->listener, (struct sockaddr *)&addr, sizeof(addr)) < 0)
		goto listener;
	strlcpy(s->path, path, sizeof(s->path));
	if (chmod(path, 0600) < 0 || listen(s->listener, 4) < 0 ||
	    pthread_create(&s->worker, NULL, socket_worker, s) != 0) {
		unlink(path);
		goto listener;
	}
	return s;
listener:
	close(s->listener);
pipes:
	close(s->wake[0]);
	close(s->wake[1]);
mutex:
	pthread_mutex_destroy(&s->mutex);
fail:
	free(s);
	return NULL;
}

void
audio_socket_close(struct audio_socket *s)
{
	close(s->wake[1]);
	pthread_join(s->worker, NULL);
	close(s->wake[0]);
	close(s->listener);
	unlink(s->path);
	pthread_mutex_destroy(&s->mutex);
	free(s);
}
