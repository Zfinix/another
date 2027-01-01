// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// Goes live: encodes the game a second time at a steady rate, mixes in the player's voice, and
// sends it to a streaming site from a thread of its own. When the internet slows the stream loses
// quality, and the game never waits for it.

#pragma once

#include "cover.h"
#include "encoder.h"
#include "rtmp.h"

#define LIVE_KEY_FRAME_S 2
#define LIVE_SOUND_BITRATE 160000
#define LIVE_LEAST_BITRATE 300000
/// Encoders cannot make a full picture this small, so below these only every second, fourth or sixth is sent.
#define LIVE_HALF_BITRATE 1500000
#define LIVE_FOURTH_BITRATE 700000
#define LIVE_SIXTH_BITRATE 450000
/// The part of what the internet carries that the stream may use.
#define LIVE_SHARE 0.75
/// Waiting pictures that would take longer than this to send are dropped.
#define LIVE_MOST_WAIT_S 2.0
/// Unsent seconds that mean the internet is too slow, that waiting pictures must go, and that everything must.
#define LIVE_SLOW_S 1.0
#define LIVE_STUCK_S 4.0
#define LIVE_LOST_S 8.0
#define LIVE_CALM_S 0.25
#define LIVE_LOWER_EVERY_S 3.0
#define LIVE_RAISE_BY 1.5
/// Calm seconds before more is tried. Each time that was too much, the wait doubles.
#define LIVE_RAISE_AFTER_S 5.0
#define LIVE_RAISE_MOST_S 60.0
#define LIVE_REGRET_S 20.0
#define LIVE_GIVE_UP_S 60.0
/// A site that hangs up this soon did not want the stream.
#define LIVE_PROVEN_S 5.0
#define LIVE_VOICE_CAPACITY 24000
#define LIVE_VOICE_CUSHION 1920
#define LIVE_VOICE_MOST 9600
#define LIVE_COVER_WIDTH 1920
#define LIVE_COVER_HEIGHT 1080

typedef struct LivePacket
{
	struct LivePacket *next;
	Bytes data;
	double time;
	bool video;
	bool key;
} LivePacket;

typedef struct
{
	char *url;
	char *key;
	int width;
	int height;
	int bitrate;
} LiveRequest;

typedef struct
{
	LiveRequest request;
	/// Set while a stream is wanted, and while the site is taking pictures.
	atomic_bool wanted;
	atomic_bool ready;
	atomic_bool running;
	atomic_bool hidden;
	void (*report)(const char *state, const char *reason);

	// Only the capture's thread touches these.
	Encoder encoder;
	SoundEncoder sound;
	AVFrame *cover;
	int encoder_bitrate;
	int encoder_connection;
	int skipped;
	double sound_start;

	/// `lock` guards what waits to be sent.
	SDL_Mutex *lock;
	SDL_Condition *changed;
	LivePacket *first;
	LivePacket *last;
	Bytes video_header;
	bool wants_key;
	/// Set after pictures were dropped, until the next whole one.
	bool skipping;
	int bitrate;
	int connection;

	SDL_Mutex *voice_lock;
	bool voice_on;
	int16_t voice[LIVE_VOICE_CAPACITY];
	size_t voice_read;
	size_t voice_count;
	bool voice_playing;
} Live;

static void live_init(Live *live)
{
	live->lock = SDL_CreateMutex();
	live->changed = SDL_CreateCondition();
	live->voice_lock = SDL_CreateMutex();
}

// Voice

static void live_set_voice(Live *live, bool on)
{
	SDL_LockMutex(live->voice_lock);
	live->voice_on = on;
	live->voice_count = 0;
	live->voice_playing = false;
	SDL_UnlockMutex(live->voice_lock);
}

/// Takes mono samples from the microphone. Safe from any thread.
static void live_voice(Live *live, const int16_t *samples, size_t count)
{
	SDL_LockMutex(live->voice_lock);
	for(size_t i = 0; live->voice_on && i < count; i++)
	{
		live->voice[(live->voice_read + live->voice_count) % LIVE_VOICE_CAPACITY] = samples[i];
		if(live->voice_count < LIVE_VOICE_CAPACITY)
			live->voice_count++;
		else
			live->voice_read = (live->voice_read + 1) % LIVE_VOICE_CAPACITY;
	}
	SDL_UnlockMutex(live->voice_lock);
}

static void live_mix_voice(Live *live, int16_t *samples, size_t frames)
{
	SDL_LockMutex(live->voice_lock);
	if(live->voice_count > LIVE_VOICE_MOST)
	{
		size_t skip = live->voice_count - LIVE_VOICE_CUSHION;
		live->voice_read = (live->voice_read + skip) % LIVE_VOICE_CAPACITY;
		live->voice_count -= skip;
	}
	if(!live->voice_playing && live->voice_count >= LIVE_VOICE_CUSHION)
		live->voice_playing = true;
	for(size_t i = 0; live->voice_playing && i < frames; i++)
	{
		if(!live->voice_count)
		{
			live->voice_playing = false;
			break;
		}
		int voice = live->voice[live->voice_read];
		live->voice_read = (live->voice_read + 1) % LIVE_VOICE_CAPACITY;
		live->voice_count--;
		for(int side = 0; side < CAPTURE_CHANNELS; side++)
		{
			int16_t *sample = &samples[i * CAPTURE_CHANNELS + (size_t)side];
			*sample = (int16_t)SDL_clamp(*sample + voice, INT16_MIN, INT16_MAX);
		}
	}
	SDL_UnlockMutex(live->voice_lock);
}

// Encoding

static void live_drop(LivePacket *packet)
{
	if(packet)
		bytes_free(&packet->data);
	SDL_free(packet);
}

/// Takes the packet, and drops it when it was meant for a connection that is gone.
static void live_queue(Live *live, LivePacket *packet, int connection)
{
	SDL_LockMutex(live->lock);
	if(packet->key)
		live->skipping = false;
	bool wanted = connection == live->connection && !(packet->video && live->skipping);
	if(wanted)
	{
		if(live->last)
			live->last->next = packet;
		else
			live->first = packet;
		live->last = packet;
		SDL_SignalCondition(live->changed);
	}
	SDL_UnlockMutex(live->lock);
	if(!wanted)
		live_drop(packet);
}

static Bytes live_picture_header(const PictureSets *sets)
{
	Bytes header = { 0 };
	bytes_add(&header, (uint8_t[]){ 0x17, 0, 0, 0, 0, 1, sets->sps[1], sets->sps[2], sets->sps[3], 0xff, 0xe1 }, 11);
	bytes_put(&header, (uint32_t)sets->sps_size, 2);
	bytes_add(&header, sets->sps, sets->sps_size);
	bytes_put(&header, 1, 1);
	bytes_put(&header, (uint32_t)sets->pps_size, 2);
	bytes_add(&header, sets->pps, sets->pps_size);
	return header;
}

static void live_take_encoded(Live *live, const AVPacket *encoded, int connection)
{
	PictureSets sets;
	bool key = encoded->flags & AV_PKT_FLAG_KEY;
	size_t size = (size_t)encoded->size, at = 0, length;
	LivePacket *packet = SDL_calloc(1, sizeof(*packet));
	if(!packet)
		return;
	if(key && find_sets(encoded->data, size, &sets))
	{
		Bytes header = live_picture_header(&sets);
		SDL_LockMutex(live->lock);
		bytes_free(&live->video_header);
		live->video_header = header;
		SDL_UnlockMutex(live->lock);
	}
	bytes_add(&packet->data, (uint8_t[]){ key ? 0x17 : 0x27, 1, 0, 0, 0 }, 5);
	const uint8_t *unit;
	while(next_unit(encoded->data, size, &at, &unit, &length))
	{
		int type = length ? unit[0] & 0x1f : 0;
		// The header already has the parameter sets, and sites have no use for delimiters and padding.
		if(!type || (type >= 7 && type <= 9) || type == 12)
			continue;
		bytes_put(&packet->data, (uint32_t)length, 4);
		bytes_add(&packet->data, unit, length);
	}
	packet->time = (double)encoded->pts / ENCODER_CLOCK;
	packet->video = true;
	packet->key = key;
	live_queue(live, packet, connection);
}

/// What viewers see while the screen is hidden.
static AVFrame *live_make_cover(void)
{
	AVFrame *cover = av_frame_alloc();
	if(!cover)
		return NULL;
	cover->format = AV_PIX_FMT_YUV420P;
	cover->width = LIVE_COVER_WIDTH;
	cover->height = LIVE_COVER_HEIGHT;
	cover->color_range = AVCOL_RANGE_MPEG;
	cover->colorspace = AVCOL_SPC_BT709;
	if(av_frame_get_buffer(cover, 0) < 0)
	{
		av_frame_free(&cover);
		return NULL;
	}
	const uint8_t ground[] = { 36, 129, 128 }, words = 233;
	for(int plane = 0; plane < 3; plane++)
	{
		int height = plane ? LIVE_COVER_HEIGHT / 2 : LIVE_COVER_HEIGHT;
		for(int y = 0; y < height; y++)
			SDL_memset(cover->data[plane] + y * cover->linesize[plane], ground[plane], LIVE_COVER_WIDTH / (plane ? 2 : 1));
	}
	int left = (LIVE_COVER_WIDTH - COVER_WORDS_WIDTH) / 2, top = (LIVE_COVER_HEIGHT - COVER_WORDS_HEIGHT) / 2, dot = 0;
	for(size_t i = 0; i < SDL_arraysize(COVER_WORDS); i++)
	{
		int bright = COVER_WORDS[i] & 15;
		for(int run = (COVER_WORDS[i] >> 4) + 1; run > 0; run--, dot++)
			cover->data[0][(top + dot / COVER_WORDS_WIDTH) * cover->linesize[0] + left + dot % COVER_WORDS_WIDTH] = (uint8_t)(ground[0] + (words - ground[0]) * bright / 15);
	}
	return cover;
}

/// Called on the capture's thread.
static void live_stop_encoders(Live *live)
{
	encoder_close(&live->encoder);
	sound_close(&live->sound);
	av_frame_free(&live->cover);
	live->encoder_bitrate = 0;
}

static void live_picture(Live *live, const AVFrame *frame, double time)
{
	if(!atomic_load(&live->ready))
		return;
	SDL_LockMutex(live->lock);
	bool key = live->wants_key;
	int bitrate = live->bitrate, connection = live->connection;
	int every = bitrate < LIVE_SIXTH_BITRATE ? 6 : bitrate < LIVE_FOURTH_BITRATE ? 4 : bitrate < LIVE_HALF_BITRATE ? 2 : 1;
	live->skipped = key || live->skipped + 1 >= every ? 0 : live->skipped + 1;
	if(!live->skipped)
		live->wants_key = false;
	SDL_UnlockMutex(live->lock);
	if(live->skipped)
		return;
	// Not every graphics card can change its bitrate, so a change starts the encoder over.
	if(live->encoder.context && (connection != live->encoder_connection || bitrate != live->encoder_bitrate))
	{
		encoder_give(&live->encoder, NULL, 0, false);
		for(AVPacket *packet; (packet = encoder_next(&live->encoder));)
			live_take_encoded(live, packet, live->encoder_connection);
		encoder_close(&live->encoder);
	}
	if(atomic_load(&live->hidden))
	{
		if(!live->cover)
			live->cover = live_make_cover();
		if(!live->cover)
			return;
		frame = live->cover;
	}
	if(!live->encoder.context)
	{
		EncoderWish wish = { .width = live->request.width, .height = live->request.height, .bitrate = bitrate, .key_frame_s = LIVE_KEY_FRAME_S, .steady = true };
		if(!encoder_open(&live->encoder, &wish, frame->format))
			return;
		live->encoder_bitrate = bitrate;
		live->encoder_connection = connection;
	}
	encoder_give(&live->encoder, frame, time, key);
	for(AVPacket *packet; (packet = encoder_next(&live->encoder));)
		live_take_encoded(live, packet, connection);
}

static void live_take_sound(AVPacket *encoded, void *user)
{
	Live *live = user;
	LivePacket *packet = atomic_load(&live->ready) ? SDL_calloc(1, sizeof(*packet)) : NULL;
	if(!packet)
		return;
	bytes_add(&packet->data, (uint8_t[]){ 0xaf, 1 }, 2);
	bytes_add(&packet->data, encoded->data, (size_t)encoded->size);
	packet->time = live->sound_start + (double)encoded->pts / CAPTURE_RATE;
	SDL_LockMutex(live->lock);
	int connection = live->connection;
	SDL_UnlockMutex(live->lock);
	live_queue(live, packet, connection);
}

static void live_sound(Live *live, const int16_t *samples, size_t frames, double time)
{
	if(!atomic_load(&live->wanted))
		return;
	if(!live->sound.context)
	{
		if(!sound_open(&live->sound, LIVE_SOUND_BITRATE))
			return;
		live->sound_start = time;
	}
	int16_t *mixed = SDL_malloc(frames * CAPTURE_SAMPLE_SIZE);
	if(!mixed)
		return;
	SDL_memcpy(mixed, samples, frames * CAPTURE_SAMPLE_SIZE);
	live_mix_voice(live, mixed, frames);
	sound_give(&live->sound, mixed, frames, live_take_sound, live);
	SDL_free(mixed);
}

// Sending

/// Waits for the next packet, or returns NULL when there is none for a while.
static LivePacket *live_next(Live *live, double *behind)
{
	SDL_LockMutex(live->lock);
	if(!live->first)
		SDL_WaitConditionTimeout(live->changed, live->lock, 100);
	LivePacket *packet = live->first;
	if(packet)
	{
		*behind = live->last->time - packet->time;
		live->first = packet->next;
		if(!live->first)
			live->last = NULL;
	}
	SDL_UnlockMutex(live->lock);
	return packet;
}

/// Starts over with an empty queue. The next picture is a whole one.
static void live_restart(Live *live)
{
	SDL_LockMutex(live->lock);
	live->connection++;
	while(live->first)
	{
		LivePacket *next = live->first->next;
		live_drop(live->first);
		live->first = next;
	}
	live->last = NULL;
	bytes_free(&live->video_header);
	live->wants_key = true;
	SDL_UnlockMutex(live->lock);
}

/// Drops the pictures that wait and keeps the sound. The next picture is a whole one.
static void live_drop_pictures(Live *live)
{
	SDL_LockMutex(live->lock);
	LivePacket **at = &live->first;
	live->last = NULL;
	while(*at)
	{
		LivePacket *packet = *at;
		if(packet->video)
		{
			*at = packet->next;
			live_drop(packet);
			continue;
		}
		live->last = packet;
		at = &packet->next;
	}
	live->skipping = true;
	live->wants_key = true;
	SDL_UnlockMutex(live->lock);
}

static size_t live_waiting(Live *live)
{
	size_t size = 0;
	SDL_LockMutex(live->lock);
	for(const LivePacket *packet = live->first; packet; packet = packet->next)
		size += packet->data.size;
	SDL_UnlockMutex(live->lock);
	return size;
}

static bool live_send_about(Rtmp *rtmp, const LiveRequest *request)
{
	const struct
	{
		const char *name;
		double value;
	} numbers[] = {
		{ "width", request->width }, { "height", request->height }, { "framerate", ENCODER_FPS },
		{ "videocodecid", 7 }, { "videodatarate", request->bitrate / 1000.0 },
		{ "audiocodecid", 10 }, { "audiodatarate", LIVE_SOUND_BITRATE / 1000.0 }, { "audiosamplerate", CAPTURE_RATE }, { "audiosamplesize", 16 },
	};
	const uint8_t sound[] = { 0xaf, 0, 0x11, 0x90 };
	Bytes about = { 0 };
	amf_text(&about, "@setDataFrame");
	amf_text(&about, "onMetaData");
	amf_begin(&about);
	for(size_t i = 0; i < SDL_arraysize(numbers); i++)
	{
		amf_name(&about, numbers[i].name);
		amf_number(&about, numbers[i].value);
	}
	amf_name(&about, "stereo");
	amf_bool(&about, true);
	amf_name(&about, "encoder");
	amf_text(&about, "Another");
	amf_end(&about);
	return rtmp_say(rtmp, 4, RTMP_DATA, rtmp->stream, &about) && rtmp_send(rtmp, 4, RTMP_AUDIO, 0, rtmp->stream, sound, sizeof(sound));
}

/// Returns whether that is still less than was asked for.
static bool live_aim(Live *live, double bitrate)
{
	SDL_LockMutex(live->lock);
	live->bitrate = (int)SDL_clamp(bitrate, LIVE_LEAST_BITRATE, live->request.bitrate);
	bool less = live->bitrate < live->request.bitrate;
	SDL_UnlockMutex(live->lock);
	return less;
}

/// Sends the newest picture header when it is not the one the site has.
static bool live_send_header(Live *live, Rtmp *rtmp, Bytes *sent, uint32_t time)
{
	SDL_LockMutex(live->lock);
	bool changed = live->video_header.size && (live->video_header.size != sent->size || memcmp(live->video_header.data, sent->data, sent->size));
	if(changed)
	{
		sent->size = 0;
		bytes_add(sent, live->video_header.data, live->video_header.size);
	}
	SDL_UnlockMutex(live->lock);
	return !changed || rtmp_send(rtmp, 6, RTMP_VIDEO, time, rtmp->stream, sent->data, sent->size);
}

/// Sends until the connection drops or the stream is no longer wanted.
static void live_send(Live *live, Rtmp *rtmp)
{
	Bytes header = { 0 };
	double base = 0, lowered = 0, calm = capture_now(), behind = 0, since = calm, raised = 0, patience = LIVE_RAISE_AFTER_S;
	size_t carried = 0;
	bool slow = false, dropping = false, sent = live_send_about(rtmp, &live->request);
	while(sent && atomic_load(&live->wanted) && rtmp_listen(rtmp))
	{
		LivePacket *packet = live_next(live, &behind);
		double now = capture_now();
		if(!packet || (!base && !packet->key) || (base && packet->time < base))
		{
			live_drop(packet);
			continue;
		}
		if(behind > LIVE_LOST_S)
		{
			live_drop(packet);
			live_restart(live);
			continue;
		}
		if(behind <= LIVE_CALM_S)
		{
			since = now;
			carried = 0;
		}
		if(behind > LIVE_SLOW_S && now - lowered > LIVE_LOWER_EVERY_S)
		{
			double speed = carried * 8 / SDL_max(now - since, 0.1);
			live_aim(live, speed * LIVE_SHARE - LIVE_SOUND_BITRATE);
			if(raised && now - raised < LIVE_REGRET_S)
				patience = SDL_min(patience * 2, LIVE_RAISE_MOST_S);
			lowered = now;
			if(!slow)
				live->report("slow", NULL);
			slow = true;
			dropping = live_waiting(live) * 8 > speed * LIVE_MOST_WAIT_S;
		}
		if(dropping || behind > LIVE_STUCK_S)
			live_drop_pictures(live);
		dropping = false;
		if(behind > LIVE_CALM_S)
			calm = now;
		else if(slow && now - calm > patience)
		{
			slow = live_aim(live, live->bitrate * LIVE_RAISE_BY);
			calm = raised = now;
			if(!slow)
				live->report("good", NULL);
		}
		carried += packet->data.size;
		if(!base)
			base = packet->time;
		uint32_t time = (uint32_t)llround((packet->time - base) * 1000);
		sent = (!packet->key || live_send_header(live, rtmp, &header, time))
			&& rtmp_send(rtmp, packet->video ? 6 : 4, packet->video ? RTMP_VIDEO : RTMP_AUDIO, time, rtmp->stream, packet->data.data, packet->data.size);
		live_drop(packet);
	}
	bytes_free(&header);
}

static int SDLCALL live_run(void *user)
{
	Live *live = user;
	Rtmp *rtmp = SDL_malloc(sizeof(*rtmp));
	bool proven = false;
	double lost = 0;
	const char *failure = NULL;
	live->report("connecting", NULL);
	while(rtmp && atomic_load(&live->wanted))
	{
		RtmpResult result = rtmp_open(rtmp, live->request.url, live->request.key);
		double began = capture_now();
		if(result == RTMP_READY && atomic_load(&live->wanted))
		{
			live_restart(live);
			atomic_store(&live->ready, true);
			live->report("on", NULL);
			live_send(live, rtmp);
			atomic_store(&live->ready, false);
		}
		double lasted = result == RTMP_READY ? capture_now() - began : 0;
		if(atomic_load(&live->wanted))
			rtmp_close(rtmp);
		else
			rtmp_finish(rtmp, live->request.key);
		if(lasted > LIVE_PROVEN_S)
		{
			proven = true;
			lost = 0;
		}
		if(!proven && atomic_load(&live->wanted))
		{
			failure = result == RTMP_UNREACHABLE ? "unreachable" : "key";
			break;
		}
		if(!lost)
		{
			lost = capture_now();
			if(atomic_load(&live->wanted))
				live->report("reconnecting", NULL);
		}
		if(capture_now() - lost > LIVE_GIVE_UP_S)
		{
			failure = "lost";
			break;
		}
		for(int i = 0; i < 20 && atomic_load(&live->wanted); i++)
			SDL_Delay(100);
	}
	SDL_free(rtmp);
	live_restart(live);
	SDL_free(live->request.url);
	SDL_free(live->request.key);
	atomic_store(&live->wanted, false);
	atomic_store(&live->running, false);
	live->report("off", failure);
	return 0;
}

/// Returns false when a stream is already going. The addresses in `request` are copied.
static bool live_start(Live *live, LiveRequest request)
{
	if(atomic_exchange(&live->running, true))
		return false;
	live->request = request;
	live->request.url = SDL_strdup(request.url);
	live->request.key = SDL_strdup(request.key);
	live->bitrate = request.bitrate;
	atomic_store(&live->hidden, false);
	atomic_store(&live->wanted, true);
	SDL_DetachThread(SDL_CreateThread(live_run, "live", live));
	return true;
}

/// Asks the stream to end. It reports back when it has.
static void live_stop(Live *live)
{
	atomic_store(&live->wanted, false);
}
