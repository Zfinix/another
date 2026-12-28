// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// Keeps the last half minute of the game in memory, so a moment can be saved after it happened.

#pragma once

#include "encoder.h"

#define CLIP_LENGTH_S 30
#define CLIP_WAIT_MS 2000

static const EncoderWish CLIP_WISH = { .width = 1920, .height = 1080, .bitrate = 16000000, .key_frame_s = 1 };

/// Sound without gaps, oldest first.
typedef struct
{
	int16_t *samples;
	size_t frames;
	size_t capacity;
	double start;
} ClipSound;

/// Everything here runs on the capture's thread.
typedef struct
{
	bool on;
	/// Set when no encoder works, so it is not tried on every picture.
	bool unable;
	Encoder encoder;
	/// The first one is always a whole picture.
	PacketList pictures;
	ClipSound sound;
	void (*ended)(const char *path, const char *error);
	/// Files still being written.
	atomic_int saving;
} Clips;

typedef struct
{
	Clips *clips;
	char *path;
	PacketList pictures;
	ClipSound sound;
} ClipJob;

static void clips_set(Clips *clips, bool on)
{
	if(clips->on == on)
		return;
	clips->on = on;
	clips->unable = false;
	encoder_close(&clips->encoder);
	packets_clear(&clips->pictures);
	SDL_free(clips->sound.samples);
	clips->sound = (ClipSound){ 0 };
}

/// Drops whatever is no longer needed to show the last half minute.
static void clips_trim(Clips *clips)
{
	PacketList *pictures = &clips->pictures;
	int64_t oldest = pictures->items[pictures->count - 1]->pts - CLIP_LENGTH_S * ENCODER_CLOCK;
	size_t first = 0;
	for(size_t i = 1; i < pictures->count && pictures->items[i]->pts <= oldest; i++)
	{
		if(pictures->items[i]->flags & AV_PKT_FLAG_KEY)
			first = i;
	}
	packets_drop(pictures, first);
	ClipSound *sound = &clips->sound;
	double silent = ((double)pictures->items[0]->pts / ENCODER_CLOCK - sound->start) * CAPTURE_RATE;
	if(silent <= 0 || !sound->frames)
		return;
	size_t drop = SDL_min((size_t)silent, sound->frames);
	sound->frames -= drop;
	sound->start += (double)drop / CAPTURE_RATE;
	SDL_memmove(sound->samples, sound->samples + drop * CAPTURE_CHANNELS, sound->frames * CAPTURE_SAMPLE_SIZE);
}

static void clips_picture(Clips *clips, const AVFrame *frame, double time)
{
	if(!clips->on || clips->unable)
		return;
	if(!clips->encoder.context && !encoder_open(&clips->encoder, &CLIP_WISH, frame->format))
	{
		clips->unable = true;
		return;
	}
	encoder_give(&clips->encoder, frame, time, false);
	for(AVPacket *packet; (packet = encoder_next(&clips->encoder));)
	{
		bool whole = packet->flags & AV_PKT_FLAG_KEY;
		if(!clips->pictures.count && !whole)
			continue;
		packets_add(&clips->pictures, packet);
		if(whole && clips->pictures.count)
			clips_trim(clips);
	}
}

static void clips_sound(Clips *clips, const int16_t *samples, size_t frames, double time)
{
	ClipSound *sound = &clips->sound;
	if(!clips->on || clips->unable)
		return;
	if(sound->frames + frames > sound->capacity)
	{
		size_t capacity = SDL_max(sound->capacity * 2, (size_t)CAPTURE_RATE);
		int16_t *grown = SDL_realloc(sound->samples, capacity * CAPTURE_SAMPLE_SIZE);
		if(!grown)
			return;
		sound->samples = grown;
		sound->capacity = capacity;
	}
	if(!sound->frames)
		sound->start = time;
	SDL_memcpy(sound->samples + sound->frames * CAPTURE_CHANNELS, samples, frames * CAPTURE_SAMPLE_SIZE);
	sound->frames += frames;
}

static int SDLCALL clip_write(void *user)
{
	ClipJob *job = user;
	Movie movie;
	int64_t start = job->pictures.items[0]->pts;
	bool opened = movie_open(&movie, job->path, CLIP_WISH.width, CLIP_WISH.height, "faststart"), saved = false;
	if(opened)
	{
		double into = job->sound.start - (double)start / ENCODER_CLOCK;
		size_t early = into < 0 ? SDL_min((size_t)(-into * CAPTURE_RATE), job->sound.frames) : 0, at = early, step = CAPTURE_RATE / 10;
		for(size_t i = 0; i < job->pictures.count; i++)
		{
			movie_picture(&movie, job->pictures.items[i], start);
			// The two go in side by side, so neither has to wait in memory for the other.
			double time = (double)(job->pictures.items[i]->pts - start) / ENCODER_CLOCK;
			while(at < job->sound.frames && (i + 1 == job->pictures.count || into + (double)at / CAPTURE_RATE <= time))
			{
				size_t frames = SDL_min(step, job->sound.frames - at);
				movie_sound(&movie, job->sound.samples + at * CAPTURE_CHANNELS, frames, into + (double)at / CAPTURE_RATE);
				at += frames;
			}
		}
		saved = movie_close(&movie);
		if(!saved)
			SDL_RemovePath(job->path);
	}
	job->clips->ended(saved ? job->path : NULL, saved ? NULL : opened ? "Could not save the clip. Check that the disk has space" : "Could not save to that folder");
	atomic_fetch_sub(&job->clips->saving, 1);
	packets_clear(&job->pictures);
	SDL_free(job->sound.samples);
	SDL_free(job->path);
	SDL_free(job);
	return 0;
}

/// Writes the last half minute to a file, while the game carries on being kept.
static void clips_save(Clips *clips, const char *path)
{
	ClipJob *job = clips->pictures.count ? SDL_calloc(1, sizeof(*job)) : NULL;
	if(!job)
	{
		clips->ended(NULL, clips->unable ? "This computer could not record the picture" : "There is nothing to save yet");
		return;
	}
	job->clips = clips;
	job->path = SDL_strdup(path);
	for(size_t i = 0; i < clips->pictures.count; i++)
		packets_add(&job->pictures, clips->pictures.items[i]);
	job->sound = clips->sound;
	job->sound.samples = SDL_malloc(SDL_max(clips->sound.frames, 1) * CAPTURE_SAMPLE_SIZE);
	if(job->sound.samples)
		SDL_memcpy(job->sound.samples, clips->sound.samples, clips->sound.frames * CAPTURE_SAMPLE_SIZE);
	else
		job->sound.frames = 0;
	atomic_fetch_add(&clips->saving, 1);
	SDL_DetachThread(SDL_CreateThread(clip_write, "clip", job));
}

/// Waits for clips that are still being written. Called when the helper is about to quit.
static void clips_wait(Clips *clips)
{
	for(int waited = 0; atomic_load(&clips->saving) && waited < CLIP_WAIT_MS; waited += 20)
		SDL_Delay(20);
}
