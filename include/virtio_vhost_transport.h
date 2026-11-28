#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <scorpi/protocol/virtio_vhost.h>
#include <scorpi/protocol/vhost_user.h>

typedef void (*virtio_vhost_interrupt_cb)(void *opaque,
    uint32_t queue_index);
typedef void (*virtio_vhost_device_features_cb)(void *opaque,
    uint64_t device_features);
typedef void (*virtio_vhost_event_cb)(void *opaque,
    const struct scorpi_vhost_msg *msg);

bool virtio_vhost_transport_registered(const char *backend_id);
int virtio_vhost_transport_set_backend_socket(const char *backend_id,
    const char *socket_path);
int virtio_vhost_transport_connect_configured_backends(void);
int virtio_vhost_transport_wait_configured_backends_registered(void);
int virtio_vhost_transport_connect_backend(const char *backend_id,
    const char *socket_path);
int virtio_vhost_transport_set_transport(const char *backend_id,
    const struct scorpi_virtio_vhost_transport_desc *transport);
int virtio_vhost_transport_bind_device(const char *backend_id,
    const struct scorpi_virtio_vhost_transport_desc *transport,
    virtio_vhost_interrupt_cb interrupt_cb,
    virtio_vhost_device_features_cb device_features_cb,
    virtio_vhost_event_cb event_cb, void *opaque);
void virtio_vhost_transport_clear_transport(const char *backend_id);
/* Wait for backend reset completion, without holding the device mutex. */
int virtio_vhost_transport_reset_device(const char *backend_id,
    uint32_t reset_generation);
int virtio_vhost_transport_notify_queue_kick(const char *backend_id,
    uint32_t queue_index);
/* Nonblocking with respect to renderer execution. Called on the host event
 * thread without the device mutex; ACK arrives as QUEUE_RESET_DONE. */
int virtio_vhost_transport_request_queue_reset(const char *backend_id,
    const struct scorpi_vhost_queue_reset *reset);
int virtio_vhost_transport_request_gpu_power(const char *backend_id,
    const struct scorpi_vhost_gpu_power *power);
int virtio_vhost_transport_notify_display_hint(const char *backend_id,
    uint32_t width, uint32_t height, bool hdpi);
