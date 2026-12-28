// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// Decodes the console's picture once for everything that saves or sends it, on a thread of its own
// so the game never waits. Picture and sound come out with times on the computer's clock.

#pragma once

#include <SDL3/SDL.h>

#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>

#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>

#ifndef _WIN32
#include <dlfcn.h>
#endif

#define CAPTURE_RATE 48000
#define CAPTURE_CHANNELS 2
#define CAPTURE_SAMPLE_SIZE (sizeof(int16_t) * CAPTURE_CHANNELS)
/// Pictures waiting to be decoded before some are skipped, about two seconds.
#define CAPTURE_MOST_WAITING 120
/// Pictures waiting before some are decoded without being used, so a slow computer catches up.
#define CAPTURE_BUSY 15
#define CAPTURE_DECODE_THREADS 3
/// How far sound may drift from the picture before it is lined up again.
#define CAPTURE_SOUND_SLIP_S 0.04

typedef struct CaptureJob
{
	struct CaptureJob *next;
	enum
	{
		CAPTURE_CALL,
		CAPTURE_CONFIG,
		CAPTURE_PICTURE,
		CAPTURE_SOUND,
	} kind;
	void (*call)(void *user);
	void *user;
	bool key;
	double time;
	double arrived;
	size_t size;
	uint8_t data[];
} CaptureJob;

typedef struct
{
	SDL_Mutex *lock;
	SDL_Condition *changed;
	CaptureJob *first;
	CaptureJob *last;

	/// Read from any thread.
	atomic_bool on;
	atomic_int waiting;
	/// Pictures only change the one before them, so nothing can be shown until a whole one comes.
	atomic_bool needs_key;

	// Only the capture's thread touches these.
	bool h265;
	AVCodecContext *decoder;
	AVFrame *decoded;
	AVFrame *fetched;
	uint8_t *config;
	size_t config_size;
	bool has_picture;
	double picture_offset;
	double picture_last;
	double sound_start;
	int64_t sound_frames;
	double sound_slip;

	/// Called on the capture's thread. Sound comes without gaps, as 16-bit stereo.
	void (*picture)(const AVFrame *frame, double time);
	void (*sound)(const int16_t *samples, size_t frames, double time);
} Capture;

static inline double capture_now(void)
{
	return SDL_GetTicksNS() / 1e9;
}

/// The graphics card's decoder, or NULL.
static AVBufferRef *capture_graphics(void)
{
	static AVBufferRef *graphics;
	static bool tried;
	if(!tried)
	{
#ifdef _WIN32
		av_hwdevice_ctx_create(&graphics, AV_HWDEVICE_TYPE_D3D11VA, NULL, NULL, 0);
#else
		// Calling these without the library would end the helper.
		if(dlopen("libva.so.2", RTLD_LAZY) && dlopen("libva-drm.so.2", RTLD_LAZY))
			av_hwdevice_ctx_create(&graphics, AV_HWDEVICE_TYPE_VAAPI, NULL, NULL, 0);
#endif
		tried = true;
	}
	return graphics;
}

static void capture_push(Capture *capture, CaptureJob *job)
{
	SDL_LockMutex(capture->lock);
	if(capture->last)
		capture->last->next = job;
	else
		capture->first = job;
	capture->last = job;
	SDL_SignalCondition(capture->changed);
	SDL_UnlockMutex(capture->lock);
}

/// Runs something on the capture's thread, after what is already waiting there.
static void capture_call(Capture *capture, void (*call)(void *user), void *user)
{
	CaptureJob *job = SDL_calloc(1, sizeof(*job));
	if(!job)
		return;
	job->call = call;
	job->user = user;
	capture_push(capture, job);
}

static void capture_drop_decoder(Capture *capture)
{
	avcodec_free_context(&capture->decoder);
	av_frame_free(&capture->decoded);
	av_frame_free(&capture->fetched);
}

static bool capture_start_decoder(Capture *capture)
{
	const AVCodec *codec = avcodec_find_decoder(capture->h265 ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264);
	capture->decoder = codec ? avcodec_alloc_context3(codec) : NULL;
	capture->decoded = av_frame_alloc();
	capture->fetched = av_frame_alloc();
	if(!capture->decoder || !capture->decoded || !capture->fetched)
		return false;
	if(capture_graphics())
		capture->decoder->hw_device_ctx = av_buffer_ref(capture_graphics());
	capture->decoder->thread_count = CAPTURE_DECODE_THREADS;
	capture->decoder->pkt_timebase = (AVRational){ 1, 1000000 };
	return avcodec_open2(capture->decoder, codec, NULL) == 0;
}

static void capture_set_config(Capture *capture, const uint8_t *data, size_t size)
{
	uint8_t *config = SDL_realloc(capture->config, size);
	if(!config)
		return;
	SDL_memcpy(config, data, size);
	capture->config = config;
	capture->config_size = size;
}

/// Starts decoding if it is not already. Called on the capture's thread.
static void capture_begin(Capture *capture, const uint8_t *config, size_t size, bool h265)
{
	if(atomic_load(&capture->on))
		return;
	capture->h265 = h265;
	capture->has_picture = false;
	capture->picture_last = 0;
	capture->sound_start = 0;
	if(size)
		capture_set_config(capture, config, size);
	atomic_store(&capture->needs_key, true);
	atomic_store(&capture->on, true);
}

/// Called on the capture's thread.
static void capture_end(Capture *capture)
{
	atomic_store(&capture->on, false);
	atomic_store(&capture->needs_key, false);
	capture_drop_decoder(capture);
}

static void capture_take_decoded(Capture *capture)
{
	while(avcodec_receive_frame(capture->decoder, capture->decoded) == 0)
	{
		double shown = capture->decoded->pts / 1e6;
		if(shown <= capture->picture_last || atomic_load(&capture->waiting) > CAPTURE_BUSY)
			continue;
		AVFrame *frame = capture->decoded;
		if(frame->hw_frames_ctx)
		{
			av_frame_unref(capture->fetched);
			if(av_hwframe_transfer_data(capture->fetched, frame, 0) < 0)
				continue;
			frame = capture->fetched;
		}
		capture->picture_last = shown;
		capture->picture(frame, shown);
	}
}

static void capture_take_picture(Capture *capture, const CaptureJob *job)
{
	if(!capture->has_picture && !job->key)
		return;
	if(!capture->decoder && !capture_start_decoder(capture))
	{
		capture_drop_decoder(capture);
		return;
	}
	if(!capture->has_picture)
	{
		capture->has_picture = true;
		capture->picture_offset = job->arrived - job->time;
	}
	// The console's count is even but runs at its own speed, so it is pulled slowly to this clock.
	capture->picture_offset += (job->arrived - job->time - capture->picture_offset) * 0.005;
	size_t config = job->key ? capture->config_size : 0;
	AVPacket *packet = av_packet_alloc();
	if(packet && av_new_packet(packet, (int)(config + job->size)) == 0)
	{
		if(config)
			SDL_memcpy(packet->data, capture->config, config);
		SDL_memcpy(packet->data + config, job->data, job->size);
		packet->pts = llround((job->time + capture->picture_offset) * 1e6);
		packet->flags = job->key ? AV_PKT_FLAG_KEY : 0;
		if(avcodec_send_packet(capture->decoder, packet) == 0)
			capture_take_decoded(capture);
	}
	av_packet_free(&packet);
}

static void capture_take_sound(Capture *capture, const CaptureJob *job)
{
	size_t frames = job->size / CAPTURE_SAMPLE_SIZE;
	if(!capture->sound_start)
	{
		capture->sound_start = job->arrived;
		capture->sound_frames = 0;
		capture->sound_slip = 0;
	}
	double time = capture->sound_start + (double)capture->sound_frames / CAPTURE_RATE;
	capture->sound_slip += (job->arrived - time - capture->sound_slip) * 0.01;
	if(capture->sound_slip < -CAPTURE_SOUND_SLIP_S)
	{
		capture->sound_slip += (double)frames / CAPTURE_RATE;
		return;
	}
	if(capture->sound_slip > CAPTURE_SOUND_SLIP_S)
	{
		size_t missing = (size_t)(capture->sound_slip * CAPTURE_RATE);
		int16_t *silence = SDL_calloc(missing, CAPTURE_SAMPLE_SIZE);
		if(silence)
			capture->sound(silence, missing, time);
		SDL_free(silence);
		capture->sound_frames += (int64_t)missing;
		time += (double)missing / CAPTURE_RATE;
		capture->sound_slip = 0;
	}
	capture->sound_frames += (int64_t)frames;
	capture->sound((const int16_t *)job->data, frames, time);
}

static int SDLCALL capture_work(void *user)
{
	Capture *capture = user;
	while(true)
	{
		SDL_LockMutex(capture->lock);
		while(!capture->first)
			SDL_WaitCondition(capture->changed, capture->lock);
		CaptureJob *job = capture->first;
		capture->first = job->next;
		if(!capture->first)
			capture->last = NULL;
		SDL_UnlockMutex(capture->lock);
		bool on = atomic_load(&capture->on);
		if(job->kind == CAPTURE_CALL)
			job->call(job->user);
		else if(on && job->kind == CAPTURE_CONFIG)
			capture_set_config(capture, job->data, job->size);
		else if(on && job->kind == CAPTURE_PICTURE)
			capture_take_picture(capture, job);
		else if(on)
			capture_take_sound(capture, job);
		if(job->kind == CAPTURE_CONFIG || job->kind == CAPTURE_PICTURE)
			atomic_fetch_sub(&capture->waiting, 1);
		SDL_free(job);
	}
	return 0;
}

static void capture_init(Capture *capture)
{
	capture->lock = SDL_CreateMutex();
	capture->changed = SDL_CreateCondition();
	SDL_DetachThread(SDL_CreateThread(capture_work, "capture", capture));
}

static CaptureJob *capture_copy(const void *data, size_t size)
{
	CaptureJob *job = SDL_malloc(sizeof(*job) + size);
	if(!job)
		return NULL;
	*job = (CaptureJob){ .size = size, .arrived = capture_now() };
	SDL_memcpy(job->data, data, size);
	return job;
}

/// Hands over one video packet from the console, with its parameter sets when they are new.
static void capture_video(Capture *capture, const uint8_t *data, size_t size, bool config, bool key, double time)
{
	if(!atomic_load(&capture->on) || (!config && !key && atomic_load(&capture->needs_key)))
		return;
	CaptureJob *job = atomic_load(&capture->waiting) < CAPTURE_MOST_WAITING ? capture_copy(data, size) : NULL;
	if(!job)
	{
		atomic_store(&capture->needs_key, true);
		return;
	}
	if(key)
		atomic_store(&capture->needs_key, false);
	atomic_fetch_add(&capture->waiting, 1);
	job->kind = config ? CAPTURE_CONFIG : CAPTURE_PICTURE;
	job->key = key;
	job->time = time;
	capture_push(capture, job);
}

static void capture_audio(Capture *capture, const int16_t *samples, size_t frames)
{
	CaptureJob *job = atomic_load(&capture->on) ? capture_copy(samples, frames * CAPTURE_SAMPLE_SIZE) : NULL;
	if(!job)
		return;
	job->kind = CAPTURE_SOUND;
	capture_push(capture, job);
}
