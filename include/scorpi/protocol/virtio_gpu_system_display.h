#pragma once
#include <stdint.h>

/* Direct CPU scanout, independent of renderer queues and guest interrupts.
 * Mappings and capability discovery are prepared before the bugcheck DDI.
 * ENABLE owns the display until a cold virtio reset; stale renderer frames
 * cannot retake it. Pixels are X8R8G8B8 in the existing legacy framebuffer.
 */
#define SCORPI_SYSTEM_DISPLAY_CONTROL_BAR 0u
#define SCORPI_SYSTEM_DISPLAY_FRAMEBUFFER_BAR 1u
#define SCORPI_SYSTEM_DISPLAY_WIDTH_OFFSET 4u
#define SCORPI_SYSTEM_DISPLAY_HEIGHT_OFFSET 6u
#define SCORPI_SYSTEM_DISPLAY_MAGIC_OFFSET 12u
#define SCORPI_SYSTEM_DISPLAY_COMMAND_OFFSET 16u
#define SCORPI_SYSTEM_DISPLAY_CONTROL_SIZE 20u
#define SCORPI_SYSTEM_DISPLAY_MAGIC 0x53435344u /* SCSD */
#define SCORPI_SYSTEM_DISPLAY_ENABLE 1u

static inline int scorpi_system_display_layout(uint32_t width,uint32_t height,
    uint64_t capacity,uint32_t *stride)
{
    if(!width || !height || width>16384u || height>16384u)return 0;
    const uint64_t pitch=((uint64_t)width*4u+31u)&~(uint64_t)31u;
    if(pitch*height>capacity)return 0;
    if(stride)*stride=(uint32_t)pitch;
    return 1;
}
