/* Vita HLE: NGS (the audio voice system).
 *
 * The objects are real: racks, voices (each with a parameter buffer per module the game writes into), patches and
 * the bus definitions. Each sceNgsSystemUpdate renders one grain: every playing ATRAC9 voice (GoW's music and
 * sounds) is decoded (third_party/libatrac9), resampled to the system's rate and added, through its patches' volume
 * matrices, into the master bus, which sceNgsVoiceGetStateData hands the game to send to sceAudioOutOutput. Voices
 * move through their four buffers (loops, next buffer) and call the game back as on the Vita (buffer swapped or
 * looped, end of data, voice finished).
 *
 * The mix follows the game's routing: each voice's grain goes through its own modules (envelope, with its release
 * after a key off; distortion's dry gain; equalizer and filter biquads), then through each patch out of it, with that
 * patch's matrix, into the bus the patch names (reverb, compressor, master). The buses run once a grain, each after
 * every bus feeding it: the compressor and side chain pass through (the master compresses), the reverb bus runs a room from the game's I3DL2
 * parameters, the master goes through a look-ahead limiter. Until 2026-12 every patch of a voice went straight to the
 * master: reverb sends played as a second dry copy (sounds jumping by up to 6 dB from area to area), the envelopes'
 * fades were skipped and a key off cut a sound dead. The stages follow nativ's NGS (runtime/audio/ngs.c). */
#include "vita_runtime.h"

#include <math.h>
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
	uint32_t since, idle; /* updates since it was played; and since it ended with the game still holding it (voices_watch) */
	bool playing;
	bool fcb_due;  /* its finished callback found the queue full: made at the next update */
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
	/* the modules after the player (voice_stages): those the game bypassed, the envelope's place (point, ms into the
	 * segment, level) and its release after a key off, each biquad's delays per channel (the equalizer's four, the
	 * filter's) */
	uint8_t bypass[NGS_MODULES];
	bool releasing, released_out;
	int env_pt;
	float env_ms, env_level, rel_from, rel_ms;
	float bq[5][2][2];
	/* a bus (master, reverb, compressor, side chain): what reaches it this grain, a reverb's room, the limiter */
	float *acc;
	struct Reverb *rv;
	float lim_red, comp_env;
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
	uint32_t h, src, dst, input; /* the patch block (setup, then the matrix at +0x14), its source and destination */
} g_patches[MAX_PATCHES];
static uint32_t g_routing_gen; /* bumped when patches or voices change: the routes are rebuilt (routes_build) */
static uint32_t g_granularity = 512;
static float g_mix[2 * 1024]; /* the master bus, the last grain, limited */
#define NGS_RATE 48000.f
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
		if (v->kind <= 3u)
			v->acc = calloc(2 * 1024, sizeof(float));
	}
	g_routing_gen++;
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
		v->since = 0;
		v->paused = v->key_off = v->fcb_due = false;
		v->releasing = v->released_out = false;
		v->env_pt = 0;
		v->env_ms = v->env_level = 0.f;
		memset(v->bq, 0, sizeof v->bq);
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
		v->playing = v->paused = v->key_off = v->releasing = v->fcb_due = false;
	pthread_mutex_unlock(&g_lock);
	RET(NGS_OK);
}

/* the game keeps the voice taken until its finished callback comes (gow2 0x8116ad00..0x8116ad7a, callback 0x8116ced0);
 * without it every sound stopped this way kept its voice, until none was left (SCREAM's "Could not allocate voice") */
static int stage_module(const Voice *v, uint32_t id);
#define ENV_ID 0x5CE3u
static void h_voice_key_off(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Voice *v = voice(A0);
	/* with an envelope the voice plays on through its release and finishes when that has run out (voice_stages) */
	if (v && v->playing && !v->paused && v->kind >= 4u && stage_module(v, ENV_ID) >= 0) {
		if (!v->releasing) {
			v->releasing = true;
			v->rel_ms = 0.f;
			v->rel_from = v->env_level;
		}
	} else if (v)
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
			float f = g_mix[i] * 32767.f; /* (limited in h_system_update) */
			int32_t s16 = f > 32767.f ? 32767 : f < -32768.f ? -32768 : (int32_t)f;
			WR16(A2 + i * 2u, (uint16_t)s16);
		}
	} else if (v && ((at9_params(v, &m) && m == A1) || (player_params(v, &m) && m == A1)) && A3 >= 24u) {
		WR32(A2, v->byte_pos);
		WR32(A2 + 4, (uint32_t)v->cur_buf);
		/* the samples of every channel: SCREAM halves the count of a stereo voice (gow2 0x8116bd5e). Counted once, its
		 * music ran at half its speed for the game: the list of what plays next filled up ("SndStreamBufferLocationTracker
		 * full!") and the end of a piece, which starts the next one, came late or never */
		uint32_t ch = (uint32_t)(at9_params(v, 0) ? v->at9_channels : v->pl_channels) == 2u ? 2u : 1u;
		WR32(A2 + 8, (uint32_t)v->since_key_samples * ch);
		WR32(A2 + 12, (uint32_t)v->since_key_bytes);
		WR32(A2 + 16, (uint32_t)v->total_samples * ch);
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
	WR32(A1, v->playing ? 2u | (v->paused ? 0x20u : 0u) | (v->key_off || v->releasing ? 0x40u : 0u) : 1u);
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
			free(g_voices[k].acc);
			free(g_voices[k].rv);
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
		g_routing_gen++;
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
	g_routing_gen++;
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
			g_patches[i].dst = RD32(A0 + 0xC);
			g_patches[i].input = RD32(A0 + 0x10);
			break;
		}
	g_routing_gen++;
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
static uint32_t g_cb_lost;

static void queue_cb(uint32_t fn, const Voice *v, uint32_t module, uint32_t reason, uint32_t reason2, uint32_t ptr,
	uint32_t user)
{
	if (!fn)
		return;
	if (g_cb_n < 256u)
		g_cbs[g_cb_n++] = (Callback){fn, v->handle, v->rack, module, reason, reason2, ptr, user};
	else
		g_cb_lost++;
}

/* the voice's sound is over: the game gets its voice back in the finished callback. Lost (the queue full), the voice was
 * never free again: then it is made at the next update */
static void voice_finished(Voice *v)
{
	v->playing = v->paused = v->key_off = v->releasing = v->released_out = false;
	v->fcb_due = v->fcb && g_cb_n >= 256u;
	if (!v->fcb_due)
		queue_cb(v->fcb, v, 0, 0, 0, 0, v->fcb_user);
}

/* ---- the pt-BR dub's sound (tools/make_dub.py) ----
 * The fan dub comes from the PS2 discs (VAG / VPK); there's no ATRAC9 encoder, so each line is put in an .at9 of the
 * same shape (its config word, 4 frames of 256 samples a superframe) whose superframes hold IMA ADPCM instead: "GDB1",
 * then for each channel the predictor (s16), the step index (u8), a zero, 512 bytes of 4-bit codes (low nibble first)
 * for 1024 samples. The game streams them as it does its own. */
static const int16_t g_ima_steps[89] = {7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50,
	55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494,
	544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
	3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818,
	18500, 20350, 22385, 24623, 27086, 29794, 32767};
static const int8_t g_ima_index[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};

static bool dub_superframe(const uint8_t *src, uint32_t size, int channels, int16_t *pcm)
{
	if (src[0] != 'G' || src[1] != 'D' || src[2] != 'B' || src[3] != '1' || size < 4u + 516u * (uint32_t)channels)
		return false;
	for (int c = 0; c < channels; ++c) {
		const uint8_t *q = src + 4 + 516 * c;
		int pred = (int16_t)(q[0] | q[1] << 8), idx = q[2] > 88 ? 88 : q[2];
		for (int i = 0; i < 1024; ++i) {
			int code = (q[4 + (i >> 1)] >> ((i & 1) * 4)) & 15, step = g_ima_steps[idx];
			int diff = step >> 3;
			if (code & 1)
				diff += step >> 2;
			if (code & 2)
				diff += step >> 1;
			if (code & 4)
				diff += step;
			pred += code & 8 ? -diff : diff;
			pred = pred < -32768 ? -32768 : pred > 32767 ? 32767 : pred;
			idx += g_ima_index[code];
			idx = idx < 0 ? 0 : idx > 88 ? 88 : idx;
			pcm[i * channels + c] = (int16_t)pred;
		}
	}
	return true;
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
			if (v->at9_sf_frames * v->at9_frame_samples == 1024 &&
				dub_superframe(src, (uint32_t)v->at9_sf_size, v->at9_channels, v->pcm))
				frames = v->at9_sf_frames;
			else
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

/* one grain of an ATRAC9 voice into out (stereo) */
static void at9_render(Voice *v, float *out)
{
	uint32_t module = 0, p = at9_params(v, &module);
	if (!p)
		return;
	if (!v->at9_config) { /* (not decoded: over, or its voice was taken for good) */
		if (v->since > 8u)
			voice_finished(v);
		return;
	}
	float freq, scalar;
	uint32_t fb = RD32(p + 72), sb = RD32(p + 76);
	memcpy(&freq, &fb, 4);
	memcpy(&scalar, &sb, 4);
	if (!(freq > 100.f && freq < 200000.f))
		freq = 48000.f;
	if (!(scalar > 0.01f && scalar < 16.f))
		scalar = 1.f;
	uint32_t step = (uint32_t)(freq * scalar / 48000.f * 65536.f);
	for (uint32_t i = 0; i < g_granularity; ++i) {
		while (v->pcm_pos >= v->pcm_n) {
			if (!at9_decode(v, p, module)) {
				voice_finished(v);
				return;
			}
		}
		const int16_t *s = v->pcm + v->pcm_pos * v->at9_channels;
		float l = (float)s[0] * (1.f / 32768.f), r = v->at9_channels > 1 ? (float)s[1] * (1.f / 32768.f) : l;
		out[2u * i] = l;
		out[2u * i + 1u] = r;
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

/* one grain of a PCM player voice into out (stereo) */
static void player_render(Voice *v, float *out)
{
	uint32_t module = 0, p = player_params(v, &module);
	if (!p)
		return;
	float freq, scalar;
	uint32_t fb = RD32(p + 56), sb = RD32(p + 60);
	memcpy(&freq, &fb, 4);
	memcpy(&scalar, &sb, 4);
	if (!(freq > 100.f && freq < 200000.f))
		freq = 48000.f;
	if (!(scalar > 0.01f && scalar < 16.f))
		scalar = 1.f;
	uint32_t step = (uint32_t)(freq * scalar / 48000.f * 65536.f);
	int ch = v->pl_channels;
	for (uint32_t i = 0; i < g_granularity; ++i) {
		while (v->pcm_pos >= v->pcm_n) {
			if (!player_decode(v, p, module)) {
				voice_finished(v);
				return;
			}
		}
		const int16_t *smp = v->pcm + v->pcm_pos * ch;
		float l = (float)smp[0] * (1.f / 32768.f), r = ch > 1 ? (float)smp[1] * (1.f / 32768.f) : l;
		out[2u * i] = l;
		out[2u * i + 1u] = r;
		v->phase += step;
		v->pcm_pos += (int)(v->phase >> 16);
		v->phase &= 0xFFFFu;
	}
	v->since_key_samples += (int32_t)g_granularity;
	v->total_samples += (int32_t)g_granularity;
}

/* ---- the voices' modules after the player (layouts as Vita3K's headers give them):
 *   envelope {desc; 4 x {u32 ms to the next point, f32 amplitude, u32 curve (0 linear, 1 curved)}; u32 release ms;
 *             u32 points; u32 loop start; s32 loop end (-1 none)}
 *   distortion {desc; f32 a, b, clip, gate, wet gain, dry gain}
 *   equalizer {desc; 4 x {u32 mode, f32 frequency, f32 resonance, f32 gain}}, filter {desc; one of them} */
#define DIST_ID 0x5CE2u
#define EQ_ID 0x5CECu
#define FILT_ID 0x5CE4u
#define REVERB_ID 0x5CE7u

static float rdf(uint32_t a)
{
	uint32_t w = RD32(a);
	float f;
	memcpy(&f, &w, 4);
	return f;
}

/* the module carrying parameter block `id` (its low half), not bypassed; -1 if none */
static int stage_module(const Voice *v, uint32_t id)
{
	for (uint32_t m = 1; m < NGS_MODULES; ++m)
		if ((RD32(v->params + m * NGS_PARAM_BYTES) & 0xFFFFu) == id && !v->bypass[m])
			return (int)m;
	return -1;
}

/* sceNgsVoiceBypassModule(voice, module, flag) */
static void h_voice_bypass(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Voice *v = voice(A0);
	if (v && A1 < NGS_MODULES)
		v->bypass[A1] = A2 != 0u;
	pthread_mutex_unlock(&g_lock);
	RET(v ? NGS_OK : NGS_ERROR_INVALID_ARG);
}

static float curve(float t, uint32_t type)
{
	return type == 1u ? 0.5f - 0.5f * cosf(3.14159265f * t) : t; /* curved: an S ease */
}

/* the envelope's level after `ms` more milliseconds; its release once keyed off */
static float env_advance(Voice *v, uint32_t pp, float ms)
{
	uint32_t n = RD32(pp + 8 + 52);
	n = n < 1u ? 1u : n > 4u ? 4u : n;
	int32_t loop_start = (int32_t)RD32(pp + 8 + 56), loop_end = (int32_t)RD32(pp + 8 + 60);
#define EP_MS(i) RD32(pp + 8u + 12u * (uint32_t)(i))
#define EP_AMP(i) rdf(pp + 8u + 12u * (uint32_t)(i) + 4u)
#define EP_CURVE(i) RD32(pp + 8u + 12u * (uint32_t)(i) + 8u)
	if (v->releasing) {
		float rel = (float)RD32(pp + 8 + 48);
		v->rel_ms += ms;
		if (!(rel > 0.f) || v->rel_ms >= rel) {
			v->released_out = true;
			return v->env_level = 0.f;
		}
		return v->env_level = v->rel_from * (1.f - curve(v->rel_ms / rel, EP_CURVE(n - 1u)));
	}
	v->env_ms += ms;
	for (int guard = 0; guard < 8; ++guard) {
		int i = v->env_pt;
		if (i >= (int)n - 1) { /* the last point: hold, or loop back */
			if (loop_end >= 0 && loop_start >= 0 && loop_start < loop_end && loop_end < (int)n) {
				v->env_pt = loop_start;
				continue;
			}
			return v->env_level = EP_AMP(n - 1u);
		}
		float seg = (float)EP_MS(i);
		if (v->env_ms < seg)
			return v->env_level = EP_AMP(i) + (EP_AMP(i + 1) - EP_AMP(i)) * curve(v->env_ms / seg, EP_CURVE(i));
		v->env_ms -= seg;
		v->env_pt = i + 1;
		if (loop_end >= 0 && v->env_pt > loop_end && loop_start >= 0 && loop_start < loop_end)
			v->env_pt = loop_start;
	}
	return v->env_level = EP_AMP(v->env_pt < (int)n ? v->env_pt : (int)n - 1);
#undef EP_MS
#undef EP_AMP
#undef EP_CURVE
}

typedef struct {
	float b0, b1, b2, a1, a2;
	bool on;
} Biquad;

/* SceNgsParamFilterMode to RBJ cookbook coefficients; resonance as Q, gain (peak, shelves) in dB. A low-pass at or
 * above 0.45 of the rate, or a mode it can't be, is off. */
static Biquad biquad_of(uint32_t mode, float freq, float res, float gain_db)
{
	Biquad q = {0};
	const float fs = NGS_RATE;
	if (!mode || !(freq > 0.f) || freq >= 0.49f * fs)
		return q;
	if ((mode == 1u || mode == 12u || mode == 9u) && freq >= 0.45f * fs)
		return q;
	float Q = res > 0.1f ? (res < 30.f ? res : 30.f) : 0.1f, w0 = 2.f * 3.14159265f * freq / fs, cw = cosf(w0),
	      sw = sinf(w0), al = sw / (2.f * Q);
	float A = powf(10.f, (gain_db > -60.f && gain_db < 60.f ? gain_db : 0.f) / 40.f);
	float b0, b1, b2, a0, a1, a2;
	switch (mode) {
	case 1: case 12: b0 = (1 - cw) / 2; b1 = 1 - cw; b2 = b0; a0 = 1 + al; a1 = -2 * cw; a2 = 1 - al; break;
	case 2: b0 = (1 + cw) / 2; b1 = -(1 + cw); b2 = b0; a0 = 1 + al; a1 = -2 * cw; a2 = 1 - al; break;
	case 3: b0 = Q * al; b1 = 0; b2 = -Q * al; a0 = 1 + al; a1 = -2 * cw; a2 = 1 - al; break;
	case 4: b0 = al; b1 = 0; b2 = -al; a0 = 1 + al; a1 = -2 * cw; a2 = 1 - al; break;
	case 5: b0 = 1; b1 = -2 * cw; b2 = 1; a0 = 1 + al; a1 = -2 * cw; a2 = 1 - al; break;
	case 6: b0 = 1 + al * A; b1 = -2 * cw; b2 = 1 - al * A; a0 = 1 + al / A; a1 = -2 * cw; a2 = 1 - al / A; break;
	case 7: case 8: { /* high shelf, low shelf */
		float sq = 2 * sqrtf(A) * al, sg = mode == 7u ? 1.f : -1.f;
		b0 = A * ((A + 1) + sg * (A - 1) * cw + sq);
		b1 = -2 * sg * A * ((A - 1) + sg * (A + 1) * cw);
		b2 = A * ((A + 1) + sg * (A - 1) * cw - sq);
		a0 = (A + 1) - sg * (A - 1) * cw + sq;
		a1 = 2 * sg * ((A - 1) - sg * (A + 1) * cw);
		a2 = (A + 1) - sg * (A - 1) * cw - sq;
		break;
	}
	case 9: case 10: { /* one-pole low-pass, high-pass */
		float k = expf(-w0);
		a0 = 1; a1 = -k; a2 = 0; b2 = 0;
		if (mode == 9u) { b0 = 1 - k; b1 = 0; } else { b0 = (1 + k) / 2; b1 = -(1 + k) / 2; }
		break;
	}
	case 11: b0 = 1 - al; b1 = -2 * cw; b2 = 1 + al; a0 = 1 + al; a1 = -2 * cw; a2 = 1 - al; break;
	default: return q;
	}
	q.b0 = b0 / a0; q.b1 = b1 / a0; q.b2 = b2 / a0; q.a1 = a1 / a0; q.a2 = a2 / a0;
	q.on = true;
	return q;
}

static void biquad_run(const Biquad *q, float st[2][2], float *buf, uint32_t gn)
{
	for (int ch = 0; ch < 2; ++ch) {
		float z1 = st[ch][0], z2 = st[ch][1];
		for (uint32_t f = 0; f < gn; ++f) { /* transposed direct form II */
			float x = buf[2 * f + ch], y = q->b0 * x + z1;
			z1 = q->b1 * x - q->a1 * y + z2;
			z2 = q->b2 * x - q->a2 * y;
			buf[2 * f + ch] = y;
		}
		st[ch][0] = fabsf(z1) < 1e-20f ? 0.f : z1; /* (no denormal tails) */
		st[ch][1] = fabsf(z2) < 1e-20f ? 0.f : z2;
	}
}

static void filter_stage(Voice *v, uint32_t f, int k, float *buf, uint32_t gn)
{
	Biquad q = biquad_of(RD32(f), rdf(f + 4), rdf(f + 8), rdf(f + 12));
	if (q.on)
		biquad_run(&q, v->bq[k], buf, gn);
	else
		memset(v->bq[k], 0, sizeof v->bq[k]);
}

static void voice_stages(Voice *v, float *buf, uint32_t gn)
{
	int m = stage_module(v, ENV_ID);
	if (m >= 0) {
		/* the level every 8 samples, a ramp between */
		uint32_t pp = v->params + (uint32_t)m * NGS_PARAM_BYTES;
		const float step = 8000.f / NGS_RATE;
		float g0 = v->env_level;
		for (uint32_t f = 0; f < gn; f += 8) {
			float g1 = env_advance(v, pp, step), d = (g1 - g0) * 0.125f;
			for (uint32_t k = f; k < f + 8 && k < gn; ++k) {
				g0 += d;
				buf[2 * k] *= g0;
				buf[2 * k + 1] *= g0;
			}
			g0 = g1;
			if (v->released_out) {
				for (uint32_t k = f + 8; k < gn; ++k)
					buf[2 * k] = buf[2 * k + 1] = 0.f;
				break;
			}
		}
	} else if (v->releasing)
		v->released_out = true; /* no envelope: the release is instant */
	if ((m = stage_module(v, DIST_ID)) >= 0) {
		/* the distortion isn't modelled: its dry gain passes, or its wet gain when that is the louder */
		uint32_t p = v->params + (uint32_t)m * NGS_PARAM_BYTES;
		float wet = rdf(p + 8 + 16), dry = rdf(p + 8 + 20);
		float g = wet == wet && wet > dry ? wet : dry;
		if (g == g && g >= 0.f && g < 4.f && g != 1.f)
			for (uint32_t k = 0; k < 2 * gn; ++k)
				buf[k] *= g;
	}
	if ((m = stage_module(v, EQ_ID)) >= 0)
		for (int k = 0; k < 4; ++k)
			filter_stage(v, v->params + (uint32_t)m * NGS_PARAM_BYTES + 8u + 16u * (uint32_t)k, k, buf, gn);
	if ((m = stage_module(v, FILT_ID)) >= 0)
		filter_stage(v, v->params + (uint32_t)m * NGS_PARAM_BYTES + 8u, 4, buf, gn);
}

/* ---- the reverb bus: a Freeverb-style room (four damped feedback combs into two allpasses per channel, the right
 * channel's delays offset) with early reflections, set from the game's SceNgsReverbParams (I3DL2: levels in mB, times
 * in s): the dry send at DryMB, the late reverb at Room + Reverb normalised to its input's energy, RT60 Decay_time */
#define RV_COMBS 4
#define RV_ER_LEN 16384
#define RV_ER_TAPS 12
static const int rv_comb_len[RV_COMBS] = {1215, 1293, 1390, 1476}, rv_ap_len[2] = {605, 480}, rv_spread = 23;
typedef struct Reverb {
	float comb[2][RV_COMBS][1500], filt[2][RV_COMBS];
	int ci[2][RV_COMBS];
	float ap[2][2][640];
	int ai[2][2];
	float er[2][RV_ER_LEN];
	int ei;
	float erap[2][2][160];
	int erai[2][2];
} Reverb;
typedef struct {
	float dry, wet_in, damp, fb[RV_COMBS], er_gain;
	int er_delay;
} ReverbSet;
static const int rv_er_tap[2][RV_ER_TAPS] = {{0, 89, 197, 263, 379, 461, 587, 683, 811, 947, 1103, 1289},
	{41, 131, 229, 317, 421, 523, 641, 757, 877, 1009, 1171, 1361}};
static const signed char rv_er_sign[2][RV_ER_TAPS] = {{1, -1, 1, 1, -1, 1, -1, -1, 1, -1, 1, -1},
	{-1, 1, 1, -1, 1, -1, -1, 1, -1, 1, 1, -1}};
static const int rv_er_ap[2][2] = {{142, 107}, {151, 113}};
static float rv_er_g[2][RV_ER_TAPS];

static float mb_gain(float mb)
{
	if (!(mb > -10000.f))
		return 0.f;
	return powf(10.f, (mb > 2000.f ? 2000.f : mb) / 2000.f);
}

static int reverb_module(const Voice *v)
{
	for (uint32_t m = 0; m < NGS_MODULES; ++m)
		if ((RD32(v->params + m * NGS_PARAM_BYTES) & 0xFFFFu) == REVERB_ID)
			return (int)m;
	return -1;
}

static void reverb_settings(const Voice *v, ReverbSet *s)
{
	float dry_mb = -1204.1f, level_mb = -2000.f, rt60 = 1.1f, hf_ratio = 1.f, er_mb = -10000.f, er_delay = 0.f;
	int m = reverb_module(v);
	if (m >= 0) {
		uint32_t p = v->params + (uint32_t)m * NGS_PARAM_BYTES;
		float room = rdf(p + 8), decay = rdf(p + 16), ratio = rdf(p + 20), refl = rdf(p + 24), refl_delay = rdf(p + 28),
		      reverb = rdf(p + 32), dry = rdf(p + 72);
		if (room == room && reverb == reverb)
			level_mb = room + reverb;
		if (refl > 0.f) /* (no louder than the room, no later than 40 ms: no slapback) */
			refl = 0.f;
		if (room == room && refl == refl)
			er_mb = room + refl;
		if (refl_delay >= 0.f && refl_delay <= 0.3f)
			er_delay = refl_delay < 0.04f ? refl_delay : 0.04f;
		if (decay > 0.1f && decay < 20.f)
			rt60 = decay;
		if (ratio > 0.f && ratio < 10.f)
			hf_ratio = ratio;
		if (dry == dry && dry <= 2000.f)
			dry_mb = dry;
		/* each preset the game sets, once */
		static uint32_t seen[16];
		uint32_t sig = RD32(p + 8) * 31u ^ RD32(p + 32) * 7u ^ RD32(p + 72) ^ RD32(p + 16) * 3u;
		int k = 0;
		while (k < 16 && seen[k] && seen[k] != (sig ? sig : 1u))
			++k;
		if (k < 16 && !seen[k]) {
			seen[k] = sig ? sig : 1u;
			xsdk_log_write("vita: NGS: reverb room %.0f mB, reverb %.0f, reflections %.0f, decay %.2f s, dry %.0f mB",
				(double)room, (double)reverb, (double)refl, (double)decay, (double)dry);
		}
	}
	s->dry = mb_gain(dry_mb);
	s->wet_in = mb_gain(level_mb);
	s->er_gain = mb_gain(er_mb);
	if (s->er_gain > 1.f)
		s->er_gain = 1.f;
	s->er_delay = (int)(er_delay * NGS_RATE);
	s->damp = hf_ratio < 1.f ? 1.f - hf_ratio : 0.f;
	if (s->damp > 0.9f)
		s->damp = 0.9f;
	float e = 0.f;
	for (int k = 0; k < RV_COMBS; ++k) {
		s->fb[k] = powf(10.f, -3.f * (float)rv_comb_len[k] / (rt60 * NGS_RATE)); /* -60 dB after rt60 */
		e += 1.f / (1.f - s->fb[k] * s->fb[k]);
	}
	s->wet_in /= sqrtf(e); /* the comb bank's energy gain divided out */
	const float ap = 7.f / 3.f, energy = s->wet_in * s->wet_in * e * ap * ap;
	if (energy > 1.f) /* the tail never carries more energy than its input */
		s->wet_in /= sqrtf(energy);
}

static void reverb_run(Reverb *r, const ReverbSet *s, const float *in, float *out, uint32_t gn)
{
	const float damp = s->damp, dry = s->dry, win = s->wet_in;
	if (!rv_er_g[0][0])
		for (int ch = 0; ch < 2; ++ch) { /* the taps' gains: fading 1.5 dB a tap, unit energy */
			float e = 0.f;
			for (int t = 0; t < RV_ER_TAPS; ++t) {
				rv_er_g[ch][t] = rv_er_sign[ch][t] * powf(10.f, -0.075f * (float)t);
				e += rv_er_g[ch][t] * rv_er_g[ch][t];
			}
			for (int t = 0; t < RV_ER_TAPS; ++t)
				rv_er_g[ch][t] /= sqrtf(e);
		}
	for (uint32_t f = 0; f < gn; ++f) {
		float x = (in[2 * f] + in[2 * f + 1]) * 0.5f * win, er[2] = {0.f, 0.f};
		if (s->er_gain > 0.f) {
			for (int ch = 0; ch < 2; ++ch) {
				r->er[ch][r->ei] = in[2 * f + ch];
				float acc = 0.f;
				for (int t = 0; t < RV_ER_TAPS; ++t) {
					int d = s->er_delay + rv_er_tap[ch][t];
					acc += rv_er_g[ch][t] * r->er[ch][(r->ei - d) & (RV_ER_LEN - 1)];
				}
				for (int k = 0; k < 2; ++k) {
					float *b = r->erap[ch][k];
					int i = r->erai[ch][k];
					float dl = b[i], w = acc + 0.6f * dl;
					acc = dl - 0.6f * w;
					b[i] = w;
					r->erai[ch][k] = i + 1 < rv_er_ap[ch][k] ? i + 1 : 0;
				}
				er[ch] = acc * s->er_gain;
			}
			r->ei = (r->ei + 1) & (RV_ER_LEN - 1);
		}
		for (int ch = 0; ch < 2; ++ch) {
			float acc = 0.f;
			for (int k = 0; k < RV_COMBS; ++k) {
				int len = rv_comb_len[k] + (ch ? rv_spread : 0), i = r->ci[ch][k];
				float *b = r->comb[ch][k], y = b[i];
				r->filt[ch][k] = y * (1.f - damp) + r->filt[ch][k] * damp;
				b[i] = x + r->filt[ch][k] * s->fb[k];
				r->ci[ch][k] = i + 1 < len ? i + 1 : 0;
				acc += y;
			}
			for (int k = 0; k < 2; ++k) {
				int len = rv_ap_len[k] + (ch ? rv_spread : 0), i = r->ai[ch][k];
				float *b = r->ap[ch][k], y = b[i], o = y - acc;
				b[i] = acc + y * 0.5f;
				r->ai[ch][k] = i + 1 < len ? i + 1 : 0;
				acc = o;
			}
			out[2 * f + ch] = acc + in[2 * f + ch] * dry + er[ch];
		}
	}
	for (int ch = 0; ch < 2; ++ch) /* (no denormals in the feedback) */
		for (int k = 0; k < RV_COMBS; ++k)
			if (fabsf(r->filt[ch][k]) < 1e-20f)
				r->filt[ch][k] = 0.f;
}

/* ---- the routes: every patch whose destination is a bus, by voice index, rebuilt when patches or voices change.
 * A side chain's key input (input > 0) only steers its (unmodelled) gain: no audio through it. */
typedef struct {
	uint32_t h;
	uint16_t src, dst;
} Route;
static Route g_routes[MAX_PATCHES];
static unsigned g_route_n;
static uint32_t g_routes_built = ~0u;

static void routes_build(void)
{
	g_route_n = 0;
	for (unsigned i = 0; i < MAX_PATCHES; ++i) {
		if (!g_patches[i].h)
			continue;
		Voice *s = voice(g_patches[i].src), *d = voice(g_patches[i].dst);
		if (!s || !d || s == d || !d->acc || (d->kind == 3u && g_patches[i].input > 0u))
			continue;
		g_routes[g_route_n++] = (Route){g_patches[i].h, (uint16_t)(s - g_voices), (uint16_t)(d - g_voices)};
	}
	g_routes_built = g_routing_gen;
	/* what the game wires, once per new kind of link */
	static uint32_t seen[32];
	for (unsigned r = 0; r < g_route_n; ++r) {
		uint32_t key = 1u + g_voices[g_routes[r].src].kind * 16u + g_voices[g_routes[r].dst].kind;
		int k = 0;
		while (k < 32 && seen[k] && seen[k] != key)
			++k;
		if (k < 32 && !seen[k]) {
			seen[k] = key;
			xsdk_log_write("vita: NGS: route kind %u -> kind %u", (unsigned)g_voices[g_routes[r].src].kind,
				(unsigned)g_voices[g_routes[r].dst].kind);
		}
	}
}

/* a voice's grain through every route out of it, with the patch's matrix (left out to L, R; right out to L, R) */
static void route(const Voice *v, const float *out, uint32_t gn)
{
	uint16_t vi = (uint16_t)(v - g_voices);
	for (unsigned r = 0; r < g_route_n; ++r) {
		if (g_routes[r].src != vi)
			continue;
		float m[4];
		for (uint32_t k = 0; k < 4; ++k) {
			m[k] = rdf(g_routes[r].h + 0x14 + 4u * k);
			if (!(m[k] >= -4.f && m[k] <= 4.f))
				m[k] = 0.f;
		}
		if (m[0] == 0.f && m[1] == 0.f && m[2] == 0.f && m[3] == 0.f)
			continue;
		float *acc = g_voices[g_routes[r].dst].acc;
		for (uint32_t f = 0; f < gn; ++f) {
			float l = out[2 * f], rr = out[2 * f + 1];
			acc[2 * f] += l * m[0] + rr * m[2];
			acc[2 * f + 1] += l * m[1] + rr * m[3];
		}
	}
}

/* the master's limiter before the s16 output: peaks over -1 dBFS turned down instead of clipped. The gain follows what
 * the next 1 ms of the grain needs (look-ahead inside it), falls fast, recovers over 80 ms; what is still over the
 * ceiling bends into it softly */
static uint32_t g_lim_frames, g_lim_total;
static float g_peak;
static void master_limit(Voice *v, float *acc, uint32_t gn)
{
	const float ceil = 0.891f;
	const int la = 48;
	const float att = 1.f - expf(-4.f / (float)la), rel = 1.f - expf(-1.f / (0.08f * NGS_RATE));
	static float need[1024];
	for (uint32_t k = 0; k < gn; ++k) {
		float p = fmaxf(fabsf(acc[2 * k]), fabsf(acc[2 * k + 1]));
		need[k] = p > ceil ? ceil / p : 1.f;
		if (p > g_peak)
			g_peak = p;
	}
	float g = 1.f - v->lim_red;
	for (uint32_t k = 0; k < gn; ++k) {
		float t = need[k];
		for (uint32_t j = k + 1; j < gn && j < k + (uint32_t)la; ++j)
			if (need[j] < t)
				t = need[j];
		g += (t < g ? att : rel) * (t - g);
		g_lim_frames += g < 0.944f;
		for (int ch = 0; ch < 2; ++ch) {
			float y = acc[2 * k + ch] * g, m = fabsf(y);
			if (m > ceil)
				y = copysignf(ceil + (1.f - ceil) * tanhf((m - ceil) / (1.f - ceil)), y);
			acc[2 * k + ch] = y;
		}
	}
	g_lim_total += gn;
	v->lim_red = 1.f - g;
}

/* the compression the game's compressor bus would give (it sets none of its parameters: the console's defaults
 * unknown), on the master after every patch's gain: above -6 dBFS 4:1, its level followed from the louder channel's
 * peak with a 5 ms attack and a 250 ms release, the gain moved every 8 samples. Without it fights with many enemies
 * peaked 4 dB over full scale and the limiter took them down hard (up to 40% of the time on the console, 7b6fcfc;
 * compressing the compressor bus itself left that at 36%: its patch to the master adds gain) */
static void compress(Voice *v, float *acc, uint32_t gn)
{
	const float thr = 0.5f, slope = 1.f - 1.f / 4.f;
	const float att = 1.f - expf(-8.f / (0.005f * NGS_RATE)), rel = 1.f - expf(-8.f / (0.250f * NGS_RATE));
	float env = v->comp_env, g0 = env > thr ? powf(thr / env, slope) : 1.f;
	for (uint32_t f = 0; f < gn; f += 8) {
		float p = 0.f;
		for (uint32_t k = f; k < f + 8 && k < gn; ++k)
			p = fmaxf(p, fmaxf(fabsf(acc[2 * k]), fabsf(acc[2 * k + 1])));
		env += (p > env ? att : rel) * (p - env);
		float g1 = env > thr ? powf(thr / env, slope) : 1.f, d = (g1 - g0) * 0.125f;
		for (uint32_t k = f; k < f + 8 && k < gn; ++k) {
			g0 += d;
			acc[2 * k] *= g0;
			acc[2 * k + 1] *= g0;
		}
		g0 = g1;
	}
	v->comp_env = env < 1e-6f ? 0.f : env;
}

/* sceNgsSystemUpdate(system): one grain of every playing voice through its modules and routes, the buses in order,
 * then the callbacks */
/* the voices each rack has in use, for the log: SCREAM ran out of them on the console (21 December, before the return to
 * Rhodes: 55 streams and 917 effects not played). A voice the game still holds (its object's byte +0x4b, which the
 * finished callback clears: gow2 0x8116ced0) while nothing plays on it is one it never got back. When a rack is full,
 * what is on each voice */
static bool held(const Voice *v)
{
	return v->kind >= 4u && v->fcb && v->fcb_user && gow_guest_range_valid(v->fcb_user, 0x50u) && RD8(v->fcb_user + 0x4bu);
}
static void voices_watch(void)
{
	static uint32_t upd, most[MAX_RACKS], dumps, quiet;
	for (unsigned i = 0; i < g_voice_count; ++i) {
		Voice *v = &g_voices[i];
		v->since++;
		v->idle = !v->playing && held(v) ? v->idle + 1u : 0u;
	}
	if (quiet)
		quiet--;
	for (unsigned k = 0; k < g_rack_count; ++k) {
		const Rack *r = &g_racks[k];
		uint32_t used = 0, sound = 0;
		for (uint32_t i = r->first_voice; i < r->first_voice + r->voice_count && i < g_voice_count; ++i) {
			sound += g_voices[i].kind >= 4u;
			used += g_voices[i].playing || g_voices[i].idle;
		}
		if (used > most[k])
			most[k] = used;
		if (sound && used == r->voice_count && !quiet && dumps < 12u) {
			dumps++;
			quiet = 2000u;
			xsdk_log_write("vita: NGS: every voice of rack %u in use (%u):", k, (unsigned)used);
			for (uint32_t i = r->first_voice; i < r->first_voice + r->voice_count; ++i) {
				const Voice *v = &g_voices[i];
				uint32_t at = at9_params(v, 0), pl = player_params(v, 0);
				xsdk_log_write("vita: NGS:   %u: %s%s%s%s %.1f s, %s loops %d buffer %d at %u of %u, level %.2f", (unsigned)(i - r->first_voice),
					v->playing ? "plays" : "ENDED, HELD", v->paused ? " paused" : "", v->releasing ? " releasing" : "",
					v->key_off ? " key off" : "", (double)((float)v->since * (float)g_granularity / NGS_RATE),
					at ? "at9" : pl ? "pcm" : "none", v->loops_left, v->cur_buf, (unsigned)v->byte_pos,
					(unsigned)(at ? RD32(AT9_BUF(at, v->cur_buf & 3) + 4) : pl ? RD32(PL_BUF(pl, v->cur_buf & 3) + 4) : 0u),
					(double)v->env_level);
			}
		}
	}
	if (++upd % 2800u) /* (30 s) */
		return;
	char line[300];
	int n = snprintf(line, sizeof line, "vita: NGS: voices, the most in use:");
	for (unsigned k = 0; k < g_rack_count && n < 200; ++k)
		if (g_racks[k].first_voice < g_voice_count && g_voices[g_racks[k].first_voice].kind >= 4u) {
			n += snprintf(line + n, sizeof line - (size_t)n, " %u of %u,", (unsigned)most[k], (unsigned)g_racks[k].voice_count);
			most[k] = 0;
		}
	uint32_t ended = 0;
	for (unsigned i = 0; i < g_voice_count; ++i)
		ended += g_voices[i].idle > 100u;
	snprintf(line + n, sizeof line - (size_t)n, " ended but held %u, callbacks lost %u", (unsigned)ended, (unsigned)g_cb_lost);
	xsdk_log_write("%s", line);
}

/* SCREAM found no voice ("Could not allocate voice", said by the game): its own table, at most four times. God of War II's
 * (0x811654f4..): the free voices of each of the six kinds at 0x8167CCC4; the channels, 0x68 bytes each, at *0x812E070C,
 * *0x8167CCA8 of them: +9 priority, +0xB kind, +0x10 state (0 free, 1 plays), +0x28 the sound's handler, +0x60 the voice */
void gow_hle_audio_no_voice(void);
void gow_hle_audio_no_voice(void)
{
	static unsigned said;
	static uint32_t last;
	uint32_t now = (uint32_t)(gow_hle_now_us() / 1000000u);
	if (said >= 4u || (said && now - last < 20u) || strcmp(gow_vita_program(), "gow2"))
		return;
	said++;
	last = now;
	uint32_t tab = RD32(0x812E070Cu), n = RD32(0x8167CCA8u);
	xsdk_log_write("vita: NGS: SCREAM has no voice: free by kind %u %u %u %u %u %u, %u channels", (unsigned)RD32(0x8167CCC4u),
		(unsigned)RD32(0x8167CCC8u), (unsigned)RD32(0x8167CCCCu), (unsigned)RD32(0x8167CCD0u), (unsigned)RD32(0x8167CCD4u),
		(unsigned)RD32(0x8167CCD8u), (unsigned)n);
	if (n > 256u || !gow_guest_range_valid(tab, n * 0x68u))
		return;
	char line[240];
	int len = 0;
	for (uint32_t i = 0; i < n; ++i) {
		uint32_t e = tab + i * 0x68u, state = RD32(e + 0x10u), vo = RD32(e + 0x60u);
		if (state)
			len += snprintf(line + len, sizeof line - (size_t)len, " %u:%u/k%d/p%d/%08X%s", (unsigned)i, (unsigned)state,
				(int8_t)RD8(e + 0xBu), (int8_t)RD8(e + 9u), (unsigned)RD32(e + 0x28u),
				gow_guest_range_valid(vo, 0x50u) && RD8(vo + 0x4Bu) ? "" : "/ended");
		if (len > 190 || (i + 1u == n && len)) {
			xsdk_log_write("vita: NGS:  %s", line);
			len = 0;
		}
	}
}

static void h_system_update(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	voices_watch();
	uint32_t gn = g_granularity;
	static float tmp[2 * 1024], rvout[2 * 1024];
	memset(g_mix, 0, sizeof g_mix);
	g_cb_n = 0;
	if (g_routes_built != g_routing_gen)
		routes_build();
	for (unsigned i = 0; i < g_voice_count; ++i)
		if (g_voices[i].acc)
			memset(g_voices[i].acc, 0, sizeof(float) * 2u * gn);
	for (unsigned i = 0; i < g_voice_count; ++i) {
		Voice *v = &g_voices[i];
		if (v->key_off) {
			voice_finished(v);
			continue;
		}
		if (v->fcb_due && !v->playing) {
			voice_finished(v);
			continue;
		}
		if (!v->playing || v->paused)
			continue;
		v->updates++;
		if (v->kind <= 3u)
			continue;
		memset(tmp, 0, sizeof(float) * 2u * gn);
		if (at9_params(v, 0))
			at9_render(v, tmp);
		else if (player_params(v, 0))
			player_render(v, tmp);
		else { /* nothing to play: over (it stayed taken, not even a key off with an envelope ended it) */
			if (v->since > 8u)
				voice_finished(v);
			continue;
		}
		voice_stages(v, tmp, gn);
		route(v, tmp, gn);
		if (v->released_out) { /* keyed off and its release has run out: finished */
			if (v->playing)
				voice_finished(v);
			v->releasing = v->released_out = false;
		}
	}
	/* the buses, each once and after every bus feeding it (a loop between buses is cut in array order) */
	unsigned bus[64], nb = 0;
	bool done[64] = {0};
	for (unsigned i = 0; i < g_voice_count && nb < 64; ++i)
		if (g_voices[i].acc && g_voices[i].kind != 0u)
			bus[nb++] = i;
	for (unsigned left = nb, cycle = 0; left > 0;) {
		bool progressed = false;
		for (unsigned b = 0; b < nb; ++b) {
			if (done[b])
				continue;
			bool wait = false;
			for (unsigned r = 0; r < g_route_n && !wait && !cycle; ++r)
				if (g_routes[r].dst == bus[b])
					for (unsigned a = 0; a < nb; ++a)
						if (!done[a] && a != b && bus[a] == g_routes[r].src)
							wait = true;
			if (wait)
				continue;
			Voice *v = &g_voices[bus[b]];
			int rm = v->kind == 1u ? reverb_module(v) : -1;
			if (v->kind == 1u && !(rm >= 0 && v->bypass[rm]) && (rm >= 0 || !v->bypass[1])) {
				if (!v->rv)
					v->rv = calloc(1, sizeof *v->rv);
				if (v->rv) {
					ReverbSet rs;
					reverb_settings(v, &rs);
					reverb_run(v->rv, &rs, v->acc, rvout, gn);
					route(v, rvout, gn);
				}
			} else {
				if (v->rv) /* (bypassed: its tail cleared, nothing stale when it comes back) */
					memset(v->rv, 0, sizeof *v->rv);
				route(v, v->acc, gn);
			}
			done[b] = true;
			left--;
			progressed = true;
		}
		if (!progressed)
			cycle = 1;
	}
	for (unsigned i = 0; i < g_voice_count; ++i) {
		Voice *v = &g_voices[i];
		if (v->kind != 0u || !v->acc)
			continue;
		compress(v, v->acc, gn);
		master_limit(v, v->acc, gn);
		for (uint32_t k = 0; k < 2u * gn; ++k)
			g_mix[k] += v->acc[k];
	}
	/* the mix's loudness now and then: the peak before the limiter, the share of it the limiter turned down */
	static uint32_t upd, said;
	if (++upd % 1000u == 0u && said < 60u && g_lim_total) {
		said++;
		xsdk_log_write("vita: NGS: master peak %.2f, limited %u%% of the time, %u routes", (double)g_peak,
			(unsigned)(g_lim_frames * 100ull / g_lim_total), g_route_n);
		g_peak = 0.f;
		g_lim_frames = g_lim_total = 0;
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

/* before the title ends: the sound's callback taken out of the console's audio (it went on calling into a title gone) */
void gow_hle_audio_stop(void)
{
#ifdef GOW_AUDIO_MIXER
	if (!g_mixer)
		return;
	xsdk_audio_close();
	xsdk_thread_sleep(20); /* (the mixer's thread out of its last frame) */
#endif
}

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

/* ---- the pt-BR dub of the movies (tools/make_dub.py movies) ----
 * Bink plays a movie's sound through an audio port of its own, opened after the movie (movie.c gow_movie_open, which
 * arms pt-BR/movies_dub/<game>/.../<name>.gdb in pt-BR when there is one). That port's output is replaced with the dub's
 * (the PS2 movie's sound: "GDBM", u32 rate, channels, frames, then superframes as dub_superframe's), so Bink keeps the
 * movie in step with it as with its own. Past its end, silence. Under g_audio_lock. */
static struct {
	FILE *f;
	bool armed;
	int port; /* -1 none */
	uint32_t channels, frames, done;
	int16_t pcm[1024 * 2];
	uint32_t pcm_n, pcm_pos;
	uint8_t sf[4 + 516 * 2];
} g_mdub = {.port = -1};

static void mdub_close_locked(void)
{
	if (g_mdub.f)
		fclose(g_mdub.f);
	g_mdub.f = 0;
	g_mdub.armed = false;
	g_mdub.port = -1;
}

void gow_movie_dub_open(const char *path)
{
	FILE *f = fopen(path, "rb");
	uint8_t h[16];
	if (f)
		setvbuf(f, 0, _IOFBF, 64u << 10); /* (read under the audio lock: not a trip to the USB stick every superframe) */
	bool ok = f && fread(h, 1, 16, f) == 16 && !memcmp(h, "GDBM", 4);
	uint32_t ch = ok ? (uint32_t)(h[8] | h[9] << 8) : 0;
	pthread_mutex_lock(&g_audio_lock);
	mdub_close_locked();
	if (ok && (ch == 1u || ch == 2u)) {
		g_mdub.f = f;
		f = 0;
		g_mdub.armed = true;
		g_mdub.channels = ch;
		g_mdub.frames = (uint32_t)(h[12] | h[13] << 8 | h[14] << 16 | (uint32_t)h[15] << 24);
		g_mdub.done = g_mdub.pcm_n = g_mdub.pcm_pos = 0;
	}
	pthread_mutex_unlock(&g_audio_lock);
	if (f)
		fclose(f);
	static unsigned said;
	if (ok && said++ < 4u)
		xsdk_log_write("vita: movie: the pt-BR dub's sound (%s)", path);
}

void gow_movie_dub_close(void)
{
	pthread_mutex_lock(&g_audio_lock);
	mdub_close_locked();
	pthread_mutex_unlock(&g_audio_lock);
}

/* the next frame of the dub (left, right); silence at its end */
static void mdub_frame(int16_t *l, int16_t *r)
{
	if (g_mdub.pcm_pos >= g_mdub.pcm_n) {
		size_t want = 4u + 516u * g_mdub.channels;
		g_mdub.pcm_n = g_mdub.pcm_pos = 0;
		if (g_mdub.f && g_mdub.done < g_mdub.frames && fread(g_mdub.sf, 1, want, g_mdub.f) == want &&
			dub_superframe(g_mdub.sf, (uint32_t)want, (int)g_mdub.channels, g_mdub.pcm))
			g_mdub.pcm_n = 1024;
	}
	if (g_mdub.pcm_pos >= g_mdub.pcm_n || g_mdub.done >= g_mdub.frames) {
		*l = *r = 0;
		return;
	}
	const int16_t *p = g_mdub.pcm + g_mdub.pcm_pos * g_mdub.channels;
	*l = p[0];
	*r = g_mdub.channels == 2u ? p[1] : p[0];
	g_mdub.pcm_pos++;
	g_mdub.done++;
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
	if (g_mdub.armed && g_mdub.port < 0)
		g_mdub.port = (int)port; /* Bink's, for the movie just opened */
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
	if (A0 >= 0x10u && A0 < 0x18u) {
		g_ports[A0 - 0x10u].samples = 0;
		if (g_mdub.port == (int)(A0 - 0x10u))
			mdub_close_locked();
	}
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
			if (g_mdub.port == (int)port) {
				/* a dubbed movie: its sound at the port's rate (48 kHz, as Bink's and the dub's) */
				mdub_frame(&a, &b);
				if (ch == 1u)
					a = b = (int16_t)(((int32_t)a + b) / 2);
			}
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
	{"sceNgsVoiceBypassModule", h_voice_bypass},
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
