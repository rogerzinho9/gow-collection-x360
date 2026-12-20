#ifndef GOW_VITA_RUNTIME_H
#define GOW_VITA_RUNTIME_H

/* Etapa 3: the Vita runtime under statically recompiled modules (Nativ/VitaRecompiler, Cpu ABI).
 *
 *  - modules: each generated module registers its lookup tables from a constructor (recomp_register_module);
 *  - images: VRIM files (recompiler/mkimage.py) loaded into guest memory, with their exports (EXPT), module_start
 *    (MSTA), process parameters (PPRM), TLS template and imported variables (VARS);
 *  - imports: a call to an import stub resolves by name to a loaded module's export, else to an HLE function
 *    (runtime/vita/hle_*.c), else to a stub that logs once and returns 0;
 *  - boot: each module's module_start, then the program's, on guest stacks.
 *
 * The same sources build for the Xbox 360 (xsdk) and for a host-side test on a PC. */

#include <stdbool.h>
#include <stdint.h>

#include "../recompiler/nativ/rt.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*GowHleFn)(Cpu *c);
typedef struct {
	const char *name;
	GowHleFn fn;
} GowHleEntry;

/* argument and result helpers for HLE functions (AAPCS: r0-r3, then the stack) */
#define A0 (c->r[0])
#define A1 (c->r[1])
#define A2 (c->r[2])
#define A3 (c->r[3])
#define SARG(n) RD32(c->r[13] + 4u * (n))
#define RET(v) (c->r[0] = (uint32_t)(v))

bool gow_vita_runtime_init(void);
/* The program at 0x81000000: "eboot" (the collection menu), "gow1" or "gow2", among the modules linked in. */
bool gow_vita_select_program(const char *name);
/* The selected program's name: "eboot", "gow1" or "gow2". */
const char *gow_vita_program(void);
/* sceAppMgrLoadExec: the platform replaces the process with the chosen program (the Xbox 360 relaunches the XEX). */
extern void (*gow_vita_load_exec_hook)(const char *path);
void gow_hle_audio_stop(void); /* hle_ngs.c: before the title ends */
/* Loads a VRIM image from a host path; regions for its segments are created as needed. */
bool gow_vita_load_image(const char *path);
/* Runs the modules' module_start, then the program's (entry: its module_start address, Thumb bit as in the table).
 * Returns when the guest returns or the runtime stops (an unimplemented instruction, a missing function, the budget). */
int gow_vita_boot(uint32_t program_entry);

/* Stops the guest from inside an HLE function or the runtime: logs, then unwinds to gow_vita_boot. */
__attribute__((noreturn, format(printf, 1, 2))) void gow_vita_stop(const char *format, ...);
__attribute__((noreturn)) void gow_vita_exit_thread(uint32_t status);
uint32_t gow_vita_export_addr(const char *name);
uint32_t gow_vita_process_param(void);
/* Calls guest code at an address with up to four arguments on a fresh frame below the caller's stack. */
uint32_t gow_vita_call(Cpu *parent, uint32_t address, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3);
/* A thread's TLS block, initialised from the program's template. */
uint32_t gow_vita_tls_block(void);
/* Gives a thread's TLS block back when the thread ends. */
void gow_vita_tls_free(uint32_t block);

#include <setjmp.h>
/* The current host thread's unwind target for gow_vita_stop (0: none), and the last stop's reason. */
jmp_buf **gow_vita_unwind_slot(void);
void gow_fp_mode(void); /* the calling thread's FPU as the Vita runs a game's thread (denormals flushed) */
const char *gow_vita_stop_reason(void);

/* HLE registry: every hle_*.c contributes a table, searched by name. */
GowHleFn gow_hle_find(const char *name);
void gow_hle_import_var(const char *name, uint32_t address);
void gow_hle_init(Cpu *main_thread);
/* Called at each import whose name the HLE doesn't know, the first time only. */
uint32_t gow_hle_stub_result(const char *name);

/* app0: and savedata0: on the host (defaults: the XEX's folder and cache: on the Xbox 360) */
void gow_hle_io_set_roots(const char *app0, const char *savedata);
/* The Vita's current frame buffer (sceDisplaySetFrameBuf), for the platform layer to show. */
bool gow_hle_display_frame(uint32_t *base, uint32_t *pitch, uint32_t *width, uint32_t *height);
/* Counts the frames handed to sceDisplaySetFrameBuf: the platform layer copies a frame only when it changes. */
uint32_t gow_hle_display_frame_id(void);
/* Whether a surface has been a frame buffer (scenes into it may be skipped when behind; hle_gxm.c). */
bool gow_hle_display_is_framebuffer(uint32_t base);
/* Whether the last scene into a surface was skipped (hle_gxm.c): such a frame is not shown. */
bool gow_hle_gxm_surface_skipped(uint32_t base);
/* How far the game's vblank clock (its sceDisplayWaitVblankStart* waits) is behind real time, in microseconds. */
uint64_t gow_hle_display_behind_us(void);
/* Microseconds on a monotonic clock. */
uint64_t gow_hle_now_us(void);
/* Vita controller buttons (SCE_CTRL_*), from the platform layer's pad. */
void gow_hle_ctrl_set_buttons(uint32_t buttons);
bool gow_hle_motors(uint16_t *left, uint16_t *right); /* the game's DualShock motors, for the Xbox pad */
/* Vita sticks, 0..255 with 128 centred (y grows downwards), from the platform layer's pad. */
/* the movie playing is skipped, as at its end (hle_io.c) */
void gow_hle_video_skip(void);
bool gow_hle_app0_text(const char *name, char *out, unsigned n);
bool gow_hle_app0_path(const char *name, char *out, unsigned n);
/* the game's main thread's time blocked so far (ns): waits for its other threads, the vblank, sleeps */
uint64_t gow_hle_main_wait_ns(void);
/* touches on the front screen and the rear panel (hle_sys.c) */
void gow_hle_touch_set(bool front, bool rear);
bool gow_hle_pstv(void);
/* the games' language (hle_sys.c): 0 English, 1 Brazilian Portuguese, 2 Spanish */
int gow_lang(void);
/* The way back to the collection's menu from a game's title screen (hle_sys.c): whether the title screen shows, and
 * that its "X = Collection Menu" was drawn (gxm_soft.c): X then starts the collection. */
bool gow_hle_title_screen(void);
void gow_hle_return_offered(void);
bool gow_hle_saving(void); /* a save is being written (hle_io.c) */
const char *gow_lang_code(void);
void gow_lang_set(int lang);
void gow_lang_choose(const char *launch_data);
bool gow_lang_screen(int *sel);
void gow_lang_input(bool left, bool right, bool confirm);
void gow_hle_ctrl_set_sticks(uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry);

/* One line for the screen: what the guest is doing (set by the runtime, read by the renderer; any thread). */
void gow_vita_status_set(const char *format, ...) __attribute__((format(printf, 1, 2)));
void gow_vita_status_get(char *out, unsigned size);
/* the last system call of each game thread, to the log (where each one waits when the game stops drawing) */
void gow_vita_dump_threads(const char *why);
/* the calling game thread's name ("main" outside the game's threads) */
const char *gow_hle_thread_name(void);
/* the movies from MPEG-1 conversions (movie.c) */
void gow_movie_open(const char *host_path);
void gow_movie_close(void);
void gow_movie_do_frame(Cpu *c);
int gow_movie_skip_decode(void);
void gow_movie_fill(const uint32_t *y, const uint32_t *cr, const uint32_t *cb);
const uint32_t *gow_movie_packed(uint32_t *id, uint32_t *w, uint32_t *h);
uint32_t gow_hle_thread_mutex_id(void);
/* around a blocking wait: a FIOS thread gives its turn back (the Vita runs FIOS's threads one at a time) */
void gow_hle_block_begin(void);
void gow_hle_block_end(void);
void gow_hle_dump_mutexes(void);
extern uint32_t g_trace_calls;
/* GXM frames drawn so far */
unsigned gow_hle_gxm_frames(void);

/* counters for the log */
uint64_t gow_vita_import_calls(void);

#ifdef __cplusplus
}
#endif

#endif
