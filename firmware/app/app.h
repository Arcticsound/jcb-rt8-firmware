/* JCB RT8 MIDI Recorder app contract with fm1-base.
 * MIT licensed; fm1-base itself is MPL-2.0.
 *
 * An 8-track MIDI loop recorder in the spirit of the Alesis MMT-8:
 * almost no DSP (a metronome click and a sample drum kit for
 * channel-10 tracks), so it stays light and stable. USB MIDI
 * and Bluetooth MIDI (peripheral + central, setup BLUETOOTH /
 * BLE OTHER) so two FM-1s sync with no cable at all.
 * API use follows fm1-base's template/app.h and include/plat.h. */
#pragma once
#include <stdint.h>
#include "plat.h"

#define APP_NAME "JCB RT8"
#define APP_VERSION "0.7.1"  /* read back by the loader page hello;
                                bump on every kit John installs */
#define APP_SPLASH_RGB RGB(64, 140, 255)  /* blue chrome, like the logo */
#define APP_BLOCK 128u          /* 2.9 ms at 44.1 kHz: click/drum
                                   triggers land tight; render is tiny */
#define APP_TOUCH               /* velocity from the panel keys */
#define APP_TICK_FAST           /* 10 kHz: sequencer clock + MIDI in
                                   polling + plat_midi_rt clock out */

/* Store objects: our settings, the panel calibration and
 * Bluetooth's address/pairing (the platform's). Offsets as
 * in fm1-base's template. Pattern slots are plat_file_t A/B pairs
 * in the data area (see app.c), not store objects. */
enum { OBJ_SETTINGS, OBJ_PANEL, OBJ_BLE, OBJ_NOBJ };
#define APP_STORE_MAP {0xFC000u, 0xDC000u, 0xDE000u}
#define APP_BLE_AT_BOOT (rt8_ble_at_boot())
int rt8_ble_at_boot(void);

void app_init(void);
void app_render(int32_t *lr, uint32_t n, uint32_t master_q12);
void app_panic(void);
void app_ui_init(void);
void app_frame(void);
void app_input_only(void);
void app_say(const char *a, const char *b);
void app_tick_fast(void);

#define APP_USB_HOST_NAME     /* show the other unit's name */

/* Companion files (fm1.toml companion = true): the 8 pattern slots
 * as slot1.rt8 .. slot8.rt8 plus the drum kit as drumkit.rt8k,
 * read/written whole by the loader page over USB SysEx. The
 * platform speaks the wire protocol (pack7 included); see
 * docs/COMPANION.md in fm1-base and app.c. */
#define APP_COMPANION_EXTRAS "editor=rt8-loader/5"
#define APP_FILES
int app_file(uint32_t i, plat_file_info_t *f);
int app_file_read(uint32_t i, uint32_t off, uint8_t *dst, uint32_t n);
int app_file_begin(uint32_t i, uint32_t size);
int app_file_write(uint32_t i, uint32_t off, const uint8_t *src,
                   uint32_t n);
int app_file_commit(uint32_t i, uint32_t size, uint32_t crc);
int app_file_delete(uint32_t i);
int app_file_busy(void);

/* The host simulator's checks (firmware/app/tests/sim.txt). */
#define APP_HOST_EXPECT
int app_expect(const char *what, int *got);
