/*
 * Deterministic frame capture, linked only into the regression binary
 * (make host HOST_REGRESS=1).
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Latest raw stereo PCM rendered by the APU (interleaved L/R int16). */
void host_regress_capture_audio(const int16_t *stereo, size_t samples);

/* Core accessors implemented in host_regress_core.cpp. */
const uint16_t *host_core_ppu_frame(void);
size_t host_core_state_size(void);
int host_core_save_state(void *buf, size_t cap);

#ifdef __cplusplus
}
#endif
