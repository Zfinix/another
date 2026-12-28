// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// Lets the player feel the game: vibration on any controller, and trigger resistance on a DualSense.
// One thread sends everything, so a slow controller never holds up the stream.

#pragma once

#include <SDL3/SDL.h>

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define FEEL_STATE_SIZE 47
#define FEEL_TRIGGER_SIZE 11
#define FEEL_TRIGGER_OFF 0x05

/// PS5 games send most vibration as sound, 3000 stereo samples a second.
#define FEEL_RATE 3000.0
#define FEEL_SPLIT_HZ 100.0
#define FEEL_LEAST 0.004
#define FEEL_GAIN 2.2
/// Packets of 10 ms that make up one step of vibration.
#define FEEL_PACKETS 2
#define FEEL_STALE_MS 100
/// Motors stop by themselves after this long, so a held vibration is sent again before then.
#define FEEL_HOLD_MS 1000
#define FEEL_REPEAT_MS 500

/// The heavy motor on the left, and the light one on the right. 0 to 1.
typedef struct
{
	double heavy;
	double light;
} FeelLevel;

typedef struct
{
	SDL_Mutex *lock;
	SDL_Condition *changed;
	SDL_Thread *thread;
	bool dirty;
	bool ending;

	// Only the network thread touches these.
	double low[2];
	double heavy_sum[2];
	double light_sum[2];
	size_t samples;
	int packets;
	bool was_still;

	// `lock` guards the rest.
	SDL_Gamepad *pad;
	bool dualsense;
	bool active;
	double strength;
	bool triggers_on;
	/// What the console's own settings allow.
	double console_strength;
	int console_triggers;
	bool mute_light;

	FeelLevel rumble;
	FeelLevel haptic;
	uint64_t haptic_at;
	uint8_t trigger[2][FEEL_TRIGGER_SIZE];

	uint16_t sent_motors[2];
	uint64_t sent_at;
	uint8_t sent_state[FEEL_STATE_SIZE];
	bool state_known;
} Feel;

static uint16_t feel_motor(double level)
{
	return (uint16_t)lround(SDL_clamp(level, 0, 1) * UINT16_MAX);
}

/// Sends whatever changed to the controller. Called with `lock` held.
static void feel_update(Feel *feel)
{
	if(!feel->pad)
		return;
	uint64_t now = SDL_GetTicks();
	if(now - feel->haptic_at >= FEEL_STALE_MS)
		feel->haptic = (FeelLevel){ 0 };
	double strength = feel->active ? feel->strength * feel->console_strength : 0;
	uint16_t motors[2] = {
		feel_motor(SDL_max(feel->rumble.heavy, feel->haptic.heavy) * strength),
		feel_motor(SDL_max(feel->rumble.light, feel->haptic.light) * strength),
	};
	bool held = (motors[0] || motors[1]) && now - feel->sent_at >= FEEL_REPEAT_MS;
	if(held || memcmp(motors, feel->sent_motors, sizeof(motors)))
	{
		SDL_RumbleGamepad(feel->pad, motors[0], motors[1], FEEL_HOLD_MS);
		memcpy(feel->sent_motors, motors, sizeof(motors));
		feel->sent_at = now;
	}
	if(!feel->dualsense)
		return;
	bool resist = feel->active && feel->triggers_on && feel->console_triggers >= 0;
	uint8_t state[FEEL_STATE_SIZE] = { 0x04 | 0x08, 0x40 | 0x01 };
	state[8] = feel->mute_light;
	state[10] = state[21] = FEEL_TRIGGER_OFF;
	if(resist)
	{
		memcpy(state + 21, feel->trigger[0], FEEL_TRIGGER_SIZE);
		memcpy(state + 10, feel->trigger[1], FEEL_TRIGGER_SIZE);
		state[36] = (uint8_t)feel->console_triggers;
	}
	if(feel->state_known && !memcmp(state, feel->sent_state, sizeof(state)))
		return;
	feel->state_known = SDL_SendGamepadEffect(feel->pad, state, sizeof(state));
	memcpy(feel->sent_state, state, sizeof(state));
}

static int SDLCALL feel_run(void *user)
{
	Feel *feel = user;
	SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH);
	SDL_LockMutex(feel->lock);
	while(!feel->ending)
	{
		if(!feel->dirty)
			SDL_WaitConditionTimeout(feel->changed, feel->lock, FEEL_STALE_MS);
		feel->dirty = false;
		feel_update(feel);
	}
	SDL_UnlockMutex(feel->lock);
	return 0;
}

static void feel_begin(Feel *feel)
{
	SDL_LockMutex(feel->lock);
}

static void feel_end(Feel *feel)
{
	feel->dirty = true;
	SDL_SignalCondition(feel->changed);
	SDL_UnlockMutex(feel->lock);
}

static void feel_init(Feel *feel)
{
	feel->lock = SDL_CreateMutex();
	feel->changed = SDL_CreateCondition();
	feel->active = true;
	feel->strength = 1;
	feel->console_strength = 1;
	feel->triggers_on = true;
	feel->mute_light = true;
	feel->trigger[0][0] = feel->trigger[1][0] = FEEL_TRIGGER_OFF;
	feel->was_still = true;
	feel->thread = SDL_CreateThread(feel_run, "feel", feel);
}

/// The controller to shake, or NULL when it goes away.
static void feel_use(Feel *feel, SDL_Gamepad *pad)
{
	feel_begin(feel);
	if(pad != feel->pad)
	{
		feel->pad = pad;
		feel->dualsense = pad && SDL_GetGamepadType(pad) == SDL_GAMEPAD_TYPE_PS5;
		feel->state_known = false;
		memset(feel->sent_motors, 0, sizeof(feel->sent_motors));
	}
	feel_end(feel);
}

static void feel_set(Feel *feel, double strength, bool triggers)
{
	feel_begin(feel);
	feel->strength = strength;
	feel->triggers_on = triggers;
	feel_end(feel);
}

/// Off while another window has the controller.
static void feel_set_active(Feel *feel, bool active)
{
	feel_begin(feel);
	feel->active = active;
	feel_end(feel);
}

static void feel_set_mute_light(Feel *feel, bool lit)
{
	feel_begin(feel);
	feel->mute_light = lit;
	feel_end(feel);
}

static void feel_set_console(Feel *feel, double strength, int triggers)
{
	feel_begin(feel);
	if(strength >= 0)
		feel->console_strength = strength;
	else
		feel->console_triggers = triggers;
	feel_end(feel);
}

static void feel_rumble(Feel *feel, uint8_t heavy, uint8_t light)
{
	feel_begin(feel);
	feel->rumble = (FeelLevel){ heavy / (double)UINT8_MAX, light / (double)UINT8_MAX };
	feel_end(feel);
}

static void feel_trigger(Feel *feel, uint8_t left, const uint8_t left_data[10], uint8_t right, const uint8_t right_data[10])
{
	feel_begin(feel);
	feel->trigger[0][0] = left;
	feel->trigger[1][0] = right;
	memcpy(feel->trigger[0] + 1, left_data, 10);
	memcpy(feel->trigger[1] + 1, right_data, 10);
	feel_end(feel);
}

static double feel_level(const double sums[2], size_t samples)
{
	double level = sqrt(SDL_max(sums[0], sums[1]) / (double)samples) / INT16_MAX;
	return level < FEEL_LEAST ? 0 : SDL_min(1, level * FEEL_GAIN);
}

/// Turns a packet of vibration sound into motor strength: deep sounds for the heavy motor, the rest
/// for the light one. Called on the network thread.
static void feel_haptics(Feel *feel, const uint8_t *data, size_t size)
{
	const double follow = 1 - exp(-2 * SDL_PI_D * FEEL_SPLIT_HZ / FEEL_RATE);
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
	feel_begin(feel);
	feel->haptic = level;
	feel->haptic_at = SDL_GetTicks();
	feel_end(feel);
}

/// Leaves the controller still and its triggers loose before the helper quits.
static void feel_stop(Feel *feel)
{
	feel_begin(feel);
	feel->active = false;
	feel->mute_light = false;
	feel->ending = true;
	feel_update(feel);
	feel_end(feel);
	SDL_WaitThread(feel->thread, NULL);
}
