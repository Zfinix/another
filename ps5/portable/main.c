// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// another-ps5 for Windows and Linux. It takes the same commands and writes the same events and
// video packets as the Mac's, in ../src/main.m.

#define _GNU_SOURCE

#include <SDL3/SDL.h>

#include <curl/curl.h>
#include <json-c/json.h>

#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <chiaki/base64.h>
#include <chiaki/discovery.h>
#include <chiaki/opusdecoder.h>
#include <chiaki/opusencoder.h>
#include <chiaki/regist.h>
#include <chiaki/remote/holepunch.h>
#include <chiaki/session.h>

#include "../src/audio_buffer.h"
#include "clips.h"
#include "feel.h"
#include "live.h"
#include "recorder.h"

static ChiakiLog chiaki_logger;

static void log_line(ChiakiLogLevel level, const char *msg, void *user)
{
	fprintf(stderr, "[%c] %s\n", chiaki_log_level_char(level), msg);
}

// Requests and answers

static int answer(json_object *value)
{
	printf("%s\n", json_object_to_json_string_ext(value, JSON_C_TO_STRING_PLAIN));
	fflush(stdout);
	json_object_put(value);
	return 0;
}

static json_object *text_value(const char *text)
{
	return json_object_new_string(text ? text : "");
}

static int fail(const char *reason)
{
	json_object *value = json_object_new_object();
	json_object_object_add(value, "error", text_value(reason));
	answer(value);
	return 1;
}

static json_object *new_event(const char *name)
{
	json_object *event = json_object_new_object();
	json_object_object_add(event, "event", text_value(name));
	return event;
}

static void emit(json_object *event)
{
	fprintf(stderr, "%s\n", json_object_to_json_string_ext(event, JSON_C_TO_STRING_PLAIN));
	fflush(stderr);
	json_object_put(event);
}

/// Reads one line without its ending. The caller frees it.
static char *read_line(void)
{
	size_t length = 0, capacity = 256;
	char *line = malloc(capacity);
	int c;
	while(line && (c = getchar()) != EOF && c != '\n')
	{
		if(length + 1 == capacity)
		{
			char *grown = realloc(line, capacity *= 2);
			if(!grown)
				break;
			line = grown;
		}
		line[length++] = (char)c;
	}
	if(!line || (c == EOF && !length))
	{
		free(line);
		return NULL;
	}
	if(length && line[length - 1] == '\r')
		length--;
	line[length] = 0;
	return line;
}

static json_object *read_request(void)
{
	char *line = read_line();
	json_object *value = line ? json_tokener_parse(line) : NULL;
	free(line);
	if(json_object_is_type(value, json_type_object))
		return value;
	json_object_put(value);
	return json_object_new_object();
}

/// A text from a request or an answer, or an empty one.
static const char *text_of(json_object *object, const char *name)
{
	json_object *value = NULL;
	if(!json_object_is_type(object, json_type_object) || !json_object_object_get_ex(object, name, &value) || !value)
		return "";
	return json_object_get_string(value);
}

static unsigned number_of(json_object *object, const char *name)
{
	json_object *value = NULL;
	return json_object_object_get_ex(object, name, &value) ? (unsigned)json_object_get_int64(value) : 0;
}

static bool copy_base64(const char *text, void *out, size_t size)
{
	uint8_t data[64];
	size_t length = sizeof(data);
	if(chiaki_base64_decode(text, strlen(text), data, &length) != CHIAKI_ERR_SUCCESS || length != size)
		return false;
	memcpy(out, data, size);
	return true;
}

static json_object *base64_value(const void *data, size_t size)
{
	char text[128] = { 0 };
	chiaki_base64_encode(data, size, text, sizeof(text));
	return text_value(text);
}

// Discovery

typedef struct
{
	SDL_Mutex *lock;
	json_object *hosts;
} Found;

static void on_discovered(ChiakiDiscoveryHost *host, void *user)
{
	if(!chiaki_discovery_host_is_ps5(host) || !host->host_id || !host->host_addr)
		return;
	Found *found = user;
	json_object *console = json_object_new_object();
	json_object_object_add(console, "id", text_value(host->host_id));
	json_object_object_add(console, "name", text_value(host->host_name));
	json_object_object_add(console, "host", text_value(host->host_addr));
	json_object_object_add(console, "state", text_value(chiaki_discovery_host_state_string(host->state)));
	json_object_object_add(console, "app", text_value(host->running_app_name));
	SDL_LockMutex(found->lock);
	json_object_object_add(found->hosts, host->host_id, console);
	SDL_UnlockMutex(found->lock);
}

static void ask_at(ChiakiDiscovery *discovery, const char *address)
{
	struct sockaddr_in target = { .sin_family = AF_INET, .sin_port = htons(CHIAKI_DISCOVERY_PORT_PS5) };
	ChiakiDiscoveryPacket packet = {
		.cmd = CHIAKI_DISCOVERY_CMD_SRCH,
		.protocol_version = CHIAKI_DISCOVERY_PROTOCOL_VERSION_PS5,
	};
	if(inet_pton(AF_INET, address, &target.sin_addr) == 1)
		chiaki_discovery_send(discovery, &packet, (struct sockaddr *)&target, sizeof(target));
}

/// The consoles that answer at the address, or at any of the other hosts, as a list.
static json_object *discover(const char *address, json_object *hosts, int rounds)
{
	json_object *list = json_object_new_array();
	ChiakiDiscovery discovery;
	if(chiaki_discovery_init(&discovery, &chiaki_logger, AF_INET) != CHIAKI_ERR_SUCCESS)
		return list;
	Found found = { SDL_CreateMutex(), json_object_new_object() };
	ChiakiDiscoveryThread thread;
	if(chiaki_discovery_thread_start(&thread, &discovery, on_discovered, &found) == CHIAKI_ERR_SUCCESS)
	{
		size_t others = json_object_is_type(hosts, json_type_array) ? json_object_array_length(hosts) : 0;
		for(int i = 0; i < rounds; i++)
		{
			ask_at(&discovery, address);
			for(size_t j = 0; j < others; j++)
			{
				const char *host = json_object_get_string(json_object_array_get_idx(hosts, j));
				if(host)
					ask_at(&discovery, host);
			}
			SDL_Delay(350);
		}
		chiaki_discovery_thread_stop(&thread);
	}
	chiaki_discovery_fini(&discovery);
	json_object_object_foreach(found.hosts, id, console)
	{
		(void)id;
		json_object_array_add(list, json_object_get(console));
	}
	json_object_put(found.hosts);
	SDL_DestroyMutex(found.lock);
	return list;
}

// PSN account

#define CLIENT_ID "ba495a24-818c-472b-b12d-ff231c1b5745"
#define CLIENT_SECRET "mvaiZkRsAsI1IBkY"
#define REDIRECT "https://remoteplay.dl.playstation.net/remoteplay/redirect"
#define TOKEN_URL "https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/token"
#define SCOPE "psn:clientapp referenceDataService:countryConfig.read pushNotification:webSocket.desktop.connect sessionManager:remotePlaySession.system.update"

/// Where each Linux keeps the certificates it trusts. Windows has its own store.
static void trust_system_certificates(void)
{
#ifndef _WIN32
	const char *files[] = { "/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/ca-bundle.pem", "/etc/ssl/cert.pem" };
	for(size_t i = 0; i < SDL_arraysize(files); i++)
	{
		if(access(files[i], R_OK) == 0)
		{
			setenv("SSL_CERT_FILE", files[i], 0);
			return;
		}
	}
#endif
}

static int cmd_login_url(void)
{
	char device[CHIAKI_DUID_STR_SIZE] = { 0 };
	size_t size = sizeof(device);
	chiaki_holepunch_generate_client_device_uid(device, &size);
	char *redirect = curl_easy_escape(NULL, REDIRECT, 0), *scope = curl_easy_escape(NULL, SCOPE, 0);
	char *url = NULL;
	SDL_asprintf(&url, "https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/authorize?service_entity=urn:service-entity:psn&response_type=code&client_id=" CLIENT_ID "&redirect_uri=%s&scope=%s&request_locale=en_US&ui=pr&service_logo=ps&layout_type=popup&smcid=remoteplay&prompt=always&PlatformPrivacyWs1=minimal&duid=%s",
		redirect, scope, device);
	json_object *value = json_object_new_object();
	json_object_object_add(value, "url", text_value(url));
	json_object_object_add(value, "redirect", text_value(REDIRECT));
	SDL_free(url);
	curl_free(redirect);
	curl_free(scope);
	return answer(value);
}

typedef struct
{
	char *data;
	size_t size;
} Response;

static size_t collect(char *data, size_t size, size_t count, void *user)
{
	Response *response = user;
	char *grown = realloc(response->data, response->size + size * count + 1);
	if(!grown)
		return 0;
	response->data = grown;
	memcpy(grown + response->size, data, size * count);
	response->size += size * count;
	grown[response->size] = 0;
	return size * count;
}

/// Returns PlayStation's answer, or NULL when there was none.
static json_object *psn_request(const char *url, const char *body)
{
	Response response = { 0 };
	CURL *curl = curl_easy_init();
	curl_easy_setopt(curl, CURLOPT_URL, url);
	curl_easy_setopt(curl, CURLOPT_USERPWD, CLIENT_ID ":" CLIENT_SECRET);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, collect);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
	if(body)
		curl_easy_setopt(curl, CURLOPT_COPYPOSTFIELDS, body);
	CURLcode code = curl_easy_perform(curl);
	curl_easy_cleanup(curl);
	if(code != CURLE_OK)
		fprintf(stderr, "PSN request failed: %s\n", curl_easy_strerror(code));
	// Sony can drop the connection right after its answer, which Windows reports as an error. A cut off answer does not parse.
	json_object *value = response.data ? json_tokener_parse(response.data) : NULL;
	free(response.data);
	if(json_object_is_type(value, json_type_object))
		return value;
	json_object_put(value);
	return NULL;
}

static json_object *ask_for_token(const char *grant, const char *name, const char *secret)
{
	char *escaped = curl_easy_escape(NULL, secret, 0), *scope = curl_easy_escape(NULL, SCOPE, 0), *redirect = curl_easy_escape(NULL, REDIRECT, 0);
	char *body = NULL;
	SDL_asprintf(&body, "grant_type=%s&%s=%s&scope=%s&redirect_uri=%s", grant, name, escaped, scope, redirect);
	json_object *tokens = psn_request(TOKEN_URL, body);
	SDL_free(body);
	curl_free(escaped);
	curl_free(scope);
	curl_free(redirect);
	return tokens;
}

/// The sign-in code in the address PlayStation sent the player to. The caller frees it with curl_free.
static char *code_in(const char *link)
{
	const char *at = strchr(link, '?');
	while(at)
	{
		at++;
		if(!strncmp(at, "code=", 5))
		{
			int length = (int)strcspn(at + 5, "&#");
			return length ? curl_easy_unescape(NULL, at + 5, length, NULL) : NULL;
		}
		at = strchr(at, '&');
	}
	return NULL;
}

static int cmd_account(void)
{
	char *code = code_in(text_of(read_request(), "link"));
	if(!code)
		return fail("That link has no sign-in code");
	json_object *tokens = ask_for_token("authorization_code", "code", code);
	curl_free(code);
	const char *token = text_of(tokens, "access_token");
	if(!*token)
		return fail("PlayStation did not accept the sign-in. Try again");
	char *escaped = curl_easy_escape(NULL, token, 0), *url = NULL;
	SDL_asprintf(&url, "%s/%s", TOKEN_URL, escaped);
	uint64_t account = SDL_Swap64LE(strtoull(text_of(psn_request(url, NULL), "user_id"), NULL, 10));
	if(!account)
		return fail("PlayStation did not return an account");
	json_object *value = json_object_new_object();
	json_object_object_add(value, "account_id", base64_value(&account, sizeof(account)));
	json_object_object_add(value, "refresh_token", text_value(text_of(tokens, "refresh_token")));
	return answer(value);
}

/// Trades the token kept from signing in for one that works now. It comes with its own replacement.
static int cmd_token(void)
{
	const char *kept = text_of(read_request(), "refresh_token");
	if(!*kept)
		return fail("Sign in to PlayStation first");
	json_object *tokens = ask_for_token("refresh_token", "refresh_token", kept);
	if(!tokens)
		return fail("Could not reach PlayStation. Check your internet");
	const char *token = text_of(tokens, "access_token"), *next = text_of(tokens, "refresh_token");
	json_object *value = json_object_new_object();
	if(!*token && !strcmp(text_of(tokens, "error"), "invalid_grant"))
	{
		json_object_object_add(value, "signed_out", json_object_new_boolean(true));
		return answer(value);
	}
	if(!*token)
		return fail("PlayStation is not answering right now. Try again");
	json_object_object_add(value, "token", text_value(token));
	json_object_object_add(value, "refresh_token", text_value(*next ? next : kept));
	return answer(value);
}

// Pairing

typedef struct
{
	SDL_Semaphore *done;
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
	SDL_SignalSemaphore(pairing->done);
}

static int cmd_discover(void)
{
	json_object *hosts = NULL;
	json_object_object_get_ex(read_request(), "hosts", &hosts);
	return answer(discover("255.255.255.255", hosts, 3));
}

static int cmd_pair(void)
{
	json_object *request = read_request();
	ChiakiRegistInfo info = { .target = CHIAKI_TARGET_PS5_1 };
	info.host = text_of(request, "host");
	info.pin = (uint32_t)strtoul(text_of(request, "pin"), NULL, 10);
	if(!*info.host || !copy_base64(text_of(request, "account_id"), info.psn_account_id, sizeof(info.psn_account_id)))
		return fail("Sign in to PlayStation first");

	Pairing pairing = { .done = SDL_CreateSemaphore(0) };
	ChiakiRegist regist;
	if(chiaki_regist_start(&regist, &chiaki_logger, &info, on_pairing, &pairing) != CHIAKI_ERR_SUCCESS)
		return fail("Could not start pairing");
	bool timed_out = !SDL_WaitSemaphoreTimeout(pairing.done, 20 * 1000);
	if(timed_out)
		chiaki_regist_stop(&regist);
	chiaki_regist_fini(&regist);
	if(timed_out)
		return fail("The PS5 did not answer");
	if(!pairing.paired)
		return fail("The PS5 did not accept that code. Open Link Device again for a new one");
	json_object *value = json_object_new_object();
	json_object_object_add(value, "name", text_value(pairing.host.server_nickname));
	json_object_object_add(value, "regist_key", base64_value(pairing.host.rp_regist_key, sizeof(pairing.host.rp_regist_key)));
	json_object_object_add(value, "morning", base64_value(pairing.host.rp_key, sizeof(pairing.host.rp_key)));
	return answer(value);
}

static Capture capture;
static Recorder recorder;
static Live live;
static Clips clips;
/// How long a recording may take to close when the helper quits.
#define FINISH_MS 3000
/// Whether a game is on. `session_live` says the same to those who hold `input_lock`.
static atomic_bool playing;
/// Whether the last half minute should be kept, whenever a game is on.
static atomic_bool clips_wanted;

// Sound

static SoundBuffer audio;
static SDL_Mutex *audio_lock;
static SDL_AudioStream *speakers;
static atomic_bool muted;

static void SDLCALL render_audio(void *user, SDL_AudioStream *stream, int needed, int total)
{
	int16_t samples[512 * AUDIO_CHANNELS];
	while(needed > 0)
	{
		size_t frames = SDL_min((size_t)needed / (sizeof(int16_t) * AUDIO_CHANNELS) + 1, 512);
		SDL_LockMutex(audio_lock);
		audio_buffer_read(&audio, samples, frames);
		SDL_UnlockMutex(audio_lock);
		int size = (int)(frames * sizeof(int16_t) * AUDIO_CHANNELS);
		if(atomic_load(&muted))
			memset(samples, 0, (size_t)size);
		SDL_PutAudioStreamData(stream, samples, size);
		needed -= size;
	}
}

static void on_audio_settings(uint32_t channels, uint32_t rate, void *user)
{
	if(speakers || channels != AUDIO_CHANNELS)
		return;
	audio_buffer_init(&audio, rate);
	SDL_AudioSpec format = { SDL_AUDIO_S16, AUDIO_CHANNELS, (int)rate };
	speakers = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &format, render_audio, NULL);
	if(!speakers || !SDL_ResumeAudioStreamDevice(speakers))
		fprintf(stderr, "Could not start audio output: %s\n", SDL_GetError());
}

static void on_audio(int16_t *samples, size_t frames, void *user)
{
	SDL_LockMutex(audio_lock);
	audio_buffer_write(&audio, samples, frames);
	SDL_UnlockMutex(audio_lock);
	capture_audio(&capture, samples, frames);
}

// Video

#define FLAG_CONFIG (1ull << 63)
#define FLAG_KEY_FRAME (1ull << 62)
#define PACKET_HEADER_SIZE 12
#define FRAME_US (1000000.0 / 60)

static bool h265;
static ChiakiSession session;
static _Atomic int32_t last_frame = -1;

/// The newest parameter sets, for a recording that starts long after they came.
static SDL_Mutex *config_lock;
static uint8_t video_config[4096];
static size_t video_config_size;

static bool write_all(const uint8_t *data, size_t size)
{
	while(size > 0)
	{
		int written = (int)write(1, data, (unsigned)size);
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

/// The console numbers its frames, so their times come from the count and not from when the
/// network delivered them.
static uint64_t frame_time(int32_t index)
{
	static int64_t count = -1;
	count = count < 0 ? index : count + (int16_t)(uint16_t)(index - count);
	return (uint64_t)(count * FRAME_US);
}

static bool on_video(uint8_t *data, size_t size, int32_t lost, bool recovered, void *user)
{
	static uint8_t packet[PACKET_HEADER_SIZE + (4 << 20)];
	bool has_sets = false, has_slice = false, key = false;
	classify(data, size, &has_sets, &has_slice, &key);
	if(size > sizeof(packet) - PACKET_HEADER_SIZE)
		return false;
	bool config = has_sets && !has_slice;
	int32_t index = session.stream_connection.video_receiver->frame_index_cur;
	if(config && size <= sizeof(video_config))
	{
		SDL_LockMutex(config_lock);
		memcpy(video_config, data, size);
		video_config_size = size;
		SDL_UnlockMutex(config_lock);
	}
	if(!config)
		atomic_store(&last_frame, index);
	uint64_t time = config ? 0 : frame_time(index);
	capture_video(&capture, data, size, config, key, time / 1e6);
	uint64_t header = SDL_Swap64BE((config ? FLAG_CONFIG : time) | (key ? FLAG_KEY_FRAME : 0));
	uint32_t length = SDL_Swap32BE((uint32_t)size);
	memcpy(packet, &header, sizeof(header));
	memcpy(packet + sizeof(header), &length, sizeof(length));
	memcpy(packet + PACKET_HEADER_SIZE, data, size);
	return write_all(packet, PACKET_HEADER_SIZE + size);
}

// Input

static SDL_Mutex *input_lock;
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
	double reach = across && along ? SDL_sqrt(0.5) : 1;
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

static bool is_xbox(SDL_Gamepad *pad)
{
	SDL_GamepadType type = SDL_GetGamepadType(pad);
	return type == SDL_GAMEPAD_TYPE_XBOX360 || type == SDL_GAMEPAD_TYPE_XBOXONE;
}

static int16_t axis(SDL_Gamepad *pad, SDL_GamepadAxis which)
{
	return SDL_max(SDL_GetGamepadAxis(pad, which), -INT16_MAX);
}

static uint8_t trigger(SDL_Gamepad *pad, SDL_GamepadAxis which)
{
	return (uint8_t)(SDL_GetGamepadAxis(pad, which) * UINT8_MAX / INT16_MAX);
}

static void read_gamepad(SDL_Gamepad *pad)
{
	static const struct
	{
		SDL_GamepadButton button;
		uint32_t flag;
	} map[] = {
		{ SDL_GAMEPAD_BUTTON_SOUTH, CHIAKI_CONTROLLER_BUTTON_CROSS },
		{ SDL_GAMEPAD_BUTTON_EAST, CHIAKI_CONTROLLER_BUTTON_MOON },
		{ SDL_GAMEPAD_BUTTON_WEST, CHIAKI_CONTROLLER_BUTTON_BOX },
		{ SDL_GAMEPAD_BUTTON_NORTH, CHIAKI_CONTROLLER_BUTTON_PYRAMID },
		{ SDL_GAMEPAD_BUTTON_DPAD_LEFT, CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT },
		{ SDL_GAMEPAD_BUTTON_DPAD_RIGHT, CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT },
		{ SDL_GAMEPAD_BUTTON_DPAD_UP, CHIAKI_CONTROLLER_BUTTON_DPAD_UP },
		{ SDL_GAMEPAD_BUTTON_DPAD_DOWN, CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN },
		{ SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, CHIAKI_CONTROLLER_BUTTON_L1 },
		{ SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, CHIAKI_CONTROLLER_BUTTON_R1 },
		{ SDL_GAMEPAD_BUTTON_LEFT_STICK, CHIAKI_CONTROLLER_BUTTON_L3 },
		{ SDL_GAMEPAD_BUTTON_RIGHT_STICK, CHIAKI_CONTROLLER_BUTTON_R3 },
		{ SDL_GAMEPAD_BUTTON_START, CHIAKI_CONTROLLER_BUTTON_OPTIONS },
		{ SDL_GAMEPAD_BUTTON_BACK, CHIAKI_CONTROLLER_BUTTON_SHARE },
		{ SDL_GAMEPAD_BUTTON_GUIDE, CHIAKI_CONTROLLER_BUTTON_PS },
		{ SDL_GAMEPAD_BUTTON_TOUCHPAD, CHIAKI_CONTROLLER_BUTTON_TOUCHPAD },
	};
	ChiakiControllerState state;
	chiaki_controller_state_set_idle(&state);
	SDL_LockMutex(input_lock);
	for(size_t i = 0; i < SDL_arraysize(map); i++)
	{
		if(SDL_GetGamepadButton(pad, map[i].button))
			state.buttons |= map[i].flag;
	}
	if(is_xbox(pad))
	{
		// Games put the map on the touchpad, which is where Xbox players expect View to be.
		state.buttons &= ~(CHIAKI_CONTROLLER_BUTTON_SHARE | CHIAKI_CONTROLLER_BUTTON_TOUCHPAD);
		if(SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK))
			state.buttons |= swap_view ? CHIAKI_CONTROLLER_BUTTON_SHARE : CHIAKI_CONTROLLER_BUTTON_TOUCHPAD;
		if(SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_MISC1))
			state.buttons |= swap_view ? CHIAKI_CONTROLLER_BUTTON_TOUCHPAD : CHIAKI_CONTROLLER_BUTTON_SHARE;
	}
	state.l2_state = trigger(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
	state.r2_state = trigger(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
	state.left_x = axis(pad, SDL_GAMEPAD_AXIS_LEFTX);
	state.left_y = axis(pad, SDL_GAMEPAD_AXIS_LEFTY);
	state.right_x = axis(pad, SDL_GAMEPAD_AXIS_RIGHTX);
	state.right_y = axis(pad, SDL_GAMEPAD_AXIS_RIGHTY);
	memcpy(state.touches, pad_state.touches, sizeof(state.touches));
	state.touch_id_next = pad_state.touch_id_next;
	static int fingers[2] = { -1, -1 };
	for(int i = 0; i < 2; i++)
	{
		bool down = false;
		float x = 0, y = 0;
		SDL_GetGamepadTouchpadFinger(pad, 0, i, &down, &x, &y, NULL);
		touch(&state, &fingers[i], down, (uint16_t)(SDL_clamp(x, 0, 1) * TOUCHPAD_WIDTH), (uint16_t)(SDL_clamp(y, 0, 1) * TOUCHPAD_HEIGHT));
	}
	pad_state = state;
	send_input();
	uint32_t now = pressed(&state);
	bool changed = reports_presses && now != last_pressed;
	last_pressed = now;
	SDL_UnlockMutex(input_lock);
	if(changed)
	{
		json_object *event = new_event("pressed");
		json_object_object_add(event, "controls", json_object_new_int64(now));
		emit(event);
	}
}

#define BATTERY_CHECK_MS 15000

static SDL_Gamepad *current_pad(void)
{
	int count = 0;
	SDL_JoystickID *ids = SDL_GetGamepads(&count);
	SDL_Gamepad *pad = NULL;
	for(int i = 0; i < count; i++)
	{
		SDL_Gamepad *candidate = SDL_GetGamepadFromID(ids[i]);
		if(candidate)
			pad = candidate;
	}
	SDL_free(ids);
	return pad;
}

static void report_controller(void)
{
	SDL_Gamepad *pad = current_pad();
	json_object *event = new_event("controller");
	const char *name = pad ? SDL_GetGamepadName(pad) : "";
	json_object_object_add(event, "name", text_value(name ? name : "Controller"));
	if(pad)
	{
		json_object_object_add(event, "kind", text_value(is_xbox(pad) ? "xbox" : SDL_GetGamepadType(pad) == SDL_GAMEPAD_TYPE_PS5 ? "dualsense" : "other"));
		int percent = -1;
		SDL_PowerState power = SDL_GetGamepadPowerInfo(pad, &percent);
		if(percent >= 0 && power != SDL_POWERSTATE_UNKNOWN && power != SDL_POWERSTATE_ERROR)
		{
			json_object_object_add(event, "battery", json_object_new_int(percent));
			json_object_object_add(event, "charging", json_object_new_boolean(power == SDL_POWERSTATE_CHARGING));
		}
	}
	static json_object *last;
	if(last && json_object_equal(event, last))
	{
		json_object_put(event);
		return;
	}
	json_object_put(last);
	last = json_object_get(event);
	emit(event);
}

// Streaming

#define WAKE_TIMEOUT_S 45
#define CONNECT_ATTEMPTS 8
#define LOGIN_ATTEMPTS 5
#define CONNECT_RETRY_MS 2000
#define STUCK_FRAMES 8
#define REFRESH_INTERVAL_MS 500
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

static void emit_keyboard(bool open, const char *text)
{
	json_object *event = new_event("keyboard");
	json_object_object_add(event, "open", json_object_new_boolean(open));
	json_object_object_add(event, "text", text_value(text));
	emit(event);
}

static void on_event(ChiakiEvent *event, void *user)
{
	switch(event->type)
	{
		case CHIAKI_EVENT_CONNECTED:
			atomic_store(&got_through, true);
		{
			int size = RECEIVE_BUFFER_SIZE;
			setsockopt(session.stream_connection.takion.sock, SOL_SOCKET, SO_RCVBUF, (const void *)&size, sizeof(size));
			emit(new_event("connected"));
			break;
		}
		case CHIAKI_EVENT_LOGIN_REFUSED:
			atomic_store(&login_refused, true);
			emit(new_event("login_refused"));
			break;
		case CHIAKI_EVENT_LOGIN_PIN_REQUEST:
		{
			atomic_store(&got_through, true);
			json_object *asked = new_event("login_pin");
			json_object_object_add(asked, "incorrect", json_object_new_boolean(event->login_pin_request.pin_incorrect));
			emit(asked);
			break;
		}
		case CHIAKI_EVENT_KEYBOARD_OPEN:
			emit_keyboard(true, event->keyboard.text_str);
			break;
		case CHIAKI_EVENT_KEYBOARD_REMOTE_CLOSE:
			emit_keyboard(false, "");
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
	uint64_t now = SDL_GetTicks();
	int32_t shown = atomic_load(&last_frame);
	if(!session_live || shown < 0 || now - asked < REFRESH_INTERVAL_MS)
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
static int SDLCALL watch_picture(void *user)
{
	while(!atomic_load(&stopping))
	{
		SDL_Delay(50);
		SDL_LockMutex(input_lock);
		refresh_picture(!atomic_load(&capture.needs_key));
		SDL_UnlockMutex(input_lock);
	}
	return 0;
}

// Microphone

#define MIC_RATE 48000
#define MIC_FRAME 480
#define MIC_LEVEL_FRAMES 10

// Only the microphone's thread touches these while it is on.
static ChiakiOpusEncoder mic_encoder;
static int16_t mic_frame[MIC_FRAME * 2];
static size_t mic_filled;
static int mic_peak;
static int mic_level_frames;

// Only the main thread touches these.
static SDL_AudioStream *mic_stream;
static SDL_AudioDeviceID mic_device;
static bool mic_wanted;
/// Whether the people watching the stream hear the microphone.
static bool mic_live;
static bool mic_connected;
static bool mic_from_computer;
/// Whether the PS5 is listening.
static atomic_bool mic_told;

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
static void SDLCALL on_mic(void *user, SDL_AudioStream *stream, int added, int total)
{
	int16_t samples[MIC_FRAME];
	int size;
	while((size = SDL_GetAudioStreamData(stream, samples, sizeof(samples))) > 0)
	{
		live_voice(&live, samples, (size_t)size / sizeof(int16_t));
		for(size_t i = 0; i < (size_t)size / sizeof(int16_t); i++)
		{
			mic_peak = SDL_max(mic_peak, abs(samples[i]));
			mic_frame[mic_filled * 2] = mic_frame[mic_filled * 2 + 1] = samples[i];
			if(++mic_filled < MIC_FRAME)
				continue;
			mic_filled = 0;
			if(atomic_load(&mic_told))
				send_mic_frame();
			if(++mic_level_frames == MIC_LEVEL_FRAMES)
			{
				json_object *event = new_event("mic_level");
				json_object_object_add(event, "level", json_object_new_double(mic_peak / 32768.0));
				emit(event);
				mic_level_frames = mic_peak = 0;
			}
		}
	}
}

/// The controller's own microphone, which only shows up over USB, or else the computer's.
static SDL_AudioDeviceID find_mic(const char **name)
{
	int count = 0;
	SDL_AudioDeviceID *devices = SDL_GetAudioRecordingDevices(&count), found = 0;
	SDL_AudioDeviceID other = 0;
	for(int i = 0; i < count; i++)
	{
		const char *device = SDL_GetAudioDeviceName(devices[i]);
		if(device && (strstr(device, "DualSense") || strstr(device, "Wireless Controller")))
			found = devices[i];
		else if(!other)
			other = devices[i];
	}
	SDL_free(devices);
	if(!count)
		return 0;
	if(found && (!mic_from_computer || !other))
	{
		*name = SDL_GetAudioDeviceName(found);
		return found;
	}
	*name = SDL_GetAudioDeviceName(SDL_AUDIO_DEVICE_DEFAULT_RECORDING);
	return SDL_AUDIO_DEVICE_DEFAULT_RECORDING;
}

static void stop_mic(void)
{
	SDL_DestroyAudioStream(mic_stream);
	mic_stream = NULL;
	mic_device = 0;
}

/// Tells the PS5 whether to listen. Returns whether there is a game to talk to.
static bool tell_console_mic(bool on)
{
	if(!on)
		atomic_store(&mic_told, false);
	SDL_LockMutex(input_lock);
	bool heard = session_live && atomic_load(&last_frame) >= 0;
	if(heard)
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
	SDL_UnlockMutex(input_lock);
	if(on)
		atomic_store(&mic_told, heard);
	return heard;
}

static void report_mic(bool on, const char *name, const char *error)
{
	json_object *event = new_event("mic");
	json_object_object_add(event, "on", json_object_new_boolean(on));
	if(name)
		json_object_object_add(event, "name", text_value(name));
	if(error)
		json_object_object_add(event, "error", text_value(error));
	emit(event);
}

static void report_live_mic(const char *error)
{
	json_object *event = new_event("live_mic");
	json_object_object_add(event, "on", json_object_new_boolean(mic_live));
	if(error)
		json_object_object_add(event, "error", text_value(error));
	emit(event);
}

static void show_mute_light(void)
{
	feel_set_mute_light(&feel, !mic_wanted && !mic_live);
}

static void mic_failed(const char *reason)
{
	bool console = mic_wanted, streaming = mic_live;
	mic_wanted = mic_live = false;
	show_mute_light();
	stop_mic();
	if(atomic_load(&mic_told))
		tell_console_mic(false);
	if(console)
		report_mic(false, NULL, reason);
	if(streaming)
		report_live_mic(reason);
}

static void start_mic(void)
{
	const char *name = NULL;
	SDL_AudioDeviceID device = find_mic(&name);
	if(!device)
	{
		mic_failed("This computer has no microphone");
		return;
	}
	if(mic_wanted && !atomic_load(&mic_told) && !tell_console_mic(true))
	{
		mic_failed("The game has not started yet");
		return;
	}
	if(!mic_stream || device != mic_device)
	{
		stop_mic();
		mic_filled = 0;
		mic_level_frames = mic_peak = 0;
		SDL_AudioSpec format = { SDL_AUDIO_S16, 1, MIC_RATE };
		mic_stream = SDL_OpenAudioDeviceStream(device, &format, on_mic, NULL);
		if(!mic_stream || !SDL_ResumeAudioStreamDevice(mic_stream))
		{
			mic_failed("Could not start the microphone");
			return;
		}
		mic_device = device;
	}
	if(mic_wanted)
		report_mic(true, name ? name : "Microphone", NULL);
	if(mic_live)
		report_live_mic(NULL);
}

static void set_mic(bool on)
{
	mic_wanted = on;
	show_mute_light();
	if(on)
	{
		start_mic();
		return;
	}
	if(atomic_load(&mic_told))
		tell_console_mic(false);
	if(!mic_live)
		stop_mic();
	report_mic(false, NULL, NULL);
}

/// Lets the people watching hear the microphone, whether or not the PS5 does.
static void set_live_mic(bool on)
{
	mic_live = on;
	live_set_voice(&live, on);
	show_mute_light();
	if(on)
	{
		start_mic();
		return;
	}
	if(!mic_wanted)
		stop_mic();
	report_live_mic(NULL);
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

static void SDLCALL set_mic_later(void *user)
{
	set_mic(user != NULL);
}

static void SDLCALL set_live_mic_later(void *user)
{
	// A stream that just ended has nobody left to hear it.
	if(user ? atomic_load(&live.running) : mic_live)
		set_live_mic(user != NULL);
}

static void SDLCALL set_mic_input_later(void *user)
{
	bool from_computer = user != NULL;
	if(from_computer == mic_from_computer)
		return;
	mic_from_computer = from_computer;
	if(mic_stream)
		start_mic();
}

// Recording and going live

static void on_picture(const AVFrame *frame, double time)
{
	recorder_picture(&recorder, frame, time);
	live_picture(&live, frame, time);
	clips_picture(&clips, frame, time);
}

static void on_sound(const int16_t *samples, size_t frames, double time)
{
	recorder_sound(&recorder, samples, frames, time);
	live_sound(&live, samples, frames, time);
	clips_sound(&clips, samples, frames, time);
}

/// Decodes the picture only while something uses it. Called on the capture's thread.
static void update_capture(void *user)
{
	bool streaming = atomic_load(&live.running);
	if(!streaming)
		live_stop_encoders(&live);
	clips_set(&clips, atomic_load(&clips_wanted) && atomic_load(&playing));
	if(!streaming && !recorder_on(&recorder) && !clips.on)
	{
		capture_end(&capture);
		return;
	}
	SDL_LockMutex(config_lock);
	capture_begin(&capture, video_config, video_config_size, h265);
	SDL_UnlockMutex(config_lock);
}

static void report_file(json_object *event, const char *path, const char *error)
{
	json_object_object_add(event, "path", text_value(path));
	if(error)
		json_object_object_add(event, "error", text_value(error));
	emit(event);
}

static void report_recording(bool on, const char *path, const char *error)
{
	json_object *event = new_event("recording");
	json_object_object_add(event, "on", json_object_new_boolean(on));
	report_file(event, path, error);
}

static void on_recorded(const char *path, const char *error)
{
	report_recording(false, path, error);
	capture_call(&capture, update_capture, NULL);
}

static void on_clip(const char *path, const char *error)
{
	report_file(new_event("clip"), path, error);
}

/// Records to a path that follows the quality's name, or stops when there is none.
static void record(void *user)
{
	char *quality = user, *path = strchr(quality, ' ');
	if(path)
		*path++ = '\0';
	if(!path || !*path)
		recorder_stop(&recorder, NULL);
	else if(atomic_load(&playing) && !recorder_on(&recorder))
	{
		bool small = !strcmp(quality, "small");
		EncoderWish wish = { .width = small ? 1280 : 1920, .height = small ? 720 : 1080, .key_frame_s = RECORDER_KEY_FRAME_S };
		wish.bitrate = small ? 6000000 : !strcmp(quality, "medium") ? 12000000 : 24000000;
		const char *error = recorder_start(&recorder, path, wish);
		report_recording(!error, NULL, error);
	}
	update_capture(NULL);
	SDL_free(quality);
}

static void save_clip(void *user)
{
	clips_save(&clips, user);
	SDL_free(user);
}

static void on_live(const char *state, const char *reason)
{
	if(!strcmp(state, "off"))
	{
		capture_call(&capture, update_capture, NULL);
		SDL_RunOnMainThread(set_live_mic_later, NULL, false);
	}
	json_object *event = new_event("live");
	json_object_object_add(event, "state", text_value(state));
	json_object_object_add(event, "reason", text_value(reason));
	emit(event);
}

/// Starts a stream, or ends the one that is on when there is no address.
static void go_live(const char *text)
{
	json_object *request = json_tokener_parse(text), *mic = NULL;
	const char *url = text_of(request, "url"), *key = text_of(request, "key");
	bool small = !strcmp(text_of(request, "quality"), "720p");
	LiveRequest wanted = {
		.url = (char *)url,
		.key = (char *)key,
		.width = small ? 1280 : 1920,
		.height = small ? 720 : 1080,
		.bitrate = small ? 4500000 : 6000000,
	};
	if(!*url)
		live_stop(&live);
	else if(*key && atomic_load(&playing) && live_start(&live, wanted))
	{
		capture_call(&capture, update_capture, NULL);
		json_object_object_get_ex(request, "mic", &mic);
		SDL_RunOnMainThread(set_live_mic_later, json_object_get_boolean(mic) ? &mic_live : NULL, false);
	}
	json_object_put(request);
}

static void finish_recording(void *user)
{
	recorder_stop(&recorder, NULL);
	SDL_SignalSemaphore(user);
}

/// Ends the stream and closes the recording before the helper quits.
static void finish_capture(void)
{
	SDL_Semaphore *finished = SDL_CreateSemaphore(0);
	live_stop(&live);
	capture_call(&capture, finish_recording, finished);
	SDL_WaitSemaphoreTimeout(finished, FINISH_MS);
	clips_wait(&clips);
	for(int i = 0; i < 20 && atomic_load(&live.running); i++)
		SDL_Delay(50);
}

// Session

static void stop_session(void)
{
	atomic_store(&stopping, true);
	SDL_LockMutex(input_lock);
	if(session_live)
		chiaki_session_stop(&session);
	else if(away_session)
		chiaki_holepunch_main_thread_cancel(away_session, false);
	SDL_UnlockMutex(input_lock);
}

/// Whether the line is this command. `rest` is what follows it.
static bool is_command(const char *line, const char *name, const char **rest)
{
	size_t length = strlen(name);
	if(strncmp(line, name, length) || (line[length] && line[length] != ' '))
		return false;
	*rest = line + length + (line[length] == ' ');
	return true;
}

static void run_command(const char *line)
{
	const char *rest = "";
	if(is_command(line, "mute", &rest))
		atomic_store(&muted, atoi(rest) != 0);
	else if(is_command(line, "mic", &rest))
		SDL_RunOnMainThread(set_mic_later, atoi(rest) ? &mic_wanted : NULL, false);
	else if(is_command(line, "mic_input", &rest))
		SDL_RunOnMainThread(set_mic_input_later, strncmp(rest, "mac", 3) ? NULL : &mic_wanted, false);
	else if(is_command(line, "record", &rest))
		capture_call(&capture, record, SDL_strdup(rest));
	else if(is_command(line, "keep_clips", &rest))
	{
		atomic_store(&clips_wanted, atoi(rest) != 0);
		capture_call(&capture, update_capture, NULL);
	}
	else if(is_command(line, "clip", &rest) && *rest)
		capture_call(&capture, save_clip, SDL_strdup(rest));
	else if(is_command(line, "live", &rest))
		go_live(rest);
	else if(is_command(line, "live_mic", &rest))
		SDL_RunOnMainThread(set_live_mic_later, atoi(rest) ? &mic_live : NULL, false);
	else if(is_command(line, "live_hide", &rest))
		atomic_store(&live.hidden, atoi(rest) != 0);
	else if(is_command(line, "keys", &rest))
	{
		hold_keys((uint32_t)strtoul(rest, NULL, 10));
		send_input();
	}
	else if(is_command(line, "sticks", &rest))
	{
		int x, y, turn_x, turn_y;
		if(sscanf(rest, "%d %d %d %d", &x, &y, &turn_x, &turn_y) != 4)
			return;
		trackpad_state.left_x = (int16_t)x;
		trackpad_state.left_y = (int16_t)y;
		trackpad_state.right_x = (int16_t)turn_x;
		trackpad_state.right_y = (int16_t)turn_y;
		send_input();
	}
	else if(is_command(line, "touch", &rest))
	{
		static int fingers[2] = { -1, -1 };
		int finger = 0, x = 0, y = 0;
		int given = sscanf(rest, "%d %d %d", &finger, &x, &y);
		touch(&trackpad_state, &fingers[finger & 1], given == 3, (uint16_t)x, (uint16_t)y);
		send_input();
	}
	else if(is_command(line, "text", &rest) && session_live)
	{
		json_object *text = json_tokener_parse(rest);
		if(json_object_is_type(text, json_type_string))
			chiaki_session_keyboard_set_text(&session, json_object_get_string(text));
		json_object_put(text);
	}
	else if(is_command(line, "text_done", &rest) && session_live)
	{
		if(atoi(rest))
			chiaki_session_keyboard_accept(&session);
		else
			chiaki_session_keyboard_reject(&session);
	}
	else if(is_command(line, "focus", &rest) || is_command(line, "pause", &rest))
	{
		*(line[0] == 'f' ? &focused : &paused) = atoi(rest) != 0;
		feel_set_active(&feel, focused && !paused);
		send_input();
	}
	else if(is_command(line, "pin", &rest) && session_live)
		chiaki_session_set_login_pin(&session, (const uint8_t *)rest, strlen(rest));
	else if(is_command(line, "feel", &rest))
	{
		char *end = NULL;
		double strength = SDL_strtod(rest, &end);
		feel_set(&feel, strength, atoi(end) != 0);
	}
	else if(is_command(line, "swap_view", &rest))
		swap_view = atoi(rest) != 0;
	else if(is_command(line, "refresh", &rest))
		refresh_picture(false);
	else if(is_command(line, "sleep", &rest) && session_live)
		chiaki_session_goto_bed(&session);
}

static int SDLCALL read_commands(void *user)
{
	char *line;
	while((line = read_line()) && strcmp(line, "stop"))
	{
		SDL_LockMutex(input_lock);
		run_command(line);
		SDL_UnlockMutex(input_lock);
		free(line);
	}
	free(line);
	stop_session();
	return 0;
}

static bool is_ready(const char *host, bool *answered)
{
	json_object *found = discover(host, NULL, 1);
	json_object *console = json_object_array_length(found) ? json_object_array_get_idx(found, 0) : NULL;
	*answered = console != NULL;
	bool ready = !strcmp(text_of(console, "state"), "ready");
	json_object_put(found);
	return ready;
}

static bool wake(const char *host, const char *regist_key)
{
	bool answered;
	if(is_ready(host, &answered) || (!answered && is_ready(host, &answered)))
		return true;
	emit(new_event("waking"));
	char key[CHIAKI_SESSION_AUTH_SIZE + 1] = { 0 };
	memcpy(key, regist_key, CHIAKI_SESSION_AUTH_SIZE);
	uint64_t credential = strtoull(key, NULL, 16);
	for(int second = 0; second < WAKE_TIMEOUT_S && !atomic_load(&stopping); second++)
	{
		if(second % 5 == 0)
			chiaki_discovery_wakeup(&chiaki_logger, NULL, host, credential, true);
		if(is_ready(host, &answered))
			return true;
		SDL_Delay(650);
	}
	return false;
}

static bool find_console(json_object *away, uint8_t uid[32])
{
	ChiakiHolepunchDeviceInfo *devices = NULL;
	size_t count = 0;
	ChiakiErrorCode err = CHIAKI_ERR_UNKNOWN;
	for(int attempt = 0; attempt < 3 && err != CHIAKI_ERR_SUCCESS && !atomic_load(&stopping); attempt++)
		err = chiaki_holepunch_list_devices(text_of(away, "token"), CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5, &devices, &count, &chiaki_logger);
	if(err != CHIAKI_ERR_SUCCESS)
		return false;
	int usable = 0, found = -1, only = -1;
	for(size_t i = 0; i < count; i++)
	{
		if(!devices[i].remoteplay_enabled)
			continue;
		usable++;
		only = (int)i;
		if(!strcmp(devices[i].device_name, text_of(away, "name")))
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

/// Wakes the console through the player's account and finds a direct way to it. Returns why it could not, or NULL.
static const char *reach_console(const uint8_t uid[32])
{
	if(chiaki_holepunch_upnp_discover(away_session) != CHIAKI_ERR_SUCCESS || chiaki_holepunch_session_create(away_session) != CHIAKI_ERR_SUCCESS || holepunch_session_create_offer(away_session) != CHIAKI_ERR_SUCCESS)
		return "Could not reach PlayStation. Check your internet";
	if(chiaki_holepunch_session_start(away_session, uid, CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5) != CHIAKI_ERR_SUCCESS)
		return "Your PS5 did not answer. Leave it on or in rest mode, connected to the internet";
	if(chiaki_holepunch_session_punch_hole(away_session, CHIAKI_HOLEPUNCH_PORT_TYPE_CTRL) != CHIAKI_ERR_SUCCESS)
		return "This network blocks the way to your PS5. Try another one, like your phone's hotspot";
	return NULL;
}

static void set_away_session(ChiakiHolepunchSession value)
{
	SDL_LockMutex(input_lock);
	away_session = value;
	SDL_UnlockMutex(input_lock);
}

static const char *quit_message(ChiakiQuitReason reason)
{
	if(atomic_load(&login_refused) && !atomic_load(&got_through))
		return "The PS5 did not sign you in. Choose your profile on the TV, or restart the PS5";
	switch(reason)
	{
		case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_IN_USE:
			return "Someone else is using Remote Play on this PS5";
		case CHIAKI_QUIT_REASON_SESSION_REQUEST_CONNECTION_REFUSED:
			return "The PS5 refused the connection. Check Remote Play is on";
		case CHIAKI_QUIT_REASON_STREAM_CONNECTION_REMOTE_SHUTDOWN:
			return "The PS5 was turned off";
		case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_CRASH:
			return "Remote Play stopped working on your PS5. Try again, or restart the PS5";
		case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_VERSION_MISMATCH:
			return "This PS5's system software does not work with Another yet";
		case CHIAKI_QUIT_REASON_STREAM_CONNECTION_REMOTE_DISCONNECTED:
			return "The PS5 ended the connection";
		case CHIAKI_QUIT_REASON_PSN_REGIST_FAILED:
			return "Could not link this PS5 through PlayStation. Try again";
		default:
			return atomic_load(&got_through) ? "The connection to your PS5 was lost" : "Could not connect to your PS5. Try again";
	}
}

static void emit_quit(const char *reason)
{
	json_object *event = new_event("quit");
	json_object_object_add(event, "reason", text_value(atomic_load(&stopping) ? "" : reason));
	emit(event);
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

static void run_stream(json_object *request)
{
	ChiakiConnectInfo info = { .ps5 = true };
	info.host = text_of(request, "host");
	if(!*info.host || !copy_base64(text_of(request, "regist_key"), info.regist_key, sizeof(info.regist_key)) || !copy_base64(text_of(request, "morning"), info.morning, sizeof(info.morning)))
	{
		emit_quit("Pair this PS5 again");
		return;
	}
	h265 = strcmp(text_of(request, "codec"), "h264") != 0;
	chiaki_connect_video_profile_preset(&info.video_profile, CHIAKI_VIDEO_RESOLUTION_PRESET_1080p, CHIAKI_VIDEO_FPS_PRESET_60);
	info.video_profile.codec = h265 ? CHIAKI_CODEC_H265 : CHIAKI_CODEC_H264;
	if(number_of(request, "bitrate"))
		info.video_profile.bitrate = number_of(request, "bitrate");
	info.video_profile_auto_downgrade = true;
	info.enable_dualsense = true;
	info.enable_keyboard = true;
	info.packet_loss_max = 0.05;

	json_object *away = NULL;
	json_object_object_get_ex(request, "away", &away);
	bool answered = false;
	if(!json_object_is_type(away, json_type_object))
		away = NULL;
	else if(!getenv("ANOTHER_PS5_AWAY"))
	{
		for(int i = 0; i < 2 && !answered; i++)
			is_ready(info.host, &answered);
		if(answered)
			away = NULL;
	}
	uint8_t uid[32];
	if(away)
	{
		emit(new_event("away"));
		const char *problem = *text_of(away, "error") ? text_of(away, "error") : NULL;
		if(!problem && !copy_base64(text_of(away, "account_id"), info.psn_account_id, sizeof(info.psn_account_id)))
			problem = "Sign in to PlayStation again";
		if(!problem && !find_console(away, uid))
			problem = "PlayStation could not find your PS5. Check Remote Play is on";
		if(problem)
		{
			emit_quit(problem);
			return;
		}
		if(number_of(away, "bitrate"))
			info.video_profile.bitrate = number_of(away, "bitrate");
	}
	else if(!wake(info.host, info.regist_key))
	{
		emit_quit("The PS5 did not wake up");
		return;
	}

	for(int attempt = 0; attempt < CONNECT_ATTEMPTS && !atomic_load(&stopping); attempt++)
	{
		if(attempt > 0)
			SDL_Delay(CONNECT_RETRY_MS);
		quit_reason = CHIAKI_QUIT_REASON_NONE;
		atomic_store(&got_through, false);
		atomic_store(&login_refused, false);
		atomic_store(&last_frame, -1);
		if(away && !(info.holepunch_session = chiaki_holepunch_session_init(text_of(away, "token"), &chiaki_logger)))
			break;
		if(chiaki_session_init(&session, &info, &chiaki_logger) != CHIAKI_ERR_SUCCESS)
			break;
		ChiakiOpusDecoder opus;
		chiaki_opus_decoder_init(&opus, &chiaki_logger);
		chiaki_opus_decoder_set_cb(&opus, on_audio_settings, on_audio, NULL);
		ChiakiAudioSink sink, haptics = { .frame_cb = on_haptics };
		chiaki_opus_decoder_get_sink(&opus, &sink);
		chiaki_session_set_audio_sink(&session, &sink);
		chiaki_session_set_haptics_sink(&session, &haptics);
		chiaki_session_set_video_sample_cb(&session, on_video, NULL);
		chiaki_session_set_event_cb(&session, on_event, NULL);

		const char *problem = NULL;
		if(away)
		{
			set_away_session(info.holepunch_session);
			problem = reach_console(uid);
			set_away_session(NULL);
		}
		bool started = !problem && chiaki_session_start(&session) == CHIAKI_ERR_SUCCESS;
		if(started)
		{
			SDL_LockMutex(input_lock);
			session_live = true;
			if(atomic_load(&stopping))
				chiaki_session_stop(&session);
			SDL_UnlockMutex(input_lock);
			atomic_store(&playing, true);
			capture_call(&capture, update_capture, NULL);
			chiaki_session_join(&session);
			atomic_store(&playing, false);
			capture_call(&capture, update_capture, NULL);
			SDL_LockMutex(input_lock);
			session_live = false;
			SDL_UnlockMutex(input_lock);
		}
		chiaki_session_fini(&session);
		chiaki_opus_decoder_fini(&opus);
		if(problem)
		{
			emit_quit(problem);
			return;
		}
		if(!started || !worth_another_try(quit_reason, away != NULL))
			break;
		if(atomic_load(&login_refused) && attempt + 1 >= LOGIN_ATTEMPTS)
			break;
	}
	emit_quit(quit_message(quit_reason));
}

static int SDLCALL stream_thread(void *user)
{
	SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH);
	run_stream(user);
	SDL_PushEvent(&(SDL_Event){ .type = SDL_EVENT_QUIT });
	return 0;
}

// Main loop

static void lose_controller(SDL_JoystickID id)
{
	SDL_Gamepad *pad = SDL_GetGamepadFromID(id);
	if(!pad)
		return;
	SDL_LockMutex(input_lock);
	chiaki_controller_state_set_idle(&pad_state);
	send_input();
	SDL_UnlockMutex(input_lock);
	if(feel.lock)
		feel_use(&feel, NULL);
	SDL_CloseGamepad(pad);
}

/// Follows controllers until the helper should quit.
static void run_loop(void)
{
	uint64_t checked = SDL_GetTicks();
	report_controller();
	SDL_Event event;
	while(true)
	{
		bool any = SDL_WaitEventTimeout(&event, 1000);
		SDL_JoystickID changed = 0;
		for(; any; any = SDL_PollEvent(&event))
		{
			switch(event.type)
			{
				case SDL_EVENT_QUIT:
					return;
				case SDL_EVENT_GAMEPAD_ADDED:
					SDL_OpenGamepad(event.gdevice.which);
					if(feel.lock)
						feel_use(&feel, current_pad());
					report_controller();
					break;
				case SDL_EVENT_GAMEPAD_REMOVED:
					lose_controller(event.gdevice.which);
					if(feel.lock)
						feel_use(&feel, current_pad());
					report_controller();
					break;
				case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
					if(event.gbutton.button == SDL_GAMEPAD_BUTTON_MISC1 && feel.lock && SDL_GetGamepadType(SDL_GetGamepadFromID(event.gbutton.which)) == SDL_GAMEPAD_TYPE_PS5)
						press_mute();
					break;
				case SDL_EVENT_GAMEPAD_UPDATE_COMPLETE:
					changed = event.gdevice.which;
					break;
				case SDL_EVENT_AUDIO_DEVICE_ADDED:
				case SDL_EVENT_AUDIO_DEVICE_REMOVED:
					if(event.adevice.recording && mic_stream)
						start_mic();
					break;
				default:
					break;
			}
		}
		SDL_Gamepad *pad = changed ? SDL_GetGamepadFromID(changed) : NULL;
		if(pad)
			read_gamepad(pad);
		if(SDL_GetTicks() - checked >= BATTERY_CHECK_MS)
		{
			checked = SDL_GetTicks();
			report_controller();
		}
	}
}

static bool start_input(SDL_InitFlags flags)
{
	SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
	SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
	SDL_SetHint(SDL_HINT_JOYSTICK_THREAD, "1");
	SDL_SetHint(SDL_HINT_JOYSTICK_ENHANCED_REPORTS, "1");
	SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_NAME, "PS5");
	SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "240");
	SDL_SetAppMetadata("Another", NULL, NULL);
	input_lock = SDL_CreateMutex();
	chiaki_controller_state_set_idle(&pad_state);
	chiaki_controller_state_set_idle(&key_state);
	chiaki_controller_state_set_idle(&trackpad_state);
	if(SDL_Init(flags))
		return true;
	fprintf(stderr, "Could not start sound and controllers: %s\n", SDL_GetError());
	return false;
}

static int cmd_stream(void)
{
	json_object *request = read_request();
	audio_lock = SDL_CreateMutex();
	config_lock = SDL_CreateMutex();
	capture.picture = on_picture;
	capture.sound = on_sound;
	recorder.ended = on_recorded;
	clips.ended = on_clip;
	live.report = on_live;
	live_init(&live);
	av_log_set_level(getenv("ANOTHER_PS5_VERBOSE") ? AV_LOG_INFO : AV_LOG_QUIET);
	capture_init(&capture);
	// A computer without sound can still play.
	if(!start_input(SDL_INIT_GAMEPAD | SDL_INIT_AUDIO) && !SDL_Init(SDL_INIT_GAMEPAD))
		return fail("Could not start the controllers");
	feel_init(&feel);
	SDL_DetachThread(SDL_CreateThread(read_commands, "commands", NULL));
	SDL_DetachThread(SDL_CreateThread(watch_picture, "picture", NULL));
	SDL_PropertiesID options = SDL_CreateProperties();
	SDL_SetPointerProperty(options, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER, (void *)stream_thread);
	SDL_SetPointerProperty(options, SDL_PROP_THREAD_CREATE_USERDATA_POINTER, request);
	SDL_SetStringProperty(options, SDL_PROP_THREAD_CREATE_NAME_STRING, "stream");
	SDL_SetNumberProperty(options, SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER, STREAM_STACK_SIZE);
	if(!SDL_CreateThreadWithProperties(options))
		return fail("Could not start the stream");
	run_loop();
	finish_capture();
	feel_stop(&feel);
	fflush(NULL);
	_Exit(0);
}

static int SDLCALL wait_for_end(void *user)
{
	char *line;
	while((line = read_line()))
		free(line);
	SDL_PushEvent(&(SDL_Event){ .type = SDL_EVENT_QUIT });
	return 0;
}

/// Reports the controller and what is pressed on it until stdin closes.
static int cmd_controller(void)
{
	reports_presses = true;
	if(!start_input(SDL_INIT_GAMEPAD))
		return 1;
	SDL_DetachThread(SDL_CreateThread(wait_for_end, "end", NULL));
	run_loop();
	fflush(NULL);
	_Exit(0);
}

int main(int argc, char *argv[])
{
#ifdef _WIN32
	_setmode(0, _O_BINARY);
	_setmode(1, _O_BINARY);
	_setmode(2, _O_BINARY);
#else
	signal(SIGPIPE, SIG_IGN);
#endif
	trust_system_certificates();
	chiaki_log_init(&chiaki_logger, CHIAKI_LOG_WARNING | CHIAKI_LOG_ERROR | (getenv("ANOTHER_PS5_VERBOSE") ? CHIAKI_LOG_INFO : 0), log_line, NULL);
	if(chiaki_lib_init() != CHIAKI_ERR_SUCCESS)
		return fail("Could not start the PS5 engine");
	const char *command = argc > 1 ? argv[1] : "";
	if(!strcmp(command, "discover"))
		return cmd_discover();
	if(!strcmp(command, "login-url"))
		return cmd_login_url();
	if(!strcmp(command, "token"))
		return cmd_token();
	if(!strcmp(command, "account"))
		return cmd_account();
	if(!strcmp(command, "pair"))
		return cmd_pair();
	if(!strcmp(command, "stream"))
		return cmd_stream();
	if(!strcmp(command, "controller"))
		return cmd_controller();
	fprintf(stderr, "usage: another-ps5 discover | login-url | account | token | pair | stream | controller\n");
	return 2;
}
