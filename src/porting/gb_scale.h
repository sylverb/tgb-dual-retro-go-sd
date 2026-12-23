#ifndef GB_SCALE_H
#define GB_SCALE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int gb_scale_init(void);

void gb_scale_fit(const uint16_t *src, uint16_t *dst_320_row0, int out_h);

void gb_scale_fit_sharp(const uint16_t *src, uint16_t *dst_320_row0, int out_h);

void gb_scale_full(const uint16_t *src, uint16_t *dst_320_row0, int out_h);

#ifdef __cplusplus
}
#endif

#endif
