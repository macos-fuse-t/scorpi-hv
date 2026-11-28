#pragma once

/* Retain the host GPU context while Windows saves/restores guest RAM for S4.
 * These registers are outside the queues: firmware may reset the transport
 * between the matching SAVE and RESTORE. A fresh driver must DISCARD first.
 * Availability requires both frontend and backend support (feature bit 14).
 */
#define SCORPI_GPU_POWER_FEATURE_BIT 14u
#define SCORPI_GPU_POWER_CONFIG_OFFSET 32u
#define SCORPI_GPU_POWER_CONFIG_SIZE 16u
#define SCORPI_GPU_POWER_MAGIC 0x53504731u /* SPG1 */
#define SCORPI_GPU_POWER_MAGIC_OFFSET 32u
#define SCORPI_GPU_POWER_COMMAND_OFFSET 36u
#define SCORPI_GPU_POWER_COOKIE_OFFSET 40u
#define SCORPI_GPU_POWER_STATUS_OFFSET 44u

#define SCORPI_GPU_POWER_SAVE 1u
#define SCORPI_GPU_POWER_RESTORE 2u
#define SCORPI_GPU_POWER_DISCARD 3u

#define SCORPI_GPU_POWER_ACTIVE 0u
#define SCORPI_GPU_POWER_SAVING 1u
#define SCORPI_GPU_POWER_SAVED 2u
#define SCORPI_GPU_POWER_RESTORING 3u
#define SCORPI_GPU_POWER_FAILED 4u
