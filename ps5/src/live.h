// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// Goes live: encodes the game a second time at a steady rate, mixes in the player's voice, and
// sends it to a streaming site from a thread of its own. When the internet slows the stream loses
// quality, and the game never waits for it.

#pragma once

#include "capture.h"
#include "rtmp.h"

#include <os/lock.h>
#include <pthread.h>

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
#define LIVE_AAC_FRAMES 1024
/// The AAC encoder starts with this much silence.
#define LIVE_AAC_PRIMING 2112
#define LIVE_VOICE_CAPACITY 24000
#define LIVE_VOICE_CUSHION 1920
#define LIVE_VOICE_MOST 9600

@interface LivePacket : NSObject
@property(nonatomic) NSData *data;
@property(nonatomic) double time;
@property(nonatomic) bool video;
@property(nonatomic) bool key;
@end

@implementation LivePacket
@end

typedef struct
{
	NSString *__strong url;
	NSString *__strong key;
	int width;
	int height;
	int bitrate;
	const char *authorities;
} LiveRequest;

typedef struct
{
	LiveRequest request;
	/// Set while a stream is wanted, and while the site is taking pictures.
	atomic_bool wanted;
	atomic_bool ready;
	atomic_bool running;
	atomic_bool hidden;
	__strong void (^report)(NSString *state, NSString *reason);

	// Only the capture's queue touches these.
	VTCompressionSessionRef encoder;
	AudioConverterRef sound_encoder;
	CVPixelBufferRef cover;
	int encoder_bitrate;
	int encoder_connection;
	int skipped;
	double sound_start;
	int64_t sound_packets;
	__strong NSMutableData *sound;
	size_t sound_given;

	/// `lock` guards what waits to be sent.
	pthread_mutex_t lock;
	pthread_cond_t changed;
	__strong NSMutableArray<LivePacket *> *packets;
	__strong NSData *video_header;
	bool wants_key;
	/// Set after pictures were dropped, until the next whole one.
	bool skipping;
	int bitrate;
	int connection;

	os_unfair_lock voice_lock;
	bool voice_on;
	int16_t voice[LIVE_VOICE_CAPACITY];
	size_t voice_read;
	size_t voice_count;
	bool voice_playing;
} Live;

static void live_init(Live *live)
{
	pthread_mutex_init(&live->lock, NULL);
	pthread_cond_init(&live->changed, NULL);
	live->voice_lock = OS_UNFAIR_LOCK_INIT;
	live->packets = [NSMutableArray array];
}

#pragma mark - Voice

static void live_set_voice(Live *live, bool on)
{
	os_unfair_lock_lock(&live->voice_lock);
	live->voice_on = on;
	live->voice_count = 0;
	live->voice_playing = false;
	os_unfair_lock_unlock(&live->voice_lock);
}

/// Takes mono samples from the microphone. Safe from any thread.
static void live_voice(Live *live, const int16_t *samples, size_t count)
{
	os_unfair_lock_lock(&live->voice_lock);
	for(size_t i = 0; live->voice_on && i < count; i++)
	{
		live->voice[(live->voice_read + live->voice_count) % LIVE_VOICE_CAPACITY] = samples[i];
		if(live->voice_count < LIVE_VOICE_CAPACITY)
			live->voice_count++;
		else
			live->voice_read = (live->voice_read + 1) % LIVE_VOICE_CAPACITY;
	}
	os_unfair_lock_unlock(&live->voice_lock);
}

static void live_mix_voice(Live *live, int16_t *samples, size_t frames)
{
	os_unfair_lock_lock(&live->voice_lock);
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
			*sample = (int16_t)MAX(INT16_MIN, MIN(INT16_MAX, *sample + voice));
		}
	}
	os_unfair_lock_unlock(&live->voice_lock);
}

#pragma mark - Encoding

static void live_queue(Live *live, LivePacket *packet, int connection)
{
	pthread_mutex_lock(&live->lock);
	if(packet.key)
		live->skipping = false;
	if(connection == live->connection && !(packet.video && live->skipping))
	{
		[live->packets addObject:packet];
		pthread_cond_signal(&live->changed);
	}
	pthread_mutex_unlock(&live->lock);
}

static NSData *live_picture_header(CMSampleBufferRef sample)
{
	const uint8_t *sets[2];
	size_t sizes[2];
	CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
	for(size_t i = 0; i < 2; i++)
	{
		if(CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, i, &sets[i], &sizes[i], NULL, NULL) != noErr)
			return nil;
	}
	NSMutableData *header = [NSMutableData dataWithBytes:(uint8_t[]){ 0x17, 0, 0, 0, 0, 1, sets[0][1], sets[0][2], sets[0][3], 0xff, 0xe1 } length:11];
	rtmp_put(header, (uint32_t)sizes[0], 2);
	[header appendBytes:sets[0] length:sizes[0]];
	rtmp_put(header, 1, 1);
	rtmp_put(header, (uint32_t)sizes[1], 2);
	[header appendBytes:sets[1] length:sizes[1]];
	return header;
}

static void live_take_encoded(Live *live, CMSampleBufferRef sample, int connection)
{
	CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
	size_t size = block ? CMBlockBufferGetDataLength(block) : 0;
	if(!size)
		return;
	CFArrayRef about = CMSampleBufferGetSampleAttachmentsArray(sample, false);
	bool key = !about || !CFDictionaryContainsKey(CFArrayGetValueAtIndex(about, 0), kCMSampleAttachmentKey_NotSync);
	NSMutableData *data = [NSMutableData dataWithBytes:(uint8_t[]){ key ? 0x17 : 0x27, 1, 0, 0, 0 } length:5];
	data.length += size;
	CMBlockBufferCopyDataBytes(block, 0, size, (uint8_t *)data.mutableBytes + 5);
	if(key)
	{
		NSData *header = live_picture_header(sample);
		pthread_mutex_lock(&live->lock);
		live->video_header = header;
		pthread_mutex_unlock(&live->lock);
	}
	LivePacket *packet = [LivePacket new];
	packet.data = data;
	packet.time = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sample));
	packet.video = true;
	packet.key = key;
	live_queue(live, packet, connection);
}

static void live_set_bitrate(VTCompressionSessionRef encoder, int bitrate)
{
	VTSessionSetProperty(encoder, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(bitrate));
	// Sites want a steady stream, so no second may go far over.
	VTSessionSetProperty(encoder, kVTCompressionPropertyKey_DataRateLimits, (__bridge CFTypeRef)@[ @(bitrate * 1.2 / 8), @1 ]);
}

static bool live_start_encoder(Live *live)
{
	NSDictionary *hardware = @{ (id)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder : @YES };
	if(VTCompressionSessionCreate(NULL, live->request.width, live->request.height, kCMVideoCodecType_H264, (__bridge CFDictionaryRef)hardware, NULL, NULL, NULL, NULL, &live->encoder) != noErr)
		return false;
	NSDictionary *settings = @{
		(id)kVTCompressionPropertyKey_RealTime : @YES,
		(id)kVTCompressionPropertyKey_AllowFrameReordering : @NO,
		(id)kVTCompressionPropertyKey_ProfileLevel : (id)kVTProfileLevel_H264_High_AutoLevel,
		(id)kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration : @LIVE_KEY_FRAME_S,
		(id)kVTCompressionPropertyKey_MaxKeyFrameInterval : @(LIVE_KEY_FRAME_S * 60),
		(id)kVTCompressionPropertyKey_ExpectedFrameRate : @60,
		(id)kVTCompressionPropertyKey_ColorPrimaries : (id)kCMFormatDescriptionColorPrimaries_ITU_R_709_2,
		(id)kVTCompressionPropertyKey_TransferFunction : (id)kCMFormatDescriptionTransferFunction_ITU_R_709_2,
		(id)kVTCompressionPropertyKey_YCbCrMatrix : (id)kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2,
	};
	for(NSString *name in settings)
		VTSessionSetProperty(live->encoder, (__bridge CFStringRef)name, (__bridge CFTypeRef)settings[name]);
	return VTCompressionSessionPrepareToEncodeFrames(live->encoder) == noErr;
}

/// What viewers see while the screen is hidden.
static CVPixelBufferRef live_make_cover(int width, int height)
{
	CVPixelBufferRef cover = NULL;
	NSDictionary *wanted = @{ (id)kCVPixelBufferIOSurfacePropertiesKey : @{}, (id)kCVPixelBufferCGBitmapContextCompatibilityKey : @YES };
	if(CVPixelBufferCreate(NULL, (size_t)width, (size_t)height, kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)wanted, &cover) != kCVReturnSuccess)
		return NULL;
	CVPixelBufferLockBaseAddress(cover, 0);
	CGColorSpaceRef colors = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	CGContextRef context = CGBitmapContextCreate(CVPixelBufferGetBaseAddress(cover), (size_t)width, (size_t)height, 8, CVPixelBufferGetBytesPerRow(cover), colors, (CGBitmapInfo)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
	CGContextSetRGBFillColor(context, 0.09, 0.09, 0.105, 1);
	CGContextFillRect(context, CGRectMake(0, 0, width, height));
	[NSGraphicsContext saveGraphicsState];
	NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithCGContext:context flipped:NO];
	NSDictionary *look = @{ NSFontAttributeName : [NSFont systemFontOfSize:height / 14.0 weight:NSFontWeightSemibold], NSForegroundColorAttributeName : [NSColor colorWithSRGBRed:0.99 green:0.99 blue:0.99 alpha:1] };
	NSString *words = @"Be right back";
	NSSize size = [words sizeWithAttributes:look];
	[words drawAtPoint:NSMakePoint((width - size.width) / 2, (height - size.height) / 2) withAttributes:look];
	[NSGraphicsContext restoreGraphicsState];
	CGContextRelease(context);
	CGColorSpaceRelease(colors);
	CVPixelBufferUnlockBaseAddress(cover, 0);
	return cover;
}

/// Called on the capture's queue.
static void live_stop_encoders(Live *live)
{
	if(live->encoder)
	{
		VTCompressionSessionInvalidate(live->encoder);
		CFRelease(live->encoder);
	}
	if(live->sound_encoder)
		AudioConverterDispose(live->sound_encoder);
	if(live->cover)
		CVPixelBufferRelease(live->cover);
	live->encoder = NULL;
	live->sound_encoder = NULL;
	live->cover = NULL;
	live->sound = nil;
	live->encoder_bitrate = 0;
}

static void live_picture(Live *live, CVPixelBufferRef frame, double time)
{
	if(!atomic_load(&live->ready))
		return;
	pthread_mutex_lock(&live->lock);
	bool key = live->wants_key;
	int bitrate = live->bitrate, connection = live->connection;
	int every = bitrate < LIVE_SIXTH_BITRATE ? 6 : bitrate < LIVE_FOURTH_BITRATE ? 4 : bitrate < LIVE_HALF_BITRATE ? 2 : 1;
	live->skipped = key || live->skipped + 1 >= every ? 0 : live->skipped + 1;
	if(!live->skipped)
		live->wants_key = false;
	pthread_mutex_unlock(&live->lock);
	if(live->skipped)
		return;
	// An encoder that sat idle would spend the bits it saved all at once.
	if(live->encoder && connection != live->encoder_connection)
	{
		VTCompressionSessionInvalidate(live->encoder);
		CFRelease(live->encoder);
		live->encoder = NULL;
		live->encoder_bitrate = 0;
	}
	if(!live->encoder && !live_start_encoder(live))
		return;
	live->encoder_connection = connection;
	if(bitrate != live->encoder_bitrate)
	{
		live_set_bitrate(live->encoder, bitrate);
		live->encoder_bitrate = bitrate;
	}
	if(atomic_load(&live->hidden))
	{
		if(!live->cover)
			live->cover = live_make_cover(live->request.width, live->request.height);
		if(!live->cover)
			return;
		frame = live->cover;
	}
	NSDictionary *options = key ? @{ (id)kVTEncodeFrameOptionKey_ForceKeyFrame : @YES } : nil;
	VTCompressionSessionEncodeFrameWithOutputHandler(live->encoder, frame, CMTimeMakeWithSeconds(time, 90000), kCMTimeInvalid, (__bridge CFDictionaryRef)options, NULL, ^(OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
		if(status == noErr && sample)
			live_take_encoded(live, sample, connection);
	});
}

static OSStatus live_give_sound(AudioConverterRef converter, UInt32 *packets, AudioBufferList *buffers, AudioStreamPacketDescription **descriptions, void *user)
{
	Live *live = user;
	size_t left = live->sound.length - live->sound_given;
	UInt32 frames = (UInt32)MIN(*packets, left / CAPTURE_SAMPLE_SIZE);
	buffers->mBuffers[0].mData = (uint8_t *)live->sound.mutableBytes + live->sound_given;
	buffers->mBuffers[0].mDataByteSize = frames * CAPTURE_SAMPLE_SIZE;
	live->sound_given += frames * CAPTURE_SAMPLE_SIZE;
	*packets = frames;
	return frames ? noErr : 1;
}

static bool live_start_sound(Live *live, double time)
{
	AudioStreamBasicDescription from = {
		.mSampleRate = CAPTURE_RATE,
		.mFormatID = kAudioFormatLinearPCM,
		.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
		.mBytesPerPacket = CAPTURE_SAMPLE_SIZE,
		.mFramesPerPacket = 1,
		.mBytesPerFrame = CAPTURE_SAMPLE_SIZE,
		.mChannelsPerFrame = CAPTURE_CHANNELS,
		.mBitsPerChannel = 16,
	};
	AudioStreamBasicDescription to = { .mSampleRate = CAPTURE_RATE, .mFormatID = kAudioFormatMPEG4AAC, .mChannelsPerFrame = CAPTURE_CHANNELS, .mFramesPerPacket = LIVE_AAC_FRAMES };
	if(AudioConverterNew(&from, &to, &live->sound_encoder) != noErr)
		return false;
	UInt32 bitrate = LIVE_SOUND_BITRATE;
	AudioConverterSetProperty(live->sound_encoder, kAudioConverterEncodeBitRate, sizeof(bitrate), &bitrate);
	live->sound = [NSMutableData data];
	live->sound_start = time;
	live->sound_packets = 0;
	return true;
}

static void live_sound(Live *live, NSData *samples, double time)
{
	if(!atomic_load(&live->wanted) || (!live->sound_encoder && !live_start_sound(live, time)))
		return;
	NSUInteger had = live->sound.length;
	[live->sound appendData:samples];
	live_mix_voice(live, (int16_t *)((uint8_t *)live->sound.mutableBytes + had), samples.length / CAPTURE_SAMPLE_SIZE);
	pthread_mutex_lock(&live->lock);
	int connection = live->connection;
	pthread_mutex_unlock(&live->lock);
	while(live->sound.length >= LIVE_AAC_FRAMES * CAPTURE_SAMPLE_SIZE)
	{
		uint8_t out[2048];
		AudioBufferList buffers = { .mNumberBuffers = 1, .mBuffers = { { .mNumberChannels = CAPTURE_CHANNELS, .mDataByteSize = sizeof(out), .mData = out } } };
		AudioStreamPacketDescription about;
		UInt32 count = 1;
		live->sound_given = 0;
		OSStatus status = AudioConverterFillComplexBuffer(live->sound_encoder, live_give_sound, live, &count, &buffers, &about);
		[live->sound replaceBytesInRange:NSMakeRange(0, live->sound_given) withBytes:NULL length:0];
		if((status != noErr && status != 1) || !count)
			break;
		LivePacket *packet = [LivePacket new];
		NSMutableData *data = [NSMutableData dataWithBytes:(uint8_t[]){ 0xaf, 1 } length:2];
		[data appendBytes:out + about.mStartOffset length:about.mDataByteSize];
		packet.data = data;
		packet.time = live->sound_start + (double)(live->sound_packets * LIVE_AAC_FRAMES - LIVE_AAC_PRIMING) / CAPTURE_RATE;
		live->sound_packets++;
		if(atomic_load(&live->ready))
			live_queue(live, packet, connection);
	}
}

#pragma mark - Sending

/// Waits for the next packet, or returns nil when there is none for a while.
static LivePacket *live_next(Live *live, double *behind)
{
	LivePacket *packet = nil;
	pthread_mutex_lock(&live->lock);
	if(!live->packets.count)
	{
		struct timespec most = { .tv_nsec = 100 * NSEC_PER_MSEC };
		pthread_cond_timedwait_relative_np(&live->changed, &live->lock, &most);
	}
	if(live->packets.count)
	{
		packet = live->packets[0];
		*behind = live->packets.lastObject.time - packet.time;
		[live->packets removeObjectAtIndex:0];
	}
	pthread_mutex_unlock(&live->lock);
	return packet;
}

/// Starts over with an empty queue. The next picture is a whole one.
static void live_restart(Live *live)
{
	pthread_mutex_lock(&live->lock);
	live->connection++;
	[live->packets removeAllObjects];
	live->video_header = nil;
	live->wants_key = true;
	pthread_mutex_unlock(&live->lock);
}

/// Drops the pictures that wait and keeps the sound. The next picture is a whole one.
static void live_drop_pictures(Live *live)
{
	pthread_mutex_lock(&live->lock);
	[live->packets filterUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(LivePacket *packet, NSDictionary *unused) { return !packet.video; }]];
	live->skipping = true;
	live->wants_key = true;
	pthread_mutex_unlock(&live->lock);
}

static size_t live_waiting(Live *live)
{
	size_t size = 0;
	pthread_mutex_lock(&live->lock);
	for(LivePacket *packet in live->packets)
		size += packet.data.length;
	pthread_mutex_unlock(&live->lock);
	return size;
}

static bool live_send_about(Rtmp *rtmp, const LiveRequest *request)
{
	NSDictionary *about = @{
		@"width" : @(request->width), @"height" : @(request->height), @"framerate" : @60,
		@"videocodecid" : @7, @"videodatarate" : @(request->bitrate / 1000),
		@"audiocodecid" : @10, @"audiodatarate" : @(LIVE_SOUND_BITRATE / 1000), @"audiosamplerate" : @CAPTURE_RATE, @"audiosamplesize" : @16, @"stereo" : @YES,
		@"encoder" : @"Another",
	};
	const uint8_t sound[] = { 0xaf, 0, 0x11, 0x90 };
	return rtmp_send(rtmp, 4, RTMP_DATA, 0, rtmp->stream, amf(@[ @"@setDataFrame", @"onMetaData", about ]))
		&& rtmp_send(rtmp, 4, RTMP_AUDIO, 0, rtmp->stream, [NSData dataWithBytes:sound length:sizeof(sound)]);
}

/// Returns whether that is still less than was asked for.
static bool live_aim(Live *live, double bitrate)
{
	pthread_mutex_lock(&live->lock);
	live->bitrate = (int)MAX(LIVE_LEAST_BITRATE, MIN(live->request.bitrate, bitrate));
	bool less = live->bitrate < live->request.bitrate;
	pthread_mutex_unlock(&live->lock);
	return less;
}

/// Sends until the connection drops or the stream is no longer wanted.
static void live_send(Live *live, Rtmp *rtmp)
{
	NSData *header = nil;
	double base = 0, lowered = 0, calm = capture_now(), behind = 0, since = calm, raised = 0, patience = LIVE_RAISE_AFTER_S;
	size_t carried = 0;
	bool slow = false, dropping = false;
	if(!live_send_about(rtmp, &live->request))
		return;
	while(atomic_load(&live->wanted) && rtmp_listen(rtmp))
	{
		@autoreleasepool
		{
			LivePacket *packet = live_next(live, &behind);
			double now = capture_now();
			if(!packet || (!base && !packet.key) || (base && packet.time < base))
				continue;
			if(behind > LIVE_LOST_S)
			{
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
				double speed = carried * 8 / MAX(now - since, 0.1);
				live_aim(live, speed * LIVE_SHARE - LIVE_SOUND_BITRATE);
				if(raised && now - raised < LIVE_REGRET_S)
					patience = MIN(patience * 2, LIVE_RAISE_MOST_S);
				lowered = now;
				if(!slow)
					live->report(@"slow", nil);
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
					live->report(@"good", nil);
			}
			carried += packet.data.length;
			if(!base)
				base = packet.time;
			uint32_t time = (uint32_t)llround((packet.time - base) * 1000);
			if(packet.key)
			{
				pthread_mutex_lock(&live->lock);
				NSData *newest = live->video_header;
				pthread_mutex_unlock(&live->lock);
				if(newest && ![newest isEqualToData:header])
				{
					header = newest;
					if(!rtmp_send(rtmp, 6, RTMP_VIDEO, time, rtmp->stream, header))
						return;
				}
			}
			if(!rtmp_send(rtmp, packet.video ? 6 : 4, packet.video ? RTMP_VIDEO : RTMP_AUDIO, time, rtmp->stream, packet.data))
				return;
		}
	}
}

static void live_run(Live *live)
{
	bool proven = false;
	double lost = 0;
	NSString *failure = nil;
	live->report(@"connecting", nil);
	while(atomic_load(&live->wanted))
	{
		@autoreleasepool
		{
			Rtmp rtmp;
			RtmpResult result = rtmp_open(&rtmp, live->request.url, live->request.key, live->request.authorities);
			double began = capture_now();
			if(result == RTMP_READY && atomic_load(&live->wanted))
			{
				live_restart(live);
				atomic_store(&live->ready, true);
				live->report(@"on", nil);
				live_send(live, &rtmp);
				atomic_store(&live->ready, false);
			}
			double lasted = result == RTMP_READY ? capture_now() - began : 0;
			if(atomic_load(&live->wanted))
				rtmp_close(&rtmp);
			else
				rtmp_finish(&rtmp, live->request.key);
			if(lasted > LIVE_PROVEN_S)
			{
				proven = true;
				lost = 0;
			}
			if(!proven && atomic_load(&live->wanted))
			{
				failure = result == RTMP_UNREACHABLE ? @"unreachable" : @"key";
				break;
			}
		}
		if(!lost)
		{
			lost = capture_now();
			if(atomic_load(&live->wanted))
				live->report(@"reconnecting", nil);
		}
		if(capture_now() - lost > LIVE_GIVE_UP_S)
		{
			failure = @"lost";
			break;
		}
		for(int i = 0; i < 20 && atomic_load(&live->wanted); i++)
			usleep(100 * 1000);
	}
	atomic_store(&live->wanted, false);
	atomic_store(&live->running, false);
	live->report(@"off", failure);
}

/// Returns false when a stream is already going.
static bool live_start(Live *live, LiveRequest request, void (^report)(NSString *state, NSString *reason))
{
	if(atomic_exchange(&live->running, true))
		return false;
	live->request = request;
	live->report = report;
	live->bitrate = request.bitrate;
	atomic_store(&live->hidden, false);
	atomic_store(&live->wanted, true);
	NSThread *thread = [[NSThread alloc] initWithBlock:^{ live_run(live); }];
	thread.qualityOfService = NSQualityOfServiceUtility;
	[thread start];
	return true;
}

/// Asks the stream to end. It reports back when it has.
static void live_stop(Live *live)
{
	atomic_store(&live->wanted, false);
}
