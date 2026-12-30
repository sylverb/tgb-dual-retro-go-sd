/* Core side of the regression binary: wraps the sources it needs to observe,
 * so they carry no test hooks. Replaces both in the regression link. */
#include <cstdlib>
/* As on device (heap_alloc_mem): C++ allocations are zero-initialized. */
#define malloc(n) calloc(1, n)
#include "../sdk/src/gw_core_cxx_support.cpp"
#undef malloc

#define gb_pcm_submit core_pcm_submit
#define odroid_overlay_cache_file_in_flash_cancellable regress_load_rom
#include "../src/porting/main_gb_tgbdual.cpp"
#undef gb_pcm_submit
#undef odroid_overlay_cache_file_in_flash_cancellable
#include "host_regress.h"

void gb_pcm_submit(int16_t *stream, int samples)
{
    host_regress_capture_audio(stream, (size_t)samples * 2);
    core_pcm_submit(stream, samples);
}

/* ROMs too big for the emulated RAM pool are cached in flash on device. */
extern "C" uint8_t *regress_load_rom(const char *path, uint32_t *size, bool)
{
    uint8_t *rom = (uint8_t *)std::malloc(*size);
    if (rom && odroid_overlay_cache_file_in_ram(path, rom) != *size) {
        std::free(rom);
        rom = NULL;
    }
    return rom;
}

extern "C" const uint16_t *host_core_ppu_frame(void) { return tgb_buffer; }

extern "C" size_t host_core_state_size(void)
{
    return g_gb ? g_gb->get_state_size(GB_SAVESTATE_V1) : 0;
}

extern "C" int host_core_save_state(void *buf, size_t cap)
{
    size_t n = host_core_state_size();
    if (!n || !buf || n > cap)
        return -1;
    g_gb->save_state_mem(buf);
    return (int)n;
}
