// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// The PS5 side of Another, as a separate program on top of chiaki-ng's library.
// Requests arrive as JSON on stdin, so keys never show up in the process list. Answers are JSON on
// stdout, except for `stream`, which writes video packets to stdout and JSON events to stderr.

#import <AppKit/AppKit.h>
#import <AudioToolbox/AudioToolbox.h>
#import <Foundation/Foundation.h>
#import <GameController/GameController.h>

#include <arpa/inet.h>
#include <curl/curl.h>
#include <os/lock.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <time.h>

#include <chiaki/discovery.h>
#include <chiaki/opusdecoder.h>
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
