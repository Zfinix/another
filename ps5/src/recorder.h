// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// Saves the game as an MP4. The console sends a whole picture only when asked, which would leave a
// file nobody can skip through, so the Mac's video chip encodes the frames again.

#pragma once

#include "capture.h"

#define RECORDER_KEY_FRAME_S 2
#define RECORDER_FINISH_S 2

typedef struct
{
	int width;
	int height;
	int bitrate;
} RecorderQuality;

/// Everything here runs on the capture's queue.
typedef struct
{
	__strong AVAssetWriter *writer;
	__strong AVAssetWriterInput *video;
	__strong AVAssetWriterInput *audio;
	__strong AVAssetWriterInputPixelBufferAdaptor *frames;
	CMAudioFormatDescriptionRef audio_format;
	double started;
	bool has_sound;
	int64_t audio_frames;
	__strong void (^ended)(NSString *path, NSString *error);
	/// Files still being closed.
	__strong dispatch_group_t closing;
} Recorder;

static bool recorder_on(const Recorder *recorder)
{
	return recorder->writer != nil;
}

/// Closes the file and reports it when that is done.
static void recorder_stop(Recorder *recorder)
{
	AVAssetWriter *writer = recorder->writer;
	void (^ended)(NSString *, NSString *) = recorder->ended;
	if(!writer)
		return;
	recorder->writer = nil;
	recorder->ended = nil;
	if(recorder->audio_format)
		CFRelease(recorder->audio_format);
	recorder->audio_format = NULL;
	if(!recorder->started)
	{
		[writer cancelWriting];
		ended(nil, @"The PS5 did not send a picture to record");
		return;
	}
	NSError *failure = writer.status == AVAssetWriterStatusFailed ? writer.error : nil;
	if(failure)
	{
		ended(nil, failure.localizedDescription);
		return;
	}
	[recorder->video markAsFinished];
	[recorder->audio markAsFinished];
	dispatch_group_t closing = recorder->closing;
	dispatch_group_enter(closing);
	[writer finishWritingWithCompletionHandler:^{
		bool saved = writer.status == AVAssetWriterStatusCompleted;
		ended(saved ? writer.outputURL.path : nil, saved ? nil : writer.error.localizedDescription ?: @"Could not finish the recording");
		dispatch_group_leave(closing);
	}];
}

/// Returns why the recording could not start, or nil.
static NSString *recorder_start(Recorder *recorder, NSString *path, RecorderQuality quality, void (^ended)(NSString *, NSString *))
{
	NSError *error = nil;
	NSURL *url = [NSURL fileURLWithPath:path];
	[NSFileManager.defaultManager createDirectoryAtURL:url.URLByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil];
	AVAssetWriter *writer = [AVAssetWriter assetWriterWithURL:url fileType:AVFileTypeMPEG4 error:&error];
	if(!writer)
		return error.localizedDescription;
	// A crash then costs the last seconds and not the whole file.
	writer.movieFragmentInterval = CMTimeMake(5, 1);
	recorder->video = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:@{
		AVVideoCodecKey : AVVideoCodecTypeH264,
		AVVideoWidthKey : @(quality.width),
		AVVideoHeightKey : @(quality.height),
		AVVideoColorPropertiesKey : @{
			AVVideoColorPrimariesKey : AVVideoColorPrimaries_ITU_R_709_2,
			AVVideoTransferFunctionKey : AVVideoTransferFunction_ITU_R_709_2,
			AVVideoYCbCrMatrixKey : AVVideoYCbCrMatrix_ITU_R_709_2,
		},
		AVVideoCompressionPropertiesKey : @{
			AVVideoAverageBitRateKey : @(quality.bitrate),
			AVVideoMaxKeyFrameIntervalDurationKey : @RECORDER_KEY_FRAME_S,
			AVVideoAllowFrameReorderingKey : @NO,
			AVVideoExpectedSourceFrameRateKey : @60,
			AVVideoProfileLevelKey : AVVideoProfileLevelH264HighAutoLevel,
		},
	}];
	recorder->audio = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeAudio outputSettings:@{
		AVFormatIDKey : @(kAudioFormatMPEG4AAC),
		AVSampleRateKey : @CAPTURE_RATE,
		AVNumberOfChannelsKey : @CAPTURE_CHANNELS,
		AVEncoderBitRateKey : @192000,
	}];
	recorder->video.expectsMediaDataInRealTime = YES;
	recorder->audio.expectsMediaDataInRealTime = YES;
	recorder->frames = [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:recorder->video sourcePixelBufferAttributes:nil];
	[writer addInput:recorder->video];
	[writer addInput:recorder->audio];
	if(![writer startWriting])
		return writer.error.localizedDescription;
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
	CMAudioFormatDescriptionCreate(NULL, &sound, 0, NULL, 0, NULL, NULL, &recorder->audio_format);
	if(!recorder->closing)
		recorder->closing = dispatch_group_create();
	recorder->ended = ended;
	recorder->started = 0;
	recorder->has_sound = false;
	recorder->writer = writer;
	return nil;
}

static void recorder_picture(Recorder *recorder, CVPixelBufferRef frame, double time)
{
	if(!recorder->writer)
		return;
	if(!recorder->started)
	{
		recorder->started = time;
		[recorder->writer startSessionAtSourceTime:kCMTimeZero];
	}
	if(recorder->video.readyForMoreMediaData)
		[recorder->frames appendPixelBuffer:frame withPresentationTime:CMTimeMakeWithSeconds(time - recorder->started, 90000)];
	if(recorder->writer.status == AVAssetWriterStatusFailed)
		recorder_stop(recorder);
}

static void recorder_sound(Recorder *recorder, NSData *samples, double time)
{
	if(!recorder->writer || !recorder->started || time < recorder->started)
		return;
	if(!recorder->has_sound)
	{
		recorder->has_sound = true;
		recorder->audio_frames = llround((time - recorder->started) * CAPTURE_RATE);
	}
	CMBlockBufferRef block = NULL;
	CMSampleBufferRef sample = NULL;
	if(CMBlockBufferCreateWithMemoryBlock(NULL, NULL, samples.length, NULL, NULL, 0, samples.length, kCMBlockBufferAssureMemoryNowFlag, &block) != noErr)
		return;
	CMBlockBufferReplaceDataBytes(samples.bytes, block, 0, samples.length);
	CMItemCount count = (CMItemCount)(samples.length / CAPTURE_SAMPLE_SIZE);
	CMAudioSampleBufferCreateReadyWithPacketDescriptions(NULL, block, recorder->audio_format, count, CMTimeMake(recorder->audio_frames, CAPTURE_RATE), NULL, &sample);
	CFRelease(block);
	if(!sample)
		return;
	if(recorder->audio.readyForMoreMediaData)
		[recorder->audio appendSampleBuffer:sample];
	recorder->audio_frames += count;
	CFRelease(sample);
}

/// Waits for files that are still being closed. Called when the helper is about to quit.
static void recorder_wait(Recorder *recorder)
{
	if(recorder->closing)
		dispatch_group_wait(recorder->closing, dispatch_time(DISPATCH_TIME_NOW, RECORDER_FINISH_S * NSEC_PER_SEC));
}
