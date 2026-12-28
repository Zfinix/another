// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// Saves the game as an MP4. The console sends a whole picture only when asked, which would leave a
// file nobody can skip through, so the frames are encoded again.

#pragma once

#include "encoder.h"

#define RECORDER_KEY_FRAME_S 2

/// Everything here runs on the capture's thread.
typedef struct
{
	char *path;
	EncoderWish wish;
	Encoder encoder;
	Movie movie;
	double started;
	void (*ended)(const char *path, const char *error);
} Recorder;

static bool recorder_on(const Recorder *recorder)
{
	return recorder->path != NULL;
}

/// Closes the file and reports it.
static void recorder_stop(Recorder *recorder, const char *error)
{
	char *path = recorder->path;
	if(!path)
		return;
	recorder->path = NULL;
	bool started = recorder->encoder.context != NULL;
	if(started)
	{
		encoder_give(&recorder->encoder, NULL, 0, false);
		for(AVPacket *packet; (packet = encoder_next(&recorder->encoder));)
			movie_picture(&recorder->movie, packet, 0);
		encoder_close(&recorder->encoder);
	}
	bool saved = movie_close(&recorder->movie);
	if(!started)
	{
		SDL_RemovePath(path);
		error = error ? error : "The PS5 did not send a picture to record";
	}
	else if(!saved)
		error = error ? error : "Could not finish the recording. Check that the disk has space";
	recorder->ended(saved ? path : NULL, error);
	SDL_free(path);
}

/// Returns why the recording could not start, or NULL.
static const char *recorder_start(Recorder *recorder, const char *path, EncoderWish wish)
{
	// A crash then costs the last seconds and not the whole file.
	if(!movie_open(&recorder->movie, path, wish.width, wish.height, "hybrid_fragmented+frag_keyframe"))
		return "Could not save to that folder";
	recorder->wish = wish;
	recorder->started = 0;
	recorder->path = SDL_strdup(path);
	return NULL;
}

static void recorder_picture(Recorder *recorder, const AVFrame *frame, double time)
{
	if(!recorder->path)
		return;
	if(!recorder->encoder.context && !encoder_open(&recorder->encoder, &recorder->wish, frame->format))
	{
		recorder_stop(recorder, "This computer could not record the picture");
		return;
	}
	if(!recorder->started)
		recorder->started = time;
	encoder_give(&recorder->encoder, frame, time - recorder->started, false);
	for(AVPacket *packet; (packet = encoder_next(&recorder->encoder));)
		movie_picture(&recorder->movie, packet, 0);
	if(recorder->movie.failed)
		recorder_stop(recorder, NULL);
}

static void recorder_sound(Recorder *recorder, const int16_t *samples, size_t frames, double time)
{
	if(recorder->path && recorder->started && time >= recorder->started)
		movie_sound(&recorder->movie, samples, frames, time - recorder->started);
}
