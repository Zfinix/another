// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// Keeps the last half minute of the game in memory, so a moment can be saved after it happened.

#pragma once

#include "capture.h"

#define CLIP_LENGTH_S 30
#define CLIP_KEY_FRAME_S 1
#define CLIP_WIDTH 1920
#define CLIP_HEIGHT 1080
#define CLIP_BITRATE 16000000
/// Pictures the encoder may hold before some are skipped, so it never slows the game down.
#define CLIP_MOST_ENCODING 8

@interface ClipSound : NSObject
{
@public
	NSData *samples;
	double time;
}
@end

@implementation ClipSound
@end

/// Everything here runs on the capture's queue.
typedef struct
{
	dispatch_queue_t queue;
	bool on;
	VTCompressionSessionRef encoder;
	/// Tells pictures from an encoder that is gone apart.
	int run;
	int encoding;
	/// CMSampleBuffers, the first one always a whole picture.
	__strong NSMutableArray *pictures;
	__strong NSMutableArray<ClipSound *> *sounds;
	/// Files still being written.
	__strong dispatch_group_t saving;
} Clips;

static void clips_init(Clips *clips, dispatch_queue_t queue)
{
	clips->queue = queue;
	clips->saving = dispatch_group_create();
}

static double clip_time(id picture)
{
	return CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp((__bridge CMSampleBufferRef)picture));
}

static bool clip_is_whole(id picture)
{
	CFArrayRef about = CMSampleBufferGetSampleAttachmentsArray((__bridge CMSampleBufferRef)picture, false);
	return !about || !CFDictionaryContainsKey(CFArrayGetValueAtIndex(about, 0), kCMSampleAttachmentKey_NotSync);
}

static void clips_set(Clips *clips, bool on)
{
	if(clips->on == on)
		return;
	clips->on = on;
	clips->run++;
	clips->encoding = 0;
	clips->pictures = on ? [NSMutableArray array] : nil;
	clips->sounds = on ? [NSMutableArray array] : nil;
	if(clips->encoder)
	{
		VTCompressionSessionInvalidate(clips->encoder);
		CFRelease(clips->encoder);
		clips->encoder = NULL;
	}
}

static bool clips_start_encoder(Clips *clips)
{
	NSDictionary *hardware = @{ (id)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder : @YES };
	if(VTCompressionSessionCreate(NULL, CLIP_WIDTH, CLIP_HEIGHT, kCMVideoCodecType_H264, (__bridge CFDictionaryRef)hardware, NULL, NULL, NULL, NULL, &clips->encoder) != noErr)
		return false;
	NSDictionary *settings = @{
		(id)kVTCompressionPropertyKey_RealTime : @YES,
		(id)kVTCompressionPropertyKey_AllowFrameReordering : @NO,
		(id)kVTCompressionPropertyKey_ProfileLevel : (id)kVTProfileLevel_H264_High_AutoLevel,
		(id)kVTCompressionPropertyKey_AverageBitRate : @CLIP_BITRATE,
		(id)kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration : @CLIP_KEY_FRAME_S,
		(id)kVTCompressionPropertyKey_ExpectedFrameRate : @60,
		(id)kVTCompressionPropertyKey_ColorPrimaries : (id)kCMFormatDescriptionColorPrimaries_ITU_R_709_2,
		(id)kVTCompressionPropertyKey_TransferFunction : (id)kCMFormatDescriptionTransferFunction_ITU_R_709_2,
		(id)kVTCompressionPropertyKey_YCbCrMatrix : (id)kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2,
	};
	for(NSString *name in settings)
		VTSessionSetProperty(clips->encoder, (__bridge CFStringRef)name, (__bridge CFTypeRef)settings[name]);
	return VTCompressionSessionPrepareToEncodeFrames(clips->encoder) == noErr;
}

/// Drops whatever is no longer needed to show the last half minute.
static void clips_trim(Clips *clips)
{
	double oldest = clip_time(clips->pictures.lastObject) - CLIP_LENGTH_S;
	NSUInteger first = 0;
	for(NSUInteger i = 1; i < clips->pictures.count && clip_time(clips->pictures[i]) <= oldest; i++)
	{
		if(clip_is_whole(clips->pictures[i]))
			first = i;
	}
	[clips->pictures removeObjectsInRange:NSMakeRange(0, first)];
	double start = clip_time(clips->pictures.firstObject);
	NSUInteger silent = 0;
	while(silent < clips->sounds.count && clips->sounds[silent]->time < start)
		silent++;
	[clips->sounds removeObjectsInRange:NSMakeRange(0, silent)];
}

static void clips_picture(Clips *clips, CVPixelBufferRef frame, double time)
{
	if(!clips->on || clips->encoding >= CLIP_MOST_ENCODING || (!clips->encoder && !clips_start_encoder(clips)))
		return;
	int run = clips->run;
	clips->encoding++;
	OSStatus given = VTCompressionSessionEncodeFrameWithOutputHandler(clips->encoder, frame, CMTimeMakeWithSeconds(time, 90000), kCMTimeInvalid, NULL, NULL, ^(OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
		id picture = status == noErr ? (__bridge id)sample : nil;
		dispatch_async(clips->queue, ^{
			if(clips->run != run)
				return;
			clips->encoding--;
			if(!picture || (!clips->pictures.count && !clip_is_whole(picture)))
				return;
			[clips->pictures addObject:picture];
			if(clip_is_whole(picture))
				clips_trim(clips);
		});
	});
	if(given != noErr)
		clips->encoding--;
}

static void clips_sound(Clips *clips, NSData *samples, double time)
{
	if(!clips->on)
		return;
	ClipSound *sound = [ClipSound new];
	sound->samples = samples;
	sound->time = time;
	[clips->sounds addObject:sound];
}

/// Hands an input its samples one after another, as fast as it takes them.
static void clip_feed(AVAssetWriterInput *input, dispatch_group_t done, NSUInteger count, CMSampleBufferRef (^sample)(NSUInteger at))
{
	dispatch_queue_t queue = dispatch_queue_create("another.clip", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
	__block NSUInteger at = 0;
	__block bool finished = false;
	dispatch_group_enter(done);
	[input requestMediaDataWhenReadyOnQueue:queue usingBlock:^{
		bool failed = false;
		while(!finished && !failed && at < count && input.readyForMoreMediaData)
		{
			CMSampleBufferRef next = sample(at++);
			failed = next && ![input appendSampleBuffer:next];
			if(next)
				CFRelease(next);
		}
		if(finished || (at < count && !failed))
			return;
		finished = true;
		[input markAsFinished];
		dispatch_group_leave(done);
	}];
}

static CMSampleBufferRef clip_make_sound(NSData *samples, CMAudioFormatDescriptionRef format, int64_t frame)
{
	CMBlockBufferRef block = NULL;
	CMSampleBufferRef sample = NULL;
	if(CMBlockBufferCreateWithMemoryBlock(NULL, NULL, samples.length, NULL, NULL, 0, samples.length, kCMBlockBufferAssureMemoryNowFlag, &block) != noErr)
		return NULL;
	CMBlockBufferReplaceDataBytes(samples.bytes, block, 0, samples.length);
	CMAudioSampleBufferCreateReadyWithPacketDescriptions(NULL, block, format, (CMItemCount)(samples.length / CAPTURE_SAMPLE_SIZE), CMTimeMake(frame, CAPTURE_RATE), NULL, &sample);
	CFRelease(block);
	return sample;
}

/// Writes the last half minute to a file, while the game carries on being kept.
static void clips_save(Clips *clips, NSString *path, void (^ended)(NSString *path, NSString *error))
{
	NSArray *pictures = [clips->pictures copy];
	NSArray<ClipSound *> *sounds = [clips->sounds copy];
	if(!pictures.count)
	{
		ended(nil, @"There is nothing to save yet");
		return;
	}
	dispatch_group_t saving = clips->saving;
	dispatch_group_async(saving, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		NSError *error = nil;
		NSURL *url = [NSURL fileURLWithPath:path];
		[NSFileManager.defaultManager createDirectoryAtURL:url.URLByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil];
		AVAssetWriter *writer = [AVAssetWriter assetWriterWithURL:url fileType:AVFileTypeMPEG4 error:&error];
		if(!writer)
		{
			ended(nil, error.localizedDescription);
			return;
		}
		writer.shouldOptimizeForNetworkUse = YES;
		CMFormatDescriptionRef kind = CMSampleBufferGetFormatDescription((__bridge CMSampleBufferRef)pictures[0]);
		AVAssetWriterInput *video = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:nil sourceFormatHint:kind];
		AVAssetWriterInput *audio = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeAudio outputSettings:@{
			AVFormatIDKey : @(kAudioFormatMPEG4AAC),
			AVSampleRateKey : @CAPTURE_RATE,
			AVNumberOfChannelsKey : @CAPTURE_CHANNELS,
			AVEncoderBitRateKey : @192000,
		}];
		[writer addInput:video];
		if(sounds.count)
			[writer addInput:audio];
		if(![writer startWriting])
		{
			ended(nil, writer.error.localizedDescription);
			return;
		}
		double start = clip_time(pictures[0]);
		[writer startSessionAtSourceTime:CMSampleBufferGetPresentationTimeStamp((__bridge CMSampleBufferRef)pictures[0])];
		dispatch_group_t fed = dispatch_group_create();
		clip_feed(video, fed, pictures.count, ^CMSampleBufferRef(NSUInteger at) {
			return (CMSampleBufferRef)CFRetain((__bridge CMSampleBufferRef)pictures[at]);
		});
		AudioStreamBasicDescription sound = {
			.mSampleRate = CAPTURE_RATE,
			.mFormatID = kAudioFormatLinearPCM,
			.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
			.mBytesPerPacket = CAPTURE_SAMPLE_SIZE,
			.mFramesPerPacket = 1,
			.mBytesPerFrame = CAPTURE_SAMPLE_SIZE,
			.mChannelsPerFrame = CAPTURE_CHANNELS,
			.mBitsPerChannel = 16,
		};
		CMAudioFormatDescriptionRef format = NULL;
		CMAudioFormatDescriptionCreate(NULL, &sound, 0, NULL, 0, NULL, NULL, &format);
		if(sounds.count)
		{
			__block int64_t frame = llround(sounds[0]->time * CAPTURE_RATE);
			clip_feed(audio, fed, sounds.count, ^CMSampleBufferRef(NSUInteger at) {
				ClipSound *next = sounds[at];
				CMSampleBufferRef sample = next->time < start ? NULL : clip_make_sound(next->samples, format, frame);
				frame += (int64_t)(next->samples.length / CAPTURE_SAMPLE_SIZE);
				return sample;
			});
		}
		dispatch_group_wait(fed, DISPATCH_TIME_FOREVER);
		CFRelease(format);
		dispatch_semaphore_t closed = dispatch_semaphore_create(0);
		[writer finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(closed); }];
		dispatch_semaphore_wait(closed, DISPATCH_TIME_FOREVER);
		bool saved = writer.status == AVAssetWriterStatusCompleted;
		ended(saved ? path : nil, saved ? nil : writer.error.localizedDescription ?: @"Could not save the clip");
	});
}

/// Waits for clips that are still being written. Called when the helper is about to quit.
static void clips_wait(Clips *clips)
{
	dispatch_group_wait(clips->saving, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
}
