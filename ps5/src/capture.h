// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// Decodes the console's picture once for everything that saves or sends it, on a queue of its own
// so the game never waits. Picture and sound come out with times on the Mac's clock.

#pragma once

#import <AVFoundation/AVFoundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include <stdatomic.h>
#include <stdbool.h>

#define CAPTURE_RATE 48000
#define CAPTURE_CHANNELS 2
#define CAPTURE_SAMPLE_SIZE (sizeof(int16_t) * CAPTURE_CHANNELS)
/// Pictures waiting to be decoded before some are skipped, about two seconds.
#define CAPTURE_MOST_WAITING 120
/// How far sound may drift from the picture before it is lined up again.
#define CAPTURE_SOUND_SLIP_S 0.04

typedef struct
{
	dispatch_queue_t queue;
	/// Read from any thread.
	atomic_bool on;
	atomic_int waiting;
	/// Pictures only change the one before them, so nothing can be shown until a whole one comes.
	atomic_bool needs_key;

	// Only `queue` touches these.
	bool h265;
	CMVideoFormatDescriptionRef format;
	VTDecompressionSessionRef decoder;
	bool has_picture;
	double picture_offset;
	double picture_last;
	double sound_start;
	int64_t sound_frames;
	double sound_slip;

	/// Called on `queue`. Sound comes without gaps, as 16-bit stereo.
	void (*picture)(CVPixelBufferRef frame, double time);
	void (*sound)(NSData *samples, double time);
} Capture;

static inline double capture_now(void)
{
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
}

static void capture_drop_decoder(Capture *capture)
{
	if(capture->decoder)
	{
		VTDecompressionSessionInvalidate(capture->decoder);
		CFRelease(capture->decoder);
	}
	if(capture->format)
		CFRelease(capture->format);
	capture->decoder = NULL;
	capture->format = NULL;
}

/// Finds the next unit in an Annex B stream, moving `at` past it.
static bool capture_next_unit(const uint8_t *data, size_t size, size_t *at, const uint8_t **unit, size_t *length)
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

static void capture_set_format(Capture *capture, NSData *config)
{
	const uint8_t *sets[8];
	size_t sizes[8], count = 0, at = 0;
	while(count < 8 && capture_next_unit(config.bytes, config.length, &at, &sets[count], &sizes[count]))
	{
		int type = capture->h265 ? (sets[count][0] >> 1) & 0x3f : sets[count][0] & 0x1f;
		if(capture->h265 ? type >= 32 && type <= 34 : type == 7 || type == 8)
			count++;
	}
	CMVideoFormatDescriptionRef format = NULL;
	if(capture->h265)
		CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, count, sets, sizes, 4, NULL, &format);
	else
		CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, count, sets, sizes, 4, &format);
	if(!format)
		return;
	if(capture->decoder && VTDecompressionSessionCanAcceptFormatDescription(capture->decoder, format))
	{
		CFRelease(capture->format);
		capture->format = format;
		return;
	}
	capture_drop_decoder(capture);
	capture->format = format;
	NSDictionary *wanted = @{
		(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
		(id)kCVPixelBufferIOSurfacePropertiesKey : @{},
	};
	VTDecompressionSessionCreate(NULL, format, NULL, (__bridge CFDictionaryRef)wanted, NULL, &capture->decoder);
}

/// Starts decoding if it is not already. Called on `queue`.
static void capture_begin(Capture *capture, NSData *config, bool h265)
{
	if(atomic_load(&capture->on))
		return;
	capture->h265 = h265;
	capture->has_picture = false;
	capture->picture_last = 0;
	capture->sound_start = 0;
	if(config)
		capture_set_format(capture, config);
	atomic_store(&capture->needs_key, true);
	atomic_store(&capture->on, true);
}

/// Called on `queue`.
static void capture_end(Capture *capture)
{
	atomic_store(&capture->on, false);
	atomic_store(&capture->needs_key, false);
	capture_drop_decoder(capture);
}

static CVPixelBufferRef capture_decode(Capture *capture, NSData *picture)
{
	NSMutableData *units = [NSMutableData dataWithCapacity:picture.length + 16];
	const uint8_t *unit;
	size_t length, at = 0;
	while(capture_next_unit(picture.bytes, picture.length, &at, &unit, &length))
	{
		uint32_t size = CFSwapInt32HostToBig((uint32_t)length);
		[units appendBytes:&size length:sizeof(size)];
		[units appendBytes:unit length:length];
	}
	CMBlockBufferRef block = NULL;
	CMSampleBufferRef sample = NULL;
	size_t size = units.length;
	if(CMBlockBufferCreateWithMemoryBlock(NULL, NULL, size, NULL, NULL, 0, size, kCMBlockBufferAssureMemoryNowFlag, &block) != noErr)
		return NULL;
	CMBlockBufferReplaceDataBytes(units.bytes, block, 0, size);
	CMSampleBufferCreateReady(NULL, block, capture->format, 1, 0, NULL, 1, &size, &sample);
	CFRelease(block);
	if(!sample)
		return NULL;
	__block CVPixelBufferRef decoded = NULL;
	VTDecompressionSessionDecodeFrameWithOutputHandler(capture->decoder, sample, 0, NULL, ^(OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime pts, CMTime duration) {
		if(status == noErr && image)
			decoded = (CVPixelBufferRef)CFRetain(image);
	});
	CFRelease(sample);
	return decoded;
}

static void capture_take_picture(Capture *capture, NSData *picture, bool key, double time, double arrived)
{
	if(!capture->decoder || (!capture->has_picture && !key))
		return;
	CVPixelBufferRef decoded = capture_decode(capture, picture);
	if(!decoded)
		return;
	if(!capture->has_picture)
	{
		capture->has_picture = true;
		capture->picture_offset = arrived - time;
	}
	// The console's count is even but runs at its own speed, so it is pulled slowly to the Mac's clock.
	capture->picture_offset += (arrived - time - capture->picture_offset) * 0.005;
	double shown = time + capture->picture_offset;
	if(shown > capture->picture_last)
	{
		capture->picture_last = shown;
		capture->picture(decoded, shown);
	}
	CFRelease(decoded);
}

static void capture_take_sound(Capture *capture, NSData *samples, double arrived)
{
	if(!capture->sound_start)
	{
		capture->sound_start = arrived;
		capture->sound_frames = 0;
		capture->sound_slip = 0;
	}
	double time = capture->sound_start + (double)capture->sound_frames / CAPTURE_RATE;
	capture->sound_slip += (arrived - time - capture->sound_slip) * 0.01;
	if(capture->sound_slip < -CAPTURE_SOUND_SLIP_S)
	{
		capture->sound_slip += (double)(samples.length / CAPTURE_SAMPLE_SIZE) / CAPTURE_RATE;
		return;
	}
	if(capture->sound_slip > CAPTURE_SOUND_SLIP_S)
	{
		NSMutableData *filled = [NSMutableData dataWithLength:(NSUInteger)(capture->sound_slip * CAPTURE_RATE) * CAPTURE_SAMPLE_SIZE];
		[filled appendData:samples];
		samples = filled;
		capture->sound_slip = 0;
	}
	capture->sound_frames += (int64_t)(samples.length / CAPTURE_SAMPLE_SIZE);
	capture->sound(samples, time);
}

/// Hands over one video packet from the console, with its parameter sets when they are new.
static void capture_video(Capture *capture, const uint8_t *data, size_t size, bool config, bool key, double time)
{
	if(!atomic_load(&capture->on) || (!config && !key && atomic_load(&capture->needs_key)))
		return;
	if(atomic_load(&capture->waiting) >= CAPTURE_MOST_WAITING)
	{
		atomic_store(&capture->needs_key, true);
		return;
	}
	if(key)
		atomic_store(&capture->needs_key, false);
	atomic_fetch_add(&capture->waiting, 1);
	double arrived = capture_now();
	NSData *packet = [NSData dataWithBytes:data length:size];
	dispatch_async(capture->queue, ^{
		@autoreleasepool
		{
			if(atomic_load(&capture->on) && config)
				capture_set_format(capture, packet);
			else if(atomic_load(&capture->on))
				capture_take_picture(capture, packet, key, time, arrived);
		}
		atomic_fetch_sub(&capture->waiting, 1);
	});
}

static void capture_audio(Capture *capture, const int16_t *samples, size_t frames)
{
	if(!atomic_load(&capture->on))
		return;
	double arrived = capture_now();
	NSData *packet = [NSData dataWithBytes:samples length:frames * CAPTURE_SAMPLE_SIZE];
	dispatch_async(capture->queue, ^{
		@autoreleasepool
		{
			if(atomic_load(&capture->on))
				capture_take_sound(capture, packet, arrived);
		}
	});
}
