// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// Encodes picture and sound again, on the graphics card when it can and on the processor when not,
// and writes them to MP4 files.

#pragma once

#include "capture.h"

#include <libavformat/avformat.h>
#include <libavutil/avstring.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>

#define ENCODER_CLOCK 90000
#define ENCODER_FPS 60

typedef struct
{
	int width;
	int height;
	int bitrate;
	int key_frame_s;
	/// Keeps every second close to the bitrate, for sites that expect a steady stream.
	bool steady;
} EncoderWish;

typedef struct
{
	AVCodecContext *context;
	struct SwsContext *scaler;
	AVFrame *scaled;
	AVPacket *packet;
} Encoder;

typedef struct
{
	const char *name;
	/// Options for files, and for steady streams.
	const char *options;
	const char *steady;
} EncoderKind;

static const EncoderKind ENCODER_KINDS[] = {
	{ "h264_nvenc", "preset=p4:rc=vbr:forced-idr=1:delay=0", "preset=p4:rc=cbr:forced-idr=1:delay=0" },
#ifdef _WIN32
	{ "h264_amf", "usage=transcoding:quality=balanced:rc=vbr_peak:forced_idr=1", "usage=transcoding:quality=balanced:rc=cbr:forced_idr=1" },
	{ "h264_mf", "hw_encoding=1:rate_control=pc_vbr", "hw_encoding=1:rate_control=cbr:scenario=live_streaming" },
#else
	{ "h264_vaapi", "", "" },
#endif
	{ "libx264", "preset=superfast:forced-idr=1", "preset=superfast:forced-idr=1:nal-hrd=vbr" },
};

static void encoder_close(Encoder *encoder)
{
	avcodec_free_context(&encoder->context);
	sws_freeContext(encoder->scaler);
	encoder->scaler = NULL;
	av_frame_free(&encoder->scaled);
	av_packet_free(&encoder->packet);
}

/// The graphics card takes pictures from its own memory only.
static bool encoder_use_surfaces(AVCodecContext *context)
{
	AVBufferRef *frames = capture_graphics() ? av_hwframe_ctx_alloc(capture_graphics()) : NULL;
	if(!frames)
		return false;
	AVHWFramesContext *about = (AVHWFramesContext *)frames->data;
	about->format = AV_PIX_FMT_VAAPI;
	about->sw_format = AV_PIX_FMT_NV12;
	about->width = context->width;
	about->height = context->height;
	about->initial_pool_size = 8;
	context->pix_fmt = AV_PIX_FMT_VAAPI;
	context->hw_frames_ctx = av_hwframe_ctx_init(frames) == 0 ? av_buffer_ref(frames) : NULL;
	av_buffer_unref(&frames);
	return context->hw_frames_ctx != NULL;
}

static bool encoder_try(Encoder *encoder, const EncoderKind *kind, const EncoderWish *wish, enum AVPixelFormat format)
{
	const AVCodec *codec = avcodec_find_encoder_by_name(kind->name);
	AVCodecContext *context = codec ? avcodec_alloc_context3(codec) : NULL;
	if(!context)
		return false;
	context->width = wish->width;
	context->height = wish->height;
	context->time_base = (AVRational){ 1, ENCODER_CLOCK };
	context->framerate = (AVRational){ ENCODER_FPS, 1 };
	context->gop_size = wish->key_frame_s * ENCODER_FPS;
	context->max_b_frames = 0;
	context->bit_rate = wish->bitrate;
	context->rc_max_rate = wish->steady ? wish->bitrate : wish->bitrate * 3LL / 2;
	context->rc_buffer_size = (int)context->rc_max_rate;
	context->profile = AV_PROFILE_H264_HIGH;
	context->color_range = AVCOL_RANGE_MPEG;
	context->color_primaries = AVCOL_PRI_BT709;
	context->color_trc = AVCOL_TRC_BT709;
	context->colorspace = AVCOL_SPC_BT709;
	context->pix_fmt = format == AV_PIX_FMT_NV12 ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
	if(!strcmp(kind->name, "libx264"))
		context->thread_count = SDL_clamp(SDL_GetNumLogicalCPUCores() / 2, 2, 8);
	AVDictionary *options = NULL;
	av_dict_parse_string(&options, wish->steady ? kind->steady : kind->options, "=", ":", 0);
	bool ready = (strcmp(kind->name, "h264_vaapi") || encoder_use_surfaces(context)) && avcodec_open2(context, codec, &options) == 0;
	av_dict_free(&options);
	if(ready)
		encoder->context = context;
	else
		avcodec_free_context(&context);
	return ready;
}

/// Opens the first encoder that works for pictures like `format`.
static bool encoder_open(Encoder *encoder, const EncoderWish *wish, enum AVPixelFormat format)
{
	// What failed once is not asked again, as some drivers take a while to say no.
	static size_t best;
	const char *only = getenv("ANOTHER_PS5_ENCODER");
	encoder->packet = av_packet_alloc();
	for(size_t i = best; encoder->packet && i < SDL_arraysize(ENCODER_KINDS); i++)
	{
		if((only && strcmp(only, ENCODER_KINDS[i].name)) || !encoder_try(encoder, &ENCODER_KINDS[i], wish, format))
			continue;
		best = i;
		return true;
	}
	encoder_close(encoder);
	return false;
}

static AVFrame *encoder_fit(Encoder *encoder, const AVFrame *frame)
{
	AVCodecContext *context = encoder->context;
	bool surfaces = context->pix_fmt == AV_PIX_FMT_VAAPI;
	enum AVPixelFormat format = surfaces ? AV_PIX_FMT_NV12 : context->pix_fmt;
	AVFrame *fitted = NULL;
	if(frame->format == format && frame->width == context->width && frame->height == context->height)
		fitted = av_frame_clone(frame);
	else if((encoder->scaler || (encoder->scaler = sws_alloc_context())) && (fitted = av_frame_alloc()))
	{
		encoder->scaler->flags = SWS_BILINEAR;
		fitted->format = format;
		fitted->width = context->width;
		fitted->height = context->height;
		fitted->color_range = AVCOL_RANGE_MPEG;
		fitted->colorspace = frame->colorspace;
		if(av_frame_get_buffer(fitted, 0) < 0 || sws_scale_frame(encoder->scaler, fitted, frame) < 0)
			av_frame_free(&fitted);
	}
	if(!surfaces || !fitted)
		return fitted;
	AVFrame *surface = av_frame_alloc();
	if(!surface || av_hwframe_get_buffer(context->hw_frames_ctx, surface, 0) < 0 || av_hwframe_transfer_data(surface, fitted, 0) < 0)
		av_frame_free(&surface);
	av_frame_free(&fitted);
	return surface;
}

/// Encodes a picture, or finishes when there is none. `encoder_next` gives what comes out.
static bool encoder_give(Encoder *encoder, const AVFrame *frame, double time, bool key)
{
	if(!frame)
		return avcodec_send_frame(encoder->context, NULL) == 0;
	AVFrame *fitted = encoder_fit(encoder, frame);
	if(!fitted)
		return false;
	fitted->pts = llround(time * ENCODER_CLOCK);
	fitted->duration = ENCODER_CLOCK / ENCODER_FPS;
	fitted->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
	fitted->flags &= ~AV_FRAME_FLAG_KEY;
	bool given = avcodec_send_frame(encoder->context, fitted) == 0;
	av_frame_free(&fitted);
	return given;
}

static AVPacket *encoder_next(Encoder *encoder)
{
	return avcodec_receive_packet(encoder->context, encoder->packet) == 0 ? encoder->packet : NULL;
}

/// Finds the next unit in an Annex B stream, moving `at` past it.
static bool next_unit(const uint8_t *data, size_t size, size_t *at, const uint8_t **unit, size_t *length)
{
	size_t start = *at;
	while(start + 3 <= size && (data[start] || data[start + 1] || data[start + 2] != 1))
		start++;
	if(start + 3 > size)
		return false;
	start += 3;
	size_t end = start;
	while(end + 3 <= size && (data[end] || data[end + 1] || data[end + 2] > 1))
		end++;
	if(end + 3 > size)
		end = size;
	*at = end;
	while(end > start && !data[end - 1])
		end--;
	*unit = data + start;
	*length = end - start;
	return true;
}

/// The parameter sets every whole picture starts with.
typedef struct
{
	const uint8_t *sps;
	size_t sps_size;
	const uint8_t *pps;
	size_t pps_size;
} PictureSets;

static bool find_sets(const uint8_t *data, size_t size, PictureSets *sets)
{
	const uint8_t *unit;
	size_t length, at = 0;
	*sets = (PictureSets){ 0 };
	while(!(sets->sps && sets->pps) && next_unit(data, size, &at, &unit, &length))
	{
		if(length > 3 && (unit[0] & 0x1f) == 7)
		{
			sets->sps = unit;
			sets->sps_size = length;
		}
		else if(length && (unit[0] & 0x1f) == 8)
		{
			sets->pps = unit;
			sets->pps_size = length;
		}
	}
	return sets->sps && sets->pps;
}

// Sound

typedef struct
{
	AVCodecContext *context;
	AVFrame *frame;
	AVPacket *packet;
	int filled;
	int64_t given;
} SoundEncoder;

static void sound_close(SoundEncoder *sound)
{
	avcodec_free_context(&sound->context);
	av_frame_free(&sound->frame);
	av_packet_free(&sound->packet);
	sound->filled = 0;
	sound->given = 0;
}

static bool sound_open(SoundEncoder *sound, int bitrate)
{
	const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
	sound->context = codec ? avcodec_alloc_context3(codec) : NULL;
	sound->frame = av_frame_alloc();
	sound->packet = av_packet_alloc();
	if(sound->context && sound->frame && sound->packet)
	{
		sound->context->sample_fmt = AV_SAMPLE_FMT_FLTP;
		sound->context->sample_rate = CAPTURE_RATE;
		sound->context->time_base = (AVRational){ 1, CAPTURE_RATE };
		sound->context->bit_rate = bitrate;
		sound->context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
		av_channel_layout_default(&sound->context->ch_layout, CAPTURE_CHANNELS);
		if(avcodec_open2(sound->context, codec, NULL) == 0)
		{
			sound->frame->format = AV_SAMPLE_FMT_FLTP;
			sound->frame->sample_rate = CAPTURE_RATE;
			sound->frame->nb_samples = sound->context->frame_size;
			av_channel_layout_copy(&sound->frame->ch_layout, &sound->context->ch_layout);
			if(av_frame_get_buffer(sound->frame, 0) == 0)
				return true;
		}
	}
	sound_close(sound);
	return false;
}

/// Encodes what has been gathered. Called when a frame is full, or at the end.
static void sound_send(SoundEncoder *sound, void (*take)(AVPacket *packet, void *user), void *user)
{
	if(sound->filled)
	{
		sound->frame->nb_samples = sound->filled;
		sound->frame->pts = sound->given;
		sound->given += sound->filled;
		sound->filled = 0;
		avcodec_send_frame(sound->context, sound->frame);
	}
	else
		avcodec_send_frame(sound->context, NULL);
	while(avcodec_receive_packet(sound->context, sound->packet) == 0)
		take(sound->packet, user);
}

static void sound_give(SoundEncoder *sound, const int16_t *samples, size_t frames, void (*take)(AVPacket *packet, void *user), void *user)
{
	for(size_t i = 0; i < frames; i++)
	{
		if(!sound->filled && av_frame_make_writable(sound->frame) < 0)
			return;
		for(int side = 0; side < CAPTURE_CHANNELS; side++)
			((float *)sound->frame->data[side])[sound->filled] = samples[i * CAPTURE_CHANNELS + (size_t)side] / 32768.0f;
		if(++sound->filled == sound->context->frame_size)
			sound_send(sound, take, user);
	}
}

// Files

typedef struct
{
	AVPacket **items;
	size_t count;
	size_t capacity;
} PacketList;

/// Keeps another reference to the packet.
static void packets_add(PacketList *list, const AVPacket *packet)
{
	if(list->count == list->capacity)
	{
		size_t capacity = SDL_max(list->capacity * 2, 64);
		AVPacket **grown = SDL_realloc(list->items, capacity * sizeof(*grown));
		if(!grown)
			return;
		list->items = grown;
		list->capacity = capacity;
	}
	AVPacket *kept = av_packet_clone(packet);
	if(kept)
		list->items[list->count++] = kept;
}

static void packets_drop(PacketList *list, size_t count)
{
	for(size_t i = 0; i < count; i++)
		av_packet_free(&list->items[i]);
	list->count -= count;
	if(count)
		SDL_memmove(list->items, list->items + count, list->count * sizeof(*list->items));
}

static void packets_clear(PacketList *list)
{
	packets_drop(list, list->count);
	SDL_free(list->items);
	*list = (PacketList){ 0 };
}

typedef struct
{
	AVFormatContext *file;
	SoundEncoder sound;
	/// Written once the first whole picture says what the video is like.
	bool begun;
	bool failed;
	/// Sound from before that.
	PacketList early;
	int width;
	int height;
	int64_t last;
} Movie;

/// Creates the file and its folder. Returns false when it cannot.
static bool movie_open(Movie *movie, const char *path, int width, int height, const char *flags)
{
	*movie = (Movie){ .width = width, .height = height, .last = -1 };
	char *folder = SDL_strdup(path);
	if(folder)
	{
		char *end = SDL_max(SDL_strrchr(folder, '/'), SDL_strrchr(folder, '\\'));
		if(end && end != folder)
		{
			*end = '\0';
			SDL_CreateDirectory(folder);
		}
	}
	SDL_free(folder);
	if(avformat_alloc_output_context2(&movie->file, NULL, "mp4", NULL) < 0)
		return false;
	char *url = av_asprintf("file:%s", path);
	av_opt_set(movie->file, "movflags", flags, AV_OPT_SEARCH_CHILDREN);
	bool ready = url && avio_open(&movie->file->pb, url, AVIO_FLAG_WRITE) == 0 && sound_open(&movie->sound, 192000);
	// Moving the start of the file to its front reopens it by name.
	movie->file->url = url;
	AVStream *video = ready ? avformat_new_stream(movie->file, NULL) : NULL, *audio = video ? avformat_new_stream(movie->file, NULL) : NULL;
	if(audio && avcodec_parameters_from_context(audio->codecpar, movie->sound.context) >= 0)
	{
		video->time_base = (AVRational){ 1, ENCODER_CLOCK };
		video->avg_frame_rate = (AVRational){ ENCODER_FPS, 1 };
		audio->time_base = (AVRational){ 1, CAPTURE_RATE };
		return true;
	}
	sound_close(&movie->sound);
	avio_closep(&movie->file->pb);
	avformat_free_context(movie->file);
	movie->file = NULL;
	return false;
}

static void movie_write(Movie *movie, const AVPacket *packet, int stream, AVRational clock)
{
	AVPacket *copy = av_packet_clone(packet);
	if(!copy)
		return;
	copy->stream_index = stream;
	av_packet_rescale_ts(copy, clock, movie->file->streams[stream]->time_base);
	if(av_interleaved_write_frame(movie->file, copy) < 0)
		movie->failed = true;
	av_packet_free(&copy);
}

static bool movie_begin(Movie *movie, const AVPacket *packet)
{
	PictureSets sets;
	if(!(packet->flags & AV_PKT_FLAG_KEY) || !find_sets(packet->data, (size_t)packet->size, &sets))
		return false;
	static const uint8_t START[] = { 0, 0, 0, 1 };
	AVCodecParameters *about = movie->file->streams[0]->codecpar;
	size_t size = sets.sps_size + sets.pps_size + 2 * sizeof(START);
	uint8_t *header = av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE);
	if(!header)
		return false;
	SDL_memcpy(header, START, sizeof(START));
	SDL_memcpy(header + sizeof(START), sets.sps, sets.sps_size);
	SDL_memcpy(header + sizeof(START) + sets.sps_size, START, sizeof(START));
	SDL_memcpy(header + 2 * sizeof(START) + sets.sps_size, sets.pps, sets.pps_size);
	about->codec_type = AVMEDIA_TYPE_VIDEO;
	about->codec_id = AV_CODEC_ID_H264;
	about->width = movie->width;
	about->height = movie->height;
	about->extradata = header;
	about->extradata_size = (int)size;
	about->color_range = AVCOL_RANGE_MPEG;
	about->color_primaries = AVCOL_PRI_BT709;
	about->color_trc = AVCOL_TRC_BT709;
	about->color_space = AVCOL_SPC_BT709;
	movie->begun = avformat_write_header(movie->file, NULL) >= 0;
	movie->failed = !movie->begun;
	for(size_t i = 0; movie->begun && i < movie->early.count; i++)
		movie_write(movie, movie->early.items[i], 1, (AVRational){ 1, CAPTURE_RATE });
	packets_clear(&movie->early);
	return movie->begun;
}

/// Adds a picture whose time has the file's start taken off.
static void movie_picture(Movie *movie, const AVPacket *packet, int64_t start)
{
	AVPacket *copy = movie->failed ? NULL : av_packet_clone(packet);
	if(!copy)
		return;
	copy->pts -= start;
	copy->dts = copy->pts;
	copy->duration = ENCODER_CLOCK / ENCODER_FPS;
	if((movie->begun || movie_begin(movie, copy)) && copy->pts > movie->last)
	{
		movie->last = copy->pts;
		movie_write(movie, copy, 0, (AVRational){ 1, ENCODER_CLOCK });
	}
	av_packet_free(&copy);
}

static void movie_take_sound(AVPacket *packet, void *user)
{
	Movie *movie = user;
	if(movie->begun)
		movie_write(movie, packet, 1, (AVRational){ 1, CAPTURE_RATE });
	else if(!movie->failed)
		packets_add(&movie->early, packet);
}

/// Adds sound. The first says how far into the file it starts.
static void movie_sound(Movie *movie, const int16_t *samples, size_t frames, double time)
{
	if(!movie->sound.given && !movie->sound.filled)
		movie->sound.given = llround(time * CAPTURE_RATE);
	sound_give(&movie->sound, samples, frames, movie_take_sound, movie);
}

/// Finishes the file. Returns false when it could not be written.
static bool movie_close(Movie *movie)
{
	if(movie->sound.filled)
		sound_send(&movie->sound, movie_take_sound, movie);
	sound_send(&movie->sound, movie_take_sound, movie);
	bool saved = movie->begun && av_write_trailer(movie->file) == 0 && !movie->failed;
	packets_clear(&movie->early);
	sound_close(&movie->sound);
	if(avio_closep(&movie->file->pb) < 0)
		saved = false;
	avformat_free_context(movie->file);
	movie->file = NULL;
	return saved;
}
