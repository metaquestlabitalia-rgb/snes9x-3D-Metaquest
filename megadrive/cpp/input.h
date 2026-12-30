#pragma once

#include "emu.h"

#include <openxr/openxr.h>

#include <string>

namespace input {

// The physical inputs a Mega Drive button can be put on.  OpenXR bindings are fixed
// once the session starts, so each of these gets an action of its own and the
// mapping to a Mega Drive button is ours to change.
enum Physical {
	kRightTrigger, kLeftTrigger,
	kRightA, kRightB,
	kLeftX, kLeftY,
	kRightGrip, kLeftGrip,
	kRightStick,
	kPhysicalCount
};

const char *PhysicalName(int physical);

// The Mega Drive button on that input, or -1 for none.
int Binding(int physical);
void SetBinding(int physical, int button);
void ResetBindings();

// For the config file: "3,4,1,..." over all physical inputs.
std::string SerialiseBindings();
void ParseBindings(const std::string &text);

// The buttons of an Xbox-style gamepad that can be given a console button.
// The d-pad and left stick always steer, LT and RT always save and load.
enum PadKey { kPadA, kPadB, kPadX, kPadY, kPadLB, kPadRB, kPadMenu, kPadView, kPadKeyCount };

const char *PadKeyName(int key);
int PadBinding(int key);            // the console button, or -1 for none
void SetPadBinding(int key, int button);
void ResetPadBindings();
std::string SerialisePadBindings();
void ParsePadBindings(const std::string &text);

// What the player asked for this frame, beyond the Mega Drive pad itself.
struct Controls {
	bool menu_toggle = false;     // edge-triggered
	int menu_vertical = 0;        // edge-triggered with repeat: -1 up, +1 down
	float menu_horizontal = 0.0f; // held, -1..1
	bool menu_activate = false;   // edge-triggered

	// Gamepad triggers, held for a moment: save or load the selected slot.
	bool quick_save = false;      // edge-triggered
	bool quick_load = false;      // edge-triggered
};

bool Init(XrInstance instance, XrSession session);

// Where a Touch controller points from, in `base` space, and whether its grip
// is squeezed.  hand 0 is left, 1 right.  False if it is not being tracked.
bool HandAim(int hand, XrSpace base, XrTime time, XrPosef &pose);
bool GripHeld(int hand);
void Shutdown();

// Polls the controllers.  While the menu is open the Mega Drive pad is left alone
// and the sticks drive the menu instead.
void Sync(XrSession session, bool menu_open, float delta_seconds, Controls &controls);

// Feeds a button coming from an Android gamepad rather than a Touch controller.
bool HandleAndroidKey(int32_t keycode, bool pressed);
bool HandleAndroidAxis(float x, float y, float hat_x, float hat_y, float l_trigger, float r_trigger);

} // namespace input
