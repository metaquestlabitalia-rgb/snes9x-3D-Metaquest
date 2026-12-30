#include "input.h"
#include "log.h"

#include <android/keycodes.h>

#include <cstdio>
#include <cstring>
#include <vector>

namespace input {
namespace {

constexpr float kStickDeadzone = 0.45f;
constexpr float kAdjustDeadzone = 0.55f;

// The menu wants a deliberate push rather than a game's quick response: a
// further throw before a row change counts, a longer wait before it starts
// repeating, and a slower repeat once it does.
constexpr float kMenuDeadzone = 0.70f;
constexpr float kMenuFirstRepeat = 0.45f;
constexpr float kMenuRepeat = 0.25f;

XrActionSet g_action_set = XR_NULL_HANDLE;
XrAction g_dpad_action = XR_NULL_HANDLE;
XrAction g_menu_action = XR_NULL_HANDLE;

// Aim poses, for grabbing the screen and the menu.
XrAction g_aim_action[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
XrSpace g_aim_space[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};

struct PhysicalInput {
	const char *name;
	const char *action;
	const char *binding;
	XrAction handle = XR_NULL_HANDLE;
	bool down = false;
};

// Order matches the Physical enum.
PhysicalInput g_inputs[kPhysicalCount] = {
	{ "Right trigger", "right_trigger", "/user/hand/right/input/trigger/value" },
	{ "Left trigger",  "left_trigger",  "/user/hand/left/input/trigger/value"  },
	{ "Right A",       "right_a",       "/user/hand/right/input/a/click"       },
	{ "Right B",       "right_b",       "/user/hand/right/input/b/click"       },
	{ "Left X",        "left_x",        "/user/hand/left/input/x/click"        },
	{ "Left Y",        "left_y",        "/user/hand/left/input/y/click"        },
	{ "Right grip",    "right_grip",    "/user/hand/right/input/squeeze/value" },
	{ "Left grip",     "left_grip",     "/user/hand/left/input/squeeze/value"  },
	{ "Right stick",   "right_stick",   "/user/hand/right/input/thumbstick/click" },
};

int g_binding[kPhysicalCount];

// What each Mega Drive button is reported as, so a rebind can release the old one.
bool g_button_held[emu::BTN_COUNT] = {};

bool g_dpad_state[4] = {false, false, false, false};
bool g_menu_was_down = false;
bool g_activate_was_down = false;
int g_repeat_direction = 0;
float g_repeat_timer = 0.0f;

// Gamepad state is merged with the controller state so either can drive the pad.
bool g_pad_buttons[emu::BTN_COUNT] = {};

// Directions from a gamepad come from three places at once: d-pad keys (most
// pads), the hat axes (Xbox and many others report the d-pad this way, not as
// keys) and the left stick.  Each keeps its own state so letting go of one
// does not release a direction another is still holding.
bool g_pad_dpad_keys[4] = {};   // left, right, up, down
bool g_pad_hat[4] = {};
bool g_pad_stick[4] = {};
bool g_pad_trigger_l = false, g_pad_trigger_r = false;
bool g_pad_l_key = false, g_pad_r_key = false;

// Triggers, as an axis or, on some pads, also as a key.
bool g_pad_trigger_key_l = false, g_pad_trigger_key_r = false;

// How long each trigger has been held, and whether it has already acted.
constexpr float kQuickHold = 0.6f;
float g_save_held = 0.0f, g_load_held = 0.0f;
bool g_save_done = false, g_load_done = false;

// Opening the options menu from a gamepad: the guide/home button, a click of
// the right stick, or View (Mode) and Start together.
bool g_pad_menu_down = false;
bool g_pad_menu_was_down = false;

bool PadDir(int i) { return g_pad_dpad_keys[i] || g_pad_hat[i] || g_pad_stick[i]; }

// The face, shoulder, Menu and View buttons as pressed, and the console
// button each one is set to.
bool g_pad_keys[kPadKeyCount] = {};
int g_pad_map[kPadKeyCount] = {};

void DefaultPadMap()
{
	g_pad_map[kPadA] = emu::BTN_B;
	g_pad_map[kPadB] = emu::BTN_C;
	g_pad_map[kPadX] = emu::BTN_A;
	g_pad_map[kPadY] = emu::BTN_Y;
	g_pad_map[kPadLB] = emu::BTN_X;
	g_pad_map[kPadRB] = emu::BTN_Z;
	g_pad_map[kPadMenu] = emu::BTN_START;
	g_pad_map[kPadView] = emu::BTN_MODE;
}

// Every console button a pressed pad button is set to, from scratch, so two
// pad buttons on one console button both work and letting go of one does
// not release the other.
void RefreshPadButtons()
{
	for (int button = emu::BTN_RIGHT + 1; button < emu::BTN_COUNT; button++)
		g_pad_buttons[button] = false;
	for (int key = 0; key < kPadKeyCount; key++)
		if (g_pad_keys[key] && g_pad_map[key] > emu::BTN_RIGHT && g_pad_map[key] < emu::BTN_COUNT)
			g_pad_buttons[g_pad_map[key]] = true;
}

void RefreshPadDirections()
{
	g_pad_buttons[emu::BTN_LEFT]  = PadDir(0);
	g_pad_buttons[emu::BTN_RIGHT] = PadDir(1);
	g_pad_buttons[emu::BTN_UP]    = PadDir(2);
	g_pad_buttons[emu::BTN_DOWN]  = PadDir(3);
	RefreshPadButtons();
}

XrPath ToPath(XrInstance instance, const char *text)
{
	XrPath path = XR_NULL_PATH;
	XrResult result = xrStringToPath(instance, text, &path);
	if (XR_FAILED(result))
		LOGE("xr: bad path %s (%d)", text, result);
	return path;
}

void ReportButton(emu::Button button, bool pressed)
{
	if (g_button_held[button] == pressed)
		return;
	g_button_held[button] = pressed;
	emu::SetButton(button, pressed);
}

void SetDpad(int index, emu::Button button, bool pressed)
{
	if (g_dpad_state[index] == pressed)
		return;
	g_dpad_state[index] = pressed;
	ReportButton(button, pressed);
}

} // namespace

const char *PhysicalName(int physical)
{
	if (physical < 0 || physical >= kPhysicalCount)
		return "";
	return g_inputs[physical].name;
}

int Binding(int physical)
{
	if (physical < 0 || physical >= kPhysicalCount)
		return -1;
	return g_binding[physical];
}

void SetBinding(int physical, int button)
{
	if (physical < 0 || physical >= kPhysicalCount)
		return;

	// Whatever was on it stops being pressed, or it would stick down.
	const int previous = g_binding[physical];
	if (previous >= 0)
		ReportButton(static_cast<emu::Button>(previous), false);

	g_binding[physical] = button;
	g_inputs[physical].down = false;
}

void ResetBindings()
{
	static bool pad_ready = false;
	if (!pad_ready)
	{
		DefaultPadMap();
		pad_ready = true;
	}

	// A, B and C sit where a three-button game wants them: left X, right A,
	// right B, in a row under the thumbs.
	g_binding[kLeftX] = emu::BTN_A;
	g_binding[kRightA] = emu::BTN_B;
	g_binding[kRightB] = emu::BTN_C;
	g_binding[kLeftY] = emu::BTN_Y;
	g_binding[kLeftTrigger] = emu::BTN_X;
	g_binding[kRightTrigger] = emu::BTN_Z;
	g_binding[kLeftGrip] = emu::BTN_MODE;
	g_binding[kRightGrip] = emu::BTN_START;
	g_binding[kRightStick] = -1;
}

const char *PadKeyName(int key)
{
	static const char *kNames[kPadKeyCount] = {
		"A (bottom)", "B (right)", "X (left)", "Y (top)", "LB", "RB", "Menu", "View",
	};
	return key >= 0 && key < kPadKeyCount ? kNames[key] : "";
}

int PadBinding(int key) { return key >= 0 && key < kPadKeyCount ? g_pad_map[key] : -1; }

void SetPadBinding(int key, int button)
{
	if (key < 0 || key >= kPadKeyCount)
		return;
	g_pad_map[key] = (button > emu::BTN_RIGHT && button < emu::BTN_COUNT) ? button : -1;
	RefreshPadButtons();
}

void ResetPadBindings()
{
	DefaultPadMap();
	RefreshPadButtons();
}

std::string SerialisePadBindings()
{
	std::string text;
	for (int key = 0; key < kPadKeyCount; key++)
		text += (key ? "," : "") + std::to_string(g_pad_map[key]);
	return text;
}

void ParsePadBindings(const std::string &text)
{
	size_t start = 0;
	for (int key = 0; key < kPadKeyCount && start <= text.size(); key++)
	{
		const size_t comma = text.find(',', start);
		const std::string piece =
			text.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
		if (!piece.empty())
			SetPadBinding(key, atoi(piece.c_str()));
		if (comma == std::string::npos)
			break;
		start = comma + 1;
	}
}

std::string SerialiseBindings()
{
	std::string text;
	for (int i = 0; i < kPhysicalCount; i++)
	{
		if (i)
			text += ",";
		text += std::to_string(g_binding[i]);
	}
	return text;
}

void ParseBindings(const std::string &text)
{
	int index = 0;
	size_t start = 0;

	while (index < kPhysicalCount && start <= text.size())
	{
		const size_t comma = text.find(',', start);
		const std::string piece =
			text.substr(start, comma == std::string::npos ? std::string::npos : comma - start);

		if (!piece.empty())
		{
			const int button = atoi(piece.c_str());
			g_binding[index] = (button >= 0 && button < emu::BTN_COUNT) ? button : -1;
		}

		index++;
		if (comma == std::string::npos)
			break;
		start = comma + 1;
	}
}

bool Init(XrInstance instance, XrSession session)
{
	ResetBindings();

	XrActionSetCreateInfo set_info{XR_TYPE_ACTION_SET_CREATE_INFO};
	strcpy(set_info.actionSetName, "gameplay");
	strcpy(set_info.localizedActionSetName, "Gameplay");
	set_info.priority = 0;

	if (XR_FAILED(xrCreateActionSet(instance, &set_info, &g_action_set)))
	{
		LOGE("xr: cannot create action set");
		return false;
	}

	auto make_action = [&](const char *name, const char *localized,
	                       XrActionType type) -> XrAction {
		XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
		strcpy(info.actionName, name);
		strcpy(info.localizedActionName, localized);
		info.actionType = type;

		XrAction action = XR_NULL_HANDLE;
		if (XR_FAILED(xrCreateAction(g_action_set, &info, &action)))
			LOGE("xr: cannot create action %s", name);
		return action;
	};

	g_dpad_action = make_action("dpad", "D-pad", XR_ACTION_TYPE_VECTOR2F_INPUT);
	g_menu_action = make_action("menu", "Options menu", XR_ACTION_TYPE_BOOLEAN_INPUT);
	g_aim_action[0] = make_action("left_aim", "Left hand", XR_ACTION_TYPE_POSE_INPUT);
	g_aim_action[1] = make_action("right_aim", "Right hand", XR_ACTION_TYPE_POSE_INPUT);

	for (auto &entry : g_inputs)
		entry.handle = make_action(entry.action, entry.name, XR_ACTION_TYPE_BOOLEAN_INPUT);

	std::vector<XrActionSuggestedBinding> bindings;
	bindings.push_back({g_dpad_action, ToPath(instance, "/user/hand/left/input/thumbstick")});
	bindings.push_back({g_menu_action, ToPath(instance, "/user/hand/left/input/menu/click")});
	bindings.push_back({g_aim_action[0], ToPath(instance, "/user/hand/left/input/aim/pose")});
	bindings.push_back({g_aim_action[1], ToPath(instance, "/user/hand/right/input/aim/pose")});

	for (auto &entry : g_inputs)
		bindings.push_back({entry.handle, ToPath(instance, entry.binding)});

	XrInteractionProfileSuggestedBinding suggested{
		XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
	suggested.interactionProfile =
		ToPath(instance, "/interaction_profiles/oculus/touch_controller");
	suggested.suggestedBindings = bindings.data();
	suggested.countSuggestedBindings = static_cast<uint32_t>(bindings.size());

	XrResult result = xrSuggestInteractionProfileBindings(instance, &suggested);
	if (XR_FAILED(result))
	{
		LOGE("xr: cannot suggest bindings (%d)", result);
		return false;
	}

	// Pico's controllers answer to a profile of their own.  The runtime
	// rejects a profile it does not know, which is not an error here: on a
	// Quest the Touch bindings above are the ones that matter, and on a Pico
	// it is the other way round.
	suggested.interactionProfile =
		ToPath(instance, "/interaction_profiles/bytedance/pico4_controller");
	if (XR_FAILED(xrSuggestInteractionProfileBindings(instance, &suggested)))
		LOGI("xr: no Pico controller profile on this runtime, which is expected "
		     "anywhere but a Pico");

	XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
	attach.countActionSets = 1;
	attach.actionSets = &g_action_set;

	result = xrAttachSessionActionSets(session, &attach);
	if (XR_FAILED(result))
	{
		LOGE("xr: cannot attach action sets (%d)", result);
		return false;
	}

	for (int hand = 0; hand < 2; hand++)
	{
		XrActionSpaceCreateInfo space_info{XR_TYPE_ACTION_SPACE_CREATE_INFO};
		space_info.action = g_aim_action[hand];
		space_info.poseInActionSpace = XrPosef{{0, 0, 0, 1}, {0, 0, 0}};
		if (XR_FAILED(xrCreateActionSpace(session, &space_info, &g_aim_space[hand])))
		{
			LOGW("xr: no aim space for hand %d", hand);
			g_aim_space[hand] = XR_NULL_HANDLE;
		}
	}

	return true;
}

bool HandAim(int hand, XrSpace base, XrTime time, XrPosef &pose)
{
	if (hand < 0 || hand > 1 || g_aim_space[hand] == XR_NULL_HANDLE)
		return false;

	constexpr XrSpaceLocationFlags kNeeded =
		XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;

	XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
	if (XR_FAILED(xrLocateSpace(g_aim_space[hand], base, time, &location)) ||
	    (location.locationFlags & kNeeded) != kNeeded)
		return false;

	pose = location.pose;
	return true;
}

bool GripHeld(int hand)
{
	return g_inputs[hand == 0 ? kLeftGrip : kRightGrip].down;
}

void Shutdown()
{
	for (XrSpace &space : g_aim_space)
		if (space != XR_NULL_HANDLE)
		{
			xrDestroySpace(space);
			space = XR_NULL_HANDLE;
		}

	if (g_action_set != XR_NULL_HANDLE)
		xrDestroyActionSet(g_action_set);
	g_action_set = XR_NULL_HANDLE;
}

void Sync(XrSession session, bool menu_open, float delta_seconds, Controls &controls)
{
	XrActiveActionSet active{g_action_set, XR_NULL_PATH};
	XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
	sync.countActiveActionSets = 1;
	sync.activeActionSets = &active;

	// A gamepad has to keep working even when the controller actions are
	// not there at all, so a failure here only skips the Touch part.
	const bool xr_ok = g_action_set != XR_NULL_HANDLE &&
	                   XR_SUCCEEDED(xrSyncActions(session, &sync));

	XrActionStateGetInfo get{XR_TYPE_ACTION_STATE_GET_INFO};

	// The menu button toggles, whether the menu is open or not.
	get.action = g_menu_action;
	XrActionStateBoolean menu{XR_TYPE_ACTION_STATE_BOOLEAN};
	if (xr_ok && XR_SUCCEEDED(xrGetActionStateBoolean(session, &get, &menu)) && menu.isActive)
	{
		const bool down = menu.currentState == XR_TRUE;
		controls.menu_toggle = down && !g_menu_was_down;
		g_menu_was_down = down;
	}

	{
		const bool combo = g_pad_keys[kPadView] && g_pad_keys[kPadMenu];
		const bool down = g_pad_menu_down || combo;
		if (down && !g_pad_menu_was_down)
		{
			controls.menu_toggle = true;
			// Mode+Start opened it: do not also send them to the game.
			if (combo)
			{
				for (int key : {kPadView, kPadMenu})
					if (g_pad_map[key] > emu::BTN_RIGHT && g_pad_map[key] < emu::BTN_COUNT)
						g_pad_buttons[g_pad_map[key]] = false;
			}
		}
		g_pad_menu_was_down = down;
	}

	for (int i = 0; i < kPhysicalCount; i++)
	{
		if (!xr_ok)
		{
			g_inputs[i].down = false;
			continue;
		}

		get.action = g_inputs[i].handle;
		XrActionStateBoolean state{XR_TYPE_ACTION_STATE_BOOLEAN};
		if (XR_FAILED(xrGetActionStateBoolean(session, &get, &state)) || !state.isActive)
			continue;

		g_inputs[i].down = state.currentState == XR_TRUE;
	}

	// Right A always selects in the menu, whatever it is bound to, so the menu
	// stays usable no matter how the pad has been arranged.
	const bool activate_down = g_inputs[kRightA].down || g_pad_keys[kPadA];

	if (!menu_open)
	{
		for (int button = 0; button < emu::BTN_COUNT; button++)
		{
			if (button >= emu::BTN_UP && button <= emu::BTN_RIGHT)
				continue;   // the d-pad comes from the stick below

			bool pressed = g_pad_buttons[button];
			for (int i = 0; i < kPhysicalCount && !pressed; i++)
				if (g_binding[i] == button)
					pressed = g_inputs[i].down;

			ReportButton(static_cast<emu::Button>(button), pressed);
		}
	}

	get.action = g_dpad_action;
	XrActionStateVector2f stick{XR_TYPE_ACTION_STATE_VECTOR2F};
	const bool stick_ok = xr_ok &&
		XR_SUCCEEDED(xrGetActionStateVector2f(session, &get, &stick)) && stick.isActive;

	if (menu_open)
	{
		controls.menu_activate = activate_down && !g_activate_was_down;
		g_activate_was_down = activate_down;

		float x = stick_ok ? stick.currentState.x : 0.0f;
		float y = stick_ok ? stick.currentState.y : 0.0f;

		// A gamepad drives the menu as well, so it can be used with the
		// Touch controllers put down.
		if (g_pad_buttons[emu::BTN_UP])    y =  1.0f;
		if (g_pad_buttons[emu::BTN_DOWN])  y = -1.0f;
		if (g_pad_buttons[emu::BTN_LEFT])  x = -1.0f;
		if (g_pad_buttons[emu::BTN_RIGHT]) x =  1.0f;

		{
			// Up on the stick is +y, but the menu counts rows downwards.
			const int direction = y > kMenuDeadzone ? -1 : (y < -kMenuDeadzone ? 1 : 0);

			if (direction != g_repeat_direction)
			{
				g_repeat_direction = direction;
				g_repeat_timer = 0.0f;
				controls.menu_vertical = direction;
			}
			else if (direction != 0)
			{
				g_repeat_timer += delta_seconds;
				if (g_repeat_timer > kMenuFirstRepeat)
				{
					g_repeat_timer = kMenuFirstRepeat - kMenuRepeat;
					controls.menu_vertical = direction;
				}
			}

			if (x > kAdjustDeadzone || x < -kAdjustDeadzone)
				controls.menu_horizontal = x;
		}

		return;
	}

	g_activate_was_down = activate_down;
	g_repeat_direction = 0;

	// Save on the left trigger, load on the right, each only once held for a
	// moment: a brush against one in the middle of a game does nothing, and
	// loading by accident would throw away the progress since the save.
	{
		const bool save = g_pad_trigger_l || g_pad_trigger_key_l;
		const bool load = g_pad_trigger_r || g_pad_trigger_key_r;

		g_save_held = save ? g_save_held + delta_seconds : 0.0f;
		if (!save)
			g_save_done = false;
		else if (!g_save_done && g_save_held >= kQuickHold)
		{
			controls.quick_save = true;
			g_save_done = true;
		}

		g_load_held = load ? g_load_held + delta_seconds : 0.0f;
		if (!load)
			g_load_done = false;
		else if (!g_load_done && g_load_held >= kQuickHold)
		{
			controls.quick_load = true;
			g_load_done = true;
		}
	}

	// Left thumbstick drives the d-pad, and so does a gamepad.  The gamepad
	// must work with the Touch controllers asleep, when the stick action is
	// not active at all.
	const float sx = stick_ok ? stick.currentState.x : 0.0f;
	const float sy = stick_ok ? stick.currentState.y : 0.0f;
	SetDpad(0, emu::BTN_LEFT,  sx < -kStickDeadzone || g_pad_buttons[emu::BTN_LEFT]);
	SetDpad(1, emu::BTN_RIGHT, sx >  kStickDeadzone || g_pad_buttons[emu::BTN_RIGHT]);
	SetDpad(2, emu::BTN_DOWN,  sy < -kStickDeadzone || g_pad_buttons[emu::BTN_DOWN]);
	SetDpad(3, emu::BTN_UP,    sy >  kStickDeadzone || g_pad_buttons[emu::BTN_UP]);
}

bool HandleAndroidKey(int32_t keycode, bool pressed)
{
	switch (keycode)
	{
		case AKEYCODE_DPAD_LEFT:   g_pad_dpad_keys[0] = pressed; RefreshPadDirections(); return true;
		case AKEYCODE_DPAD_RIGHT:  g_pad_dpad_keys[1] = pressed; RefreshPadDirections(); return true;
		case AKEYCODE_DPAD_UP:     g_pad_dpad_keys[2] = pressed; RefreshPadDirections(); return true;
		case AKEYCODE_DPAD_DOWN:   g_pad_dpad_keys[3] = pressed; RefreshPadDirections(); return true;
		case AKEYCODE_BUTTON_L1:   g_pad_l_key = pressed; g_pad_keys[kPadLB] = pressed; RefreshPadButtons(); return true;
		case AKEYCODE_BUTTON_R1:   g_pad_r_key = pressed; g_pad_keys[kPadRB] = pressed; RefreshPadButtons(); return true;
		case AKEYCODE_BUTTON_L2:   g_pad_trigger_key_l = pressed; return true;
		case AKEYCODE_BUTTON_R2:   g_pad_trigger_key_r = pressed; return true;
		case AKEYCODE_BUTTON_MODE:
		case AKEYCODE_BUTTON_THUMBR: g_pad_menu_down = pressed; return true;
		case AKEYCODE_BUTTON_THUMBL: return true;   // no longer opens the menu
		default: break;
	}

	switch (keycode)
	{
		case AKEYCODE_BUTTON_A:      g_pad_keys[kPadA] = pressed; break;
		case AKEYCODE_BUTTON_B:      g_pad_keys[kPadB] = pressed; break;
		case AKEYCODE_BUTTON_X:      g_pad_keys[kPadX] = pressed; break;
		case AKEYCODE_BUTTON_Y:      g_pad_keys[kPadY] = pressed; break;
		case AKEYCODE_BUTTON_START:  g_pad_keys[kPadMenu] = pressed; break;
		case AKEYCODE_BUTTON_SELECT: g_pad_keys[kPadView] = pressed; break;
		default: return false;
	}

	RefreshPadButtons();
	return true;
}

bool HandleAndroidAxis(float x, float y, float hat_x, float hat_y, float l_trigger, float r_trigger)
{
	g_pad_stick[0] = x < -kStickDeadzone;
	g_pad_stick[1] = x >  kStickDeadzone;
	g_pad_stick[2] = y < -kStickDeadzone;
	g_pad_stick[3] = y >  kStickDeadzone;

	g_pad_hat[0] = hat_x < -0.5f;
	g_pad_hat[1] = hat_x >  0.5f;
	g_pad_hat[2] = hat_y < -0.5f;
	g_pad_hat[3] = hat_y >  0.5f;

	g_pad_trigger_l = l_trigger > 0.5f;
	g_pad_trigger_r = r_trigger > 0.5f;

	RefreshPadDirections();
	return true;
}

} // namespace input
