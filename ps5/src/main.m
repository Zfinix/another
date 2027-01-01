// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// The PS5 side of Another, as a separate program on top of chiaki-ng's library.
// Requests arrive as JSON on stdin, so keys never show up in the process list. Answers are JSON on
// stdout, except for `stream`, which writes video packets to stdout and JSON events to stderr.

// Has to come before AVFoundation, which hides a class that this mentions.
#import <CoreHaptics/CoreHaptics.h>

#import <AppKit/AppKit.h>
#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>
#import <GameController/GameController.h>
#import <IOKit/hid/IOHIDManager.h>

#include <arpa/inet.h>
#include <curl/curl.h>
#include <os/lock.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <time.h>
#include <zlib.h>

#include <chiaki/discovery.h>
#include <chiaki/opusdecoder.h>
#include <chiaki/opusencoder.h>
#include <chiaki/regist.h>
#include <chiaki/remote/holepunch.h>
#include <chiaki/session.h>

#include "audio_buffer.h"
#include "clips.h"
#include "live.h"
#include "feel.h"
#include "recorder.h"

static ChiakiLog chiaki_logger;

static void log_line(ChiakiLogLevel level, const char *msg, void *user)
{
	fprintf(stderr, "[%c] %s\n", chiaki_log_level_char(level), msg);
}

static NSString *json_string(id value)
{
	NSData *data = [NSJSONSerialization dataWithJSONObject:value options:0 error:nil];
	return [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
}

static int answer(id value)
{
	printf("%s\n", json_string(value).UTF8String);
	fflush(stdout);
	return 0;
}

static int fail(NSString *reason)
{
	answer(@{ @"error" : reason });
	return 1;
}

static void emit(NSDictionary *event)
{
	fprintf(stderr, "%s\n", json_string(event).UTF8String);
}

static NSString *read_line(void)
{
	char *line = NULL;
	size_t capacity = 0;
	ssize_t length = getline(&line, &capacity, stdin);
	NSString *text = length < 0 ? nil : [[NSString alloc] initWithBytes:line length:(NSUInteger)length encoding:NSUTF8StringEncoding];
	free(line);
	return [text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
}

static NSDictionary *read_request(void)
{
	NSData *data = [read_line() dataUsingEncoding:NSUTF8StringEncoding];
	id value = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
	return [value isKindOfClass:NSDictionary.class] ? value : @{};
}

static BOOL copy_base64(id text, void *out, size_t size)
{
	if(![text isKindOfClass:NSString.class])
		return NO;
	NSData *data = [[NSData alloc] initWithBase64EncodedString:text options:0];
	if(data.length != size)
		return NO;
	memcpy(out, data.bytes, size);
	return YES;
}

#pragma mark - Discovery

static NSString *string_or_empty(const char *text)
{
	return (text ? [NSString stringWithUTF8String:text] : nil) ?: @"";
}

static void on_discovered(ChiakiDiscoveryHost *host, void *user)
{
	if(!chiaki_discovery_host_is_ps5(host) || !host->host_id || !host->host_addr)
		return;
	NSMutableDictionary *found = (__bridge NSMutableDictionary *)user;
	@synchronized(found)
	{
		found[string_or_empty(host->host_id)] = @{
			@"id" : string_or_empty(host->host_id),
			@"name" : string_or_empty(host->host_name),
			@"host" : string_or_empty(host->host_addr),
			@"state" : string_or_empty(chiaki_discovery_host_state_string(host->state)),
			@"app" : string_or_empty(host->running_app_name),
		};
	}
}

/// The consoles that answer at any of these addresses.
static NSArray *discover(NSArray *addresses, int rounds)
{
	NSMutableDictionary *found = [NSMutableDictionary dictionary];
	ChiakiDiscovery discovery;
	if(chiaki_discovery_init(&discovery, &chiaki_logger, AF_INET) != CHIAKI_ERR_SUCCESS)
		return @[];
	ChiakiDiscoveryThread thread;
	if(chiaki_discovery_thread_start(&thread, &discovery, on_discovered, (__bridge void *)found) == CHIAKI_ERR_SUCCESS)
	{
		struct sockaddr_in target = { .sin_family = AF_INET, .sin_port = htons(CHIAKI_DISCOVERY_PORT_PS5) };
		ChiakiDiscoveryPacket packet = {
			.cmd = CHIAKI_DISCOVERY_CMD_SRCH,
			.protocol_version = CHIAKI_DISCOVERY_PROTOCOL_VERSION_PS5,
		};
		for(int i = 0; i < rounds; i++)
		{
			for(id address in addresses)
			{
				if([address isKindOfClass:NSString.class] && inet_pton(AF_INET, [address UTF8String], &target.sin_addr) == 1)
					chiaki_discovery_send(&discovery, &packet, (struct sockaddr *)&target, sizeof(target));
			}
			usleep(350 * 1000);
		}
		chiaki_discovery_thread_stop(&thread);
	}
	chiaki_discovery_fini(&discovery);
	@synchronized(found)
	{
		return found.allValues;
	}
}

#pragma mark - PSN account

static NSString *const CLIENT_ID = @"ba495a24-818c-472b-b12d-ff231c1b5745";
static NSString *const CLIENT_SECRET = @"mvaiZkRsAsI1IBkY";
static NSString *const REDIRECT = @"https://remoteplay.dl.playstation.net/remoteplay/redirect";
static NSString *const TOKEN_URL = @"https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/token";
static NSString *const SCOPE = @"psn:clientapp referenceDataService:countryConfig.read pushNotification:webSocket.desktop.connect sessionManager:remotePlaySession.system.update";

static NSString *escaped(NSString *text)
{
	NSMutableCharacterSet *allowed = [NSMutableCharacterSet alphanumericCharacterSet];
	[allowed addCharactersInString:@"-._~"];
	return [text stringByAddingPercentEncodingWithAllowedCharacters:allowed];
}

static NSString *login_url(void)
{
	char device[CHIAKI_DUID_STR_SIZE] = { 0 };
	size_t size = sizeof(device);
	chiaki_holepunch_generate_client_device_uid(device, &size);
	return [NSString stringWithFormat:@"https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/authorize?service_entity=urn:service-entity:psn&response_type=code&client_id=%@&redirect_uri=%@&scope=%@&request_locale=en_US&ui=pr&service_logo=ps&layout_type=popup&smcid=remoteplay&prompt=always&PlatformPrivacyWs1=minimal&duid=%s",
		CLIENT_ID, escaped(REDIRECT), escaped(SCOPE), device];
}

static size_t collect(char *data, size_t size, size_t count, void *user)
{
	[(__bridge NSMutableData *)user appendBytes:data length:size * count];
	return size * count;
}

static NSDictionary *psn_request(NSString *url, NSString *body)
{
	NSMutableData *response = [NSMutableData data];
	CURL *curl = curl_easy_init();
	curl_easy_setopt(curl, CURLOPT_URL, url.UTF8String);
	NSString *client = [NSString stringWithFormat:@"%@:%@", CLIENT_ID, CLIENT_SECRET];
	curl_easy_setopt(curl, CURLOPT_USERPWD, client.UTF8String);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
	curl_easy_setopt(curl, CURLOPT_CAINFO, "/etc/ssl/cert.pem");
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, collect);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, (__bridge void *)response);
	if(body)
		curl_easy_setopt(curl, CURLOPT_COPYPOSTFIELDS, body.UTF8String);
	CURLcode code = curl_easy_perform(curl);
	curl_easy_cleanup(curl);
	if(code != CURLE_OK)
	{
		fprintf(stderr, "PSN request failed: %s\n", curl_easy_strerror(code));
		return nil;
	}
	id value = [NSJSONSerialization JSONObjectWithData:response options:0 error:nil];
	return [value isKindOfClass:NSDictionary.class] ? value : nil;
}

static int cmd_account(void)
{
	NSString *link = read_request()[@"link"];
	NSString *code = nil;
	for(NSURLQueryItem *item in [NSURLComponents componentsWithString:link ?: @""].queryItems)
	{
		if([item.name isEqualToString:@"code"])
			code = item.value;
	}
	if(!code.length)
		return fail(@"That link has no sign-in code");
	NSString *body = [NSString stringWithFormat:@"grant_type=authorization_code&code=%@&scope=%@&redirect_uri=%@", escaped(code), escaped(SCOPE), escaped(REDIRECT)];
	NSDictionary *tokens = psn_request(TOKEN_URL, body);
	NSString *token = tokens[@"access_token"];
	if(!token.length)
		return fail(@"PlayStation did not accept the sign-in. Try again");
	NSString *user = [psn_request([NSString stringWithFormat:@"%@/%@", TOKEN_URL, escaped(token)], nil)[@"user_id"] description];
	uint64_t account = CFSwapInt64HostToLittle(strtoull(user.UTF8String ?: "", NULL, 10));
	if(!account)
		return fail(@"PlayStation did not return an account");
	return answer(@{
		@"account_id" : [[NSData dataWithBytes:&account length:sizeof(account)] base64EncodedStringWithOptions:0],
		@"refresh_token" : string_or_empty([tokens[@"refresh_token"] description].UTF8String),
	});
}

/// Trades the token kept from signing in for one that works now. It comes with its own replacement.
static int cmd_token(void)
{
	NSString *kept = read_request()[@"refresh_token"];
	if(!kept.length)
		return fail(@"Sign in to PlayStation first");
	NSString *body = [NSString stringWithFormat:@"grant_type=refresh_token&refresh_token=%@&scope=%@&redirect_uri=%@", escaped(kept), escaped(SCOPE), escaped(REDIRECT)];
	NSDictionary *tokens = psn_request(TOKEN_URL, body);
	if(!tokens)
		return fail(@"Could not reach PlayStation. Check your internet");
	NSString *token = [tokens[@"access_token"] description];
	if(!token.length && [tokens[@"error"] isEqual:@"invalid_grant"])
		return answer(@{ @"signed_out" : @YES });
	if(!token.length)
		return fail(@"PlayStation is not answering right now. Try again");
	return answer(@{ @"token" : token, @"refresh_token" : [tokens[@"refresh_token"] description] ?: kept });
}

#pragma mark - Pairing

typedef struct
{
	dispatch_semaphore_t done;
	bool paired;
	ChiakiRegisteredHost host;
} Pairing;

static void on_pairing(ChiakiRegistEvent *event, void *user)
{
	Pairing *pairing = user;
	if(event->type == CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS)
	{
		pairing->paired = true;
		pairing->host = *event->registered_host;
	}
	dispatch_semaphore_signal(pairing->done);
}

static int cmd_discover(void)
{
	id hosts = read_request()[@"hosts"];
	NSArray *addresses = @[ @"255.255.255.255" ];
	return answer(discover([hosts isKindOfClass:NSArray.class] ? [addresses arrayByAddingObjectsFromArray:hosts] : addresses, 3));
}

static int cmd_pair(void)
{
	NSDictionary *request = read_request();
	ChiakiRegistInfo info = { .target = CHIAKI_TARGET_PS5_1 };
	NSString *host = request[@"host"];
	info.host = host.UTF8String;
	info.pin = (uint32_t)strtoul([request[@"pin"] UTF8String] ?: "", NULL, 10);
	if(!info.host || !copy_base64(request[@"account_id"], info.psn_account_id, sizeof(info.psn_account_id)))
		return fail(@"Sign in to PlayStation first");

	Pairing pairing = { .done = dispatch_semaphore_create(0) };
	ChiakiRegist regist;
	if(chiaki_regist_start(&regist, &chiaki_logger, &info, on_pairing, &pairing) != CHIAKI_ERR_SUCCESS)
		return fail(@"Could not start pairing");
	bool timed_out = dispatch_semaphore_wait(pairing.done, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)) != 0;
	if(timed_out)
		chiaki_regist_stop(&regist);
	chiaki_regist_fini(&regist);
	if(timed_out)
		return fail(@"The PS5 did not answer");
	if(!pairing.paired)
		return fail(@"The PS5 did not accept that code. Open Link Device again for a new one");
	return answer(@{
		@"name" : string_or_empty(pairing.host.server_nickname),
		@"regist_key" : [[NSData dataWithBytes:pairing.host.rp_regist_key length:sizeof(pairing.host.rp_regist_key)] base64EncodedStringWithOptions:0],
		@"morning" : [[NSData dataWithBytes:pairing.host.rp_key length:sizeof(pairing.host.rp_key)] base64EncodedStringWithOptions:0],
	});
}

#pragma mark - Audio

static SoundBuffer audio;
static os_unfair_lock audio_lock = OS_UNFAIR_LOCK_INIT;
static AudioUnit audio_unit;
static atomic_bool muted;
static Capture capture;
static Recorder recorder;
static Live live;
static Clips clips;
/// Whether the player wants the last half minute kept.
static atomic_bool clips_wanted;

static OSStatus render_audio(void *user, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *time, UInt32 bus, UInt32 frames, AudioBufferList *buffers)
{
	int16_t *out = buffers->mBuffers[0].mData;
	os_unfair_lock_lock(&audio_lock);
	audio_buffer_read(&audio, out, frames);
	os_unfair_lock_unlock(&audio_lock);
	if(atomic_load(&muted))
		memset(out, 0, buffers->mBuffers[0].mDataByteSize);
	return noErr;
}

static void on_audio_settings(uint32_t channels, uint32_t rate, void *user)
{
	if(audio_unit || channels != AUDIO_CHANNELS)
		return;
	audio_buffer_init(&audio, rate);
	AudioComponentDescription description = {
		.componentType = kAudioUnitType_Output,
		.componentSubType = kAudioUnitSubType_DefaultOutput,
		.componentManufacturer = kAudioUnitManufacturer_Apple,
	};
	AudioStreamBasicDescription format = {
		.mSampleRate = rate,
		.mFormatID = kAudioFormatLinearPCM,
		.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
		.mBytesPerPacket = sizeof(int16_t) * AUDIO_CHANNELS,
		.mFramesPerPacket = 1,
		.mBytesPerFrame = sizeof(int16_t) * AUDIO_CHANNELS,
		.mChannelsPerFrame = AUDIO_CHANNELS,
		.mBitsPerChannel = 16,
	};
	AURenderCallbackStruct callback = { .inputProc = render_audio };
	AudioComponent component = AudioComponentFindNext(NULL, &description);
	if(!component || AudioComponentInstanceNew(component, &audio_unit) != noErr)
		return;
	AudioUnitSetProperty(audio_unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &format, sizeof(format));
	AudioUnitSetProperty(audio_unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &callback, sizeof(callback));
	if(AudioUnitInitialize(audio_unit) != noErr || AudioOutputUnitStart(audio_unit) != noErr)
		fprintf(stderr, "Could not start audio output\n");
}

static void on_audio(int16_t *samples, size_t frames, void *user)
{
	os_unfair_lock_lock(&audio_lock);
	audio_buffer_write(&audio, samples, frames);
	os_unfair_lock_unlock(&audio_lock);
	capture_audio(&capture, samples, frames);
}

#pragma mark - Video

#define FLAG_CONFIG (1ull << 63)
#define FLAG_KEY_FRAME (1ull << 62)
#define PACKET_HEADER_SIZE 12

static bool h265;
static os_unfair_lock config_lock = OS_UNFAIR_LOCK_INIT;
static NSData *video_config;

static bool write_all(const uint8_t *data, size_t size)
{
	while(size > 0)
	{
		ssize_t written = write(STDOUT_FILENO, data, size);
		if(written < 0 && errno == EINTR)
			continue;
		if(written <= 0)
			return false;
		data += written;
		size -= (size_t)written;
	}
	return true;
}

static void classify(const uint8_t *data, size_t size, bool *has_sets, bool *has_slice, bool *key)
{
	for(size_t i = 0; i + 3 < size; i++)
	{
		if(data[i] != 0 || data[i + 1] != 0 || data[i + 2] != 1)
			continue;
		int type = h265 ? (data[i + 3] >> 1) & 0x3f : data[i + 3] & 0x1f;
		if(h265 ? type >= 32 && type <= 34 : type == 7 || type == 8)
			*has_sets = true;
		else if(h265 ? type < 32 : type >= 1 && type <= 5)
		{
			*has_slice = true;
			*key = h265 ? type >= 16 && type <= 21 : type == 5;
			return;
		}
		i += 3;
	}
}

static ChiakiSession session;

#define FRAME_US (1000000.0 / 60)

/// The console numbers its frames, so their times come from the count and not from when the
/// network delivered them.
static uint64_t frame_time(int32_t index)
{
	static int64_t count = -1;
	count = count < 0 ? index : count + (int16_t)(uint16_t)(index - count);
	return (uint64_t)(count * FRAME_US);
}

static _Atomic int32_t last_frame = -1;

static bool on_video(uint8_t *data, size_t size, int32_t lost, bool recovered, void *user)
{
	static uint8_t packet[PACKET_HEADER_SIZE + (4 << 20)];
	bool has_sets = false, has_slice = false, key = false;
	classify(data, size, &has_sets, &has_slice, &key);
	if(size > sizeof(packet) - PACKET_HEADER_SIZE)
		return false;
	bool config = has_sets && !has_slice;
	if(config)
	{
		os_unfair_lock_lock(&config_lock);
		video_config = [NSData dataWithBytes:data length:size];
		os_unfair_lock_unlock(&config_lock);
	}
	if(!config)
		atomic_store(&last_frame, session.stream_connection.video_receiver->frame_index_cur);
	uint64_t time = config ? 0 : frame_time(session.stream_connection.video_receiver->frame_index_cur);
	capture_video(&capture, data, size, config, key, time / 1e6);
	uint64_t header = CFSwapInt64HostToBig((config ? FLAG_CONFIG : time) | (key ? FLAG_KEY_FRAME : 0));
	uint32_t length = CFSwapInt32HostToBig((uint32_t)size);
	memcpy(packet, &header, sizeof(header));
	memcpy(packet + sizeof(header), &length, sizeof(length));
	memcpy(packet + PACKET_HEADER_SIZE, data, size);
	return write_all(packet, PACKET_HEADER_SIZE + size);
}

#pragma mark - Input

static os_unfair_lock input_lock = OS_UNFAIR_LOCK_INIT;
static bool session_live;
static bool focused = true;
static bool paused;
/// Whether an Xbox controller's View and Share buttons trade places.
static bool swap_view;
static Feel feel;
static ChiakiControllerState pad_state;
static ChiakiControllerState key_state;
static ChiakiControllerState trackpad_state;
static bool reports_presses;
static uint32_t last_pressed;

/// Called with `input_lock` held.
static void send_input(void)
{
	if(!session_live)
		return;
	ChiakiControllerState state;
	chiaki_controller_state_set_idle(&state);
	if(focused && !paused)
	{
		chiaki_controller_state_or(&state, &pad_state, &key_state);
		chiaki_controller_state_or(&state, &state, &trackpad_state);
	}
	chiaki_session_set_controller_state(&session, &state);
}

// Past chiaki's own button bits, keyboards and the controller screen use one bit per stick direction.
enum
{
	LEFT_STICK_LEFT = 1 << 18,
	LEFT_STICK_RIGHT = 1 << 19,
	LEFT_STICK_UP = 1 << 20,
	LEFT_STICK_DOWN = 1 << 21,
	RIGHT_STICK_LEFT = 1 << 22,
	RIGHT_STICK_RIGHT = 1 << 23,
	RIGHT_STICK_UP = 1 << 24,
	RIGHT_STICK_DOWN = 1 << 25,
};

#define STICK_PRESSED (INT16_MAX / 2)
#define TRIGGER_PRESSED (UINT8_MAX / 8)

static void hold_stick(int16_t *x, int16_t *y, bool left, bool right, bool up, bool down)
{
	int across = right - left, along = down - up;
	double reach = across && along ? M_SQRT1_2 : 1;
	*x = (int16_t)(across * reach * INT16_MAX);
	*y = (int16_t)(along * reach * INT16_MAX);
}

static void hold_keys(uint32_t keys)
{
	key_state.buttons = keys & 0xffff;
	key_state.l2_state = keys & CHIAKI_CONTROLLER_ANALOG_BUTTON_L2 ? UINT8_MAX : 0;
	key_state.r2_state = keys & CHIAKI_CONTROLLER_ANALOG_BUTTON_R2 ? UINT8_MAX : 0;
	hold_stick(&key_state.left_x, &key_state.left_y, keys & LEFT_STICK_LEFT, keys & LEFT_STICK_RIGHT, keys & LEFT_STICK_UP, keys & LEFT_STICK_DOWN);
	hold_stick(&key_state.right_x, &key_state.right_y, keys & RIGHT_STICK_LEFT, keys & RIGHT_STICK_RIGHT, keys & RIGHT_STICK_UP, keys & RIGHT_STICK_DOWN);
}

static uint32_t pressed(const ChiakiControllerState *state)
{
	return state->buttons
		| (state->l2_state > TRIGGER_PRESSED ? CHIAKI_CONTROLLER_ANALOG_BUTTON_L2 : 0)
		| (state->r2_state > TRIGGER_PRESSED ? CHIAKI_CONTROLLER_ANALOG_BUTTON_R2 : 0)
		| (state->left_x < -STICK_PRESSED ? LEFT_STICK_LEFT : 0) | (state->left_x > STICK_PRESSED ? LEFT_STICK_RIGHT : 0)
		| (state->left_y < -STICK_PRESSED ? LEFT_STICK_UP : 0) | (state->left_y > STICK_PRESSED ? LEFT_STICK_DOWN : 0)
		| (state->right_x < -STICK_PRESSED ? RIGHT_STICK_LEFT : 0) | (state->right_x > STICK_PRESSED ? RIGHT_STICK_RIGHT : 0)
		| (state->right_y < -STICK_PRESSED ? RIGHT_STICK_UP : 0) | (state->right_y > STICK_PRESSED ? RIGHT_STICK_DOWN : 0);
}

static int16_t axis(float value)
{
	return (int16_t)(MAX(-1.f, MIN(1.f, value)) * INT16_MAX);
}

#define TOUCHPAD_WIDTH 1919
#define TOUCHPAD_HEIGHT 1079

/// Follows one finger on a touchpad. Called with `input_lock` held.
static void touch(ChiakiControllerState *state, int *finger, bool down, uint16_t x, uint16_t y)
{
	if(down && *finger < 0)
		*finger = chiaki_controller_state_start_touch(state, x, y);
	else if(down)
		chiaki_controller_state_set_touch_pos(state, (uint8_t)*finger, x, y);
	else if(*finger >= 0)
	{
		chiaki_controller_state_stop_touch(state, (uint8_t)*finger);
		*finger = -1;
	}
}

/// GameController puts a finger that is not there exactly in the middle.
static void read_touch(ChiakiControllerState *state, int *finger, GCControllerDirectionPad *spot)
{
	float x = spot.xAxis.value, y = spot.yAxis.value;
	touch(state, finger, x != 0 || y != 0, (uint16_t)((x + 1) / 2 * TOUCHPAD_WIDTH), (uint16_t)((1 - y) / 2 * TOUCHPAD_HEIGHT));
}

static void read_gamepad(GCExtendedGamepad *pad)
{
	ChiakiControllerState state;
	chiaki_controller_state_set_idle(&state);
	__block uint32_t buttons = 0;
	void (^press)(GCControllerButtonInput *, uint32_t) = ^(GCControllerButtonInput *button, uint32_t flag) {
		if(button.isPressed)
			buttons |= flag;
	};
	press(pad.buttonA, CHIAKI_CONTROLLER_BUTTON_CROSS);
	press(pad.buttonB, CHIAKI_CONTROLLER_BUTTON_MOON);
	press(pad.buttonX, CHIAKI_CONTROLLER_BUTTON_BOX);
	press(pad.buttonY, CHIAKI_CONTROLLER_BUTTON_PYRAMID);
	press(pad.dpad.left, CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT);
	press(pad.dpad.right, CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT);
	press(pad.dpad.up, CHIAKI_CONTROLLER_BUTTON_DPAD_UP);
	press(pad.dpad.down, CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN);
	press(pad.leftShoulder, CHIAKI_CONTROLLER_BUTTON_L1);
	press(pad.rightShoulder, CHIAKI_CONTROLLER_BUTTON_R1);
	press(pad.leftThumbstickButton, CHIAKI_CONTROLLER_BUTTON_L3);
	press(pad.rightThumbstickButton, CHIAKI_CONTROLLER_BUTTON_R3);
	press(pad.buttonMenu, CHIAKI_CONTROLLER_BUTTON_OPTIONS);
	press(pad.buttonOptions, CHIAKI_CONTROLLER_BUTTON_SHARE);
	press(pad.buttonHome, CHIAKI_CONTROLLER_BUTTON_PS);
	if([pad isKindOfClass:GCDualSenseGamepad.class])
		press(((GCDualSenseGamepad *)pad).touchpadButton, CHIAKI_CONTROLLER_BUTTON_TOUCHPAD);
	else if([pad isKindOfClass:GCDualShockGamepad.class])
		press(((GCDualShockGamepad *)pad).touchpadButton, CHIAKI_CONTROLLER_BUTTON_TOUCHPAD);
	else if([pad isKindOfClass:GCXboxGamepad.class])
	{
		// Games put the map on the touchpad, which is where Xbox players expect View to be.
		buttons &= ~CHIAKI_CONTROLLER_BUTTON_SHARE;
		press(pad.buttonOptions, swap_view ? CHIAKI_CONTROLLER_BUTTON_SHARE : CHIAKI_CONTROLLER_BUTTON_TOUCHPAD);
		press(((GCXboxGamepad *)pad).buttonShare, swap_view ? CHIAKI_CONTROLLER_BUTTON_TOUCHPAD : CHIAKI_CONTROLLER_BUTTON_SHARE);
	}
	state.buttons = buttons;
	state.l2_state = (uint8_t)(pad.leftTrigger.value * UINT8_MAX);
	state.r2_state = (uint8_t)(pad.rightTrigger.value * UINT8_MAX);
	state.left_x = axis(pad.leftThumbstick.xAxis.value);
	state.left_y = axis(-pad.leftThumbstick.yAxis.value);
	state.right_x = axis(pad.rightThumbstick.xAxis.value);
	state.right_y = axis(-pad.rightThumbstick.yAxis.value);
	os_unfair_lock_lock(&input_lock);
	memcpy(state.touches, pad_state.touches, sizeof(state.touches));
	state.touch_id_next = pad_state.touch_id_next;
	if([pad isKindOfClass:GCDualSenseGamepad.class])
	{
		static int fingers[2] = { -1, -1 };
		read_touch(&state, &fingers[0], ((GCDualSenseGamepad *)pad).touchpadPrimary);
		read_touch(&state, &fingers[1], ((GCDualSenseGamepad *)pad).touchpadSecondary);
	}
	pad_state = state;
	send_input();
	uint32_t now = pressed(&state);
	bool changed = reports_presses && now != last_pressed;
	last_pressed = now;
	os_unfair_lock_unlock(&input_lock);
	if(changed)
		emit(@{ @"event" : @"pressed", @"controls" : @(now) });
}

#define BATTERY_CHECK_S 15

static void report_controller(void)
{
	GCController *controller = nil;
	for(GCController *candidate in GCController.controllers)
	{
		if(candidate.extendedGamepad)
			controller = candidate;
	}
	NSMutableDictionary *event = [@{ @"event" : @"controller", @"name" : controller ? controller.vendorName ?: @"Controller" : @"" } mutableCopy];
	if(controller)
		event[@"kind"] = [controller.extendedGamepad isKindOfClass:GCXboxGamepad.class] ? @"xbox" : [controller.extendedGamepad isKindOfClass:GCDualSenseGamepad.class] ? @"dualsense" : @"other";
	if(controller.battery && controller.battery.batteryState != GCDeviceBatteryStateUnknown)
	{
		event[@"battery"] = @((int)lroundf(controller.battery.batteryLevel * 100));
		event[@"charging"] = @(controller.battery.batteryState == GCDeviceBatteryStateCharging);
	}
	static NSDictionary *last;
	if([event isEqual:last])
		return;
	last = event;
	emit(event);
}

static void use_controller(GCController *controller)
{
	GCExtendedGamepad *pad = controller.extendedGamepad;
	if(!pad)
		return;
	controller.handlerQueue = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
	pad.buttonHome.preferredSystemGestureState = GCSystemGestureStateDisabled;
	pad.buttonOptions.preferredSystemGestureState = GCSystemGestureStateDisabled;
	if([pad isKindOfClass:GCXboxGamepad.class])
		((GCXboxGamepad *)pad).buttonShare.preferredSystemGestureState = GCSystemGestureStateDisabled;
	if(feel.queue && ![pad isKindOfClass:GCDualSenseGamepad.class])
		feel_use_other(&feel, controller);
	pad.valueChangedHandler = ^(GCExtendedGamepad *changed, GCControllerElement *element) {
		read_gamepad(changed);
	};
}

static void watch_controllers(void)
{
	GCController.shouldMonitorBackgroundEvents = YES;
	NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
	[center addObserverForName:GCControllerDidConnectNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
		use_controller(note.object);
		report_controller();
	}];
	[center addObserverForName:GCControllerDidDisconnectNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
		os_unfair_lock_lock(&input_lock);
		chiaki_controller_state_set_idle(&pad_state);
		send_input();
		os_unfair_lock_unlock(&input_lock);
		if(feel.queue && ![((GCController *)note.object).extendedGamepad isKindOfClass:GCDualSenseGamepad.class])
			feel_use_other(&feel, nil);
		report_controller();
	}];
	for(GCController *controller in GCController.controllers)
		use_controller(controller);
	report_controller();
	[NSTimer scheduledTimerWithTimeInterval:BATTERY_CHECK_S repeats:YES block:^(NSTimer *timer) {
		report_controller();
	}];
}

#pragma mark - Streaming

#define WAKE_TIMEOUT_S 45
#define CONNECT_ATTEMPTS 8
#define LOGIN_ATTEMPTS 5
#define CONNECT_RETRY_S 2
#define STUCK_FRAMES 8
#define REFRESH_INTERVAL_NS (500 * NSEC_PER_MSEC)
#define RECEIVE_BUFFER_SIZE (1 << 20)
#define STREAM_STACK_SIZE (4 << 20)

static atomic_bool stopping;
/// Set while a connection over the internet is being made, so closing the window can cancel it.
static ChiakiHolepunchSession away_session;
static ChiakiQuitReason quit_reason;
/// Set once the console starts the stream or asks for a passcode, after which a failure is not a slow wake.
static atomic_bool got_through;
/// Set when the console let us in but did not sign the player in.
static atomic_bool login_refused;

static void on_haptics(uint8_t *data, size_t size, void *user)
{
	feel_haptics(&feel, data, size);
}

static void on_event(ChiakiEvent *event, void *user)
{
	switch(event->type)
	{
		case CHIAKI_EVENT_CONNECTED:
			atomic_store(&got_through, true);
			setsockopt(session.stream_connection.takion.sock, SOL_SOCKET, SO_RCVBUF, &(int){ RECEIVE_BUFFER_SIZE }, sizeof(int));
			emit(@{ @"event" : @"connected" });
			break;
		case CHIAKI_EVENT_LOGIN_REFUSED:
			atomic_store(&login_refused, true);
			emit(@{ @"event" : @"login_refused" });
			break;
		case CHIAKI_EVENT_LOGIN_PIN_REQUEST:
			atomic_store(&got_through, true);
			emit(@{ @"event" : @"login_pin", @"incorrect" : @(event->login_pin_request.pin_incorrect) });
			break;
		case CHIAKI_EVENT_KEYBOARD_OPEN:
			emit(@{ @"event" : @"keyboard", @"open" : @YES, @"text" : string_or_empty(event->keyboard.text_str) });
			break;
		case CHIAKI_EVENT_KEYBOARD_REMOTE_CLOSE:
			emit(@{ @"event" : @"keyboard", @"open" : @NO, @"text" : @"" });
			break;
		case CHIAKI_EVENT_RUMBLE:
			feel_rumble(&feel, event->rumble.left, event->rumble.right);
			break;
		case CHIAKI_EVENT_TRIGGER_EFFECTS:
			feel_trigger(&feel, event->trigger_effects.type_left, event->trigger_effects.left, event->trigger_effects.type_right, event->trigger_effects.right);
			break;
		case CHIAKI_EVENT_HAPTIC_INTENSITY:
			feel_set_console(&feel, event->intensity == Off ? 0 : event->intensity == Weak ? 0.33 : event->intensity == Medium ? 0.5 : 1, 0);
			break;
		case CHIAKI_EVENT_TRIGGER_INTENSITY:
			feel_set_console(&feel, -1, event->intensity == Off ? -1 : event->intensity == Weak ? 0x90 : event->intensity == Medium ? 0x60 : 0);
			break;
		case CHIAKI_EVENT_QUIT:
			quit_reason = event->quit.reason;
			break;
		default:
			break;
	}
}

/// Asks for a whole new picture, or with `if_stuck` only when frames keep coming that cannot be
/// shown. Called with `input_lock` held.
static void refresh_picture(bool if_stuck)
{
	static uint64_t asked;
	uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	int32_t shown = atomic_load(&last_frame);
	if(!session_live || shown < 0 || now - asked < REFRESH_INTERVAL_NS)
		return;
	ChiakiStreamConnection *stream = &session.stream_connection;
	if(chiaki_mutex_lock(&stream->feedback_sender_mutex) != CHIAKI_ERR_SUCCESS)
		return;
	// The library frees the stream only after it clears this.
	if(stream->feedback_sender_active && (!if_stuck || (int16_t)(stream->video_receiver->frame_index_cur - shown) > STUCK_FRAMES))
	{
		asked = now;
		chiaki_session_request_idr(&session);
	}
	chiaki_mutex_unlock(&stream->feedback_sender_mutex);
}

static RecorderQuality recording_quality(NSString *name)
{
	if([name isEqualToString:@"small"])
		return (RecorderQuality){ 1280, 720, 6000000 };
	return (RecorderQuality){ 1920, 1080, [name isEqualToString:@"medium"] ? 12000000 : 24000000 };
}

/// The console normally steers around a lost frame by itself. This catches the times it does not.
static void watch_picture(void)
{
	while(!atomic_load(&stopping))
	{
		usleep(50 * 1000);
		os_unfair_lock_lock(&input_lock);
		refresh_picture(!atomic_load(&capture.needs_key));
		os_unfair_lock_unlock(&input_lock);
	}
}

#pragma mark - Microphone

#define MIC_RATE 48000
#define MIC_FRAME 480
#define MIC_BUFFERS 4
#define MIC_LEVEL_FRAMES 10

// Only the microphone's thread touches these while it is on.
static ChiakiOpusEncoder mic_encoder;
static int16_t mic_frame[MIC_FRAME * 2];
static size_t mic_filled;
static int mic_peak;
static int mic_level_frames;
static AudioUnit mic_isolator;
static float *mic_isolator_input;
static Float64 mic_isolator_time;

// Only the main thread touches these.
static AudioQueueRef mic_queue;
static NSString *mic_device;
static bool mic_wanted;
static bool mic_live;
static bool mic_connected;
static bool mic_from_mac;
static bool mic_isolated;
/// Whether the PS5 is listening. The microphone can be on for the live stream alone.
static atomic_bool mic_told;

static void show_mute_light(bool lit);

static AudioObjectPropertyAddress audio_property(AudioObjectPropertySelector selector, AudioObjectPropertyScope scope)
{
	return (AudioObjectPropertyAddress){ selector, scope, kAudioObjectPropertyElementMain };
}

static NSString *audio_device_text(AudioObjectID device, AudioObjectPropertySelector selector)
{
	AudioObjectPropertyAddress address = audio_property(selector, kAudioObjectPropertyScopeGlobal);
	CFStringRef text = NULL;
	UInt32 size = sizeof(text);
	if(AudioObjectGetPropertyData(device, &address, 0, NULL, &size, &text) != noErr || !text)
		return @"";
	return CFBridgingRelease(text);
}

static bool is_controller_mic(AudioObjectID device)
{
	return [audio_device_text(device, kAudioObjectPropertyName) containsString:@"DualSense"];
}

static bool is_built_in(AudioObjectID device)
{
	AudioObjectPropertyAddress address = audio_property(kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal);
	UInt32 transport = 0;
	UInt32 size = sizeof(transport);
	return AudioObjectGetPropertyData(device, &address, 0, NULL, &size, &transport) == noErr && transport == kAudioDeviceTransportTypeBuiltIn;
}

/// The controller's own microphone, which a Mac only sees over USB, or else the one the Mac is set
/// to use. A plugged in controller often becomes that one too, so then it is the built-in one.
static AudioObjectID find_mic(void)
{
	AudioObjectID controller = kAudioObjectUnknown;
	AudioObjectID built_in = kAudioObjectUnknown;
	AudioObjectPropertyAddress address = audio_property(kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal);
	AudioObjectID devices[64];
	UInt32 size = sizeof(devices);
	if(AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, NULL, &size, devices) == noErr)
	{
		for(UInt32 i = 0; i < size / sizeof(devices[0]); i++)
		{
			AudioObjectPropertyAddress streams = audio_property(kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput);
			UInt32 streams_size = 0;
			if(AudioObjectGetPropertyDataSize(devices[i], &streams, 0, NULL, &streams_size) != noErr || !streams_size)
				continue;
			if(is_controller_mic(devices[i]))
				controller = devices[i];
			else if(is_built_in(devices[i]))
				built_in = devices[i];
		}
	}
	if(!mic_from_mac && controller != kAudioObjectUnknown)
		return controller;
	AudioObjectID chosen = kAudioObjectUnknown;
	size = sizeof(chosen);
	address = audio_property(kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal);
	AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, NULL, &size, &chosen);
	return chosen == controller ? built_in : chosen;
}

static OSStatus give_isolator(void *samples, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *time, UInt32 bus, UInt32 frames, AudioBufferList *buffers)
{
	memcpy(buffers->mBuffers[0].mData, samples, frames * sizeof(float));
	return noErr;
}

static void stop_isolator(void)
{
	if(!mic_isolator)
		return;
	AudioUnitUninitialize(mic_isolator);
	AudioComponentInstanceDispose(mic_isolator);
	mic_isolator = NULL;
}

/// Apple's voice isolation, as a filter. The one in Control Center can only be turned on by hand.
static bool start_isolator(void)
{
	static float input[MIC_FRAME];
	AudioComponentDescription description = {
		.componentType = kAudioUnitType_Effect,
		.componentSubType = kAudioUnitSubType_AUSoundIsolation,
		.componentManufacturer = kAudioUnitManufacturer_Apple,
	};
	AudioStreamBasicDescription format = {
		.mSampleRate = MIC_RATE,
		.mFormatID = kAudioFormatLinearPCM,
		.mFormatFlags = kAudioFormatFlagsNativeFloatPacked | kAudioFormatFlagIsNonInterleaved,
		.mBytesPerPacket = sizeof(float),
		.mFramesPerPacket = 1,
		.mBytesPerFrame = sizeof(float),
		.mChannelsPerFrame = 1,
		.mBitsPerChannel = 32,
	};
	UInt32 most = MIC_FRAME;
	AURenderCallbackStruct callback = { .inputProc = give_isolator, .inputProcRefCon = input };
	mic_isolator_input = input;
	mic_isolator_time = 0;
	AudioComponent component = AudioComponentFindNext(NULL, &description);
	if(!component || AudioComponentInstanceNew(component, &mic_isolator) != noErr)
	{
		mic_isolator = NULL;
		return false;
	}
	bool ready = AudioUnitSetProperty(mic_isolator, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &format, sizeof(format)) == noErr
		&& AudioUnitSetProperty(mic_isolator, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 0, &format, sizeof(format)) == noErr
		&& AudioUnitSetProperty(mic_isolator, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &most, sizeof(most)) == noErr
		&& AudioUnitSetProperty(mic_isolator, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &callback, sizeof(callback)) == noErr
		&& AudioUnitSetParameter(mic_isolator, kAUSoundIsolationParam_SoundToIsolate, kAudioUnitScope_Global, 0, kAUSoundIsolationSoundType_Voice, 0) == noErr
		&& AudioUnitSetParameter(mic_isolator, kAUSoundIsolationParam_WetDryMixPercent, kAudioUnitScope_Global, 0, 100, 0) == noErr
		&& AudioUnitInitialize(mic_isolator) == noErr;
	if(!ready)
		stop_isolator();
	return ready;
}

/// Leaves only the voice. Adds about 56 ms.
static void isolate_voice(int16_t *samples, size_t count)
{
	float output[MIC_FRAME];
	for(size_t start = 0; start < count; start += MIC_FRAME)
	{
		UInt32 frames = (UInt32)MIN(count - start, MIC_FRAME);
		for(UInt32 i = 0; i < frames; i++)
			mic_isolator_input[i] = samples[start + i] / 32768.0f;
		AudioBufferList buffers = { .mNumberBuffers = 1, .mBuffers = { { .mNumberChannels = 1, .mDataByteSize = frames * sizeof(float), .mData = output } } };
		AudioTimeStamp time = { .mSampleTime = mic_isolator_time, .mFlags = kAudioTimeStampSampleTimeValid };
		AudioUnitRenderActionFlags flags = 0;
		mic_isolator_time += frames;
		if(AudioUnitRender(mic_isolator, &flags, &time, 0, frames, &buffers) != noErr)
			continue;
		const float *voice = buffers.mBuffers[0].mData;
		for(UInt32 i = 0; i < frames; i++)
			samples[start + i] = (int16_t)(MAX(-1.0f, MIN(1.0f, voice[i])) * INT16_MAX);
	}
}

static void send_mic_frame(void)
{
	ChiakiStreamConnection *stream = &session.stream_connection;
	if(chiaki_mutex_lock(&stream->feedback_sender_mutex) != CHIAKI_ERR_SUCCESS)
		return;
	// The library frees the stream only after it clears this.
	if(stream->feedback_sender_active)
		chiaki_opus_encoder_frame(mic_frame, &mic_encoder);
	chiaki_mutex_unlock(&stream->feedback_sender_mutex);
}

/// The PS5 takes stereo in frames of 10 ms.
static void take_mic_samples(const int16_t *samples, size_t count)
{
	for(size_t i = 0; i < count; i++)
	{
		mic_peak = MAX(mic_peak, abs(samples[i]));
		mic_frame[mic_filled * 2] = mic_frame[mic_filled * 2 + 1] = samples[i];
		if(++mic_filled == MIC_FRAME)
		{
			mic_filled = 0;
			if(atomic_load(&mic_told))
				send_mic_frame();
			if(++mic_level_frames == MIC_LEVEL_FRAMES)
			{
				emit(@{ @"event" : @"mic_level", @"level" : @(mic_peak / 32768.0) });
				mic_level_frames = mic_peak = 0;
			}
		}
	}
}

static void on_mic(void *user, AudioQueueRef queue, AudioQueueBufferRef buffer, const AudioTimeStamp *time, UInt32 packets, const AudioStreamPacketDescription *descriptions)
{
	size_t count = buffer->mAudioDataByteSize / sizeof(int16_t);
	if(mic_isolator)
		isolate_voice(buffer->mAudioData, count);
	take_mic_samples(buffer->mAudioData, count);
	live_voice(&live, buffer->mAudioData, count);
	AudioQueueEnqueueBuffer(queue, buffer, 0, NULL);
}

static void stop_mic(void)
{
	if(!mic_queue)
		return;
	AudioQueueStop(mic_queue, true);
	AudioQueueDispose(mic_queue, true);
	mic_queue = NULL;
	mic_device = nil;
	stop_isolator();
}

static bool record_mic(AudioObjectID device)
{
	stop_mic();
	AudioStreamBasicDescription format = {
		.mSampleRate = MIC_RATE,
		.mFormatID = kAudioFormatLinearPCM,
		.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
		.mBytesPerPacket = sizeof(int16_t),
		.mFramesPerPacket = 1,
		.mBytesPerFrame = sizeof(int16_t),
		.mChannelsPerFrame = 1,
		.mBitsPerChannel = 16,
	};
	if(AudioQueueNewInput(&format, on_mic, NULL, NULL, NULL, 0, &mic_queue) != noErr)
	{
		mic_queue = NULL;
		return false;
	}
	mic_device = audio_device_text(device, kAudioDevicePropertyDeviceUID);
	CFStringRef uid = (__bridge CFStringRef)mic_device;
	mic_filled = 0;
	mic_level_frames = mic_peak = 0;
	if(mic_isolated)
		start_isolator();
	bool ready = AudioQueueSetProperty(mic_queue, kAudioQueueProperty_CurrentDevice, &uid, sizeof(uid)) == noErr;
	for(int i = 0; ready && i < MIC_BUFFERS; i++)
	{
		AudioQueueBufferRef buffer;
		ready = AudioQueueAllocateBuffer(mic_queue, MIC_FRAME * sizeof(int16_t), &buffer) == noErr && AudioQueueEnqueueBuffer(mic_queue, buffer, 0, NULL) == noErr;
	}
	if(ready && AudioQueueStart(mic_queue, NULL) == noErr)
		return true;
	stop_mic();
	return false;
}

/// Tells the PS5 whether to listen. Returns whether there is a game to talk to.
static bool tell_console_mic(bool on)
{
	if(!on)
		atomic_store(&mic_told, false);
	os_unfair_lock_lock(&input_lock);
	bool playing = session_live && atomic_load(&last_frame) >= 0;
	if(playing)
	{
		if(on && !mic_connected)
		{
			ChiakiAudioHeader header;
			chiaki_audio_header_set(&header, 2, 16, MIC_RATE, MIC_FRAME);
			chiaki_opus_encoder_init(&mic_encoder, &chiaki_logger);
			chiaki_opus_encoder_header(&header, &mic_encoder, &session);
			chiaki_session_connect_microphone(&session);
			mic_connected = true;
		}
		// The library's flag is whether the microphone was muted until now.
		chiaki_session_toggle_microphone(&session, on);
	}
	os_unfair_lock_unlock(&input_lock);
	if(on)
		atomic_store(&mic_told, playing);
	return playing;
}

static void report_live_mic(NSString *error)
{
	NSMutableDictionary *event = [@{ @"event" : @"live_mic", @"on" : @(mic_live) } mutableCopy];
	event[@"error"] = error;
	emit(event);
}

static void mic_failed(NSString *reason)
{
	bool console = mic_wanted, streaming = mic_live;
	mic_wanted = mic_live = false;
	show_mute_light(true);
	stop_mic();
	if(atomic_load(&mic_told))
		tell_console_mic(false);
	if(console)
		emit(@{ @"event" : @"mic", @"on" : @NO, @"error" : reason });
	if(streaming)
		report_live_mic(reason);
}

static void start_mic(void)
{
	AudioObjectID device = find_mic();
	if(device == kAudioObjectUnknown)
		return mic_failed(@"This Mac has no microphone");
	if(mic_wanted && !atomic_load(&mic_told) && !tell_console_mic(true))
		return mic_failed(@"The game has not started yet");
	if((!mic_queue || ![audio_device_text(device, kAudioDevicePropertyDeviceUID) isEqualToString:mic_device]) && !record_mic(device))
		return mic_failed(@"Could not start the microphone");
	NSString *error = mic_isolated && !mic_isolator ? @"Voice isolation is not available on this Mac" : nil;
	if(mic_wanted)
	{
		NSMutableDictionary *event = [@{ @"event" : @"mic", @"on" : @YES, @"name" : audio_device_text(device, kAudioObjectPropertyName) } mutableCopy];
		event[@"error"] = error;
		emit(event);
	}
	if(mic_live)
		report_live_mic(mic_wanted ? nil : error);
}

static void set_mic_input(bool from_mac, bool isolated)
{
	if(from_mac == mic_from_mac && isolated == mic_isolated)
		return;
	mic_from_mac = from_mac;
	mic_isolated = isolated;
	if(!mic_queue)
		return;
	stop_mic();
	start_mic();
}

static void use_mic(void)
{
	[AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(BOOL granted) {
		dispatch_async(dispatch_get_main_queue(), ^{
			if(!mic_wanted && !mic_live)
				return;
			if(granted)
				start_mic();
			else
				mic_failed(@"Allow the microphone for Another in System Settings, under Privacy & Security");
		});
	}];
}

static void set_mic(bool on)
{
	mic_wanted = on;
	show_mute_light(!mic_wanted && !mic_live);
	if(on)
		return use_mic();
	if(atomic_load(&mic_told))
		tell_console_mic(false);
	if(!mic_live)
		stop_mic();
	emit(@{ @"event" : @"mic", @"on" : @NO });
}

/// Lets the people watching hear the microphone, whether or not the PS5 does.
static void set_live_mic(bool on)
{
	mic_live = on;
	live_set_voice(&live, on);
	show_mute_light(!mic_wanted && !mic_live);
	if(on)
		return use_mic();
	if(!mic_wanted)
		stop_mic();
	report_live_mic(nil);
}

/// The controller's button silences every microphone at once, so its light can be trusted.
static void press_mute(void)
{
	bool talking = mic_wanted || mic_live;
	if(talking ? mic_live : atomic_load(&live.running))
		set_live_mic(!talking);
	if(!talking || mic_wanted)
		set_mic(!talking);
}

/// Moves to the controller's microphone when it is plugged in, and away when it goes.
static void watch_mics(void)
{
	AudioObjectPropertySelector changes[] = { kAudioHardwarePropertyDevices, kAudioHardwarePropertyDefaultInputDevice };
	for(size_t i = 0; i < sizeof(changes) / sizeof(changes[0]); i++)
	{
		AudioObjectPropertyAddress address = audio_property(changes[i], kAudioObjectPropertyScopeGlobal);
		AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &address, dispatch_get_main_queue(), ^(UInt32 count, const AudioObjectPropertyAddress *addresses) {
			if(mic_queue && ![audio_device_text(find_mic(), kAudioDevicePropertyDeviceUID) isEqualToString:mic_device])
				start_mic();
		});
	}
}

#pragma mark - Mute button

#define SONY 0x054c
#define DUALSENSE 0x0ce6
#define DUALSENSE_EDGE 0x0df2
#define USB_REPORT 0x01
#define BLUETOOTH_REPORT 0x31
#define MUTE_PRESSED 0x04

// Only the main thread touches these. GameController leaves out the mute button, so it is read here.
static IOHIDDeviceRef mute_device;
static uint8_t mute_report[128];
static bool mute_down;

static size_t fill_light_report(uint8_t report[FEEL_REPORT_SIZE], bool bluetooth, bool lit)
{
	uint8_t *state = feel_report(report, bluetooth);
	state[1] = 0x01 | 0x02; // sets the mute light, and whether the controller silences its own microphone
	state[8] = lit;
	return feel_seal(report, bluetooth);
}

static bool on_bluetooth(IOHIDDeviceRef device)
{
	CFTypeRef transport = IOHIDDeviceGetProperty(device, CFSTR(kIOHIDTransportKey));
	return transport && CFEqual(transport, CFSTR("Bluetooth"));
}

/// The controller's orange light, on while the microphone is off.
static void show_mute_light(bool lit)
{
	if(!mute_device)
		return;
	uint8_t report[FEEL_REPORT_SIZE];
	size_t size = fill_light_report(report, on_bluetooth(mute_device), lit);
	IOHIDDeviceSetReport(mute_device, kIOHIDReportTypeOutput, report[0], report, (CFIndex)size);
}

static bool reads_mute(uint32_t id, const uint8_t *report, CFIndex size)
{
	CFIndex at = id == BLUETOOTH_REPORT ? 11 : 10;
	return size > at && (report[at] & MUTE_PRESSED);
}

static void on_mute_report(void *user, IOReturn result, void *sender, IOHIDReportType type, uint32_t id, uint8_t *report, CFIndex size)
{
	if(id != USB_REPORT && id != BLUETOOTH_REPORT)
		return;
	bool down = reads_mute(id, report, size);
	if(down == mute_down)
		return;
	mute_down = down;
	os_unfair_lock_lock(&input_lock);
	bool ours = focused && !paused && session_live && atomic_load(&last_frame) >= 0;
	os_unfair_lock_unlock(&input_lock);
	if(down && ours)
		press_mute();
}

static void mute_device_added(void *user, IOReturn result, void *sender, IOHIDDeviceRef device)
{
	mute_device = device;
	mute_down = false;
	IOHIDDeviceRegisterInputReportCallback(device, mute_report, sizeof(mute_report), on_mute_report, NULL);
	show_mute_light(!mic_wanted && !mic_live);
	feel_use_dualsense(&feel, device, on_bluetooth(device));
}

static void mute_device_removed(void *user, IOReturn result, void *sender, IOHIDDeviceRef device)
{
	if(mute_device == device)
		mute_device = NULL;
	feel_lose_dualsense(&feel, device);
}

static void watch_mute_button(void)
{
	static IOHIDManagerRef manager;
	manager = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
	NSArray *controllers = @[
		@{ @kIOHIDVendorIDKey : @SONY, @kIOHIDProductIDKey : @DUALSENSE },
		@{ @kIOHIDVendorIDKey : @SONY, @kIOHIDProductIDKey : @DUALSENSE_EDGE },
	];
	IOHIDManagerSetDeviceMatchingMultiple(manager, (__bridge CFArrayRef)controllers);
	IOHIDManagerRegisterDeviceMatchingCallback(manager, mute_device_added, NULL);
	IOHIDManagerRegisterDeviceRemovalCallback(manager, mute_device_removed, NULL);
	IOHIDManagerScheduleWithRunLoop(manager, CFRunLoopGetMain(), kCFRunLoopCommonModes);
	IOHIDManagerOpen(manager, kIOHIDOptionsTypeNone);
}

#pragma mark - Recording and going live

static void on_picture(CVPixelBufferRef frame, double time)
{
	recorder_picture(&recorder, frame, time);
	live_picture(&live, frame, time);
	clips_picture(&clips, frame, time);
}

static void on_sound(NSData *samples, double time)
{
	recorder_sound(&recorder, samples, time);
	live_sound(&live, samples, time);
	clips_sound(&clips, samples, time);
}

/// Decodes the picture only while something uses it. Called on the capture's queue.
static void update_capture(void)
{
	bool streaming = atomic_load(&live.running);
	if(!streaming)
		live_stop_encoders(&live);
	clips_set(&clips, atomic_load(&clips_wanted) && session_live);
	if(!streaming && !recorder_on(&recorder) && !clips.on)
	{
		capture_end(&capture);
		return;
	}
	os_unfair_lock_lock(&config_lock);
	NSData *config = video_config;
	os_unfair_lock_unlock(&config_lock);
	capture_begin(&capture, config, h265);
}

/// Records to a path that follows the quality's name, or stops when there is none.
static void record(NSString *request)
{
	NSUInteger space = [request rangeOfString:@" "].location;
	NSString *path = space == NSNotFound ? @"" : [request substringFromIndex:space + 1];
	bool playing = session_live;
	dispatch_async(capture.queue, ^{
		if(!path.length)
			recorder_stop(&recorder);
		else if(playing && !recorder_on(&recorder))
		{
			NSString *error = recorder_start(&recorder, path, recording_quality([request substringToIndex:space]), ^(NSString *saved, NSString *failure) {
				NSMutableDictionary *event = [@{ @"event" : @"recording", @"on" : @NO, @"path" : saved ?: @"" } mutableCopy];
				event[@"error"] = failure;
				emit(event);
				dispatch_async(capture.queue, ^{ update_capture(); });
			});
			NSMutableDictionary *event = [@{ @"event" : @"recording", @"on" : @(!error), @"path" : @"" } mutableCopy];
			event[@"error"] = error;
			emit(event);
		}
		update_capture();
	});
}

static void save_clip(NSString *path)
{
	dispatch_async(capture.queue, ^{
		clips_save(&clips, path, ^(NSString *saved, NSString *failure) {
			NSMutableDictionary *event = [@{ @"event" : @"clip", @"path" : saved ?: @"" } mutableCopy];
			event[@"error"] = failure;
			emit(event);
		});
	});
}

static void go_live(NSDictionary *request)
{
	NSString *url = request[@"url"], *key = request[@"key"];
	if(!session_live || !url.length || !key.length)
		return;
	bool small = [request[@"quality"] isEqual:@"720p"], voice = [request[@"mic"] boolValue];
	LiveRequest wanted = {
		.url = url,
		.key = key,
		.width = small ? 1280 : 1920,
		.height = small ? 720 : 1080,
		.bitrate = small ? 4500000 : 6000000,
		.authorities = "/etc/ssl/cert.pem",
	};
	bool started = live_start(&live, wanted, ^(NSString *state, NSString *reason) {
		bool over = [state isEqualToString:@"off"];
		if(over)
		{
			dispatch_async(capture.queue, ^{ update_capture(); });
			dispatch_async(dispatch_get_main_queue(), ^{
				if(mic_live)
					set_live_mic(false);
			});
		}
		emit(@{ @"event" : @"live", @"state" : state, @"reason" : reason ?: @"" });
	});
	if(!started)
		return;
	dispatch_async(capture.queue, ^{ update_capture(); });
	dispatch_async(dispatch_get_main_queue(), ^{ set_live_mic(voice); });
}

/// Ends the stream and closes the recording before the helper quits.
static void finish_capture(void)
{
	live_stop(&live);
	dispatch_sync(capture.queue, ^{ recorder_stop(&recorder); });
	recorder_wait(&recorder);
	clips_wait(&clips);
	for(int i = 0; i < 20 && atomic_load(&live.running); i++)
		usleep(50 * 1000);
}

#pragma mark - Session

static void stop_session(void)
{
	atomic_store(&stopping, true);
	os_unfair_lock_lock(&input_lock);
	if(session_live)
		chiaki_session_stop(&session);
	else if(away_session)
		chiaki_holepunch_main_thread_cancel(away_session, false);
	os_unfair_lock_unlock(&input_lock);
}

static void read_commands(void)
{
	NSString *line;
	while((line = read_line()))
	{
		NSArray<NSString *> *parts = [line componentsSeparatedByString:@" "];
		NSString *value = parts.count > 1 ? parts[1] : @"";
		if([parts[0] isEqualToString:@"stop"])
			break;
		if([parts[0] isEqualToString:@"mute"])
		{
			atomic_store(&muted, value.boolValue);
			continue;
		}
		if([parts[0] isEqualToString:@"mic"])
		{
			bool on = value.boolValue;
			dispatch_async(dispatch_get_main_queue(), ^{ set_mic(on); });
			continue;
		}
		if([parts[0] isEqualToString:@"mic_input"] && parts.count == 3)
		{
			bool from_mac = [value isEqualToString:@"mac"];
			bool isolated = parts[2].boolValue;
			dispatch_async(dispatch_get_main_queue(), ^{ set_mic_input(from_mac, isolated); });
			continue;
		}
		os_unfair_lock_lock(&input_lock);
		if([parts[0] isEqualToString:@"keys"])
		{
			hold_keys((uint32_t)value.longLongValue);
			send_input();
		}
		else if([parts[0] isEqualToString:@"sticks"] && parts.count == 5)
		{
			trackpad_state.left_x = (int16_t)parts[1].intValue;
			trackpad_state.left_y = (int16_t)parts[2].intValue;
			trackpad_state.right_x = (int16_t)parts[3].intValue;
			trackpad_state.right_y = (int16_t)parts[4].intValue;
			send_input();
		}
		else if([parts[0] isEqualToString:@"touch"] && parts.count > 1)
		{
			static int fingers[2] = { -1, -1 };
			bool down = parts.count == 4;
			touch(&trackpad_state, &fingers[value.intValue & 1], down, down ? (uint16_t)parts[2].intValue : 0, down ? (uint16_t)parts[3].intValue : 0);
			send_input();
		}
		else if([parts[0] isEqualToString:@"text"] && session_live)
		{
			NSData *json = [[line substringFromIndex:MIN(line.length, 5)] dataUsingEncoding:NSUTF8StringEncoding];
			NSString *text = [NSJSONSerialization JSONObjectWithData:json options:NSJSONReadingFragmentsAllowed error:nil];
			if([text isKindOfClass:NSString.class])
				chiaki_session_keyboard_set_text(&session, text.UTF8String);
		}
		else if([parts[0] isEqualToString:@"text_done"] && session_live)
		{
			if(value.boolValue)
				chiaki_session_keyboard_accept(&session);
			else
				chiaki_session_keyboard_reject(&session);
		}
		else if([parts[0] isEqualToString:@"focus"])
		{
			focused = value.boolValue;
			feel_set_active(&feel, focused && !paused);
			send_input();
		}
		else if([parts[0] isEqualToString:@"pause"])
		{
			paused = value.boolValue;
			feel_set_active(&feel, focused && !paused);
			send_input();
		}
		else if([parts[0] isEqualToString:@"pin"] && session_live)
			chiaki_session_set_login_pin(&session, (const uint8_t *)value.UTF8String, strlen(value.UTF8String));
		else if([parts[0] isEqualToString:@"record"])
			record([line substringFromIndex:MIN(line.length, 7)]);
		else if([parts[0] isEqualToString:@"keep_clips"])
		{
			atomic_store(&clips_wanted, value.boolValue);
			dispatch_async(capture.queue, ^{ update_capture(); });
		}
		else if([parts[0] isEqualToString:@"clip"] && value.length)
			save_clip([line substringFromIndex:5]);
		else if([parts[0] isEqualToString:@"live"])
		{
			NSData *json = [[line substringFromIndex:MIN(line.length, 5)] dataUsingEncoding:NSUTF8StringEncoding];
			NSDictionary *request = [NSJSONSerialization JSONObjectWithData:json options:0 error:nil];
			if([request isKindOfClass:NSDictionary.class])
				go_live(request);
			else
				live_stop(&live);
		}
		else if([parts[0] isEqualToString:@"live_mic"])
			dispatch_async(dispatch_get_main_queue(), ^{
				if(atomic_load(&live.running))
					set_live_mic(value.boolValue);
			});
		else if([parts[0] isEqualToString:@"live_hide"])
			atomic_store(&live.hidden, value.boolValue);
		else if([parts[0] isEqualToString:@"feel"] && parts.count == 3)
			feel_set(&feel, value.doubleValue, parts[2].boolValue);
		else if([parts[0] isEqualToString:@"swap_view"])
			swap_view = value.boolValue;
		else if([parts[0] isEqualToString:@"refresh"])
			refresh_picture(false);
		else if([parts[0] isEqualToString:@"sleep"] && session_live)
			chiaki_session_goto_bed(&session);
		os_unfair_lock_unlock(&input_lock);
	}
	stop_session();
}

static NSString *state_of(const char *host)
{
	return [discover(@[ string_or_empty(host) ], 1).firstObject objectForKey:@"state"];
}

static bool wake(const char *host, const char *regist_key)
{
	NSString *state = state_of(host) ?: state_of(host);
	if([state isEqualToString:@"ready"])
		return true;
	emit(@{ @"event" : @"waking" });
	char key[CHIAKI_SESSION_AUTH_SIZE + 1] = { 0 };
	memcpy(key, regist_key, CHIAKI_SESSION_AUTH_SIZE);
	uint64_t credential = strtoull(key, NULL, 16);
	for(int second = 0; second < WAKE_TIMEOUT_S && !atomic_load(&stopping); second++)
	{
		if(second % 5 == 0)
			chiaki_discovery_wakeup(&chiaki_logger, NULL, host, credential, true);
		if([state_of(host) isEqualToString:@"ready"])
			return true;
		usleep(650 * 1000);
	}
	return false;
}

static bool find_console(NSDictionary *away, uint8_t uid[32])
{
	ChiakiHolepunchDeviceInfo *devices = NULL;
	size_t count = 0;
	ChiakiErrorCode err = CHIAKI_ERR_UNKNOWN;
	for(int attempt = 0; attempt < 3 && err != CHIAKI_ERR_SUCCESS && !atomic_load(&stopping); attempt++)
		err = chiaki_holepunch_list_devices([away[@"token"] UTF8String], CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5, &devices, &count, &chiaki_logger);
	if(err != CHIAKI_ERR_SUCCESS)
		return false;
	int usable = 0, found = -1, only = -1;
	for(size_t i = 0; i < count; i++)
	{
		if(!devices[i].remoteplay_enabled)
			continue;
		usable++;
		only = (int)i;
		if([string_or_empty(devices[i].device_name) isEqual:away[@"name"]])
			found = (int)i;
	}
	// A console that was renamed since pairing is still the right one when there is no other.
	if(found < 0 && usable == 1)
		found = only;
	if(found >= 0)
		memcpy(uid, devices[found].device_uid, sizeof(devices[found].device_uid));
	chiaki_holepunch_free_device_list(&devices);
	return found >= 0;
}

/// Wakes the console through the player's account and finds a direct way to it. Returns why it could not, or nil.
static NSString *reach_console(const uint8_t uid[32])
{
	NSString *offline = @"Could not reach PlayStation. Check your internet";
	if(chiaki_holepunch_upnp_discover(away_session) != CHIAKI_ERR_SUCCESS || chiaki_holepunch_session_create(away_session) != CHIAKI_ERR_SUCCESS || holepunch_session_create_offer(away_session) != CHIAKI_ERR_SUCCESS)
		return offline;
	ChiakiErrorCode err = chiaki_holepunch_session_start(away_session, uid, CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5);
	if(err != CHIAKI_ERR_SUCCESS)
		return @"Your PS5 did not answer. Leave it on or in rest mode, connected to the internet";
	if(chiaki_holepunch_session_punch_hole(away_session, CHIAKI_HOLEPUNCH_PORT_TYPE_CTRL) != CHIAKI_ERR_SUCCESS)
		return @"This network blocks the way to your PS5. Try another one, like your phone's hotspot";
	return nil;
}

static NSString *quit_message(ChiakiQuitReason reason)
{
	if(atomic_load(&login_refused) && !atomic_load(&got_through))
		return @"The PS5 did not sign you in. Choose your profile on the TV, or restart the PS5";
	switch(reason)
	{
		case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_IN_USE:
			return @"Someone else is using Remote Play on this PS5";
		case CHIAKI_QUIT_REASON_SESSION_REQUEST_CONNECTION_REFUSED:
			return @"The PS5 refused the connection. Check Remote Play is on";
		case CHIAKI_QUIT_REASON_STREAM_CONNECTION_REMOTE_SHUTDOWN:
			return @"The PS5 was turned off";
		case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_CRASH:
			return @"Remote Play stopped working on your PS5. Try again, or restart the PS5";
		case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_VERSION_MISMATCH:
			return @"This PS5's system software does not work with Another yet";
		case CHIAKI_QUIT_REASON_STREAM_CONNECTION_REMOTE_DISCONNECTED:
			return @"The PS5 ended the connection";
		case CHIAKI_QUIT_REASON_PSN_REGIST_FAILED:
			return @"Could not link this PS5 through PlayStation. Try again";
		default:
			return atomic_load(&got_through) ? @"The connection to your PS5 was lost" : @"Could not connect to your PS5. Try again";
	}
}

/// A console that just woke says it is ready before its stream is, then counts the failed try as
/// someone playing for a few seconds. Both pass on their own.
static bool worth_another_try(ChiakiQuitReason reason, bool away)
{
	if(reason == CHIAKI_QUIT_REASON_SESSION_REQUEST_CONNECTION_REFUSED)
		return true;
	if(away || atomic_load(&got_through))
		return false;
	switch(reason)
	{
		case CHIAKI_QUIT_REASON_SESSION_REQUEST_UNKNOWN:
		case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_IN_USE:
		case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_CRASH:
		case CHIAKI_QUIT_REASON_CTRL_UNKNOWN:
		case CHIAKI_QUIT_REASON_CTRL_CONNECT_FAILED:
		case CHIAKI_QUIT_REASON_CTRL_CONNECTION_REFUSED:
		case CHIAKI_QUIT_REASON_STREAM_CONNECTION_UNKNOWN:
		case CHIAKI_QUIT_REASON_STREAM_CONNECTION_REMOTE_DISCONNECTED:
			return true;
		default:
			return false;
	}
}

static void run_stream(NSDictionary *request)
{
	NSString *host = request[@"host"];
	ChiakiConnectInfo info = { .ps5 = true };
	info.host = host.UTF8String;
	if(!info.host || !copy_base64(request[@"regist_key"], info.regist_key, sizeof(info.regist_key)) || !copy_base64(request[@"morning"], info.morning, sizeof(info.morning)))
	{
		emit(@{ @"event" : @"quit", @"reason" : @"Pair this PS5 again" });
		return;
	}
	h265 = ![request[@"codec"] isEqual:@"h264"];
	chiaki_connect_video_profile_preset(&info.video_profile, CHIAKI_VIDEO_RESOLUTION_PRESET_1080p, CHIAKI_VIDEO_FPS_PRESET_60);
	info.video_profile.codec = h265 ? CHIAKI_CODEC_H265 : CHIAKI_CODEC_H264;
	if([request[@"bitrate"] unsignedIntValue])
		info.video_profile.bitrate = [request[@"bitrate"] unsignedIntValue];
	info.video_profile_auto_downgrade = true;
	info.enable_dualsense = true;
	info.enable_keyboard = true;
	info.packet_loss_max = 0.05;

	NSDictionary *away = request[@"away"];
	bool forced = getenv("ANOTHER_PS5_AWAY") != NULL;
	uint8_t uid[32];
	if(![away isKindOfClass:NSDictionary.class] || (!forced && (state_of(info.host) || state_of(info.host))))
		away = nil;
	if(away)
	{
		emit(@{ @"event" : @"away" });
		NSString *problem = away[@"error"];
		if(!problem && !copy_base64(away[@"account_id"], info.psn_account_id, sizeof(info.psn_account_id)))
			problem = @"Sign in to PlayStation again";
		if(!problem && !find_console(away, uid))
			problem = @"PlayStation could not find your PS5. Check Remote Play is on";
		if(problem)
		{
			emit(@{ @"event" : @"quit", @"reason" : atomic_load(&stopping) ? @"" : problem });
			return;
		}
		if([away[@"bitrate"] unsignedIntValue])
			info.video_profile.bitrate = [away[@"bitrate"] unsignedIntValue];
	}
	else if(!wake(info.host, info.regist_key))
	{
		emit(@{ @"event" : @"quit", @"reason" : @"The PS5 did not wake up" });
		return;
	}

	for(int attempt = 0; attempt < CONNECT_ATTEMPTS && !atomic_load(&stopping); attempt++)
	{
		if(attempt > 0)
			sleep(CONNECT_RETRY_S);
		quit_reason = CHIAKI_QUIT_REASON_NONE;
		atomic_store(&got_through, false);
		atomic_store(&login_refused, false);
		atomic_store(&last_frame, -1);
		if(away && !(info.holepunch_session = chiaki_holepunch_session_init([away[@"token"] UTF8String], &chiaki_logger)))
			break;
		if(chiaki_session_init(&session, &info, &chiaki_logger) != CHIAKI_ERR_SUCCESS)
			break;
		ChiakiOpusDecoder opus;
		chiaki_opus_decoder_init(&opus, &chiaki_logger);
		chiaki_opus_decoder_set_cb(&opus, on_audio_settings, on_audio, NULL);
		ChiakiAudioSink sink;
		chiaki_opus_decoder_get_sink(&opus, &sink);
		chiaki_session_set_audio_sink(&session, &sink);
		chiaki_session_set_haptics_sink(&session, &(ChiakiAudioSink){ .frame_cb = on_haptics });
		chiaki_session_set_video_sample_cb(&session, on_video, NULL);
		chiaki_session_set_event_cb(&session, on_event, NULL);

		NSString *problem = nil;
		if(away)
		{
			os_unfair_lock_lock(&input_lock);
			away_session = info.holepunch_session;
			os_unfair_lock_unlock(&input_lock);
			problem = reach_console(uid);
			os_unfair_lock_lock(&input_lock);
			away_session = NULL;
			os_unfair_lock_unlock(&input_lock);
		}
		bool started = !problem && chiaki_session_start(&session) == CHIAKI_ERR_SUCCESS;
		if(started)
		{
			os_unfair_lock_lock(&input_lock);
			session_live = true;
			if(atomic_load(&stopping))
				chiaki_session_stop(&session);
			os_unfair_lock_unlock(&input_lock);
			dispatch_async(capture.queue, ^{ update_capture(); });
			chiaki_session_join(&session);
			os_unfair_lock_lock(&input_lock);
			session_live = false;
			os_unfair_lock_unlock(&input_lock);
		}
		chiaki_session_fini(&session);
		chiaki_opus_decoder_fini(&opus);
		if(problem)
		{
			emit(@{ @"event" : @"quit", @"reason" : atomic_load(&stopping) ? @"" : problem });
			return;
		}
		if(!started || !worth_another_try(quit_reason, away != nil))
			break;
		if(atomic_load(&login_refused) && attempt + 1 >= LOGIN_ATTEMPTS)
			break;
	}
	emit(@{ @"event" : @"quit", @"reason" : atomic_load(&stopping) ? @"" : quit_message(quit_reason) });
}

static int cmd_stream(void)
{
	signal(SIGPIPE, SIG_IGN);
	NSDictionary *request = read_request();
	chiaki_controller_state_set_idle(&pad_state);
	chiaki_controller_state_set_idle(&key_state);
	chiaki_controller_state_set_idle(&trackpad_state);
	capture.queue = dispatch_queue_create("another.capture", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
	capture.picture = on_picture;
	capture.sound = on_sound;
	live_init(&live);
	clips_init(&clips, capture.queue);
	feel_init(&feel);
	[NSApplication sharedApplication];
	NSApp.activationPolicy = NSApplicationActivationPolicyProhibited;
	watch_controllers();
	[NSThread detachNewThreadWithBlock:^{ read_commands(); }];
	[NSThread detachNewThreadWithBlock:^{ watch_picture(); }];
	watch_mics();
	watch_mute_button();
	NSThread *stream = [[NSThread alloc] initWithBlock:^{
		run_stream(request);
		feel_stop(&feel);
		finish_capture();
		exit(0);
	}];
	stream.stackSize = STREAM_STACK_SIZE;
	stream.qualityOfService = NSQualityOfServiceUserInteractive;
	[stream start];
	[NSApp run];
	return 0;
}

/// Reports the controller and what is pressed on it until stdin closes.
static int cmd_controller(void)
{
	signal(SIGPIPE, SIG_IGN);
	reports_presses = true;
	[NSApplication sharedApplication];
	NSApp.activationPolicy = NSApplicationActivationPolicyProhibited;
	watch_controllers();
	[NSThread detachNewThreadWithBlock:^{
		while(read_line())
			;
		exit(0);
	}];
	[NSApp run];
	return 0;
}

int main(int argc, char *argv[])
{
	@autoreleasepool
	{
		chiaki_log_init(&chiaki_logger, CHIAKI_LOG_WARNING | CHIAKI_LOG_ERROR | (getenv("ANOTHER_PS5_VERBOSE") ? CHIAKI_LOG_INFO : 0), log_line, NULL);
		if(chiaki_lib_init() != CHIAKI_ERR_SUCCESS)
			return fail(@"Could not start the PS5 engine");
		NSString *command = argc > 1 ? @(argv[1]) : @"";
		if([command isEqualToString:@"discover"])
			return cmd_discover();
		if([command isEqualToString:@"login-url"])
			return answer(@{ @"url" : login_url(), @"redirect" : REDIRECT });
		if([command isEqualToString:@"token"])
			return cmd_token();
		if([command isEqualToString:@"account"])
			return cmd_account();
		if([command isEqualToString:@"pair"])
			return cmd_pair();
		if([command isEqualToString:@"stream"])
			return cmd_stream();
		if([command isEqualToString:@"controller"])
			return cmd_controller();
		fprintf(stderr, "usage: another-ps5 discover | login-url | account | token | pair | stream | controller\n");
		return 2;
	}
}
