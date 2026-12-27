// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// The PS5 side of Another, as a separate program on top of chiaki-ng's library.
// Requests arrive as JSON on stdin, so keys never show up in the process list. Answers are JSON on
// stdout, except for `stream`, which writes video packets to stdout and JSON events to stderr.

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
#include <chiaki/session.h>

#include "audio_buffer.h"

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

static NSArray *discover(const char *address, int rounds)
{
	NSMutableDictionary *found = [NSMutableDictionary dictionary];
	ChiakiDiscovery discovery;
	if(chiaki_discovery_init(&discovery, &chiaki_logger, AF_INET) != CHIAKI_ERR_SUCCESS)
		return @[];
	ChiakiDiscoveryThread thread;
	if(chiaki_discovery_thread_start(&thread, &discovery, on_discovered, (__bridge void *)found) == CHIAKI_ERR_SUCCESS)
	{
		struct sockaddr_in target = { .sin_family = AF_INET, .sin_port = htons(CHIAKI_DISCOVERY_PORT_PS5) };
		inet_pton(AF_INET, address, &target.sin_addr);
		ChiakiDiscoveryPacket packet = {
			.cmd = CHIAKI_DISCOVERY_CMD_SRCH,
			.protocol_version = CHIAKI_DISCOVERY_PROTOCOL_VERSION_PS5,
		};
		for(int i = 0; i < rounds; i++)
		{
			chiaki_discovery_send(&discovery, &packet, (struct sockaddr *)&target, sizeof(target));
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
	return [NSString stringWithFormat:@"https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/authorize?service_entity=urn:service-entity:psn&response_type=code&client_id=%@&redirect_uri=%@&scope=%@&request_locale=en_US&ui=pr&service_logo=ps&layout_type=popup&smcid=remoteplay&prompt=always&PlatformPrivacyWs1=minimal",
		CLIENT_ID, escaped(REDIRECT), escaped(SCOPE)];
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
	NSString *token = psn_request(TOKEN_URL, body)[@"access_token"];
	if(!token.length)
		return fail(@"PlayStation did not accept the sign-in. Try again");
	NSString *user = [psn_request([NSString stringWithFormat:@"%@/%@", TOKEN_URL, escaped(token)], nil)[@"user_id"] description];
	uint64_t account = CFSwapInt64HostToLittle(strtoull(user.UTF8String ?: "", NULL, 10));
	if(!account)
		return fail(@"PlayStation did not return an account");
	return answer(@{ @"account_id" : [[NSData dataWithBytes:&account length:sizeof(account)] base64EncodedStringWithOptions:0] });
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
}

#pragma mark - Video

#define FLAG_CONFIG (1ull << 63)
#define FLAG_KEY_FRAME (1ull << 62)
#define PACKET_HEADER_SIZE 12

static bool h265;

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
	if(!config)
		atomic_store(&last_frame, session.stream_connection.video_receiver->frame_index_cur);
	uint64_t header = CFSwapInt64HostToBig((config ? FLAG_CONFIG : frame_time(session.stream_connection.video_receiver->frame_index_cur)) | (key ? FLAG_KEY_FRAME : 0));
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
static ChiakiControllerState pad_state;
static ChiakiControllerState key_state;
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
		chiaki_controller_state_or(&state, &pad_state, &key_state);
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
	state.buttons = buttons;
	state.l2_state = (uint8_t)(pad.leftTrigger.value * UINT8_MAX);
	state.r2_state = (uint8_t)(pad.rightTrigger.value * UINT8_MAX);
	state.left_x = axis(pad.leftThumbstick.xAxis.value);
	state.left_y = axis(-pad.leftThumbstick.yAxis.value);
	state.right_x = axis(pad.rightThumbstick.xAxis.value);
	state.right_y = axis(-pad.rightThumbstick.yAxis.value);
	os_unfair_lock_lock(&input_lock);
	pad_state = state;
	send_input();
	uint32_t now = pressed(&state);
	bool changed = reports_presses && now != last_pressed;
	last_pressed = now;
	os_unfair_lock_unlock(&input_lock);
	if(changed)
		emit(@{ @"event" : @"pressed", @"controls" : @(now) });
}

static void report_controller(void)
{
	GCController *controller = nil;
	for(GCController *candidate in GCController.controllers)
	{
		if(candidate.extendedGamepad)
			controller = candidate;
	}
	NSMutableDictionary *event = [@{ @"event" : @"controller", @"name" : controller ? controller.vendorName ?: @"Controller" : @"" } mutableCopy];
	if(controller.battery && controller.battery.batteryState != GCDeviceBatteryStateUnknown)
		event[@"battery"] = @((int)lroundf(controller.battery.batteryLevel * 100));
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
		report_controller();
	}];
	for(GCController *controller in GCController.controllers)
		use_controller(controller);
	report_controller();
}

#pragma mark - Streaming

#define WAKE_TIMEOUT_S 45
#define CONNECT_ATTEMPTS 6
#define CONNECT_RETRY_S 2
#define STUCK_FRAMES 8
#define REFRESH_INTERVAL_NS (500 * NSEC_PER_MSEC)
#define RECEIVE_BUFFER_SIZE (1 << 20)

static atomic_bool stopping;
static ChiakiQuitReason quit_reason;

static void on_event(ChiakiEvent *event, void *user)
{
	switch(event->type)
	{
		case CHIAKI_EVENT_CONNECTED:
			setsockopt(session.stream_connection.takion.sock, SOL_SOCKET, SO_RCVBUF, &(int){ RECEIVE_BUFFER_SIZE }, sizeof(int));
			emit(@{ @"event" : @"connected" });
			break;
		case CHIAKI_EVENT_LOGIN_PIN_REQUEST:
			emit(@{ @"event" : @"login_pin", @"incorrect" : @(event->login_pin_request.pin_incorrect) });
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

/// The console normally steers around a lost frame by itself. This catches the times it does not.
static void watch_picture(void)
{
	while(!atomic_load(&stopping))
	{
		usleep(50 * 1000);
		os_unfair_lock_lock(&input_lock);
		refresh_picture(true);
		os_unfair_lock_unlock(&input_lock);
	}
}

#pragma mark - Microphone

#define MIC_RATE 48000
#define MIC_FRAME 480
#define MIC_BUFFERS 4
#define MIC_LEVEL_FRAMES 10

// Only the capture thread touches these while the microphone is on.
static ChiakiOpusEncoder mic_encoder;
static int16_t mic_frame[MIC_FRAME * 2];
static size_t mic_filled;
static int mic_peak;
static int mic_level_frames;

// Only the main thread touches these.
static AudioQueueRef mic_queue;
static NSString *mic_device;
static bool mic_wanted;
static bool mic_connected;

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

/// The controller's own microphone, which a Mac only sees over USB, or else the Mac's chosen one.
static AudioObjectID find_mic(void)
{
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
			if([audio_device_text(devices[i], kAudioObjectPropertyName) containsString:@"DualSense"])
				return devices[i];
		}
	}
	AudioObjectID device = kAudioObjectUnknown;
	size = sizeof(device);
	address = audio_property(kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal);
	AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, NULL, &size, &device);
	return device;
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
	take_mic_samples(buffer->mAudioData, buffer->mAudioDataByteSize / sizeof(int16_t));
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
	os_unfair_lock_lock(&input_lock);
	bool live = session_live && atomic_load(&last_frame) >= 0;
	if(live)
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
	return live;
}

static void mic_failed(NSString *reason)
{
	mic_wanted = false;
	show_mute_light(true);
	stop_mic();
	if(mic_connected)
		tell_console_mic(false);
	emit(@{ @"event" : @"mic", @"on" : @NO, @"error" : reason });
}

static void start_mic(void)
{
	AudioObjectID device = find_mic();
	if(device == kAudioObjectUnknown)
		return mic_failed(@"This Mac has no microphone");
	if(!tell_console_mic(true))
		return mic_failed(@"The game has not started yet");
	if(!record_mic(device))
		return mic_failed(@"Could not start the microphone");
	emit(@{ @"event" : @"mic", @"on" : @YES, @"name" : audio_device_text(device, kAudioObjectPropertyName) });
}

static void set_mic(bool on)
{
	mic_wanted = on;
	show_mute_light(!on);
	if(!on)
	{
		stop_mic();
		if(mic_connected)
			tell_console_mic(false);
		emit(@{ @"event" : @"mic", @"on" : @NO });
		return;
	}
	[AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(BOOL granted) {
		dispatch_async(dispatch_get_main_queue(), ^{
			if(!mic_wanted)
				return;
			if(granted)
				start_mic();
			else
				mic_failed(@"Allow the microphone for Another in System Settings, under Privacy & Security");
		});
	}];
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

static size_t fill_light_report(uint8_t report[78], bool bluetooth, bool lit)
{
	static uint8_t sequence;
	memset(report, 0, 78);
	uint8_t *state = report + (bluetooth ? 3 : 1);
	state[1] = 0x01 | 0x02; // sets the mute light, and whether the controller silences its own microphone
	state[8] = lit;
	if(!bluetooth)
	{
		report[0] = 0x02;
		return 48;
	}
	report[0] = BLUETOOTH_REPORT;
	report[1] = (uint8_t)(sequence++ << 4);
	report[2] = 0x10;
	uint8_t header = 0xa2;
	uint32_t check = CFSwapInt32HostToLittle((uint32_t)crc32(crc32(0, &header, 1), report, 74));
	memcpy(report + 74, &check, sizeof(check));
	return 78;
}

/// The controller's orange light, on while the microphone is off.
static void show_mute_light(bool lit)
{
	if(!mute_device)
		return;
	CFTypeRef transport = IOHIDDeviceGetProperty(mute_device, CFSTR(kIOHIDTransportKey));
	uint8_t report[78];
	size_t size = fill_light_report(report, transport && CFEqual(transport, CFSTR("Bluetooth")), lit);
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
		set_mic(!mic_wanted);
}

static void mute_device_added(void *user, IOReturn result, void *sender, IOHIDDeviceRef device)
{
	mute_device = device;
	mute_down = false;
	IOHIDDeviceRegisterInputReportCallback(device, mute_report, sizeof(mute_report), on_mute_report, NULL);
	show_mute_light(!mic_wanted);
}

static void mute_device_removed(void *user, IOReturn result, void *sender, IOHIDDeviceRef device)
{
	if(mute_device == device)
		mute_device = NULL;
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

#pragma mark - Session

static void stop_session(void)
{
	atomic_store(&stopping, true);
	os_unfair_lock_lock(&input_lock);
	if(session_live)
		chiaki_session_stop(&session);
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
		os_unfair_lock_lock(&input_lock);
		if([parts[0] isEqualToString:@"keys"])
		{
			hold_keys((uint32_t)value.longLongValue);
			send_input();
		}
		else if([parts[0] isEqualToString:@"focus"])
		{
			focused = value.boolValue;
			send_input();
		}
		else if([parts[0] isEqualToString:@"pause"])
		{
			paused = value.boolValue;
			send_input();
		}
		else if([parts[0] isEqualToString:@"pin"] && session_live)
			chiaki_session_set_login_pin(&session, (const uint8_t *)value.UTF8String, strlen(value.UTF8String));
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
	return [discover(host, 1).firstObject objectForKey:@"state"];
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

static NSString *quit_message(ChiakiQuitReason reason)
{
	switch(reason)
	{
		case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_IN_USE:
			return @"Someone else is using Remote Play on this PS5";
		case CHIAKI_QUIT_REASON_SESSION_REQUEST_CONNECTION_REFUSED:
			return @"The PS5 refused the connection. Check Remote Play is on";
		case CHIAKI_QUIT_REASON_STREAM_CONNECTION_REMOTE_SHUTDOWN:
			return @"The PS5 was turned off";
		default:
			return string_or_empty(chiaki_quit_reason_string(reason));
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
	info.packet_loss_max = 0.05;

	if(!wake(info.host, info.regist_key))
	{
		emit(@{ @"event" : @"quit", @"reason" : @"The PS5 did not wake up" });
		return;
	}

	for(int attempt = 0; attempt < CONNECT_ATTEMPTS && !atomic_load(&stopping); attempt++)
	{
		if(attempt > 0)
			sleep(CONNECT_RETRY_S);
		quit_reason = CHIAKI_QUIT_REASON_NONE;
		atomic_store(&last_frame, -1);
		if(chiaki_session_init(&session, &info, &chiaki_logger) != CHIAKI_ERR_SUCCESS)
			break;
		ChiakiOpusDecoder opus;
		chiaki_opus_decoder_init(&opus, &chiaki_logger);
		chiaki_opus_decoder_set_cb(&opus, on_audio_settings, on_audio, NULL);
		ChiakiAudioSink sink;
		chiaki_opus_decoder_get_sink(&opus, &sink);
		chiaki_session_set_audio_sink(&session, &sink);
		chiaki_session_set_video_sample_cb(&session, on_video, NULL);
		chiaki_session_set_event_cb(&session, on_event, NULL);

		bool started = chiaki_session_start(&session) == CHIAKI_ERR_SUCCESS;
		if(started)
		{
			os_unfair_lock_lock(&input_lock);
			session_live = true;
			if(atomic_load(&stopping))
				chiaki_session_stop(&session);
			os_unfair_lock_unlock(&input_lock);
			chiaki_session_join(&session);
			os_unfair_lock_lock(&input_lock);
			session_live = false;
			os_unfair_lock_unlock(&input_lock);
		}
		chiaki_session_fini(&session);
		chiaki_opus_decoder_fini(&opus);
		if(!started || quit_reason != CHIAKI_QUIT_REASON_SESSION_REQUEST_CONNECTION_REFUSED)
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
	[NSApplication sharedApplication];
	NSApp.activationPolicy = NSApplicationActivationPolicyProhibited;
	watch_controllers();
	[NSThread detachNewThreadWithBlock:^{ read_commands(); }];
	[NSThread detachNewThreadWithBlock:^{ watch_picture(); }];
	watch_mics();
	watch_mute_button();
	NSThread *stream = [[NSThread alloc] initWithBlock:^{
		run_stream(request);
		exit(0);
	}];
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
			return answer(discover("255.255.255.255", 3));
		if([command isEqualToString:@"login-url"])
			return answer(@{ @"url" : login_url(), @"redirect" : REDIRECT });
		if([command isEqualToString:@"account"])
			return cmd_account();
		if([command isEqualToString:@"pair"])
			return cmd_pair();
		if([command isEqualToString:@"stream"])
			return cmd_stream();
		if([command isEqualToString:@"controller"])
			return cmd_controller();
		fprintf(stderr, "usage: another-ps5 discover | login-url | account | pair | stream | controller\n");
		return 2;
	}
}
