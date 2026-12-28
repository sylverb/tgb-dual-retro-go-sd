/*
 * Deterministic regression capture. Replaces host_platform.c in the regression
 * binary: no window, audio or pacing, and a pinned clock.
 *
 * Environment:
 *   HOST_REGRESS_OUT         output manifest path (required)
 *   HOST_REGRESS_FRAMES      number of frames to capture (default 300)
 *   HOST_REGRESS_CASE        case name stored in the manifest header
 *   HOST_REGRESS_SYSTEM      gb|gbc|sgb stored in the manifest header
 *   HOST_REGRESS_ROM_SHA     ROM SHA-256 stored in the manifest header
 *   HOST_REGRESS_CONFIG      free-form config line stored in the header
 *   HOST_REGRESS_RAW_DIR     optional directory for raw frame dumps
 *   HOST_REGRESS_RAW_FRAMES  "all" or comma-separated frame indices to dump
 *
 * Manifest format (v4): after the header, one line per frame holding the
 * frame index followed by " key=value" for each channel whose value changed
 * since the previous frame.  The first frame lists every channel; an omitted
 * channel is unchanged.
 */
#include "host_regress.h"
#include "host_platform.h"
#include "porting/crc32.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define REGRESS_FORMAT "tgbdual-regression v4"
#define REGRESS_PPU_BYTES (160u * 144u * 2u)
#define REGRESS_VALUE_MAX 9 /* 8 hex digits (CRC-32) + NUL */
#define REGRESS_MAX_CHANNELS 40
#define REGRESS_MAX_REGIONS 24

/* --- Savestate layout decoding ------------------------------------------- */

/*
 * Host-side view of gb::serialize(GB_SAVESTATE_V1).  Keeping this schema in
 * the regression file avoids touching the core/porting code; build_layout()
 * only accepts a blob if the parsed regions consume it exactly, otherwise the
 * manifest falls back to just the whole-state digest.
 */

typedef struct {
    const char *name; /* NULL: skipped, not part of the manifest */
    size_t len;
} regress_region_t;

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd_le32(const uint8_t *p)
{
    return rd_le16(p) | ((uint32_t)rd_le16(p + 2) << 16);
}

static size_t mbc_extra_len(uint32_t cart_type)
{
    switch (cart_type) {
    case 1: case 2: case 3: case 0x100:
        return 2; /* mbc1_16_8 + mbc1_dat */
    case 0x0F: case 0x10: case 0x11: case 0x12: case 0x13:
        return 7; /* mbc3_latch/sec/min/hour/dayl/dayh/timer */
    case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E:
        return 4; /* mbc5_dat */
    case 0x22:
        return 13; /* MBC7 state fields */
    case 0xFF:
        return 2; /* huc1_16_8 + huc1_dat */
    default:
        return 0;
    }
}

/* Fill the regions, in blob order.  Returns their count, or 0 if unknown. */
static int build_layout(regress_region_t out[REGRESS_MAX_REGIONS],
                        const uint8_t *s, size_t n)
{
    static const size_t sram_pages[6] = {1, 1, 1, 4, 16, 8};
    uint32_t console_mode, cart_type, gb_type;
    uint8_t ram_size;
    size_t used = 0;
    int i, count;

    if (n < 38 + 48)
        return 0;
    console_mode = rd_le32(s + 34);
    ram_size = s[38 + 25];
    cart_type = rd_le32(s + 38 + 20);
    gb_type = rd_le32(s + 38 + 44);
    if (ram_size >= 6 || gb_type < 1 || gb_type > 4 ||
        console_mode < 1 || console_mode > 3)
        return 0;

    const regress_region_t fixed[] = {
        {"s.regs", 38},
        {"s.rom", 48},
        {"s.sram", 0x2000u * sram_pages[ram_size]},
        {"cpu.banks", 8},
        {"cpu.regs", 14},
        {"cpu.wram", gb_type >= 3 ? 0x8000u : 0x2000u},
        {"cpu.vram", gb_type >= 3 ? 0x4000u : 0x2000u},
        {"cpu.hram", 0x80},
        {"cpu.oam", 0xA0},
        {"cpu.aux", 0x18 + 16},
        /* rp_que + que_cur: emulator bookkeeping for infrared between two
         * linked instances, not hardware state. */
        {NULL, 256 * sizeof(unsigned long) + 4},
        {"cpu.clocks", 20},
        {"cpu.flags", 4},
        {"cpu.dma", 17},
        {"cpu.misc", 5},
        {"s.mbc", 13 + mbc_extra_len(cart_type)},
        {"s.lcd", 973},
        {"s.apu", 734},
    };
    count = (int)(sizeof(fixed) / sizeof(fixed[0]));
    for (i = 0; i < count; i++) {
        out[i] = fixed[i];
        used += fixed[i].len;
    }
    if (used > n || (used < n && console_mode != 3))
        return 0;
    if (used < n)
        out[count++] = (regress_region_t){"s.sgb", n - used};
    return count;
}

/* --- Capture state -------------------------------------------------------- */

#define DIE(...) \
    do { \
        fprintf(stderr, "host_regress: " __VA_ARGS__); \
        fputc('\n', stderr); \
        exit(2); \
    } while (0)

static FILE *manifest;
static uint32_t target_frames;
static uint32_t captured_frames;
static int warned_layout;
static uint8_t *state_buf;
static int16_t *audio_buf;
static size_t audio_bytes;

static const char *env_or(const char *key, const char *def)
{
    const char *v = getenv(key);
    return (v && v[0]) ? v : def;
}

static void *xrealloc(void *p, size_t len)
{
    p = realloc(p, len);
    if (!p)
        DIE("allocation failed");
    return p;
}

void host_regress_capture_audio(const int16_t *stereo, size_t samples)
{
    if (!stereo || samples == 0)
        return;
    audio_bytes = samples * sizeof(int16_t);
    audio_buf = (int16_t *)xrealloc(audio_buf, audio_bytes);
    memcpy(audio_buf, stereo, audio_bytes);
}

static int raw_frame_wanted(uint32_t frame_index)
{
    const char *p = env_or("HOST_REGRESS_RAW_FRAMES", NULL);

    if (p && strcmp(p, "all") == 0)
        return 1;
    while (p) {
        char *end;
        if (strtoul(p, &end, 10) == frame_index && end != p)
            return 1;
        p = strchr(end, ',');
        if (p)
            p++;
    }
    return 0;
}

static void dump_raw(const char *dir, uint32_t frame_index, const char *ext,
                     const void *data, size_t len)
{
    char path[1024];
    FILE *f;

    if (!data || !len)
        return;
    mkdir(dir, 0755);
    snprintf(path, sizeof(path), "%s/frame-%04u.%s", dir, frame_index, ext);
    f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "host_regress: cannot write %s\n", path);
        return;
    }
    fwrite(data, 1, len, f);
    fclose(f);
}

static void open_manifest(void)
{
    const char *out = env_or("HOST_REGRESS_OUT", NULL);

    if (!out)
        DIE("HOST_REGRESS_OUT is not set");

    target_frames = (uint32_t)strtoul(env_or("HOST_REGRESS_FRAMES", "300"), NULL, 10);
    if (target_frames == 0)
        target_frames = 300;

    manifest = fopen(out, "wb");
    if (!manifest)
        DIE("cannot write %s", out);

    fprintf(manifest, "# %s\n", REGRESS_FORMAT);
    fprintf(manifest, "case: %s\n", env_or("HOST_REGRESS_CASE", "host"));
    fprintf(manifest, "system: %s\n", env_or("HOST_REGRESS_SYSTEM", "auto"));
    fprintf(manifest, "rom_sha256: %s\n", env_or("HOST_REGRESS_ROM_SHA", "unknown"));
    fprintf(manifest, "frames: %u\n", target_frames);
    fprintf(manifest, "config: %s\n", env_or("HOST_REGRESS_CONFIG", "default"));
}

typedef struct {
    const char *key;
    char value[REGRESS_VALUE_MAX];
} regress_channel_t;

static regress_channel_t channels[REGRESS_MAX_CHANNELS];
static int nchannels;       /* channels registered by the first frame */
static int emitted;         /* channels visited so far in this frame */

/*
 * Write " key=value" if the value differs from the previous frame.  Channels
 * must be emitted in the same order every frame: an omitted channel means
 * "unchanged", so a varying set could not be represented.
 */
static void emit(const char *key, const char *fmt, ...)
{
    char value[REGRESS_VALUE_MAX];
    regress_channel_t *c;
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(value, sizeof(value), fmt, ap);
    va_end(ap);

    if (captured_frames == 0 && nchannels < REGRESS_MAX_CHANNELS)
        channels[nchannels++].key = key;
    if (emitted >= nchannels || strcmp(channels[emitted].key, key) != 0)
        DIE("unexpected channel %s", key);
    c = &channels[emitted++];
    if (strcmp(c->value, value) == 0)
        return;
    strcpy(c->value, value);
    fprintf(manifest, " %s=%s", key, value);
}

static void emit_hash(const char *key, const void *data, size_t len)
{
    emit(key, "%08x", crc32_le(0, (const uint8_t *)data, (unsigned int)len));
}

/* Hash each region, except the CPU registers and flags: those are printed. */
static void emit_state(const regress_region_t *regions, int nregions)
{
    static const char *const reg_names[6] = {
        "cpu.af", "cpu.bc", "cpu.de", "cpu.hl", "cpu.sp", "cpu.pc"
    };
    static const char *const flag_names[4] = {
        "cpu.halt", "cpu.speed", "cpu.speed_change", "cpu.dma_executing"
    };
    const uint8_t *p = state_buf, *regs = NULL, *flags = NULL;
    int i;

    for (i = 0; i < nregions; p += regions[i++].len) {
        const char *name = regions[i].name;
        if (!name)
            continue;
        if (strcmp(name, "cpu.regs") == 0)
            regs = p;
        else if (strcmp(name, "cpu.flags") == 0)
            flags = p;
        else
            emit_hash(name, p, regions[i].len);
    }
    for (i = 0; i < 6; i++)
        emit(reg_names[i], "%04x", rd_le16(regs + i * 2));
    emit("cpu.ime", "%02x", regs[12]);
    for (i = 0; i < 4; i++)
        emit(flag_names[i], "%u", flags[i] ? 1u : 0u);
}

static void capture_frame(const uint16_t *lcd_fb, size_t lcd_bytes)
{
    const uint32_t frame_index = captured_frames;
    const char *raw_dir = env_or("HOST_REGRESS_RAW_DIR", NULL);
    const uint16_t *ppu;
    size_t ppu_bytes, state_len;
    regress_region_t regions[REGRESS_MAX_REGIONS];
    int nregions = 0;

    if (!manifest)
        open_manifest();
    if (!lcd_fb)
        lcd_bytes = 0;
    ppu = host_core_ppu_frame();
    ppu_bytes = ppu ? REGRESS_PPU_BYTES : 0;

    state_len = host_core_state_size();
    if (state_len > 0) {
        state_buf = (uint8_t *)xrealloc(state_buf, state_len);
        if (host_core_save_state(state_buf, state_len) < 0)
            DIE("state capture failed");
        nregions = build_layout(regions, state_buf, state_len);
        if (!nregions && !warned_layout) {
            fprintf(stderr,
                    "host_regress: could not decode savestate layout "
                    "(size %zu); manifest will only have whole-state digest\n",
                    state_len);
            warned_layout = 1;
        }
    }

    fprintf(manifest, "%u", frame_index);
    emitted = 0;
    emit_hash("ppu", ppu, ppu_bytes);
    emit_hash("lcd", lcd_fb, lcd_bytes);
    emit_hash("pcm", audio_buf, audio_bytes);
    if (nregions)
        emit_state(regions, nregions);
    else
        emit_hash("state", state_buf, state_len);
    if (emitted != nchannels)
        DIE("channel set changed at frame %u", frame_index);
    fprintf(manifest, "\n");
    fflush(manifest);

    if (raw_dir && raw_frame_wanted(frame_index)) {
        dump_raw(raw_dir, frame_index, "state", state_buf, state_len);
        dump_raw(raw_dir, frame_index, "ppu", ppu, ppu_bytes);
        dump_raw(raw_dir, frame_index, "lcd", lcd_fb, lcd_bytes);
        dump_raw(raw_dir, frame_index, "pcm", audio_buf, audio_bytes);
    }

    if (++captured_frames >= target_frames) {
        fclose(manifest);
        exit(0);
    }
}

/* --- host_platform.h, headless -------------------------------------------- */

/* Overrides libc so the cartridge RTC always starts at the same time. */
time_t time(time_t *t)
{
    const time_t now = 946684800; /* 2000-01-01T00:00:00Z */
    if (t)
        *t = now;
    return now;
}

int host_platform_init(const char *title, int scale)
{
    (void)title; (void)scale;
    return 0;
}

/* lcd_swap() presents exactly once per emulated frame. */
void host_platform_present_rgb565(const uint16_t *fb, int width, int height)
{
    capture_frame(fb, (size_t)width * (size_t)height * sizeof(*fb));
}

int host_platform_audio_start(int rate, int half_len)
{
    (void)rate; (void)half_len;
    return 0;
}

void host_platform_shutdown(void) {}
int host_platform_poll(host_pad_t *pad) { (void)pad; return 1; }
void host_platform_delay_ms(uint32_t ms) { (void)ms; }
uint32_t host_platform_ticks_ms(void) { return 0; }
void host_platform_audio_queue(const int16_t *mono, int samples) { (void)mono; (void)samples; }
void host_platform_audio_stop(void) {}
int host_platform_audio_queued_samples(void) { return 0; }
