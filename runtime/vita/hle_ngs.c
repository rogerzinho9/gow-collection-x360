/* Vita HLE: NGS (the audio voice system).
 *
 * The objects are real: racks, voices (each with a parameter buffer per module the game writes into), patches and
 * the bus definitions. Each sceNgsSystemUpdate renders one grain: every playing ATRAC9 voice (GoW's music and
 * sounds) is decoded (third_party/libatrac9), resampled to the system's rate and added, through its patches' volume
 * matrices, into the master bus, which sceNgsVoiceGetStateData hands the game to send to sceAudioOutOutput. Voices
 * move through their four buffers (loops, next buffer) and call the game back as on the Vita (buffer swapped or
 * looped, end of data, voice finished). The buses' own effects (reverb, compressor, filters, envelopes) are not
 * applied. */
#include "vita_runtime.h"

#include <pthread.h>
#include <string.h>

#include "../../memory/guest_memory.h"
#include "../../third_party/libatrac9/libatrac9.h"
#include "xsdk/log.h"
#include <stdlib.h>
#include <stdio.h>

#define NGS_OK 0u
#define NGS_ERROR_INVALID_ARG 0x804A0002u
#define NGS_MODULES 8u
#define NGS_PARAM_BYTES 0x400u

typedef struct {
	uint32_t handle; /* guest address of a 0x20-byte block, the voice handle */
	uint32_t rack;
	uint32_t params; /* NGS_MODULES x NGS_PARAM_BYTES */
	uint32_t updates;
	bool playing;
	bool paused, key_off; /* key_off: ends at the next update, the game told (finished callback) */
	uint32_t kind;   /* its rack's definition: 0 master, 1 reverb, 2 compressor, 3 side chain, 4 scream, 5 ATRAC9 */
	uint32_t mcb[NGS_MODULES], mcb_user[NGS_MODULES]; /* module callbacks */
	uint32_t fcb, fcb_user;                            /* finished callback */
	/* ATRAC9 playback */
	void *at9;
	uint32_t at9_config;
	int at9_channels, at9_frame_samples, at9_sf_size, at9_sf_frames;
	int cur_buf, loops_left;
	uint32_t byte_pos, discard;
	int16_t pcm[2 * 256 * 16]; /* a superframe, interleaved */
	int pcm_n, pcm_pos;        /* frames in it, frames used */
	uint32_t phase;            /* 16.16 */
	int32_t since_key_samples, since_key_bytes, total_samples, total_bytes;
	/* PCM player (SceNgsPlayerParams): channels, ADPCM or s16, the ADPCM predictors */
	int pl_channels;
	bool pl_adpcm;
	int32_t hist[2][2];
} Voice;

typedef struct {
	uint32_t handle, def, first_voice, voice_count, patches_per_output;
} Rack;

#define MAX_VOICES 512
#define MAX_RACKS 64
static Voice g_voices[MAX_VOICES];
static unsigned g_voice_count;
static Rack g_racks[MAX_RACKS];
static unsigned g_rack_count;
static uint32_t g_defs[8];
#define MAX_PATCHES 1024
static struct {
	uint32_t h, src; /* the patch block (setup, then the matrix at +0x14), its source voice */
} g_patches[MAX_PATCHES];
static uint32_t g_granularity = 512;
static float g_mix[2 * 1024]; /* the master bus, the last grain */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t zalloc(uint32_t size)
{
	uint32_t a = gow_guest_alloc(size, 16);
	if (!a)
		gow_vita_stop("NGS: guest heap full");
	return a; /* (the heap hands out zeroed memory) */
}

static Voice *voice(uint32_t handle)
{
	for (unsigned i = 0; i < g_voice_count; ++i)
		if (g_voices[i].handle == handle)
			return &g_voices[i];
	return 0;
}

static Rack *rack(uint32_t handle)
{
	for (unsigned i = 0; i < g_rack_count; ++i)
		if (g_racks[i].handle == handle)
			return &g_racks[i];
	return 0;
}

/* the bus/voice definitions: opaque tokens the game hands back in a rack description */
static uint32_t def(unsigned kind)
{
	pthread_mutex_lock(&g_lock);
	if (!g_defs[kind]) {
		g_defs[kind] = zalloc(0x40);
		WR32(g_defs[kind], 0x4E475344u + kind);
	}
	uint32_t d = g_defs[kind];
	pthread_mutex_unlock(&g_lock);
	return d;
}

static void h_def_master(Cpu *c) { RET(def(0)); }
static void h_def_reverb(Cpu *c) { RET(def(1)); }
static void h_def_compressor(Cpu *c) { RET(def(2)); }
static void h_def_sidechain(Cpu *c) { RET(def(3)); }
static void h_def_scream_voice(Cpu *c) { RET(def(4)); }
static void h_def_scream_atrac(Cpu *c) { RET(def(5)); }
static void h_def_simple_voice(Cpu *c) { RET(def(6)); }

/* sceNgsSystemGetRequiredMemorySize(params, size*) */
static void h_system_size(Cpu *c)
{
	if (A1)
		WR32(A1, 0x10000u);
	RET(NGS_OK);
}

/* sceNgsSystemInit(mem, size, SceNgsSystemInitParams {racks, voices, granularity, rate}, out handle*) */
static void h_system_init(Cpu *c)
{
	if (!A0 || !A3) {
		RET(NGS_ERROR_INVALID_ARG);
		return;
	}
	WR32(A3, A0);
	if (A2 && RD32(A2 + 8) >= 64u && RD32(A2 + 8) <= 1024u)
		g_granularity = RD32(A2 + 8);
	if (A2)
		xsdk_log_write("vita: NGS: %u racks, %u voices, granularity %u, %u Hz", (unsigned)RD32(A2),
			(unsigned)RD32(A2 + 4), (unsigned)RD32(A2 + 8), (unsigned)RD32(A2 + 12));
	RET(NGS_OK);
}

/* sceNgsRackGetRequiredMemorySize(system, SceNgsRackDescription {def, voices, channels, ...}, size*) */
static void h_rack_size(Cpu *c)
{
	uint32_t voices = A1 ? RD32(A1 + 4) : 1u;
	if (A2)
		WR32(A2, 0x100u + voices * 0x40u);
	RET(NGS_OK);
}

/* sceNgsRackInit(system, SceNgsBufferInfo {data, size} *, SceNgsRackDescription *, rack handle*) */
static void h_rack_init(Cpu *c)
{
	uint32_t buf = A1, desc = A2, out = A3;
	if (!buf || !desc || !out) {
		RET(NGS_ERROR_INVALID_ARG);
		return;
	}
	uint32_t handle = RD32(buf), n = RD32(desc + 4);
	pthread_mutex_lock(&g_lock);
	if (g_rack_count >= MAX_RACKS || g_voice_count + n > MAX_VOICES) {
		pthread_mutex_unlock(&g_lock);
		gow_vita_stop("NGS: too many racks or voices");
	}
	Rack *r = &g_racks[g_rack_count++];
	*r = (Rack){handle, RD32(desc), g_voice_count, n, RD32(desc + 16)};
	for (uint32_t i = 0; i < n; ++i) {
		Voice *v = &g_voices[g_voice_count++];
		*v = (Voice){.handle = zalloc(0x20), .rack = handle, .params = zalloc(NGS_MODULES * NGS_PARAM_BYTES)};
		for (uint32_t k = 0; k < 8; ++k)
			if (g_defs[k] && g_defs[k] == RD32(desc))
				v->kind = k;
	}
	pthread_mutex_unlock(&g_lock);
	WR32(out, handle);
	RET(NGS_OK);
}

static void h_rack_get_voice(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Rack *r = rack(A0);
	uint32_t h = r && A1 < r->voice_count ? g_voices[r->first_voice + A1].handle : 0;
	pthread_mutex_unlock(&g_lock);
	if (!h || !A2) {
		RET(NGS_ERROR_INVALID_ARG);
		return;
	}
	WR32(A2, h);
	RET(NGS_OK);
}

/* sceNgsVoiceLockParams(voice, module, interface id, SceNgsBufferInfo *out): the game writes the returned buffer */
static void h_voice_lock_params(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Voice *v = voice(A0);
	pthread_mutex_unlock(&g_lock);
	uint32_t module = A1, out = A3;
	if (!v || module >= NGS_MODULES || !out) {
		RET(NGS_ERROR_INVALID_ARG);
		return;
	}
	uint32_t p = v->params + module * NGS_PARAM_BYTES;
	if (!RD32(p))
		WR32(p, A2); /* the parameter block starts with its interface id */
	WR32(out, p);
	WR32(out + 4, NGS_PARAM_BYTES);
	RET(NGS_OK);
}

/* the ATRAC9 module's parameters (SceNgsAT9Params, descriptor 0x01015CAA), or 0 */
#define AT9_PARAMS_ID 0x01015CAAu
static uint32_t at9_params(const Voice *v, uint32_t *module)
{
	for (uint32_t m = 0; m < NGS_MODULES; ++m)
		if (RD32(v->params + m * NGS_PARAM_BYTES) == AT9_PARAMS_ID) {
			if (module)
				*module = m;
			return v->params + m * NGS_PARAM_BYTES;
		}
	return 0;
}

/* SceNgsAT9Params: +8 four buffers {data, bytes, s16 loops, s16 next, s16 discard start, s16 discard end},
 * +72 f32 frequency, +76 f32 scalar, +88 s8 channels, +92 config word */
#define AT9_BUF(p, i) ((p) + 8u + 16u * (uint32_t)(i))

static void at9_start(Voice *v)
{
	uint32_t p = at9_params(v, 0);
	v->cur_buf = 0;
	v->byte_pos = 0;
	v->pcm_n = v->pcm_pos = 0;
	v->phase = 0;
	v->since_key_samples = v->since_key_bytes = 0;
	if (!p)
		return;
	v->loops_left = (int16_t)RD16(AT9_BUF(p, 0) + 8);
	v->discard = RD16(AT9_BUF(p, 0) + 12);
	uint32_t cfg = RD32(p + 92);
	if (!v->at9 || cfg != v->at9_config) {
		if (!v->at9)
			v->at9 = Atrac9GetHandle();
		uint8_t bytes[4] = {(uint8_t)cfg, (uint8_t)(cfg >> 8), (uint8_t)(cfg >> 16), (uint8_t)(cfg >> 24)};
		Atrac9CodecInfo info;
		if (!v->at9 || Atrac9InitDecoder(v->at9, bytes) || Atrac9GetCodecInfo(v->at9, &info) ||
			info.channels < 1 || info.channels > 2 || info.frameSamples > 256 || info.framesInSuperframe > 16) {
			static unsigned said;
			if (said++ < 8u)
				xsdk_log_write("vita: NGS: ATRAC9 config 0x%08X not decoded", (unsigned)cfg);
			v->at9_config = 0;
			return;
		}
		v->at9_config = cfg;
		v->at9_channels = info.channels;
		v->at9_frame_samples = info.frameSamples;
		v->at9_sf_size = info.superframeSize;
		v->at9_sf_frames = info.framesInSuperframe;
	}
}

/* the PCM player module's parameters (SceNgsPlayerParams, descriptor 0x01015CE6), or 0. Layout: +8 four buffers
 * {data, bytes, s16 loops, s16 next}, +56 f32 frequency, +60 f32 scalar, +72 start byte, +76 s8 channels,
 * +79 s8 type (0 s16, 1 ADPCM), +81 s8 start buffer */
#define PLAYER_PARAMS_ID 0x01015CE6u
#define PL_BUF(p, i) ((p) + 8u + 12u * (uint32_t)(i))
static uint32_t player_params(const Voice *v, uint32_t *module)
{
	for (uint32_t m = 0; m < NGS_MODULES; ++m)
		if (RD32(v->params + m * NGS_PARAM_BYTES) == PLAYER_PARAMS_ID) {
			if (module)
				*module = m;
			return v->params + m * NGS_PARAM_BYTES;
		}
	return 0;
}

static void player_start(Voice *v)
{
	uint32_t p = player_params(v, 0);
	if (!p)
		return;
	int sb = (int8_t)RD8(p + 81);
	v->cur_buf = sb >= 0 && sb < 4 ? sb : 0;
	v->byte_pos = RD32(p + 72) < RD32(PL_BUF(p, v->cur_buf) + 4) ? RD32(p + 72) : 0;
	v->loops_left = (int16_t)RD16(PL_BUF(p, v->cur_buf) + 8);
	int ch = (int8_t)RD8(p + 76);
	v->pl_channels = ch == 2 ? 2 : 1;
	v->pl_adpcm = RD8(p + 79) == 1u;
	memset(v->hist, 0, sizeof v->hist);
	v->pcm_n = v->pcm_pos = 0;
	v->phase = 0;
	v->since_key_samples = v->since_key_bytes = 0;
}

static void h_voice_play(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Voice *v = voice(A0);
	if (v) {
		v->playing = true;
		v->paused = v->key_off = false;
		at9_start(v);
		player_start(v);
		/* each kind of voice the game plays, once: what its modules hold */
		static uint32_t seen[64];
		uint32_t sig = v->kind;
		for (uint32_t m = 0; m < NGS_MODULES; ++m)
			sig = sig * 31u + RD32(v->params + m * NGS_PARAM_BYTES);
		int k = 0;
		while (k < 64 && seen[k] && seen[k] != sig)
			++k;
		if (k < 64 && !seen[k]) {
			seen[k] = sig;
			char line[200];
			int n = snprintf(line, sizeof line, "vita: NGS: voice kind %u plays, modules:", (unsigned)v->kind);
			for (uint32_t m = 0; m < NGS_MODULES && n < 180; ++m)
				n += snprintf(line + n, sizeof line - (size_t)n, " %08X", (unsigned)RD32(v->params + m * NGS_PARAM_BYTES));
			xsdk_log_write("%s", line);
		}
	}
	pthread_mutex_unlock(&g_lock);
	RET(v ? NGS_OK : NGS_ERROR_INVALID_ARG);
}

/* sceNgsVoiceSetParamsBlock(voice, SceNgsModuleParamHeader {module, channel} + parameters ..., size, errors *) */
static void h_set_params_block(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Voice *v = voice(A0);
	uint32_t blk = A1, size = A2, errors = 0;
	for (uint32_t o = 0; v && blk && o + 16u <= size;) {
		uint32_t module = RD32(blk + o), bytes = RD32(blk + o + 12);
		if (module >= NGS_MODULES || bytes < 8u || bytes > NGS_PARAM_BYTES || o + 8u + bytes > size) {
			errors++;
			break;
		}
		uint32_t dst = v->params + module * NGS_PARAM_BYTES;
		for (uint32_t i = 0; i < bytes; i += 4)
			WR32(dst + i, RD32(blk + o + 8u + i));
		o += 8u + bytes;
	}
	pthread_mutex_unlock(&g_lock);
	if (A3)
		WR32(A3, errors);
	RET(v ? NGS_OK : NGS_ERROR_INVALID_ARG);
}

/* sceNgsVoiceSetModuleCallback(voice, module, callback, user) and sceNgsVoiceSetFinishedCallback(voice, callback,
 * user) */
static void h_set_module_cb(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Voice *v = voice(A0);
	if (v && A1 < NGS_MODULES) {
		v->mcb[A1] = A2;
		v->mcb_user[A1] = A3;
	}
	pthread_mutex_unlock(&g_lock);
	RET(NGS_OK);
}

static void h_set_finished_cb(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Voice *v = voice(A0);
	if (v) {
		v->fcb = A1;
		v->fcb_user = A2;
	}
	pthread_mutex_unlock(&g_lock);
	RET(NGS_OK);
}

/* sceNgsAT9GetSectionDetails(first sample, samples, config word, SceNgsAT9SkipBufferInfo *): the bytes holding them,
 * whole superframes, and what to skip at either end */
static void h_at9_section(Cpu *c)
{
	uint32_t first = A0, n = A1, cfg = A2, out = A3;
	void *h = Atrac9GetHandle();
	uint8_t bytes[4] = {(uint8_t)cfg, (uint8_t)(cfg >> 8), (uint8_t)(cfg >> 16), (uint8_t)(cfg >> 24)};
	Atrac9CodecInfo info;
	if (!h || !out || Atrac9InitDecoder(h, bytes) || Atrac9GetCodecInfo(h, &info) || !info.frameSamples) {
		if (h)
			Atrac9ReleaseHandle(h);
		RET(NGS_ERROR_INVALID_ARG);
		return;
	}
	uint32_t sfs = (uint32_t)(info.frameSamples * info.framesInSuperframe);
	uint32_t s0 = first / sfs, s1 = (first + n + sfs - 1u) / sfs;
	WR32(out, s0 * (uint32_t)info.superframeSize);
	WR32(out + 4, (s1 - s0) * (uint32_t)info.superframeSize);
	WR16(out + 8, (uint16_t)(first - s0 * sfs));
	WR16(out + 10, (uint16_t)(s1 * sfs - first - n));
	WR32(out + 12, 1);
	Atrac9ReleaseHandle(h);
	RET(NGS_OK);
}

static void h_voice_stop(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Voice *v = voice(A0);
	if (v)
		v->playing = v->paused = v->key_off = false;
	pthread_mutex_unlock(&g_lock);
	RET(NGS_OK);
}

/* the game keeps the voice taken until its finished callback comes (gow2 0x8116ad00..0x8116ad7a, callback 0x8116ced0);
 * without it every sound stopped this way kept its voice, until none was left (SCREAM's "Could not allocate voice") */
static void h_voice_key_off(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Voice *v = voice(A0);
	if (v)
		v->key_off = true;
	pthread_mutex_unlock(&g_lock);
	RET(v ? NGS_OK : NGS_ERROR_INVALID_ARG);
}

static void h_voice_pause(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Voice *v = voice(A0);
	if (v && v->playing)
		v->paused = true;
	pthread_mutex_unlock(&g_lock);
	RET(v ? NGS_OK : NGS_ERROR_INVALID_ARG);
}

static void h_voice_resume(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Voice *v = voice(A0);
	if (v)
		v->paused = false;
	pthread_mutex_unlock(&g_lock);
	RET(v ? NGS_OK : NGS_ERROR_INVALID_ARG);
}

/* sceNgsVoiceGetStateData(voice, module, mem, size): the master bus's last grain (s16 stereo), an ATRAC9 module's
 * SceNgsAT9States, else zeros */
static void h_voice_state(Cpu *c)
{
	if (!A2) {
		RET(NGS_ERROR_INVALID_ARG);
		return;
	}
	void *p = gow_guest_host_ptr(A2, A3);
	if (p)
		memset(p, 0, A3);
	pthread_mutex_lock(&g_lock);
	Voice *v = voice(A0);
	uint32_t m = 99;
	if (v && v->kind == 0u && p) {
		uint32_t n = A3 / 4u < g_granularity ? A3 / 4u : g_granularity;
		for (uint32_t i = 0; i < n * 2u; ++i) {
			/* a soft limiter above 0.75 (the game's compressor bus isn't applied: loud fights clipped) */
			float x = g_mix[i], ax = x < 0.f ? -x : x;
			if (ax > 0.75f) {
				float over = ax - 0.75f;
				ax = 0.75f + over / (1.f + over * 4.f);
				x = x < 0.f ? -ax : ax;
			}
			float f = x * 32767.f;
			int32_t s16 = f > 32767.f ? 32767 : f < -32768.f ? -32768 : (int32_t)f;
			WR16(A2 + i * 2u, (uint16_t)s16);
		}
	} else if (v && ((at9_params(v, &m) && m == A1) || (player_params(v, &m) && m == A1)) && A3 >= 24u) {
		WR32(A2, v->byte_pos);
		WR32(A2 + 4, (uint32_t)v->cur_buf);
		WR32(A2 + 8, (uint32_t)v->since_key_samples);
		WR32(A2 + 12, (uint32_t)v->since_key_bytes);
		WR32(A2 + 16, (uint32_t)v->total_samples);
		WR32(A2 + 20, (uint32_t)v->total_bytes);
	}
	pthread_mutex_unlock(&g_lock);
	RET(NGS_OK);
}

/* sceNgsVoiceGetInfo(voice, SceNgsVoiceInfo *): state, modules, inputs, outputs, patches per output, updates */
static void h_voice_info(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Voice *v = voice(A0);
	Rack *r = v ? rack(v->rack) : 0;
	pthread_mutex_unlock(&g_lock);
	if (!v || !A1) {
		RET(NGS_ERROR_INVALID_ARG);
		return;
	}
	/* available 1, active 2, paused 0x20, key off 0x40: with any of 0x70 the game kills the voice instead of a key off */
	WR32(A1, v->playing ? 2u | (v->paused ? 0x20u : 0u) | (v->key_off ? 0x40u : 0u) : 1u);
	WR32(A1 + 4, NGS_MODULES);
	WR32(A1 + 8, 1);
	WR32(A1 + 12, 1);
	WR32(A1 + 16, r ? r->patches_per_output : 1u);
	WR32(A1 + 20, v->updates);
	RET(NGS_OK);
}

/* sceNgsRackRelease(rack, callback): its voices and their blocks go */
static void h_rack_release(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	for (unsigned i = 0; i < g_rack_count; ++i) {
		if (g_racks[i].handle != A0)
			continue;
		uint32_t fv = g_racks[i].first_voice, n = g_racks[i].voice_count;
		for (uint32_t k = fv; k < fv + n && k < g_voice_count; ++k) {
			if (g_voices[k].at9)
				Atrac9ReleaseHandle(g_voices[k].at9);
			gow_guest_free(g_voices[k].handle, 0x20);
			gow_guest_free(g_voices[k].params, NGS_MODULES * NGS_PARAM_BYTES);
		}
		if (fv + n <= g_voice_count) {
			memmove(&g_voices[fv], &g_voices[fv + n], (g_voice_count - fv - n) * sizeof g_voices[0]);
			g_voice_count -= n;
			for (unsigned j = 0; j < g_rack_count; ++j)
				if (g_racks[j].first_voice > fv)
					g_racks[j].first_voice -= n;
		}
		memmove(&g_racks[i], &g_racks[i + 1], (g_rack_count - i - 1u) * sizeof g_racks[0]);
		--g_rack_count;
		break;
	}
	pthread_mutex_unlock(&g_lock);
	RET(NGS_OK);
}

/* sceNgsPatchRemoveRouting(patch) */
static void h_patch_remove(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	for (unsigned i = 0; i < MAX_PATCHES; ++i)
		if (g_patches[i].h == A0)
			g_patches[i].h = 0;
	pthread_mutex_unlock(&g_lock);
	gow_guest_free(A0, 0x28);
	RET(NGS_OK);
}

/* sceNgsPatchCreateRouting(SceNgsPatchSetupInfo *, patch handle*) */
static void h_patch_create(Cpu *c)
{
	if (!A0 || !A1) {
		RET(NGS_ERROR_INVALID_ARG);
		return;
	}
	uint32_t h = zalloc(0x28);
	for (uint32_t i = 0; i < 0x14; i += 4)
		WR32(h + i, RD32(A0 + i));
	/* the volume matrix (out L, R to in L, R): straight through until the game sets one */
	WR32(h + 0x14, 0x3F800000u);
	WR32(h + 0x20, 0x3F800000u);
	pthread_mutex_lock(&g_lock);
	for (unsigned i = 0; i < MAX_PATCHES; ++i)
		if (!g_patches[i].h) {
			g_patches[i].h = h;
			g_patches[i].src = RD32(A0);
			break;
		}
	pthread_mutex_unlock(&g_lock);
	WR32(A1, h);
	RET(NGS_OK);
}

/* sceNgsPatchGetInfo(patch, SceNgsPatchRouteInfo {out channels, in channels, 2x2 volume matrix} *,
 * SceNgsPatchSetupInfo *): the patch block keeps the setup (0x14 bytes) and its matrix (+0x14, 16 bytes) */
static void h_patch_info(Cpu *c)
{
	uint32_t h = A0;
	if (!h) {
		RET(NGS_ERROR_INVALID_ARG);
		return;
	}
	if (A1) {
		WR32(A1, 2);
		WR32(A1 + 4, 2);
		for (uint32_t i = 0; i < 16; i += 4)
			WR32(A1 + 8 + i, RD32(h + 0x14 + i));
	}
	if (A2)
		for (uint32_t i = 0; i < 0x14; i += 4)
			WR32(A2 + i, RD32(h + i));
	RET(NGS_OK);
}

/* sceNgsVoicePatchSetVolumesMatrix(patch, float[2][2]) */
static void h_patch_matrix(Cpu *c)
{
	if (!A0 || !A1) {
		RET(NGS_ERROR_INVALID_ARG);
		return;
	}
	for (uint32_t i = 0; i < 16; i += 4)
		WR32(A0 + 0x14 + i, RD32(A1 + i));
	RET(NGS_OK);
}

/* callbacks gathered during an update, made after it on the game's thread (SceNgsCallbackInfo) */
typedef struct {
	uint32_t fn, voice, rack, module, reason, reason2, ptr, user;
} Callback;
static Callback g_cbs[256];
static unsigned g_cb_n;

static void queue_cb(uint32_t fn, const Voice *v, uint32_t module, uint32_t reason, uint32_t reason2, uint32_t ptr,
	uint32_t user)
{
	if (fn && g_cb_n < 256u)
		g_cbs[g_cb_n++] = (Callback){fn, v->handle, v->rack, module, reason, reason2, ptr, user};
}

enum { AT9_END_OF_DATA = 0, AT9_SWAPPED_BUFFER = 1, AT9_LOOPED_BUFFER = 4 };

/* the next superframe into v->pcm; false at the end of the data (the voice is finished) */
static bool at9_decode(Voice *v, uint32_t p, uint32_t module)
{
	for (int guard = 0; guard < 8; ++guard) {
		uint32_t b = AT9_BUF(p, v->cur_buf), data = RD32(b), bytes = RD32(b + 4);
		if (v->byte_pos + (uint32_t)v->at9_sf_size <= bytes && data) {
			if (!gow_guest_range_valid(data + v->byte_pos, (uint32_t)v->at9_sf_size))
				return false;
			const uint8_t *src = G(data + v->byte_pos);
			int used = 0, frames = 0;
			for (int f = 0; f < v->at9_sf_frames; ++f) {
				int u = 0;
				if (Atrac9Decode(v->at9, src + used, v->pcm + f * v->at9_frame_samples * v->at9_channels, &u))
					break;
				used += u;
				frames++;
			}
			v->pcm_n = frames * v->at9_frame_samples;
			v->pcm_pos = 0;
			if (v->discard) {
				uint32_t d = v->discard < (uint32_t)v->pcm_n ? v->discard : (uint32_t)v->pcm_n;
				v->pcm_pos = (int)d;
				v->discard -= d;
			}
			v->byte_pos += (uint32_t)v->at9_sf_size;
			v->since_key_bytes += v->at9_sf_size;
			v->total_bytes += v->at9_sf_size;
			return true;
		}
		/* the buffer's end: loop it, go on to the next one, or finish */
		int16_t next = (int16_t)RD16(b + 10);
		if (v->loops_left != 0) {
			if (v->loops_left > 0)
				v->loops_left--;
			v->byte_pos = 0;
			queue_cb(v->mcb[module], v, module, AT9_LOOPED_BUFFER, (uint32_t)v->cur_buf, b, v->mcb_user[module]);
			continue;
		}
		if (next >= 0 && next < 4 && RD32(AT9_BUF(p, next) + 4) && RD32(AT9_BUF(p, next))) {
			v->cur_buf = next;
			v->byte_pos = 0;
			v->loops_left = (int16_t)RD16(AT9_BUF(p, next) + 8);
			v->discard = RD16(AT9_BUF(p, next) + 12);
			queue_cb(v->mcb[module], v, module, AT9_SWAPPED_BUFFER, (uint32_t)next, AT9_BUF(p, next),
				v->mcb_user[module]);
			continue;
		}
		queue_cb(v->mcb[module], v, module, AT9_END_OF_DATA, 0, 0, v->mcb_user[module]);
		return false;
	}
	return false;
}

/* one grain of an ATRAC9 voice, through its patches into the master bus */
static void at9_render(Voice *v)
{
	uint32_t module = 0, p = at9_params(v, &module);
	if (!p || !v->at9_config)
		return;
	float freq, scalar;
	uint32_t fb = RD32(p + 72), sb = RD32(p + 76);
	memcpy(&freq, &fb, 4);
	memcpy(&scalar, &sb, 4);
	if (!(freq > 100.f && freq < 200000.f))
		freq = 48000.f;
	if (!(scalar > 0.01f && scalar < 16.f))
		scalar = 1.f;
	uint32_t step = (uint32_t)(freq * scalar / 48000.f * 65536.f);
	/* the patches out of this voice: their matrices, summed (left out to L, R; right out to L, R) */
	float ml = 0, mr = 0, cl = 0, cr = 0;
	for (unsigned i = 0; i < MAX_PATCHES; ++i)
		if (g_patches[i].h && g_patches[i].src == v->handle) {
			float m[4];
			for (int k = 0; k < 4; ++k) {
				uint32_t w = RD32(g_patches[i].h + 0x14 + 4u * (uint32_t)k);
				memcpy(&m[k], &w, 4);
				if (!(m[k] >= -4.f && m[k] <= 4.f))
					m[k] = 0.f;
			}
			ml += m[0];
			mr += m[1];
			cl += m[2];
			cr += m[3];
		}
	for (uint32_t i = 0; i < g_granularity; ++i) {
		while (v->pcm_pos >= v->pcm_n) {
			if (!at9_decode(v, p, module)) {
				v->playing = false;
				queue_cb(v->fcb, v, 0, 0, 0, 0, v->fcb_user);
				return;
			}
		}
		const int16_t *s = v->pcm + v->pcm_pos * v->at9_channels;
		float l = (float)s[0] * (1.f / 32768.f), r = v->at9_channels > 1 ? (float)s[1] * (1.f / 32768.f) : l;
		g_mix[2u * i] += l * ml + r * cl;
		g_mix[2u * i + 1u] += l * mr + r * cr;
		v->phase += step;
		v->pcm_pos += (int)(v->phase >> 16);
		v->phase &= 0xFFFFu;
	}
	v->since_key_samples += (int32_t)g_granularity;
	v->total_samples += (int32_t)g_granularity;
}

enum { PL_END_OF_DATA = 0, PL_SWAPPED_BUFFER = 1, PL_LOOPED_BUFFER = 2 };

/* the next block of a PCM player voice into v->pcm (s16, or Sony's 4-bit ADPCM: 16-byte frames of 28 samples, a
 * frame per channel in turn); false at the end of the data */
static bool player_decode(Voice *v, uint32_t p, uint32_t module)
{
	static const int32_t k0[5] = {0, 60, 115, 98, 122}, k1[5] = {0, 0, -52, -55, -60};
	int ch = v->pl_channels;
	for (int guard = 0; guard < 8; ++guard) {
		uint32_t b = PL_BUF(p, v->cur_buf), data = RD32(b), bytes = RD32(b + 4);
		uint32_t unit = v->pl_adpcm ? 16u * (uint32_t)ch : 2u * (uint32_t)ch;
		if (data && v->byte_pos + unit <= bytes) {
			uint32_t left = bytes - v->byte_pos, units;
			int frames = 0;
			if (v->pl_adpcm) {
				units = left / unit < 9u ? left / unit : 9u; /* 252 samples */
				for (uint32_t u = 0; u < units; ++u)
					for (int c = 0; c < ch; ++c) {
						uint32_t f = data + v->byte_pos + u * unit + 16u * (uint32_t)c;
						uint8_t head = RD8(f);
						int shift = head & 15, filter = head >> 4;
						if (filter > 4)
							filter = 0;
						if (shift > 12)
							shift = 9;
						for (int i = 0; i < 28; ++i) {
							uint8_t byte = RD8(f + 2u + (uint32_t)(i >> 1));
							int32_t nib = (int32_t)((i & 1 ? byte >> 4 : byte) & 15u);
							if (nib >= 8)
								nib -= 16;
							int32_t sm = ((nib << 12) >> shift) + ((v->hist[c][0] * k0[filter] + v->hist[c][1] * k1[filter] + 32) >> 6);
							sm = sm > 32767 ? 32767 : sm < -32768 ? -32768 : sm;
							v->hist[c][1] = v->hist[c][0];
							v->hist[c][0] = sm;
							v->pcm[((int)u * 28 + i) * ch + c] = (int16_t)sm;
						}
					}
				frames = (int)units * 28;
			} else {
				units = left / unit < 256u ? left / unit : 256u;
				for (uint32_t u = 0; u < units; ++u)
					for (int c = 0; c < ch; ++c)
						v->pcm[(int)u * ch + c] = (int16_t)RD16(data + v->byte_pos + u * unit + 2u * (uint32_t)c);
				frames = (int)units;
			}
			v->pcm_n = frames;
			v->pcm_pos = 0;
			v->byte_pos += units * unit;
			v->since_key_bytes += (int32_t)(units * unit);
			v->total_bytes += (int32_t)(units * unit);
			return frames > 0;
		}
		int16_t next = (int16_t)RD16(b + 10);
		if (v->loops_left != 0) {
			if (v->loops_left > 0)
				v->loops_left--;
			v->byte_pos = 0;
			queue_cb(v->mcb[module], v, module, PL_LOOPED_BUFFER, (uint32_t)v->cur_buf, b, v->mcb_user[module]);
			continue;
		}
		if (next >= 0 && next < 4 && RD32(PL_BUF(p, next)) && RD32(PL_BUF(p, next) + 4)) {
			v->cur_buf = next;
			v->byte_pos = 0;
			v->loops_left = (int16_t)RD16(PL_BUF(p, next) + 8);
			queue_cb(v->mcb[module], v, module, PL_SWAPPED_BUFFER, (uint32_t)next, PL_BUF(p, next), v->mcb_user[module]);
			continue;
		}
		queue_cb(v->mcb[module], v, module, PL_END_OF_DATA, 0, 0, v->mcb_user[module]);
		return false;
	}
	return false;
}

/* the patches out of a voice, their matrices summed: left out to L, R; right out to L, R */
static void voice_gains(const Voice *v, float g[4])
{
	g[0] = g[1] = g[2] = g[3] = 0.f;
	for (unsigned i = 0; i < MAX_PATCHES; ++i)
		if (g_patches[i].h && g_patches[i].src == v->handle)
			for (int k = 0; k < 4; ++k) {
				float m;
				uint32_t w = RD32(g_patches[i].h + 0x14 + 4u * (uint32_t)k);
				memcpy(&m, &w, 4);
				if (m >= -4.f && m <= 4.f)
					g[k] += m;
			}
}

/* one grain of a PCM player voice */
static void player_render(Voice *v)
{
	uint32_t module = 0, p = player_params(v, &module);
	if (!p)
		return;
	float freq, scalar, g[4];
	uint32_t fb = RD32(p + 56), sb = RD32(p + 60);
	memcpy(&freq, &fb, 4);
	memcpy(&scalar, &sb, 4);
	if (!(freq > 100.f && freq < 200000.f))
		freq = 48000.f;
	if (!(scalar > 0.01f && scalar < 16.f))
		scalar = 1.f;
	uint32_t step = (uint32_t)(freq * scalar / 48000.f * 65536.f);
	voice_gains(v, g);
	int ch = v->pl_channels;
	for (uint32_t i = 0; i < g_granularity; ++i) {
		while (v->pcm_pos >= v->pcm_n) {
			if (!player_decode(v, p, module)) {
				v->playing = false;
				queue_cb(v->fcb, v, 0, 0, 0, 0, v->fcb_user);
				return;
			}
		}
		const int16_t *smp = v->pcm + v->pcm_pos * ch;
		float l = (float)smp[0] * (1.f / 32768.f), r = ch > 1 ? (float)smp[1] * (1.f / 32768.f) : l;
		g_mix[2u * i] += l * g[0] + r * g[2];
		g_mix[2u * i + 1u] += l * g[1] + r * g[3];
		v->phase += step;
		v->pcm_pos += (int)(v->phase >> 16);
		v->phase &= 0xFFFFu;
	}
	v->since_key_samples += (int32_t)g_granularity;
	v->total_samples += (int32_t)g_granularity;
}

/* sceNgsSystemUpdate(system): one grain of every playing voice, then their callbacks */
static void h_system_update(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	memset(g_mix, 0, sizeof g_mix);
	g_cb_n = 0;
	for (unsigned i = 0; i < g_voice_count; ++i) {
		Voice *v = &g_voices[i];
		if (v->key_off) {
			v->playing = v->paused = v->key_off = false;
			queue_cb(v->fcb, v, 0, 0, 0, 0, v->fcb_user);
			continue;
		}
		if (!v->playing || v->paused)
			continue;
		v->updates++;
		if (at9_params(v, 0))
			at9_render(v);
		else if (player_params(v, 0))
			player_render(v);
	}
	unsigned n = g_cb_n;
	static Callback cbs[256];
	memcpy(cbs, g_cbs, n * sizeof cbs[0]);
	pthread_mutex_unlock(&g_lock);
	/* SceNgsCallbackInfo {voice, rack, module, reason, reason 2, pointer, user data} */
	static uint32_t info;
	if (!info)
		info = zalloc(0x20);
	for (unsigned i = 0; i < n; ++i) {
		WR32(info, cbs[i].voice);
		WR32(info + 4, cbs[i].rack);
		WR32(info + 8, cbs[i].module);
		WR32(info + 12, cbs[i].reason);
		WR32(info + 16, cbs[i].reason2);
		WR32(info + 20, cbs[i].ptr);
		WR32(info + 24, cbs[i].user);
		gow_vita_call(c, cbs[i].fn, info, 0, 0, 0);
	}
	RET(NGS_OK);
}

static void h_ok(Cpu *c)
{
	RET(NGS_OK);
}

/* ---- the audio output ports ----
 * sceAudioOutOutput's PCM (s16, mono or stereo, the port's rate) goes into a ring per port; on the Xbox 360 a mixer
 * thread takes 256 samples at a time from every port, resampled to 48 kHz and weighed by the port's volume, into
 * xsdk's audio frames (xsdk/audio.h). An output blocks while its port holds more than three outputs, so the game
 * (and Bink, which keeps its movies in step with what it plays) runs on the audio clock, as on the Vita. Without the
 * mixer (the host, or the device refused) an output waits its own length instead. */
#if defined(__PPC__) || defined(__powerpc__)
#include "xsdk/audio.h"
#include "xsdk/thread.h"
#define GOW_AUDIO_MIXER 1
#endif
#include <time.h>

enum { AUDIO_RING = 1u << 14 }; /* frames per port */
static struct {
	uint32_t samples, freq, channels;
	int32_t vol[2];   /* 0..32768 */
	int16_t ring[AUDIO_RING * 2];
	uint32_t rd, wr;  /* frames, free-running */
	uint32_t phase;   /* resampling, 16.16 frames */
} g_ports[8];
static pthread_mutex_t g_audio_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_audio_room = PTHREAD_COND_INITIALIZER;
static bool g_mixer;

#ifdef GOW_AUDIO_MIXER
static void *mixer_main(void *arg)
{
	(void)arg;
	xsdk_thread_move(5); /* (4 is the particles') */
	for (;;) {
		float *f;
		NTSTATUS st = xsdk_audio_next_frame(500, &f);
		if (st == (NTSTATUS)0xC0000008) /* STATUS_INVALID_HANDLE: closed */
			break;
		if (!NT_SUCCESS(st))
			continue;
		memset(f, 0, XSDK_AUDIO_FRAME_FLOATS * sizeof(float));
		float *l = f + XSDK_AUDIO_FRONT_LEFT * XSDK_AUDIO_FRAME_SAMPLES;
		float *r = f + XSDK_AUDIO_FRONT_RIGHT * XSDK_AUDIO_FRAME_SAMPLES;
		pthread_mutex_lock(&g_audio_lock);
		for (int p = 0; p < 8; ++p) {
			if (!g_ports[p].samples)
				continue;
			uint32_t step = (uint32_t)(((uint64_t)g_ports[p].freq << 16) / XSDK_AUDIO_RATE_HZ);
			float vl = (float)g_ports[p].vol[0] * (1.f / (32768.f * 32768.f));
			float vr = (float)g_ports[p].vol[1] * (1.f / (32768.f * 32768.f));
			for (int i = 0; i < XSDK_AUDIO_FRAME_SAMPLES; ++i) {
				if (g_ports[p].wr - g_ports[p].rd == 0)
					break; /* ran dry: silence for the rest */
				uint32_t k = (g_ports[p].rd % AUDIO_RING) * 2u;
				l[i] += (float)g_ports[p].ring[k] * vl;
				r[i] += (float)g_ports[p].ring[k + 1] * vr;
				g_ports[p].phase += step;
				g_ports[p].rd += g_ports[p].phase >> 16;
				g_ports[p].phase &= 0xFFFFu;
				if ((int32_t)(g_ports[p].wr - g_ports[p].rd) < 0)
					g_ports[p].rd = g_ports[p].wr;
			}
		}
		pthread_cond_broadcast(&g_audio_room);
		pthread_mutex_unlock(&g_audio_lock);
		static float peak;
		for (int i = 0; i < XSDK_AUDIO_FRAME_SAMPLES; ++i) {
			float a = l[i] < 0.f ? -l[i] : l[i];
			peak = a > peak ? a : peak;
		}
		xsdk_audio_queue_frame();
		static uint32_t frames;
		if (++frames % 1875u == 0) { /* every 10 s of sound */
			XsdkAudioStats st;
			xsdk_audio_stats(&st);
			xsdk_log_write("vita: audio: %u frames played, %u silent (feeder behind), longest wait %u us, peak %.2f",
				(unsigned)st.played, (unsigned)st.silent, (unsigned)st.longest_wait_us, peak);
			peak = 0.f;
		}
	}
	return 0;
}
#endif

static void mixer_start(void)
{
#ifdef GOW_AUDIO_MIXER
	static bool tried;
	if (tried)
		return;
	tried = true;
	NTSTATUS st = xsdk_audio_open(0);
	if (!NT_SUCCESS(st)) {
		xsdk_log_write("vita: audio: xsdk_audio_open failed: 0x%08X (silent)", (unsigned)st);
		return;
	}
	pthread_t t;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&t, &attr, mixer_main, 0) == 0) {
		g_mixer = true;
		xsdk_log_write("vita: audio: the game's sound plays on the Xbox 360 (48 kHz stereo)");
	}
	pthread_attr_destroy(&attr);
#endif
}

/* sceAudioOutOpenPort(type, samples per output, frequency, mode 0 mono / 1 stereo) */
static void h_audio_open_port(Cpu *c)
{
	pthread_mutex_lock(&g_audio_lock);
	uint32_t port = 0;
	while (port < 7u && g_ports[port].samples)
		++port;
	g_ports[port].samples = A1 ? A1 : 1024u;
	g_ports[port].freq = A2 >= 8000u && A2 <= 192000u ? A2 : 48000u;
	g_ports[port].channels = A3 == 0u ? 1u : 2u;
	g_ports[port].vol[0] = g_ports[port].vol[1] = 32768;
	g_ports[port].rd = g_ports[port].wr = 0;
	g_ports[port].phase = 0;
	pthread_mutex_unlock(&g_audio_lock);
	static unsigned said;
	if (said++ < 16u)
		xsdk_log_write("vita: sceAudioOutOpenPort(type %u, %u samples, %u Hz, %s) -> port %u", (unsigned)A0, (unsigned)A1,
			(unsigned)A2, A3 == 0u ? "mono" : "stereo", (unsigned)(0x10u + port));
	mixer_start();
	RET(0x10u + port);
}

static void h_audio_release_port(Cpu *c)
{
	pthread_mutex_lock(&g_audio_lock);
	if (A0 >= 0x10u && A0 < 0x18u)
		g_ports[A0 - 0x10u].samples = 0;
	pthread_cond_broadcast(&g_audio_room);
	pthread_mutex_unlock(&g_audio_lock);
	RET(0);
}

/* sceAudioOutSetVolume(port, flags: bit 0 left, bit 1 right, int vol[2] 0..32768) */
static void h_audio_volume(Cpu *c)
{
	uint32_t port = A0 - 0x10u;
	if (port < 8u && A2) {
		pthread_mutex_lock(&g_audio_lock);
		for (int ch = 0; ch < 2; ++ch)
			if (A1 & (1u << ch)) {
				int32_t v = (int32_t)RD32(A2 + 4u * (uint32_t)ch);
				g_ports[port].vol[ch] = v < 0 ? 0 : v > 32768 ? 32768 : v;
			}
		pthread_mutex_unlock(&g_audio_lock);
	}
	RET(0);
}

/* sceAudioOutGetRestSample(port): what the port still holds */
static void h_audio_rest(Cpu *c)
{
	uint32_t port = A0 - 0x10u, n = 0;
	if (port < 8u) {
		pthread_mutex_lock(&g_audio_lock);
		n = g_ports[port].wr - g_ports[port].rd;
		pthread_mutex_unlock(&g_audio_lock);
	}
	RET(n);
}

/* sceAudioOutOutput(port, buffer): queued; blocks while the port holds more than three outputs */
static void h_audio_output(Cpu *c)
{
	uint32_t port = A0 - 0x10u;
	if (port >= 8u || !g_ports[port].samples) {
		RET(0x80260105u); /* SCE_AUDIO_OUT_ERROR_INVALID_PORT */
		return;
	}
	uint32_t n = g_ports[port].samples, ch = g_ports[port].channels, buf = A1;
#ifdef GOW_GXM_TRACE
	{
		/* host test: each port's PCM to raw files (GOW_PCM_DIR/port<N>.raw, s16 at the port's rate and channels) */
		static FILE *raw[8];
		const char *dir = getenv("GOW_PCM_DIR");
		if (dir && buf && gow_guest_range_valid(buf, n * ch * 2u)) {
			if (!raw[port]) {
				char path[512];
				snprintf(path, sizeof path, "%s/port%u_%uch_%uhz.raw", dir, (unsigned)port, (unsigned)ch,
					(unsigned)g_ports[port].freq);
				raw[port] = fopen(path, "wb");
			}
			if (raw[port])
				fwrite(G(buf), 1, n * ch * 2u, raw[port]);
		}
	}
#endif
	if (!g_mixer) {
		uint32_t us = (uint32_t)((uint64_t)n * 1000000u / g_ports[port].freq);
		Cpu wait = *c;
		wait.r[0] = us;
		extern GowHleFn gow_hle_find(const char *);
		static GowHleFn delay;
		if (!delay)
			delay = gow_hle_find("sceKernelDelayThread");
		if (delay)
			delay(&wait);
		RET(0);
		return;
	}
	pthread_mutex_lock(&g_audio_lock);
	/* never longer than the output's own length: a slow audio device (X360 Mobile's) must not slow the game down;
	 * what doesn't fit pushes the oldest out */
	{
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		long ns = (long)((uint64_t)n * 1000000000u / g_ports[port].freq);
		ts.tv_nsec += ns;
		while (ts.tv_nsec >= 1000000000L) {
			ts.tv_sec++;
			ts.tv_nsec -= 1000000000L;
		}
		while (g_ports[port].samples && g_ports[port].wr - g_ports[port].rd > 3u * n)
			if (pthread_cond_timedwait(&g_audio_room, &g_audio_lock, &ts))
				break;
		if (g_ports[port].wr - g_ports[port].rd + n > AUDIO_RING)
			g_ports[port].rd = g_ports[port].wr + n - AUDIO_RING;
	}
	if (buf && g_ports[port].samples && g_ports[port].wr - g_ports[port].rd + n <= AUDIO_RING &&
		gow_guest_range_valid(buf, n * ch * 2u)) {
		const uint8_t *src = G(buf);
		for (uint32_t i = 0; i < n; ++i) {
			uint32_t k = (g_ports[port].wr % AUDIO_RING) * 2u;
			const uint8_t *s = src + i * ch * 2u;
			int16_t a = (int16_t)(s[0] | s[1] << 8);
			int16_t b = ch == 2u ? (int16_t)(s[2] | s[3] << 8) : a;
			g_ports[port].ring[k] = a;
			g_ports[port].ring[k + 1] = b;
			g_ports[port].wr++;
		}
	}
	pthread_mutex_unlock(&g_audio_lock);
	RET(0);
}

const GowHleEntry gow_hle_ngs[] = {
	{"sceNgsVoiceDefGetMasterBuss", h_def_master},
	{"sceNgsVoiceDefGetReverbBuss", h_def_reverb},
	{"sceNgsVoiceDefGetCompressorBuss", h_def_compressor},
	{"sceNgsVoiceDefGetCompressorSideChainBuss", h_def_sidechain},
	{"sceNgsVoiceDefGetScreamVoice", h_def_scream_voice},
	{"sceNgsVoiceDefGetScreamAtrac", h_def_scream_atrac},
	{"sceNgsVoiceDefGetScreamAtrac9Voice", h_def_scream_atrac},
	{"sceNgsVoiceDefGetSimpleVoice", h_def_simple_voice},
	{"sceNgsSystemGetRequiredMemorySize", h_system_size},
	{"sceNgsSystemInit", h_system_init},
	{"sceNgsSystemRelease", h_ok},
	{"sceNgsSystemSetFlags", h_ok},
	{"sceNgsSystemUpdate", h_system_update},
	{"sceNgsRackGetRequiredMemorySize", h_rack_size},
	{"sceNgsRackInit", h_rack_init},
	{"sceNgsRackRelease", h_rack_release},
	{"sceNgsRackGetVoiceHandle", h_rack_get_voice},
	{"sceNgsVoiceInit", h_ok},
	{"sceNgsVoiceLockParams", h_voice_lock_params},
	{"sceNgsVoiceUnlockParams", h_ok},
	{"sceNgsVoiceSetParamsBlock", h_set_params_block},
	{"sceNgsVoicePlay", h_voice_play},
	{"sceNgsVoiceKeyOff", h_voice_key_off},
	{"sceNgsVoiceKill", h_voice_stop},
	{"sceNgsVoicePause", h_voice_pause},
	{"sceNgsVoiceResume", h_voice_resume},
	{"sceNgsVoiceGetStateData", h_voice_state},
	{"sceNgsVoiceGetInfo", h_voice_info},
	{"sceNgsVoiceBypassModule", h_ok},
	{"sceNgsVoiceSetModuleCallback", h_set_module_cb},
	{"sceNgsVoiceSetFinishedCallback", h_set_finished_cb},
	{"sceNgsAT9GetSectionDetails", h_at9_section},
	{"sceNgsVoicePatchSetVolumesMatrix", h_patch_matrix},
	{"sceNgsVoiceGetParamsOutOfRange", h_ok},
	{"sceNgsPatchCreateRouting", h_patch_create},
	{"sceNgsPatchRemoveRouting", h_patch_remove},
	{"sceNgsPatchGetInfo", h_patch_info},
	{"sceAudioOutOpenPort", h_audio_open_port},
	{"sceAudioOutReleasePort", h_audio_release_port},
	{"sceAudioOutSetVolume", h_audio_volume},
	{"sceAudioOutOutput", h_audio_output},
	{"sceAudioOutGetRestSample", h_audio_rest},
	{0, 0},
};
