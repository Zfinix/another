// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// Holds the console's sound between the network and the speakers. Wi-Fi can stall for tens of
// milliseconds, so the buffer keeps a cushion that grows when it runs dry and shrinks when calm.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define AUDIO_CHANNELS 2
#define AUDIO_CAPACITY 19200
#define AUDIO_START_MS 20
#define AUDIO_MIN_CUSHION_MS 15
#define AUDIO_MAX_CUSHION_MS 120
#define AUDIO_CUSHION_STEP_MS 25
#define AUDIO_LIMIT_MS 300
#define AUDIO_WINDOW_MS 2000
/// Calm windows before the cushion gives up a millisecond.
#define AUDIO_CALM_WINDOWS 3
/// While there is too much sound waiting, one frame in this many is blended away.
#define AUDIO_CATCH_UP 150
#define AUDIO_FADE_FRAMES 240

typedef struct
{
	int16_t samples[AUDIO_CAPACITY * AUDIO_CHANNELS];
	size_t read;
	size_t count;
	uint32_t rate;
	bool playing;
	uint32_t cushion_ms;
	/// The least sound left after any read in this window, and how far the window has come.
	size_t low;
	size_t window;
	uint32_t calm;
	size_t excess;
	uint32_t until_skip;
	uint32_t fade;
	int16_t last[AUDIO_CHANNELS];
	uint32_t dry;
	uint32_t dropped;
} SoundBuffer;

static inline size_t audio_frames(const SoundBuffer *buffer, uint32_t ms)
{
	return (size_t)buffer->rate * ms / 1000;
}

static inline void audio_buffer_init(SoundBuffer *buffer, uint32_t rate)
{
	memset(buffer, 0, sizeof(*buffer));
	buffer->rate = rate;
	buffer->cushion_ms = AUDIO_MIN_CUSHION_MS;
	buffer->low = SIZE_MAX;
}

static inline void audio_buffer_write(SoundBuffer *buffer, const int16_t *samples, size_t frames)
{
	size_t limit = audio_frames(buffer, AUDIO_LIMIT_MS);
	for(size_t i = 0; i < frames; i++)
	{
		if(buffer->count >= limit)
		{
			buffer->read = (buffer->read + 1) % AUDIO_CAPACITY;
			buffer->count--;
			buffer->dropped++;
		}
		size_t at = (buffer->read + buffer->count) % AUDIO_CAPACITY;
		memcpy(buffer->samples + at * AUDIO_CHANNELS, samples + i * AUDIO_CHANNELS, sizeof(int16_t) * AUDIO_CHANNELS);
		buffer->count++;
	}
}

static inline void audio_buffer_next(SoundBuffer *buffer, int16_t *frame)
{
	memcpy(frame, buffer->samples + buffer->read * AUDIO_CHANNELS, sizeof(int16_t) * AUDIO_CHANNELS);
	buffer->read = (buffer->read + 1) % AUDIO_CAPACITY;
	buffer->count--;
}

static inline void audio_buffer_end_window(SoundBuffer *buffer)
{
	size_t cushion = audio_frames(buffer, buffer->cushion_ms);
	buffer->excess = buffer->low != SIZE_MAX && buffer->low > cushion ? buffer->low - cushion : 0;
	if(++buffer->calm >= AUDIO_CALM_WINDOWS && buffer->cushion_ms > AUDIO_MIN_CUSHION_MS)
	{
		buffer->calm = 0;
		buffer->cushion_ms--;
	}
	buffer->low = SIZE_MAX;
	buffer->window = 0;
}

/// Fills `out`, fading to and from silence where the sound has a gap.
static inline void audio_buffer_read(SoundBuffer *buffer, int16_t *out, size_t frames)
{
	if(!buffer->playing && buffer->fade == 0 && buffer->count >= audio_frames(buffer, AUDIO_START_MS + buffer->cushion_ms))
	{
		buffer->playing = true;
		buffer->fade = 0;
	}
	for(size_t i = 0; i < frames; i++, out += AUDIO_CHANNELS)
	{
		if(buffer->playing && buffer->count == 0)
		{
			buffer->playing = false;
			buffer->fade = AUDIO_FADE_FRAMES;
			buffer->dry++;
			buffer->calm = 0;
			buffer->excess = 0;
			buffer->cushion_ms = buffer->cushion_ms + AUDIO_CUSHION_STEP_MS < AUDIO_MAX_CUSHION_MS ? buffer->cushion_ms + AUDIO_CUSHION_STEP_MS : AUDIO_MAX_CUSHION_MS;
		}
		if(!buffer->playing)
		{
			for(int c = 0; c < AUDIO_CHANNELS; c++)
				out[c] = (int16_t)((int32_t)buffer->last[c] * (int32_t)buffer->fade / AUDIO_FADE_FRAMES);
			buffer->fade -= buffer->fade > 0;
			continue;
		}
		audio_buffer_next(buffer, out);
		if(buffer->excess > 0 && buffer->count > 0 && ++buffer->until_skip >= AUDIO_CATCH_UP)
		{
			int16_t next[AUDIO_CHANNELS];
			audio_buffer_next(buffer, next);
			for(int c = 0; c < AUDIO_CHANNELS; c++)
				out[c] = (int16_t)(((int32_t)out[c] + next[c]) / 2);
			buffer->until_skip = 0;
			buffer->excess--;
		}
		if(buffer->fade < AUDIO_FADE_FRAMES)
		{
			buffer->fade++;
			for(int c = 0; c < AUDIO_CHANNELS; c++)
				out[c] = (int16_t)((int32_t)out[c] * (int32_t)buffer->fade / AUDIO_FADE_FRAMES);
		}
		memcpy(buffer->last, out, sizeof(buffer->last));
	}
	if(!buffer->playing)
		return;
	if(buffer->count < buffer->low)
		buffer->low = buffer->count;
	buffer->window += frames;
	if(buffer->window >= audio_frames(buffer, AUDIO_WINDOW_MS))
		audio_buffer_end_window(buffer);
}
