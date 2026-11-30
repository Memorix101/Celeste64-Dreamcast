// The original's controls (Controls.cs + ControlsConfig.cs) on the Dreamcast controller.
//   Jump   = A, Y   (South, North)
//   Dash   = X, B   (West, East)
//   Move   = analog stick (dead zone 0.35)
//   Climb  = L / R triggers
//   Camera = D-pad (the controller has no second stick)
//   Confirm = A, Cancel = B
#pragma once
#include "platform.h"
#include "math3d.h"

struct VirtualAction
{
	float buffer = 0;      // seconds a "Pressed" lasts if not consumed
	bool down = false;
	float tPressed = 0;

	bool Down() const { return down; }
	bool Pressed() const { return tPressed > 0; }
	bool ConsumePress() { bool p = tPressed > 0; tPressed = 0; return p; }
};

namespace Controls
{
	extern Vec2 Move;       // Foster convention: positive Y = down
	extern Vec2 Camera;
	extern VirtualAction Jump, Dash, Climb, Confirm, Cancel;

	// once per rendered frame
	void Sample();
	// at the end of each 1/60 s logic step
	void Step(float delta);

	// from the last Sample(): buttons that were just pressed (menus)
	bool StartPressed();
	bool MenuUp();
	bool MenuDown();
	bool MenuLeft();
	bool MenuRight();
#ifdef AUTOPLAY
	extern u32 AutoButtons;   // test build: buttons held by the script (CONT_*)
#endif
	// raw controller state (debug overlay)
	void RawState(u32& buttons, int& joyx, int& joyy, int& ltrig, int& rtrig, bool& connected);
}
