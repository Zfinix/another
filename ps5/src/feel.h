// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// Lets the player feel the game: vibration on any controller, and trigger resistance on a DualSense.
// Reports go out from a queue of their own, so a slow controller never holds up the stream.

#pragma once

#import <CoreHaptics/CoreHaptics.h>
#import <Foundation/Foundation.h>
#import <GameController/GameController.h>
#import <IOKit/hid/IOHIDManager.h>

#include <math.h>
#include <stdbool.h>
#include <zlib.h>

#define FEEL_USB_REPORT 0x02
#define FEEL_BLUETOOTH_REPORT 0x31
#define FEEL_REPORT_SIZE 78
#define FEEL_TRIGGER_SIZE 11
#define FEEL_TRIGGER_OFF 0x05
#define FEEL_FIRMWARE_REPORT 0x20
/// Firmware from here on has its own switch for vibration, and ignores the first one.
#define FEEL_NEW_FIRMWARE 0x0224

/// PS5 games send most vibration as sound, 3000 stereo samples a second.
#define FEEL_RATE 3000.0
#define FEEL_SPLIT_HZ 100.0
#define FEEL_LEAST 0.004
#define FEEL_GAIN 2.2
/// Packets of 10 ms that make up one step of vibration.
#define FEEL_PACKETS 2
#define FEEL_STALE_NS (100 * NSEC_PER_MSEC)
#define FEEL_LOOP_S 30.0

/// The heavy motor on the left, and the light one on the right. 0 to 1.
typedef struct
{
	double heavy;
	double light;
} FeelLevel;

typedef struct
{
	dispatch_queue_t queue;

	// Only the network thread touches these.
	double low[2];
	double heavy_sum[2];
	double light_sum[2];
	size_t samples;
	int packets;
	bool was_still;

	// Only `queue` touches the rest.
	IOHIDDeviceRef device;
	bool bluetooth;
	bool new_firmware;
	GCController *other;
	CHHapticEngine *engines[2];
	id<CHHapticAdvancedPatternPlayer> motors[2];

	bool active;
	double strength;
	bool triggers_on;
	/// What the console's own settings allow.
	double console_strength;
	int console_triggers;

	FeelLevel rumble;
	FeelLevel haptic;
	uint64_t haptic_count;
	uint8_t trigger[2][FEEL_TRIGGER_SIZE];

	uint8_t sent_motors[2];
	uint8_t sent_triggers[2][FEEL_TRIGGER_SIZE];
	uint8_t sent_power;
	bool triggers_known;
} Feel;

/// Starts a report for a DualSense, and says where its settings go.
static uint8_t *feel_report(uint8_t report[FEEL_REPORT_SIZE], bool bluetooth)
{
	memset(report, 0, FEEL_REPORT_SIZE);
	return report + (bluetooth ? 3 : 1);
}

/// Finishes a report, and returns how long it is.
static size_t feel_seal(uint8_t report[FEEL_REPORT_SIZE], bool bluetooth)
{
	static atomic_uchar sequence;
	if(!bluetooth)
	{
		report[0] = FEEL_USB_REPORT;
		return 48;
	}
	report[0] = FEEL_BLUETOOTH_REPORT;
	report[1] = (uint8_t)(atomic_fetch_add(&sequence, 1) << 4);
	report[2] = 0x10;
	uint8_t header = 0xa2;
	uint32_t check = CFSwapInt32HostToLittle((uint32_t)crc32(crc32(0, &header, 1), report, 74));
	memcpy(report + 74, &check, sizeof(check));
	return FEEL_REPORT_SIZE;
}

static void feel_fill_motors(uint8_t *state, bool new_firmware, uint8_t heavy, uint8_t light)
{
	state[0] = new_firmware ? 0x02 : 0x01 | 0x02;
	state[38] = new_firmware ? 0x04 : 0;
	state[2] = new_firmware ? light : light >> 1;
	state[3] = new_firmware ? heavy : heavy >> 1;
}

/// `power` holds back the triggers, in its upper half.
static void feel_fill_triggers(uint8_t *state, uint8_t triggers[2][FEEL_TRIGGER_SIZE], uint8_t power)
{
	state[0] = 0x04 | 0x08;
	state[1] = 0x40;
	memcpy(state + 21, triggers[0], FEEL_TRIGGER_SIZE);
	memcpy(state + 10, triggers[1], FEEL_TRIGGER_SIZE);
	state[36] = power;
}

static bool feel_send(Feel *feel, uint8_t report[FEEL_REPORT_SIZE])
{
	size_t size = feel_seal(report, feel->bluetooth);
	return IOHIDDeviceSetReport(feel->device, kIOHIDReportTypeOutput, report[0], report, (CFIndex)size) == kIOReturnSuccess;
}

static void feel_drop_motors(Feel *feel)
{
	for(int i = 0; i < 2; i++)
	{
		[feel->engines[i] stopWithCompletionHandler:nil];
		feel->engines[i] = nil;
		feel->motors[i] = nil;
	}
}

/// Starts the motors of a controller that macOS drives. They run all the time, at a changing strength.
static bool feel_start_motors(Feel *feel)
{
	if(feel->motors[0])
		return true;
	GCDeviceHaptics *haptics = feel->other.haptics;
	if(!haptics)
		return false;
	bool both = [haptics.supportedLocalities containsObject:GCHapticsLocalityLeftHandle] && [haptics.supportedLocalities containsObject:GCHapticsLocalityRightHandle];
	NSArray<GCHapticsLocality> *places = both ? @[ GCHapticsLocalityLeftHandle, GCHapticsLocalityRightHandle ] : @[ GCHapticsLocalityDefault ];
	for(NSUInteger i = 0; i < places.count; i++)
	{
		CHHapticEngine *engine = [haptics createEngineWithLocality:places[i]];
		engine.playsHapticsOnly = YES;
		dispatch_queue_t queue = feel->queue;
		engine.stoppedHandler = ^(CHHapticEngineStoppedReason reason) {
			dispatch_async(queue, ^{ feel_drop_motors(feel); });
		};
		CHHapticEventParameter *full = [[CHHapticEventParameter alloc] initWithParameterID:CHHapticEventParameterIDHapticIntensity value:1];
		CHHapticEventParameter *sharp = [[CHHapticEventParameter alloc] initWithParameterID:CHHapticEventParameterIDHapticSharpness value:i ? 0.8 : 0.2];
		CHHapticEvent *shake = [[CHHapticEvent alloc] initWithEventType:CHHapticEventTypeHapticContinuous parameters:@[ full, sharp ] relativeTime:0 duration:FEEL_LOOP_S];
		CHHapticDynamicParameter *still = [[CHHapticDynamicParameter alloc] initWithParameterID:CHHapticDynamicParameterIDHapticIntensityControl value:0 relativeTime:0];
		CHHapticPattern *pattern = [[CHHapticPattern alloc] initWithEvents:@[ shake ] parameters:@[ still ] error:nil];
		id<CHHapticAdvancedPatternPlayer> motor = nil;
		if(pattern && [engine startAndReturnError:nil])
			motor = [engine createAdvancedPlayerWithPattern:pattern error:nil];
		motor.loopEnabled = YES;
		if(![motor startAtTime:CHHapticTimeImmediate error:nil])
		{
			feel_drop_motors(feel);
			return false;
		}
		feel->engines[i] = engine;
		feel->motors[i] = motor;
	}
	return true;
}

static void feel_turn_motor(id<CHHapticAdvancedPatternPlayer> motor, double level)
{
	CHHapticDynamicParameter *strength = [[CHHapticDynamicParameter alloc] initWithParameterID:CHHapticDynamicParameterIDHapticIntensityControl value:(float)level relativeTime:0];
	[motor sendParameters:@[ strength ] atTime:CHHapticTimeImmediate error:nil];
}

static uint8_t feel_byte(double level)
{
	return (uint8_t)lround(MAX(0, MIN(1, level)) * UINT8_MAX);
}

/// Sends whatever changed to the controller. Called on `queue`.
static void feel_update(Feel *feel)
{
	double strength = feel->active ? feel->strength * feel->console_strength : 0;
	uint8_t motors[2] = {
		feel_byte(MAX(feel->rumble.heavy, feel->haptic.heavy) * strength),
		feel_byte(MAX(feel->rumble.light, feel->haptic.light) * strength),
	};
	uint8_t report[FEEL_REPORT_SIZE];
	if(memcmp(motors, feel->sent_motors, sizeof(motors)))
	{
		if(feel->device)
		{
			feel_fill_motors(feel_report(report, feel->bluetooth), feel->new_firmware, motors[0], motors[1]);
			feel_send(feel, report);
		}
		else if(feel->other && feel_start_motors(feel))
		{
			feel_turn_motor(feel->motors[0], (feel->motors[1] ? motors[0] : MAX(motors[0], motors[1])) / (double)UINT8_MAX);
			feel_turn_motor(feel->motors[1], motors[1] / (double)UINT8_MAX);
		}
		memcpy(feel->sent_motors, motors, sizeof(motors));
	}
	if(!feel->device)
		return;
	uint8_t triggers[2][FEEL_TRIGGER_SIZE] = { { FEEL_TRIGGER_OFF }, { FEEL_TRIGGER_OFF } };
	bool resist = feel->active && feel->triggers_on && feel->console_triggers >= 0;
	uint8_t power = resist ? (uint8_t)feel->console_triggers : 0;
	if(resist)
		memcpy(triggers, feel->trigger, sizeof(triggers));
	if(feel->triggers_known && !memcmp(triggers, feel->sent_triggers, sizeof(triggers)) && power == feel->sent_power)
		return;
	feel_fill_triggers(feel_report(report, feel->bluetooth), triggers, power);
	feel->triggers_known = feel_send(feel, report);
	memcpy(feel->sent_triggers, triggers, sizeof(triggers));
	feel->sent_power = power;
}

static void feel_init(Feel *feel)
{
	feel->queue = dispatch_queue_create("another.feel", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
	feel->active = true;
	feel->strength = 1;
	feel->console_strength = 1;
	feel->triggers_on = true;
	feel->trigger[0][0] = feel->trigger[1][0] = FEEL_TRIGGER_OFF;
	feel->was_still = true;
}

/// Uses a DualSense directly, since macOS cannot pass on trigger effects as the game made them.
static void feel_use_dualsense(Feel *feel, IOHIDDeviceRef device, bool bluetooth)
{
	CFRetain(device);
	dispatch_async(feel->queue, ^{
		if(feel->device)
			CFRelease(feel->device);
		feel->device = device;
		feel->bluetooth = bluetooth;
		uint8_t about[64] = { FEEL_FIRMWARE_REPORT };
		CFIndex size = sizeof(about);
		bool told = IOHIDDeviceGetReport(device, kIOHIDReportTypeFeature, FEEL_FIRMWARE_REPORT, about, &size) == kIOReturnSuccess && size >= 46;
		feel->new_firmware = !told || (about[44] | about[45] << 8) >= FEEL_NEW_FIRMWARE;
		feel->triggers_known = false;
		memset(feel->sent_motors, 0, sizeof(feel->sent_motors));
		feel_update(feel);
	});
}

static void feel_lose_dualsense(Feel *feel, IOHIDDeviceRef device)
{
	dispatch_async(feel->queue, ^{
		if(feel->device != device)
			return;
		CFRelease(feel->device);
		feel->device = NULL;
	});
}

/// Any controller that is not a DualSense, or nil when it goes away.
static void feel_use_other(Feel *feel, GCController *controller)
{
	dispatch_async(feel->queue, ^{
		feel_drop_motors(feel);
		feel->other = controller;
		memset(feel->sent_motors, 0, sizeof(feel->sent_motors));
	});
}

static void feel_set(Feel *feel, double strength, bool triggers)
{
	dispatch_async(feel->queue, ^{
		feel->strength = strength;
		feel->triggers_on = triggers;
		feel_update(feel);
	});
}

/// Off while another window has the controller.
static void feel_set_active(Feel *feel, bool active)
{
	dispatch_async(feel->queue, ^{
		feel->active = active;
		feel_update(feel);
	});
}

static void feel_set_console(Feel *feel, double strength, int triggers)
{
	dispatch_async(feel->queue, ^{
		if(strength >= 0)
			feel->console_strength = strength;
		else
			feel->console_triggers = triggers;
		feel_update(feel);
	});
}

static void feel_rumble(Feel *feel, uint8_t heavy, uint8_t light)
{
	dispatch_async(feel->queue, ^{
		feel->rumble = (FeelLevel){ heavy / (double)UINT8_MAX, light / (double)UINT8_MAX };
		feel_update(feel);
	});
}

static void feel_trigger(Feel *feel, uint8_t left, const uint8_t left_data[10], uint8_t right, const uint8_t right_data[10])
{
	NSData *first = [NSData dataWithBytes:left_data length:10], *second = [NSData dataWithBytes:right_data length:10];
	dispatch_async(feel->queue, ^{
		feel->trigger[0][0] = left;
		feel->trigger[1][0] = right;
		memcpy(feel->trigger[0] + 1, first.bytes, 10);
		memcpy(feel->trigger[1] + 1, second.bytes, 10);
		feel_update(feel);
	});
}

static double feel_level(const double sums[2], size_t samples)
{
	double level = sqrt(MAX(sums[0], sums[1]) / (double)samples) / INT16_MAX;
	return level < FEEL_LEAST ? 0 : MIN(1, level * FEEL_GAIN);
}

/// Turns a packet of vibration sound into motor strength: deep sounds for the heavy motor, the rest
/// for the light one. Called on the network thread.
static void feel_haptics(Feel *feel, const uint8_t *data, size_t size)
{
	const double follow = 1 - exp(-2 * M_PI * FEEL_SPLIT_HZ / FEEL_RATE);
	size_t samples = size / (2 * sizeof(int16_t));
	for(size_t i = 0; i < samples; i++)
	{
		int16_t sample[2];
		memcpy(sample, data + i * sizeof(sample), sizeof(sample));
		for(int side = 0; side < 2; side++)
		{
			feel->low[side] += (sample[side] - feel->low[side]) * follow;
			double rest = sample[side] - feel->low[side];
			feel->heavy_sum[side] += feel->low[side] * feel->low[side];
			feel->light_sum[side] += rest * rest;
		}
	}
	feel->samples += samples;
	if(++feel->packets < FEEL_PACKETS || !feel->samples)
		return;
	FeelLevel level = { feel_level(feel->heavy_sum, feel->samples), feel_level(feel->light_sum, feel->samples) };
	memset(feel->heavy_sum, 0, sizeof(feel->heavy_sum));
	memset(feel->light_sum, 0, sizeof(feel->light_sum));
	feel->samples = 0;
	feel->packets = 0;
	bool still = level.heavy == 0 && level.light == 0;
	if(still && feel->was_still)
		return;
	feel->was_still = still;
	dispatch_async(feel->queue, ^{
		feel->haptic = level;
		uint64_t count = ++feel->haptic_count;
		feel_update(feel);
		if(still)
			return;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, FEEL_STALE_NS), feel->queue, ^{
			if(feel->haptic_count != count)
				return;
			feel->haptic = (FeelLevel){ 0 };
			feel_update(feel);
		});
	});
}

/// Leaves the controller still and its triggers loose before the helper quits.
static void feel_stop(Feel *feel)
{
	dispatch_sync(feel->queue, ^{
		feel->active = false;
		feel_update(feel);
		feel_drop_motors(feel);
	});
}
